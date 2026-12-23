/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * Description: Sort Aggregation Source File
 */
#include "sort_aggregation.h"
#include "operator/sort/indexed_sort_batch.h"
#include "vector/vector_helper.h"
#include "operator/status.h"
#include "operator/util/operator_util.h"
#include "operator/aggregation/aggregator/aggregator_factory.h"
#include "type/data_type.h"

namespace omniruntime {
namespace op {
using namespace omniruntime::type;

OmniStatus SortAggregationOperatorFactory::Init()
{
    for (auto groupByCol : groupByColsVector) {
        groupByColIndices.push_back(groupByCol);
    }
    for (auto aggInputColsVec : aggsInputColsVector) {
        std::vector<int32_t> aggInputCols;
        for (uint32_t i = 0; i < aggInputColsVec.size(); ++i) {
            aggInputCols.push_back(aggInputColsVec[i]);
        }
        aggsInputCols.push_back(aggInputCols);
    }
    auto ret = CreateAggregatorFactories(aggregatorFactories, aggFuncTypesVector, GetMaskColumns(), aggUdafNamesVector);
    return ret;
}

OmniStatus SortAggregationOperatorFactory::Close()
{
    return OMNI_STATUS_NORMAL;
}

Operator *SortAggregationOperatorFactory::CreateOperator()
{
    std::vector<ColumnIndex> groupByIndex(groupByColIndices.size(), ColumnIndex());
    std::vector<std::unique_ptr<Aggregator>> aggs;

    for (uint32_t i = 0; i < this->groupByColIndices.size(); ++i) {
        auto &type = this->groupByTypes.GetType(i);
        groupByIndex[i] = {this->groupByColIndices[i], type, type};
    }

    uint32_t aggInputColsSize = 0;
    uint32_t aggCountAllSkipCnt = 0;
    uint32_t aggregateType = OMNI_AGGREGATION_TYPE_INVALID;
    for (uint32_t i = 0; i < this->aggregatorFactories.size(); i++) {
        std::vector<int32_t> aggInputColIdxVec;
        std::vector<DataTypePtr> inputDataTypesPtr;
        aggregateType = aggFuncTypesVector[i];

        if (aggregateType == OMNI_AGGREGATION_TYPE_COUNT_ALL && inputRaws[i]) {
            inputDataTypesPtr.push_back(NoneType());
            aggInputColIdxVec.push_back(-1);
            aggCountAllSkipCnt++;
        } else {
            auto aggInputIdx = i - aggCountAllSkipCnt;
            for (uint32_t j = 0; j < this->aggsInputCols[aggInputIdx].size(); j++) {
                inputDataTypesPtr.push_back(aggInputTypes[aggInputIdx].GetType(j));
                aggInputColIdxVec.push_back(aggsInputCols[aggInputIdx][j]);
                aggInputColsSize++;
            }
        }

        auto inputTypes = DataTypes(inputDataTypesPtr).Instance();
        auto outputTypes = aggOutputTypes[i].Instance();
        auto aggregator = aggregatorFactories[i]->CreateAggregator(*inputTypes, *outputTypes, aggInputColIdxVec,
            inputRaws[i], outputPartials[i], isOverflowAsNull);
        if (UNLIKELY(aggregator == nullptr)) {
            throw OmniException("OPERATOR_RUNTIME_ERROR", "Unable to create aggregator " + std::to_string(i) + " / " +
                std::to_string(this->aggregatorFactories.size()));
        }
        aggregator->SetStatisticalAggregate(isStatisticalAggregate);
        aggs.push_back(std::move(aggregator));
    }

    auto sortAggOperator = new SortAggregationOperator(groupByIndex, aggsInputCols, aggInputColsSize, aggInputTypes,
        aggOutputTypes, std::move(aggs), inputRaws, outputPartials, hasAggFilters, operatorConfig, aggFuncTypesVector,
        step);
    sortAggOperator->Init();
    return sortAggOperator;
}

OmniStatus SortAggregationOperator::Init()
{
    if (isInited) {
        return OMNI_STATUS_NORMAL;
    }
    isInited = true;

    SetOperatorName("sortAggregation");

    int32_t groupColNum = static_cast<int32_t>(groupByCols.size());
    groupKeyTypes.resize(groupColNum);
    cachedKeyNulls.resize(groupColNum, false);

    for (int32_t i = 0; i < groupColNum; ++i) {
        groupKeyTypes[i] = groupByCols[i].input;
        outputTypes.push_back(groupByCols[i].input);
    }

    for (auto &aggregator : aggregators) {
        const std::vector<DataTypePtr> &aggOutTypes = aggregator->GetOutputTypes().Get();
        for (auto dataType : aggOutTypes) {
            outputTypes.push_back(dataType);
        }
    }

    totalAggStatesSize = 0;
    for (auto &aggregator : aggregators) {
        aggregator->SetStateOffset(totalAggStatesSize);
        totalAggStatesSize += static_cast<int32_t>(aggregator->GetStateSize());
    }

    if (totalAggStatesSize > 0) {
        currentGroupState = reinterpret_cast<AggregateState *>(
            executionContext->GetArena()->Allocate(totalAggStatesSize));
        for (auto &aggregator : aggregators) {
            aggregator->InitState(currentGroupState);
        }
    }

    int32_t rowSize = 0;
    for (auto &dt : outputTypes) {
        rowSize += OperatorUtil::GetTypeSize(dt);
    }
    outputBatchSize_ = OperatorUtil::GetConfiguredMaxRowCount(
        rowSize > 0 ? rowSize : 1, &executionContext->queryConfigRef());

    return OMNI_STATUS_NORMAL;
}

bool SortAggregationOperator::CompareGroupKey(VectorBatch *vecBatch, int32_t rowIdx)
{
    int32_t groupColNum = static_cast<int32_t>(groupByCols.size());
    if (!hasGroupStarted) {
        return false;
    }

    size_t offset = 0;
    for (int32_t i = 0; i < groupColNum; ++i) {
        auto *colVector = vecBatch->Get(groupByCols[i].idx);
        bool isNull = colVector->IsNull(rowIdx);
        if (isNull != cachedKeyNulls[i]) {
            return false;
        }
        if (isNull) {
            continue;
        }
        auto typeId = groupKeyTypes[i]->GetId();
        if (typeId == OMNI_VARCHAR || typeId == OMNI_CHAR || typeId == OMNI_VARBINARY) {
            auto *strVec = reinterpret_cast<Vector<LargeStringContainer<std::string_view>> *>(colVector);
            auto val = strVec->GetValue(rowIdx);
            auto cachedStr = std::string_view(
                reinterpret_cast<const char *>(cachedKeyData.data() + offset),
                cachedKeyStringLengths[i]);
            if (val != cachedStr) {
                return false;
            }
            offset += val.size();
        } else {
            int32_t typeSize = OperatorUtil::GetTypeSize(groupKeyTypes[i]);
            auto *rawValues = reinterpret_cast<uint8_t *>(VectorHelper::UnsafeGetValues(colVector));
            uint8_t *rowPtr = rawValues + rowIdx * typeSize;
            if (memcmp(rowPtr, cachedKeyData.data() + offset, typeSize) != 0) {
                return false;
            }
            offset += typeSize;
        }
    }
    return true;
}

void SortAggregationOperator::CacheGroupKey(VectorBatch *vecBatch, int32_t rowIdx)
{
    int32_t groupColNum = static_cast<int32_t>(groupByCols.size());
    cachedKeyData.clear();
    cachedKeyStringLengths.assign(groupColNum, 0);
    for (int32_t i = 0; i < groupColNum; ++i) {
        auto *colVector = vecBatch->Get(groupByCols[i].idx);
        bool isNull = colVector->IsNull(rowIdx);
        cachedKeyNulls[i] = isNull;
        if (isNull) {
            continue;
        }
        auto typeId = groupKeyTypes[i]->GetId();
        if (typeId == OMNI_VARCHAR || typeId == OMNI_CHAR || typeId == OMNI_VARBINARY) {
            auto *strVec = reinterpret_cast<Vector<LargeStringContainer<std::string_view>> *>(colVector);
            auto val = strVec->GetValue(rowIdx);
            const char *strData = val.data();
            int32_t strLen = static_cast<int32_t>(val.size());
            cachedKeyStringLengths[i] = static_cast<uint32_t>(strLen);
            size_t oldSize = cachedKeyData.size();
            cachedKeyData.resize(oldSize + strLen);
            memcpy(cachedKeyData.data() + oldSize, strData, strLen);
        } else {
            int32_t typeSize = OperatorUtil::GetTypeSize(groupKeyTypes[i]);
            auto *rawValues = reinterpret_cast<uint8_t *>(VectorHelper::UnsafeGetValues(colVector));
            uint8_t *rowPtr = rawValues + rowIdx * typeSize;
            size_t oldSize = cachedKeyData.size();
            cachedKeyData.resize(oldSize + typeSize);
            memcpy(cachedKeyData.data() + oldSize, rowPtr, typeSize);
        }
    }
}

void SortAggregationOperator::FinalizeCurrentGroup()
{
    if (!hasGroupStarted) {
        return;
    }
    PendingOutputGroup outputGroup;
    outputGroup.keyData = cachedKeyData;
    outputGroup.keyNulls = cachedKeyNulls;
    outputGroup.stringLengths = cachedKeyStringLengths;
    if (totalAggStatesSize > 0) {
        auto *stateCopy = AcquireStateSlot();
        memcpy(stateCopy, currentGroupState, totalAggStatesSize);
        outputGroup.state = stateCopy;
    }
    pendingOutputGroups.emplace_back(std::move(outputGroup));
}

void SortAggregationOperator::ResetAggStates()
{
    if (totalAggStatesSize > 0 && currentGroupState != nullptr) {
        for (auto &aggregator : aggregators) {
            aggregator->InitState(currentGroupState);
        }
    }
}

AggregateState *SortAggregationOperator::AcquireStateSlot()
{
    if (freeStateSlots_.empty()) {
        int32_t slotsPerBlock = outputBatchSize_ > 0 ? outputBatchSize_ : 1;
        auto block = std::make_unique<uint8_t[]>(
            static_cast<size_t>(slotsPerBlock) * static_cast<size_t>(totalAggStatesSize));
        auto *base = block.get();
        freeStateSlots_.reserve(freeStateSlots_.size() + static_cast<size_t>(slotsPerBlock));
        for (int32_t i = 0; i < slotsPerBlock; ++i) {
            freeStateSlots_.push_back(
                reinterpret_cast<AggregateState *>(base + static_cast<size_t>(i) * totalAggStatesSize));
        }
        stateSlotBlocks_.push_back(std::move(block));
    }
    AggregateState *slot = freeStateSlots_.back();
    freeStateSlots_.pop_back();
    return slot;
}

void SortAggregationOperator::ReleaseStateSlot(AggregateState *slot)
{
    if (slot != nullptr) {
        freeStateSlots_.push_back(slot);
    }
}

std::vector<bool> SortAggregationOperator::GetIndexedChannels(const DataTypes &types) const
{
    std::vector<bool> indexed(types.GetSize(), false);
    std::vector<bool> materialized(types.GetSize(), false);
    for (const auto &agg : aggregators) {
        const auto &channels = agg->GetInputChannels();
        for (auto channel : channels) {
            if (channel < 0) continue;
            const auto type = types.GetType(channel)->GetId();
            if (channels.size() == 1 && (type == OMNI_ROW || type == OMNI_ARRAY) &&
                dynamic_cast<const IndexedSortedAggregator *>(agg.get()) != nullptr) {
                indexed[channel] = true;
            } else {
                materialized[channel] = true;
            }
        }
    }
    for (const auto &key : groupByCols) {
        materialized[key.idx] = true;
    }
    for (size_t channel = 0; channel < indexed.size(); ++channel) {
        indexed[channel] = indexed[channel] && !materialized[channel];
    }
    return indexed;
}

int32_t SortAggregationOperator::AddInput(VectorBatch *vecBatch)
{
    std::unique_ptr<VectorBatch> input(vecBatch);
    setInputedData(true);
    if (vecBatch->GetRowCount() > 0) {
        ProcessInput(vecBatch, nullptr);
    }
    ResetInputVecBatch();
    return 0;
}

void SortAggregationOperator::AddIndexedInput(const IndexedSortBatch &batch)
{
    setInputedData(true);
    ProcessInput(batch.materialized.get(), &batch);
}

void SortAggregationOperator::ProcessInput(VectorBatch *vecBatch, const IndexedSortBatch *indexedBatch)
{
    const auto rowCount = vecBatch->GetRowCount();
    UpdateAddInputInfo(rowCount);
    std::vector<SortedGroupRange> groups;
    int32_t groupStart = 0;

    for (int32_t rowIdx = 0; rowIdx < rowCount; ++rowIdx) {
        if (hasGroupStarted && !CompareGroupKey(vecBatch, rowIdx)) {
            // Transfer the carry to a stable slot before resetting the current
            // state. Its rows in this batch are processed below, by column.
            FinalizeCurrentGroup();
            if (rowIdx > groupStart) {
                groups.push_back({pendingOutputGroups.back().state, groupStart, rowIdx - groupStart});
            }
            groupStart = rowIdx;
            ResetAggStates();
            CacheGroupKey(vecBatch, rowIdx);
        }

        if (!hasGroupStarted) {
            hasGroupStarted = true;
            CacheGroupKey(vecBatch, rowIdx);
        }
    }
    groups.push_back({currentGroupState, groupStart, rowCount - groupStart});
    int32_t filterOffset = vecBatch->GetVectorCount() - aggFiltersCount;
    for (size_t aggIdx = 0; aggIdx < aggregators.size(); ++aggIdx) {
        auto *agg = aggregators[aggIdx].get();
        if (indexedBatch != nullptr && agg->GetInputChannels().size() == 1) {
            const auto channel = agg->GetInputChannels()[0];
            if (channel >= 0 && indexedBatch->indexed[channel].pages != nullptr) {
                dynamic_cast<IndexedSortedAggregator &>(*agg).ProcessIndexedSortedGroups(groups,
                    indexedBatch->indexed[channel]);
                continue;
            }
        }
        const bool filtered = aggIdx < hasAggFilters.size() && hasAggFilters[aggIdx] == 1;
        agg->ProcessSortedGroups(groups, vecBatch, aggIdx, filtered ? filterOffset++ : -1);
    }
}

int32_t SortAggregationOperator::GetOutput(VectorBatch **outputVecBatch)
{
    if (!hasInputedData()) {
        if (noMoreInput_) {
            SetStatus(OMNI_STATUS_FINISHED);
        }
        return 0;
    }

    // While more input may still arrive, only emit once a full batch of finalized
    // groups has accumulated; the in-flight group is never finalized here because
    // later batches can still append rows with the same key.
    if (!noMoreInput_) {
        int32_t pendingCount = static_cast<int32_t>(pendingOutputGroups.size()) - outputCursor;
        if (pendingCount < outputBatchSize_) {
            SetStatus(OMNI_STATUS_NORMAL);
            return 0;
        }
    }

    if (noMoreInput_ && hasGroupStarted) {
        FinalizeCurrentGroup();
        hasGroupStarted = false;
    }

    if (pendingOutputGroups.empty() || outputCursor >= static_cast<int32_t>(pendingOutputGroups.size())) {
        if (noMoreInput_) {
            SetStatus(OMNI_STATUS_FINISHED);
        }
        return 0;
    }

    int32_t remaining = static_cast<int32_t>(pendingOutputGroups.size()) - outputCursor;
    int32_t outputRowCount = remaining < outputBatchSize_ ? remaining : outputBatchSize_;
    auto *output = new VectorBatch(outputRowCount);
    for (auto &dt : outputTypes) {
        auto typeId = dt->GetId();
        if (typeId == OMNI_ARRAY || typeId == OMNI_MAP || typeId == OMNI_ROW) {
            output->Append(VectorHelper::CreateComplexVector(dt.get(), outputRowCount));
            continue;
        }
        if (typeId == OMNI_VARCHAR || typeId == OMNI_CHAR || typeId == OMNI_VARBINARY) {
            output->Append(new Vector<LargeStringContainer<std::string_view>>(outputRowCount));
        } else {
            switch (typeId) {
                case OMNI_INT:
                case OMNI_DATE32:
                case OMNI_TIME32:
                    output->Append(new Vector<int32_t>(outputRowCount));
                    break;
                case OMNI_LONG:
                case OMNI_DATE64:
                case OMNI_TIME64:
                case OMNI_TIMESTAMP:
                case OMNI_DECIMAL64:
                    output->Append(new Vector<int64_t>(outputRowCount));
                    break;
                case OMNI_DOUBLE:
                    output->Append(new Vector<double>(outputRowCount));
                    break;
                case OMNI_FLOAT:
                    output->Append(new Vector<float>(outputRowCount));
                    break;
                case OMNI_BOOLEAN:
                    output->Append(new Vector<bool>(outputRowCount));
                    break;
                case OMNI_SHORT:
                    output->Append(new Vector<int16_t>(outputRowCount));
                    break;
                case OMNI_BYTE:
                    output->Append(new Vector<int8_t>(outputRowCount));
                    break;
                case OMNI_DECIMAL128:
                    output->Append(new Vector<Decimal128>(outputRowCount));
                    break;
                default:
                    output->Append(new Vector<int64_t>(outputRowCount));
                    break;
            }
        }
    }

    int32_t groupColNum = static_cast<int32_t>(groupByCols.size());
    size_t aggNum = aggregators.size();

    for (int32_t outRow = 0; outRow < outputRowCount; ++outRow) {
        auto &group = pendingOutputGroups[static_cast<size_t>(outputCursor) + outRow];
        size_t keyOffset = 0;

        for (int32_t i = 0; i < groupColNum; ++i) {
            auto *outputVec = output->Get(i);
            if (group.keyNulls[i]) {
                outputVec->SetNull(outRow);
            } else {
                auto typeId = groupKeyTypes[i]->GetId();
                if (typeId == OMNI_VARCHAR || typeId == OMNI_CHAR || typeId == OMNI_VARBINARY) {
                    auto *strVec = reinterpret_cast<Vector<LargeStringContainer<std::string_view>> *>(outputVec);
                    auto val = std::string_view(
                        reinterpret_cast<const char *>(group.keyData.data() + keyOffset),
                        group.stringLengths[i]);
                    strVec->SetValue(outRow, val);
                    keyOffset += group.stringLengths[i];
                } else {
                    int32_t typeSize = OperatorUtil::GetTypeSize(groupKeyTypes[i]);
                    auto *rawOutput = reinterpret_cast<uint8_t *>(VectorHelper::UnsafeGetValues(outputVec));
                    memcpy(rawOutput + outRow * typeSize, group.keyData.data() + keyOffset, typeSize);
                    keyOffset += typeSize;
                }
            }
        }
    }

    if (aggNum > 0 && totalAggStatesSize > 0) {
        std::vector<AggregateState *> allStates(outputRowCount);
        for (int32_t row = 0; row < outputRowCount; ++row) {
            allStates[row] = pendingOutputGroups[static_cast<size_t>(outputCursor) + row].state;
        }
        int32_t aggOutputStartIndex = groupColNum;
        for (size_t aggIndex = 0; aggIndex < aggNum; ++aggIndex) {
            auto &aggregator = aggregators[aggIndex];
            const auto oneAggOutputCols = aggOutputTypes[aggIndex].GetSize();
            std::vector<BaseVector *> adaptAggVectors(oneAggOutputCols);
            for (auto j = 0; j < oneAggOutputCols; j++) {
                adaptAggVectors[j] = output->Get(aggOutputStartIndex + j);
            }
            aggOutputStartIndex += oneAggOutputCols;
            aggregator->ExtractValuesBatch(allStates, adaptAggVectors, 0, outputRowCount);
        }

        // Pending states live in recycled slots; after extraction release each
        // aggregator's state-owned complex copies and return the slot, otherwise
        // the payload stays live until the aggregator destructor.
        for (int32_t row = 0; row < outputRowCount; ++row) {
            for (auto &aggregator : aggregators) {
                aggregator->DestroyState(allStates[row]);
            }
            ReleaseStateSlot(allStates[row]);
        }
    }

    // Release the emitted groups' key storage immediately instead of holding all
    // keys until the end; states were already released above via DestroyState.
    for (int32_t row = 0; row < outputRowCount; ++row) {
        auto &group = pendingOutputGroups[static_cast<size_t>(outputCursor) + row];
        group.keyData = std::vector<uint8_t>();
        group.keyNulls = std::vector<bool>();
        group.stringLengths = std::vector<uint32_t>();
        group.state = nullptr;
    }
    outputCursor += outputRowCount;
    if (outputCursor >= static_cast<int32_t>(pendingOutputGroups.size())) {
        pendingOutputGroups.clear();
        outputCursor = 0;
    }
    *outputVecBatch = output;
    if (noMoreInput_ && pendingOutputGroups.empty()) {
        SetStatus(OMNI_STATUS_FINISHED);
    }
    return outputRowCount;
}

OmniStatus SortAggregationOperator::Close()
{
    executionContext->GetArena()->Reset();
    // State slots are plain heap blocks outside the arena; return them here
    // instead of waiting for operator destruction.
    freeStateSlots_.clear();
    stateSlotBlocks_.clear();
    UpdateCloseInfo();
    return OMNI_STATUS_NORMAL;
}
} // namespace op
} // namespace omniruntime
