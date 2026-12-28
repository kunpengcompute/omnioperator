/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Floating-point comparison and ordering tests.
 */
#include "type/floating_point_util.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>
#include "gtest/gtest.h"

namespace omniruntime::type {
namespace {
template <typename T>
T NanWithPayload()
{
    // A negative quiet NaN with a nonzero payload, distinct from quiet_NaN().
    using Bits = std::conditional_t<sizeof(T) == 4, uint32_t, uint64_t>;
    const Bits bits = sizeof(T) == 4 ? 0xffc00001U : 0xfff8000000000001ULL;
    T value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

template <typename T>
void CheckComparisons()
{
    using Limits = std::numeric_limits<T>;
    using FP = FloatingPointUtil;
    struct Sample {
        T value;
        int rank;
    };
    const Sample samples[] = {
        {-Limits::infinity(), 0}, {Limits::lowest(), 1}, {T(-1), 2}, {-Limits::denorm_min(), 3},
        {-T(0), 4}, {T(0), 4}, {Limits::denorm_min(), 5}, {T(1), 6}, {std::nextafter(T(1), T(2)), 7},
        {Limits::max(), 8}, {Limits::infinity(), 9}, {Limits::quiet_NaN(), 10}, {NanWithPayload<T>(), 10}
    };
    for (const auto &left : samples) {
        SCOPED_TRACE(left.rank);
        EXPECT_EQ(FP::IsNaN(left.value), left.rank == 10);
        for (const auto &right : samples) {
            SCOPED_TRACE(right.rank);
            const auto a = left.value;
            const auto b = right.value;
            const int expected = left.rank == right.rank ? 0 : (left.rank < right.rank ? -1 : 1);
            const T keyA = FP::NormalizeForHash(a);
            const T keyB = FP::NormalizeForHash(b);
            EXPECT_EQ(std::memcmp(&keyA, &keyB, sizeof(T)) == 0, expected == 0);
            EXPECT_TRUE(FP::Equals(keyA, a));
            EXPECT_TRUE(a != T(0) || !std::signbit(keyA));
            EXPECT_EQ(FP::Compare(a, b), expected);
            EXPECT_EQ(FP::Equals(a, b), left.rank == right.rank);
            EXPECT_EQ(FP::NotEquals(a, b), left.rank != right.rank);
            EXPECT_EQ(FP::LessThan(a, b), left.rank < right.rank);
            EXPECT_EQ(FP::LessThanOrEqual(a, b), left.rank <= right.rank);
            EXPECT_EQ(FP::GreaterThan(a, b), left.rank > right.rank);
            EXPECT_EQ(FP::GreaterThanOrEqual(a, b), left.rank >= right.rank);
        }
    }
}

template <typename T>
void CheckSort()
{
    using FP = FloatingPointUtil;
    const T inf = std::numeric_limits<T>::infinity();
    const T nan = std::numeric_limits<T>::quiet_NaN();
    std::vector<T> values{nan, inf, T(0), T(-1), NanWithPayload<T>(), -inf, -T(0), T(1)};
    const std::vector<T> expected{-inf, T(-1), T(0), T(0), T(1), inf, nan, nan};
    std::sort(values.begin(), values.end(), FP::LessThan<T>);
    EXPECT_TRUE(std::equal(values.begin(), values.end(), expected.begin(), FP::Equals<T>));
    std::sort(values.begin(), values.end(), FP::GreaterThan<T>);
    EXPECT_TRUE(std::equal(values.begin(), values.end(), expected.rbegin(), FP::Equals<T>));
}

TEST(FloatingPointUtilTest, FloatComparisons)
{
    CheckComparisons<float>();
}

TEST(FloatingPointUtilTest, DoubleComparisons)
{
    CheckComparisons<double>();
}

TEST(FloatingPointUtilTest, SortAscendingAndDescending)
{
    CheckSort<float>();
    CheckSort<double>();
}
} // namespace
} // namespace omniruntime::type
