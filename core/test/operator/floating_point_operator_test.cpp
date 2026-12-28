/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark floating-point semantics in MIN and MAX.
 */
#include <gtest/gtest.h>
#include "operator/aggregation/aggregator/floating_extrema.h"

namespace omniruntime::op {
namespace {
template <typename T>
void CheckBatchMerge()
{
    const T nan = std::numeric_limits<T>::quiet_NaN();
    const T inf = std::numeric_limits<T>::infinity();
    T minimum = std::numeric_limits<T>::max();
    T maximum = std::numeric_limits<T>::lowest();
    auto minFlag = AggValueState::EMPTY_VALUE;
    auto maxFlag = AggValueState::EMPTY_VALUE;
    MergeFloatingBatch<false>(minimum, minFlag, nan);
    MergeFloatingBatch<true>(maximum, maxFlag, -inf);
    EXPECT_TRUE(std::isnan(minimum));
    EXPECT_EQ(maximum, -inf);
    EXPECT_EQ(minFlag, AggValueState::NORMAL);
    EXPECT_EQ(maxFlag, AggValueState::NORMAL);
    MergeFloatingBatch<false>(minimum, minFlag, inf);
    MergeFloatingBatch<true>(maximum, maxFlag, nan);
    MergeFloatingBatch<false>(minimum, minFlag, nan);
    MergeFloatingBatch<true>(maximum, maxFlag, inf);
    EXPECT_EQ(minimum, inf);
    EXPECT_TRUE(std::isnan(maximum));
}

TEST(FloatingPointOperatorTest, MergeReducedBatches)
{
    CheckBatchMerge<float>();
    CheckBatchMerge<double>();
}

template <typename T>
void CheckFloatingReduction()
{
    const T nan = std::numeric_limits<T>::quiet_NaN();
    const T inf = std::numeric_limits<T>::infinity();
    const T input[] = {nan, inf, -inf, T(7), nan};
    const int32_t ids[] = {1, 0, 2, 4, 3};
    uint8_t nulls[] = {1, 1, 1, 1, 1};
    T result = 0;
    EXPECT_FALSE((ReduceFloating<false, T, false, false>(input, nullptr, nullptr, 0, result)));
    EXPECT_FALSE((ReduceFloating<true, T, false, true>(input, nullptr, nulls, 5, result)));
    EXPECT_TRUE((ReduceFloating<false, T, false, false>(input, nullptr, nullptr, 1, result)));
    EXPECT_TRUE(std::isnan(result));
    EXPECT_TRUE((ReduceFloating<false, T, false, false>(input, nullptr, nullptr, 2, result)));
    EXPECT_EQ(result, inf);
    EXPECT_TRUE((ReduceFloating<true, T, false, false>(input, nullptr, nullptr, 5, result)));
    EXPECT_TRUE(std::isnan(result));
    EXPECT_TRUE((ReduceFloating<true, T, true, false>(input, ids, nullptr, 5, result)));
    EXPECT_TRUE(std::isnan(result));
    EXPECT_TRUE((ReduceFloating<false, T, true, false>(input, ids + 1, nullptr, 1, result)));
    EXPECT_TRUE(std::isnan(result));
    EXPECT_TRUE((ReduceFloating<false, T, true, false>(input, ids, nullptr, 2, result)));
    EXPECT_EQ(result, inf);
    nulls[2] = 0;
    EXPECT_TRUE((ReduceFloating<true, T, true, true>(input, ids, nulls, 5, result)));
    EXPECT_EQ(result, -inf);
    nulls[1] = 0;
    EXPECT_TRUE((ReduceFloating<true, T, true, true>(input, ids, nulls, 5, result)));
    EXPECT_TRUE(std::isnan(result));
    EXPECT_TRUE((ReduceFloating<false, T, true, true>(input, ids, nulls, 5, result)));
    EXPECT_EQ(result, -inf);
}

TEST(FloatingPointOperatorTest, FloatingReduction)
{
    CheckFloatingReduction<float>();
    CheckFloatingReduction<double>();
}
} // namespace
} // namespace omniruntime::op
