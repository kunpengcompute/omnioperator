/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: lower/upper SV-in / SV-out (materialized StringView output).
 *   Unlike substr/trim SV-out, lower/upper produce new content (case-converted bytes, not a
 *   sub-range of the input) — results are copied into the output vector's own string buffer via
 *   SetValue (inline <=12B, arena copy otherwise), same model as ConcatStringViewFunction. The
 *   actual Unicode-aware case-conversion logic is reused from LowerFunction/UpperFunction in
 *   String.h -- this class only handles StringView vector I/O around that existing logic.
 */

#pragma once

#include <stack>
#include <string_view>

#include "vector/vector.h"
#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

class LowerUpperStringViewFunction final : public VectorFunction {
public:
    enum class Kind {
        Lower,
        Upper
    };

    explicit LowerUpperStringViewFunction(Kind kind) : kind_(kind) {}

    void Apply(std::stack<BaseVector*>& args, const DataTypePtr& outputType, BaseVector*& result,
               ExecutionContext* context) const override;

private:
    static StringView GetStringValueFromVector(BaseVector* vec, int32_t row);

    Kind kind_;
};

} // namespace omniruntime::vectorization
