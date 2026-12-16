/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2024. All rights reserved.
 * Description: Integer ROUND entry points for codegen
 */

#ifndef OMNI_RUNTIME_COMMON_UTIL_H
#define OMNI_RUNTIME_COMMON_UTIL_H

#include "util/spark_integer_math.h"

namespace omniruntime::codegen::function {
static inline int64_t RoundOperator(int64_t num, int32_t decimals)
{
    return SparkRoundInteger(num, decimals);
}

static inline int16_t RoundOperatorInt16(int16_t num, int32_t decimals)
{
    return SparkRoundInteger(num, decimals);
}

static inline int8_t RoundOperatorInt8(int8_t num, int32_t decimals)
{
    return SparkRoundInteger(num, decimals);
}
} // namespace omniruntime::codegen::function

#endif // OMNI_RUNTIME_COMMON_UTIL_H
