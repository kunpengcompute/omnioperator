/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: registration of string functions whose Flink semantics differ from Spark's
 *
 * Kept apart from RegisterString.cpp so that adapting a Flink expression never touches the
 * Spark registrations. Names are prefixed with "flink_" and are emitted by RexNodeUtil's
 * simpleFunctionNameMap; overloads that only differ in their return type reuse the Spark name.
 * Flink-only functions that Spark does not provide keep their original names.
 */

#include <optional>
#include <string>
#include <unicode/locid.h>
#include <unicode/unistr.h>
#include "../functions/String.h"
#include "RegistrationHelpers.h"

namespace omniruntime::vectorization {
void RegisterSplitIndex(const std::string &prefix);
void RegisterCountChar(const std::string &prefix);

namespace {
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

    void call(std::string &result, const Decimal128 &value, int32_t scale)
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
void DecodeFlinkString(std::string &result, std::string_view utf16)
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
} // namespace

void RegisterFlinkStringFunctions(const std::string &prefix)
{
    for (auto input : {OMNI_VARCHAR, OMNI_CHAR}) {
        for (auto output : {OMNI_VARCHAR, OMNI_CHAR}) {
            RegisterFunction<Md5Function, std::string, std::string_view>(prefix + "flink_md5", {input}, output);
            RegisterFunction<Sha1HexStringFunction, std::string, std::string_view>(
                prefix + "flink_sha1", {input}, output);
            RegisterFunction<FlinkSha224Function, std::string, std::string_view>(
                prefix + "flink_sha224", {input}, output);
            RegisterFunction<FlinkSha256Function, std::string, std::string_view>(
                prefix + "flink_sha256", {input}, output);
            RegisterFunction<FlinkSha384Function, std::string, std::string_view>(
                prefix + "flink_sha384", {input}, output);
            RegisterFunction<FlinkSha512Function, std::string, std::string_view>(
                prefix + "flink_sha512", {input}, output);
        }
        const auto name = prefix + "flink_sha2";
        RegisterFunction<FlinkSha2Function, std::string, std::string_view, int8_t>(
            name, {input, OMNI_BYTE}, OMNI_VARCHAR);
        RegisterFunction<FlinkSha2Function, std::string, std::string_view, int16_t>(
            name, {input, OMNI_SHORT}, OMNI_VARCHAR);
        RegisterFunction<FlinkSha2Function, std::string, std::string_view, int32_t>(
            name, {input, OMNI_INT}, OMNI_VARCHAR);
        RegisterFunction<FlinkSha2Function, std::string, std::string_view, int64_t>(
            name, {input, OMNI_LONG}, OMNI_VARCHAR);
    }
    RegisterFunction<FlinkUpperFunction, std::string, std::string_view, std::string_view>(
        prefix + "flink_upper", {OMNI_VARCHAR, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUpperFunction, std::string, std::string_view, std::string_view>(
        prefix + "flink_upper", {OMNI_CHAR, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUpperFunction, std::string, std::string_view, std::string_view>(
        prefix + "flink_upper", {OMNI_CHAR, OMNI_VARCHAR}, OMNI_CHAR);
    RegisterFunction<FlinkLowerFunction, std::string, std::string_view, std::string_view>(
        prefix + "flink_lower", {OMNI_VARCHAR, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkLowerFunction, std::string, std::string_view, std::string_view>(
        prefix + "flink_lower", {OMNI_CHAR, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkLowerFunction, std::string, std::string_view, std::string_view>(
        prefix + "flink_lower", {OMNI_CHAR, OMNI_VARCHAR}, OMNI_CHAR);
    RegisterFunction<FlinkAsciiFunction, int32_t, std::string_view>(
        prefix + "flink_ascii", {OMNI_VARCHAR}, OMNI_INT);
    RegisterFunction<FlinkCharWidthFunction, std::string, std::string_view, int32_t>(
        prefix + "flink_char_width", {OMNI_CHAR, OMNI_INT}, OMNI_CHAR);
    RegisterFunction<FlinkBooleanToStringFunction, std::string, bool>(
        prefix + "flink_boolean_to_string", {OMNI_BOOLEAN}, OMNI_VARCHAR);
    RegisterFunction<FlinkDecimalToStringFunction, std::string, int64_t, int32_t>(
        prefix + "flink_decimal_to_string", {OMNI_DECIMAL64, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkDecimalToStringFunction, std::string, Decimal128, int32_t>(
        prefix + "flink_decimal_to_string", {OMNI_DECIMAL128, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkOverlayFunction, std::string, std::string_view, std::string_view, int32_t>(
        prefix + "flink_overlay", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkOverlayFunction, std::string, std::string_view, std::string_view, int32_t, int32_t>(
        prefix + "flink_overlay", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_INT, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkOverlayFunction, std::string, std::string_view, std::string_view, int64_t>(
        prefix + "flink_overlay", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_LONG}, OMNI_VARCHAR);
    RegisterFunction<FlinkOverlayFunction, std::string, std::string_view, std::string_view, int64_t, int32_t>(
        prefix + "flink_overlay", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_LONG, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkOverlayFunction, std::string, std::string_view, std::string_view, int32_t, int64_t>(
        prefix + "flink_overlay", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_INT, OMNI_LONG}, OMNI_VARCHAR);
    RegisterFunction<FlinkOverlayFunction, std::string, std::string_view, std::string_view, int64_t, int64_t>(
        prefix + "flink_overlay", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_LONG, OMNI_LONG}, OMNI_VARCHAR);

    // Flink FROM_BASE64(string) -> STRING: decoded bytes are interpreted as a UTF-8 string.
    // A VARCHAR-returning overload makes the result marshallable to RowData and matches the
    // signature RexNodeUtil emits (returnType=VARCHAR). Same UnBase64Function body as the
    // VARBINARY-returning Spark overload.
    RegisterFunction<UnBase64Function, std::string, std::string_view>(
        prefix + "unbase64", {OMNI_VARCHAR}, OMNI_VARCHAR);

    // Flink TO_BASE64 / BASE64(string) -> varchar
    // Encodes to Base64 WITHOUT MIME line wrapping (single continuous line, no CRLF),
    // aligned with Flink SQL TO_BASE64 (RFC 4648). Spark base64 emits CRLF every 76 chars.
    RegisterFunction<FlinkBase64Function, std::string, std::string_view>(
        prefix + "flink_base64", {OMNI_VARCHAR}, OMNI_VARCHAR);

    // Flink REPLACE (SqlFunctionUtils.replace -> Java String.replace): an empty search string
    // inserts the replacement around every character, where Spark returns the input unchanged.
    RegisterFunction<FlinkReplaceFunction, std::string, std::string_view, std::string_view, std::string_view>(
        prefix + "flink_replace", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_VARCHAR}, OMNI_VARCHAR);

    RegisterFunction<FlinkBinaryCastFunction, std::string, std::string_view, int32_t, int32_t>(
        prefix + "flink_binary_cast", {OMNI_VARBINARY, OMNI_INT, OMNI_INT}, OMNI_VARBINARY);
    RegisterFunction<FlinkBinaryCastFunction, std::string, std::string_view, int32_t, int32_t>(
        prefix + "flink_binary_cast", {OMNI_VARCHAR, OMNI_INT, OMNI_INT}, OMNI_VARBINARY);
    RegisterFunction<FlinkBinaryCastFunction, std::string, std::string_view, int32_t, int32_t>(
        prefix + "flink_binary_cast", {OMNI_CHAR, OMNI_INT, OMNI_INT}, OMNI_VARBINARY);

    // Flink SUBSTRING/SUBSTR (BinaryStringDataUtil.substringSQL): a negative length yields
    // NULL and an out-of-range negative position yields an empty string, where Spark yields
    // an empty string and a prefix respectively.
    RegisterFunction<FlinkSubstrFunction, std::string, std::string_view, int32_t>(
        prefix + "flink_substr", {OMNI_VARCHAR, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkSubstrFunction, std::string, std::string_view, int32_t, int32_t>(
        prefix + "flink_substr", {OMNI_VARCHAR, OMNI_INT, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkSubstrFunction, std::string, std::string_view, int32_t>(
        prefix + "flink_substr", {OMNI_CHAR, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkSubstrFunction, std::string, std::string_view, int32_t, int32_t>(
        prefix + "flink_substr", {OMNI_CHAR, OMNI_INT, OMNI_INT}, OMNI_VARCHAR);

    // Flink LOCATE(substring, string, start) -> integer
    // Differs from Spark locate only in that start == 0 is treated as start == 1
    // (Spark returns 0 for start < 1). Same body as LocateFunction otherwise.
    // Support all combinations of VARCHAR/CHAR string types with INT32 integer type.
    RegisterFunction<FlinkLocateFunction, int32_t, std::string_view, std::string_view, int32_t>(
        prefix + "flink_locate", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_INT}, OMNI_INT);
    RegisterFunction<FlinkLocateFunction, int32_t, std::string_view, std::string_view, int32_t>(
        prefix + "flink_locate", {OMNI_VARCHAR, OMNI_CHAR, OMNI_INT}, OMNI_INT);
    RegisterFunction<FlinkLocateFunction, int32_t, std::string_view, std::string_view, int32_t>(
        prefix + "flink_locate", {OMNI_CHAR, OMNI_VARCHAR, OMNI_INT}, OMNI_INT);
    RegisterFunction<FlinkLocateFunction, int32_t, std::string_view, std::string_view, int32_t>(
        prefix + "flink_locate", {OMNI_CHAR, OMNI_CHAR, OMNI_INT}, OMNI_INT);

    // Flink INITCAP(string) -> string
    // Capitalizes the first letter of each word; lowercases the rest.
    // Word boundaries are any non-alphanumeric characters (Flink SQL semantics),
    // where Spark initcap only treats whitespace as a word boundary.
    RegisterFunction<FlinkInitCapFunction, std::string, std::string_view>(
        prefix + "flink_initcap", {OMNI_VARCHAR}, OMNI_VARCHAR);

    // Flink LPAD (SqlFunctionUtils.lpad): a negative length or empty pad string
    // yields NULL, where Spark's "lpad" yields an empty string.
    RegisterFunction<FlinkUtf16LPadFunction, std::string, std::string_view, int64_t, std::string_view>(
        prefix + "flink_lpad", {OMNI_VARCHAR, OMNI_LONG, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16LPadFunction, std::string, std::string_view, int32_t, std::string_view>(
        prefix + "flink_lpad", {OMNI_VARCHAR, OMNI_INT, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16LPadFunction, std::string, std::string_view, int64_t, std::string_view>(
        prefix + "flink_lpad", {OMNI_CHAR, OMNI_LONG, OMNI_CHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16LPadFunction, std::string, std::string_view, int32_t, std::string_view>(
        prefix + "flink_lpad", {OMNI_CHAR, OMNI_INT, OMNI_CHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16LPadFunction, std::string, std::string_view, int64_t, std::string_view>(
        prefix + "flink_lpad", {OMNI_VARCHAR, OMNI_LONG, OMNI_CHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16LPadFunction, std::string, std::string_view, int32_t, std::string_view>(
        prefix + "flink_lpad", {OMNI_VARCHAR, OMNI_INT, OMNI_CHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16LPadFunction, std::string, std::string_view, int64_t, std::string_view>(
        prefix + "flink_lpad", {OMNI_CHAR, OMNI_LONG, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16LPadFunction, std::string, std::string_view, int32_t, std::string_view>(
        prefix + "flink_lpad", {OMNI_CHAR, OMNI_INT, OMNI_VARCHAR}, OMNI_VARCHAR);

    // Flink RPAD (SqlFunctionUtils.rpad): same NULL boundaries as flink_lpad.
    RegisterFunction<FlinkUtf16RPadFunction, std::string, std::string_view, int64_t, std::string_view>(
        prefix + "flink_rpad", {OMNI_VARCHAR, OMNI_LONG, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16RPadFunction, std::string, std::string_view, int32_t, std::string_view>(
        prefix + "flink_rpad", {OMNI_VARCHAR, OMNI_INT, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16RPadFunction, std::string, std::string_view, int64_t, std::string_view>(
        prefix + "flink_rpad", {OMNI_CHAR, OMNI_LONG, OMNI_CHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16RPadFunction, std::string, std::string_view, int32_t, std::string_view>(
        prefix + "flink_rpad", {OMNI_CHAR, OMNI_INT, OMNI_CHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16RPadFunction, std::string, std::string_view, int64_t, std::string_view>(
        prefix + "flink_rpad", {OMNI_VARCHAR, OMNI_LONG, OMNI_CHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16RPadFunction, std::string, std::string_view, int32_t, std::string_view>(
        prefix + "flink_rpad", {OMNI_VARCHAR, OMNI_INT, OMNI_CHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16RPadFunction, std::string, std::string_view, int64_t, std::string_view>(
        prefix + "flink_rpad", {OMNI_CHAR, OMNI_LONG, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkUtf16RPadFunction, std::string, std::string_view, int32_t, std::string_view>(
        prefix + "flink_rpad", {OMNI_CHAR, OMNI_INT, OMNI_VARCHAR}, OMNI_VARCHAR);

    // Spark has neither function. Keep the names RexNodeUtil already emits.
    RegisterSplitIndex(prefix);
    RegisterCountChar(prefix);
}
}
