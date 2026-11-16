/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Array aggregate lambda execution and validation regressions
 */
#include <gtest/gtest.h>
#include "vectorization/ExprEval.h"
#include "vectorization/registration/Register.h"
#include "expression/expr_verifier.h"
#include "vector/vector_helper.h"

using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::expressions;
using namespace omniruntime::vectorization;
using namespace omniruntime::op;

namespace {
LambdaExpr *MergeSum()
{
    auto *body = new BinaryExpr(omniruntime::expressions::Operator::ADD, new ParamRefExpr("acc", IntType()),
        new ParamRefExpr("x", IntType()), IntType());
    return new LambdaExpr(body, {IntType(), IntType()}, {{"acc", 0}, {"x", 1}}, IntType());
}
std::unique_ptr<VectorBatch> Batch(bool nullElement = false)
{
    auto elements = std::make_shared<Vector<int32_t>>(4);
    for (int i = 0; i < 4; ++i) {
        elements->SetValue(i, i + 1);
    }
    if (nullElement) {
        elements->SetNull(1);
    }
    auto *arrays = new ArrayVector(4, elements);
    int offsets[] = {0, 3, 3, 3, 4};
    for (int i = 0; i < 5; ++i) {
        arrays->SetOffset(i, offsets[i]);
    }
    arrays->SetNull(2);
    auto batch = std::make_unique<VectorBatch>(4);
    batch->Append(arrays);
    auto *seeds = new Vector<int32_t>(4);
    for (int i = 0; i < 4; ++i) {
        seeds->SetValue(i, 10 + i);
    }
    batch->Append(seeds);
    return batch;
}
std::unique_ptr<BaseVector> Evaluate(FuncExpr &expr, VectorBatch *batch, ExecutionContext &context)
{
    ExprVerifier verifier;
    EXPECT_TRUE(verifier.VisitExpr(expr)) << verifier.GetUnSupportedReason();
    EXPECT_TRUE(verifier.IsSupportVectorization());
    EXPECT_FALSE(verifier.IsSupportCodegen());
    ExprEval eval(batch, &context);
    eval.Visit(expr);
    return std::unique_ptr<BaseVector>(eval.GetResult());
}
class ArrayAggregateTest : public ::testing::Test {
    void SetUp() override { RegisterFunctions::RegisterAllFunctions(""); }
};
} // namespace

TEST_F(ArrayAggregateTest, PerRowInitialAndFinishCapturingInputColumn)
{
    auto batch = Batch();
    auto *arrays = static_cast<ArrayVector *>(batch->Get(0));
    arrays->SetOffset(1, 1);
    arrays->SetOffset(2, 1);
    arrays->SetOffset(3, 1);
    using omniruntime::expressions::Operator;
    auto *mergeBody = new BinaryExpr(Operator::ADD,
        new BinaryExpr(Operator::MUL, new ParamRefExpr("acc", IntType()), new LiteralExpr(int32_t(10), IntType()),
            IntType()),
        new ParamRefExpr("x", IntType()), IntType());
    auto *merge = new LambdaExpr(mergeBody, {IntType(), IntType()}, {{"acc", 0}, {"x", 1}}, IntType());
    auto *finishBody = new BinaryExpr(omniruntime::expressions::Operator::ADD, new ParamRefExpr("s", IntType()),
        new FieldExpr(1, IntType()), IntType());
    FuncExpr expr("aggregate", {new FieldExpr(0, std::make_shared<ArrayType>(IntType())),
        new FieldExpr(1, IntType()), merge,
        new LambdaExpr(finishBody, {IntType()}, {{"s", 0}}, IntType())}, IntType());
    ExecutionContext context;
    context.SetResultRowSize(4);
    auto result = Evaluate(expr, batch.get(), context);
    auto *values = static_cast<Vector<int32_t> *>(result.get());
    EXPECT_EQ(values->GetValue(0), 111);
    EXPECT_EQ(values->GetValue(1), 22);
    EXPECT_TRUE(values->IsNull(2));
    EXPECT_EQ(values->GetValue(3), 13247);
    EXPECT_EQ(context.GetResultRowSize(), 4);
    EXPECT_EQ(context.GetCurrentLambda(), nullptr);
}

TEST_F(ArrayAggregateTest, NullElementPropagatesAndEmptyArrayKeepsLiteralInitial)
{
    auto batch = Batch(true);
    FuncExpr expr("aggregate", {new FieldExpr(0, std::make_shared<ArrayType>(IntType())),
        new LiteralExpr(int32_t(7), IntType()), MergeSum()}, IntType());
    ExecutionContext context;
    context.SetResultRowSize(4);
    auto result = Evaluate(expr, batch.get(), context);
    auto *values = static_cast<Vector<int32_t> *>(result.get());
    EXPECT_TRUE(values->IsNull(0));
    EXPECT_EQ(values->GetValue(1), 7);
    EXPECT_TRUE(values->IsNull(2));
    EXPECT_EQ(values->GetValue(3), 11);
}

TEST_F(ArrayAggregateTest, FilteredRowsCaptureOriginalRow)
{
    auto batch = Batch();
    auto *finish = new LambdaExpr(new BinaryExpr(omniruntime::expressions::Operator::ADD, new ParamRefExpr("s", IntType()),
        new FieldExpr(1, IntType()), IntType()), {IntType()}, {{"s", 0}}, IntType());
    FuncExpr expr("aggregate", {new FieldExpr(0, std::make_shared<ArrayType>(IntType())),
        new LiteralExpr(int32_t(0), IntType()), MergeSum(), finish}, IntType());
    ExecutionContext context;
    bool selected[] = {false, true, false, true};
    context.hasFilter = true;
    context.SetIsSelectRow(selected);
    context.SetResultRowSize(2);
    auto result = Evaluate(expr, batch.get(), context);
    auto *values = static_cast<Vector<int32_t> *>(result.get());
    EXPECT_EQ(values->GetSize(), 2);
    EXPECT_EQ(values->GetValue(0), 11);
    EXPECT_EQ(values->GetValue(1), 17);
    EXPECT_TRUE(context.hasFilter);
}

TEST_F(ArrayAggregateTest, InvalidMergeArityIsRejected)
{
    auto *merge = new LambdaExpr(new ParamRefExpr("s", IntType()), {IntType()}, {{"s", 0}}, IntType());
    FuncExpr expr("aggregate", {new FieldExpr(0, std::make_shared<ArrayType>(IntType())),
        new LiteralExpr(int32_t(0), IntType()), merge}, IntType());
    ExprVerifier verifier;
    EXPECT_FALSE(verifier.VisitExpr(expr));
    EXPECT_FALSE(verifier.GetUnSupportedReason().empty());
}

TEST_F(ArrayAggregateTest, ComplexConstantInputsPreserveArgumentPositions)
{
    auto *empty = new LiteralExpr();
    empty->dataType = std::make_shared<ArrayType>(IntType());
    FuncExpr expression("test_complex_literals", {empty, new LiteralExpr(int32_t(9), IntType())}, IntType());
    auto &constants = expression.constantInputs;
    ASSERT_EQ(constants.size(), 2);
    EXPECT_EQ(constants[0], nullptr);
    ASSERT_NE(constants[1], nullptr);
}
