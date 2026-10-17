/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
 * Description: Decimal divide vector function carrying full operand types
 */
#pragma once
#include <memory>
#include <stack>
#include "vectorization/VectorFunction.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"
#include "type/decimal_operations.h"
#include "util/debug.h"

namespace omniruntime {
namespace vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

// The generic DivideFunction template only sees raw unscaled values, so decimal
// division -- which needs both operand scales plus the result scale -- has no
// SimpleFunctionRegistry signature and BinaryExpr.vectorFunction stays nullptr.
// This specialized function is built from the full operand/result types instead.
// Division by zero and result overflow yield NULL, matching Spark decimal division.
class DecimalDivideFunction : public VectorFunction {
public:
    DecimalDivideFunction(DataTypePtr leftType, DataTypePtr rightType, DataTypePtr resultType)
        : leftType(std::move(leftType)), rightType(std::move(rightType)), resultType(std::move(resultType)) {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        std::unique_ptr<BaseVector> rightOwner(args.top());
        args.pop();
        std::unique_ptr<BaseVector> leftOwner(args.top());
        args.pop();
        auto *leftVec = leftOwner.get();
        auto *rightVec = rightOwner.get();
        int32_t size = context->GetResultRowSize();
        auto *leftDecimal = static_cast<DecimalDataType *>(leftType.get());
        auto *rightDecimal = static_cast<DecimalDataType *>(rightType.get());
        auto *outDecimal = static_cast<DecimalDataType *>(outputType.get());
        int32_t xScale = leftDecimal->GetScale();
        int32_t xPrecision = leftDecimal->GetPrecision();
        int32_t yScale = rightDecimal->GetScale();
        int32_t yPrecision = rightDecimal->GetPrecision();
        int32_t outScale = outDecimal->GetScale();
        int32_t outPrecision = outDecimal->GetPrecision();

        if (outputType->GetId() == OMNI_DECIMAL64) {
            result = VectorHelper::CreateFlatVector(OMNI_DECIMAL64, size);
            for (int32_t row = 0; row < size; ++row) {
                if (leftVec->IsNull(row) || rightVec->IsNull(row)) {
                    result->SetNull(row);
                    continue;
                }
                int64_t x = VectorHelper::GetValueFromVector<int64_t>(leftVec, row);
                int64_t y = VectorHelper::GetValueFromVector<int64_t>(rightVec, row);
                if (y == 0) {
                    result->SetNull(row);
                    continue;
                }
                Decimal64 out;
                int32_t rScale = outScale;
                DecimalOperations::InternalDecimalDivide(Decimal64(x).SetScale(xScale), xScale, xPrecision,
                    Decimal64(y).SetScale(yScale), yScale, yPrecision, out, rScale);
                if (out.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
                    result->SetNull(row);
                    continue;
                }
                int64_t outVal = out.GetValue();
                VectorHelper::SetValue(result, row, &outVal);
            }
            return;
        }

        result = VectorHelper::CreateFlatVector(OMNI_DECIMAL128, size);
        for (int32_t row = 0; row < size; ++row) {
            if (leftVec->IsNull(row) || rightVec->IsNull(row)) {
                result->SetNull(row);
                continue;
            }
            Decimal128 x = VectorHelper::GetValueFromVector<Decimal128>(leftVec, row);
            Decimal128 y = VectorHelper::GetValueFromVector<Decimal128>(rightVec, row);
            Decimal128Wrapper xWrapper(x);
            Decimal128Wrapper yWrapper(y);
            if (yWrapper.GetSignum() == 0) {
                result->SetNull(row);
                continue;
            }
            Decimal128Wrapper out;
            int32_t rScale = outScale;
            DecimalOperations::InternalDecimalDivide(xWrapper.SetScale(xScale), xScale, xPrecision,
                yWrapper.SetScale(yScale), yScale, yPrecision, out, rScale);
            if (out.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
                result->SetNull(row);
                continue;
            }
            Decimal128 outVal = out.ToDecimal128();
            VectorHelper::SetValue(result, row, &outVal);
        }
    }

private:
    DataTypePtr leftType;
    DataTypePtr rightType;
    DataTypePtr resultType;
};
}
}