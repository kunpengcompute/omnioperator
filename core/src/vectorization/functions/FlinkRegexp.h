/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink REGEXP function
 */

#pragma once

#include <string_view>

namespace omniruntime::vectorization {

struct FlinkRegexpSearch {
    void call(bool &result, std::string_view text, std::string_view pattern);
};

template <typename T>
using FlinkRegexpFunction = FlinkRegexpSearch;

} // namespace omniruntime::vectorization
