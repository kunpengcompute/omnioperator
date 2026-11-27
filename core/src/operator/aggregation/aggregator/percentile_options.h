/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#pragma once

#include <unordered_map>
#include <vector>

#include "type/data_type.h"

namespace omniruntime::op {
struct PercentileOptions {
    type::DataTypePtr valueType;
    std::vector<double> percentages;
    bool returnArray = false;
    bool reverse = false;
};

using PercentileOptionsByMeasure = std::unordered_map<size_t, PercentileOptions>;
} // namespace omniruntime::op
