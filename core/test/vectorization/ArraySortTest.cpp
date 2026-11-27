/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Tests for Spark array_sort and its comparator.
 */

#include <gtest/gtest.h>

#include <cmath>
#include <limits>
#include <memory>
#include <stack>
#include <string_view>
#include <vector>

#include "expression/expressions.h"
#include "type/data_type.h"
#include "vector/array_vector.h"
#include "vector/vector_batch.h"
#include "vector/vector_helper.h"
#include "vectorization/ExprEval.h"
#include "vectorization/functions/ArraySortFunction.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime::expressions;
using omniruntime::op::ExecutionContext;
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;

namespace {

class ArraySortTest : public ::testing::Test {
protected:
    static void SetUpTestSuite()
    {
        RegisterFunctions::RegisterAllFunctions("");
    }

    static std::unique_ptr<BaseVector> Evaluate(VectorBatch &batch, const DataTypePtr &arrayType,
        Expr *comparator = nullptr)
    {
        std::vector<Expr *> arguments{new FieldExpr(0, arrayType)};
        if (comparator) {
            arguments.push_back(new LambdaExpr(comparator, {IntType(), IntType()},
                {{"left", 0}, {"right", 1}}, IntType()));
        }
        FuncExpr expr("array_sort", arguments, arrayType);
        ExecutionContext context;
        context.SetResultRowSize(batch.GetRowCount());
        ExprEval eval(&batch, &context);
        eval.VisitExpr(expr);
        return std::unique_ptr<BaseVector>(eval.GetResult());
    }
};

TEST_F(ArraySortTest, DefaultSortKeepsTiesStableAndNullArraysDistinctFromEmpty)
{
    auto values = std::make_shared<Vector<double>>(6, OMNI_DOUBLE);
    values->SetValue(0, std::numeric_limits<double>::quiet_NaN());
    values->SetValue(1, 0.0);
    values->SetValue(2, -0.0);
    values->SetNull(3);
    values->SetValue(4, -1.0);
    values->SetValue(5, 2.0);
    auto *input = new ArrayVector(4, values);
    input->SetOffset(1, 5);
    input->SetOffset(2, 5);
    input->SetNull(2);
    input->SetOffset(4, 6);
    VectorBatch batch(4);
    batch.Append(input);

    auto result = Evaluate(batch, std::make_shared<ArrayType>(DoubleType()));
    auto *array = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(array, nullptr);
    EXPECT_EQ(array->GetSize(0), 5);
    EXPECT_FALSE(array->IsNull(1));
    EXPECT_EQ(array->GetSize(1), 0);
    EXPECT_TRUE(array->IsNull(2));
    EXPECT_EQ(array->GetOffset(3), 5);
    EXPECT_EQ(array->GetSize(3), 1);
    auto *elements = static_cast<Vector<double> *>(array->GetElementVector().get());
    EXPECT_EQ(elements->GetValue(0), -1.0);
    EXPECT_FALSE(std::signbit(elements->GetValue(1)));
    EXPECT_TRUE(std::signbit(elements->GetValue(2)));
    EXPECT_TRUE(std::isnan(elements->GetValue(3)));
    EXPECT_TRUE(elements->IsNull(4));
    EXPECT_EQ(elements->GetValue(5), 2.0);
}

TEST_F(ArraySortTest, ComparatorBindsBothParametersAndOrdersNullsItself)
{
    Vector<int32_t> values(4, OMNI_INT);
    values.SetValue(0, 2);
    values.SetValue(1, 9);
    values.SetNull(2);
    values.SetValue(3, 5);
    int32_t positions[] = {2, 0, 1, 3, 1, 0};
    auto elements = std::shared_ptr<BaseVector>(VectorHelper::CreateDictionary(positions, 6, &values));
    auto *input = new ArrayVector(2, elements);
    input->SetOffset(1, 4);
    input->SetOffset(2, 6);
    VectorBatch batch(2);
    batch.Append(input);

    auto left = [] { return new ParamRefExpr("left", IntType()); };
    auto right = [] { return new ParamRefExpr("right", IntType()); };
    auto lit = [](int32_t value) { return new LiteralExpr(value, IntType()); };
    auto *body = new IfExpr(new IsNullExpr(left()),
        new IfExpr(new IsNullExpr(right()), lit(0), lit(-1)),
        new IfExpr(new IsNullExpr(right()), lit(1),
            new IfExpr(new BinaryExpr(Operator::GT, left(), right(), BooleanType()), lit(-1),
                new IfExpr(new BinaryExpr(Operator::LT, left(), right(), BooleanType()), lit(1), lit(0)))));

    auto result = Evaluate(batch, std::make_shared<ArrayType>(IntType()), body);
    auto *array = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(array, nullptr);
    EXPECT_EQ(array->GetOffset(1), 4);
    auto *sorted = static_cast<Vector<int32_t> *>(array->GetElementVector().get());
    EXPECT_TRUE(sorted->IsNull(0));
    EXPECT_EQ(sorted->GetValue(1), 9);
    EXPECT_EQ(sorted->GetValue(2), 5);
    EXPECT_EQ(sorted->GetValue(3), 2);
    EXPECT_EQ(sorted->GetValue(4), 9);
    EXPECT_EQ(sorted->GetValue(5), 2);
}

TEST_F(ArraySortTest, NullComparatorFailsOnlyWhenAComparisonIsNeeded)
{
    auto elements = std::make_shared<Vector<int32_t>>(2, OMNI_INT);
    elements->SetValue(0, 3);
    elements->SetValue(1, 3);
    auto *input = new ArrayVector(1, elements);
    input->SetOffset(1, 1);
    VectorBatch batch(1);
    batch.Append(input);
    const auto arrayType = std::make_shared<ArrayType>(IntType());
    auto nullResult = [] {
        auto *literal = new LiteralExpr(0, IntType());
        literal->isNull = true;
        return literal;
    };

    EXPECT_NO_THROW(Evaluate(batch, arrayType, nullResult()));
    input->SetOffset(1, 2);
    EXPECT_THROW(Evaluate(batch, arrayType, nullResult()), omniruntime::exception::OmniException);
}

TEST_F(ArraySortTest, ConstantBinaryElementsKeepTheDeclaredType)
{
    auto elements = std::make_shared<ConstVector<std::string_view>>("\xff", OMNI_VARCHAR, 2);
    auto *input = new ArrayVector(1, elements);
    input->SetOffset(1, 2);
    std::stack<BaseVector *> args;
    args.push(input);
    ExecutionContext context;
    context.SetResultRowSize(1);
    ArraySortFunction function(false);
    BaseVector *raw = nullptr;
    function.Apply(args, std::make_shared<ArrayType>(VarBinaryDataType::Instance()), raw, &context);
    std::unique_ptr<BaseVector> result(raw);
    auto *array = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(array, nullptr);
    EXPECT_EQ(array->GetElementVector()->GetTypeId(), OMNI_VARBINARY);
    EXPECT_EQ(VectorHelper::GetStringValueFromVector(array->GetElementVector().get(), 1), "\xff");
}

TEST_F(ArraySortTest, DecimalElementsKeepTheirPrecisionAndScale)
{
    auto elementType = std::make_shared<Decimal64DataType>(12, 4);
    auto values = std::make_shared<Vector<int64_t>>(2, OMNI_DECIMAL64);
    values->SetValue(0, 12345);
    values->SetValue(1, -7654);
    auto *input = new ArrayVector(1, values);
    input->SetOffset(1, 2);
    VectorBatch batch(1);
    batch.Append(input);

    auto result = Evaluate(batch, std::make_shared<ArrayType>(elementType));
    auto *array = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(array, nullptr);
    auto sorted = array->GetElementVector();
    const auto decimalType = std::dynamic_pointer_cast<Decimal64DataType>(sorted->GetDataType());
    ASSERT_NE(decimalType, nullptr);
    EXPECT_EQ(decimalType->GetPrecision(), 12);
    EXPECT_EQ(decimalType->GetScale(), 4);
    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_DECIMAL64>(sorted.get(), 0), -7654);
    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_DECIMAL64>(sorted.get(), 1), 12345);
}

} // namespace
