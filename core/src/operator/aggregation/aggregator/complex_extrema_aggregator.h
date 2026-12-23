/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Shared min/max execution for ARRAY and ROW with owned winner pages.
 */
#ifndef OMNI_RUNTIME_COMPLEX_EXTREMA_AGGREGATOR_H
#define OMNI_RUNTIME_COMPLEX_EXTREMA_AGGREGATOR_H

#include "typed_aggregator.h"
#include "complex_aggregator_util.h"
#include "complex_value_store.h"
#include "operator/aggregation/vector_getter.h"

#include <cstdint>

namespace omniruntime {
namespace op {

class ComplexExtremaAggregator : public TypedAggregator, public IndexedSortedAggregator {
    using ComplexState = ComplexValueStore::Range;
    static ComplexState *State(AggregateState *state) { return reinterpret_cast<ComplexState *>(state); }
    static const ComplexState *State(const AggregateState *state)
    { return reinterpret_cast<const ComplexState *>(state); }

public:
    ~ComplexExtremaAggregator() override;

    void ProcessSortedGroup(std::vector<AggregateState *> &rowStates, VectorBatch *vectorBatch,
        int32_t rowOffset, int32_t rowCount, size_t aggIdx, int32_t filterOffset) override;

    void ProcessSortedGroups(const std::vector<SortedGroupRange> &groups, VectorBatch *vectorBatch,
        size_t aggIdx, int32_t filterOffset) override;
    void ProcessIndexedSortedGroups(const std::vector<SortedGroupRange> &groups,
        const IndexedSortColumn &column) override;

    void ExtractValues(const AggregateState *state, std::vector<BaseVector *> &vectors, int32_t rowIndex) override;
    void ExtractValuesBatch(std::vector<AggregateState *> &groupStates, std::vector<BaseVector *> &vectors,
        int32_t rowOffset, int32_t rowCount) override;
    void ExtractValuesForSpill(std::vector<AggregateState *> &groupStates, std::vector<BaseVector *> &vectors) override;
    void InitState(AggregateState *state) override;
    void InitStates(std::vector<AggregateState *> &groupStates) override;
    void DestroyState(AggregateState *state) override;
    std::vector<DataTypePtr> GetSpillType() override;
    size_t GetStateSize() override
    {
        return sizeof(ComplexState);
    }
    void ProcessGroupUnspill(std::vector<UnspillRowInfo> &unspillRows, int32_t rowCount, int32_t &vectorIndex) override;
    void ProcessAlignAggSchema(VectorBatch *result, BaseVector *originVector,
        const std::shared_ptr<NullsHelper> nullMap, const bool aggFilter) override;

protected:
    ComplexExtremaAggregator(FunctionType aggregateType, const DataTypes &inputTypes, const DataTypes &outputTypes,
        const std::vector<int32_t> &channels, bool inputRaw, bool outputPartial, bool isOverflowAsNull,
        type::DataTypeId targetColTypeId, type::DataTypePtr targetColDataType);

    void ProcessSingleInternal(AggregateState *state, BaseVector *vector, const int32_t rowOffset,
        const int32_t rowCount, const std::shared_ptr<NullsHelper> nullMap) override;
    void ProcessGroupInternal(std::vector<AggregateState *> &rowStates, BaseVector *vector, const int32_t rowOffset,
        const std::shared_ptr<NullsHelper> nullMap) override;

private:
    void ReleaseValue(ComplexState &state);
    void SaveWinner(ComplexState &state, BaseVector *source, int32_t row, bool sharePage);
    void ProcessRows(ComplexState &state, BaseVector *source, int32_t rowOffset, int32_t rowCount,
        const std::shared_ptr<NullsHelper> &nullMap, bool sharePage);
    template <typename Winner, typename RowAt, typename CopyWinners>
    void ProcessSortedRows(const std::vector<SortedGroupRange> &groups, RowAt rowAt, CopyWinners copyWinners);
    template <typename RowAt>
    copy::VectorRow FindWinner(const ComplexState &state, RowAt rowAt, int32_t rowOffset, int32_t rowCount,
        const std::shared_ptr<NullsHelper> &nullMap) const;

    type::DataTypeId targetColTypeId_;
    type::DataTypePtr targetColDataType_;
    bool minimum_;
    ComplexValueStore values_;
};

} // namespace op
} // namespace omniruntime

#endif // OMNI_RUNTIME_COMPLEX_EXTREMA_AGGREGATOR_H
