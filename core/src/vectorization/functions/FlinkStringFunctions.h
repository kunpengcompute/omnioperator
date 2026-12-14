/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink-specific vectorized string functions
 */

#pragma once

#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <unicode/locid.h>
#include <unicode/ucnv.h>
#include <unicode/unistr.h>
#include <unicode/utf8.h>

#include "String.h"
#include "type/decimal128.h"

namespace omniruntime::vectorization {

template <typename T>
struct FlinkDecodeUtf8Function {
    bool call(std::string& result, const std::string_view& input)
    {
        const auto* data = reinterpret_cast<const uint8_t*>(input.data());
        const auto size = static_cast<int32_t>(input.size());
        int32_t pos = 0;
        int32_t validStart = 0;
        while (pos < size) {
            const int32_t start = pos;
            UChar32 cp;
            // The JDK replaces a UTF-8 encoded surrogate as one malformed sequence.
            if (data[pos] == 0xED && size - pos >= 2 && data[pos + 1] >= 0xA0 && data[pos + 1] <= 0xBF) {
                pos += 2;
                if (pos < size && U8_IS_TRAIL(data[pos])) {
                    ++pos;
                }
                cp = -1;
            } else {
                U8_NEXT(data, pos, size, cp);
            }
            if (cp < 0) {
                result.append(input.substr(validStart, start - validStart));
                result.append("\xEF\xBF\xBD");
                validStart = pos;
            }
        }
        result.append(input.substr(validStart));
        return true;
    }
};

template <typename T>
struct FlinkEncodeGbkFunction {
    bool call(std::string &result, std::string_view input)
    {
        if (IsAsciiString(input)) {
            result.assign(input);
            return true;
        }
        if (input.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
            return false;
        }

        thread_local const auto converter = OpenConverter();
        if (!converter) {
            return false;
        }
        result.clear();
        result.reserve(input.size());
        const auto *bytes = reinterpret_cast<const uint8_t *>(input.data());
        const auto end = static_cast<int32_t>(input.size());
        for (int32_t offset = 0; offset < end;) {
            UChar32 codePoint;
            U8_NEXT_OR_FFFD(bytes, offset, end, codePoint);
            // Java GBK's mappings differ from ICU's Windows-936 for these values.
            switch (codePoint) {
                case 0x20AC:
                    result.append("\xA2\xE3", 2);
                    continue;
                case 0x2641:
                    result.append("\xA8\x92", 2);
                    continue;
                case 0x2295:
                case 0xE76C:
                case 0xF8F5:
                    result.push_back('?');
                    continue;
                default:
                    break;
            }
            if (codePoint > 0xFFFF) {
                result.push_back('?');
                continue;
            }

            const auto character = static_cast<UChar>(codePoint);
            char encoded[4];
            UErrorCode status = U_ZERO_ERROR;
            const auto length = ucnv_fromUChars(converter.get(), encoded, sizeof(encoded), &character, 1, &status);
            if (U_FAILURE(status)) {
                return false;
            }
            if (length == 0) {
                // ICU drops unmappable default-ignorable characters. Java emits a replacement byte.
                result.push_back('?');
            } else {
                result.append(encoded, static_cast<size_t>(length));
            }
        }
        return true;
    }

private:
    using Converter = std::unique_ptr<UConverter, decltype(&ucnv_close)>;

    static Converter OpenConverter()
    {
        UErrorCode status = U_ZERO_ERROR;
        Converter converter(ucnv_open("GBK", &status), &ucnv_close);
        if (U_SUCCESS(status)) {
            ucnv_setSubstChars(converter.get(), "?", 1, &status);
        }
        if (U_FAILURE(status)) {
            converter.reset();
        }
        return converter;
    }
};

/// flink_base64(string) -> varchar
/// Encodes binary data to Base64 string WITHOUT MIME line wrapping (single continuous line).
/// Aligned with Flink SQL TO_BASE64 semantics (RFC 4648 standard encoding, no CRLF).
/// Empty input returns empty string. NULL input yields NULL via framework propagation.
template <typename T>
struct FlinkBase64Function {
    ALWAYS_INLINE void call(std::string& result, const std::string_view& input) {
        if (input.empty()) {
            result.clear();
            return;
        }
        size_t encodedSize = Base64EncodedSize(input.size());
        result.resize(encodedSize);
        Base64Encode(input.data(), input.size(), &result[0]);
    }
};

/// flink initcap function
/// flink_initcap(string) -> string
/// Converts the first letter of each word to uppercase and the rest to lowercase.
/// Word boundaries are determined by any character outside [A-Za-z0-9] following
/// Flink SQL semantics (non-alphanumeric characters act as word separators).
/// Examples:
///   flink_initcap("hello world") = "Hello World"
///   flink_initcap("HELLO WORLD") = "Hello World"
///   flink_initcap("hello-world") = "Hello-World"
///   flink_initcap("he#wo") = "He#Wo"
///   flink_initcap("") = ""
///   flink_initcap(NULL) = NULL
template <typename T>
struct FlinkInitCapFunction {
    ALWAYS_INLINE bool call(std::string &result, const std::string_view &input)
    {
        if (input.empty()) {
            result.clear();
            return true;
        }

        result.resize(input.size());
        bool isStartOfWord = true;
        for (size_t i = 0; i < input.size(); ++i) {
            unsigned char c = static_cast<unsigned char>(input[i]);
            bool isAlpha = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
            if (!isAlpha) {
                isStartOfWord = true;
                result[i] = input[i];
            } else if (isStartOfWord) {
                result[i] = static_cast<char>(std::toupper(c));
                isStartOfWord = false;
            } else {
                result[i] = static_cast<char>(std::tolower(c));
            }
        }
        return true;
    }

    ALWAYS_INLINE bool callNullable(std::string &result, const std::string_view *input)
    {
        if (input == nullptr) {
            return false;
        }
        return call(result, *input);
    }
};

/// flink_replace(string, search, replacement) -> varchar
/// Flink REPLACE (SqlFunctionUtils.replace) delegates to Java String.replace(CharSequence,
/// CharSequence), whose empty-search behaviour differs from Spark's replace: instead of
/// returning the input unchanged, the replacement is inserted around every character.
///   REPLACE('abc', '', 'X') -> 'XaXbXcX'   REPLACE('', '', 'X') -> 'X'
/// Java iterates UTF-16 code units; here we iterate UTF-8 characters, which agrees for the
/// BMP and keeps surrogate pairs intact for supplementary characters.
template <typename T>
struct FlinkReplaceFunction {
    ALWAYS_INLINE bool call(std::string &result, const std::string_view &str,
        const std::string_view &search, const std::string_view &replacement)
    {
        if (!search.empty()) {
            return ReplaceFunction<T>().call(result, str, search, replacement);
        }

        result.clear();
        result.append(replacement.data(), replacement.size());
        size_t pos = 0;
        while (pos < str.size()) {
            int charSize = stringImpl::utf8proc_char_length(str.data() + pos);
            size_t step = charSize < 0 ? 1 : static_cast<size_t>(charSize);
            step = std::min(step, str.size() - pos);
            result.append(str.data() + pos, step);
            result.append(replacement.data(), replacement.size());
            pos += step;
        }
        return true;
    }
};

/// flink_substr(string, pos[, length]) -> varchar
/// Flink SUBSTRING/SUBSTR (BinaryStringDataUtil.substringSQL), character based:
///   - length < 0            -> NULL         (Spark substr returns an empty string)
///   - pos > 0, pos > chars  -> ''
///   - pos < 0               -> start counted from the end; out of range -> ''
///                              (Spark clamps the start to the beginning instead)
///   - pos = 0               -> same as pos = 1
///   - length beyond the end -> truncated at the end of the string
/// The two-argument form takes everything up to the end of the string.
template <typename T>
struct FlinkSubstrFunction {
    ALWAYS_INLINE bool call(std::string &result, const std::string_view &input, int32_t pos)
    {
        return doCall(result, input, pos, std::numeric_limits<int32_t>::max());
    }

    ALWAYS_INLINE bool call(std::string &result, const std::string_view &input, int32_t pos, int32_t length)
    {
        return doCall(result, input, pos, length);
    }

private:
    ALWAYS_INLINE bool doCall(std::string &result, const std::string_view &input, int32_t pos, int32_t length)
    {
        if (length < 0) {
            return false;
        }
        result.clear();
        if (input.empty()) {
            return true;
        }

        int64_t numChars = stringImpl::length<false>(input);
        int64_t start;
        if (pos > 0) {
            start = static_cast<int64_t>(pos) - 1;
            if (start >= numChars) {
                return true;
            }
        } else if (pos < 0) {
            start = numChars + pos;
            if (start < 0) {
                return true;
            }
        } else {
            start = 0;
        }

        int64_t charCount = std::min(static_cast<int64_t>(length), numChars - start);
        if (charCount <= 0) {
            return true;
        }
        int64_t startByte = stringImpl::cappedByteLengthUnicode(
            input.data(), static_cast<int64_t>(input.size()), start);
        int64_t byteCount = stringImpl::cappedByteLengthUnicode(
            input.data() + startByte, static_cast<int64_t>(input.size()) - startByte, charCount);
        result.assign(input.data() + startByte, static_cast<size_t>(byteCount));
        return true;
    }
};

/// flink_locate(substring, string, start) -> integer
/// Flink LOCATE, differs from Spark locate only in that a start position less than 1 is
/// treated as 1 (Spark returns 0 for start < 1).
template <typename T>
struct FlinkLocateFunction {
    // Non-nullable version for better performance when all arguments are non-null
    ALWAYS_INLINE bool call(int32_t &result, const std::string_view &subString,
        const std::string_view &string, const int32_t &start)
    {
        // Flink: start < 1 behaves the same as start == 1 (including negative start)
        int32_t actualStart = (start < 1) ? 1 : start;
        if (subString.empty()) {
            result = 1;
            return true;
        }

        // Calculate string length in characters (Unicode-aware)
        int64_t stringLength = stringImpl::length<false /*isAscii*/>(string);
        if (actualStart > static_cast<int32_t>(stringLength)) {
            result = 0;
            return true;
        }

        // Find the start byte index of the start character for Unicode strings
        int64_t startByteIndex = stringImpl::cappedByteLengthUnicode(
            string.data(), string.size(), actualStart - 1);

        // Search from start position
        std::string_view searchString(string.data() + startByteIndex, string.size() - startByteIndex);
        auto position = stringImpl::StringPosition<false /*isAscii*/, true /*lpos*/>(
            searchString, subString, 1 /*instance*/);
        if (position > 0) {
            result = position + actualStart - 1;
        } else {
            result = 0;
        }
        return true;
    }

    // Nullable version supporting both ASCII and Unicode
    ALWAYS_INLINE bool callNullable(int32_t &result, const std::string_view *subString,
        const std::string_view *string, const int32_t *start)
    {
        // Call the non-nullable version for better code reuse
        return call(result, *subString, *string, *start);
    }
};

// Flink binary casts measure the target length in bytes. Fixed targets are zero-padded.
template <typename T>
struct FlinkBinaryCastFunction {
    ALWAYS_INLINE bool call(std::string& result, const std::string_view& input, int32_t length, int32_t fixedLength)
    {
        if (length < 0) {
            return false;
        }
        const auto width = static_cast<size_t>(length);
        result.assign(input.substr(0, width));
        if (fixedLength != 0) {
            result.resize(width, '\0');
        }
        return true;
    }
};

template <bool Upper, typename T>
struct FlinkCaseFunction {
    void call(std::string &result, std::string_view input, std::string_view language)
    {
        if (language.empty() && IsAsciiString(input)) {
            if constexpr (Upper) {
                UpperFunction<T>().call(result, input);
            } else {
                LowerFunction<T>().call(result, input);
            }
            return;
        }

        const icu::Locale locale = language.empty() ? icu::Locale::getRoot() : icu::Locale(std::string(language).c_str());
        auto text = icu::UnicodeString::fromUTF8(icu::StringPiece(input.data(), static_cast<int32_t>(input.size())));
        if constexpr (Upper) {
            text.toUpper(locale);
        } else {
            text.toLower(locale);
        }
        OMNI_CHECK(!text.isBogus(), "Flink Unicode case conversion failed");
        result.clear();
        text.toUTF8String(result);
    }
};

template <typename T>
using FlinkUpperFunction = FlinkCaseFunction<true, T>;

template <typename T>
using FlinkLowerFunction = FlinkCaseFunction<false, T>;

template <int32_t Bits, typename T>
struct FlinkFixedShaFunction {
    bool call(std::string &result, std::string_view input)
    {
        return Sha2HexStringFunction<T>().callNullable(result, &input, &BitsValue);
    }

private:
    static constexpr int32_t BitsValue = Bits;
};

template <typename T> using FlinkSha224Function = FlinkFixedShaFunction<224, T>;
template <typename T> using FlinkSha256Function = FlinkFixedShaFunction<256, T>;
template <typename T> using FlinkSha384Function = FlinkFixedShaFunction<384, T>;
template <typename T> using FlinkSha512Function = FlinkFixedShaFunction<512, T>;

template <typename T>
struct FlinkSha2Function {
    template <typename Length>
    bool call(std::string &result, std::string_view input, Length length)
    {
        // Flink's dynamic form requests SHA-<length> from MessageDigest, including SHA-1.
        if (length == 1) {
            return Sha1HexStringFunction<T>().callNullable(result, &input);
        }
        if (length == 224 || length == 256 || length == 384 || length == 512) {
            const auto bits = static_cast<int32_t>(length);
            return Sha2HexStringFunction<T>().callNullable(result, &input, &bits);
        }
        OMNI_THROW("SHA2", "Algorithm SHA-" + std::to_string(length) + " is not available");
    }
};

template <typename T>
struct FlinkAsciiFunction {
    void call(int32_t &result, const std::string_view &input)
    {
        result = 0;
        if (!input.empty()) {
            int32_t firstByte = static_cast<unsigned char>(input.front());
            result = firstByte < 128 ? firstByte : firstByte - 256;
        }
    }
};

template <typename T>
struct FlinkBooleanToStringFunction {
    void call(T &result, bool value)
    {
        result = value ? "TRUE" : "FALSE";
    }
};

template <typename T>
struct FlinkDecimalToStringFunction {
    void call(std::string &result, int64_t value, int32_t scale)
    {
        result = std::to_string(value);
        insertDecimalPoint(result, scale);
    }

    void call(std::string &result, const type::Decimal128 &value, int32_t scale)
    {
        result = value.ToString();
        insertDecimalPoint(result, scale);
    }

private:
    static void insertDecimalPoint(std::string &text, int32_t scale)
    {
        if (scale <= 0) {
            return;
        }
        const size_t sign = text.front() == '-' ? 1 : 0;
        const size_t fractionalDigits = static_cast<size_t>(scale);
        const size_t digits = text.size() - sign;
        if (digits <= fractionalDigits) {
            text.insert(sign, fractionalDigits - digits + 1, '0');
        }
        text.insert(text.size() - fractionalDigits, 1, '.');
    }
};

// Java string functions count UTF-16 code units. A truncated surrogate is
// encoded as '?' by Java's UTF-8 encoder.
inline void DecodeFlinkString(std::string &result, std::string_view utf16)
{
    result.clear();
    for (size_t offset = 0; offset < utf16.size(); offset += 2) {
        auto readUnit = [&](size_t pos) {
            return static_cast<uint16_t>(static_cast<unsigned char>(utf16[pos]))
                | (static_cast<uint16_t>(static_cast<unsigned char>(utf16[pos + 1])) << 8);
        };
        int32_t codePoint = readUnit(offset);
        if (codePoint >= 0xD800 && codePoint <= 0xDBFF) {
            int32_t low = offset + 2 < utf16.size() ? readUnit(offset + 2) : 0;
            if (low >= 0xDC00 && low <= 0xDFFF) {
                codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
                offset += 2;
            } else {
                codePoint = '?';
            }
        } else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF) {
            codePoint = '?';
        }
        AppendUtf8Codepoint(result, codePoint);
    }
}

template <bool Left, typename T>
struct FlinkUtf16PadFunction {
    bool call(std::string &result, const std::string_view &input, int64_t size, const std::string_view &pad)
    {
        if (size < 0 || pad.empty()) {
            return false;
        }
        if (size == 0 || static_cast<uint64_t>(size) > pad_detail::kPadMaxSize) {
            result.clear();
            return true;
        }
        if (IsAsciiString(input) && IsAsciiString(pad)) {
            return pad_detail::ComputePad<Left>(result, input, size, pad);
        }

        std::string encodedInput;
        std::string encodedPad;
        if (!encode_detail::EncodeUtf16LE(encodedInput, input) || !encode_detail::EncodeUtf16LE(encodedPad, pad)) {
            return false;
        }
        const auto bytes = static_cast<size_t>(size) * 2;
        if (encodedInput.size() >= bytes) {
            DecodeFlinkString(result, std::string_view(encodedInput).substr(0, bytes));
            return true;
        }
        size_t remaining = bytes - encodedInput.size();
        std::string padded;
        padded.reserve(bytes);
        if (!Left) {
            padded.append(encodedInput);
        }
        while (remaining > 0) {
            size_t chunk = std::min(remaining, encodedPad.size());
            padded.append(encodedPad, 0, chunk);
            remaining -= chunk;
        }
        if (Left) {
            padded.append(encodedInput);
        }
        DecodeFlinkString(result, padded);
        return true;
    }
};

template <typename T>
using FlinkUtf16LPadFunction = FlinkUtf16PadFunction<true, T>;

template <typename T>
using FlinkUtf16RPadFunction = FlinkUtf16PadFunction<false, T>;

template <typename T>
struct FlinkCharWidthFunction {
    bool call(std::string &result, const std::string_view &input, int32_t width)
    {
        return pad_detail::ComputePad<false>(result, input, width, " ");
    }
};

template <typename T>
struct FlinkOverlayFunction {
    bool call(std::string &result, const std::string_view &input, const std::string_view &replacement,
        int64_t position)
    {
        return overlay(result, input, replacement, position, std::nullopt);
    }

    bool call(std::string &result, const std::string_view &input, const std::string_view &replacement,
        int64_t position, int64_t length)
    {
        return overlay(result, input, replacement, position, static_cast<int32_t>(length));
    }

private:
    static bool overlay(std::string &result, std::string_view input, std::string_view replacement,
        int64_t position, std::optional<int32_t> length)
    {
        std::string base;
        std::string repl;
        if (!encode_detail::EncodeUtf16LE(base, input) || !encode_detail::EncodeUtf16LE(repl, replacement)) {
            return false;
        }
        if (position <= 0 || static_cast<size_t>(position) > base.size() / 2) {
            result.assign(input);
            return true;
        }
        const int64_t count = length ? *length : static_cast<int64_t>(repl.size() / 2);
        const auto start = static_cast<size_t>(position - 1) * 2;
        std::string overlaid = base.substr(0, start);
        overlaid.append(repl);
        if (count > 0 && position + count <= static_cast<int64_t>(base.size() / 2)) {
            overlaid.append(base, start + static_cast<size_t>(count) * 2);
        }
        DecodeFlinkString(result, overlaid);
        return true;
    }
};

} // namespace omniruntime::vectorization
