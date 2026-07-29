/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 */

#ifndef OMNI_OPERATOR_JOIN_DYNAMIC_FILTER_GENERATION_H
#define OMNI_OPERATOR_JOIN_DYNAMIC_FILTER_GENERATION_H

#include <memory>
#include <optional>
#include <vector>

#include "operator/operator.h"
#include "plannode/planNode.h"

namespace omniruntime::op {

// Why HashBuilder must not walk the hash table to build a dynamic filter.
//
// Generation is the ForEachKV / ForEachValue scan of every build key. That work is wasted
// when the filter cannot change what TableScan reads, and on BHJ it also delays the probe
// pipeline (LookupJoin waits for build, then pushdown, then scan).
enum class DynamicFilterGenerationSkip : int8_t {
    kNone = 0,
    // SHJ: probe pipeline is shuffle read → LookupJoin. ed74b2b98 already covers this.
    kShuffledJoin,
    // Probe operators have no identity path to canAddDynamicFilter() (typically TableScan).
    kProbeCannotReceive,
    // The join emits its unmatched probe rows, so filtering the probe side would lose them.
    kJoinKeepsUnmatchedProbeRows,
};

// Filtering the probe side only leaves this join's own output unchanged when probe rows that miss
// the build table are not part of it. LEFT / FULL / EXISTENCE keep them, LEFT_ANTI keeps exactly
// them, and so does a RIGHT join whose build is the left input.
inline bool JoinDropsUnmatchedProbeRows(JoinType joinType, BuildSide buildSide)
{
    return joinType == OMNI_JOIN_TYPE_INNER || joinType == OMNI_JOIN_TYPE_LEFT_SEMI ||
        (joinType == OMNI_JOIN_TYPE_RIGHT && buildSide == OMNI_BUILD_RIGHT);
}

// Plan-only: SHJ. Probe reachability is decided by the operator walk below (same as Driver).
DynamicFilterGenerationSkip GetDynamicFilterGenerationSkipReason(const HashJoinNode &join);

// After probe operators exist: shuffle, then walk identityProjections_ like Driver::pushdownFilters.
DynamicFilterGenerationSkip GetDynamicFilterGenerationSkipReason(
    const HashJoinNode &join, const std::vector<std::shared_ptr<Operator>> &probeOperators);

bool ProbeOperatorsCanReceiveDynamicFilter(
    const std::vector<std::shared_ptr<Operator>> &probeOperators, std::optional<uint32_t> joinKeyChannel);

inline bool ShouldGenerateDynamicFilters(const HashJoinNode &join)
{
    return GetDynamicFilterGenerationSkipReason(join) == DynamicFilterGenerationSkip::kNone;
}

inline bool ShouldGenerateDynamicFilters(
    const HashJoinNode &join, const std::vector<std::shared_ptr<Operator>> &probeOperators)
{
    return GetDynamicFilterGenerationSkipReason(join, probeOperators) == DynamicFilterGenerationSkip::kNone;
}

const char *DynamicFilterGenerationSkipName(DynamicFilterGenerationSkip reason);

} // namespace omniruntime::op

#endif
