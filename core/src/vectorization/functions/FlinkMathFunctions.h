/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink-specific vectorized mathematical functions
 */

#pragma once

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>

#include "type/decimal_operations.h"
#include "util/compiler_util.h"
#include "util/omni_exception.h"
#include "vectorization/Status.h"
#include "codegen/functions/dtoa.h"

namespace omniruntime::vectorization {

template <typename T>
struct FlinkAtan2Function {
    ALWAYS_INLINE Status call(T &result, const T &y, const T &x)
    {
        result = std::atan2(y, x);
        return Status::OK();
    }
};

template <typename T>
struct FlinkSignFunction {
    ALWAYS_INLINE Status call(T &result, const T &value)
    {
        result = value == 0 || std::isnan(value) ? value : std::copysign(T{1}, value);
        return Status::OK();
    }
};

inline double FlinkDegrees(double radians)
{
    return radians * (180.0 / M_PI);
}

template <typename T>
struct FlinkDegreesFunction {
    ALWAYS_INLINE Status call(T &result, const T &radians)
    {
        result = FlinkDegrees(radians);
        return Status::OK();
    }
};

template <typename T>
struct FlinkDecimalToDoubleFunction {
    void call(double &result, int64_t value, int32_t scale)
    {
        // Flink DecimalDataUtils.doubleValue divides the compact unscaled value after conversion.
        result = static_cast<double>(value) / std::pow(10.0, scale);
    }

    void call(double &result, const type::Decimal128 &value, int32_t scale)
    {
        // The non-compact path converts the scaled decimal directly, avoiding double rounding.
        result = static_cast<double>(type::Decimal128Wrapper<>(value).SetScale(scale));
    }
};

template <typename T>
struct FlinkLogFunction {
    void call(double &result, double base, double value)
    {
        result = std::log(value) / std::log(base);
    }
};

template <typename T>
struct FlinkLog2Function {
    void call(double &result, double value)
    {
        result = std::log(value) / std::log(2.0);
    }
};

template <typename T>
struct FlinkLog10Function {
    void call(double &result, double value)
    {
        // Flink LOG10 uses Math.log10: 0 -> -Infinity, negative -> NaN (no null).
        result = std::log10(value);
    }
};
// Flink rounds the decimal representation produced by Double.toString using HALF_UP.
template <typename T>
struct FlinkRoundDoubleFunction {
    void call(double &result, double value)
    {
        call(result, value, 0);
    }

    void call(double &result, double value, int32_t scale)
    {
        if (!std::isfinite(value)) {
            OMNI_THROW("ROUND", "Cannot round a non-finite value");
        }
        if (value == 0) {
            result = 0;
            return;
        }

        auto digits = codegen::function::DoubleToString::DoubleToStringConverter(std::abs(value));
        int64_t exponent = 0;
        const auto scientific = digits.find('E');
        if (scientific != std::string::npos) {
            exponent = std::stoi(digits.substr(scientific + 1));
            digits.resize(scientific);
        }
        const auto point = digits.find('.');
        if (point != std::string::npos) {
            exponent -= static_cast<int64_t>(digits.size() - point - 1);
            digits.erase(point, 1);
        }

        const int64_t keep = static_cast<int64_t>(digits.size()) + exponent + scale;
        if (keep >= static_cast<int64_t>(digits.size())) {
            result = value;
            return;
        }
        if (keep < 0) {
            result = 0;
            return;
        }

        const auto count = static_cast<size_t>(keep);
        uint64_t rounded = count == 0 ? 0 : std::stoull(digits.substr(0, count));
        rounded += digits[count] >= '5';
        if (rounded == 0) {
            result = 0;
            return;
        }
        // strtod permits Infinity when the correctly rounded decimal exceeds DBL_MAX.
        const auto decimal = std::to_string(rounded) + 'e' + std::to_string(-static_cast<int64_t>(scale));
        result = std::copysign(std::strtod(decimal.c_str(), nullptr), value);
    }
};

} // namespace omniruntime::vectorization
