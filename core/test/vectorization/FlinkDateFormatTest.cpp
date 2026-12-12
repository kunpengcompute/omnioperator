/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink DATE_FORMAT year-of-era and session time zone tests.
 */

#include <gtest/gtest.h>

#include "vectorization/functions/FlinkDateTimeFunctions.h"

using omniruntime::vectorization::FlinkDateFormatFunction;

TEST(FlinkDateFormatTest, FormatsYearOfEraWithFourDigits)
{
    FlinkDateFormatFunction<void> function;
    std::string result;
    ASSERT_TRUE(function.call(result, -62135510400000LL, "yyyy-MM-dd"));
    EXPECT_EQ("0001-01-02", result);
    ASSERT_TRUE(function.call(result, -62167219200000LL, "yyyy-MM-dd"));
    EXPECT_EQ("0001-01-01", result);
    ASSERT_TRUE(function.call(result, 253402300800000LL, "yyyy-MM-dd"));
    EXPECT_EQ("+10000-01-01", result);
}

TEST(FlinkDateFormatTest, AppliesZoneOffsetAtTheInstant)
{
    FlinkDateFormatFunction<void> function;
    std::string result;
    ASSERT_TRUE(function.call(result, -1, "HH:mm"));
    EXPECT_EQ("23:59", result);
    ASSERT_TRUE(function.call(result, 1710053999999LL, "HH:mm", "America/New_York"));
    EXPECT_EQ("01:59", result);
    ASSERT_TRUE(function.call(result, 1710054000000LL, "HH:mm", "America/New_York"));
    EXPECT_EQ("03:00", result);
}
