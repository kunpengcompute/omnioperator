/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Vectorized Spark UnscaledValue function
 */

#include "UnscaledValueFunction.h"

#include <memory>
#include <string>

#include "vector/vector_helper.h"

namespace omniruntime::vectorization {

void UnscaledValueFunction::Apply(std::stack<vec::BaseVector*>& args, const type::DataTypePtr& outputType,
                                  vec::BaseVector*& result, op::ExecutionContext* context) const
{
    if (args.size() != 1) {
        OMNI_THROW("UnscaledValueFunction Error:", "UnscaledValue requires exactly one argument");
    }
    std::unique_ptr<vec::BaseVector> ownedInput(args.top());
    auto* input = ownedInput.get();
    args.pop();
    // A partial decimal aggregate carries its unscaled state as LONG.  Catalyst
    // still emits UnscaledValue around that attribute when it builds the next
    // aggregate stage, so the native vector boundary must accept both logical
    // DECIMAL64 and the physical LONG state.  Both representations contain the
    // identical 64-bit unscaled payload.
    if (input == nullptr || (input->GetTypeId() != type::OMNI_DECIMAL64 && input->GetTypeId() != type::OMNI_LONG) ||
        outputType->GetId() != type::OMNI_LONG) {
        const auto inputId = input == nullptr ? type::OMNI_NONE : input->GetTypeId();
        OMNI_THROW("UnscaledValueFunction Error:",
                   "expected DECIMAL64 or LONG -> LONG, actual input type=" + std::to_string(inputId) +
                       ", output type=" + std::to_string(outputType->GetId()));
    }

    const int32_t size = context->GetResultRowSize();
    // ExprEval::Visit(UnaryExpr) already supplies a flat result vector.  Keep
    // support for direct callers that pass nullptr without discarding it.
    if (result == nullptr || result == input) {
        result = vec::VectorHelper::CreateFlatVector(type::OMNI_LONG, size);
    }
    auto* out = static_cast<vec::Vector<int64_t>*>(result);
    for (int32_t row = 0; row < size; ++row) {
        if (input->IsNull(row)) {
            result->SetNull(row);
        } else {
            // DECIMAL64 and LONG have the same 64-bit physical storage; copy the
            // unscaled payload verbatim and preserve the input NULL bitmap.
            out->SetValue(row, vec::VectorHelper::GetValueFromVector<int64_t>(input, row));
        }
    }
}

} // namespace omniruntime::vectorization
