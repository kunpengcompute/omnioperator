/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include <limits>
#include "reader/common/PredicateCondition.h"

namespace common {
namespace {
bool Matches(PredicateOperatorType op, double x, double rhs)
{
    using omniruntime::type::FloatingPointUtil;
    switch (op) {
        case EQUAL_TO: return FloatingPointUtil::Equals(x, rhs);
        case GREATER_THAN: return FloatingPointUtil::GreaterThan(x, rhs);
        case GREATER_THAN_OR_EQUAL: return FloatingPointUtil::GreaterThanOrEqual(x, rhs);
        case LESS_THAN: return FloatingPointUtil::LessThan(x, rhs);
        case LESS_THAN_OR_EQUAL: return FloatingPointUtil::LessThanOrEqual(x, rhs);
        default: return false;
    }
}

void CheckDoublePredicate(bool withNulls)
{
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    const double input[] = {nan, -inf, -0.0, 0.0, inf, -1.5, 1.5, -nan, 4.0};
    for (int size : {1, 2, 7, 8, 9, 15, 16, 17, 63, 64, 65, 4097}) {
        Vector<double> values(size);
        std::vector<BaseVector *> batch{&values};
        for (int i = 0; i < size; ++i) {
            values.SetValue(i, input[i % 9]);
            if (withNulls && i % 7 == 0) {
                values.SetNull(i);
            }
        }
        for (auto op : {EQUAL_TO, GREATER_THAN, GREATER_THAN_OR_EQUAL, LESS_THAN, LESS_THAN_OR_EQUAL}) {
            for (double rhs : {nan, -nan, -inf, inf, -0.0, 0.0, -1.5, 1.5}) {
                LeafPredicateCondition<double> leaf(op, 0, rhs);
                leaf.init(size);
                const auto result = leaf.compute(batch);
                for (int i = 0; i < size; ++i) {
                    const bool unknown = withNulls && i % 7 == 0;
                    const int bit = 1 << (i % 8);
                    ASSERT_EQ(unknown, (result.unknownBits[i / 8] & bit) != 0);
                    ASSERT_EQ(!unknown && Matches(op, input[i % 9], rhs), (result.trueBits[i / 8] & bit) != 0)
                        << "size=" << size << " op=" << op << " row=" << i << " rhs=" << rhs;
                }
                const int last = (size - 1) / 8;
                ASSERT_EQ(0, (result.trueBits[last] | result.unknownBits[last]) & ~validBitsMask(size, last));
            }
        }
    }
}

TEST(DoublePredicateTest, SparkOrdering)
{
    CheckDoublePredicate(false);
}

TEST(DoublePredicateTest, NullableSparkOrdering)
{
    CheckDoublePredicate(true);
}
} // namespace
} // namespace common
