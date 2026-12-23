/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include "expression/expr_verifier.h"
#include "vectorization/ExprEval.h"
#include "vectorization/registration/Register.h"
#include "vector/vector_helper.h"

using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::expressions;
using namespace omniruntime::vectorization;
using namespace omniruntime::op;

namespace {
DataTypePtr DecimalType(int32_t precision, int32_t scale)
{
    if (precision <= 18) {
        return std::make_shared<Decimal64DataType>(precision, scale);
    }
    return std::make_shared<Decimal128DataType>(precision, scale);
}

void CheckMultiply(const DataTypePtr &leftType, const DataTypePtr &rightType, const DataTypePtr &outType,
    const std::vector<std::string> &left, const std::vector<std::string> &right,
    const std::vector<std::string> &expected)
{
    RegisterFunctions::RegisterAllFunctions("");
    auto batch = std::make_unique<VectorBatch>(left.size());
    auto append = [&](const DataTypePtr &type, const std::vector<std::string> &values) {
        auto *vector = VectorHelper::CreateFlatVector(type->GetId(), values.size());
        for (size_t i = 0; i < values.size(); ++i) {
            if (values[i] == "NULL") {
                vector->SetNull(i);
            } else if (type->GetId() == OMNI_DECIMAL64) {
                int64_t value = std::stoll(values[i]);
                VectorHelper::SetValue(vector, i, &value);
            } else {
                Decimal128 value(values[i]);
                VectorHelper::SetValue(vector, i, &value);
            }
        }
        batch->Append(vector);
    };
    append(leftType, left);
    append(rightType, right);
    BinaryExpr expr(omniruntime::expressions::Operator::MUL,
        new FieldExpr(0, leftType), new FieldExpr(1, rightType), outType);
    ASSERT_NE(expr.vectorFunction, nullptr);
    ExprVerifier verifier;
    verifier.VisitExpr(expr);
    ASSERT_TRUE(verifier.IsSupportVectorization());
    ExecutionContext context;
    context.SetResultRowSize(left.size());
    ExprEval eval(batch.get(), &context);
    eval.Visit(expr);
    std::unique_ptr<BaseVector> result(eval.GetResult());
    ASSERT_EQ(result->GetSize(), expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        if (expected[i] == "NULL") {
            EXPECT_TRUE(result->IsNull(i)) << i;
        } else {
            ASSERT_FALSE(result->IsNull(i)) << i;
            if (outType->GetId() == OMNI_DECIMAL64) {
                EXPECT_EQ(VectorHelper::GetValueFromVector<int64_t>(result.get(), i), std::stoll(expected[i]));
            } else {
                EXPECT_EQ(VectorHelper::GetValueFromVector<Decimal128>(result.get(), i), Decimal128(expected[i]));
            }
        }
    }
}
} // namespace

TEST(DecimalMultiplyTest, ProductionScaleAndHalfUpRounding)
{
    CheckMultiply(DecimalType(12, 2), DecimalType(12, 2), DecimalType(13, 2),
        {"6", "6", "6", "6", "NULL", "6"}, {"2000", "125", "-125", "124", "100", "NULL"},
        {"120", "8", "-8", "7", "NULL", "NULL"});
}

TEST(DecimalMultiplyTest, OverflowAfterRoundingAndScaleExpansion)
{
    CheckMultiply(DecimalType(5, 2), DecimalType(5, 2), DecimalType(3, 2),
        {"999", "999", "-999", "0"}, {"100", "101", "101", "99999"},
        {"999", "NULL", "NULL", "0"});
    CheckMultiply(DecimalType(3, 0), DecimalType(3, 0), DecimalType(5, 2),
        {"2", "999"}, {"3", "999"}, {"600", "NULL"});
}

TEST(DecimalMultiplyTest, WideIntermediateAndMixedStorage)
{
    CheckMultiply(DecimalType(38, 6), DecimalType(38, 6), DecimalType(38, 6),
        {"99999999999999999999999999999999999999"},
        {"99999999999999999999999999999999999999"}, {"NULL"});
    CheckMultiply(DecimalType(38, 20), DecimalType(38, 20), DecimalType(38, 2),
        {"100000000000000000000", "-100000000000000000000", "NULL"},
        {"100000000000000000000", "100000000000000000000", "100"}, {"100", "-100", "NULL"});
    CheckMultiply(DecimalType(38, 38), DecimalType(38, 38), DecimalType(38, 0),
        {"99999999999999999999999999999999999999"}, {"99999999999999999999999999999999999999"}, {"1"});
    CheckMultiply(DecimalType(12, 2), DecimalType(25, 2), DecimalType(38, 4),
        {"6"}, {"2000"}, {"12000"});
    CheckMultiply(DecimalType(25, 2), DecimalType(12, 2), DecimalType(13, 2),
        {"2000"}, {"6"}, {"120"});
}

TEST(DecimalMultiplyTest, ConstantOperandAndEmptyBatch)
{
    RegisterFunctions::RegisterAllFunctions("");
    BinaryExpr expr(omniruntime::expressions::Operator::MUL,
        new LiteralExpr(int64_t(6), DecimalType(12, 2)),
        new LiteralExpr(int64_t(2000), DecimalType(12, 2)), DecimalType(13, 2));
    ExecutionContext context;
    context.SetResultRowSize(3);
    ExprEval eval(&context);
    eval.Visit(expr);
    std::unique_ptr<BaseVector> result(eval.GetResult());
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(VectorHelper::GetValueFromVector<int64_t>(result.get(), i), 120);
    }
    CheckMultiply(DecimalType(12, 2), DecimalType(12, 2), DecimalType(13, 2), {}, {}, {});
}
