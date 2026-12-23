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

using Decimal128Product = Decimal128Wrapper<false>;

inline bool MultiplyDecimal128ToScale(const Decimal128Product &left,
    const Decimal128Product &right, int32_t rescaleFactor, Decimal128Product &result)
{
    int256_t product = int256_t(left.GetValue()) * int256_t(right.GetValue());
    int256_t divisor = rescaleFactor <= MAX_SCALE
        ? int256_t(TenOfScaleMultipliers[rescaleFactor])
        : int256_t(TenOfScaleMultipliers[MAX_SCALE]);
    for (int32_t i = MAX_SCALE; i < rescaleFactor; ++i) {
        divisor = divisor * int256_t(10);
    }
    int256_t quotient;
    int256_t remainder;
    int256_t::Divide(product, divisor, quotient, remainder);
    // Do not narrow an overflowing quotient to uint128_t. The truncation can
    // make the low bits look like a valid Decimal128 and hide Spark's
    // CheckOverflow result as a non-null value.
    if (quotient > int256_t(Decimal128Product::DECIMAL128_MAX_VALUE)) {
        return false;
    }
    if (rescaleFactor > 0 && remainder >= divisor / int256_t(2)) {
        quotient = quotient + int256_t(1);
        if (quotient > int256_t(Decimal128Product::DECIMAL128_MAX_VALUE)) {
            return false;
        }
    }
    result = Decimal128Product(quotient.ConvertTo<uint128_t>());
    auto leftCopy = left;
    auto rightCopy = right;
    if (leftCopy.IsNegative() != rightCopy.IsNegative()) {
        result.Negate();
    }
    return true;
}

// Decimal multiplication follows the same DecimalOperations paths as codegen
// (MulDec*ReScale in decimal_arithmetic_functions.cpp), including result scale
// and overflow rules aligned with Spark.
class DecimalMultiplyFunction : public VectorFunction {
public:
    DecimalMultiplyFunction(DataTypePtr leftType, DataTypePtr rightType, DataTypePtr resultType)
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
        const int32_t size = context->GetResultRowSize();

        const auto *leftDecimal = static_cast<const DecimalDataType *>(leftType.get());
        const auto *rightDecimal = static_cast<const DecimalDataType *>(rightType.get());
        const auto *outDecimal = static_cast<const DecimalDataType *>(outputType.get());
        const int32_t xScale = leftDecimal->GetScale();
        const int32_t xPrecision = leftDecimal->GetPrecision();
        const int32_t yScale = rightDecimal->GetScale();
        const int32_t yPrecision = rightDecimal->GetPrecision();
        const int32_t outScale = outDecimal->GetScale();
        const int32_t outPrecision = outDecimal->GetPrecision();

        const DataTypeId leftId = leftType->GetId();
        const DataTypeId rightId = rightType->GetId();
        const int32_t rescaleFactor = xScale + yScale - outScale;

        if (outputType->GetId() == OMNI_DECIMAL64) {
            result = VectorHelper::CreateFlatVector(OMNI_DECIMAL64, size);
            for (int32_t row = 0; row < size; ++row) {
                if (leftVec->IsNull(row) || rightVec->IsNull(row)) {
                    result->SetNull(row);
                    continue;
                }
                if (leftId == OMNI_DECIMAL64 && rightId == OMNI_DECIMAL64) {
                    const int64_t x = VectorHelper::GetValueFromVector<int64_t>(leftVec, row);
                    const int64_t y = VectorHelper::GetValueFromVector<int64_t>(rightVec, row);
                    Decimal64 product;
                    DecimalOperations::InternalDecimalMultiply(Decimal64(x).SetScale(xScale), xScale, xPrecision,
                        Decimal64(y).SetScale(yScale), yScale, yPrecision, product);
                    product.ReScale(outScale);
                    if (product.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
                        result->SetNull(row);
                        continue;
                    }
                    const int64_t outVal = product.GetValue();
                    VectorHelper::SetValue(result, row, &outVal);
                    continue;
                }
                Decimal128Product wideProduct;
                if (!MultiplyDecimal128Row(leftVec, rightVec, leftId, rightId, row, xScale, xPrecision, yScale,
                        yPrecision, outScale, rescaleFactor, wideProduct) ||
                    wideProduct.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
                    result->SetNull(row);
                    continue;
                }
                const int64_t outVal = static_cast<int64_t>(wideProduct.ToInt128());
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
            Decimal128Product product;
            if (!MultiplyDecimal128Row(leftVec, rightVec, leftId, rightId, row, xScale, xPrecision, yScale,
                    yPrecision, outScale, rescaleFactor, product)) {
                result->SetNull(row);
                continue;
            }
            if (product.IsOverflow(outPrecision) != OpStatus::SUCCESS) {
                result->SetNull(row);
                continue;
            }
            const Decimal128 outVal = product.ToDecimal128();
            VectorHelper::SetValue(result, row, &outVal);
        }
    }

private:
    static bool MultiplyDecimal128Row(BaseVector *leftVec, BaseVector *rightVec, DataTypeId leftId, DataTypeId rightId,
        int32_t row, int32_t xScale, int32_t xPrecision, int32_t yScale, int32_t yPrecision, int32_t outScale,
        int32_t rescaleFactor, Decimal128Product &product)
    {
        if (leftId == OMNI_DECIMAL64 && rightId == OMNI_DECIMAL64) {
            const int64_t x = VectorHelper::GetValueFromVector<int64_t>(leftVec, row);
            const int64_t y = VectorHelper::GetValueFromVector<int64_t>(rightVec, row);
            DecimalOperations::InternalDecimalMultiply(Decimal128Wrapper(x).SetScale(xScale), xScale, xPrecision,
                Decimal128Wrapper(y).SetScale(yScale), yScale, yPrecision, product);
            product.ReScale(outScale);
            return true;
        }
        if (leftId == OMNI_DECIMAL128 && rightId == OMNI_DECIMAL128) {
            const Decimal128 x = VectorHelper::GetValueFromVector<Decimal128>(leftVec, row);
            const Decimal128 y = VectorHelper::GetValueFromVector<Decimal128>(rightVec, row);
            if (rescaleFactor >= 0) {
                return MultiplyDecimal128ToScale(Decimal128Wrapper(x), Decimal128Wrapper(y), rescaleFactor, product);
            } else {
                DecimalOperations::InternalDecimalMultiply(Decimal128Wrapper(x).SetScale(xScale), xScale, xPrecision,
                    Decimal128Wrapper(y).SetScale(yScale), yScale, yPrecision, product);
                product.ReScale(outScale);
            }
            return true;
        }
        if (leftId == OMNI_DECIMAL64 && rightId == OMNI_DECIMAL128) {
            const int64_t x = VectorHelper::GetValueFromVector<int64_t>(leftVec, row);
            const Decimal128 y = VectorHelper::GetValueFromVector<Decimal128>(rightVec, row);
            if (rescaleFactor >= 0) {
                return MultiplyDecimal128ToScale(Decimal128Wrapper(x), Decimal128Wrapper(y), rescaleFactor, product);
            } else {
                DecimalOperations::InternalDecimalMultiply(Decimal128Wrapper(x).SetScale(xScale), xScale, xPrecision,
                    Decimal128Wrapper(y).SetScale(yScale), yScale, yPrecision, product);
                product.ReScale(outScale);
            }
            return true;
        }
        if (leftId == OMNI_DECIMAL128 && rightId == OMNI_DECIMAL64) {
            const Decimal128 x = VectorHelper::GetValueFromVector<Decimal128>(leftVec, row);
            const int64_t y = VectorHelper::GetValueFromVector<int64_t>(rightVec, row);
            if (rescaleFactor >= 0) {
                return MultiplyDecimal128ToScale(Decimal128Wrapper(x), Decimal128Wrapper(y), rescaleFactor, product);
            } else {
                DecimalOperations::InternalDecimalMultiply(Decimal128Wrapper(x).SetScale(xScale), xScale, xPrecision,
                    Decimal128Wrapper(y).SetScale(yScale), yScale, yPrecision, product);
                product.ReScale(outScale);
            }
            return true;
        }
        return false;
    }

    DataTypePtr leftType;
    DataTypePtr rightType;
    DataTypePtr resultType;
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
