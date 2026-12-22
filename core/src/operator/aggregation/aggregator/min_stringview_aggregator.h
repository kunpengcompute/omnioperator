/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * Description: Min aggregate for StringView
 */
#ifndef OMNI_RUNTIME_MIN_STRINGVIEW_AGGREGATOR_H
#define OMNI_RUNTIME_MIN_STRINGVIEW_AGGREGATOR_H

#include "min_varchar_aggregator.h"
#include "operator/aggregation/definitions.h"
#include "typed_aggregator.h"

namespace omniruntime {
namespace op {
// Reuses VarcharState (min_varchar_aggregator.h): the layout (a raw pointer + length +
// needUpdate flag) is type-agnostic. During accumulation `realValue` may point into the current
// input batch's own buffer (transient); SaveState() below copies the winning bytes into an
// arena-owned buffer before the state can outlive that batch, matching the VARCHAR aggregator's
// safety pattern. StringView's own SetValue() (vector.h) performs a further deep copy into the
// destination vector's string buffer, so the arena copy here does not need to be the final home.

// A StringView of up to 12 bytes keeps its bytes inside the descriptor, so data() of a by-value
// copy points into that copy. The aggregate state keeps data() until SaveState copies the bytes, so
// every read below takes the StringView in place.
ALWAYS_INLINE const StringView& DictStringViewRef(BaseVector* vector, const int32_t idx)
{
    auto* dictVector = reinterpret_cast<Vector<DictionaryContainer<StringView>>*>(vector);
    return unsafe::UnsafeDictionaryVector::GetDictionary(
        dictVector)[unsafe::UnsafeDictionaryVector::GetIds(dictVector)[idx]];
}

inline void MinStringViewOp(VarcharState* state, BaseVector* vector, const int32_t idx)
{
    auto* rawVector = reinterpret_cast<Vector<StringView>*>(vector);
    const StringView& strView = rawVector->GetValueRef(idx);
    const auto* curVal = strView.data();
    int32_t curLen = strView.size();
    auto len = state->len;
    auto result = memcmp((const char*)state->realValue, curVal, std::min(len, curLen));
    if (result > 0 || (result == 0 && len > curLen)) {
        state->len = curLen;
        state->needUpdate = true;
        state->realValue = reinterpret_cast<int64_t>(curVal);
    }
}

inline void MinDictStringViewOp(VarcharState* state, BaseVector* vector, const int32_t idx)
{
    auto* rawVector = reinterpret_cast<Vector<DictionaryContainer<StringView>>*>(vector);
    const StringView& strView = DictStringViewRef(vector, idx);
    const auto* curVal = strView.data();
    int32_t curLen = strView.size();
    int32_t len = state->len;
    auto result = memcmp((const char*)state->realValue, curVal, std::min(len, curLen));
    if (result > 0 || (result == 0 && len > curLen)) {
        state->len = curLen;
        state->needUpdate = true;
        state->realValue = reinterpret_cast<int64_t>(curVal);
    }
}

inline void MinConstStringViewOp(VarcharState* state, BaseVector* vector, const int32_t idx)
{
    auto* constVector = reinterpret_cast<ConstVector<StringView>*>(vector);
    const StringView& strView = constVector->GetConstValueRef();
    const auto* curVal = strView.data();
    int32_t curLen = strView.size();
    auto len = state->len;
    auto result = memcmp((const char*)state->realValue, curVal, std::min(len, curLen));
    if (result > 0 || (result == 0 && len > curLen)) {
        state->len = curLen;
        state->needUpdate = true;
        state->realValue = reinterpret_cast<int64_t>(curVal);
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddStringView(AggregateState* state, BaseVector* vector, const int32_t rowOffset,
                                         const int32_t rowCount)
{
    auto* rawVector = reinterpret_cast<Vector<StringView>*>(vector);
    if (rowCount > 0) {
        int32_t idx = rowOffset;
        const auto end = rowOffset + rowCount;
        auto* svState = VarcharState::CastState(state);
        if (svState->realValue == 0) {
            const StringView& strView = rawVector->GetValueRef(idx++);
            svState->realValue = reinterpret_cast<int64_t>(strView.data());
            svState->len = strView.size();
            svState->needUpdate = true;
        }
        while (idx < end) {
            OP(svState, vector, idx++);
        }
    }
}

template <void (*OP)(VarcharState* state, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddDictStringView(AggregateState* state, BaseVector* vector, const int32_t rowOffset,
                                             const int32_t rowCount)
{
    if (rowCount > 0) {
        auto rawVector = reinterpret_cast<Vector<DictionaryContainer<StringView>>*>(vector);
        auto* svState = VarcharState::CastState(state);
        int32_t idx = rowOffset;
        const auto end = rowOffset + rowCount;

        if (svState->realValue == 0) {
            const StringView& strView = DictStringViewRef(vector, idx++);
            svState->len = strView.size();
            svState->realValue = reinterpret_cast<int64_t>(strView.data());
            svState->needUpdate = true;
        }
        while (idx < end) {
            OP(svState, vector, idx++);
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddConstStringView(AggregateState* state, BaseVector* vector, const int32_t rowOffset,
                                              const int32_t rowCount)
{
    auto* constVector = reinterpret_cast<ConstVector<StringView>*>(vector);
    if (rowCount > 0) {
        int32_t idx = rowOffset;
        const auto end = rowOffset + rowCount;
        auto* svState = VarcharState::CastState(state);
        if (svState->realValue == 0) {
            const StringView& strView = constVector->GetConstValueRef();
            svState->realValue = reinterpret_cast<int64_t>(strView.data());
            svState->len = strView.size();
            svState->needUpdate = true;
            idx++;
        }
        while (idx < end) {
            OP(svState, vector, idx++);
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddConditionalStringView(AggregateState* state, BaseVector* vector, const int32_t rowOffset,
                                                    const int32_t rowCount, const NullsHelper& condition)
{
    if (rowCount > 0) {
        auto rawVector = reinterpret_cast<Vector<StringView>*>(vector);

        auto* svState = VarcharState::CastState(state);
        int32_t idx = rowOffset;
        const auto end = rowOffset + rowCount;

        int32_t index = 0;
        if (svState->realValue == 0) {
            while (idx < end) {
                if (!condition[index]) {
                    const StringView& strView = rawVector->GetValueRef(idx);
                    svState->realValue = reinterpret_cast<int64_t>(strView.data());
                    svState->len = strView.size();
                    svState->needUpdate = true;
                    ++index;
                    ++idx;
                    break;
                }
                ++index;
                ++idx;
            }
        }

        while (idx < end) {
            if (!condition[index]) {
                OP(svState, vector, idx);
            }
            ++index;
            ++idx;
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddDictConditionalStringView(AggregateState* state, BaseVector* vector,
                                                        const int32_t rowOffset, const int32_t rowCount,
                                                        const NullsHelper& condition)
{
    if (rowCount > 0) {
        auto* rawVector = reinterpret_cast<Vector<DictionaryContainer<StringView>>*>(vector);
        auto* svState = VarcharState::CastState(state);
        int32_t idx = rowOffset;
        const auto end = rowOffset + rowCount;

        if (svState->realValue == 0) {
            while (idx < end) {
                if (!condition[idx]) {
                    const StringView& strView = DictStringViewRef(vector, idx);
                    svState->realValue = reinterpret_cast<int64_t>(strView.data());
                    svState->len = strView.size();
                    svState->needUpdate = true;
                    ++idx;
                    break;
                }
                ++idx;
            }
        }

        while (idx < end) {
            if (!condition[idx]) {
                OP(svState, vector, idx);
            }
            ++idx;
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddConstConditionalStringView(AggregateState* state, BaseVector* vector,
                                                         const int32_t rowOffset, const int32_t rowCount,
                                                         const NullsHelper& condition)
{
    if (rowCount > 0) {
        auto* constVector = reinterpret_cast<ConstVector<StringView>*>(vector);
        auto* svState = VarcharState::CastState(state);
        int32_t idx = rowOffset;
        const auto end = rowOffset + rowCount;

        int32_t index = 0;
        if (svState->realValue == 0) {
            while (idx < end) {
                if (!condition[index]) {
                    const StringView& strView = constVector->GetConstValueRef();
                    svState->realValue = reinterpret_cast<int64_t>(strView.data());
                    svState->len = strView.size();
                    svState->needUpdate = true;
                    ++index;
                    ++idx;
                    break;
                }
                ++index;
                ++idx;
            }
        }

        while (idx < end) {
            if (!condition[index]) {
                OP(svState, vector, idx);
            }
            ++index;
            ++idx;
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddUseRowIndexStringView(std::vector<AggregateState*>& rowStates,
                                                    const size_t aggStateOffset, BaseVector* vector,
                                                    const int32_t rowOffset)
{
    const size_t rowCount = rowStates.size();
    if (rowCount > 0) {
        auto* rawVector = reinterpret_cast<Vector<StringView>*>(vector);
        int32_t rowIdx = rowOffset;
        for (size_t i = 0; i < rowCount; ++i) {
            auto* state = VarcharState::CastState(rowStates[i] + aggStateOffset);
            if (state->realValue == 0) {
                const StringView& strView = rawVector->GetValueRef(rowIdx);
                state->realValue = reinterpret_cast<int64_t>(strView.data());
                state->len = strView.size();
                state->needUpdate = true;
            } else {
                OP(state, vector, rowIdx);
            }
            ++rowIdx;
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddDictUseRowIndexStringView(std::vector<AggregateState*>& rowStates,
                                                        const size_t aggStateOffset, const int32_t rowOffset,
                                                        BaseVector* vector)
{
    const size_t rowCount = rowStates.size();
    if (rowCount > 0) {
        auto* dictVector = reinterpret_cast<Vector<DictionaryContainer<StringView>>*>(vector);
        int32_t rowIdx = rowOffset;
        for (size_t i = 0; i < rowCount; ++i) {
            auto* state = VarcharState::CastState(rowStates[i] + aggStateOffset);
            if (state->realValue == 0) {
                const StringView& strView = DictStringViewRef(vector, rowIdx);
                auto* res = strView.data();
                state->len = strView.size();
                state->realValue = reinterpret_cast<int64_t>(res);
                state->needUpdate = true;
            } else {
                OP(state, vector, rowIdx);
            }
            rowIdx++;
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddConditionalUseRowIndexStringView(std::vector<AggregateState*>& rowStates,
                                                               const size_t aggStateOffset, BaseVector* vector,
                                                               const int32_t rowOffset, const NullsHelper& condition)
{
    const size_t rowCount = rowStates.size();
    if (rowCount > 0) {
        auto* rawVector = reinterpret_cast<Vector<StringView>*>(vector);
        int32_t rowIdx = rowOffset;
        for (size_t i = 0; i < rowCount; ++i) {
            if (!condition[i]) {
                auto* state = VarcharState::CastState(rowStates[i] + aggStateOffset);
                if (state->realValue == 0) {
                    const StringView& strView = rawVector->GetValueRef(rowIdx);
                    auto* res = strView.data();
                    state->len = strView.size();
                    state->realValue = reinterpret_cast<int64_t>(res);
                    state->needUpdate = true;
                } else {
                    OP(state, vector, rowIdx);
                }
            }
            ++rowIdx;
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddDictConditionalUseRowIndexStringView(std::vector<AggregateState*>& rowStates,
                                                                   const size_t aggStateOffset, const int32_t rowOffset,
                                                                   BaseVector* vector, const NullsHelper& condition)
{
    const size_t rowCount = rowStates.size();
    if (rowCount > 0) {
        auto rawVector = reinterpret_cast<Vector<DictionaryContainer<StringView>>*>(vector);
        int32_t rowIdx = rowOffset;
        for (size_t i = 0; i < rowCount; ++i) {
            if (!condition[i]) {
                auto* state = VarcharState::CastState(rowStates[i] + aggStateOffset);
                if (state->realValue == 0) {
                    const StringView& strView = DictStringViewRef(vector, rowIdx);
                    state->len = strView.size();
                    state->realValue = reinterpret_cast<int64_t>(strView.data());
                    state->needUpdate = true;
                } else {
                    OP(state, vector, rowIdx);
                }
            }
            rowIdx++;
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddConstUseRowIndexStringView(std::vector<AggregateState*>& rowStates,
                                                         const size_t aggStateOffset, BaseVector* vector,
                                                         const int32_t rowOffset)
{
    const size_t rowCount = rowStates.size();
    if (rowCount > 0) {
        auto* constVector = reinterpret_cast<ConstVector<StringView>*>(vector);
        int32_t rowIdx = rowOffset;
        for (size_t i = 0; i < rowCount; ++i) {
            auto* state = VarcharState::CastState(rowStates[i] + aggStateOffset);
            if (state->realValue == 0) {
                const StringView& strView = constVector->GetConstValueRef();
                state->realValue = reinterpret_cast<int64_t>(strView.data());
                state->len = strView.size();
                state->needUpdate = true;
            } else {
                OP(state, vector, rowIdx);
            }
            ++rowIdx;
        }
    }
}

template <void (*OP)(VarcharState*, BaseVector*, const int32_t)>
VECTORIZE_LOOP inline void AddConstConditionalUseRowIndexStringView(std::vector<AggregateState*>& rowStates,
                                                                    const size_t aggStateOffset, BaseVector* vector,
                                                                    const int32_t rowOffset,
                                                                    const NullsHelper& condition)
{
    const size_t rowCount = rowStates.size();
    if (rowCount > 0) {
        auto* constVector = reinterpret_cast<ConstVector<StringView>*>(vector);
        int32_t rowIdx = rowOffset;
        for (size_t i = 0; i < rowCount; ++i) {
            if (!condition[i]) {
                auto* state = VarcharState::CastState(rowStates[i] + aggStateOffset);
                if (state->realValue == 0) {
                    const StringView& strView = constVector->GetConstValueRef();
                    state->realValue = reinterpret_cast<int64_t>(strView.data());
                    state->len = strView.size();
                    state->needUpdate = true;
                } else {
                    OP(state, vector, rowIdx);
                }
            }
            ++rowIdx;
        }
    }
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
class MinStringViewAggregator : public TypedAggregator {
public:
    ~MinStringViewAggregator() override = default;

    void ExtractValues(const AggregateState* state, std::vector<BaseVector*>& vectors, int32_t rowIndex) override;
    void ExtractValuesBatch(std::vector<AggregateState*>& groupStates, std::vector<BaseVector*>& vectors,
                            int32_t rowOffset, int32_t rowCount) override;

    std::vector<DataTypePtr> GetSpillType() override
    {
        std::vector<DataTypePtr> spillTypes;
        spillTypes.emplace_back(inputTypes.GetType(0));
        return spillTypes;
    }

    size_t GetStateSize() override
    {
        return sizeof(VarcharState);
    }

    void InitState(AggregateState* state) override
    {
        auto* svState = VarcharState::CastState(state + aggStateOffset);
        svState->realValue = 0;
        svState->len = 0;
        svState->needUpdate = false;
    }

    void InitStates(std::vector<AggregateState*>& states) override
    {
        for (auto* state : states) {
            InitState(state);
        }
    }

    void ExtractValuesForSpill(std::vector<AggregateState*>& groupStates, std::vector<BaseVector*>& vectors) override;

    static std::unique_ptr<Aggregator> Create(const DataTypes& inputTypes, const DataTypes& outputTypes,
                                              std::vector<int32_t>& channels, bool rawIn, bool partialOut,
                                              bool isOverflowAsNull)
    {
        if constexpr (IN_ID != OMNI_STRING_VIEW) {
            LogError("Error in min_stringview aggregator: Unsupported input type %s",
                     TypeUtil::TypeToStringLog(IN_ID).c_str());
            return nullptr;
        } else if constexpr (OUT_ID != OMNI_STRING_VIEW) {
            LogError("Error in min_stringview aggregator: Unsupported output type %s",
                     TypeUtil::TypeToStringLog(OUT_ID).c_str());
            return nullptr;
        } else {
            if (!TypedAggregator::CheckTypes("min_stringview", inputTypes, outputTypes, IN_ID, OUT_ID)) {
                return nullptr;
            }

            return std::unique_ptr<MinStringViewAggregator<IN_ID, OUT_ID>>(new MinStringViewAggregator<IN_ID, OUT_ID>(
                inputTypes, outputTypes, channels, rawIn, partialOut, isOverflowAsNull));
        }
    }

    void ProcessGroupUnspill(std::vector<UnspillRowInfo>& unspillRows, int32_t rowCount, int32_t& vectorIndex) override;

    void ProcessAlignAggSchema(VectorBatch* result, BaseVector* originVector,
                               const std::shared_ptr<NullsHelper> nullMap, const bool aggFilter) override;

protected:
    MinStringViewAggregator(const DataTypes& inputTypes, const DataTypes& outputTypes, std::vector<int32_t>& channels,
                            const bool inputRaw, const bool outputPartial, const bool isOverflowAsNull)
        : TypedAggregator(OMNI_AGGREGATION_TYPE_MIN, inputTypes, outputTypes, channels, inputRaw, outputPartial,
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
    ALWAYS_INLINE void SaveState(VarcharState* state);
    ALWAYS_INLINE void SaveState(AggregateState* state);
};
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_MIN_STRINGVIEW_AGGREGATOR_H
