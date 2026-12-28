/*
* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: vectorization expression 'in' test
 */

#include <gtest/gtest.h>
#include <iostream>
#include <string>
#include <vector>

#include "test/util/test_util.h"
#include "vectorization/ExprEval.h"
#include "expression/expressions.h"
#include "type/decimal_operations.h"
#include "vectorization/registration/SimpleFunctionRegistry.h"
#include "expression/parserhelper.h"
#include "codegen/batch_functions/batch_utilfunctions.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using namespace omniruntime::mem;
using namespace omniruntime::op;
using namespace omniruntime::expressions;
using namespace omniruntime::TestUtil;

TEST(VectorizationTest, InExprNaNAndNull)
{
    RegisterFunctions::Register();
    auto type = std::make_shared<DataType>(OMNI_DOUBLE);
    std::vector<DataTypePtr> types = {type};
    DataTypes inputTypes(types);
    double values[] = {NAN, 1.0, -0.0, INFINITY};
    for (bool includeNaN : {false, true}) {
        auto *missing = new expressions::LiteralExpr(0.0, type);
        missing->isNull = true;
        expressions::InExpr expr({new expressions::FieldExpr(0, type),
            new expressions::LiteralExpr(includeNaN ? -NAN : 2.0, type),
            new expressions::LiteralExpr(0.0, type), missing});
        std::unique_ptr<VectorBatch> batch(CreateVectorBatch(inputTypes, 4, values));
        ExecutionContext context;
        context.SetResultRowSize(4);
        ExprEval eval(batch.get(), &context);
        eval.VisitExpr(expr);
        std::unique_ptr<Vector<bool>> out(static_cast<Vector<bool> *>(eval.GetResult()));
        EXPECT_EQ(out->IsNull(0), !includeNaN);
        if (includeNaN) EXPECT_TRUE(out->GetValue(0));
        EXPECT_TRUE(out->IsNull(1));
        EXPECT_FALSE(out->IsNull(2));
        EXPECT_TRUE(out->GetValue(2));
        EXPECT_TRUE(out->IsNull(3));
    }
}

TEST(VectorizationTest, InExprFloatingListBoundaries)
{
    RegisterFunctions::Register();
    auto type = std::make_shared<DataType>(OMNI_DOUBLE);
    std::vector<DataTypePtr> types = {type};
    DataTypes inputTypes(types);
    for (int count : {8, 9, 10, 17, 32}) {
        std::vector<expressions::Expr *> args{new expressions::FieldExpr(0, type)};
        for (int i = count - 1; i >= 0; --i) {
            args.push_back(new expressions::LiteralExpr(static_cast<double>(i), type));
        }
        expressions::InExpr expr(args);
        std::vector<double> values;
        for (int i = -2; i <= 2 * count; ++i) {
            values.push_back(i / 2.0);
        }
        std::unique_ptr<VectorBatch> batch(CreateVectorBatch(inputTypes, values.size(), values.data()));
        ExecutionContext context;
        context.SetResultRowSize(values.size());
        ExprEval eval(batch.get(), &context);
        eval.VisitExpr(expr);
        std::unique_ptr<Vector<bool>> out(static_cast<Vector<bool> *>(eval.GetResult()));
        for (size_t i = 0; i < values.size(); ++i) {
            EXPECT_FALSE(out->IsNull(i));
            EXPECT_EQ(out->GetValue(i), values[i] >= 0 && values[i] < count && i % 2 == 0);
        }
    }
}

TEST(VectorizationTest, BatchInFloatingThreeValuedLogic)
{
    double probe[] = {NAN, 1, 2, -0.0, NAN};
    double a[] = {1, 1, NAN, 0.0, NAN};
    double b[] = {-NAN, NAN, 2, NAN, NAN};
    bool missing[] = {false, false, false, false, true};
    bool aNull[] = {true, false, false, false, false};
    bool bNull[] = {false, true, true, false, false};
    int64_t values[] = {reinterpret_cast<int64_t>(a), reinterpret_cast<int64_t>(b)};
    int64_t nulls[] = {reinterpret_cast<int64_t>(aNull), reinterpret_cast<int64_t>(bNull)};
    bool result[5], isNull[5];
    codegen::function::InExpr<double>(2, values, nulls, probe, missing, result, isNull, 5);
    EXPECT_TRUE(result[0] && !isNull[0]);
    EXPECT_TRUE(result[1] && !isNull[1]);
    EXPECT_TRUE(isNull[2]);
    EXPECT_TRUE(result[3] && !isNull[3]);
    EXPECT_TRUE(isNull[4]);
}

TEST(VectorizationTest, InExprInt32Test)
{
    int rowSize = 5;
    auto intType = std::make_shared<DataType>(OMNI_INT);

    expressions::InExpr* inExpr = new expressions::InExpr({
        new expressions::FieldExpr(0, intType),
        new expressions::LiteralExpr(2, intType),
        new expressions::LiteralExpr(4, intType),
        new expressions::LiteralExpr(6, intType)
    });

    int32_t col0[rowSize] = {1, 2, 3, 4, 5};
    std::vector<DataTypePtr> vecOfTypes = {intType};
    DataTypes inputTypes(vecOfTypes);
    VectorBatch* inputBatch = CreateVectorBatch(inputTypes, rowSize, col0);

    ExecutionContext* context = new ExecutionContext();
    context->SetResultRowSize(rowSize);

    ExprEval exprEval(inputBatch, context);
    exprEval.VisitExpr(*inExpr);
    BaseVector* resultVec = exprEval.GetResult();

    auto* boolResult = static_cast<Vector<bool>*>(resultVec);
    std::vector<bool> expected = {false, true, false, true, false};
    for (int i = 0; i < rowSize; i++) {
        bool actual = boolResult->GetValue(i);
        bool exp = expected[i];
        std::cout << "Int Value:" << col0[i] << ", Actual Result=" << actual << ", Expected Result=" << exp << std::endl;
        ASSERT_EQ(actual, exp) << "Int Value In Expression Line " << i << " is Wrong";
    }
    delete resultVec;
    delete inputBatch;
    delete inExpr;
    delete context;
}

TEST(VectorizationTest, InExprStringViewTest)
{
    int rowSize = 5;
    auto varcharType = std::make_shared<DataType>(OMNI_VARCHAR);

    expressions::InExpr* inExpr = new expressions::InExpr({
        new expressions::FieldExpr(0, varcharType),
        new expressions::LiteralExpr(new std::string("apple"), varcharType),
        new expressions::LiteralExpr(new std::string("banana"), varcharType),
        new expressions::LiteralExpr(new std::string("cherry"), varcharType)
    });

    std::vector<std::string> col0 = {"apple", "orange", "banana", "grape", ""};
    std::vector<bool> expected = {true, false, true, false, false};

    std::vector<DataTypePtr> vecOfTypes = {varcharType};
    DataTypes inputTypes(vecOfTypes);
    VectorBatch* inputBatch = CreateVectorBatch(inputTypes, rowSize, col0.data());

    ExecutionContext* context = new ExecutionContext();
    context->SetResultRowSize(rowSize);

    ExprEval exprEval(inputBatch, context);
    exprEval.VisitExpr(*inExpr);
    BaseVector* resultVec = exprEval.GetResult();

    auto* boolResult = static_cast<Vector<bool>*>(resultVec);
    for (int i = 0; i < rowSize; i++) {
        bool actual = boolResult->GetValue(i);
        bool exp = expected[i];
        std::cout << "String Value:\"" << col0[i] << "\", Actual Result=" << actual << ", Expected Result=" << exp << std::endl;
        ASSERT_EQ(actual, exp) << "String Value In Expression Line " << i << " is Wrong";
    }
    delete resultVec;
    delete inputBatch;
    delete inExpr;
    delete context;
}
