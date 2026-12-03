/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Conv function for vectorization framework - converts numbers between bases
 */

#pragma once

#include "util/compiler_util.h"
#include "vectorization/Status.h"
#include <string>
#include <string_view>
#include <cstdint>
#include <limits>
#include <cctype>

namespace omniruntime::vectorization {

template <typename T>
struct ConvFunction {
    static constexpr uint64_t kMaxUnsignedInt64 = 0xFFFFFFFFFFFFFFFF;
    static constexpr int kMinBase = 2;
    static constexpr int kMaxBase = 36;

    static bool checkInput(const std::string_view &input, int32_t fromBase, int32_t toBase)
    {
        if (input.empty()) {
            return false;
        }
        if (fromBase < kMinBase || fromBase > kMaxBase || toBase < -kMaxBase ||
            toBase > kMaxBase || (toBase > -kMinBase && toBase < kMinBase)) {
            return false;
        }
        return true;
    }

    static int32_t skipLeadingSpaces(const std::string_view &input)
    {
        int32_t i = 0;
        for (; i < static_cast<int32_t>(input.size()); i++) {
            if (input[i] != ' ') {
                break;
            }
        }
        return i;
    }

    static uint64_t toUnsigned(const std::string_view &input, int32_t start, int32_t fromBase)
    {
        const char *p = input.data() + start;
        const char *end = input.data() + input.size();
        if (p >= end) {
            return 0;
        }
        const auto base = static_cast<uint32_t>(fromBase);
        uint64_t unsignedValue = 0;
        bool any = false;
        while (p < end) {
            const unsigned char uc = static_cast<unsigned char>(*p);
            int digit = -1;
            if (uc >= '0' && uc <= '9') {
                digit = static_cast<int>(uc - '0');
            } else if (uc >= 'a' && uc <= 'z') {
                digit = static_cast<int>(uc - 'a' + 10);
            } else if (uc >= 'A' && uc <= 'Z') {
                digit = static_cast<int>(uc - 'A' + 10);
            } else {
                break;
            }
            if (digit >= fromBase) {
                break;
            }
            any = true;
            const auto ud = static_cast<uint64_t>(digit);
            if (unsignedValue > (std::numeric_limits<uint64_t>::max() - ud) / static_cast<uint64_t>(base)) {
                return kMaxUnsignedInt64;
            }
            unsignedValue = unsignedValue * static_cast<uint64_t>(base) + ud;
            ++p;
        }
        if (!any) {
            return 0;
        }
        return unsignedValue;
    }

    static void toUpperCase(char *buffer, int32_t size)
    {
        for (int32_t i = 0; i < size; i++) {
            buffer[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(buffer[i])));
        }
    }

    static void unsignedMagnitudeToBaseRightAligned(char *outEnd, uint64_t u, int base, char *&outBegin)
    {
        char *p = outEnd;
        if (u == 0) {
            *--p = '0';
            outBegin = p;
            return;
        }
        const auto b = static_cast<uint32_t>(base);
        while (u > 0) {
            const int d = static_cast<int>(u % b);
            u /= b;
            *--p = static_cast<char>(d < 10 ? '0' + d : 'a' + (d - 10));
        }
        outBegin = p;
    }

    ALWAYS_INLINE bool call(
        std::string &result,
        const std::string_view &input,
        const int32_t &fromBase,
        const int32_t &toBase)
    {

        if (!checkInput(input, fromBase, toBase)) {
            return false;
        }

        auto i = skipLeadingSpaces(input);
        if (i == static_cast<int32_t>(input.size())) {
            return false;
        }
        const bool isNegativeInput = (input[i] == '-');
        if (isNegativeInput) {
            ++i;
        }

        uint64_t value = toUnsigned(input, i, fromBase);
        if (value == 0) {
            result = "0";
            return true;
        }

        if (isNegativeInput && static_cast<int64_t>(value) > 0) {
            value = uint64_t{0} - value;
        }
        const bool negative = toBase < 0 && static_cast<int64_t>(value) < 0;
        if (negative) {
            value = uint64_t{0} - value;
        }

        const int base = toBase < 0 ? -toBase : toBase;
        // A 64-bit value has at most 64 binary digits, plus an optional sign.
        char digits[std::numeric_limits<uint64_t>::digits + 1];
        char *const end = digits + sizeof(digits);
        char *begin = end;
        unsignedMagnitudeToBaseRightAligned(end, value, base, begin);
        if (negative) {
            *--begin = '-';
        }
        result.assign(begin, end);
        if (base > 10) {
            toUpperCase(result.data(), static_cast<int32_t>(result.size()));
        }
        return true;
    }

    ALWAYS_INLINE bool callNullable(
        std::string &result,
        const std::string_view *input,
        const int32_t *fromBase,
        const int32_t *toBase)
    {
        if (input == nullptr || fromBase == nullptr || toBase == nullptr) {
            return false;
        }
        return call(result, *input, *fromBase, *toBase);
    }
};

}  