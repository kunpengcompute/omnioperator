/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Compact ranges for Java 8 case conversion, independent of the process locale.
 */
#pragma once
#include <algorithm>
#include <cstdint>
#include <iterator>

namespace omniruntime::vectorization::unicode {
// Consecutive mappings with a common delta use step 1 or 2 (alternating case pairs).
// Single-code-point tables use the identity for expansions, handled by the caller.
struct CaseRange {
    int32_t first;
    int32_t last;
    int32_t delta;
    int32_t step;
};

template <size_t N>
inline int32_t Map(int32_t cp, const CaseRange (&ranges)[N], int32_t fallback)
{
    auto end = std::end(ranges);
    auto it = std::lower_bound(std::begin(ranges), end, cp,
        [](const CaseRange &range, int32_t key) { return range.last < key; });
    if (it == end || cp < it->first || (it->step == 2 && ((cp - it->first) & 1))) {
        return fallback;
    }
    return cp + it->delta;
}
} // namespace omniruntime::vectorization::unicode
