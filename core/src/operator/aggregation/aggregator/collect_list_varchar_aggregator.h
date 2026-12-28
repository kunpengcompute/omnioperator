/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * Description: CollectList aggregation for VARCHAR/CHAR/VARBINARY/STRING_VIEW (state: std::vector<std::string>*).
 */

#ifndef OMNI_RUNTIME_COLLECT_LIST_VARCHAR_AGGREGATOR_H
#define OMNI_RUNTIME_COLLECT_LIST_VARCHAR_AGGREGATOR_H

#include <vector>
#include "typed_aggregator.h"

namespace omniruntime::op {

/**
 * CollectList for string/binary types. State holds std::vector<std::string>* (order and duplicates preserved).
 * Raw input: flat/dictionary/const Vector<LargeStringContainer<std::string_view>> (VARCHAR/CHAR/VARBINARY) or
 * Vector<StringView> (STRING_VIEW) -- either way the bytes are copied into the owned std::string state, so
 * the intermediate/final output element type stays VARCHAR-family regardless of raw input type.
 * Output: ArrayVector with element vector LargeStringContainer<std::string_view>.
 */
class CollectListVarcharAggregator : public TypedAggregator {
public:
    CollectListVarcharAggregator(const DataTypes& inputTypes, const DataTypes& outputTypes,
                                 const std::vector<int32_t>& channels, bool inputRaw, bool outputPartial,
                                 bool isOverflowAsNull);
    ~CollectListVarcharAggregator() override;

    void ExtractValues(const AggregateState* state, std::vector<BaseVector*>& vectors, int32_t rowIndex) override;
    void ExtractValuesBatch(std::vector<AggregateState*>& groupStates, std::vector<BaseVector*>& vectors,
                            int32_t rowOffset, int32_t rowCount) override;
    void ExtractValuesForSpill(std::vector<AggregateState*>& groupStates, std::vector<BaseVector*>& vectors) override;
    void InitState(AggregateState* state) override;
    void InitStates(std::vector<AggregateState*>& groupStates) override;
    void DestroyState(AggregateState* state);
    std::vector<DataTypePtr> GetSpillType() override;
    size_t GetStateSize() override
    {
        return 8u;
    }

    void ProcessGroupUnspill(std::vector<UnspillRowInfo>& unspillRows, int32_t rowCount, int32_t& vectorIndex) override;
    void ProcessAlignAggSchema(VectorBatch* result, BaseVector* originVector,
                               const std::shared_ptr<NullsHelper> nullMap, const bool aggFilter) override;

protected:
    void ProcessSingleInternal(AggregateState* state, BaseVector* vector, const int32_t rowOffset,
                               const int32_t rowCount, const std::shared_ptr<NullsHelper> nullMap) override;
    void ProcessGroupInternal(std::vector<AggregateState*>& rowStates, BaseVector* vector, const int32_t rowOffset,
                              const std::shared_ptr<NullsHelper> nullMap) override;

private:
    void ExtractSingleRow(const AggregateState* state, ArrayVector* v, int32_t rowIndex,
                          omniruntime::mem::OmniTaskMemoryPool* elemPool);
    void ExtractValuesBatchImpl(std::vector<AggregateState*>& groupStates, std::vector<BaseVector*>& vectors,
                                int32_t rowOffset, int32_t rowCount, omniruntime::mem::OmniTaskMemoryPool* elemPool);

    std::vector<int64_t> allocatedListAddrs_;
    type::DataTypeId elementTypeId_; // OMNI_VARCHAR, OMNI_CHAR, or OMNI_VARBINARY for output element vector
    bool isStringViewInput_ = false; // true when the raw input column's runtime type is OMNI_STRING_VIEW
};

} // namespace omniruntime::op

#endif // OMNI_RUNTIME_COLLECT_LIST_VARCHAR_AGGREGATOR_H
