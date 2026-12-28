/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#pragma once

#include <limits>
#include <string_view>
#include "type/decimal_operations.h"

namespace omniruntime::type {
namespace decimal_parse {
struct DecimalComponents {
    std::string_view wholeDigits;
    std::string_view fractionalDigits;
    int32_t exponent = 0;
    int8_t sign = 1;
};

inline std::string_view ExtractDigits(const char *s, size_t start, size_t size)
{
    size_t pos = start;
    for (; pos < size; ++pos) {
        if (s[pos] < '0' || s[pos] > '9') {
            break;
        }
    }
    return std::string_view(s + start, pos - start);
}

inline OpStatus ParseComponents(const char *s, size_t size, DecimalComponents &out)
{
    if (size == 0) {
        return OpStatus::FAIL;
    }

    size_t pos = 0;

    // Sign of the number.
    if (s[pos] == '-') {
        out.sign = -1;
        ++pos;
    } else if (s[pos] == '+') {
        out.sign = 1;
        ++pos;
    }

    // Extract the whole digits.
    out.wholeDigits = ExtractDigits(s, pos, size);
    pos += out.wholeDigits.size();
    if (pos == size) {
        return out.wholeDigits.empty() ? OpStatus::FAIL : OpStatus::SUCCESS;
    }

    // Optional dot (if given in fractional form).
    if (s[pos] == '.') {
        // Extract the fractional digits.
        ++pos;
        out.fractionalDigits = ExtractDigits(s, pos, size);
        pos += out.fractionalDigits.size();
    }

    if (out.wholeDigits.empty() && out.fractionalDigits.empty()) {
        return OpStatus::FAIL;
    }
    if (pos == size) {
        return OpStatus::SUCCESS;
    }
    if (s[pos] != 'e' && s[pos] != 'E') {
        return OpStatus::FAIL;
    }
    ++pos;
    const bool negative = pos < size && s[pos] == '-';
    if (negative || (pos < size && s[pos] == '+')) {
        ++pos;
    }
    if (pos == size) {
        return OpStatus::FAIL;
    }
    int64_t exponent = 0;
    for (; pos < size; ++pos) {
        if (s[pos] < '0' || s[pos] > '9') {
            return OpStatus::FAIL;
        }
        exponent = exponent * 10 + (s[pos] - '0');
        if (exponent > std::numeric_limits<int32_t>::max()) {
            return OpStatus::FAIL;
        }
    }
    out.exponent = static_cast<int32_t>(negative ? -exponent : exponent);
    return OpStatus::SUCCESS;
}

} // namespace decimal_parse

template <typename T>
OpStatus ParseDecimalRoundUp(std::string_view s, int toPrecision, int toScale, T &decimalValue)
{
    constexpr int maxPrecision = sizeof(T) == sizeof(int64_t) ? 18 : 38;
    if (toPrecision < 1 || toPrecision > maxPrecision) {
        return OpStatus::FAIL;
    }
    const auto start = s.find_first_not_of(" \t\n\r\f\v");
    if (start == std::string_view::npos) {
        return OpStatus::FAIL;
    }
    s = s.substr(start, s.find_last_not_of(" \t\n\r\f\v") - start + 1);
    decimal_parse::DecimalComponents parts;
    if (auto status = decimal_parse::ParseComponents(s.data(), s.size(), parts); status != OpStatus::SUCCESS) {
        return status;
    }

    // Index the original digits without the decimal point. The exponent moves
    // the rounding position, so even a very long mantissa needs only one round.
    const int64_t whole = parts.wholeDigits.size();
    const int64_t digits = whole + parts.fractionalDigits.size();
    const int64_t keep = whole + parts.exponent + toScale;
    auto digitAt = [&](int64_t i) {
        return i < whole ? parts.wholeDigits[i] : parts.fractionalDigits[i - whole];
    };
    int64_t first = 0;
    while (first < digits && digitAt(first) == '0') {
        ++first;
    }
    if (first == digits || keep < first) {
        decimalValue = 0;
        return OpStatus::SUCCESS;
    }
    if (keep - first > toPrecision) {
        return OpStatus::OP_OVERFLOW;
    }

    // At most 38 digits plus a possible carry fit in signed int128_t.
    int128_t magnitude = 0;
    for (int64_t i = first; i < keep; ++i) {
        magnitude = magnitude * 10 + (i < digits ? digitAt(i) - '0' : 0);
    }
    if (keep < digits && digitAt(keep) >= '5') {
        ++magnitude;
    }
    if (magnitude >= kPowersOfTen[toPrecision]) {
        return OpStatus::OP_OVERFLOW;
    }
    decimalValue = static_cast<T>(parts.sign < 0 ? -magnitude : magnitude);
    return OpStatus::SUCCESS;
}
} // namespace omniruntime::type
