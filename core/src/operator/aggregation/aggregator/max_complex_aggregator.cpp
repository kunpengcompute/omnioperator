/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Max aggregate for complex types (ARRAY, ROW).
 */

#include "max_complex_aggregator.h"
#include "vector/vector_helper.h"
#include "type/data_type.h"
#include "util/debug.h"

#include <cstdlib>

namespace omniruntime {
namespace op {

using namespace vec;

namespace {

bool IsEnvEnabled(const char *name)
{
    const char *value = std::getenv(name);
    return value != nullptr && value[0] == '1' && value[1] == '\0';
}

bool BatchStatsEnabled()
{
    static const bool enabled = IsEnvEnabled("OMNI_MAX_COMPLEX_BATCH_STATS");
    return enabled;
}

bool BatchRowReserveEnabled()
{
    static const bool enabled = IsEnvEnabled("OMNI_MAX_COMPLEX_BATCH_RESERVE");
    return enabled;
}

bool CompareStatsEnabled()
{
    static const bool enabled = IsEnvEnabled("OMNI_COMPLEX_COMPARE_STATS");
    return enabled;
}

bool CopyStatsEnabled()
{
    static const bool enabled = IsEnvEnabled("OMNI_COMPLEX_COPY_STATS");
    return enabled;
}

} // namespace

MaxComplexAggregator::~MaxComplexAggregator()
{
    if (BatchStatsEnabled() && batchStatsCalls_ > 0) {
        LogWarn("MAX_COMPLEX_BATCH_STATS type=%s batches=%llu rows=%llu null_rows=%llu row_append_rows=%llu "
                "reserve_calls=%llu reserved_rows=%llu",
            targetColTypeId_ == type::OMNI_ROW ? "ROW" : "OTHER",
            static_cast<unsigned long long>(batchStatsCalls_), static_cast<unsigned long long>(batchStatsRows_),
            static_cast<unsigned long long>(batchStatsNullRows_),
            static_cast<unsigned long long>(batchStatsAppendRows_),
            static_cast<unsigned long long>(batchStatsReserveCalls_),
            static_cast<unsigned long long>(batchStatsReservedRows_));
    }
    if (CompareStatsEnabled() && compareStatsCalls_ + compareStatsNullSkips_ + compareStatsFirstCopies_
        + compareStatsWinnerCopies_ > 0) {
        LogWarn("COMPLEX_COMPARE_STATS agg=max type=%s compare_calls=%llu null_skips=%llu "
                "first_value_copies=%llu winner_copies=%llu",
            targetColTypeId_ == type::OMNI_ROW ? "ROW" : "ARRAY",
            static_cast<unsigned long long>(compareStatsCalls_),
            static_cast<unsigned long long>(compareStatsNullSkips_),
            static_cast<unsigned long long>(compareStatsFirstCopies_),
            static_cast<unsigned long long>(compareStatsWinnerCopies_));
    }
    if (CopyStatsEnabled() && compareStatsFirstCopies_ + compareStatsWinnerCopies_ > 0) {
        LogWarn("COMPLEX_COPY_STATS agg=max type=%s direct_copies=%llu",
            targetColTypeId_ == type::OMNI_ROW ? "ROW" : "ARRAY",
            static_cast<unsigned long long>(compareStatsFirstCopies_ + compareStatsWinnerCopies_));
    }
}

MaxComplexAggregator::MaxComplexAggregator(const DataTypes &inputTypes, const DataTypes &outputTypes,
    const std::vector<int32_t> &channels, bool inputRaw, bool outputPartial, bool isOverflowAsNull,
    type::DataTypeId targetColTypeId, type::DataTypePtr targetColDataType)
    : TypedAggregator(OMNI_AGGREGATION_TYPE_MAX, inputTypes, outputTypes, channels, inputRaw, outputPartial,
        isOverflowAsNull)
    , targetColTypeId_(targetColTypeId)
    , targetColDataType_(std::move(targetColDataType))
{}

void MaxComplexAggregator::InitState(AggregateState *state)
{
    auto *complexState = ComplexState::CastState(state + aggStateOffset);
    complexState->isEmpty = true;
    complexState->currentValue = nullptr;
}

void MaxComplexAggregator::InitStates(std::vector<AggregateState *> &groupStates)
{
    for (auto *groupState : groupStates) {
        InitState(groupState);
    }
}

void MaxComplexAggregator::DestroyState(AggregateState *state)
{
    auto *complexState = ComplexState::CastState(state + aggStateOffset);
    if (complexState->currentValue != nullptr) {
        ownedValues_.Release(complexState->currentValue);
        complexState->currentValue = nullptr;
    }
}

std::vector<DataTypePtr> MaxComplexAggregator::GetSpillType()
{
    std::vector<DataTypePtr> spillTypes;
    spillTypes.emplace_back(GetOutputTypes().GetType(0));
    return spillTypes;
}

void MaxComplexAggregator::ProcessSingleInternal(AggregateState *state, BaseVector *vector,
    const int32_t rowOffset, const int32_t rowCount, const std::shared_ptr<NullsHelper> nullMap)
{
    (void)nullMap;
    (void)vector;
    BaseVector *colVector = curVectorBatch->Get(channels[0]);
    const bool collectStats = CompareStatsEnabled();
    for (int32_t i = 0; i < rowCount; i++) {
        int32_t rowIndex = rowOffset + i;
        // Equivalent to ShouldSkipRowTargetNull(GetComplexColSlice(...)): GetComplexColSlice returns
        // nullptr exactly when the row is null for all three complex types, and its remaining size==0
        // sub-branches are unreachable once the null bit is checked here.
        if (colVector->IsNull(rowIndex)) {
            if (collectStats) {
                compareStatsNullSkips_++;
            }
            continue;
        }
        // state is already (base state + aggStateOffset) when called from TypedAggregator::ProcessGroup
        auto *complexState = ComplexState::CastState(state);
        if (complexState->isEmpty) {
            complexState->isEmpty = false;
            if (complexState->currentValue != nullptr) {
                ownedValues_.Release(complexState->currentValue);
            }
            complexState->currentValue = ownedValues_.CopyRowAt(colVector, rowIndex, targetColTypeId_,
                targetColDataType_.get(), &copyPositionsScratch_);
            if (collectStats) {
                compareStatsFirstCopies_++;
            }
        } else {
            int cmp = CompareComplexRowAt(colVector, rowIndex, complexState->currentValue,
                targetColTypeId_, targetColDataType_.get());
            if (collectStats) {
                compareStatsCalls_++;
            }
            if (cmp > 0) {
                ownedValues_.Release(complexState->currentValue);
                complexState->currentValue = ownedValues_.CopyRowAt(colVector, rowIndex, targetColTypeId_,
                    targetColDataType_.get(), &copyPositionsScratch_);
                if (collectStats) {
                    compareStatsWinnerCopies_++;
                }
            }
        }
    }
}

void MaxComplexAggregator::ProcessGroupInternal(std::vector<AggregateState *> &rowStates,
    BaseVector *vector, const int32_t rowOffset, const std::shared_ptr<NullsHelper> nullMap)
{
    (void)nullMap;
    (void)vector;
    BaseVector *colVector = curVectorBatch->Get(channels[0]);
    const size_t rowCount = rowStates.size();
    const bool collectStats = CompareStatsEnabled();
    for (size_t i = 0; i < rowCount; i++) {
        int32_t rowIdx = static_cast<int32_t>(rowOffset + i);
        // Same null-skip equivalence as ProcessSingleInternal.
        if (colVector->IsNull(rowIdx)) {
            if (collectStats) {
                compareStatsNullSkips_++;
            }
            continue;
        }
        auto *complexState = ComplexState::CastState(rowStates[i] + aggStateOffset);
        if (complexState->isEmpty) {
            complexState->isEmpty = false;
            if (complexState->currentValue != nullptr) {
                ownedValues_.Release(complexState->currentValue);
            }
            complexState->currentValue = ownedValues_.CopyRowAt(colVector, rowIdx, targetColTypeId_,
                targetColDataType_.get(), &copyPositionsScratch_);
            if (collectStats) {
                compareStatsFirstCopies_++;
            }
        } else {
            int cmp = CompareComplexRowAt(colVector, rowIdx, complexState->currentValue,
                targetColTypeId_, targetColDataType_.get());
            if (collectStats) {
                compareStatsCalls_++;
            }
            if (cmp > 0) {
                ownedValues_.Release(complexState->currentValue);
                complexState->currentValue = ownedValues_.CopyRowAt(colVector, rowIdx, targetColTypeId_,
                    targetColDataType_.get(), &copyPositionsScratch_);
                if (collectStats) {
                    compareStatsWinnerCopies_++;
                }
            }
        }
    }
}

void MaxComplexAggregator::ExtractValues(const AggregateState *state,
    std::vector<BaseVector *> &vectors, int32_t rowIndex)
{
    const auto *complexState = ComplexState::ConstCastState(state + aggStateOffset);
    if (complexState->isEmpty) {
        VectorHelper::SetNull(vectors[0], rowIndex);
        return;
    }
    if (complexState->currentValue == nullptr) {
        VectorHelper::SetNull(vectors[0], rowIndex);
        return;
    }
    SetComplexColValue(vectors[0], targetColTypeId_, rowIndex, complexState->currentValue);
}

void MaxComplexAggregator::ExtractValuesBatch(std::vector<AggregateState *> &groupStates,
    std::vector<BaseVector *> &vectors, int32_t rowOffset, int32_t rowCount)
{
    (void)rowOffset;
    const bool collectStats = BatchStatsEnabled();
    const bool reserveRowOutput = targetColTypeId_ == type::OMNI_ROW &&
        BatchRowReserveEnabled();
    auto *rowOutput = reserveRowOutput ? static_cast<RowVector *>(vectors[0]) : nullptr;
    if (rowOutput != nullptr && rowCount > 0) {
        rowOutput->Expand(rowCount);
        if (collectStats) {
            batchStatsReserveCalls_++;
            batchStatsReservedRows_ += static_cast<uint64_t>(rowCount);
        }
    }
    if (collectStats) {
        batchStatsCalls_++;
        batchStatsRows_ += static_cast<uint64_t>(rowCount);
    }
    for (int32_t i = 0; i < rowCount; i++) {
        const auto *complexState = ComplexState::ConstCastState(groupStates[i] + aggStateOffset);
        if (complexState->isEmpty) {
            if (collectStats) {
                batchStatsNullRows_++;
            }
            VectorHelper::SetNull(vectors[0], i);
            continue;
        }
        if (complexState->currentValue == nullptr) {
            if (collectStats) {
                batchStatsNullRows_++;
            }
            VectorHelper::SetNull(vectors[0], i);
            continue;
        }
        if (collectStats) {
            const bool nullValue = IsComplexSliceNull(complexState->currentValue, targetColTypeId_);
            if (nullValue) {
                batchStatsNullRows_++;
            } else if (targetColTypeId_ == type::OMNI_ROW) {
                batchStatsAppendRows_++;
            }
        }
        SetComplexColValue(vectors[0], targetColTypeId_, i, complexState->currentValue);
    }
}

void MaxComplexAggregator::ExtractValuesForSpill(std::vector<AggregateState *> &groupStates,
    std::vector<BaseVector *> &vectors)
{
    int32_t rowCount = static_cast<int32_t>(groupStates.size());
    for (int32_t rowIndex = 0; rowIndex < rowCount; rowIndex++) {
        auto *complexState = ComplexState::CastState(groupStates[rowIndex] + aggStateOffset);
        if (complexState->isEmpty) {
            VectorHelper::SetNull(vectors[0], rowIndex);
            continue;
        }
        if (complexState->currentValue == nullptr) {
            VectorHelper::SetNull(vectors[0], rowIndex);
        } else {
            SetComplexColValue(vectors[0], targetColTypeId_, rowIndex, complexState->currentValue);
            // Spilled states are discarded (arena reset) after extraction.
            ownedValues_.Release(complexState->currentValue);
            complexState->currentValue = nullptr;
        }
    }
}

void MaxComplexAggregator::ProcessGroupUnspill(std::vector<UnspillRowInfo> &unspillRows,
    int32_t rowCount, int32_t &vectorIndex)
{
    int32_t valueVecIdx = vectorIndex++;
    for (int32_t rowIdx = 0; rowIdx < rowCount; rowIdx++) {
        auto &row = unspillRows[rowIdx];
        VectorBatch *batch = row.batch;
        int32_t index = row.rowIdx;
        BaseVector *valueVector = batch->Get(valueVecIdx);
        auto *complexState = ComplexState::CastState(row.state + aggStateOffset);
        ComplexSliceHolder sliceHolder(GetComplexColSlice(valueVector, targetColTypeId_, index));
        vec::BaseVector *slice = sliceHolder.get();
        if (IsComplexSliceNull(slice, targetColTypeId_)) {
            continue;
        }
        if (complexState->isEmpty) {
            complexState->isEmpty = false;
            if (complexState->currentValue != nullptr) {
                ownedValues_.Release(complexState->currentValue);
            }
            complexState->currentValue = ownedValues_.Copy(slice, targetColTypeId_, targetColDataType_.get());
        } else {
            int cmp = CompareComplexSlice(slice, complexState->currentValue, targetColTypeId_, targetColDataType_.get());
            if (cmp > 0) {
                ownedValues_.Release(complexState->currentValue);
                complexState->currentValue = ownedValues_.Copy(slice, targetColTypeId_, targetColDataType_.get());
            }
        }
    }
}

void MaxComplexAggregator::ProcessAlignAggSchema(VectorBatch *result, BaseVector *originVector,
    const std::shared_ptr<NullsHelper> nullMap, const bool aggFilter)
{
    (void)aggFilter;
    int rowCount = originVector->GetSize();
    BaseVector *outVector = VectorHelper::CreateComplexVector(targetColDataType_.get(), rowCount);
    for (int index = 0; index < rowCount; index++) {
        if (nullMap != nullptr && (*nullMap)[index]) {
            VectorHelper::SetNull(outVector, index);
            continue;
        }
        ComplexSliceHolder slice(GetComplexColSlice(originVector, targetColTypeId_, index));
        SetComplexColValue(outVector, targetColTypeId_, index, slice.get());
    }
    result->Append(outVector);
}

std::unique_ptr<Aggregator> MaxComplexAggregator::Create(const DataTypes &inputTypes, const DataTypes &outputTypes,
    std::vector<int32_t> &channels, bool rawIn, bool partialOut, bool isOverflowAsNull, type::DataTypeId colTypeId)
{
    if (inputTypes.GetType(0)->GetId() != outputTypes.GetType(0)->GetId()) {
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR", "Max complex: output col type not match input");
    }
    if (colTypeId != type::OMNI_ARRAY && colTypeId != type::OMNI_ROW) {
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR",
            "Max complex: only ARRAY and ROW supported, got " + std::to_string(static_cast<int>(colTypeId)));
    }
    return std::unique_ptr<Aggregator>(new MaxComplexAggregator(inputTypes, outputTypes, channels,
        rawIn, partialOut, isOverflowAsNull, colTypeId, outputTypes.GetType(0)));
}

} // namespace op
} // namespace omniruntime
