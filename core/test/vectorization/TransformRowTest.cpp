/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include "expression/expr_verifier.h"
#include "vectorization/ExprEval.h"
#include "vectorization/registration/Register.h"
#include "vector/vector_helper.h"
#include "vector/row_vector.h"
#include "vectorization/functions/If.h"

using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::expressions;
using namespace omniruntime::vectorization;
using namespace omniruntime::op;

namespace {
void CheckTransformRow(bool empty, bool allNull)
{
    RegisterFunctions::RegisterAllFunctions("");
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType()}, std::vector<std::string>{"v"});
    auto arrayType = std::make_shared<ArrayType>(IntType());
    auto outType = std::make_shared<ArrayType>(rowType);
    auto elements = std::make_shared<Vector<int32_t>>(empty ? 0 : 2);
    if (!empty) {
        elements->SetValue(0, 42);
        elements->SetNull(1);
    }
    auto *arrays = new ArrayVector(3, elements);
    arrays->SetOffset(0, 0);
    for (int i = 1; i <= 3; ++i) {
        arrays->SetOffset(i, empty ? 0 : 2);
    }
    arrays->SetNull(2);
    if (allNull) {
        arrays->SetNull(0);
        arrays->SetNull(1);
    }
    auto batch = std::make_unique<VectorBatch>(3);
    batch->Append(arrays);
    auto *body = new FuncExpr("named_struct", {new ParamRefExpr("x", IntType())}, rowType);
    FuncExpr expr("transform", {new FieldExpr(0, arrayType),
        new LambdaExpr(body, {IntType()}, {{"x", 0}}, rowType)}, outType);
    ASSERT_NE(expr.vectorFunction, nullptr);
    ExprVerifier verifier;
    ASSERT_TRUE(verifier.VisitExpr(expr)) << verifier.GetUnSupportedReason();
    ASSERT_TRUE(verifier.IsSupportVectorization());
    ExecutionContext context;
    context.SetResultRowSize(3);
    ExprEval eval(batch.get(), &context);
    eval.Visit(expr);
    std::unique_ptr<BaseVector> result(eval.GetResult());
    auto *out = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(out, nullptr);
    EXPECT_TRUE(out->IsNull(2));
    EXPECT_EQ(context.GetResultRowSize(), 3);
    auto *rows = dynamic_cast<RowVector *>(out->GetElementVector().get());
    ASSERT_NE(rows, nullptr);
    ASSERT_EQ(rows->ChildSize(), 1);
    EXPECT_EQ(rows->ChildAt(0)->GetTypeId(), OMNI_INT);
    if (empty || allNull) {
        EXPECT_EQ(rows->GetSize(), 0);
    } else {
        EXPECT_EQ(out->GetOffset(1), 2);
        EXPECT_EQ(out->GetOffset(2), 2);
        EXPECT_EQ(VectorHelper::GetValueFromVector<int32_t>(rows->ChildAt(0).get(), 0), 42);
        EXPECT_TRUE(rows->ChildAt(0)->IsNull(1));
    }
}
} // namespace

TEST(TransformRowTest, NamedStructWithNullElement) { CheckTransformRow(false, false); }
TEST(TransformRowTest, EmptyArraysPreserveRowSchema) { CheckTransformRow(true, false); }
TEST(TransformRowTest, AllNullArraysPreserveRowSchema) { CheckTransformRow(true, true); }

TEST(TransformRowTest, StructInputToStructOutput)
{
    RegisterFunctions::RegisterAllFunctions("");
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType()}, std::vector<std::string>{"v"});
    auto arrayType = std::make_shared<ArrayType>(rowType);
    auto values = std::make_shared<Vector<int32_t>>(2);
    values->SetValue(0, 21);
    values->SetValue(1, 17);
    auto rows = std::make_shared<RowVector>(2, std::vector<std::shared_ptr<BaseVector>>{values});
    rows->BaseVector::SetNull(1);
    auto *arrays = new ArrayVector(1, rows);
    arrays->SetOffset(0, 0);
    arrays->SetOffset(1, 2);
    auto batch = std::make_unique<VectorBatch>(1);
    batch->Append(arrays);
    auto field = [&]() {
        return new FuncExpr("get_struct_field",
            {new ParamRefExpr("x", rowType), new LiteralExpr(int32_t(0), IntType())}, IntType());
    };
    auto *body = new FuncExpr("named_struct", {new BinaryExpr(omniruntime::expressions::Operator::ADD,
        field(), field(), IntType())}, rowType);
    FuncExpr expr("transform", {new FieldExpr(0, arrayType),
        new LambdaExpr(body, {rowType}, {{"x", 0}}, rowType)}, arrayType);
    ExprVerifier verifier;
    ASSERT_TRUE(verifier.VisitExpr(expr)) << verifier.GetUnSupportedReason();
    ASSERT_TRUE(verifier.IsSupportVectorization());
    ExecutionContext context;
    context.SetResultRowSize(1);
    ExprEval eval(batch.get(), &context);
    eval.Visit(expr);
    std::unique_ptr<BaseVector> result(eval.GetResult());
    batch.reset();
    rows.reset();
    values.reset();
    auto *out = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(out, nullptr);
    auto *outRows = dynamic_cast<RowVector *>(out->GetElementVector().get());
    ASSERT_NE(outRows, nullptr);
    EXPECT_EQ(VectorHelper::GetValueFromVector<int32_t>(outRows->ChildAt(0).get(), 0), 42);
    EXPECT_TRUE(outRows->ChildAt(0)->IsNull(1));
}

TEST(TransformRowTest, StructFieldPreservesEarlierOperands)
{
    RegisterFunctions::RegisterAllFunctions("");
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType()}, std::vector<std::string>{"v"});
    auto values = std::make_shared<Vector<int32_t>>(2);
    values->SetValue(0, 21);
    values->SetNull(1);
    auto batch = std::make_unique<VectorBatch>(2);
    batch->Append(new RowVector(2, std::vector<std::shared_ptr<BaseVector>>{values}));
    auto *field = new FuncExpr("get_struct_field",
        {new FieldExpr(0, rowType), new LiteralExpr(int32_t(0), IntType())}, IntType());
    BinaryExpr expr(omniruntime::expressions::Operator::MUL,
        new LiteralExpr(int32_t(2), IntType()), field, IntType());
    ExecutionContext context;
    context.SetResultRowSize(2);
    ExprEval eval(batch.get(), &context);
    eval.Visit(expr);
    std::unique_ptr<BaseVector> result(eval.GetResult());
    EXPECT_EQ(VectorHelper::GetValueFromVector<int32_t>(result.get(), 0), 42);
    EXPECT_TRUE(result->IsNull(1));
}

TEST(TransformRowTest, FilterAndSliceStructArrays)
{
    RegisterFunctions::RegisterAllFunctions("");
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType()}, std::vector<std::string>{"v"});
    auto arrayType = std::make_shared<ArrayType>(rowType);
    auto values = std::make_shared<Vector<int32_t>>(2);
    values->SetValue(0, 21);
    values->SetNull(1);
    auto rows = std::make_shared<RowVector>(2, std::vector<std::shared_ptr<BaseVector>>{values});
    auto *arrays = new ArrayVector(3, rows);
    arrays->SetOffset(0, 0);
    arrays->SetOffset(1, 0);
    arrays->SetOffset(2, 0);
    arrays->SetOffset(3, 2);
    arrays->SetNull(0);
    auto batch = std::make_unique<VectorBatch>(3);
    batch->Append(arrays);
    auto *field = new FuncExpr("get_struct_field",
        {new ParamRefExpr("x", rowType), new LiteralExpr(int32_t(0), IntType())}, IntType());
    auto *predicate = new UnaryExpr(omniruntime::expressions::Operator::NOT, new IsNullExpr(field), BooleanType());
    auto *filter = new FuncExpr("filter", {new FieldExpr(0, arrayType),
        new LambdaExpr(predicate, {rowType}, {{"x", 0}}, BooleanType())}, arrayType);
    FuncExpr expr("slice", {filter, new LiteralExpr(int32_t(1), IntType()),
        new LiteralExpr(int32_t(2), IntType())}, arrayType);
    ExecutionContext context;
    context.SetResultRowSize(3);
    ExprEval eval(batch.get(), &context);
    eval.Visit(expr);
    std::unique_ptr<BaseVector> result(eval.GetResult());
    auto *out = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(out, nullptr);
    EXPECT_TRUE(out->IsNull(0));
    EXPECT_EQ(out->GetOffset(1), 0);
    EXPECT_EQ(out->GetOffset(2), 0);
    EXPECT_EQ(out->GetOffset(3), 1);
    auto *outRows = dynamic_cast<RowVector *>(out->GetElementVector().get());
    ASSERT_NE(outRows, nullptr);
    EXPECT_EQ(outRows->GetSize(), 1);
    EXPECT_EQ(VectorHelper::GetValueFromVector<int32_t>(outRows->ChildAt(0).get(), 0), 21);
}

TEST(TransformRowTest, ConditionalStructArrayPreservesSchema)
{
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType()}, std::vector<std::string>{"v"});
    auto arrayType = std::make_shared<ArrayType>(rowType);
    auto *trueArray = static_cast<ArrayVector *>(VectorHelper::CreateComplexVector(arrayType.get(), 4));
    auto values = std::make_shared<Vector<int32_t>>(2);
    values->SetValue(0, 42);
    values->SetNull(1);
    trueArray->SetElementVector(std::make_shared<RowVector>(2, std::vector<std::shared_ptr<BaseVector>>{values}));
    trueArray->SetOffset(0, 0);
    trueArray->SetOffset(1, 1);
    trueArray->SetOffset(2, 1);
    trueArray->SetOffset(3, 2);
    trueArray->SetOffset(4, 2);
    auto *falseArray = static_cast<ArrayVector *>(VectorHelper::CreateComplexVector(arrayType.get(), 4));
    falseArray->SetNull(1);
    falseArray->SetNull(3);
    auto *condition = new Vector<bool>(4);
    condition->SetValue(0, true);
    condition->SetValue(1, false);
    condition->SetValue(2, true);
    condition->SetNull(3);
    std::stack<BaseVector *> args;
    args.push(condition);
    args.push(trueArray);
    args.push(falseArray);
    ExecutionContext context;
    context.SetResultRowSize(4);
    BaseVector *raw = nullptr;
    IfFunction function;
    function.Apply(args, arrayType, raw, &context);
    std::unique_ptr<BaseVector> result(raw);
    auto *arrays = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(arrays, nullptr);
    EXPECT_EQ(arrays->GetOffset(1), 1);
    EXPECT_TRUE(arrays->IsNull(1));
    EXPECT_EQ(arrays->GetOffset(3), 2);
    EXPECT_TRUE(arrays->IsNull(3));
    auto *rows = dynamic_cast<RowVector *>(arrays->GetElementVector().get());
    ASSERT_NE(rows, nullptr);
    ASSERT_EQ(rows->ChildSize(), 1);
    EXPECT_EQ(VectorHelper::GetValueFromVector<int32_t>(rows->ChildAt(0).get(), 0), 42);
    EXPECT_TRUE(rows->ChildAt(0)->IsNull(1));
}
