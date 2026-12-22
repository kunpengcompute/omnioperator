/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Vectorized MakeDecimal (Spark cast-to-decimal) function
 */

#include "MakeDecimalFunction.h"

#include <memory>

#include "Cast.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {

void MakeDecimalFunction::Apply(std::stack<vec::BaseVector*>& args, const type::DataTypePtr& outputType,
                                vec::BaseVector*& result, op::ExecutionContext* context) const
{
    vec::BaseVector* input = args.top();
    args.pop();

    // Spark's MakeDecimal is not a numeric CAST: its integral input is already an
    // unscaled decimal payload (for example, the Long result of partial/final SUM).
    // Routing LONG -> DECIMAL64 through CastFunction interprets the payload as a whole
    // number and applies the target scale again, multiplying a decimal(17,2) sum by 100.
    // Preserve the raw unscaled value and let the DecimalDataType carried by the plan
    // define its precision/scale at the Java boundary.
    if (input->GetTypeId() == type::OMNI_LONG && outputType->GetId() == type::OMNI_DECIMAL64) {
        std::unique_ptr<vec::BaseVector> ownedInput(input);
        const int32_t size = context->GetResultRowSize();
        // Reuse the result provided by ExprEval::Visit(UnaryExpr); allocating a
        // second vector here abandons the caller's original bare pointer.
        if (result == nullptr || result == input) {
            result = vec::VectorHelper::CreateFlatVector(type::OMNI_DECIMAL64, size);
        }
        auto* out = static_cast<vec::Vector<int64_t>*>(result);
        for (int32_t row = 0; row < size; ++row) {
            if (input->IsNull(row)) {
                result->SetNull(row);
            } else {
                out->SetValue(row, vec::VectorHelper::GetValueFromVector<int64_t>(input, row));
            }
        }
        return;
    }

    auto fromType = vec::VectorHelper::GetDataType(input);
    CastFunction cast(fromType, outputType);
    std::stack<vec::BaseVector*> castArgs;
    castArgs.push(input);
    cast.Apply(castArgs, outputType, result, context);
}

} // namespace omniruntime::vectorization
