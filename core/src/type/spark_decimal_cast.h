/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark floating point casts to unscaled Decimal64 and Decimal128.
 */
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <fmt/format.h>

namespace omniruntime {
inline constexpr auto kSparkDecimalPowers = [] {
    std::array<__int128, 39> powers{1};
    for (size_t i = 1; i < powers.size(); ++i) {
        powers[i] = powers[i - 1] * 10;
    }
    return powers;
}();

// Spark widens FLOAT to DOUBLE before converting to a decimal value.
template <typename T>
inline bool SparkFloatingToDecimal(double value, int precision, int scale, T &output)
{
    if (!std::isfinite(value) || precision < 1 || precision > (sizeof(T) == 8 ? 18 : 38) ||
        scale < 0 || scale > precision) {
        return false;
    }
    const auto limit = kSparkDecimalPowers[precision];
    const double magnitude = std::abs(value);
    if (scale <= 14) {
        const double scaled = magnitude * static_cast<double>(kSparkDecimalPowers[scale]);
        const double rounded = std::round(scaled);
        // Below 1e14 the combined decimal and multiply error is below 0.05.
        if (scaled < 1e14 && std::abs(scaled - rounded) < 0.45) {
            const auto units = static_cast<int64_t>(rounded);
            if (units >= limit) {
                return false;
            }
            output = value < 0 ? -units : units;
            return true;
        }
    }
    if (value == 0) {
        output = 0;
        return true;
    }
    // Dragonbox returns the shortest round-tripping decimal as two integers.
    const auto decimal = fmt::detail::dragonbox::to_decimal(magnitude);
    const int exponent = decimal.exponent + scale;
    __int128 result = decimal.significand;
    if (exponent >= 0) {
        if (exponent >= precision || result >= kSparkDecimalPowers[precision - exponent]) {
            return false;
        }
        result *= kSparkDecimalPowers[exponent];
    } else if (exponent < -17) {
        result = 0;
    } else {
        const auto divisor = static_cast<uint64_t>(kSparkDecimalPowers[-exponent]);
        result = (decimal.significand + divisor / 2) / divisor;
    }
    if (result >= limit) {
        return false;
    }
    output = static_cast<T>(value < 0 ? -result : result);
    return true;
}
} // namespace omniruntime
