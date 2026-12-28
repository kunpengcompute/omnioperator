/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: hash join spill session, sticky writers, and build/probe handoff.
 */
#include "join_spill_state.h"

#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#include "join_sub_partitioner.h"
#include "operator/config/operator_config.h"
#include "operator/spill/spiller.h"
#include "type/data_type.h"
#include "util/debug.h"
#include "util/global_log.h"
#include "util/omni_exception.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"

namespace omniruntime::op {
namespace {

std::string NormalizeLocalSpillDir(const std::string& path)
{
    if (path.rfind("file://", 0) == 0) {
        return path.substr(7);
    }
    if (path.rfind("file:", 0) == 0) {
        return path.substr(5);
    }
    return path;
}

bool MkdirIfNeeded(const std::string& path)
{
    if (path.empty()) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_WRITE_FAILED", "Join spill directory is empty.");
    }
    if (mkdir(path.c_str(), 0750) == 0 || errno == EEXIST) {
        return true;
    }
    const int err = errno;
    throw omniruntime::exception::OmniException(
        "JOIN_SPILL_WRITE_FAILED", "Failed to create join spill directory '" + path + "': " + std::strerror(err));
}

omniruntime::vec::BaseVector* FlattenColumnForJoinSpill(omniruntime::vec::BaseVector* col,
                                                        omniruntime::mem::OmniTaskMemoryPool* pool)
{
    if (col == nullptr) {
        return nullptr;
    }
    const auto enc = col->GetEncoding();
    if (enc == omniruntime::vec::OMNI_DICTIONARY) {
        auto* flat = omniruntime::vec::VectorHelper::DecodeDictionaryVector(col, pool);
        delete col;
        return flat;
    }
    if (enc == omniruntime::vec::OMNI_ENCODING_CONST) {
        auto* flat = omniruntime::vec::VectorHelper::DecodeConstVector(col, pool);
        delete col;
        return flat;
    }
    return col;
}

std::vector<uint32_t> SortedUnique(const std::vector<uint32_t>& ids)
{
    std::vector<uint32_t> out = ids;
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

vec::BaseVector* CreateAllFalseVisitedFlag(int32_t rowCount, mem::OmniTaskMemoryPool* pool)
{
    auto* flags = new vec::Vector<bool>(rowCount, pool);
    for (int32_t i = 0; i < rowCount; ++i) {
        flags->SetValue(i, false);
    }
    return flags;
}

} // namespace

UniqueVecBatch CopyJoinSpillChunk(vec::VectorBatch* source, const std::vector<int32_t>& positions, size_t& offset,
                                  const type::DataTypes& types)
{
    if (!source || offset >= positions.size())
        return {};
    const auto columns = source->GetVectorCount();
    if (columns > types.GetSize()) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_WRITE_FAILED",
                                                    "Join spill batch does not match its column schema.");
    }
    const auto rows = static_cast<int32_t>(positions.size() - offset);
    UniqueVecBatch batch(new vec::VectorBatch(rows));
    batch->ResizeVectorCount(columns);
    for (int32_t i = 0; i < columns; ++i) {
        batch->SetVector(i, vec::VectorHelper::CopyPositionsVectorToPool(source->Get(i), positions.data() + offset, 0,
                                                                         rows, nullptr, 0));
    }
    offset = positions.size();
    return batch;
}

void FlattenBatchForJoinSpill(omniruntime::vec::VectorBatch* batch, mem::OmniTaskMemoryPool* pool)
{
    if (batch == nullptr) {
        return;
    }
    const int32_t n = batch->GetVectorCount();
    for (int32_t i = 0; i < n; ++i) {
        batch->SetVector(i, FlattenColumnForJoinSpill(batch->Get(i), pool));
    }
}

JoinSpillState::JoinSpillState(const std::string& spillDir, const type::DataTypes& buildTypes,
                               const type::DataTypes& probeTypes, uint32_t numSubPartitions)
    : buildTypes_(buildTypes),
      probeTypes_(probeTypes),
      spillDir_(NormalizeLocalSpillDir(spillDir)),
      numSubPartitions_(std::max(1U, numSubPartitions)),
      buildFiles_(numSubPartitions_),
      buildWriters_(numSubPartitions_),
      pendingVisitedFlags_(numSubPartitions_)
{
}

std::unique_ptr<SpillWriter> JoinSpillState::CreateSpillWriter(JoinSpillSide side, const type::DataTypes& types,
                                                               const std::string& path)
{
    const bool build = side == JoinSpillSide::Build;
    // Whole-stage SHJ uses unbuffered, uncompressed disk spill on both sides.
    return std::make_unique<SpillWriter>(types, path, 0, false, build ? "join-build" : "join-probe", taskAttemptId_);
}

void AbortJoinSpillWriters(std::vector<std::unique_ptr<SpillWriter>>& writers) noexcept
{
    for (auto& writer : writers) {
        if (writer) {
            writer->AbortAndRemoveFileNoexcept();
            writer.reset();
        }
    }
}

uint32_t JoinSpillState::CloseSpillWriters(JoinSpillSide side, std::vector<std::unique_ptr<SpillWriter>>& writers,
                                           std::vector<std::vector<SpillFileInfo>>& files)
{
    uint64_t waveDiskBytes = 0;
    uint32_t closed = 0;
    size_t sp = 0;
    try {
        for (; sp < writers.size(); ++sp) {
            auto& writer = writers[sp];
            if (!writer) {
                continue;
            }
            if (writer->Close() != ErrorCode::SUCCESS) {
                throw omniruntime::exception::OmniException(
                    "JOIN_SPILL_WRITE_FAILED", "Failed to close join spill writer for partition " + std::to_string(sp));
            }
            waveDiskBytes += writer->GetDiskSpilledBytes();
            files.at(sp).emplace_back(writer->GetSpillFileInfo());
            ++closed;
        }
    } catch (...) {
        // Undo only this wave. Keep the writers until metadata allocation also
        // succeeds, so even a failed snapshot can remove its disk file.
        for (size_t i = 0; i < sp; ++i) {
            if (writers[i]) {
                files[i].pop_back();
            }
        }
        AbortJoinSpillWriters(writers);
        throw;
    }
    for (auto& writer : writers)
        writer.reset();
    (side == JoinSpillSide::Build ? buildDiskBytes_ : probeDiskBytes_)
        .fetch_add(waveDiskBytes, std::memory_order_relaxed);
    return closed;
}

JoinSpillState::~JoinSpillState()
{
    try {
        AbortJoinSpillWriters(buildWriters_);
        RemoveBuildSpillFilesLocked();
    } catch (...) {
    }
    // Build and probe files all live under sessionDir_. Removing it also clears files left by a failed
    // restore or probe writer close, and the run/sp directories.
    try {
        if (!sessionDir_.empty()) {
            std::error_code error;
            std::filesystem::remove_all(sessionDir_, error);
            if (error) {
                LogWarn("Failed to remove join spill session directory %s: %s.", sessionDir_.c_str(),
                        error.message().c_str());
            }
        }
    } catch (...) {
    }
    for (uint32_t sp = 0; sp < pendingVisitedFlags_.size(); ++sp) {
        ClearPendingVisitedFlagsLocked(sp);
    }
}

void JoinSpillState::EnsureSessionDirLocked()
{
    if (!sessionDir_.empty()) {
        return;
    }
    MkdirIfNeeded(spillDir_);
    // mkdtemp never reuses an existing directory, so the destructor's remove_all cannot reach another
    // process's session (separate PID namespaces) or files left by a crashed process with the same pid.
    std::string pattern = spillDir_ + "/join-spill-" + std::to_string(static_cast<int>(getpid())) + "-XXXXXX";
    if (mkdtemp(pattern.data()) == nullptr) {
        const int err = errno;
        throw omniruntime::exception::OmniException(
            "JOIN_SPILL_WRITE_FAILED",
            "Failed to create join spill session directory '" + pattern + "': " + std::strerror(err));
    }
    sessionDir_ = std::move(pattern);
}

uint64_t JoinSpillState::NextRunId()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return nextRunId_++;
}

std::string JoinSpillState::MakeSubPartitionDirLocked(const char* side, uint64_t runId, uint32_t subPartition)
{
    EnsureSessionDirLocked();
    const std::string sideDir = sessionDir_ + "/" + side;
    MkdirIfNeeded(sideDir);
    const std::string runDir = sideDir + "/run" + std::to_string(runId);
    MkdirIfNeeded(runDir);
    const std::string subPartitionDir = runDir + "/sp" + std::to_string(subPartition);
    MkdirIfNeeded(subPartitionDir);
    return subPartitionDir;
}

std::string JoinSpillState::ProbeSubPartitionDir(uint64_t runId, uint32_t subPartition)
{
    std::lock_guard<std::mutex> lock(mutex_);
    return MakeSubPartitionDirLocked("probe", runId, subPartition);
}

void JoinSpillState::SpillPartitionedBuild(uint64_t runId, vec::VectorBatch* source, const JoinSubPartitionConfig& cfg,
                                           const std::vector<int32_t>& hashCols, const HashTableVariants& /*tables*/)
{
    if (source == nullptr || source->GetRowCount() <= 0) {
        return;
    }
    const auto& types = BuildSpillTypes();
    const JoinSubPartitioner partitioner(cfg);
    const auto buckets = partitioner.PartitionRowsByKeyColumns(source, buildTypes_, hashCols);
    std::vector<std::vector<int32_t>> positions(cfg.numSubPartitions);
    const auto rows = source->GetRowCount();
    for (int32_t row = 0; row < rows; ++row) {
        positions[buckets[row]].push_back(row);
    }
    for (uint32_t sp = 0; sp < positions.size(); ++sp) {
        size_t offset = 0;
        while (offset < positions[sp].size()) {
            auto batch = CopyJoinSpillChunk(source, positions[sp], offset, types);
            SpillBuildSubPartition(runId, sp, batch.get(), nullptr);
        }
    }
}

void JoinSpillState::SpillBuildSubPartition(uint64_t runId, uint32_t subPartition, vec::VectorBatch* batch,
                                            mem::OmniTaskMemoryPool* pool)
{
    if (batch == nullptr || batch->GetRowCount() <= 0) {
        return;
    }
    if (subPartition >= numSubPartitions_) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_WRITE_FAILED",
                                                    "Build spill sub-partition out of range.");
    }
    const bool needFlag = NeedsVisitedFlagSpill();
    const auto& spillTypes = BuildSpillTypes();
    if (batch->GetVectorCount() != buildTypes_.GetSize() && batch->GetVectorCount() != spillTypes.GetSize()) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_WRITE_FAILED",
                                                    "Build spill batch does not match its column schema.");
    }
    // Materialize outside the session mutex. A pool allocation may invoke reclaim.
    FlattenBatchForJoinSpill(batch, pool);
    if (needFlag && batch->GetVectorCount() == buildTypes_.GetSize()) {
        std::unique_ptr<vec::BaseVector> flag(CreateAllFalseVisitedFlag(batch->GetRowCount(), pool));
        batch->Append(flag.get());
        flag.release();
    }
    const uint64_t vecBatchSize = Spiller::CollectVecBatchSize(spillTypes, batch);
    std::lock_guard<std::mutex> lock(mutex_);
    try {
        AccountSpilledBytesLocked(vecBatchSize);
        if (!buildSpillWaveRunId_.has_value()) {
            buildSpillWaveRunId_ = runId;
        }
        auto& writer = buildWriters_[subPartition];
        if (!writer) {
            const std::string path = MakeSubPartitionDirLocked("build", *buildSpillWaveRunId_, subPartition);
            writer = CreateSpillWriter(JoinSpillSide::Build, spillTypes, path);
        }
        if (writer->WriteVecBatch(batch, vecBatchSize) != ErrorCode::SUCCESS) {
            throw omniruntime::exception::OmniException("JOIN_SPILL_WRITE_FAILED", "Failed to spill build side input.");
        }
    } catch (...) {
        AbortJoinSpillWriters(buildWriters_);
        buildSpillWaveRunId_.reset();
        throw;
    }
    if (pool == nullptr) {
        spillScratchPeakBytes_ = std::max(spillScratchPeakBytes_, vecBatchSize);
    }
    buildSpilledRows_ += static_cast<uint64_t>(batch->GetRowCount());
    buildSpilledBytes_ += vecBatchSize;
}

void JoinSpillState::CloseBuildWriters()
{
    std::lock_guard<std::mutex> lock(mutex_);
    buildSpillWaveRunId_.reset();
    buildSpilledFiles_ += CloseSpillWriters(JoinSpillSide::Build, buildWriters_, buildFiles_);
}

void JoinSpillState::ClearPendingVisitedFlagsLocked(uint32_t subPartition)
{
    if (subPartition >= pendingVisitedFlags_.size()) {
        return;
    }
    for (auto* flag : pendingVisitedFlags_[subPartition]) {
        delete flag;
    }
    pendingVisitedFlags_[subPartition].clear();
}

void JoinSpillState::RestoreBuildSubPartition(HashTableVariants* hashTables, uint32_t subPartition,
                                              mem::OmniTaskMemoryPool* pool)
{
    if (hashTables == nullptr) {
        return;
    }
    if (subPartition >= numSubPartitions_) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_RESTORE_FAILED",
                                                    "Restore sub-partition is out of range.");
    }
    const bool needFlag = NeedsVisitedFlagSpill();
    const auto& spillTypes = BuildSpillTypes();
    const int32_t buildColCount = buildTypes_.GetSize();
    std::vector<SpillFileInfo> files;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (subPartition >= buildFiles_.size()) {
            return;
        }
        ClearPendingVisitedFlagsLocked(subPartition);
        files.swap(buildFiles_[subPartition]);
    }
    OwnedFlagColumns pending;
    try {
        for (auto& file : files) {
            SpillReader reader(spillTypes, file.filePath, file.fileLength, file.totalRowCount, false, pool, false,
                               "join-build", taskAttemptId_);
            bool isEnd = false;
            while (!isEnd) {
                std::unique_ptr<vec::VectorBatch> batch;
                if (reader.ReadVecBatch(batch, isEnd) != ErrorCode::SUCCESS || (!isEnd && !batch)) {
                    throw omniruntime::exception::OmniException("JOIN_SPILL_READ_FAILED",
                                                                "Failed to restore build side spill file.");
                }
                if (isEnd) {
                    break;
                }
                UniqueVecBatch toAdd(batch.release());
                if (needFlag) {
                    if (toAdd->GetVectorCount() != buildColCount + 1 || !toAdd->Get(buildColCount)) {
                        throw omniruntime::exception::OmniException("JOIN_SPILL_READ_FAILED",
                                                                    "Missing build visited flags.");
                    }
                    // Until push_back succeeds the batch still owns the flag.
                    // Shrinking its pointer vector detaches the column without copying.
                    pending.flags.push_back(toAdd->Get(buildColCount));
                    toAdd->ResizeVectorCount(buildColCount);
                }
                std::visit(
                    [&](auto& table) {
                        // Distinct insertion takes ownership on entry, even if its
                        // rehash throws. It can abandon dedup between two batches.
                        if (table.IsDistinctBuild() && !table.IsBuildStateReleased()) {
                            table.AddVecBatch(0, toAdd.release());
                        } else {
                            table.AddVecBatch(0, toAdd.get());
                            toAdd.release();
                        }
                    },
                    *hashTables);
            }
        }
    } catch (...) {
        // The files have left buildFiles_. A reader only cleans the file it opened.
        for (const auto& file : files) {
            RemoveJoinSpillFile(file.filePath);
        }
        throw;
    }
    if (needFlag) {
        std::lock_guard<std::mutex> lock(mutex_);
        pendingVisitedFlags_[subPartition].swap(pending.flags);
    }
}

void JoinSpillState::ApplyPendingVisitedFlags(HashTableVariants* hashTables, uint32_t subPartition)
{
    if (hashTables == nullptr || !NeedsVisitedFlagSpill()) {
        return;
    }
    std::vector<vec::BaseVector*> flags;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (subPartition >= pendingVisitedFlags_.size()) {
            return;
        }
        flags = std::move(pendingVisitedFlags_[subPartition]);
        pendingVisitedFlags_[subPartition].clear();
    }
    if (flags.empty()) {
        return;
    }
    OwnedFlagColumns owned(std::move(flags));
    // This branch keeps a single hash-table slot; restore always rebuilds slot 0.
    std::visit([&](auto&& arg) { arg.ApplyVisitedFlagsFromColumns(0, owned.flags); }, *hashTables);
}

bool JoinSpillState::HasPendingBuildSpill(uint32_t subPartition) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (subPartition >= buildFiles_.size()) {
        return false;
    }
    if (!buildFiles_[subPartition].empty()) {
        return true;
    }
    return subPartition < buildWriters_.size() && buildWriters_[subPartition] != nullptr;
}

bool JoinSpillState::HasAnyPendingBuildSpill() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (uint32_t sp = 0; sp < buildFiles_.size(); ++sp) {
        if (!buildFiles_[sp].empty()) {
            return true;
        }
        if (sp < buildWriters_.size() && buildWriters_[sp] != nullptr) {
            return true;
        }
    }
    return false;
}

std::vector<uint32_t> JoinSpillState::CollectBuildSpillPartitionIds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint32_t> ids;
    for (uint32_t sp = 0; sp < buildFiles_.size(); ++sp) {
        if (!buildFiles_[sp].empty() || (sp < buildWriters_.size() && buildWriters_[sp] != nullptr)) {
            ids.push_back(sp);
        }
    }
    return SortedUnique(ids);
}

void JoinSpillState::SetInitialRuntimeLayout(JoinBuildRuntimeLayout layout)
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    runtimeLayout_ = layout;
}

JoinBuildRuntimeLayout JoinSpillState::GetRuntimeLayout() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return runtimeLayout_;
}

void JoinSpillState::MarkRuntimePartitioned()
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    runtimeLayout_ = JoinBuildRuntimeLayout::Partitioned;
}

void JoinSpillState::PublishHandoffLocked(uint32_t numDistinct, const std::vector<uint32_t>& spillPartitionIds,
                                          const std::optional<uint32_t>& restoredPartitionId)
{
    pendingHandoff_.numDistinct = numDistinct;
    pendingHandoff_.spillPartitionIds = spillPartitionIds;
    pendingHandoff_.restoredPartitionId = restoredPartitionId;
    pendingHandoff_.handoffGeneration = ++handoffGeneration_;
    pendingHandoff_.runtimeLayout = runtimeLayout_;
    handoffReady_ = true;
    handoffCv_.notify_all();
}

void JoinSpillState::ValidateHandoffLocked(uint32_t numDistinct, const std::vector<uint32_t>& spillPartitionIds,
                                           const std::optional<uint32_t>& restoredPartitionId) const
{
    if (numDistinct > 0 && !spillPartitionIds.empty()) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Non-empty build table handoff requires empty spillPartitionIds.");
    }
    if (restoredPartitionId.has_value()) {
        if (!spillPartitionIds.empty()) {
            throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                        "Restore round handoff requires empty spillPartitionIds.");
        }
        if (!activeRestorePartitionId_.has_value() || *restoredPartitionId != *activeRestorePartitionId_) {
            throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                        "Restore handoff partition id mismatch.");
        }
        if (activeRestoreRoundComplete_) {
            throw omniruntime::exception::OmniException(
                "JOIN_SPILL_HANDOFF_INVALID", "Restore handoff after the current restore round already completed.");
        }
    }
}

void JoinSpillState::SetHashTableHandoff(uint32_t numDistinct, const std::vector<uint32_t>& spillPartitionIds,
                                         const std::optional<uint32_t>& restoredPartitionId)
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (handoffPhase_ == JoinHandoffPhase::Complete) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Cannot handoff after join handoff phase Complete.");
    }
    ValidateHandoffLocked(numDistinct, spillPartitionIds, restoredPartitionId);

    if (restoredPartitionId.has_value()) {
        handoffPhase_ = JoinHandoffPhase::RestoreRound;
        PublishHandoffLocked(numDistinct, {}, restoredPartitionId);
        return;
    }

    if (numDistinct == 0 && !spillPartitionIds.empty()) {
        // Empty-table handoff is normally published once from Idle. A held full table that is torn
        // under pressure re-publishes from RestoreRound and switches back to empty-table ingest.
        if (handoffPhase_ != JoinHandoffPhase::Idle && handoffPhase_ != JoinHandoffPhase::RestoreRound) {
            throw omniruntime::exception::OmniException(
                "JOIN_SPILL_HANDOFF_INVALID",
                "Empty-table handoff can be published only from Idle or a held full table.");
        }
        spillPartitionIds_ = SortedUnique(spillPartitionIds);
        for (uint32_t id : spillPartitionIds_) {
            if (id >= numSubPartitions_) {
                throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                            "Empty-table handoff id out of range.");
            }
        }
        restoreQueue_ = spillPartitionIds_;
        probePathAFinished_ = false;
        activeRestorePartitionId_ = std::nullopt;
        activeRestoreRoundComplete_ = true;
        handoffPhase_ = JoinHandoffPhase::ProbePathA;
        PublishHandoffLocked(0, spillPartitionIds_, std::nullopt);
        return;
    }

    handoffPhase_ = JoinHandoffPhase::RestoreRound;
    probePathAFinished_ = true;
    restoreQueue_.clear();
    spillPartitionIds_.clear();
    activeRestorePartitionId_ = std::nullopt;
    activeRestoreRoundComplete_ = false;
    PublishHandoffLocked(numDistinct, {}, std::nullopt);
}

bool JoinSpillState::TryGetHandoffForProbe(JoinHandoffSnapshot* out)
{
    if (out == nullptr) {
        return false;
    }
    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (!handoffReady_) {
        return false;
    }
    *out = pendingHandoff_;
    return true;
}

JoinHandoffSnapshot JoinSpillState::WaitHandoffForProbe()
{
    std::unique_lock<std::mutex> lock(handoffMutex_);
    handoffCv_.wait(lock, [this]() { return handoffReady_ || handoffPhase_ == JoinHandoffPhase::Complete; });
    if (!handoffReady_) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Join handoff completed without a pending handoff.");
    }
    return pendingHandoff_;
}

void JoinSpillState::AppendSpilledHashTablePartitions(const std::vector<uint32_t>& newIds)
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    spillPartitionIds_ = SortedUnique(spillPartitionIds_);
    for (uint32_t id : newIds) {
        spillPartitionIds_.push_back(id);
    }
    spillPartitionIds_ = SortedUnique(spillPartitionIds_);
    restoreQueue_ = SortedUnique(restoreQueue_);
    for (uint32_t id : newIds) {
        restoreQueue_.push_back(id);
    }
    restoreQueue_ = SortedUnique(restoreQueue_);
}

std::vector<uint32_t> JoinSpillState::SpillPartitionIds() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return spillPartitionIds_;
}

void JoinSpillState::MarkProbePathAFinished()
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (handoffPhase_ != JoinHandoffPhase::ProbePathA) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "MarkProbePathAFinished outside ProbePathA phase.");
    }
    probePathAFinished_ = true;
    handoffReady_ = false;
    handoffCv_.notify_all();
}

bool JoinSpillState::IsProbePathAFinished() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return probePathAFinished_;
}

std::optional<uint32_t> JoinSpillState::NextRestorePartitionId()
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (!probePathAFinished_ || !activeRestoreRoundComplete_) {
        return std::nullopt;
    }
    if (restoreQueue_.empty()) {
        handoffPhase_ = JoinHandoffPhase::Complete;
        return std::nullopt;
    }
    const uint32_t nextId = restoreQueue_.front();
    restoreQueue_.erase(restoreQueue_.begin());
    activeRestorePartitionId_ = nextId;
    activeRestoreRoundComplete_ = false;
    handoffPhase_ = JoinHandoffPhase::RestoreRound;
    handoffReady_ = false;
    return nextId;
}

void JoinSpillState::ProbeFinished(uint32_t partitionId)
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (!activeRestorePartitionId_.has_value()) {
        if (handoffPhase_ == JoinHandoffPhase::RestoreRound && restoreQueue_.empty() && probePathAFinished_) {
            handoffPhase_ = JoinHandoffPhase::Complete;
            handoffReady_ = false;
            return;
        }
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "ProbeFinished without an active restore round.");
    }
    if (*activeRestorePartitionId_ != partitionId) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "ProbeFinished partition id mismatch.");
    }
    activeRestorePartitionId_ = std::nullopt;
    activeRestoreRoundComplete_ = true;
    handoffReady_ = false;
    if (restoreQueue_.empty() && probePathAFinished_) {
        handoffPhase_ = JoinHandoffPhase::Complete;
    }
}

bool JoinSpillState::BuildCanAdvanceRestore() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (handoffPhase_ == JoinHandoffPhase::Complete) {
        return true;
    }
    return probePathAFinished_ && activeRestoreRoundComplete_;
}

void JoinSpillState::AbandonProbe()
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    handoffPhase_ = JoinHandoffPhase::Complete;
    probePathAFinished_ = true;
    activeRestoreRoundComplete_ = true;
    activeRestorePartitionId_.reset();
    restoreQueue_.clear();
    spillPartitionIds_.clear();
    handoffReady_ = false;
    hasMoreProbeInput_ = false;
    tableInHandKind_ = JoinSpillTableInHandKind::None;
    tableInHandRestoreId_.reset();
    handoffCv_.notify_all();
}

JoinHandoffPhase JoinSpillState::GetHandoffPhase() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return handoffPhase_;
}

uint64_t JoinSpillState::HandoffGeneration() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return handoffGeneration_;
}

void JoinSpillState::SetSpillJoinType(JoinType joinType, BuildSide buildSide)
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    spillJoinType_ = joinType;
    spillJoinBuildSide_ = buildSide;
    RebuildBuildSpillTypesLocked();
}

void JoinSpillState::RebuildBuildSpillTypesLocked()
{
    needsVisitedFlagSpill_ = false;
    if (spillJoinType_.has_value()) {
        const JoinType joinType = *spillJoinType_;
        if (joinType == OMNI_JOIN_TYPE_FULL) {
            needsVisitedFlagSpill_ = true;
        } else if (spillJoinBuildSide_.has_value()) {
            const BuildSide buildSide = *spillJoinBuildSide_;
            needsVisitedFlagSpill_ = (joinType == OMNI_JOIN_TYPE_LEFT && buildSide == OMNI_BUILD_LEFT) ||
                                     (joinType == OMNI_JOIN_TYPE_RIGHT && buildSide == OMNI_BUILD_RIGHT);
        }
    }
    if (needsVisitedFlagSpill_) {
        auto types = buildTypes_.Get();
        types.emplace_back(BooleanType());
        buildSpillTypes_ = type::DataTypes(types);
    } else {
        buildSpillTypes_ = buildTypes_;
    }
    buildSpillTypesReady_ = true;
}

bool JoinSpillState::NeedsVisitedFlagSpill() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return needsVisitedFlagSpill_;
}

const type::DataTypes& JoinSpillState::BuildSpillTypes() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return buildSpillTypesReady_ ? buildSpillTypes_ : buildTypes_;
}

void JoinSpillState::SetTableInHandNone()
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    tableInHandKind_ = JoinSpillTableInHandKind::None;
    tableInHandRestoreId_.reset();
}

void JoinSpillState::SetTableInHandFullTable()
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    tableInHandKind_ = JoinSpillTableInHandKind::FullTable;
    tableInHandRestoreId_.reset();
}

void JoinSpillState::SetTableInHandRestoreSmallTable(uint32_t partitionId)
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (partitionId >= numSubPartitions_) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Held restore-table partition id out of range.");
    }
    tableInHandKind_ = JoinSpillTableInHandKind::RestoreSmallTable;
    tableInHandRestoreId_ = partitionId;
}

JoinSpillTableInHand JoinSpillState::TableInHand() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    JoinSpillTableInHand view;
    view.kind = tableInHandKind_;
    view.restorePartitionId = tableInHandRestoreId_;
    return view;
}

void JoinSpillState::SetHasMoreProbeInput(bool hasMore)
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    hasMoreProbeInput_ = hasMore;
}

bool JoinSpillState::HasMoreProbeInput() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return hasMoreProbeInput_;
}

void JoinSpillState::SetProbeInNrs(bool inNrs)
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    probeInNrs_ = inNrs;
}

bool JoinSpillState::ProbeInNrs() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return probeInNrs_;
}

bool JoinSpillState::IsHeldTableJoinAllowed() const
{
    if (!spillJoinType_.has_value()) {
        return false;
    }
    const JoinType joinType = *spillJoinType_;
    if (joinType == OMNI_JOIN_TYPE_INNER || joinType == OMNI_JOIN_TYPE_FULL) {
        return true;
    }
    if (!spillJoinBuildSide_.has_value()) {
        return false;
    }
    const BuildSide buildSide = *spillJoinBuildSide_;
    if (joinType == OMNI_JOIN_TYPE_LEFT && buildSide == OMNI_BUILD_RIGHT) {
        return true;
    }
    if (joinType == OMNI_JOIN_TYPE_RIGHT && buildSide == OMNI_BUILD_LEFT) {
        return true;
    }
    if (joinType == OMNI_JOIN_TYPE_LEFT && buildSide == OMNI_BUILD_LEFT) {
        return true;
    }
    if (joinType == OMNI_JOIN_TYPE_RIGHT && buildSide == OMNI_BUILD_RIGHT) {
        return true;
    }
    if ((joinType == OMNI_JOIN_TYPE_LEFT_SEMI || joinType == OMNI_JOIN_TYPE_LEFT_ANTI ||
         joinType == OMNI_JOIN_TYPE_EXISTENCE) &&
        buildSide == OMNI_BUILD_RIGHT) {
        return true;
    }
    return false;
}

bool JoinSpillState::CanFlushHeldTable() const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (!IsHeldTableJoinAllowed()) {
        return false;
    }
    if (tableInHandKind_ == JoinSpillTableInHandKind::None) {
        return false;
    }
    // Debounce: a restore bucket flushed once in this session is not flushed again, so a
    // persistent memory pressure cannot loop (tear -> replay -> tear) on the same bucket.
    if (tableInHandKind_ == JoinSpillTableInHandKind::RestoreSmallTable && tableInHandRestoreId_.has_value() &&
        flushedRestorePartitions_.count(*tableInHandRestoreId_) > 0) {
        return false;
    }
    if (probeInNrs_ || !hasMoreProbeInput_) {
        return false;
    }
    // Post-handoff only: Idle is build-ingest; ProbePathA is empty-table ingest.
    if (handoffPhase_ != JoinHandoffPhase::RestoreRound) {
        return false;
    }
    return true;
}

void JoinSpillState::PublishHeldTableFlush(const std::vector<uint32_t>& ids)
{
    const auto sorted = SortedUnique(ids);
    if (sorted.empty()) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Held-table flush requires non-empty spill partition ids.");
    }
    for (uint32_t id : sorted) {
        if (id >= numSubPartitions_) {
            throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                        "Held-table flush id out of range.");
        }
    }

    JoinSpillTableInHandKind kind;
    {
        std::lock_guard<std::mutex> lock(handoffMutex_);
        kind = tableInHandKind_;
    }
    if (kind == JoinSpillTableInHandKind::None) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Held-table flush without a table in hand.");
    }
    if (kind == JoinSpillTableInHandKind::FullTable) {
        // Re-publish as an empty-table handoff (RestoreRound -> ProbePathA).
        SetHashTableHandoff(0, sorted);
    } else {
        // Keep RestoreRound; re-queue the flushed bucket for a re-run restore round.
        AppendSpilledHashTablePartitions(sorted);
    }

    std::lock_guard<std::mutex> lock(handoffMutex_);
    if (kind == JoinSpillTableInHandKind::RestoreSmallTable && tableInHandRestoreId_.has_value()) {
        flushedRestorePartitions_.insert(*tableInHandRestoreId_);
    }
    tableInHandKind_ = JoinSpillTableInHandKind::None;
    tableInHandRestoreId_.reset();
}

void JoinSpillState::BindSpillConfig(std::shared_ptr<SparkSpillConfig> spillConfig)
{
    spillConfig_ = std::move(spillConfig);
}

void JoinSpillState::AccountSpilledBytesLocked(uint64_t bytes)
{
    if (bytes == 0 || spillConfig_ == nullptr) {
        return;
    }
    const uint64_t limit = spillConfig_->GetMaxSpillBytes();
    if (cappedSpillBytes_ > limit || bytes > limit - cappedSpillBytes_) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_WRITE_FAILED", "Join spill exceeded maxSpillBytes.");
    }
    cappedSpillBytes_ += bytes;
}

void JoinSpillState::AccountSpilledBytes(uint64_t bytes)
{
    std::lock_guard<std::mutex> lock(mutex_);
    AccountSpilledBytesLocked(bytes);
}

void JoinSpillState::RemoveBuildSpillFilesLocked()
{
    for (auto& files : buildFiles_) {
        for (const auto& file : files) {
            RemoveJoinSpillFile(file.filePath);
        }
        files.clear();
    }
}

void RemoveJoinSpillFile(const std::string& path)
{
    if (path.empty()) {
        return;
    }
    if (std::remove(path.c_str()) != 0 && errno != ENOENT) {
        LogWarn("Failed to remove join spill file %s.", path.c_str());
    }
}

void JoinSpillState::SetBuildHashCols(std::vector<int32_t> hashCols)
{
    buildHashCols_ = std::move(hashCols);
}

bool JoinSpillState::WasRestorePartitionFlushed(uint32_t partitionId) const
{
    std::lock_guard<std::mutex> lock(handoffMutex_);
    return flushedRestorePartitions_.count(partitionId) > 0;
}

void JoinSpillState::FlushHeldBuildTable(HashTableVariants* hashTables, const JoinSubPartitionConfig& cfg,
                                         mem::OmniTaskMemoryPool* pool)
{
    if (hashTables == nullptr) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Held-table flush without a hash table.");
    }
    const auto hand = TableInHand();
    if (hand.kind == JoinSpillTableInHandKind::None) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Held-table flush without a table in hand.");
    }
    if (NeedsVisitedFlagSpill()) {
        std::visit([&](auto&& arg) { arg.AppendVisitedFlagsToResident(0); }, *hashTables);
    }
    OwnedVecBatchList resident(
        std::visit([&](auto&& arg) { return arg.TakeOwnershipOfResidentBatches(0); }, *hashTables));
    const uint64_t runId = NextRunId();
    std::vector<uint32_t> ids;
    if (hand.kind == JoinSpillTableInHandKind::FullTable) {
        for (auto* source : resident.batches) {
            SpillPartitionedBuild(runId, source, cfg, buildHashCols_, *hashTables);
            resident.Free(source);
        }
        MarkRuntimePartitioned();
        CloseBuildWriters();
        ids = CollectBuildSpillPartitionIds();
    } else {
        const uint32_t dest = *hand.restorePartitionId;
        for (auto* source : resident.batches) {
            if (source != nullptr) {
                // The flattened columns and the visited-flag column are spill working memory:
                // build them outside the task pool, this runs inside reclaim.
                SpillBuildSubPartition(runId, dest, source, nullptr);
            }
            resident.Free(source);
        }
        CloseBuildWriters();
        ids = {dest};
    }
    std::visit([&](auto&& arg) { arg.ReclaimBuildPartition(0); }, *hashTables);
    if (ids.empty()) {
        throw omniruntime::exception::OmniException("JOIN_SPILL_HANDOFF_INVALID",
                                                    "Held-table flush produced no spill partition ids.");
    }
    PublishHeldTableFlush(ids);
}

void LogJoinSpillMemCheckpoint(const char* site, int64_t accounted, int64_t threshold, bool overThreshold,
                               const char* action, const char* detail)
{
    if (!IsDebugEnable()) {
        return;
    }
    std::cout << "[OmniRuntime][JoinSpill][mem_checkpoint] site=" << (site != nullptr ? site : "?")
              << " accounted=" << accounted << " threshold=" << threshold << " over=" << (overThreshold ? 1 : 0)
              << " action=" << (action != nullptr ? action : "?");
    if (detail != nullptr && detail[0] != '\0') {
        std::cout << " " << detail;
    }
    std::cout << std::endl;
    std::cout.flush();
}

} // namespace omniruntime::op
