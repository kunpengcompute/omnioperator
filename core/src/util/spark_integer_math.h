/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark integer arithmetic shared by vector and codegen functions.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace omniruntime {
// Caller handles division by zero according to its null/error convention.
template <typename T>
inline T SparkPmodNonZero(T x, T divisor)
{
    static_assert(std::is_integral_v<T> && std::is_signed_v<T>);
    if (divisor == 0) {
        throw std::domain_error("PMOD requires a nonzero divisor");
    }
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

// Only BIGINT can reach half of 10^(digits10 + 1) among Spark integer types.
// Check the bound before negation so INT32_MIN is safe.
template <typename T>
inline constexpr int32_t kIntegerRoundDigits = std::numeric_limits<T>::digits10 + (sizeof(T) == 8 ? 1 : 0);

template <typename T>
using RoundMagnitude = std::conditional_t<(sizeof(T) <= 4), uint32_t, uint64_t>;

template <typename T>
inline constexpr auto kIntegerRoundPowers = [] {
    std::array<RoundMagnitude<T>, kIntegerRoundDigits<T> + 1> powers{1};
    for (std::size_t i = 1; i < powers.size(); ++i) {
        powers[i] = powers[i - 1] * 10;
    }
    return powers;
}();

template <typename T>
inline T RoundIntegerByPower(T value, RoundMagnitude<T> power)
{
    static_assert(std::is_signed_v<T> && std::is_integral_v<T> && sizeof(T) <= 8);
    if (power == 0) {
        throw std::invalid_argument("Integer ROUND requires a nonzero power of ten");
    }
    using U = RoundMagnitude<T>;
    // Unsigned magnitude handles MIN and the carry past MAX. Spark narrows
    // the HALF_UP result back to the input type, keeping the low bits.
    const U bits = static_cast<U>(value);
    const U magnitude = value < 0 ? U{0} - bits : bits;
    const U rounded = ((magnitude + power / 2) / power) * power;
    return static_cast<T>(value < 0 ? U{0} - rounded : rounded);
}

namespace detail {
[[noreturn]] inline void ThrowRoundUnderflow()
{
    throw std::underflow_error("ArithmeticException: Underflow");
}
} // namespace detail

template <typename T>
inline T SparkRoundInteger(T value, int32_t scale, const bool *nulls = nullptr, int32_t row = 0)
{
    if (scale >= 0) {
        return value;
    }
    if (scale < -kIntegerRoundDigits<T>) {
        // BigDecimal.setScale cannot represent the scale drop for nonzero integers.
        if (scale == std::numeric_limits<int32_t>::min() && (!nulls || !nulls[row]) && value != 0) {
            detail::ThrowRoundUnderflow();
        }
        return 0;
    }
    return RoundIntegerByPower(value, kIntegerRoundPowers<T>[-scale]);
}

namespace detail {
// One loop per meaningful negative scale. A constant divisor allows strength
// reduction even when the query supplies the scale at runtime.
template <typename T, std::size_t... I>
constexpr auto IntegerRoundLoops(std::index_sequence<I...>)
{
    using Loop = void (*)(const T *, T *, int32_t);
    return std::array<Loop, sizeof...(I)>{
        [](const T *input, T *output, int32_t size) {
            constexpr auto power = kIntegerRoundPowers<T>[I + 1];
            for (int32_t i = 0; i < size; ++i) {
                output[i] = RoundIntegerByPower(input[i], power);
            }
        }...};
}
} // namespace detail

template <typename T>
inline void SparkRoundIntegerBatch(const T *input, int32_t scale, T *output, int32_t size,
    const bool *nulls = nullptr)
{
    if (size <= 0) {
        return;
    }
    if (scale >= 0) {
        if (input != output) {
            std::copy_n(input, size, output);
        }
        return;
    }
    if (scale < -kIntegerRoundDigits<T>) {
        if (scale == std::numeric_limits<int32_t>::min()) {
            for (int32_t i = 0; i < size; ++i) {
                if ((!nulls || !nulls[i]) && input[i] != 0) {
                    detail::ThrowRoundUnderflow();
                }
            }
        }
        std::fill_n(output, size, T{0});
        return;
    }
    static constexpr auto loops = detail::IntegerRoundLoops<T>(std::make_index_sequence<kIntegerRoundDigits<T>>{});
    loops[-scale - 1](input, output, size);
}
} // namespace omniruntime
