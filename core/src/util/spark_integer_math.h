/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark integer arithmetic shared by vector and codegen functions.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <type_traits>
#include <utility>

namespace omniruntime {
// Caller handles division by zero according to its null/error convention.
template <typename T>
inline T SparkPmodNonZero(T x, T divisor)
{
    static_assert(std::is_integral_v<T> && std::is_signed_v<T>);
    if (divisor == -1) {
        return 0; // MIN % -1 is undefined in C++.
    }
    const T remainder = x % divisor;
    if (remainder >= 0) {
        return remainder;
    }
    // Spark promotes byte/short to int and wraps int/long before the second remainder.
    using Promoted = decltype(+remainder);
    Promoted sum;
    if (__builtin_add_overflow(remainder, divisor, &sum)) {
        return static_cast<T>(sum % divisor);
    }
    return divisor > 0 ? static_cast<T>(sum) : remainder;
}
} // namespace omniruntime
