/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2024-2024. All rights reserved.
 * Description: DecimalOperations
 */

#include <vector>
#include "gtest/gtest.h"
#include "codegen/functions/dtoa.h"

using namespace omniruntime::codegen::function;
namespace DtoaTest {

void ExpectEq(int *res, int *expect, int len)
{
    for (int i = 0; i < len; i++) {
        EXPECT_EQ(res[i], expect[i]);
    }
}
TEST(FDBigInteger, Mul)
{
    char digit[] = "4237896478126318254871286731";
    FDBigInteger a(4, digit, 0, 28);
    int expect1[] = {1073222603, 1669324860, -1896826123, 0};
    ExpectEq(expect1, a.GetData(), 4);

    FDBigInteger a2 = a.MulBy10();
    int expect2[] = {2142291438, -486620582, -1788392043, 5};
    ExpectEq(expect2, a2.GetData(), 4);
}

TEST(FDBigInteger, LeftShift)
{
    char digit[] = "4237896478126318254871286731";
    FDBigInteger a(4, digit, 0, 28);
    FDBigInteger a2 = a.LeftShift(123);
    int expect2[] = {1476395008, -503332706, -1424228607, 74941911};
    ExpectEq(expect2, a2.GetData(), 4);
}

TEST(FDBigInteger, AddAndCmp)
{
    char digit[] = "4237896478126318254871286731";
    FDBigInteger a(4, digit, 0, 28);
    FDBigInteger a2 = a.LeftShift(123);
    int res = a.AddAndCmp(a, a2);
    EXPECT_EQ(-1, res);
}

TEST(FDBigInteger, DoubleToStringTest)
{
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(-1.7976931348623157E308), "-1.7976931348623157E308");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(1.23E34), "1.23E34");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(3.1415926535437834), "3.1415926535437833");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(-9.881086091829435E16), "-9.8810860918294352E16");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(37.9853125), "37.9853125");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(0.000001), "1.0E-6");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(0.9999999), "0.9999999");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(1.7976931348623157E308), "1.7976931348623157E308");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(std::numeric_limits<double>::infinity()), "Infinity");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(-std::numeric_limits<double>::infinity()), "-Infinity");
    EXPECT_EQ(DoubleToString::DoubleToStringConverter(std::numeric_limits<double>::quiet_NaN()), "NaN");
}

TEST(DoubleToString, SparkFloatBoundaryStrings)
{
    EXPECT_EQ(DoubleToString::FloatToStringConverter(static_cast<float>(9007199254740993LL)), "9.007199E15");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(-2147483648.0f), "-2.1474836E9");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(123456789.0f), "1.2345679E8");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(9999999.0f), "9999999.0");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(1e7f), "1.0E7");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(1e-3f), "0.001");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(1e-4f), "1.0E-4");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(-0.0f), "-0.0");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(std::numeric_limits<float>::min()), "1.1754944E-38");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(std::numeric_limits<float>::denorm_min()), "1.4E-45");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(std::numeric_limits<float>::max()), "3.4028235E38");
}

TEST(DoubleToString, FloatToStringTest)
{
    // Regression: the 32-bit Dtoa branch used to advance the remainder before
    // extracting the current digit, skipping/corrupting a digit for floats.
    const float values[] = {3.1415925f, 1234.5677f, 37.9853125f, -2.7182817f};
    for (float value : values) {
        const std::string str = DoubleToString::FloatToStringConverter(value);
        EXPECT_FLOAT_EQ(std::stof(str), value) << "value=" << value << ", str=" << str;
    }
    EXPECT_EQ(DoubleToString::FloatToStringConverter(std::numeric_limits<float>::infinity()), "Infinity");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(-std::numeric_limits<float>::infinity()), "-Infinity");
    EXPECT_EQ(DoubleToString::FloatToStringConverter(std::numeric_limits<float>::quiet_NaN()), "NaN");
}
}
