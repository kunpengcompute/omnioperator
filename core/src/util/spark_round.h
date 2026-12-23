/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Floating point ROUND outside the safe double scaling range.
 */
#pragma once

#include "util/compiler_util.h"
#include <cmath>
#include <cstdint>
#include <limits>
#include <double-conversion/double-conversion.h>
#include <double-conversion/strtod.h>

namespace omniruntime {
inline bool IsExtremeRoundScale(int32_t scale)
{
    // The normal path skips |x| >= 2^53 at positive scales. 2^53 * 10^292 fits.
    return scale > 292 || scale < -308;
}

inline double RoundDecimalDigits(double value, int32_t scale)
{
    if (!std::isfinite(value)) {
        return value;
    }
    if (scale < -308 || value == 0) {
        return 0.0;
    }
    if (scale >= 324) {
        return value;
    }
    // Java spells the smallest subnormal as 4.9E-324, not 5E-324.
    if (std::abs(value) == std::numeric_limits<double>::denorm_min()) {
        return 0.0;
    }
    using Converter = double_conversion::DoubleToStringConverter;
    char digits[24];
    bool negative;
    int length;
    int point;
    Converter::DoubleToAscii(value, Converter::SHORTEST, 0, digits, sizeof(digits), &negative, &length, &point);
    int keep = point + scale;
    if (keep >= length) {
        return value;
    }
    if (keep < 0 || (keep == 0 && digits[0] < '5')) {
        return 0.0;
    }
    // HALF_UP on decimal digits avoids both overflowing pow(10, scale) and
    // rounding a binary approximation of a decimal tie in the wrong direction.
    int exponent = -scale;
    if (digits[keep] >= '5') {
        while (keep > 0 && digits[keep - 1] == '9') {
            --keep;
            ++exponent;
        }
        if (keep == 0) {
            digits[keep++] = '1';
        } else {
            ++digits[keep - 1];
        }
    }
    const double magnitude = double_conversion::Strtod({digits, keep}, exponent);
    return negative ? -magnitude : magnitude;
}
inline double RoundExtremeScale(double value, int32_t scale)
{
    if (scale > 292 && std::abs(value) >= 1e-275) {
        return value;
    }
    return RoundDecimalDigits(value, scale);
}

// For common scales the factor is an exact integer. Only a narrow interval
// around a half-integer needs the shortest decimal representation.
ALWAYS_INLINE double SparkRoundScaled(double value, int32_t scale, double factor)
{
    if (factor == 0.0) {
        return RoundDecimalDigits(value, scale);
    }
    const double scaled = scale < 0 ? value / factor : value * factor;
    const double rounded = std::round(scaled);
    if (std::abs(scaled) >= 1e15 || std::abs(scaled - rounded) >=
        0.5 - std::abs(scaled) * (2 * std::numeric_limits<double>::epsilon())) {
        return RoundDecimalDigits(value, scale);
    }
    if (rounded == 0) {
        return 0.0;
    }
    return scale < 0 ? rounded * factor : rounded / factor;
}

inline constexpr double kSparkRoundFactors[] = {
    1e0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7, 1e8, 1e9, 1e10, 1e11,
    1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19, 1e20, 1e21, 1e22};

ALWAYS_INLINE double SparkRoundFloating(double value, int32_t scale)
{
    if (scale == 0) {
        const double rounded = std::round(value);
        return rounded == 0 ? 0 : rounded;
    }
    if (static_cast<uint32_t>(scale) <= 22) {
        return SparkRoundScaled(value, scale, kSparkRoundFactors[scale]);
    }
    if (scale >= -22 && scale < 0) {
        return SparkRoundScaled(value, scale, kSparkRoundFactors[-scale]);
    }
    return IsExtremeRoundScale(scale) ? RoundExtremeScale(value, scale) : RoundDecimalDigits(value, scale);
}

template <typename T>
inline void SparkRoundBatch(const T *input, int32_t scale, T *out, int32_t size)
{
    if (scale == 0) {
        for (int32_t i = 0; i < size; ++i) {
            const T rounded = std::round(input[i]);
            out[i] = rounded == 0 ? 0 : rounded;
        }
    } else if (scale >= -22 && scale <= 22) {
        const double factor = kSparkRoundFactors[std::abs(scale)];
        for (int32_t i = 0; i < size; ++i) {
            out[i] = static_cast<T>(SparkRoundScaled(input[i], scale, factor));
        }
    } else {
        for (int32_t i = 0; i < size; ++i) {
            out[i] = static_cast<T>(SparkRoundFloating(input[i], scale));
        }
    }
}
} // namespace omniruntime
