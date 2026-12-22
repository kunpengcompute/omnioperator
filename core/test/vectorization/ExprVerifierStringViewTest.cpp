/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: ExprVerifier StringView vectorization selection tests
 */

#include <gtest/gtest.h>

#include "expression/expr_verifier.h"
#include "expression/expressions.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime;
using namespace omniruntime::expressions;
using namespace omniruntime::type;
using namespace omniruntime::vectorization;

TEST(ExprVerifierStringViewTest, ResolvesEveryParsedBinaryOperatorAfterRegistryInitialization)
{
    RegisterFunctions::RegisterAllFunctions("");
    for (Operator op : {Operator::EQ, Operator::NEQ, Operator::LT, Operator::LTE, Operator::GT, Operator::GTE}) {
        BinaryExpr expr(op, new FieldExpr(0, StringViewType()), new FieldExpr(1, StringViewType()), BooleanType());
        expr.vectorFunction.reset();
        ExprVerifier verifier;
        EXPECT_TRUE(verifier.VisitExpr(expr));
        EXPECT_NE(expr.vectorFunction, nullptr) << static_cast<int>(op);
        EXPECT_FALSE(verifier.IsSupportCodegen()) << static_cast<int>(op);
    }
    for (Operator op : {Operator::AND, Operator::OR}) {
        BinaryExpr expr(op, new FieldExpr(0, BooleanType()), new FieldExpr(1, BooleanType()), BooleanType());
        expr.vectorFunction.reset();
        ExprVerifier verifier;
        EXPECT_TRUE(verifier.VisitExpr(expr));
    }
    for (Operator op : {Operator::ADD, Operator::SUB, Operator::MUL, Operator::DIV, Operator::MOD}) {
        BinaryExpr expr(op, new FieldExpr(0, LongType()), new FieldExpr(1, LongType()), LongType());
        expr.vectorFunction.reset();
        ExprVerifier verifier;
        EXPECT_TRUE(verifier.VisitExpr(expr));
    }
}
