/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Operator-side ownership of sorted spill runs.
 */
#ifndef OMNI_RUNTIME_SORTED_SPILL_H
#define OMNI_RUNTIME_SORTED_SPILL_H

#include <algorithm>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "memory/ub_policy.h"
#include "operator/config/operator_config.h"
#include "operator/operator.h"
#include "operator/spill/spiller.h"
#include "util/config/QueryConfig.h"

namespace omniruntime::op {
inline void BindSortedUbPolicy(OperatorConfig& operatorConfig, const config::QueryConfig& queryConfig,
                               mem::UbOperator op)
{
    operatorConfig.SetUbPolicy(queryConfig.ubPolicy(op, operatorConfig.GetUbPolicy()));
}

// One instance per Sort, Window or grouped HashAgg. The operator still decides
// when to spill and owns the input until the complete run has been written.
class SortedSpill {
public:
    void Start(const type::DataTypes& types, const std::vector<int32_t>& columns, const std::vector<SortOrder>& orders,
               const OperatorConfig& config, const char* tag)
    {
        auto* spillConfig = config.GetSpillConfig();
        writer = std::make_unique<Spiller>(types, columns, orders, spillConfig->GetSpillPath(),
                                           spillConfig->GetMaxSpillBytes(), spillConfig->GetWriteBufferSize(),
                                           spillConfig->IsSpillCompressEnabled(), tag);
    }

    template <typename... Args>
    ErrorCode Write(Args... args)
    {
        const auto result = writer->Spill(args...);
        if (result == ErrorCode::SUCCESS) {
            RecordBytes(*writer);
        }
        return result;
    }

    uint32_t StartMerge(Operator& node, bool compactHashAgg = false, bool compareWithHashVal = false)
    {
        // Until the reader handoff succeeds the Spiller owns all files,
        // including when opening one of the later readers throws.
        if (!writer) {
            throw exception::OmniException("SPILL_FAILED", "Spill writer already closed.");
        }
        auto owner = std::move(writer);
        auto files = owner->FinishSpill();
        // HashAgg can run out of borrowable space and create many disk-only
        // runs. Limit those readers before opening the final merge.
        const bool compact = compactHashAgg && node.ubBorrowEnabled();
        const bool diskAgg = compact && !owner->isSpillCompressEnable();
        const auto readers = diskAgg && files.size() > Spiller::kDefaultMaxMergeFanIn ?
                                 owner->DiskAggReaderLimit(node.pool()) :
                                 Spiller::kDefaultMaxMergeFanIn;
        if (compact && files.size() > readers) {
            const auto result = diskAgg ? owner->CompactDiskAggRuns(files, readers, compareWithHashVal) :
                                          owner->CompactSpillFiles(files, readers, compareWithHashVal);
            if (result != ErrorCode::SUCCESS) {
                throw exception::OmniException(GetErrorCode(result), GetErrorMessage(result));
            }
            RecordBytes(*owner);
            auto& peak = node.stats().spillScratchPeakBytes;
            peak = std::max(peak, owner->ScratchPeakBytes());
        }
        ErrorCode error = ErrorCode::READ_FAILED;
        merger.reset(
            owner->CreateSpillMerger(files, owner->isSpillCompressEnable(), compareWithHashVal, node.pool(), &error));
        if (!merger) {
            if (error != ErrorCode::SUCCESS) {
                throw exception::OmniException(GetErrorCode(error), GetErrorMessage(error));
            }
            throw exception::OmniException("SPILL_FAILED", "Create spill merger failed.");
        }
        return static_cast<uint32_t>(files.size());
    }

    void Close() noexcept
    {
        writer.reset();
        merger.reset();
    }

    std::unique_ptr<Spiller> writer;
    std::unique_ptr<SpillMerger> merger;
    uint64_t spilledBytes = 0;
    uint64_t diskBytes = 0;

private:
    // Keep logical bytes independent of the physical counter. Only the
    // physical counter includes writes made by intermediate merge passes.
    void RecordBytes(const Spiller& spiller)
    {
        spilledBytes = spiller.GetSpilledBytes();
        diskBytes = spiller.GetDiskSpilledBytes();
    }
};
} // namespace omniruntime::op

#endif // OMNI_RUNTIME_SORTED_SPILL_H
