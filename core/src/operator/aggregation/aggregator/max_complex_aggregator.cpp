/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Max aggregate for complex types (ARRAY, ROW).
 */

#include "max_complex_aggregator.h"
#include "vector/vector_copy.h"
#include "vector/vector_helper.h"
#include "type/data_type.h"
#include "util/debug.h"

namespace omniruntime {
namespace op {

using namespace vec;

MaxComplexAggregator::~MaxComplexAggregator() = default;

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
    complexState->page = nullptr;
    complexState->row = 0;
}

void MaxComplexAggregator::InitStates(std::vector<AggregateState *> &groupStates)
{
    for (auto *groupState : groupStates) {
        InitState(groupState);
    }
}

void MaxComplexAggregator::DestroyState(AggregateState *state)
{
    ReleaseValue(*ComplexState::CastState(state + aggStateOffset));
}

void MaxComplexAggregator::ReleaseValue(ComplexState &state)
{
    auto *page = state.page;
    state.page = nullptr;
    if (page != nullptr && --page->references == 0) {
        if (appendPage_ == page) {
            appendPage_ = nullptr;
        }
        valuePages_.erase(page);
    }
}

void MaxComplexAggregator::SaveWinner(ComplexState &state, BaseVector *source, int32_t row, bool sharePage)
{
    // Only first winners in sorted groups share a page. Updates and hash/unspill
    // winners use individual pages so replaced variable-width data is reclaimed.
    constexpr int32_t PAGE_ROWS = 128;
    sharePage = sharePage && state.page == nullptr;
    ValuePage *page = sharePage ? appendPage_ : nullptr;
    std::unique_ptr<ValuePage> newPage;
    if (page == nullptr || page->rows == PAGE_ROWS) {
        newPage = std::make_unique<ValuePage>();
        newPage->values.reset(VectorHelper::CreateComplexVector(targetColDataType_.get(), 0));
        page = newPage.get();
    }
    const int32_t position = page->rows;
    if (!winnerCopier_.TryAppend(source, row, 1, page->values.get(), position)) {
        // Keep support for layouts outside the shared copier without keeping a
        // second state representation (ARRAY copies here contain bare elements).
        ComplexSliceHolder value(CopyComplexRowAt(source, row, targetColTypeId_, targetColDataType_.get()));
        page->values->Expand(position + 1);
        SetComplexColValue(page->values.get(), targetColTypeId_, position, value.get());
    }
    if (newPage != nullptr) {
        valuePages_.emplace(page, std::move(newPage));
    }
    ++page->rows;
    ++page->references;
    if (sharePage) {
        appendPage_ = page;
    }
    ReleaseValue(state);
    state.page = page;
    state.row = position;
}

std::vector<DataTypePtr> MaxComplexAggregator::GetSpillType()
{
    std::vector<DataTypePtr> spillTypes;
    spillTypes.emplace_back(GetOutputTypes().GetType(0));
    return spillTypes;
}

void MaxComplexAggregator::ProcessSortedGroup(std::vector<AggregateState *> &rowStates, VectorBatch *vectorBatch,
    int32_t rowOffset, int32_t rowCount, size_t aggIdx, int32_t filterOffset)
{
    if (filterOffset >= 0) {
        Aggregator::ProcessSortedGroup(rowStates, vectorBatch, rowOffset, rowCount, aggIdx, filterOffset);
        return;
    }
    ProcessRows(*ComplexState::CastState(rowStates[0] + aggStateOffset), vectorBatch->Get(channels[0]),
        rowOffset, rowCount, nullptr, true);
}

void MaxComplexAggregator::ProcessSortedGroups(const std::vector<SortedGroupRange> &groups,
    VectorBatch *vectorBatch, size_t aggIdx, int32_t filterOffset)
{
    if (filterOffset >= 0) {
        Aggregator::ProcessSortedGroups(groups, vectorBatch, aggIdx, filterOffset);
        return;
    }
    constexpr size_t PAGE_ROWS = 128;
    auto *source = vectorBatch->Get(channels[0]);
    std::vector<ComplexState *> states;
    std::vector<copy::RowReference> winners;
    states.reserve(PAGE_ROWS);
    winners.reserve(PAGE_ROWS);
    auto flush = [&]() {
        if (winners.empty()) {
            return;
        }
        auto page = std::make_unique<ValuePage>();
        page->values.reset(VectorHelper::CreateComplexVector(targetColDataType_.get(), 0));
        if (copy::TryAppendRows({source}, winners, page->values.get())) {
            page->rows = static_cast<int32_t>(winners.size());
            page->references = page->rows;
            auto *saved = page.get();
            valuePages_.emplace(saved, std::move(page));
            for (size_t row = 0; row < states.size(); ++row) {
                states[row]->page = saved;
                states[row]->row = static_cast<int32_t>(row);
            }
        } else {
            for (size_t row = 0; row < states.size(); ++row) {
                SaveWinner(*states[row], source, winners[row].position, true);
            }
        }
        states.clear();
        winners.clear();
    };
    for (const auto &group : groups) {
        auto *state = ComplexState::CastState(group.state + aggStateOffset);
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

void MaxComplexAggregator::ProcessSingleInternal(AggregateState *state, BaseVector *vector,
    const int32_t rowOffset, const int32_t rowCount, const std::shared_ptr<NullsHelper> nullMap)
{
    ProcessRows(*ComplexState::CastState(state), vector, rowOffset, rowCount, nullMap, false);
}

void MaxComplexAggregator::ProcessRows(ComplexState &state, BaseVector *source, int32_t rowOffset,
    int32_t rowCount, const std::shared_ptr<NullsHelper> &nullMap, bool sharePage)
{
    const int32_t winner = FindWinner(state, source, rowOffset, rowCount, nullMap);
    if (winner >= 0) {
        SaveWinner(state, source, winner, sharePage);
    }
}

int32_t MaxComplexAggregator::FindWinner(const ComplexState &state, BaseVector *source,
    int32_t rowOffset, int32_t rowCount, const std::shared_ptr<NullsHelper> &nullMap) const
{
    int32_t winner = -1;
    for (int32_t i = 0; i < rowCount; ++i) {
        const int32_t row = rowOffset + i;
        if ((nullMap != nullptr && (*nullMap)[i]) || source->IsNull(row)) {
            continue;
        }
        // Preserve left-to-right comparison order, including ties and NaNs.
        const bool wins = winner < 0 ?
            (state.page == nullptr || CompareComplexRowsAt(source, row, state.page->values.get(), state.row,
                targetColTypeId_, targetColDataType_.get()) > 0) :
            CompareComplexRowsAt(source, row, source, winner, targetColTypeId_, targetColDataType_.get()) > 0;
        if (wins) {
            winner = row;
        }
    }
    return winner;
}

void MaxComplexAggregator::ProcessGroupInternal(std::vector<AggregateState *> &rowStates,
    BaseVector *vector, const int32_t rowOffset, const std::shared_ptr<NullsHelper> nullMap)
{
    (void)vector;
    (void)nullMap;
    auto *source = curVectorBatch->Get(channels[0]);
    for (size_t i = 0; i < rowStates.size(); ++i) {
        ProcessRows(*ComplexState::CastState(rowStates[i] + aggStateOffset), source,
            rowOffset + static_cast<int32_t>(i), 1, nullptr, false);
    }
}

void MaxComplexAggregator::ExtractValues(const AggregateState *state,
    std::vector<BaseVector *> &vectors, int32_t rowIndex)
{
    const auto *value = ComplexState::ConstCastState(state + aggStateOffset);
    if (value->page == nullptr) {
        SetComplexColValue(vectors[0], targetColTypeId_, rowIndex, nullptr);
    } else if (!copy::TryAppendRange(value->page->values.get(), value->row, 1, vectors[0], rowIndex)) {
        ComplexSliceHolder slice(GetComplexColSlice(value->page->values.get(), targetColTypeId_, value->row));
        SetComplexColValue(vectors[0], targetColTypeId_, rowIndex, slice.get());
    }
}

void MaxComplexAggregator::ExtractValuesBatch(std::vector<AggregateState *> &groupStates,
    std::vector<BaseVector *> &vectors, int32_t rowOffset, int32_t rowCount)
{
    (void)rowOffset;
    std::vector<copy::VectorRow> rows;
    rows.reserve(rowCount);
    for (int32_t row = 0; row < rowCount; ++row) {
        const auto *value = ComplexState::ConstCastState(groupStates[row] + aggStateOffset);
        rows.push_back({value->page == nullptr ? nullptr : value->page->values.get(), value->row});
    }
    if (!copy::TryAppendRows(rows, vectors[0])) {
        for (int32_t row = 0; row < rowCount; ++row) {
            ExtractValues(groupStates[row], vectors, row);
        }
    }
}

void MaxComplexAggregator::ExtractValuesForSpill(std::vector<AggregateState *> &groupStates,
    std::vector<BaseVector *> &vectors)
{
    ExtractValuesBatch(groupStates, vectors, 0, static_cast<int32_t>(groupStates.size()));
    for (auto *state : groupStates) {
        DestroyState(state);
    }
}

void MaxComplexAggregator::ProcessGroupUnspill(std::vector<UnspillRowInfo> &unspillRows,
    int32_t rowCount, int32_t &vectorIndex)
{
    const int32_t valueVecIdx = vectorIndex++;
    for (int32_t row = 0; row < rowCount; ++row) {
        auto &input = unspillRows[row];
        ProcessSingleInternal(input.state + aggStateOffset, input.batch->Get(valueVecIdx), input.rowIdx, 1, nullptr);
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
