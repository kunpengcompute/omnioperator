/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#ifndef OMNI_RUNTIME_SPARK_FLOATING_POINT_H
#define OMNI_RUNTIME_SPARK_FLOATING_POINT_H

#include <cmath>
#include <limits>

namespace omniruntime {

// Spark SQL treats both zeros as equal and NaN as equal to NaN and above all numbers.
template <typename T>
inline int CompareSparkFloatingPoint(T left, T right)
{
    if (left == right) {
        return 0;
    }
    if (left < right) {
        return -1;
    }
    if (left > right) {
        return 1;
    }
    return std::isnan(left) ? (std::isnan(right) ? 0 : 1) : -1;
}

template <typename T>
inline T NormalizeSparkFloatingPoint(T value)
{
    if (std::isnan(value)) {
        return std::numeric_limits<T>::quiet_NaN();
    }
    return value == T{0} ? T{0} : value;
}

} // namespace omniruntime

#endif
