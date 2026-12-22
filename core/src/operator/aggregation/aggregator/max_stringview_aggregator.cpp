/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * Description: Max aggregate for StringView
 */

#include "max_stringview_aggregator.h"

#include "min_stringview_aggregator.h"

namespace omniruntime {
namespace op {
template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::ExtractValues(const AggregateState* state,
                                                           std::vector<BaseVector*>& vectors, int32_t rowIndex)
{
    const VarcharState* svState = VarcharState::ConstCastState(state + aggStateOffset);
    auto v = static_cast<Vector<StringView>*>(vectors[0]);
    if (svState->realValue == 0) {
        v->SetNull(rowIndex);
    } else {
        StringView val(reinterpret_cast<char*>(svState->realValue), static_cast<int32_t>(svState->len));
        v->SetValue(rowIndex, val);
    }
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::ExtractValuesBatch(std::vector<AggregateState*>& groupStates,
                                                                std::vector<BaseVector*>& vectors, int32_t rowOffset,
                                                                int32_t rowCount)
{
    auto v = static_cast<Vector<StringView>*>(vectors[0]);
    for (int32_t rowIndex = 0; rowIndex < rowCount; rowIndex++) {
        VarcharState* state = VarcharState::CastState(groupStates[rowIndex] + aggStateOffset);
        if (state->realValue == 0) {
            v->SetNull(rowIndex);
        } else {
            StringView val(reinterpret_cast<char*>(state->realValue), static_cast<int32_t>(state->len));
            v->SetValue(rowIndex, val);
        }
    }
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::ExtractValuesForSpill(std::vector<AggregateState*>& groupStates,
                                                                   std::vector<BaseVector*>& vectors)
{
    auto v = static_cast<Vector<StringView>*>(vectors[0]);
    auto rowCount = static_cast<int32_t>(groupStates.size());
    for (int32_t rowIndex = 0; rowIndex < rowCount; rowIndex++) {
        VarcharState* state = VarcharState::CastState(groupStates[rowIndex] + aggStateOffset);
        if (state->realValue == 0) {
            v->SetNull(rowIndex);
        } else {
            StringView val(reinterpret_cast<char*>(state->realValue), static_cast<int32_t>(state->len));
            v->SetValue(rowIndex, val);
        }
    }
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::ProcessSingleInternal(AggregateState* state, BaseVector* vector,
                                                                   const int32_t rowOffset, const int32_t rowCount,
                                                                   const std::shared_ptr<NullsHelper> nullMap)
{
    VarcharState* svState = VarcharState::CastState(state);
    if (vector->GetEncoding() == vec::OMNI_ENCODING_CONST) {
        if (nullMap == nullptr) {
            AddConstStringView<MaxConstStringViewOp>(state, vector, rowOffset, rowCount);
        } else {
            AddConstConditionalStringView<MaxConstStringViewOp>(state, vector, rowOffset, rowCount, *nullMap);
        }
    } else if (vector->GetEncoding() == vec::OMNI_DICTIONARY) {
        if (nullMap == nullptr) {
            AddDictStringView<MaxDictStringViewOp>(state, vector, rowOffset, rowCount);
        } else {
            AddDictConditionalStringView<MaxDictStringViewOp>(state, vector, rowOffset, rowCount, *nullMap);
        }
    } else {
        if (nullMap == nullptr) {
            AddStringView<MaxStringViewOp>(state, vector, rowOffset, rowCount);
        } else {
            AddConditionalStringView<MaxStringViewOp>(state, vector, rowOffset, rowCount, *nullMap);
        }
    }
    SaveState(svState);
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::ProcessGroupInternal(std::vector<AggregateState*>& rowStates,
                                                                  BaseVector* vector, const int32_t rowOffset,
                                                                  const std::shared_ptr<NullsHelper> nullMap)
{
    if (vector->GetEncoding() == vec::OMNI_ENCODING_CONST) {
        if (nullMap == nullptr) {
            AddConstUseRowIndexStringView<MaxConstStringViewOp>(rowStates, aggStateOffset, vector, rowOffset);
        } else {
            AddConstConditionalUseRowIndexStringView<MaxConstStringViewOp>(rowStates, aggStateOffset, vector, rowOffset,
                                                                           *nullMap);
        }
    } else if (vector->GetEncoding() == vec::OMNI_DICTIONARY) {
        if (nullMap == nullptr) {
            AddDictUseRowIndexStringView<MaxDictStringViewOp>(rowStates, aggStateOffset, rowOffset, vector);
        } else {
            AddDictConditionalUseRowIndexStringView<MaxDictStringViewOp>(rowStates, aggStateOffset, rowOffset, vector,
                                                                         *nullMap);
        }
    } else {
        if (nullMap == nullptr) {
            AddUseRowIndexStringView<MaxStringViewOp>(rowStates, aggStateOffset, vector, rowOffset);
        } else {
            AddConditionalUseRowIndexStringView<MaxStringViewOp>(rowStates, aggStateOffset, vector, rowOffset,
                                                                 *nullMap);
        }
    }

    for (AggregateState* states : rowStates) {
        SaveState(states + aggStateOffset);
    }
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::ProcessGroupUnspill(std::vector<UnspillRowInfo>& unspillRows,
                                                                 int32_t rowCount, int32_t& vectorIndex)
{
    auto firstVecIdx = vectorIndex++;
    for (int32_t rowIdx = 0; rowIdx < rowCount; rowIdx++) {
        auto& row = unspillRows[rowIdx];
        auto batch = row.batch;
        auto index = row.rowIdx;
        auto svVec = reinterpret_cast<Vector<StringView>*>(batch->Get(firstVecIdx));
        if (!svVec->IsNull(index)) {
            VarcharState* svState = VarcharState::CastState(row.state + aggStateOffset);
            if (svState->realValue == 0) {
                const StringView& strView = svVec->GetValueRef(index);
                auto* res = strView.data();
                svState->len = static_cast<int32_t>(strView.size());
                svState->needUpdate = true;
                svState->realValue = reinterpret_cast<int64_t>(res);
                SaveState(svState);
            } else {
                MaxStringViewOp(svState, svVec, index);
            }
        }
    }
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::ProcessAlignAggSchema(VectorBatch* result, BaseVector* originVector,
                                                                   const std::shared_ptr<NullsHelper> nullMap,
                                                                   const bool aggFilter)
{
    // note: IN_ID and OUT_ID are always OMNI_STRING_VIEW for this aggregator (enforced in Create()).
    if (!aggFilter) {
        int rowCount = originVector->GetSize();
        auto* maxVector = VectorHelper::SliceVector(originVector, 0, rowCount);
        result->Append(maxVector);
        return;
    }

    // handle agg filter, nullMap != nullptr
    if (originVector->GetEncoding() == OMNI_DICTIONARY) {
        ProcessAlignAggSchemaInternal<Vector<DictionaryContainer<StringView>>>(result, originVector, nullMap);
    } else if (originVector->GetEncoding() == OMNI_ENCODING_CONST) {
        // A constant input holds one value for every row; it is not laid out as a flat Vector<StringView>.
        int rowCount = originVector->GetSize();
        auto* maxVector = reinterpret_cast<Vector<StringView>*>(VectorHelper::CreateFlatVector(OUT_ID, rowCount));
        const bool constIsNull = originVector->HasNull() && originVector->IsNull(0);
        const StringView& val = reinterpret_cast<ConstVector<StringView>*>(originVector)->GetConstValueRef();
        for (int index = 0; index < rowCount; ++index) {
            if (constIsNull || (*nullMap)[index]) {
                maxVector->SetNull(index);
            } else {
                maxVector->SetValue(index, val);
            }
        }
        result->Append(maxVector);
    } else {
        ProcessAlignAggSchemaInternal<Vector<StringView>>(result, originVector, nullMap);
    }
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
template <typename T>
void MaxStringViewAggregator<IN_ID, OUT_ID>::ProcessAlignAggSchemaInternal(VectorBatch* result,
                                                                           BaseVector* originVector,
                                                                           const std::shared_ptr<NullsHelper> nullMap)
{
    int rowCount = originVector->GetSize();
    auto maxVector = reinterpret_cast<Vector<StringView>*>(VectorHelper::CreateFlatVector(OUT_ID, rowCount));
    auto vector = reinterpret_cast<T*>(originVector);
    for (int index = 0; index < rowCount; ++index) {
        if ((*nullMap)[index]) {
            maxVector->SetNull(index);
        } else {
            StringView val = vector->GetValue(index);
            maxVector->SetValue(index, val);
        }
    }
    result->Append(maxVector);
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::SaveState(VarcharState* state)
{
    if (not state->needUpdate) {
        return;
    }

    int32_t len = state->len;
    uint8_t* ptr = reinterpret_cast<uint8_t*>(arenaAllocator->Allocate(len));
    std::copy(reinterpret_cast<uint8_t*>(state->realValue), reinterpret_cast<uint8_t*>(state->realValue) + len, ptr);
    state->realValue = reinterpret_cast<int64_t>(ptr);
    // reset update state
    state->needUpdate = false;
}

template <DataTypeId IN_ID, DataTypeId OUT_ID>
void MaxStringViewAggregator<IN_ID, OUT_ID>::SaveState(AggregateState* state)
{
    SaveState(VarcharState::CastState(state));
}

// Explicit template instantiation
template class MaxStringViewAggregator<OMNI_STRING_VIEW, OMNI_STRING_VIEW>;
} // namespace op
} // namespace omniruntime
