/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include <sstream>
#include "expression/expr_printer.h"
#include "expression/expr_verifier.h"
#include "vectorization/ExprEval.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime::type;
using namespace omniruntime::expressions;
using namespace omniruntime::vectorization;

TEST(ExprDiagnosticsTest, DecimalMultiplySignature)
{
    auto decimal = std::make_shared<Decimal64DataType>(12, 2);
    auto *field = new FieldExpr(20, decimal, 20, new FieldExpr(9, std::make_shared<ArrayType>(IntType())));
    BinaryExpr expr(omniruntime::expressions::Operator::MUL, field, new LiteralExpr(int64_t(6), decimal),
        std::make_shared<Decimal64DataType>(13, 2));
    // Simulate an unavailable implementation to exercise failure diagnostics
    // independently of the decimal multiplication registration.
    expr.vectorFunction = nullptr;
    ExprVerifier verifier;
    EXPECT_FALSE(verifier.VisitExpr(expr));
    EXPECT_NE(verifier.GetUnSupportedReason().find(
        "Binary(MUL,left=Decimal64(12,2),right=Decimal64(12,2),result=Decimal64(13,2))"), std::string::npos);
}

TEST(ExprDiagnosticsTest, LambdaReturnType)
{
    RegisterFunctions::RegisterAllFunctions("");
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType()}, std::vector<std::string>{"v"});
    FuncExpr expr("transform", {new FieldExpr(0, std::make_shared<ArrayType>(IntType())),
        new LambdaExpr(new FuncExpr("named_struct", {new ParamRefExpr("x", IntType())}, rowType),
            {IntType()}, {{"x", 0}}, rowType)}, std::make_shared<ArrayType>(rowType));
    expr.vectorFunction = nullptr;
    ExprVerifier verifier;
    EXPECT_FALSE(verifier.VisitExpr(expr));
    EXPECT_NE(verifier.GetUnSupportedReason().find(
        "Function(transform,args=[Array,Lambda(return=Row)],result=Array)"), std::string::npos);
}

TEST(ExprDiagnosticsTest, ComplexLiteralsAndNestedFieldAreUnambiguous)
{
    LiteralExpr array;
    array.dataType = std::make_shared<ArrayType>(IntType());
    ExprPrinter printer;
    EXPECT_EQ(printer.Print(array), "Literal:Array:complex constant\n");
    array.isNull = true;
    EXPECT_EQ(printer.Print(array), "Literal:Array:NULL\n");
    FieldExpr field(3, IntType(), 3, new FieldExpr(7, std::make_shared<RowType>(
        std::vector<DataTypePtr>{IntType()}, std::vector<std::string>{"v"})));
    const auto tree = printer.Print(field);
    EXPECT_NE(tree.find("Field:Int32:#3(input="), std::string::npos);
    EXPECT_NE(tree.find("Field:Row:#7"), std::string::npos);
    std::ostringstream stream;
    ExprPrinter streamPrinter(stream);
    field.Accept(streamPrinter);
    EXPECT_EQ(tree, stream.str());
    EXPECT_EQ(printer.Print(field), tree);
}

TEST(ExprDiagnosticsTest, FieldReferenceWithoutEvaluationBatchThrows)
{
    omniruntime::op::ExecutionContext context;
    context.SetResultRowSize(1);
    ExprEval evaluator(&context);
    FieldExpr field(18, IntType());

    EXPECT_ANY_THROW(evaluator.VisitExpr(field));
}
