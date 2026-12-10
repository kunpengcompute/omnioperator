/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Unit tests for binary arithmetic vector functions
 */

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <memory>
#include <stack>
#include <string>
#include <unordered_map>
#include <vector>

#include "expression/expressions.h"
#include "type/data_type.h"
#include "util/config/QueryConfig.h"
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
    auto expression = std::make_unique<BinaryExpr>(ExpressionOperator::TRY_ADD,
        new FieldExpr(0, inputType), new FieldExpr(1, inputType), inputType);
    ASSERT_TRUE(expression->supportVectorized());

    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    ExprEval evaluator(batch.get(), &context);
    evaluator.Visit(*expression);
    std::unique_ptr<BaseVector> result(evaluator.GetResult());

    ASSERT_NE(result, nullptr);
    EXPECT_TRUE(result->IsNull(0));
}

TEST_F(TryArithmeticTest, TryUsesLogicalDecimalTypesWithoutInputMetadata)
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
    auto expression = std::make_unique<BinaryExpr>(ExpressionOperator::TRY_ADD,
        new FieldExpr(0, inputType), new FieldExpr(1, inputType), outputType);
    ASSERT_TRUE(expression->supportVectorized());

    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    ExprEval evaluator(batch.get(), &context);
    evaluator.Visit(*expression);
    std::unique_ptr<BaseVector> result(evaluator.GetResult());

    auto legacyExpression = std::make_unique<BinaryExpr>(ExpressionOperator::ADD,
        new FieldExpr(0, inputType), new FieldExpr(1, inputType), outputType);
    auto legacyFunction = CreateBinaryArithmeticFunction(
        ArithmeticOp::ADD, ArithmeticEvalMode::LEGACY, inputType, inputType, outputType);
    EXPECT_NE(legacyFunction, nullptr);
    EXPECT_TRUE(legacyExpression->supportVectorized());

    ASSERT_NE(result, nullptr);
    auto *values = static_cast<Vector<Decimal128> *>(result.get());
    EXPECT_EQ(values->GetValue(0), Decimal128("1000000000000000000"));
    EXPECT_EQ(values->GetValue(1), Decimal128("30"));
    auto *resultType = dynamic_cast<DecimalDataType *>(result->GetDataType().get());
    ASSERT_NE(resultType, nullptr);
    EXPECT_EQ(resultType->GetPrecision(), 19);
    EXPECT_EQ(resultType->GetScale(), 0);
}

TEST_F(TryArithmeticTest, ExprEvalUsesLogicalTypeForDecimalCastOperand)
{
    constexpr int32_t rowSize = 1;
    auto decimalType = std::make_shared<Decimal128DataType>(38, 0);
    auto *left = static_cast<Vector<Decimal128> *>(
        VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
    left->SetValue(0, Decimal128("10"));
    left->SetNotNull(0);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    auto *cast = new FuncExpr("CAST",
        std::vector<Expr *> { new LiteralExpr(int64_t { 3 }, std::make_shared<DataType>(OMNI_LONG)) },
        decimalType);
    auto expression = std::make_unique<BinaryExpr>(ExpressionOperator::TRY_MUL,
        new FieldExpr(0, decimalType), cast, decimalType);
    ASSERT_TRUE(expression->supportVectorized());

    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    ExprEval evaluator(batch.get(), &context);
    evaluator.Visit(*expression);
    std::unique_ptr<BaseVector> result(evaluator.GetResult());

    ASSERT_NE(result, nullptr);
    EXPECT_EQ(static_cast<Vector<Decimal128> *>(result.get())->GetValue(0), Decimal128("30"));
    auto *resultType = dynamic_cast<DecimalDataType *>(result->GetDataType().get());
    ASSERT_NE(resultType, nullptr);
    EXPECT_EQ(resultType->GetPrecision(), 38);
    EXPECT_EQ(resultType->GetScale(), 0);
}

TEST_F(TryArithmeticTest, LegacyDecimal64ArithmeticVectorizes)
{
    auto inputType = std::make_shared<Decimal64DataType>(18, 0);
    auto outputType = std::make_shared<Decimal64DataType>(18, 0);
    struct Case {
        ExpressionOperator op;
        int64_t left;
        int64_t right;
        int64_t expected;
    };
    const Case cases[] = {
        { ExpressionOperator::ADD, 10, 20, 30 },
        { ExpressionOperator::SUB, 10, 20, -10 },
        { ExpressionOperator::MUL, 10, 20, 200 },
        { ExpressionOperator::DIV, 20, 5, 4 },
    };
    for (const auto &testCase : cases) {
        constexpr int32_t rowSize = 1;
        auto *left = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
        auto *right = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
        left->SetValue(0, testCase.left);
        left->SetNotNull(0);
        right->SetValue(0, testCase.right);
        right->SetNotNull(0);
        auto batch = std::make_unique<VectorBatch>(rowSize);
        batch->Append(left);
        batch->Append(right);
        auto expression = std::make_unique<BinaryExpr>(testCase.op,
            new FieldExpr(0, inputType), new FieldExpr(1, inputType), outputType);
        ASSERT_TRUE(expression->supportVectorized());

        ExecutionContext context;
        context.SetResultRowSize(rowSize);
        ExprEval evaluator(batch.get(), &context);
        evaluator.Visit(*expression);
        std::unique_ptr<BaseVector> result(evaluator.GetResult());

        ASSERT_NE(result, nullptr);
        EXPECT_FALSE(result->IsNull(0));
        EXPECT_EQ(static_cast<Vector<int64_t> *>(result.get())->GetValue(0), testCase.expected);
    }
}

TEST_F(TryArithmeticTest, LegacyDecimal128ArithmeticVectorizes)
{
    auto inputType = std::make_shared<Decimal128DataType>(38, 0);
    auto outputType = std::make_shared<Decimal128DataType>(38, 0);
    struct Case {
        ExpressionOperator op;
        const char *left;
        const char *right;
        const char *expected;
    };
    const Case cases[] = {
        { ExpressionOperator::ADD, "10", "20", "30" },
        { ExpressionOperator::SUB, "10", "20", "-10" },
        { ExpressionOperator::MUL, "10", "20", "200" },
        { ExpressionOperator::DIV, "20", "5", "4" },
    };
    for (const auto &testCase : cases) {
        constexpr int32_t rowSize = 1;
        auto *left = static_cast<Vector<Decimal128> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
        auto *right = static_cast<Vector<Decimal128> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
        left->SetValue(0, Decimal128(testCase.left));
        left->SetNotNull(0);
        right->SetValue(0, Decimal128(testCase.right));
        right->SetNotNull(0);
        auto batch = std::make_unique<VectorBatch>(rowSize);
        batch->Append(left);
        batch->Append(right);
        auto expression = std::make_unique<BinaryExpr>(testCase.op,
            new FieldExpr(0, inputType), new FieldExpr(1, inputType), outputType);
        ASSERT_TRUE(expression->supportVectorized());

        ExecutionContext context;
        context.SetResultRowSize(rowSize);
        ExprEval evaluator(batch.get(), &context);
        evaluator.Visit(*expression);
        std::unique_ptr<BaseVector> result(evaluator.GetResult());

        ASSERT_NE(result, nullptr);
        EXPECT_FALSE(result->IsNull(0));
        EXPECT_EQ(static_cast<Vector<Decimal128> *>(result.get())->GetValue(0), Decimal128(testCase.expected));
    }
}

TEST_F(TryArithmeticTest, LegacyDecimalOverflowFollowsOverflowAsNullConfig)
{
    auto inputType = std::make_shared<Decimal64DataType>(18, 0);
    auto outputType = std::make_shared<Decimal64DataType>(18, 0);
    auto buildBatch = []() {
        constexpr int32_t rowSize = 1;
        auto *left = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
        auto *right = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
        left->SetValue(0, 999999999999999999LL);
        left->SetNotNull(0);
        right->SetValue(0, 1);
        right->SetNotNull(0);
        auto batch = std::make_unique<VectorBatch>(rowSize);
        batch->Append(left);
        batch->Append(right);
        return batch;
    };

    {
        auto batch = buildBatch();
        auto expression = std::make_unique<BinaryExpr>(ExpressionOperator::ADD,
            new FieldExpr(0, inputType), new FieldExpr(1, inputType), outputType);
        ExecutionContext context;
        context.SetResultRowSize(1);
        ExprEval evaluator(batch.get(), &context);
        evaluator.Visit(*expression);
        std::unique_ptr<BaseVector> result(evaluator.GetResult());
        ASSERT_NE(result, nullptr);
        EXPECT_TRUE(result->IsNull(0));
    }
    {
        auto batch = buildBatch();
        auto expression = std::make_unique<BinaryExpr>(ExpressionOperator::ADD,
            new FieldExpr(0, inputType), new FieldExpr(1, inputType), outputType);
        ExecutionContext context;
        context.SetResultRowSize(1);
        context.SetConfig(config::QueryConfig(
            std::unordered_map<std::string, std::string>{ { "is_overflow_as_null", "false" } }));
        ExprEval evaluator(batch.get(), &context);
        EXPECT_ANY_THROW(evaluator.Visit(*expression));
    }
}

TEST_F(TryArithmeticTest, LegacyDecimalArithmeticInsideVectorizedFunctionChain)
{
    // Mirrors LN(ABS(c_decimal64_a) + 1.00): the decimal ADD is a legacy (non-TRY) operator
    // nested under vector-only functions (CAST / LN).
    constexpr int32_t rowSize = 1;
    auto decimal64Type = std::make_shared<Decimal64DataType>(18, 2);
    auto decimal128Type = std::make_shared<Decimal128DataType>(19, 2);
    auto doubleType = DoubleType();

    auto *decimal64 = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    auto *decimal128 = static_cast<Vector<Decimal128> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
    decimal64->SetValue(0, 100);                   // 1.00
    decimal64->SetNotNull(0);
    decimal128->SetValue(0, Decimal128("100"));    // 1.00
    decimal128->SetNotNull(0);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(decimal64);
    batch->Append(decimal128);

    auto *absExpr = new FuncExpr(
        "abs", std::vector<Expr *> { new FieldExpr(0, decimal64Type) }, decimal64Type);
    auto *addExpr = new BinaryExpr(ExpressionOperator::ADD, absExpr,
        new FieldExpr(1, decimal128Type), decimal128Type);
    auto *castExpr = new FuncExpr("CAST", std::vector<Expr *> { addExpr }, doubleType);
    auto expression = std::make_unique<FuncExpr>(
        "ln", std::vector<Expr *> { castExpr }, doubleType);
    ASSERT_TRUE(expression->supportVectorized());

    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    ExprEval evaluator(batch.get(), &context);
    evaluator.Visit(*expression);
    std::unique_ptr<BaseVector> result(evaluator.GetResult());

    ASSERT_NE(result, nullptr);
    EXPECT_FALSE(result->IsNull(0));
    EXPECT_NEAR(static_cast<Vector<double> *>(result.get())->GetValue(0), std::log(2.0), 1e-9);
}

TEST_F(TryArithmeticTest, BinaryArithmeticApplyAllowsExtraItemsOnEvalStack)
{
    // ExprEval uses a shared evaluation stack. When a binary arithmetic expression is evaluated as
    // a non-first argument (e.g. the value of LOG(base, value)), results of preceding arguments are
    // still on the stack. Apply must only pop its own two operands, not require the whole stack == 2.
    constexpr int32_t rowSize = 1;
    auto type = std::make_shared<Decimal64DataType>(18, 0);
    auto function = CreateBinaryArithmeticFunction(
        ArithmeticOp::ADD, ArithmeticEvalMode::LEGACY, type, type, type);
    ASSERT_NE(function, nullptr);

    auto *sentinel = VectorHelper::CreateFlatVector(OMNI_DOUBLE, rowSize);
    auto *left = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    auto *right = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    left->SetValue(0, 10);
    left->SetNotNull(0);
    right->SetValue(0, 20);
    right->SetNotNull(0);

    std::stack<BaseVector *> arguments;
    arguments.push(sentinel); // preceding sibling result already on the shared stack
    arguments.push(left);
    arguments.push(right);

    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    BaseVector *rawResult = nullptr;
    ASSERT_NO_THROW(function->Apply(arguments, type, rawResult, &context));
    std::unique_ptr<BaseVector> result(rawResult);

    ASSERT_EQ(arguments.size(), 1U);
    EXPECT_EQ(arguments.top(), sentinel);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(static_cast<Vector<int64_t> *>(result.get())->GetValue(0), 30);
    delete sentinel;
}

TEST_F(TryArithmeticTest, NestedDecimalArithmeticInTwoArgumentFunctionVectorizes)
{
    // Mirrors LOG(2, ABS(c_decimal64_a) + 1.00): the decimal ADD is the SECOND argument of a
    // two-argument function, so a preceding argument result already sits on the shared eval stack.
    constexpr int32_t rowSize = 1;
    auto decimal64Type = std::make_shared<Decimal64DataType>(18, 2);
    auto decimal128Type = std::make_shared<Decimal128DataType>(19, 2);
    auto doubleType = DoubleType();

    auto *decimal64 = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    auto *decimal128 = static_cast<Vector<Decimal128> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
    decimal64->SetValue(0, 100);                // 1.00
    decimal64->SetNotNull(0);
    decimal128->SetValue(0, Decimal128("100")); // 1.00
    decimal128->SetNotNull(0);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(decimal64);
    batch->Append(decimal128);

    auto *absExpr = new FuncExpr(
        "abs", std::vector<Expr *> { new FieldExpr(0, decimal64Type) }, decimal64Type);
    auto *addExpr = new BinaryExpr(ExpressionOperator::ADD, absExpr,
        new FieldExpr(1, decimal128Type), decimal128Type);
    auto *castExpr = new FuncExpr("CAST", std::vector<Expr *> { addExpr }, doubleType);
    auto expression = std::make_unique<FuncExpr>("flink_log",
        std::vector<Expr *> { new LiteralExpr(2.0, doubleType), castExpr }, doubleType);
    ASSERT_TRUE(expression->supportVectorized());

    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    ExprEval evaluator(batch.get(), &context);
    ASSERT_NO_THROW(evaluator.Visit(*expression));
    std::unique_ptr<BaseVector> result(evaluator.GetResult());

    ASSERT_NE(result, nullptr);
    EXPECT_FALSE(result->IsNull(0));
    // flink_log(2, 1.00 + 1.00) = ln(2) / ln(2) = 1
    EXPECT_NEAR(static_cast<Vector<double> *>(result.get())->GetValue(0), 1.0, 1e-9);
}

namespace {
config::QueryConfig FlinkCalcQueryConfig()
{
    return config::QueryConfig(std::unordered_map<std::string, std::string>{
        { "prefer_vectorization_expression", "true" },
        { "is_overflow_as_null", "false" },
        { "decimal_arithmetic_semantics", "flink" },
    });
}

std::unique_ptr<BaseVector> EvaluateDecimal128Flink(ExpressionOperator operation,
    const DataTypePtr &leftType, const DataTypePtr &rightType, const DataTypePtr &outputType,
    const std::vector<std::string> &leftValues, const std::vector<std::string> &rightValues)
{
    const auto rowSize = static_cast<int32_t>(leftValues.size());
    auto *left = static_cast<Vector<Decimal128> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
    auto *right = static_cast<Vector<Decimal128> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL128, rowSize));
    for (int32_t row = 0; row < rowSize; ++row) {
        left->SetValue(row, Decimal128(leftValues[row]));
        left->SetNotNull(row);
        right->SetValue(row, Decimal128(rightValues[row]));
        right->SetNotNull(row);
    }
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    batch->Append(right);

    auto expression = std::make_unique<BinaryExpr>(operation,
        new FieldExpr(0, leftType), new FieldExpr(1, rightType), outputType);
    EXPECT_TRUE(expression->supportVectorized());

    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    context.SetConfig(FlinkCalcQueryConfig());
    ExprEval evaluator(batch.get(), &context);
    evaluator.Visit(*expression);
    return std::unique_ptr<BaseVector>(evaluator.GetResult());
}
} // namespace

TEST_F(TryArithmeticTest, FlinkLegacyDecimalOverflowBecomesNull)
{
    constexpr int32_t rowSize = 1;
    auto type = std::make_shared<Decimal64DataType>(18, 0);
    auto *left = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    auto *right = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    left->SetValue(0, 999999999999999999LL);
    left->SetNotNull(0);
    right->SetValue(0, 1);
    right->SetNotNull(0);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    batch->Append(right);

    auto expression = std::make_unique<BinaryExpr>(ExpressionOperator::ADD,
        new FieldExpr(0, type), new FieldExpr(1, type), type);
    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    context.SetConfig(FlinkCalcQueryConfig());
    ExprEval evaluator(batch.get(), &context);
    ASSERT_NO_THROW(evaluator.Visit(*expression));
    std::unique_ptr<BaseVector> result(evaluator.GetResult());
    ASSERT_NE(result, nullptr);
    EXPECT_TRUE(result->IsNull(0));
}

TEST_F(TryArithmeticTest, FlinkLegacyDecimalDivideByZeroThrows)
{
    constexpr int32_t rowSize = 1;
    auto type = std::make_shared<Decimal64DataType>(18, 0);
    auto *left = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    auto *right = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    left->SetValue(0, 1);
    left->SetNotNull(0);
    right->SetValue(0, 0);
    right->SetNotNull(0);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    batch->Append(right);

    auto expression = std::make_unique<BinaryExpr>(ExpressionOperator::DIV,
        new FieldExpr(0, type), new FieldExpr(1, type), type);
    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    context.SetConfig(FlinkCalcQueryConfig());
    ExprEval evaluator(batch.get(), &context);
    EXPECT_ANY_THROW(evaluator.Visit(*expression));
}

TEST_F(TryArithmeticTest, SparkLikeVectorizedDecimalKeepsLegacySemantics)
{
    // Spark/JNI may also set prefer_vectorization_expression=true. Without the
    // explicit Flink marker the old semantics must stay: overflow is mapped by
    // is_overflow_as_null (false -> throw), not the Flink NULL rule.
    constexpr int32_t rowSize = 1;
    auto type = std::make_shared<Decimal64DataType>(18, 0);
    auto *left = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    auto *right = static_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_DECIMAL64, rowSize));
    left->SetValue(0, 999999999999999999LL);
    left->SetNotNull(0);
    right->SetValue(0, 1);
    right->SetNotNull(0);
    auto batch = std::make_unique<VectorBatch>(rowSize);
    batch->Append(left);
    batch->Append(right);

    auto expression = std::make_unique<BinaryExpr>(ExpressionOperator::ADD,
        new FieldExpr(0, type), new FieldExpr(1, type), type);
    ExecutionContext context;
    context.SetResultRowSize(rowSize);
    context.SetConfig(config::QueryConfig(std::unordered_map<std::string, std::string>{
        { "prefer_vectorization_expression", "true" },
        { "is_overflow_as_null", "false" },
        { "decimal_arithmetic_semantics", "spark" },
    }));
    ExprEval evaluator(batch.get(), &context);
    EXPECT_ANY_THROW(evaluator.Visit(*expression));
}

TEST_F(TryArithmeticTest, FlinkDecimalAddRoundsHalfUpAtResultScale)
{
    auto inputType = std::make_shared<Decimal128DataType>(38, 10);
    auto outputType = std::make_shared<Decimal128DataType>(38, 9);
    auto result = EvaluateDecimal128Flink(ExpressionOperator::ADD, inputType, inputType, outputType,
        { "10000000005" }, { "0" });
    ASSERT_NE(result, nullptr);
    EXPECT_FALSE(result->IsNull(0));
    // 1.0000000005 -> 1.000000001 at scale 9
    EXPECT_EQ(static_cast<Vector<Decimal128> *>(result.get())->GetValue(0),
        Decimal128("1000000001"));
}

TEST_F(TryArithmeticTest, FlinkDecimalAddLargeScaleAvoidsDoubleRounding)
{
    auto inputType = std::make_shared<Decimal128DataType>(38, 20);
    auto outputType = std::make_shared<Decimal128DataType>(38, 19);
    auto result = EvaluateDecimal128Flink(ExpressionOperator::ADD, inputType, inputType, outputType,
        { "100000000000000000005" }, { "000000000000000000005" });
    ASSERT_NE(result, nullptr);
    EXPECT_FALSE(result->IsNull(0));
    // Exact sum is 1.00000000000000000010; rounding once at scale 19 gives
    // 1.0000000000000000001 (not 1.0000000000000000002 from double rounding).
    EXPECT_EQ(static_cast<Vector<Decimal128> *>(result.get())->GetValue(0),
        Decimal128("10000000000000000001"));
}

TEST_F(TryArithmeticTest, FlinkDecimalDivideRoundsToResultScale)
{
    auto inputType = std::make_shared<Decimal128DataType>(38, 10);
    auto outputType = std::make_shared<Decimal128DataType>(38, 6);
    auto result = EvaluateDecimal128Flink(ExpressionOperator::DIV,
        inputType, inputType, outputType, { "10000000000" }, { "30000000000" });
    ASSERT_NE(result, nullptr);
    EXPECT_FALSE(result->IsNull(0));
    // 1 / 3 at result scale 6 -> 0.333333
    EXPECT_EQ(static_cast<Vector<Decimal128> *>(result.get())->GetValue(0),
        Decimal128("333333"));
}

TEST_F(TryArithmeticTest, FlinkDecimalMultiplyRoundsResult)
{
    auto inputType = std::make_shared<Decimal128DataType>(38, 10);
    auto outputType = std::make_shared<Decimal128DataType>(38, 6);
    // 1.0000005 * 1.0 = 1.0000005; at result scale 6 this is exactly a half-unit
    // (1000000.5), so HALF_UP must round away from zero to 1000001 (a truncating
    // implementation would produce 1000000). The negative row must mirror it.
    auto result = EvaluateDecimal128Flink(ExpressionOperator::MUL, inputType, inputType, outputType,
        { "10000005000", "-10000005000" }, { "10000000000", "10000000000" });
    ASSERT_NE(result, nullptr);
    auto *values = static_cast<Vector<Decimal128> *>(result.get());
    ASSERT_FALSE(values->IsNull(0));
    ASSERT_FALSE(values->IsNull(1));
    EXPECT_EQ(values->GetValue(0), Decimal128("1000001"));
    EXPECT_EQ(values->GetValue(1), Decimal128("-1000001"));
}

TEST_F(TryArithmeticTest, FlinkDecimalMultiplyOverflowBecomesNull)
{
    auto inputType = std::make_shared<Decimal128DataType>(38, 10);
    auto outputType = std::make_shared<Decimal128DataType>(38, 6);
    auto result = EvaluateDecimal128Flink(ExpressionOperator::MUL,
        inputType, inputType, outputType,
        { "99999999999999999999999999999999999999" },
        { "99999999999999999999999999999999999999" });
    ASSERT_NE(result, nullptr);
    EXPECT_TRUE(result->IsNull(0));
}

TEST_F(TryArithmeticTest, FlinkDecimalDivideOverflowBecomesNull)
{
    auto inputType = std::make_shared<Decimal128DataType>(38, 10);
    auto outputType = std::make_shared<Decimal128DataType>(38, 6);
    auto result = EvaluateDecimal128Flink(ExpressionOperator::DIV,
        inputType, inputType, outputType,
        { "99999999999999999999999999999999999999" }, { "1" });
    ASSERT_NE(result, nullptr);
    EXPECT_TRUE(result->IsNull(0));
}

} // namespace
