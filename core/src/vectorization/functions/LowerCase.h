/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Shared UTF-8 case conversion for vectorized and generated expressions.
 */
#pragma once
#include <algorithm>
#include <cstring>
#include "util/compiler_util.h"
#include <string>
#include <string_view>
#include "UnicodeLower.h"
namespace omniruntime::vectorization {
/// Returns the Unicode code point of the first character in UTF-8 string (aligned with
/// Velox utf8proc_codepoint). Returns 0 if empty, -1 on invalid/incomplete UTF-8.
inline int32_t Utf8FirstCodepoint(const char* data, size_t size, int& byteLen) {
    if (size == 0) {
        byteLen = 0;
        return 0;
    }
    const unsigned char* u = reinterpret_cast<const unsigned char*>(data);
    unsigned char u0 = u[0];
    if (u0 <= 127) {
        byteLen = 1;
        return u0;
    }
    if (size < 2) {
        byteLen = 1;
        return -1;
    }
    unsigned char u1 = u[1];
    if (u0 >= 192 && u0 <= 223) {
        byteLen = 2;
        return (u0 - 192) * 64 + (u1 - 128);
    }
    if (u0 == 0xed && (u1 & 0xa0) == 0xa0) {
        byteLen = 1;
        return -1;  // surrogate U+D800..U+DFFF invalid in UTF-8
    }
    if (size < 3) {
        byteLen = 1;
        return -1;
    }
    unsigned char u2 = u[2];
    if (u0 >= 224 && u0 <= 239) {
        byteLen = 3;
        return (u0 - 224) * 4096 + (u1 - 128) * 64 + (u2 - 128);
    }
    if (size < 4) {
        byteLen = 1;
        return -1;
    }
    unsigned char u3 = u[3];
    if (u0 >= 240 && u0 <= 247) {
        byteLen = 4;
        return (u0 - 240) * 262144 + (u1 - 128) * 4096 + (u2 - 128) * 64 + (u3 - 128);
    }
    byteLen = 1;
    return -1;  // invalid lead byte
}

static ALWAYS_INLINE bool IsAsciiString(const std::string_view& input)
{
    constexpr uint64_t highBits = 0x8080808080808080ULL;
    size_t pos = 0;
    for (; input.size() - pos >= sizeof(uint64_t); pos += sizeof(uint64_t)) {
        uint64_t word;
        std::memcpy(&word, input.data() + pos, sizeof(word));
        if ((word & highBits) != 0) {
            return false;
        }
    }
    for (; pos < input.size(); ++pos) {
        if (static_cast<unsigned char>(input[pos]) >= 0x80) {
            return false;
        }
    }
    return true;
}

static ALWAYS_INLINE void AppendUtf8Codepoint(std::string& result, int32_t codePoint)
{
    if (codePoint <= 0x7F) {
        result.push_back(static_cast<char>(codePoint));
    } else if (codePoint <= 0x7FF) {
        result.push_back(static_cast<char>(0xC0 | (codePoint >> 6)));
        result.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else if (codePoint <= 0xFFFF) {
        result.push_back(static_cast<char>(0xE0 | (codePoint >> 12)));
        result.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        result.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    } else {
        result.push_back(static_cast<char>(0xF0 | (codePoint >> 18)));
        result.push_back(static_cast<char>(0x80 | ((codePoint >> 12) & 0x3F)));
        result.push_back(static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F)));
        result.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
    }
}

static ALWAYS_INLINE size_t PreviousUtf8Start(const std::string_view& input, size_t pos)
{
    size_t prev = pos - 1;
    while (prev > 0 && (static_cast<unsigned char>(input[prev]) & 0xC0) == 0x80) {
        --prev;
    }
    return prev;
}

static ALWAYS_INLINE bool IsCasedCodepoint(int32_t codePoint)
{
    if ((codePoint >= 'A' && codePoint <= 'Z') || (codePoint >= 'a' && codePoint <= 'z')) {
        return true;
    }
    if ((codePoint >= 0x00C0 && codePoint <= 0x02AF) || (codePoint >= 0x0370 && codePoint <= 0x03FF) ||
        (codePoint >= 0x0400 && codePoint <= 0x052F) || (codePoint >= 0x1D2C && codePoint <= 0x1D61) ||
        (codePoint >= 0x2160 && codePoint <= 0x217F) || (codePoint >= 0x24B6 && codePoint <= 0x24E9)) {
        return true;
    }
    return codePoint == 0x0345;
}

static ALWAYS_INLINE bool IsCaseIgnorableCodepoint(int32_t codePoint)
{
    if ((codePoint >= 0x0300 && codePoint <= 0x036F) || (codePoint >= 0xFE00 && codePoint <= 0xFE0F)) {
        return true;
    }
    switch (codePoint) {
    case 0x0027:
    case 0x002E:
    case 0x00B7:
    case 0x0387:
    case 0x05F4:
    case 0x2018:
    case 0x2019:
    case 0x2024:
    case 0x2027:
    case 0xFE13:
    case 0xFE52:
    case 0xFE55:
    case 0xFF07:
    case 0xFF0E:
    case 0xFF1A:
        return true;
    default:
        return false;
    }
}

static ALWAYS_INLINE bool HasCasedBefore(const std::string_view& input, size_t sigmaStart)
{
    size_t pos = sigmaStart;
    while (pos > 0) {
        size_t prev = PreviousUtf8Start(input, pos);
        int byteLen = 0;
        int32_t cp = Utf8FirstCodepoint(input.data() + prev, pos - prev, byteLen);
        if (cp < 0) {
            return false;
        }
        if (IsCasedCodepoint(cp)) {
            return true;
        }
        if (!IsCaseIgnorableCodepoint(cp)) {
            return false;
        }
        pos = prev;
    }
    return false;
}

static ALWAYS_INLINE bool HasCasedAfter(const std::string_view& input, size_t pos)
{
    while (pos < input.size()) {
        int byteLen = 0;
        int32_t cp = Utf8FirstCodepoint(input.data() + pos, input.size() - pos, byteLen);
        if (cp < 0 || byteLen <= 0) {
            return false;
        }
        if (IsCasedCodepoint(cp)) {
            return true;
        }
        if (!IsCaseIgnorableCodepoint(cp)) {
            return false;
        }
        pos += static_cast<size_t>(byteLen);
    }
    return false;
}

static ALWAYS_INLINE bool IsFinalGreekSigma(const std::string_view& input, size_t sigmaStart, size_t afterSigma)
{
    return HasCasedBefore(input, sigmaStart) && !HasCasedAfter(input, afterSigma);
}

/// lower function
/// lower(string) -> string
/// Converts the input string to lowercase. Keeps an ASCII fast path and handles
/// Spark/Velox UTF-8 cases required by lower, including Greek pi and final sigma.
/// Empty string returns empty string. NULL input yields NULL output.
template <typename T>
struct LowerFunction {
    ALWAYS_INLINE bool call(std::string& result, const std::string_view& input)
    {
        if (IsAsciiString(input)) {
            result.resize(input.size());
            for (size_t i = 0; i < input.size(); ++i) {
                unsigned char c = static_cast<unsigned char>(input[i]);
                result[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : input[i];
            }
            return true;
        }

        return ConvertUnicode(result, input);
    }

    static NO_INLINE bool ConvertUnicode(std::string &result, std::string_view input)
    {
        result.clear();
        result.reserve(input.size() * 2);
        size_t pos = 0;
        while (pos < input.size()) {
            int byteLen = 0;
            int32_t codePoint = Utf8FirstCodepoint(input.data() + pos, input.size() - pos, byteLen);
            if (codePoint < 0 || byteLen <= 0) {
                result.append(input.data() + pos, input.size() - pos);
                return true;
            }

            size_t nextPos = pos + static_cast<size_t>(byteLen);
            if (codePoint == 0x0130) {
                result.append("i\xCC\x87", 3);
            } else if (codePoint == 0x03A3) {
                AppendUtf8Codepoint(result, IsFinalGreekSigma(input, pos, nextPos) ? 0x03C2 : 0x03C3);
            } else {
                const auto lower = codePoint < 128 ? (codePoint >= 'A' && codePoint <= 'Z' ? codePoint + 32 : codePoint)
                                                   : unicode::Map(codePoint, unicode::Lower, codePoint);
                AppendUtf8Codepoint(result, lower);
            }
            pos = nextPos;
        }
        return true;
    }

    ALWAYS_INLINE bool callNullable(std::string& result, const std::string_view* input)
    {
        if (input == nullptr) {
            return false;
        }
        return call(result, *input);
    }
};

} // namespace omniruntime::vectorization
