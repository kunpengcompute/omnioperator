/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Shared min/max execution for complex types (ARRAY, ROW).
 */

#include "complex_extrema_aggregator.h"
#include "vector/vector_copy.h"
#include "vector/vector_helper.h"
#include "type/data_type.h"
#include "util/debug.h"

namespace omniruntime {
namespace op {

using namespace vec;

ComplexExtremaAggregator::~ComplexExtremaAggregator() = default;

ComplexExtremaAggregator::ComplexExtremaAggregator(FunctionType aggregateType, const DataTypes &inputTypes,
    const DataTypes &outputTypes,
    const std::vector<int32_t> &channels, bool inputRaw, bool outputPartial, bool isOverflowAsNull,
    type::DataTypeId targetColTypeId, type::DataTypePtr targetColDataType)
    : TypedAggregator(aggregateType, inputTypes, outputTypes, channels, inputRaw, outputPartial,
        isOverflowAsNull)
    , targetColTypeId_(targetColTypeId)
    , targetColDataType_(std::move(targetColDataType))
    , minimum_(aggregateType == OMNI_AGGREGATION_TYPE_MIN)
    , values_(targetColDataType_)
{}

void ComplexExtremaAggregator::InitState(AggregateState *state)
{
    auto *complexState = State(state + aggStateOffset);
    *complexState = {};
}

void ComplexExtremaAggregator::InitStates(std::vector<AggregateState *> &groupStates)
{
    for (auto *groupState : groupStates) {
        InitState(groupState);
    }
}

void ComplexExtremaAggregator::DestroyState(AggregateState *state)
{
    ReleaseValue(*State(state + aggStateOffset));
}

void ComplexExtremaAggregator::ReleaseValue(ComplexState &state)
{
    values_.Release(state);
}

void ComplexExtremaAggregator::SaveWinner(ComplexState &state, BaseVector *source, int32_t row, bool sharePage)
{
    auto saved = values_.CopyRow(source, row, sharePage && state.page == nullptr);
    values_.Release(state);
    state = saved;
}

std::vector<DataTypePtr> ComplexExtremaAggregator::GetSpillType()
{
    std::vector<DataTypePtr> spillTypes;
    spillTypes.emplace_back(GetOutputTypes().GetType(0));
    return spillTypes;
}

void ComplexExtremaAggregator::ProcessSortedGroup(std::vector<AggregateState *> &rowStates, VectorBatch *vectorBatch,
    int32_t rowOffset, int32_t rowCount, size_t aggIdx, int32_t filterOffset)
{
    if (filterOffset >= 0) {
        Aggregator::ProcessSortedGroup(rowStates, vectorBatch, rowOffset, rowCount, aggIdx, filterOffset);
        return;
    }
    ProcessRows(*State(rowStates[0] + aggStateOffset), vectorBatch->Get(channels[0]),
        rowOffset, rowCount, nullptr, true);
}

void ComplexExtremaAggregator::ProcessSortedGroups(const std::vector<SortedGroupRange> &groups,
    VectorBatch *vectorBatch, size_t aggIdx, int32_t filterOffset)
{
    if (filterOffset >= 0) {
        Aggregator::ProcessSortedGroups(groups, vectorBatch, aggIdx, filterOffset);
        return;
    }
    constexpr size_t PAGE_ROWS = ComplexValueStore::kPageRows;
    auto *source = vectorBatch->Get(channels[0]);
    std::vector<ComplexState *> states;
    std::vector<copy::RowReference> winners;
    states.reserve(PAGE_ROWS);
    winners.reserve(PAGE_ROWS);
    auto flush = [&]() {
        if (winners.empty()) {
            return;
        }
        auto saved = values_.CopyRows(source, winners);
        for (size_t row = 0; row < states.size(); ++row) {
            *states[row] = values_.Share(saved, static_cast<int32_t>(row), 1);
        }
        values_.Release(saved);
        states.clear();
        winners.clear();
    };
    for (const auto &group : groups) {
        auto *state = State(group.state + aggStateOffset);
        const int32_t winner = FindWinner(*state, source, group.rowOffset, group.rowCount, nullptr);
        if (winner < 0) {
            continue;
        }
        if (state->page != nullptr) {
            // Only a carried group has an existing winner. Replace it independently
            // so superseded variable-width payload is not retained by a new page.
            SaveWinner(*state, source, winner, false);
        } else {
            states.push_back(state);
            winners.push_back({0, winner});
            if (winners.size() == PAGE_ROWS) {
                flush();
            }
        }
    }
    flush(); // No reference to the input batch survives this call.
}

void ComplexExtremaAggregator::ProcessSingleInternal(AggregateState *state, BaseVector *vector,
    const int32_t rowOffset, const int32_t rowCount, const std::shared_ptr<NullsHelper> nullMap)
{
    // Preserve the existing entry-point mask behavior of min and max.
    ProcessRows(*State(state), vector, rowOffset, rowCount, minimum_ ? nullptr : nullMap, false);
}

void ComplexExtremaAggregator::ProcessRows(ComplexState &state, BaseVector *source, int32_t rowOffset,
    int32_t rowCount, const std::shared_ptr<NullsHelper> &nullMap, bool sharePage)
{
    const int32_t winner = FindWinner(state, source, rowOffset, rowCount, nullMap);
    if (winner >= 0) {
        SaveWinner(state, source, winner, sharePage);
    }
}

int32_t ComplexExtremaAggregator::FindWinner(const ComplexState &state, BaseVector *source,
    int32_t rowOffset, int32_t rowCount, const std::shared_ptr<NullsHelper> &nullMap) const
{
    int32_t winner = -1;
    for (int32_t i = 0; i < rowCount; ++i) {
        const int32_t row = rowOffset + i;
        if ((nullMap != nullptr && (*nullMap)[i]) || source->IsNull(row)) {
            continue;
        }
        // Preserve left-to-right comparison order, including ties and NaNs.
        const bool empty = winner < 0 && state.page == nullptr;
        const int comparison = empty ? 0 : winner < 0
            ? CompareComplexRowsAt(source, row, ComplexValueStore::Values(state), state.offset,
                targetColTypeId_, targetColDataType_.get())
            : CompareComplexRowsAt(source, row, source, winner, targetColTypeId_, targetColDataType_.get());
        const bool wins = empty || (minimum_ ? comparison < 0 : comparison > 0);
        if (wins) {
            winner = row;
        }
    }
    return winner;
}

void ComplexExtremaAggregator::ProcessGroupInternal(std::vector<AggregateState *> &rowStates,
    BaseVector *vector, const int32_t rowOffset, const std::shared_ptr<NullsHelper> nullMap)
{
    (void)vector;
    (void)nullMap;
    auto *source = curVectorBatch->Get(channels[0]);
    for (size_t i = 0; i < rowStates.size(); ++i) {
        ProcessRows(*State(rowStates[i] + aggStateOffset), source,
            rowOffset + static_cast<int32_t>(i), 1, nullptr, false);
    }
}

void ComplexExtremaAggregator::ExtractValues(const AggregateState *state,
    std::vector<BaseVector *> &vectors, int32_t rowIndex)
{
    const auto *value = State(state + aggStateOffset);
    if (value->page == nullptr) {
        SetComplexColValue(vectors[0], targetColTypeId_, rowIndex, nullptr);
    } else {
        values_.AppendTo(*value, vectors[0], rowIndex);
    }
}

void ComplexExtremaAggregator::ExtractValuesBatch(std::vector<AggregateState *> &groupStates,
    std::vector<BaseVector *> &vectors, int32_t rowOffset, int32_t rowCount)
{
    (void)rowOffset;
    std::vector<copy::VectorRow> rows;
    rows.reserve(rowCount);
    for (int32_t row = 0; row < rowCount; ++row) {
        const auto *value = State(groupStates[row] + aggStateOffset);
        rows.push_back({value->page == nullptr ? nullptr : ComplexValueStore::Values(*value), value->offset});
    }
    if (!copy::TryAppendRows(rows, vectors[0])) {
        for (int32_t row = 0; row < rowCount; ++row) {
            ExtractValues(groupStates[row], vectors, row);
        }
    }
}

void ComplexExtremaAggregator::ExtractValuesForSpill(std::vector<AggregateState *> &groupStates,
    std::vector<BaseVector *> &vectors)
{
    ExtractValuesBatch(groupStates, vectors, 0, static_cast<int32_t>(groupStates.size()));
    for (auto *state : groupStates) {
        DestroyState(state);
    }
}

void ComplexExtremaAggregator::ProcessGroupUnspill(std::vector<UnspillRowInfo> &unspillRows,
    int32_t rowCount, int32_t &vectorIndex)
{
    const int32_t valueVecIdx = vectorIndex++;
    for (int32_t row = 0; row < rowCount; ++row) {
        auto &input = unspillRows[row];
        ProcessSingleInternal(input.state + aggStateOffset, input.batch->Get(valueVecIdx), input.rowIdx, 1, nullptr);
    }
}

void ComplexExtremaAggregator::ProcessAlignAggSchema(VectorBatch *result, BaseVector *originVector,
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


} // namespace op
} // namespace omniruntime
