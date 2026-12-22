/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Vectorized Spark decimal division.
 */

#pragma once

#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {

// Spark's decimal divide carries precision and scale in the vectors' physical
// DataType.  The generic integral DivideFunction cannot be used for DECIMAL64:
// it would divide the unscaled payloads and lose Spark's result scale.
class DecimalDivideFunction final : public VectorFunction {
public:
    void Apply(std::stack<vec::BaseVector*>& args, const type::DataTypePtr& outputType, vec::BaseVector*& result,
               op::ExecutionContext* context) const override;
};

} // namespace omniruntime::vectorization
