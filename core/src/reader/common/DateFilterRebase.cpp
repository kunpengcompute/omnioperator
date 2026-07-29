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

#include "DateFilterRebase.h"

#include <cstdint>
#include <limits>
#include <unordered_set>

#include "JulianGregorianRebase.h"

namespace common {
namespace {

constexpr int64_t kStoredDayMin = std::numeric_limits<int32_t>::min();
constexpr int64_t kStoredDayMax = std::numeric_limits<int32_t>::max();
// 1582-10-15. Stored days from here on rebase to themselves, and earlier ones to earlier days.
constexpr int64_t kFirstUnchangedDay = -141427;

// The conversion OrcRowReader::Next applies to DATE32 vectors.
int64_t StoredToSparkDay(int64_t storedDay)
{
    static JulianGregorianRebaseDays rebase;
    return rebase.RebaseJulianToGregorianDays(static_cast<int32_t>(storedDay));
}

// Smallest stored day whose Spark day is >= sparkDay, or kStoredDayMax + 1 if there is none.
// The rebase is non-decreasing, so the search is exact.
int64_t FirstStoredDayAtLeast(int64_t sparkDay)
{
    int64_t lo = kStoredDayMin;
    int64_t hi = kStoredDayMax + 1;
    while (lo < hi) {
        const int64_t mid = lo + (hi - lo) / 2;
        if (StoredToSparkDay(mid) >= sparkDay) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return lo;
}

FilterPtr EmptyFilter(bool nullAllowed)
{
    return nullAllowed ? IsNull::instance() : AlwaysFalse::instance();
}

FilterPtr RebaseRange(const BigintRange &range)
{
    const int64_t lower = range.lower() <= kStoredDayMin ? range.lower() : FirstStoredDayAtLeast(range.lower());
    const int64_t upper =
        range.upper() >= kFirstUnchangedDay ? range.upper() : FirstStoredDayAtLeast(range.upper() + 1) - 1;
    if (lower > upper) {
        return EmptyFilter(range.nullAllowed());
    }
    return std::make_shared<BigintRange>(lower, upper, range.nullAllowed());
}

FilterPtr RebaseValues(const BigintValues &values)
{
    std::unordered_set<int64_t> storedDays;
    storedDays.reserve(values.values().size());
    for (const int64_t sparkDay : values.values()) {
        if (sparkDay >= kFirstUnchangedDay) {
            storedDays.insert(sparkDay);
            continue;
        }
        // Two stored days rebase to one Spark day at each century switch, and none to the days
        // the October 1582 cutover skipped.
        for (int64_t day = FirstStoredDayAtLeast(sparkDay);
             day <= kStoredDayMax && StoredToSparkDay(day) == sparkDay; ++day) {
            storedDays.insert(day);
        }
    }
    if (storedDays.empty()) {
        return EmptyFilter(values.nullAllowed());
    }
    return std::make_shared<BigintValues>(storedDays, values.nullAllowed());
}

} // namespace

FilterPtr rebaseDateFilterToStoredDays(const FilterPtr &filter)
{
    if (filter == nullptr) {
        return filter;
    }
    switch (filter->kind()) {
        case FilterKind::kBigintRange: {
            const auto *range = filter->as<BigintRange>();
            return range->lower() >= kFirstUnchangedDay ? filter : RebaseRange(*range);
        }
        case FilterKind::kBigintValuesUsingHashTable: {
            const auto *values = filter->as<BigintValues>();
            return values->min() >= kFirstUnchangedDay ? filter : RebaseValues(*values);
        }
        default:
            // Dynamic filters are ranges, value sets or AlwaysFalse; the rest do not compare days.
            return filter;
    }
}

} // namespace common
