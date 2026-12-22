/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Vectorized Spark UnscaledValue function
 */
#pragma once

#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {

// Spark's UnscaledValue exposes the stored integer payload of a decimal.  It is
// deliberately not a numeric cast: changing scale here would corrupt SUM input.
class UnscaledValueFunction : public VectorFunction {
public:
    void Apply(std::stack<vec::BaseVector*>& args, const type::DataTypePtr& outputType, vec::BaseVector*& result,
               op::ExecutionContext* context) const override;
};

} // namespace omniruntime::vectorization
