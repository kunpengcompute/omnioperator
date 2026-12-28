/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include <memory>
#include <optional>
#include <stack>
#include <string_view>
#include <vector>

#include "operator/execution_context.h"
#include "util/type_util.h"
#include "vector/vector.h"
#include "vectorization/functions/Cast.h"

using namespace omniruntime;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;

namespace {
using ExpectedDecimal = std::optional<int128_t>;

void CheckCast(BaseVector *input, int precision, int scale, const std::vector<ExpectedDecimal> &expected)
{
    DataTypePtr target;
    if (precision <= 18) {
        target = std::make_shared<Decimal64DataType>(precision, scale);
    } else {
        target = std::make_shared<Decimal128DataType>(precision, scale);
    }
    CastFunction function(VarcharType(), target);
    ExecutionContext context;
    context.SetResultRowSize(input->GetSize());
    std::stack<BaseVector *> args;
    args.push(input);
    BaseVector *output = nullptr;
    function.Apply(args, target, output, &context);
    std::unique_ptr<BaseVector> result(output);
    ASSERT_NE(output, nullptr);
    ASSERT_EQ(output->GetSize(), expected.size());
    for (int32_t i = 0; i < output->GetSize(); ++i) {
        SCOPED_TRACE(i);
        ASSERT_EQ(output->IsNull(i), !expected[i].has_value());
        if (!expected[i]) {
            continue;
        }
        if (precision <= 18) {
            EXPECT_EQ(VectorHelper::GetValueFromVector<int64_t>(output, i), static_cast<int64_t>(*expected[i]));
        } else {
            EXPECT_EQ(VectorHelper::GetValueFromVector<Decimal128>(output, i), Decimal128(*expected[i]));
        }
    }
}

BaseVector *Strings(const std::vector<std::string_view> &values)
{
    auto *input = new Vector<LargeStringContainer<std::string_view>>(values.size());
    for (size_t i = 0; i < values.size(); ++i) {
        auto value = values[i];
        input->SetValue(i, value);
    }
    return input;
}
} // namespace

TEST(CastStringToDecimalTest, RoundOnlyAtTargetScale)
{
    for (int precision : {3, 18, 19, 38}) {
        SCOPED_TRACE(precision);
        CheckCast(Strings({"1.23499999999999999999", "-1.23499999999999999999", "9.99499999999999999999",
            "0.00499999999999999999", "1.2349999999999999999999999999999999999999", "-1.235", "9.995"}),
            precision, 2, {123, -123, 999, 0, 123, -124, precision == 3 ? ExpectedDecimal{} : ExpectedDecimal{1000}});
    }
}

TEST(CastStringToDecimalTest, SignedExponentAndInvalidInput)
{
    for (int precision : {18, 38}) {
        SCOPED_TRACE(precision);
        CheckCast(Strings({"1.235e0", "-1.235E+1", "1.235e1", "-1.235e-1", " +.5 ", "1.", "1e", "1e+",
            "1e--2", ".", "1e2000000000", "1e-2000000000", "1e9999999999999999999"}),
            precision, 3, {1235, -12350, 12350, -124, 500, 1000, {}, {}, {}, {}, {}, 0, {}});
        auto *input = new ConstVector<std::string_view>(std::string_view("1.23499999999999999999E+0"),
            OMNI_VARCHAR, 2);
        CheckCast(input, precision, 2, {123, 123});
    }
}

TEST(CastStringToDecimalTest, CarryAtMaximumPrecision)
{
    CheckCast(Strings({"99999999999999999999999999999999999999.4",
        "99999999999999999999999999999999999999.5"}), 38, 0, {kPowersOfTen[38] - 1, {}});
}
