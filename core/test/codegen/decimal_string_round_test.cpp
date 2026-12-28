/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include "codegen/batch_functions/batch_stringfunctions.h"
#include "codegen/functions/stringfunctions.h"
#include "operator/execution_context.h"
#include "util/policy.h"

namespace omniruntime::codegen::function {
TEST(DecimalStringRoundTest, SparkDefaultSelectsTargetScaleRounding)
{
    Policy policy;
    EXPECT_EQ(policy.GetStringToDecimalRule(), StringToDecimalRule::OVERFLOW_AS_ROUND_UP);
    policy.SetStringToDecimalRule(StringToDecimalRule::OVERFLOW_AS_NULL);
    EXPECT_EQ(policy.GetStringToDecimalRule(), StringToDecimalRule::OVERFLOW_AS_NULL);
}

TEST(DecimalStringRoundTest, ScalarAndBatchReturnNull)
{
    std::string inputs[] = {"1.2349999999999999999999999999999999999999", "-1.235e0", "1.235E+1",
        "0.00499999999999999999", "1e-1", "1e+", "1e99", "9.99499999999999999999", "9.995"};
    constexpr int count = sizeof(inputs) / sizeof(inputs[0]);
    const int64_t expected[] = {123, -124, 1235, 0, 10, 0, 0, 999, 1000};
    uint8_t *data[count];
    int32_t lengths[count];
    bool null64[count] = {};
    bool null128[count] = {};
    int64_t out64[count] = {};
    Decimal128 out128[count];
    for (int i = 0; i < count; ++i) {
        data[i] = reinterpret_cast<uint8_t *>(inputs[i].data());
        lengths[i] = inputs[i].size();
    }
    BatchCastStringToDecimal64RoundUpRetNull(null64, data, lengths, out64, 18, 2, count);
    BatchCastStringToDecimal128RoundUpRetNull(null128, data, lengths, out128, 38, 2, count);
    for (int i = 0; i < count; ++i) {
        SCOPED_TRACE(inputs[i]);
        bool invalid = i == 5 || i == 6;
        EXPECT_EQ(null64[i], invalid);
        EXPECT_EQ(null128[i], invalid);
        EXPECT_EQ(out64[i], expected[i]);
        EXPECT_EQ(out128[i], Decimal128(expected[i]));
        bool isNull = false;
        EXPECT_EQ(CastStringToDecimal64RoundUpRetNull(&isNull, inputs[i].data(), lengths[i], 18, 2), expected[i]);
        EXPECT_EQ(isNull, invalid);
        isNull = false;
        int64_t high = 0;
        uint64_t low = 0;
        CastStringToDecimal128RoundUpRetNull(&isNull, inputs[i].data(), lengths[i], 38, 2, &high, &low);
        EXPECT_EQ(isNull, invalid);
        EXPECT_EQ(Decimal128(high, low), Decimal128(expected[i]));
    }
    BatchCastStringToDecimal64RoundUpRetNull(null64, data, lengths, out64, 3, 2, count);
    EXPECT_FALSE(null64[7]);
    EXPECT_EQ(out64[7], 999);
    EXPECT_TRUE(null64[8]);
}

TEST(DecimalStringRoundTest, ContextCastsRespectScaleAndNulls)
{
    op::ExecutionContext context;
    auto ptr = reinterpret_cast<int64_t>(&context);
    std::string input = "-1.235E+1";
    uint8_t *data[] = {reinterpret_cast<uint8_t *>(input.data()), nullptr};
    int32_t lengths[] = {static_cast<int32_t>(input.size()), 0};
    bool nulls[] = {false, true};
    int64_t out64[] = {1, 1};
    Decimal128 out128[] = {Decimal128(1), Decimal128(1)};
    BatchCastStringToDecimal64RoundUp(ptr, data, lengths, nulls, out64, 18, 3, 2);
    BatchCastStringToDecimal128RoundUp(ptr, data, lengths, nulls, out128, 38, 3, 2);
    EXPECT_FALSE(context.HasError());
    EXPECT_EQ(out64[0], -12350);
    EXPECT_EQ(out128[0], Decimal128(-12350));
    EXPECT_EQ(out64[1], 0);
    EXPECT_EQ(out128[1], Decimal128(0));
    EXPECT_EQ(CastStringToDecimal64RoundUp(ptr, "9.995", 5, false, 3, 2), 0);
    EXPECT_TRUE(context.HasError());
}

TEST(DecimalStringRoundTest, CarryAtPrecision38)
{
    bool isNull = false;
    int64_t high = 0;
    uint64_t low = 0;
    std::string input(38, '9');
    input += ".4";
    CastStringToDecimal128RoundUpRetNull(&isNull, input.data(), input.size(), 38, 0, &high, &low);
    EXPECT_FALSE(isNull);
    EXPECT_EQ(Decimal128(high, low), Decimal128(kPowersOfTen[38] - 1));
    input.back() = '5';
    CastStringToDecimal128RoundUpRetNull(&isNull, input.data(), input.size(), 38, 0, &high, &low);
    EXPECT_TRUE(isNull);
}
} // namespace omniruntime::codegen::function
