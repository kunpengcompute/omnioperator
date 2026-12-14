/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: FromUnixTime function for expression system
 */

#pragma once
#include <string>
#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {
void RegisterFromUnixTimeFunction(const std::string &name);

struct SparkTimestampParts {
    int64_t seconds;
    int32_t microsOfSecond;
};

SparkTimestampParts ConvertUnixSecondsToSparkTimestamp(int64_t unixSeconds);
}
