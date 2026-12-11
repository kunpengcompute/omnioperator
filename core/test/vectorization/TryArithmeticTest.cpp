/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Unit tests for binary arithmetic vector functions
 */

#include <gtest/gtest.h>

#include <limits>
#include <memory>
#include <stack>
#include <tuple>
#include <vector>

#include "expression/expr_verifier.h"
#include "expression/expressions.h"
#include "type/data_type.h"
#include "vector/vector_helper.h"
#include "vectorization/ExprEval.h"
#include "vectorization/functions/TryArithmetic.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime;
using namespace omniruntime::expressions;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using ExpressionOperator = omniruntime::expressions::Operator;

namespace {

class TryArithmeticTest : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        RegisterFunctions::Register();
    }
};

template <typename T>
std::unique_ptr<BaseVector> EvaluatePrimitive(
    ExpressionOperator operation, DataTypeId typeId, const std::vector<T> &leftValues,
    const std::vector<T> &rightValues, int32_t nullRow = -1)
{
    const auto rowSize = static_cast<int32_t>(leftValues.size());
    auto *left = static_cast<Vector<T> *>(VectorHelper::CreateFlatVector(typeId, rowSize));
    auto *right = static_cast<Vector<T> *>(VectorHelper::CreateFlatVector(typeId, rowSize));
    for (int32_t row = 0; row < rowSize; ++row) {
        left->SetValue(row, leftValues[row]);
        left->SetNotNull(row);
        right->SetValue(row, rightValues[row]);
        right->SetNotNull(row);
    }
    if (nullRow >= 0) {
        left->SetNull(nullRow);
    }

    auto type = std::make_shared<DataType>(typeId);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    batch->Append(right);
    auto expression = std::make_unique<BinaryExpr>(operation,
        new FieldExpr(0, type), new FieldExpr(1, type), type);
    EXPECT_TRUE(expression->supportVectorized());
    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    ExprEval evaluator(batch.get(), &context);
    evaluator.Visit(*expression);
    return std::unique_ptr<BaseVector>(evaluator.GetResult());
}

TEST_F(TryArithmeticTest, PrimitiveValuesErrorsAndNulls)
{
    auto add = EvaluatePrimitive<int32_t>(ExpressionOperator::TRY_ADD, OMNI_INT,
        { 10, std::numeric_limits<int32_t>::max(), 1 }, { 20, 1, 1 }, 2);
    ASSERT_NE(add, nullptr);
    auto *addValues = static_cast<Vector<int32_t> *>(add.get());
    EXPECT_EQ(addValues->GetValue(0), 30);
    EXPECT_TRUE(add->IsNull(1));
    EXPECT_TRUE(add->IsNull(2));

    auto subtract = EvaluatePrimitive<int32_t>(ExpressionOperator::TRY_SUB, OMNI_INT,
        { std::numeric_limits<int32_t>::min() }, { 1 });
    ASSERT_NE(subtract, nullptr);
    EXPECT_TRUE(subtract->IsNull(0));

    auto multiply = EvaluatePrimitive<int64_t>(ExpressionOperator::TRY_MUL, OMNI_LONG,
        { std::numeric_limits<int64_t>::max() }, { 2 });
    ASSERT_NE(multiply, nullptr);
    EXPECT_TRUE(multiply->IsNull(0));

    auto divide = EvaluatePrimitive<double>(
        ExpressionOperator::TRY_DIV, OMNI_DOUBLE, { 10.0, 1.0 }, { 4.0, 0.0 });
    ASSERT_NE(divide, nullptr);
    auto *divideValues = static_cast<Vector<double> *>(divide.get());
    EXPECT_DOUBLE_EQ(divideValues->GetValue(0), 2.5);
    EXPECT_TRUE(divide->IsNull(1));
}

TEST_F(TryArithmeticTest, LegacyPrimitiveKeepsExistingPathAndTryUsesCheckedPath)
{
    const std::vector<int32_t> left = { std::numeric_limits<int32_t>::max() };
    const std::vector<int32_t> right = { 1 };
    auto legacy = EvaluatePrimitive<int32_t>(ExpressionOperator::ADD, OMNI_INT, left, right);
    auto tryResult = EvaluatePrimitive<int32_t>(
        ExpressionOperator::TRY_ADD, OMNI_INT, left, right);

    ASSERT_NE(legacy, nullptr);
    ASSERT_NE(tryResult, nullptr);
    EXPECT_EQ(static_cast<Vector<int32_t> *>(legacy.get())->GetValue(0),
        std::numeric_limits<int32_t>::min());
    EXPECT_TRUE(tryResult->IsNull(0));
}

TEST_F(TryArithmeticTest, LegacyImplementationRemainsAvailableBehindFactory)
{
    constexpr int32_t rowSize = 1;
    auto type = std::make_shared<DataType>(OMNI_INT);
    auto function = CreateBinaryArithmeticFunction(
        ArithmeticOp::ADD, ArithmeticEvalMode::LEGACY, type, type, type);
    ASSERT_NE(function, nullptr);

    auto *left = static_cast<Vector<int32_t> *>(VectorHelper::CreateFlatVector(OMNI_INT, rowSize));
    auto *right = static_cast<Vector<int32_t> *>(VectorHelper::CreateFlatVector(OMNI_INT, rowSize));
    left->SetValue(0, std::numeric_limits<int32_t>::max());
    left->SetNotNull(0);
    right->SetValue(0, 1);
    right->SetNotNull(0);

    std::stack<BaseVector *> arguments;
    arguments.push(left);
    arguments.push(right);
    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    BaseVector *rawResult = nullptr;
    function->Apply(arguments, type, rawResult, &context);
    std::unique_ptr<BaseVector> result(rawResult);

    ASSERT_NE(result, nullptr);
    EXPECT_EQ(static_cast<Vector<int32_t> *>(result.get())->GetValue(0),
        std::numeric_limits<int32_t>::min());
}

TEST_F(TryArithmeticTest, Decimal128OverflowBecomesNull)
{
    constexpr int32_t rowSize = 1;
    auto inputType = std::make_shared<Decimal128DataType>(38, 0);
    auto *left = static_cast<Vector<Decimal128> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
    auto *right = static_cast<Vector<Decimal128> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
    left->SetValue(0, Decimal128("99999999999999999999999999999999999999"));
    left->SetNotNull(0);
    right->SetValue(0, Decimal128("1"));
    right->SetNotNull(0);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    batch->Append(right);
    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    for (auto operation : { ExpressionOperator::TRY_ADD, ExpressionOperator::ADD }) {
        BinaryExpr expression(operation, new FieldExpr(0, inputType), new FieldExpr(1, inputType), inputType);
        ASSERT_TRUE(expression.supportVectorized());
        ExprEval evaluator(batch.get(), &context);
        evaluator.Visit(expression);
        std::unique_ptr<BaseVector> result(evaluator.GetResult());
        ASSERT_NE(result, nullptr);
        EXPECT_TRUE(result->IsNull(0));
    }
}

TEST_F(TryArithmeticTest, UsesLogicalDecimalTypesWithoutInputMetadata)
{
    constexpr int32_t rowSize = 2;
    auto inputType = std::make_shared<Decimal64DataType>(18, 0);
    auto outputType = std::make_shared<Decimal128DataType>(19, 0);
    auto *left = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_LONG, rowSize));
    auto *right = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_LONG, rowSize));
    const int64_t leftValues[rowSize] = { 999999999999999999LL, 10 };
    const int64_t rightValues[rowSize] = { 1, 20 };
    for (int32_t row = 0; row < rowSize; ++row) {
        left->SetValue(row, leftValues[row]);
        left->SetNotNull(row);
        right->SetValue(row, rightValues[row]);
        right->SetNotNull(row);
    }
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    batch->Append(right);
    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    for (auto operation : { ExpressionOperator::TRY_ADD, ExpressionOperator::ADD }) {
        BinaryExpr expression(operation, new FieldExpr(0, inputType), new FieldExpr(1, inputType), outputType);
        ASSERT_TRUE(expression.supportVectorized());
        ExprEval evaluator(batch.get(), &context);
        evaluator.Visit(expression);
        std::unique_ptr<BaseVector> result(evaluator.GetResult());
        ASSERT_NE(result, nullptr);
        auto *values = static_cast<Vector<Decimal128> *>(result.get());
        EXPECT_EQ(values->GetValue(0), Decimal128("1000000000000000000"));
        EXPECT_EQ(values->GetValue(1), Decimal128("30"));
        ASSERT_NE(result->GetDataType(), nullptr);
        EXPECT_EQ(*result->GetDataType(), *outputType);
    }
}

TEST_F(TryArithmeticTest, LegacyDecimalArithmeticInDateConditional)
{
    constexpr int32_t rowSize = 4;
    auto leftType = std::make_shared<Decimal64DataType>(8, 2);
    auto rightType = std::make_shared<Decimal64DataType>(5, 1);
    auto *right = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_LONG, rowSize));
    right->SetValue(0, 25);
    right->SetValue(1, 0);
    right->SetNull(2);
    right->SetValue(3, 25);
    auto *dates = new Vector<LargeStringContainer<std::string_view>>(rowSize);
    for (int32_t row = 0; row < rowSize; ++row) {
        dates->SetValue(row, row == 3 ? "2001-03-15" : "2001-03-16");
    }
    VectorBatch batch(rowSize);
    batch.Append(right);
    batch.Append(dates);
    ExecutionContext context;
    context.SetResultRowSize(rowSize);

    auto stringType = std::make_shared<VarcharDataType>();
    auto literal = [&](const char *text) { return new LiteralExpr(new std::string(text), stringType); };
    auto timestamp = [&](Expr *date) {
        return new FuncExpr("unix_timestamp",
            { date, literal("yyyy-MM-dd"), literal("Asia/Shanghai"), literal("CORRECTED") }, LongDataType::Instance());
    };
    const std::tuple<ExpressionOperator, int32_t, int32_t, int64_t> cases[] = {
        { ExpressionOperator::ADD, 9, 2, 1500 }, { ExpressionOperator::SUB, 9, 2, 1000 },
        { ExpressionOperator::MUL, 14, 3, 31250 }, { ExpressionOperator::DIV, 15, 8, 500000000 },
    };
    for (const auto &[operation, precision, scale, expected] : cases) {
        auto resultType = std::make_shared<Decimal64DataType>(precision, scale);
        auto *condition = new BinaryExpr(ExpressionOperator::GTE, timestamp(new FieldExpr(1, stringType)),
            timestamp(literal("2001-03-16")), BooleanDataType::Instance());
        Expr *rightOperand = new FieldExpr(0, rightType);
        if (operation == ExpressionOperator::SUB) {
            rightOperand = new CoalesceExpr(rightOperand, new LiteralExpr(int64_t { 0 }, rightType));
        }
        auto *arithmetic = new BinaryExpr(operation, new LiteralExpr(int64_t { 1250 }, leftType),
            rightOperand, resultType);
        IfExpr expression(condition, arithmetic, new LiteralExpr(int64_t { 0 }, resultType));
        ExprVerifier verifier;
        ASSERT_TRUE(verifier.VisitExpr(expression));
        ASSERT_TRUE(verifier.IsSupportVectorization());
        ASSERT_TRUE(expression.supportVectorized());
        ExprEval evaluator(&batch, &context);
        evaluator.Visit(expression);
        std::unique_ptr<BaseVector> result(evaluator.GetResult());
        ASSERT_NE(result, nullptr);
        ASSERT_FALSE(result->IsNull(0));
        auto *values = static_cast<Vector<int64_t> *>(result.get());
        EXPECT_EQ(values->GetValue(0), expected);
        EXPECT_EQ(result->IsNull(1), operation == ExpressionOperator::DIV);
        if (operation == ExpressionOperator::SUB) {
            ASSERT_FALSE(result->IsNull(2));
            EXPECT_EQ(values->GetValue(2), 1250);
        } else {
            EXPECT_TRUE(result->IsNull(2));
        }
        ASSERT_FALSE(result->IsNull(3));
        EXPECT_EQ(values->GetValue(3), 0);
    }
}

TEST_F(TryArithmeticTest, ExprEvalUsesLogicalTypeForDecimalCastOperand)
{
    constexpr int32_t rowSize = 1;
    auto leftType = std::make_shared<Decimal64DataType>(18, 0);
    auto decimalType = std::make_shared<Decimal128DataType>(38, 0);
    auto *left = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_LONG, rowSize));
    left->SetValue(0, 10);
    left->SetNotNull(0);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    for (auto operation : { ExpressionOperator::TRY_MUL, ExpressionOperator::MUL }) {
        auto *cast = new FuncExpr("CAST", { new LiteralExpr(int64_t { 3 }, LongDataType::Instance()) }, decimalType);
        BinaryExpr expression(operation, new FieldExpr(0, leftType), cast, decimalType);
        ASSERT_TRUE(expression.supportVectorized());
        ExprEval evaluator(batch.get(), &context);
        evaluator.Visit(expression);
        std::unique_ptr<BaseVector> result(evaluator.GetResult());
        ASSERT_NE(result, nullptr);
        ASSERT_FALSE(result->IsNull(0));
        EXPECT_EQ(static_cast<Vector<Decimal128> *>(result.get())->GetValue(0), Decimal128("30"));
        ASSERT_NE(result->GetDataType(), nullptr);
        EXPECT_EQ(*result->GetDataType(), *decimalType);
    }
}

} // namespace
