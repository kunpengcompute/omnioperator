/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * Description: Max aggregate for StringView
 */
#ifndef OMNI_RUNTIME_MAX_STRINGVIEW_AGGREGATOR_H
#define OMNI_RUNTIME_MAX_STRINGVIEW_AGGREGATOR_H

#include "min_stringview_aggregator.h"

namespace omniruntime {
namespace op {
inline void MaxStringViewOp(VarcharState* state, BaseVector* vector, const int32_t idx)
{
    auto* rawVector = reinterpret_cast<Vector<StringView>*>(vector);
    const StringView& strView = rawVector->GetValueRef(idx);
    int32_t curLen = strView.size();
    auto* curVal = strView.data();
    auto result = memcmp(reinterpret_cast<const char*>(state->realValue), curVal, std::min(state->len, curLen));
    if (result < 0 || (result == 0 && state->len < curLen)) {
        state->len = curLen;
        state->needUpdate = true;
        state->realValue = reinterpret_cast<int64_t>(curVal);
    }
}

inline void MaxDictStringViewOp(VarcharState* state, BaseVector* vector, const int32_t idx)
{
    auto* rawVector = reinterpret_cast<Vector<DictionaryContainer<StringView>>*>(vector);
    const StringView& strView = DictStringViewRef(vector, idx);
    int32_t curLen = strView.size();
    auto* curVal = strView.data();
    auto result = memcmp(reinterpret_cast<const char*>(state->realValue), curVal, std::min(state->len, curLen));
    if (result < 0 || (result == 0 && state->len < curLen)) {
        state->len = curLen;
        state->needUpdate = true;
        state->realValue = reinterpret_cast<int64_t>(curVal);
    }
}

inline void MaxConstStringViewOp(VarcharState* state, BaseVector* vector, const int32_t idx)
{
    auto* constVector = reinterpret_cast<ConstVector<StringView>*>(vector);
    const StringView& strView = constVector->GetConstValueRef();
    int32_t curLen = strView.size();
    auto* curVal = strView.data();
    auto result = memcmp(reinterpret_cast<const char*>(state->realValue), curVal, std::min(state->len, curLen));
    if (result < 0 || (result == 0 && state->len < curLen)) {
        state->len = curLen;
        state->needUpdate = true;
        state->realValue = reinterpret_cast<int64_t>(curVal);
    }
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
class MaxStringViewAggregator : public TypedAggregator {
public:
    ~MaxStringViewAggregator() override = default;

    size_t GetStateSize() override
    {
        return sizeof(VarcharState);
    }

    void InitState(AggregateState* state) override
    {
        auto* maxState = VarcharState::CastState(state + aggStateOffset);
        maxState->realValue = 0;
        maxState->len = 0;
        maxState->needUpdate = false;
    }

    void InitStates(std::vector<AggregateState*>& groupStates) override
    {
        for (auto groupState : groupStates) {
            InitState(groupState);
        }
    }

    void ExtractValues(const AggregateState* state, std::vector<BaseVector*>& vectors, int32_t rowIndex) override;
    void ExtractValuesBatch(std::vector<AggregateState*>& groupStates, std::vector<BaseVector*>& vectors,
                            int32_t rowOffset, int32_t rowCount) override;
    void ExtractValuesForSpill(std::vector<AggregateState*>& groupStates, std::vector<BaseVector*>& vectors) override;

    std::vector<DataTypePtr> GetSpillType() override
    {
        std::vector<DataTypePtr> spillTypes;
        spillTypes.emplace_back(inputTypes.GetType(0));
        return spillTypes;
    }

    static std::unique_ptr<Aggregator> Create(const DataTypes& inputTypes, const DataTypes& outputTypes,
                                              std::vector<int32_t>& channels, bool rawIn, bool partialOut,
                                              bool isOverflowAsNull)
    {
        if constexpr (IN_ID != OMNI_STRING_VIEW) {
            LogError("Error in max_stringview aggregator: Unsupported input type %s",
                     TypeUtil::TypeToStringLog(IN_ID).c_str());
            return nullptr;
        } else if constexpr (OUT_ID != OMNI_STRING_VIEW) {
            LogError("Error in max_stringview aggregator: Unsupported output type %s",
                     TypeUtil::TypeToStringLog(OUT_ID).c_str());
            return nullptr;
        } else {
            if (!TypedAggregator::CheckTypes("max_stringview", inputTypes, outputTypes, IN_ID, OUT_ID)) {
                return nullptr;
            }

            return std::unique_ptr<MaxStringViewAggregator<IN_ID, OUT_ID>>(new MaxStringViewAggregator<IN_ID, OUT_ID>(
                inputTypes, outputTypes, channels, rawIn, partialOut, isOverflowAsNull));
        }
    }

    void ProcessGroupUnspill(std::vector<UnspillRowInfo>& unspillRows, int32_t rowCount, int32_t& vectorIndex) override;

    void ProcessAlignAggSchema(VectorBatch* result, BaseVector* originVector,
                               const std::shared_ptr<NullsHelper> nullMap, const bool aggFilter) override;

protected:
    MaxStringViewAggregator(const DataTypes& inputTypes, const DataTypes& outputTypes, std::vector<int32_t>& channels,
                            const bool inputRaw, const bool outputPartial, const bool isOverflowAsNull)
        : TypedAggregator(OMNI_AGGREGATION_TYPE_MAX, inputTypes, outputTypes, channels, inputRaw, outputPartial,
                          isOverflowAsNull)
    {
    }

    void ProcessSingleInternal(AggregateState* state, BaseVector* v, const int32_t rowOffset, const int32_t rowCount,
                               const std::shared_ptr<NullsHelper> nullMap) override;

    void ProcessGroupInternal(std::vector<AggregateState*>& rowStates, BaseVector* v, const int32_t rowOffset,
                              const std::shared_ptr<NullsHelper> nullMap) override;

    template <typename T>
    void ProcessAlignAggSchemaInternal(VectorBatch* result, BaseVector* originVector,
                                       const std::shared_ptr<NullsHelper> nullMap);

private:
    void SaveState(VarcharState* state);
    void SaveState(AggregateState* state);
};
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_MAX_STRINGVIEW_AGGREGATOR_H
