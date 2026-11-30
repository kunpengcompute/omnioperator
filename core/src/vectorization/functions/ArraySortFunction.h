/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark array_sort with an optional two-element comparator.
 */

#pragma once

#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {

class ArraySortFunction final : public VectorFunction {
public:
    explicit ArraySortFunction(bool hasComparator) : hasComparator_(hasComparator) {}

    void Apply(std::stack<vec::BaseVector *> &args, const type::DataTypePtr &outputType,
        vec::BaseVector *&result, op::ExecutionContext *context) const override;

private:
    const bool hasComparator_;
};

} // namespace omniruntime::vectorization
