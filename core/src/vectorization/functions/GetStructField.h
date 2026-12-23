/*
* Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: visitor class for expressions
 */

#pragma once
#include "../VectorFunction.h"
#include "../VectorReaders.h"

namespace omniruntime::vectorization {
class GetStructFieldFunction final : public ReadOnlyVectorFunction {
public:
    GetStructFieldFunction() : ReadOnlyVectorFunction(2) {}

    void ApplyBorrowed(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        op::ExecutionContext *context) const override;
};
}
