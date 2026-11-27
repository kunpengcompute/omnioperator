/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>

#include <cmath>
#include <limits>

#include "vectorization/functions/SparkPercentileState.h"

namespace omniruntime::vectorization {
using namespace type;

TEST(SparkPercentileStateTest, ReadsSparkIntegerBufferAndMergesFrequency)
{
    // Spark buffer: big-endian row length, UnsafeRow(-2, 3L), big-endian sentinel.
    const unsigned char spark[] = {
        0, 0, 0, 24, 0, 0, 0, 0, 0, 0, 0, 0,
        254, 255, 255, 255, 0, 0, 0, 0, 3, 0, 0, 0, 0, 0, 0, 0,
        255, 255, 255, 255
    };
    const std::string_view buffer(reinterpret_cast<const char *>(spark), sizeof(spark));
    SparkPercentileState state(OMNI_INT, 0);
    state.Merge(buffer);
    EXPECT_EQ(state.Serialize(), buffer);
    state.Add(10, 1);
    EXPECT_EQ(state.Evaluate({0.75, 0.5, 0.75, 1.0}, false), (std::vector<double>{1, -2, 1, 10}));
    EXPECT_EQ(state.Evaluate({0.0, 1.0}, true), (std::vector<double>{10, -2}));
}

TEST(SparkPercentileStateTest, KeepsDecimal128UnscaledValueAndSparkWireFormat)
{
    // Decimal(20, 2), -1.29 -> signed BigInteger bytes ff 7f in the variable region.
    const unsigned char spark[] = {
        0, 0, 0, 40, 0, 0, 0, 0, 0, 0, 0, 0,
        2, 0, 0, 0, 24, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0,
        255, 127, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        255, 255, 255, 255
    };
    const std::string_view buffer(reinterpret_cast<const char *>(spark), sizeof(spark));
    SparkPercentileState state(OMNI_DECIMAL128, 2);
    state.Merge(buffer);
    EXPECT_EQ(state.Serialize(), buffer);
    EXPECT_EQ(state.Evaluate({0.5}, false), std::vector<double>{-1.29});
    EXPECT_THROW(state.Merge(buffer.substr(0, buffer.size() - 1)), std::exception);
}

TEST(SparkPercentileStateTest, EmptyStateAndInvalidFrequency)
{
    SparkPercentileState state(OMNI_LONG, 0);
    state.Add(7, 0);
    EXPECT_EQ(state.Serialize(), std::string(4, static_cast<char>(0xff)));
    EXPECT_TRUE(state.Evaluate({0.5}, false).empty());
    EXPECT_THROW(state.Add(7, -1), std::exception);
    state.Add(7, 1);
    EXPECT_TRUE(state.Evaluate({}, false).empty());
}

TEST(SparkPercentileStateTest, SparkSignedZeroOrderSurvivesPartialAndFinal)
{
    const auto inf = std::numeric_limits<double>::infinity();
    SparkPercentileState left(OMNI_DOUBLE, 0), right(OMNI_DOUBLE, 0), merged(OMNI_DOUBLE, 0);
    left.Add(SparkPercentileState::DoubleKey(-inf), 1);
    left.Add(SparkPercentileState::DoubleKey(-0.0), 1);
    right.Add(SparkPercentileState::DoubleKey(0.0), 1);
    right.Add(SparkPercentileState::DoubleKey(inf), 1);
    right.Add(SparkPercentileState::DoubleKey(std::numeric_limits<double>::quiet_NaN()), 1);
    merged.Merge(left.Serialize());
    merged.Merge(right.Serialize());
    const auto result = merged.Evaluate({0.0, 0.125, 0.25, 0.5, 0.875, 1.0}, false);
    ASSERT_EQ(result.size(), 6U);
    EXPECT_EQ(result[0], -inf);
    EXPECT_EQ(result[1], -inf);
    EXPECT_EQ(result[2], 0.0);
    EXPECT_TRUE(std::signbit(result[2]));
    EXPECT_EQ(result[3], 0.0);
    EXPECT_FALSE(std::signbit(result[3]));
    EXPECT_TRUE(std::isnan(result[4]));
    EXPECT_TRUE(std::isnan(result[5]));
}

TEST(SparkPercentileStateTest, FloatKeepsNegativeZeroAndSkipsInterpolationBetweenEqualZeros)
{
    SparkPercentileState state(OMNI_FLOAT, 0);
    state.Add(SparkPercentileState::FloatKey(-0.0F), 1);
    EXPECT_TRUE(std::signbit(state.Evaluate({0.5}, false).at(0)));
    state.Add(SparkPercentileState::FloatKey(0.0F), 1);
    const auto result = state.Evaluate({0.0, 0.5, 1.0}, false);
    ASSERT_EQ(result.size(), 3U);
    EXPECT_TRUE(std::signbit(result[0]));
    EXPECT_TRUE(std::signbit(result[1]));
    EXPECT_FALSE(std::signbit(result[2]));
}
} // namespace omniruntime::vectorization
