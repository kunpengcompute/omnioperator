/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink SQL JSON_VALUE and JSON_QUERY vector functions.
 */

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {

class JsonValueFunction final : public VectorFunction {
public:
    void Apply(std::stack<vec::BaseVector *> &args, const type::DataTypePtr &outputType,
        vec::BaseVector *&result, op::ExecutionContext *context) const override;
};

struct JsonQueryStringFunction {
    bool call(std::string &result, std::string_view document, std::string_view path, int32_t wrapper,
        int32_t onEmpty, int32_t onError);
};

template <typename T>
using JsonQueryFunction = JsonQueryStringFunction;

} // namespace omniruntime::vectorization
