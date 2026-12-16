/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2020-2024. All rights reserved.
 */
#ifndef __OMNI_OPERATOR_H__
#define __OMNI_OPERATOR_H__

#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

#include "execution_context.h"
#include "status.h"
#include "vector/vector_batch.h"
#include "vector/vector_helper.h"
#include "metrics/metrics.h"
#include "compute/reason.h"
#include "compute/operator_stats.h"
#include "reader/common/Filter.h"

namespace omniruntime {
namespace op {
using namespace omniruntime::vec;
using namespace omniruntime::compute;

struct IdentityProjection {
    IdentityProjection(uint32_t _inputChannel, uint32_t _outputChannel)
        : inputChannel(_inputChannel), outputChannel(_outputChannel) {}

    uint32_t inputChannel;
    uint32_t outputChannel;
};

inline std::optional<uint32_t> GetIdentityInputChannel(
    const std::vector<IdentityProjection> &projections, uint32_t outputChannel)
{
    for (const auto &p : projections) {
        if (p.outputChannel == outputChannel) {
            return p.inputChannel;
        }
    }
    return std::nullopt;
}

class Operator {
public:
    Operator()
        : sourceTypes(nullptr),
          executionContext(std::make_unique<ExecutionContext>()),
          inputVecBatch(nullptr),
          status(OMNI_STATUS_NORMAL)
    {
    }

    virtual ~Operator()
    {
    }

    virtual int32_t AddInput(omniruntime::vec::VectorBatch* vecBatch) = 0;

    virtual int32_t GetOutput(omniruntime::vec::VectorBatch** result) = 0;

    static void DeleteOperator(Operator* op)
    {
        op->Close();
        delete op;
    }

    OmniStatus GetStatus()
    {
        return status;
    }

    void SetStatus(OmniStatus omniStatus)
    {
        this->status = omniStatus;
    };

    virtual OmniStatus Init()
    {
        return OMNI_STATUS_NORMAL;
    }

    virtual OmniStatus Close()
    {
        return OMNI_STATUS_NORMAL;
    }

    virtual uint64_t GetSpilledBytes()
    {
        return 0;
    }

    virtual uint64_t GetUsedMemBytes()
    {
        return 0;
    }

    virtual uint64_t GetTotalMemBytes()
    {
        return 0;
    }

    virtual std::vector<uint64_t> GetSpecialMetricsInfo()
    {
        return {};
    }

    // Obtains the number of keys in the hashmap object.
    virtual uint64_t GetHashMapUniqueKeys()
    {
        return 0;
    }

    virtual VectorBatch* AlignSchema(VectorBatch* inputVecBatch)
    {
        return inputVecBatch;
    }

    omniruntime::vec::VectorBatch* GetInputVecBatch()
    {
        return inputVecBatch;
    }

    void SetInputVecBatch(vec::VectorBatch* inVecBatch)
    {
        inputVecBatch = inVecBatch;
    }

    // no need to clear memory when exception, so we have to reset
    void ResetInputVecBatch()
    {
        inputVecBatch = nullptr;
    }

    virtual BlockingReason IsBlocked(ContinueFuture* future)
    {
        return BlockingReason::kNotBlocked;
    }

    virtual void noMoreInput()
    {
        noMoreInput_ = true;
    }

    virtual void setNoMoreInput(bool noMoreInput)
    {
        noMoreInput_ = noMoreInput;
    }

    virtual bool needsInput()
    {
        return status != OMNI_STATUS_FINISHED && !noMoreInput_;
    }

    bool isFinished()
    {
        return status == OMNI_STATUS_FINISHED;
    }

    bool hasInputedData()
    {
        return hasInputedData_;
    }

    void setInputedData(bool hasInputedData)
    {
        this->hasInputedData_ = hasInputedData;
    }

    OperatorStats stats(bool clear)
    {
        OperatorStats stats = stats_;
        if (clear) {
            stats = stats_;
            stats_.Clear();
        }
        return stats;
    }

    void SetOperatorType(string opType)
    {
        operatorType_ = opType;
    }

    const std::string& operatorType() const
    {
        return operatorType_;
    }

    const PlanNodeId& planNodeId() const
    {
        return planNodeId_;
    }

    void SetPlanNodeId(PlanNodeId nodeId)
    {
        planNodeId_ = nodeId;
    }

    int32_t GetOperatorId() const
    {
        return operatorId_;
    }

    void SetOperatorId(int32_t opId)
    {
        operatorId_ = opId;
    }

    /// True when this operator consumes a dynamically generated filter (TableScan).
    virtual bool canAddDynamicFilter() const
    {
        return false;
    }

    /// Whether accepting a filter also means rejecting every row that fails it. A scan may accept
    /// a filter only to prune row groups with it, which still helps but leaves non-matching rows
    /// in the output. Anything that rewrites itself on the strength of a pushed filter (see
    /// LookupJoinOperator::MaybeEnableReplaceWithDynamicFilter) has to ask this, not
    /// canAddDynamicFilter().
    virtual bool enforcesDynamicFilterPerRow() const
    {
        return false;
    }

    virtual void addDynamicFilter(uint32_t /*channel*/, ::common::FilterPtr /*filter*/) {}

    /// LookupJoin (and wrappers) expose build-side filters for Driver pushdown.
    virtual bool hasPendingDynamicFilters() const
    {
        return false;
    }

    virtual std::unordered_map<uint32_t, ::common::FilterPtr> getPendingDynamicFilters()
    {
        return {};
    }

    virtual void clearPendingDynamicFilters() {}

    /// Driver reports how many pending filters actually reached an operator
    /// with canAddDynamicFilter() (typically TableScan). Zero means the walk
    /// was blocked (e.g. ValueStream) and the join must keep probing.
    /// 'enforcedCount' counts the subset that landed on an operator which also filters rows by it.
    virtual void onDynamicFiltersPushed(size_t /*appliedCount*/, size_t /*enforcedCount*/) {}

    const std::vector<IdentityProjection> &identityProjections() const
    {
        return identityProjections_;
    }

    OperatorStats& stats()
    {
        return stats_;
    }

    void setInputOperatorCnt(int32_t cnt)
    {
        inputOperatorCnt_ = cnt;
    }

    OperatorStats stats_;

protected:
    int32_t* sourceTypes;
    std::unique_ptr<ExecutionContext> executionContext;
    vec::VectorBatch* inputVecBatch = nullptr;
    bool noMoreInput_{true};
    int32_t inputOperatorCnt_{0};
    /// Output columns that are verbatim copies of an input column. Driver::pushdownFilters walks
    /// this to remap a dynamic filter onto an upstream channel, i.e. registering a projection
    /// lets rows be removed from this operator's input. Only declare one when no other output
    /// depends on the removed rows: Window (frame values), TopN, TopNSort and WindowGroupLimit
    /// (rank cutoffs) would all produce different results, so they declare nothing.
    std::vector<IdentityProjection> identityProjections_;

    void FillPassthroughIdentity(int32_t colCount)
    {
        if (colCount <= 0) {
            return;
        }
        identityProjections_.reserve(static_cast<size_t>(colCount));
        for (int32_t i = 0; i < colCount; ++i) {
            identityProjections_.emplace_back(static_cast<uint32_t>(i), static_cast<uint32_t>(i));
        }
    }

    void FillOutputColIdentity(const std::vector<int32_t> &outputCols)
    {
        identityProjections_.reserve(outputCols.size());
        for (uint32_t i = 0; i < outputCols.size(); ++i) {
            if (outputCols[i] >= 0) {
                identityProjections_.emplace_back(static_cast<uint32_t>(outputCols[i]), i);
            }
        }
    }

    void CopyIdentityFrom(const Operator *inner)
    {
        if (inner == nullptr) {
            return;
        }
        const auto &src = inner->identityProjections();
        identityProjections_.insert(identityProjections_.end(), src.begin(), src.end());
    }

    void UpdateAddInputInfo(int32_t rowCount)
    {
        if (LIKELY(!IsDebugEnable())) {
            return;
        }
        metrics.UpdateAddInputInfo(rowCount, executionContext);
    }

    void UpdateGetOutputInfo(int32_t rowCount)
    {
        if (LIKELY(!IsDebugEnable())) {
            return;
        }
        metrics.UpdateGetOutputInfo(rowCount, executionContext);
    }

    void UpdateSpillFileInfo(uint32_t fileCount)
    {
        if (LIKELY(!IsDebugEnable())) {
            return;
        }
        metrics.UpdateSpillFileInfo(fileCount, executionContext);
    }

    void UpdateSpillTimesInfo()
    {
        if (LIKELY(!IsDebugEnable())) {
            return;
        }
        metrics.UpdateSpillTimesInfo(executionContext);
    }

    void UpdateCloseInfo()
    {
        if (LIKELY(!IsDebugEnable())) {
            return;
        }
        metrics.UpdateCloseInfo(executionContext);
    }

    void SetOperatorName(const std::string& operatorName)
    {
        operatorType_ = operatorName;
        if (LIKELY(!IsDebugEnable())) {
            return;
        }
        metrics.SetOperatorName(operatorName);
    }

    // update spilled metrics of encapsulate operator, such as SortExprOperator/HashAggregationWithExprOperator/WindowWithExprOperator
    // parameter op usually is SortOperator/HashAggregationOperator/WindowOperator
    void UpdateSpilledMetrics(Operator* op)
    {
        auto sortOpStats = op->stats();
        stats_.spilledBytes = sortOpStats.spilledBytes;
        stats_.spilledRows = sortOpStats.spilledRows;
    }

private:
    OmniStatus status;
    Metrics metrics;
    PlanNodeId planNodeId_;
    std::string operatorType_;
    int32_t operatorId_;
    // for pipeline
    bool hasInputedData_{false};
};
}  // namespace op
}  // namespace omniruntime
#endif