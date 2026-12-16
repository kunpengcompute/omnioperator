/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 */

#include "dynamic_filter_generation.h"

#include "util/debug.h"

#include <sstream>
#include <string>

namespace omniruntime::op {
namespace {

// A non-field probe key is projected into a column LookupJoinWithExprOperator appends, so its
// channel does not exist upstream and LookupJoinOperator never publishes a filter for it. Any
// CAST on the key is therefore unpushable here, unlike a CAST inside an upstream projection.
std::optional<uint32_t> ProbeJoinKeyChannel(const HashJoinNode &join)
{
    if (join.LeftKeys().size() != 1 || join.LeftKeys()[0] == nullptr ||
        join.LeftKeys()[0]->GetType() != expressions::ExprType::FIELD_E) {
        return std::nullopt;
    }
    return static_cast<uint32_t>(static_cast<const expressions::FieldExpr *>(join.LeftKeys()[0])->colVal);
}

const char *ExprTypeName(expressions::ExprType type)
{
    switch (type) {
        case expressions::ExprType::LITERAL_E:
            return "LITERAL_E";
        case expressions::ExprType::FIELD_E:
            return "FIELD_E";
        case expressions::ExprType::BINARY_E:
            return "BINARY_E";
        case expressions::ExprType::UNARY_E:
            return "UNARY_E";
        case expressions::ExprType::IN_E:
            return "IN_E";
        case expressions::ExprType::IN_SUBQUERY_E:
            return "IN_SUBQUERY_E";
        case expressions::ExprType::BETWEEN_E:
            return "BETWEEN_E";
        case expressions::ExprType::IF_E:
            return "IF_E";
        case expressions::ExprType::SWITCH_E:
            return "SWITCH_E";
        case expressions::ExprType::COALESCE_E:
            return "COALESCE_E";
        case expressions::ExprType::IS_NULL_E:
            return "IS_NULL_E";
        case expressions::ExprType::SIMILAR_E:
            return "SIMILAR_E";
        case expressions::ExprType::FUNC_E:
            return "FUNC_E";
        case expressions::ExprType::LAMBDA_E:
            return "LAMBDA_E";
        case expressions::ExprType::PARAM_REF_E:
            return "PARAM_REF_E";
        case expressions::ExprType::INVALID_E:
            return "INVALID_E";
    }
    return "unknown";
}

std::string DescribeProbeKey(const HashJoinNode &join)
{
    const auto &keys = join.LeftKeys();
    std::ostringstream out;
    out << "keyCount=" << keys.size();
    if (keys.empty() || keys[0] == nullptr) {
        out << " key=null";
        return out.str();
    }
    const auto *key = keys[0];
    out << " keyType=" << ExprTypeName(key->GetType());
    if (key->GetType() == expressions::ExprType::FIELD_E) {
        out << " col=" << static_cast<const expressions::FieldExpr *>(key)->colVal;
    } else if (key->GetType() == expressions::ExprType::FUNC_E) {
        const auto *func = static_cast<const expressions::FuncExpr *>(key);
        out << " func=" << func->funcName << " args=" << func->arguments.size();
    }
    return out.str();
}

std::string DescribeIdentity(const std::vector<IdentityProjection> &projections)
{
    if (projections.empty()) {
        return "none";
    }
    std::ostringstream out;
    const size_t shown = projections.size() < 8 ? projections.size() : 8;
    for (size_t i = 0; i < shown; ++i) {
        if (i != 0) {
            out << ",";
        }
        out << projections[i].inputChannel << "->" << projections[i].outputChannel;
    }
    if (projections.size() > shown) {
        out << ",...(" << projections.size() << ")";
    }
    return out.str();
}

// One line per skipped join: the probe key, where the identity walk stopped, and every probe
// operator from the join back toward the source. input->output is the identity mapping.
void LogProbeCannotReceive(const HashJoinNode &join, const std::vector<std::shared_ptr<Operator>> &probeOperators)
{
    const auto channel = ProbeJoinKeyChannel(join);
    std::ostringstream detail;
    detail << DescribeProbeKey(join);
    if (!channel.has_value()) {
        detail << " block=key-not-single-field";
    } else if (probeOperators.empty()) {
        detail << " block=no-probe-ops ch=" << *channel;
    } else {
        std::optional<uint32_t> mapped = channel;
        bool blocked = false;
        for (int32_t j = static_cast<int32_t>(probeOperators.size()) - 1; j >= 0 && !blocked; --j) {
            auto *prev = probeOperators[static_cast<size_t>(j)].get();
            if (prev == nullptr) {
                continue;
            }
            if (prev->canAddDynamicFilter()) {
                detail << " block=reached-scan";
                blocked = true;
                break;
            }
            const auto next = GetIdentityInputChannel(prev->identityProjections(), *mapped);
            if (!next.has_value()) {
                const auto name = prev->operatorType().empty() ? std::string("?") : prev->operatorType();
                detail << " block=no-identity ch=" << *mapped << " at=" << name << "#" << prev->planNodeId();
                blocked = true;
                break;
            }
            mapped = next;
        }
        if (!blocked) {
            detail << " block=walk-ended-without-scan ch=" << *mapped;
        }
    }
    detail << " ops=";
    if (probeOperators.empty()) {
        detail << "none";
    }
    for (int32_t j = static_cast<int32_t>(probeOperators.size()) - 1; j >= 0; --j) {
        auto *prev = probeOperators[static_cast<size_t>(j)].get();
        if (j != static_cast<int32_t>(probeOperators.size()) - 1) {
            detail << " | ";
        }
        if (prev == nullptr) {
            detail << "null";
            continue;
        }
        const auto name = prev->operatorType().empty() ? std::string("?") : prev->operatorType();
        detail << name << "#" << prev->planNodeId();
        if (prev->canAddDynamicFilter()) {
            detail << " canAdd";
        }
        detail << " id=" << DescribeIdentity(prev->identityProjections());
    }
    LogDebug("DFP: probe-cannot-receive %s", detail.str().c_str());
}

} // namespace

const char *DynamicFilterGenerationSkipName(DynamicFilterGenerationSkip reason)
{
    switch (reason) {
        case DynamicFilterGenerationSkip::kNone:
            return "none";
        case DynamicFilterGenerationSkip::kShuffledJoin:
            return "shuffled-join";
        case DynamicFilterGenerationSkip::kProbeCannotReceive:
            return "probe-cannot-receive";
        case DynamicFilterGenerationSkip::kJoinKeepsUnmatchedProbeRows:
            return "join-keeps-unmatched-probe-rows";
    }
    return "unknown";
}

bool ProbeOperatorsCanReceiveDynamicFilter(
    const std::vector<std::shared_ptr<Operator>> &probeOperators, std::optional<uint32_t> joinKeyChannel)
{
    if (probeOperators.empty() || !joinKeyChannel.has_value()) {
        return false;
    }
    std::optional<uint32_t> mapped = joinKeyChannel;
    for (int32_t j = static_cast<int32_t>(probeOperators.size()) - 1; j >= 0; --j) {
        auto *prev = probeOperators[static_cast<size_t>(j)].get();
        if (prev == nullptr) {
            continue;
        }
        if (prev->canAddDynamicFilter()) {
            return true;
        }
        mapped = GetIdentityInputChannel(prev->identityProjections(), *mapped);
        if (!mapped.has_value()) {
            return false;
        }
    }
    return false;
}

DynamicFilterGenerationSkip GetDynamicFilterGenerationSkipReason(const HashJoinNode &join)
{
    if (join.IsShuffle()) {
        return DynamicFilterGenerationSkip::kShuffledJoin;
    }
    if (!JoinDropsUnmatchedProbeRows(join.GetJoinType(), join.GetBuildSide())) {
        return DynamicFilterGenerationSkip::kJoinKeepsUnmatchedProbeRows;
    }
    return DynamicFilterGenerationSkip::kNone;
}

DynamicFilterGenerationSkip GetDynamicFilterGenerationSkipReason(
    const HashJoinNode &join, const std::vector<std::shared_ptr<Operator>> &probeOperators)
{
    const auto planOnly = GetDynamicFilterGenerationSkipReason(join);
    if (planOnly != DynamicFilterGenerationSkip::kNone) {
        return planOnly;
    }
    const auto channel = ProbeJoinKeyChannel(join);
    if (!ProbeOperatorsCanReceiveDynamicFilter(probeOperators, channel)) {
        LogProbeCannotReceive(join, probeOperators);
        return DynamicFilterGenerationSkip::kProbeCannotReceive;
    }
    return DynamicFilterGenerationSkip::kNone;
}

} // namespace omniruntime::op
