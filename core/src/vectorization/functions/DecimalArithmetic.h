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

// Decimal multiplication needs a wide intermediate before rounding to the
// declared result scale. Two precision-38 operands fit in a 256-bit integer.
class DecimalMultiplyFunction : public VectorFunction {
public:
    DecimalMultiplyFunction(DataTypePtr leftType, DataTypePtr rightType)
        : leftType(std::move(leftType)), rightType(std::move(rightType)) {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        std::unique_ptr<BaseVector> right(args.top());
        args.pop();
        std::unique_ptr<BaseVector> left(args.top());
        args.pop();
        const auto &outType = static_cast<const DecimalDataType &>(*outputType);
        int32_t scaleDelta = static_cast<const DecimalDataType &>(*leftType).GetScale() +
            static_cast<const DecimalDataType &>(*rightType).GetScale() - outType.GetScale();
        int256_t factor = PowerOfTen(std::abs(scaleDelta));
        int256_t limit = PowerOfTen(outType.GetPrecision());
        auto output = std::unique_ptr<BaseVector>(
            VectorHelper::CreateFlatVector(outputType->GetId(), context->GetResultRowSize()));
        for (int32_t row = 0; row < context->GetResultRowSize(); ++row) {
            if (left->IsNull(row) || right->IsNull(row)) {
                output->SetNull(row);
                continue;
            }
            int256_t product = Read(left.get(), row) * Read(right.get(), row);
            bool negative = product < 0;
            if (negative) {
                product.Negate();
            }
            if (scaleDelta > 0) {
                int256_t remainder = product % factor;
                product = product / factor;
                if (remainder >= factor / 2) {
                    product = product + 1;
                }
            } else if (scaleDelta < 0) {
                // Check before scaling so the intermediate cannot overflow.
                if (product > (limit - 1) / factor) {
                    output->SetNull(row);
                    continue;
                }
                product = product * factor;
            }
            if (product >= limit) {
                output->SetNull(row);
                continue;
            }
            int128_t value = static_cast<int128_t>(product.ConvertTo<uint128_t>());
            if (negative) {
                value = -value;
            }
            if (outputType->GetId() == OMNI_DECIMAL64) {
                int64_t unscaled = static_cast<int64_t>(value);
                VectorHelper::SetValue(output.get(), row, &unscaled);
            } else {
                Decimal128 unscaled(value);
                VectorHelper::SetValue(output.get(), row, &unscaled);
            }
        }
        result = output.release();
    }

private:
    static int256_t PowerOfTen(int32_t scale)
    {
        int256_t result = 1;
        for (int32_t i = 0; i < scale; ++i) {
            result = result * 10;
        }
        return result;
    }

    static int256_t Read(BaseVector *vector, int32_t row)
    {
        if (vector->GetTypeId() == OMNI_DECIMAL64) {
            return VectorHelper::GetValueFromVector<int64_t>(vector, row);
        }
        return VectorHelper::GetValueFromVector<Decimal128>(vector, row).ToInt128();
    }

    DataTypePtr leftType;
    DataTypePtr rightType;
};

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
