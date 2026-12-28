/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark SQL comparison and hash key semantics for non-null floating-point values.
 */
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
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

    template <typename T>
    static auto HashBits(T value) noexcept
    {
        using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
        static_assert((std::is_same_v<T, float> || std::is_same_v<T, double>) &&
            std::numeric_limits<T>::is_iec559);
        Bits bits;
        std::memcpy(&bits, &value, sizeof(bits));
        // An ordered comparison excludes both zeros and NaNs from the common path.
        if (__builtin_expect(std::fabs(value) > T(0), true)) {
            return bits;
        }
        if (value == T(0)) {
            return Bits{0};
        }
        constexpr T nan = std::numeric_limits<T>::quiet_NaN();
        std::memcpy(&bits, &nan, sizeof(bits));
        return bits;
    }

    // Spark 3.2 array sets use boxed equality: canonical NaNs but distinct signed zeros.
    template <typename T>
    static auto ArrayKey(T value) noexcept
    {
        using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
        const T key = IsNaN(value) ? std::numeric_limits<T>::quiet_NaN() : value;
        Bits bits;
        std::memcpy(&bits, &key, sizeof(bits));
        return bits;
    }

    template <typename T>
    struct ArrayHash {
        std::size_t operator()(T value) const noexcept
        {
            return ArrayKey(value);
        }
    };

    template <typename T>
    struct ArrayEqual {
        bool operator()(T left, T right) const noexcept
        {
            return ArrayKey(left) == ArrayKey(right);
        }
    };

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
