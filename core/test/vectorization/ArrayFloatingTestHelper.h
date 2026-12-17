/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Floating-point array expression test helpers
 */
#pragma once

#include <cmath>
#include <gtest/gtest.h>
#include "expression/expressions.h"
#include "vectorization/ExprEval.h"

namespace omniruntime::vectorization::array_test {
template <typename T>
void Check(const std::string &name, std::vector<T> left, std::vector<T> right, std::vector<T> expected)
{
    using namespace omniruntime::vec;
    using namespace omniruntime::expressions;
    using namespace omniruntime::type;
    VectorBatch batch(1);
    auto array = std::make_shared<DataType>(OMNI_ARRAY);
    std::vector<Expr *> args;
    auto append = [&](const std::vector<T> &values) {
        auto elements = std::make_shared<Vector<T>>(values.size());
        for (size_t i = 0; i < values.size(); ++i) {
            elements->SetValue(i, values[i]);
        }
        auto *input = new ArrayVector(1, elements);
        input->SetOffset(0, 0);
        input->SetOffset(1, values.size());
        batch.Append(input);
        args.push_back(new FieldExpr(args.size(), array));
    };
    append(left);
    if (name != "array_distinct") {
        append(right);
    }
    const bool overlap = name == "arrays_overlap";
    FuncExpr expr(name, args, overlap ? std::make_shared<DataType>(OMNI_BOOLEAN) : array);
    op::ExecutionContext context;
    context.SetResultRowSize(1);
    ExprEval eval(&batch, &context);
    eval.VisitExpr(expr);
    std::unique_ptr<BaseVector> result(eval.GetResult());
    ASSERT_NE(result, nullptr);
    ASSERT_FALSE(result->IsNull(0));
    if (overlap) {
        EXPECT_EQ(static_cast<Vector<bool> *>(result.get())->GetValue(0), expected.at(0) != 0);
        return;
    }
    auto *output = dynamic_cast<ArrayVector *>(result.get());
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->GetSize(0), expected.size());
    auto *data = dynamic_cast<Vector<T> *>(output->GetElementVector().get());
    ASSERT_NE(data, nullptr);
    for (size_t i = 0; i < expected.size(); ++i) {
        ASSERT_FALSE(data->IsNull(i));
        const T actual = data->GetValue(i);
        if (std::isnan(expected[i])) {
            EXPECT_TRUE(std::isnan(actual));
        } else {
            EXPECT_EQ(actual, expected[i]);
            EXPECT_EQ(std::signbit(actual), std::signbit(expected[i]));
        }
    }
}
} // namespace omniruntime::vectorization::array_test
