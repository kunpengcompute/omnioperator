/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Sequence function implementation
 */

#pragma once

#include <stack>
#include <cstdint>
#include "vectorization/VectorFunction.h"
#include "vector/vector.h"
#include "vector/array_vector.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

/// SequenceFunction - Generates an array of elements from start to stop (inclusive),
/// incrementing by step (default +/-1).
/// sequence(start T, stop T) -> array<T>
/// sequence(start T, stop T, step T) -> array<T>  (numeric types only)
/// T can be byte/short/int/long/date/timestamp.
/// Spark semantics:
///   - any null argument -> null result row
///   - step defaults to +1 when start <= stop, -1 otherwise
///     (for timestamp the default step is one day in micros)
///   - step == 0 -> error
///   - direction mismatch -> empty array
///   - result length over MAX_SEQUENCE_LENGTH -> error
class SequenceFunction : public VectorFunction {
public:
    explicit SequenceFunction() {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override;

private:
    static constexpr int64_t MAX_SEQUENCE_LENGTH = 2147483632;

    template <typename T>
    void ProcessSequence(BaseVector *startVec, BaseVector *stopVec, BaseVector *stepVec,
        int64_t defaultStepAbs, BaseVector *&result, int32_t rowSize) const;

    void ProcessAllNull(int32_t numArgs, BaseVector *&result, int32_t rowSize) const;
};

} // namespace omniruntime::vectorization
