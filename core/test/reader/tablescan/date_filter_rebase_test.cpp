/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <gtest/gtest.h>
#include <cstdint>
#include <memory>
#include <unordered_set>

#include "reader/common/DateFilterRebase.h"
#include "reader/common/Filter.h"
#include "reader/common/JulianGregorianRebase.h"

using namespace common;

namespace {

// Covers year 1 through 1700, so every switch point and the October 1582 cutover.
constexpr int64_t kWindowBegin = -720000;
constexpr int64_t kWindowEnd = -98000;

int64_t StoredToSpark(int64_t storedDay)
{
    static JulianGregorianRebaseDays rebase;
    return rebase.RebaseJulianToGregorianDays(static_cast<int32_t>(storedDay));
}

void ExpectExactOverWindow(const Filter &sparkFilter, const Filter &storedFilter)
{
    for (int64_t day = kWindowBegin; day <= kWindowEnd; ++day) {
        ASSERT_EQ(storedFilter.testInt64(day), sparkFilter.testInt64(StoredToSpark(day))) << "stored day " << day;
    }
}

} // namespace

TEST(DateFilterRebaseTest, ModernKeysKeepTheSameFilter)
{
    auto values = std::make_shared<BigintValues>(std::unordered_set<int64_t>{10956, 18321, 18628}, false);
    EXPECT_EQ(rebaseDateFilterToStoredDays(values), values);

    auto range = std::make_shared<BigintRange>(-141427, 20000, false);
    EXPECT_EQ(rebaseDateFilterToStoredDays(range), range);
}

TEST(DateFilterRebaseTest, ValuesMatchRebasedDaysExactly)
{
    // 1000-12-26 and 1999-12-31 come from the reported query.
    std::unordered_set<int64_t> keys{-353926, 10956};

    // A Spark day two stored days rebase to, and a Spark day no stored day rebases to.
    int64_t collision = 0;
    int64_t gap = 0;
    for (int64_t day = kWindowBegin; day < kWindowEnd && (collision == 0 || gap == 0); ++day) {
        const int64_t current = StoredToSpark(day);
        const int64_t next = StoredToSpark(day + 1);
        if (collision == 0 && current == next) {
            collision = current;
        }
        if (gap == 0 && next > current + 1) {
            gap = current + 1;
        }
    }
    ASSERT_NE(collision, 0);
    ASSERT_NE(gap, 0);
    keys.insert(collision);
    keys.insert(gap);

    BigintValues sparkFilter(keys, false);
    auto storedFilter = rebaseDateFilterToStoredDays(std::make_shared<BigintValues>(keys, false));
    ASSERT_NE(storedFilter, nullptr);
    ExpectExactOverWindow(sparkFilter, *storedFilter);
    EXPECT_TRUE(storedFilter->testInt64(10956));
    EXPECT_FALSE(storedFilter->testNull());
}

TEST(DateFilterRebaseTest, RangeMatchesRebasedDaysExactly)
{
    BigintRange sparkFilter(-400000, -141000, false);
    auto storedFilter = rebaseDateFilterToStoredDays(std::make_shared<BigintRange>(-400000, -141000, false));
    ASSERT_NE(storedFilter, nullptr);
    ExpectExactOverWindow(sparkFilter, *storedFilter);
}

TEST(DateFilterRebaseTest, KeysOnlyInTheCutoverGapRejectEveryStoredDay)
{
    int64_t gap = 0;
    for (int64_t day = -141500; day < -141400; ++day) {
        if (StoredToSpark(day + 1) > StoredToSpark(day) + 1) {
            gap = StoredToSpark(day) + 1;
            break;
        }
    }
    ASSERT_NE(gap, 0);
    auto storedFilter =
        rebaseDateFilterToStoredDays(std::make_shared<BigintValues>(std::unordered_set<int64_t>{gap}, false));
    ASSERT_NE(storedFilter, nullptr);
    EXPECT_EQ(storedFilter->kind(), FilterKind::kAlwaysFalse);
}
