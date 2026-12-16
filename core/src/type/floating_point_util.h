/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark SQL comparison and hash key semantics for non-null floating-point values.
 */
#pragma once

#include <cmath>
#include <limits>
#include <type_traits>

namespace omniruntime::type {
class FloatingPointUtil {
public:
    FloatingPointUtil() = delete;

    template <typename T>
    static bool IsNaN(T value) noexcept
    {
        static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>,
            "FloatingPointUtil requires float or double");
        return std::isnan(value);
    }

    // Hash and serialize equal keys identically. Keep the original payload for output columns.
    template <typename T>
    static T NormalizeForHash(T value) noexcept
    {
        if (IsNaN(value)) {
            return std::numeric_limits<T>::quiet_NaN();
        }
        return value == T(0) ? T(0) : value;
    }

    // Returns -1, 0 or 1 in ascending order. All NaNs compare equal and sort
    // after positive infinity. Native comparisons already treat both zeros as equal.
    template <typename T>
    static int Compare(T left, T right) noexcept
    {
        if (IsNaN(left)) {
            return IsNaN(right) ? 0 : 1;
        }
        if (IsNaN(right)) {
            return -1;
        }
        return (left > right) - (left < right);
    }

    template <typename T>
    static bool Equals(T left, T right) noexcept
    {
        return Compare(left, right) == 0;
    }

    template <typename T>
    static bool NotEquals(T left, T right) noexcept
    {
        return Compare(left, right) != 0;
    }

    template <typename T>
    static bool LessThan(T left, T right) noexcept
    {
        return Compare(left, right) < 0;
    }

    template <typename T>
    static bool LessThanOrEqual(T left, T right) noexcept
    {
        return Compare(left, right) <= 0;
    }

    template <typename T>
    static bool GreaterThan(T left, T right) noexcept
    {
        return Compare(left, right) > 0;
    }

    template <typename T>
    static bool GreaterThanOrEqual(T left, T right) noexcept
    {
        return Compare(left, right) >= 0;
    }
};
} // namespace omniruntime::type
