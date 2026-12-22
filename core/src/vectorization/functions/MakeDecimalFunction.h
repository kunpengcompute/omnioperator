/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Vectorized MakeDecimal (Spark cast-to-decimal) function
 */
#pragma once

#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {

class MakeDecimalFunction : public VectorFunction {
public:
    void Apply(std::stack<vec::BaseVector*>& args, const type::DataTypePtr& outputType, vec::BaseVector*& result,
               op::ExecutionContext* context) const override;
};

} // namespace omniruntime::vectorization
