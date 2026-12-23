/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Vectorized Spark decimal division.
 */

#include "DecimalDivideFunction.h"

#include <memory>
#include <string>

#include "type/decimal_operations.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {

void DecimalDivideFunction::Apply(std::stack<vec::BaseVector*>& args, const type::DataTypePtr& outputType,
                                  vec::BaseVector*& result, op::ExecutionContext* context) const
{
    if (args.size() != 2) {
        OMNI_THROW("DecimalDivideFunction Error:", "divide requires exactly two arguments");
    }

    std::unique_ptr<vec::BaseVector> ownedRight(args.top());
    auto* right = ownedRight.get();
    args.pop();
    std::unique_ptr<vec::BaseVector> ownedLeft(args.top());
    auto* left = ownedLeft.get();
    args.pop();
    if (left == nullptr || right == nullptr || left->GetTypeId() != type::OMNI_DECIMAL64 ||
        right->GetTypeId() != type::OMNI_DECIMAL64 || outputType->GetId() != type::OMNI_DECIMAL64) {
        OMNI_THROW("DecimalDivideFunction Error:", "expected DECIMAL64, DECIMAL64 -> DECIMAL64");
    }

    const auto leftType = std::dynamic_pointer_cast<type::DecimalDataType>(left->GetDataType());
    const auto rightType = std::dynamic_pointer_cast<type::DecimalDataType>(right->GetDataType());
    const auto resultType = std::dynamic_pointer_cast<type::DecimalDataType>(outputType);
    if (leftType == nullptr || rightType == nullptr || resultType == nullptr) {
        OMNI_THROW("DecimalDivideFunction Error:", "decimal precision and scale metadata are required");
    }

    const int32_t size = context->GetResultRowSize();
    result = vec::VectorHelper::CreateFlatVector(type::OMNI_DECIMAL64, size);
    vec::VectorHelper::SetVectorDataType(result, outputType.get());
    auto* out = static_cast<vec::Vector<int64_t>*>(result);
    for (int32_t row = 0; row < size; ++row) {
        if (left->IsNull(row) || right->IsNull(row)) {
            result->SetNull(row);
            continue;
        }

        type::Decimal64<> divided;
        int32_t resultScale = resultType->GetScale();
        type::DecimalOperations::InternalDecimalDivide(
            type::Decimal64<>(vec::VectorHelper::GetValueFromVector<int64_t>(left, row)).SetScale(leftType->GetScale()),
            leftType->GetScale(), leftType->GetPrecision(),
            type::Decimal64<>(vec::VectorHelper::GetValueFromVector<int64_t>(right, row))
                .SetScale(rightType->GetScale()),
            rightType->GetScale(), rightType->GetPrecision(), divided, resultScale);
        divided.ReScale(resultScale);
        // Spark's non-ANSI decimal arithmetic yields NULL for divide-by-zero
        // and overflow.  Keep that behavior in the vectorized path.
        if (divided.IsOverflow(resultType->GetPrecision()) != type::OpStatus::SUCCESS) {
            result->SetNull(row);
        } else {
            out->SetValue(row, divided.GetValue());
        }
    }
}

} // namespace omniruntime::vectorization
