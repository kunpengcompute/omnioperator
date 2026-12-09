/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: RLike function implementation
 */

#pragma once
#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {
class RLikeFunction : public VectorFunction {
public:
    void Apply(std::stack<vec::BaseVector *> &args, const type::DataTypePtr &outputType,
               vec::BaseVector *&result, op::ExecutionContext *context) const override;
};
}
