/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * OmniOperator is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

/*
 * Description: timezone util
 */

#ifndef OMNI_RUNTIME_COMMON_UTIL_H
#define OMNI_RUNTIME_COMMON_UTIL_H

#include <cmath>

namespace omniruntime::codegen::function {
static const int32_t ROUND_LONG_MIN_DECIMALS = -19;
static const int64_t ROUND_OVER_MAX_LONG = -8446744073709551616L;
static const int64_t ROUND_OVER_MIN_LONG = 8446744073709551616L;
static const int64_t ROUND_OVER_MEDIAN_LONG = 5000000000000000000L;

static int64_t LONG_POWERS_TABLE[] = {
    1L,                  // 0 / 10^0
    10L,                 // 1 / 10^1
    100L,                // 2 / 10^2
    1000L,               // 3 / 10^3
    10000L,              // 4 / 10^4
    100000L,             // 5 / 10^5
    1000000L,            // 6 / 10^6
    10000000L,           // 7 / 10^7
    100000000L,          // 8 / 10^8
    1000000000L,         // 9 / 10^9
    10000000000L,        // 10 / 10^10
    100000000000L,       // 11 / 10^11
    1000000000000L,      // 12 / 10^12
    10000000000000L,     // 13 / 10^13
    100000000000000L,    // 14 / 10^14
    1000000000000000L,   // 15 / 10^15
    10000000000000000L,  // 16 / 10^16
    100000000000000000L, // 17 / 10^17
    1000000000000000000L // 18 / 10^18
};

static inline int64_t RoundOperator(int64_t num, int32_t decimals)
{
    if (decimals >= 0) {
        return num;
    }
    if (decimals < ROUND_LONG_MIN_DECIMALS) {
        return 0;
    }
    if (decimals == ROUND_LONG_MIN_DECIMALS) {
        if (num < -ROUND_OVER_MEDIAN_LONG) {
            return ROUND_OVER_MIN_LONG;
        }
        if (num > ROUND_OVER_MEDIAN_LONG) {
            return ROUND_OVER_MAX_LONG;
        }
        return 0;
    }
    int64_t power = LONG_POWERS_TABLE[-decimals];
    int64_t base = (num / power) * power;
    int64_t remain = num % power;
    int64_t half = 2;
    if (std::abs(remain) >= power / half) {
        return base + (num < 0 ? -power : power);
    }
    return base;
}

static const int32_t ROUND_INT16_MIN_DECIMALS = -4;
static const int16_t ROUND_INT16_MAX = INT16_MAX;
static const int16_t ROUND_INT16_MIN = INT16_MIN;

static int64_t INT16_POWERS_TABLE[] = {
    1L,    // 0 / 10^0
    10L,   // 1 / 10^1
    100L,  // 2 / 10^2
    1000L, // 3 / 10^3
    10000L // 4 / 10^4
};

static inline int16_t RoundOperatorInt16(int16_t num, int32_t decimals)
{
    if (decimals >= 0) {
        return num;
    }
    if (decimals < ROUND_INT16_MIN_DECIMALS) {
        return 0;
    }
    int64_t power = INT16_POWERS_TABLE[-decimals];
    int64_t base = (num / power) * power;
    int64_t remain = num % power;
    int64_t half = 2;
    if (std::abs(remain) >= power / half) {
        int64_t result = base + (num < 0 ? -power : power);
        if (result > ROUND_INT16_MAX) {
            return ROUND_INT16_MAX;
        } else if (result < ROUND_INT16_MIN) {
            return ROUND_INT16_MIN;
        } else {
            return static_cast<int16_t>(result);
        }
    }
    int64_t result = base;
    if (result > ROUND_INT16_MAX) {
        return ROUND_INT16_MAX;
    } else if (result < ROUND_INT16_MIN) {
        return ROUND_INT16_MIN;
    } else {
        return static_cast<int16_t>(result);
    }
}

static const int32_t ROUND_INT8_MIN_DECIMALS = -2;
static const int8_t ROUND_INT8_MAX = INT8_MAX;
static const int8_t ROUND_INT8_MIN = INT8_MIN;

static int64_t INT8_POWERS_TABLE[] = {
    1L,  // 0 / 10^0
    10L, // 1 / 10^1
    100L // 2 / 10^2
};

static inline int8_t RoundOperatorInt8(int8_t num, int32_t decimals)
{
    if (decimals >= 0) {
        return num;
    }
    if (decimals < ROUND_INT8_MIN_DECIMALS) {
        return 0;
    }
    int64_t power = INT8_POWERS_TABLE[-decimals];
    int64_t base = (num / power) * power;
    int64_t remain = num % power;
    int64_t half = 2;
    if (std::abs(remain) >= power / half) {
        int64_t result = base + (num < 0 ? -power : power);
        if (result > ROUND_INT8_MAX) {
            return ROUND_INT8_MAX;
        } else if (result < ROUND_INT8_MIN) {
            return ROUND_INT8_MIN;
        } else {
            return static_cast<int8_t>(result);
        }
    }
    int64_t result = base;
    if (result > ROUND_INT8_MAX) {
        return ROUND_INT8_MAX;
    } else if (result < ROUND_INT8_MIN) {
        return ROUND_INT8_MIN;
    } else {
        return static_cast<int8_t>(result);
    }
}
} // namespace omniruntime::codegen::function

#endif // OMNI_RUNTIME_COMMON_UTIL_H
