// Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
// Description: collect_list for complex types (ARRAY, MAP, ROW); spill and ProcessAlignAggSchema.

#include "collect_list_complex_aggregator.h"
#include "vector/vector_copy.h"
#include "operator/util/function_type.h"
#include "type/data_type.h"
#include "util/debug.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"

namespace omniruntime {
namespace op {

using namespace omniruntime::vec;
using namespace omniruntime::type;

// For Array<ComplexType> (e.g. Array<Array<int>>), return the leaf element type (e.g. int) for building the inner element vector.
static type::DataType *GetLeafElementTypeFromOutput(const type::DataTypePtr &outputType)
{
    if (outputType == nullptr) {
        return nullptr;
    }
    type::DataTypePtr current = outputType;
    while (current != nullptr && current->GetId() == OMNI_ARRAY) {
        current = current->asArray().ElementType();
    }
    return current != nullptr ? current.get() : nullptr;
}

CollectListComplexAggregator::~CollectListComplexAggregator()
{
    for (int64_t addr : allocatedListAddrs_) {
        ComplexListType *list = reinterpret_cast<ComplexListType *>(addr);
        if (list != nullptr) {
            for (auto &range : *list) values_.Release(range);
            delete list;
        }
    }
    allocatedListAddrs_.clear();

}

std::unique_ptr<Aggregator> CollectListComplexAggregator::Create(const DataTypes &inputTypes,
    const DataTypes &outputTypes, std::vector<int32_t> &channels, bool rawIn, bool partialOut, bool isOverflowAsNull,
    type::DataTypeId targetColTypeId)
{
    type::DataTypePtr outputType = outputTypes.GetSize() >= 1 ? outputTypes.GetType(0) : nullptr;
    if (outputType == nullptr || outputType->GetId() != OMNI_ARRAY) {
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR",
            "CollectListComplexAggregator: output must be Array type");
    }
    type::DataTypePtr targetColDataType = outputType->asArray().ElementType();
    return std::unique_ptr<Aggregator>(new CollectListComplexAggregator(inputTypes, outputTypes, channels,
        rawIn, partialOut, isOverflowAsNull, targetColTypeId, targetColDataType));
}

CollectListComplexAggregator::CollectListComplexAggregator(const DataTypes &inputTypes, const DataTypes &outputTypes,
    const std::vector<int32_t> &channels, bool inputRaw, bool outputPartial, bool isOverflowAsNull,
    type::DataTypeId targetColTypeId, type::DataTypePtr targetColDataType)
    : TypedAggregator(OMNI_AGGREGATION_TYPE_COLLECT_LIST, inputTypes, outputTypes, channels,
        inputRaw, outputPartial, isOverflowAsNull)
    , targetColTypeId_(targetColTypeId)
    , targetColDataType_(std::move(targetColDataType))
    , values_(targetColDataType_)
{
}

void CollectListComplexAggregator::InitState(AggregateState *state)
{
    ComplexListState *listState = ComplexListState::CastState(state + aggStateOffset);
    listState->listAddr = reinterpret_cast<int64_t>(new ComplexListType());
    allocatedListAddrs_.push_back(listState->listAddr);
}

void CollectListComplexAggregator::InitStates(std::vector<AggregateState *> &groupStates)
{
    for (AggregateState *s : groupStates) {
        InitState(s);
    }
}

void CollectListComplexAggregator::DestroyState(AggregateState *state)
{
    ComplexListState *listState = ComplexListState::CastState(state + aggStateOffset);
    int64_t addr = listState->listAddr;
    if (addr == 0) {
        return;
    }
    ComplexListType *list = reinterpret_cast<ComplexListType *>(addr);
    for (auto &range : *list) values_.Release(range);
    delete list;
    listState->listAddr = 0;
    auto it = std::find(allocatedListAddrs_.begin(), allocatedListAddrs_.end(), addr);
    if (it != allocatedListAddrs_.end()) {
        allocatedListAddrs_.erase(it);
    }
}

namespace {
// Coalesce rows across groups before copying. Lists retain only their own ranges;
// the temporary input vectors never escape this appender's explicit Flush().
class ListAppender {
public:
    ListAppender(ComplexValueStore &values, DataTypeId type, size_t expectedRows = ComplexValueStore::kPageRows)
        : values_(values), type_(type)
    {
        const auto capacity = std::min(expectedRows, static_cast<size_t>(ComplexValueStore::kPageRows));
        rows_.reserve(capacity);
        lists_.reserve(capacity);
    }

    void AppendInput(BaseVector *input, int32_t row, ComplexListType *list, bool raw)
    {
        if (list == nullptr || input->IsNull(row)) return;
        if (raw) {
            Append(input, row, list);
            return;
        }
        auto *array = static_cast<ArrayVector *>(input);
        auto *elements = array->GetElementVector().get();
        const int32_t begin = static_cast<int32_t>(array->GetOffset(row));
        const int32_t end = begin + static_cast<int32_t>(array->GetSize(row));
        // Preserve the existing partial-merge rule: a ROW/MAP list beginning
        // with NULL is ignored as a whole, rather than changing semantics here.
        if (type_ != OMNI_ARRAY && begin < end && elements->IsNull(begin)) return;
        for (int32_t position = begin; position < end; ++position) {
            if (type_ == OMNI_ARRAY && elements->IsNull(position)) {
                // Legacy ARRAY merge reads the element offsets even for NULL,
                // then stores those contents as a non-null array (possibly empty).
                Flush();
                auto *arrays = static_cast<ArrayVector *>(elements);
                ArrayVector wrapped(1, std::shared_ptr<BaseVector>(arrays->GetValue(position)));
                wrapped.SetSize(0, static_cast<int32_t>(arrays->GetSize(position)));
                wrapped.SetNotNull(0);
                list->push_back(values_.CopyRow(&wrapped, 0));
            } else if (!elements->IsNull(position)) {
                Append(elements, position, list);
            }
        }
    }

    void Flush()
    {
        if (rows_.empty()) return;
        auto copied = values_.CopyRows(source_, rows_);
        size_t begin = 0;
        while (begin < lists_.size()) {
            size_t end = begin + 1;
            while (end < lists_.size() && lists_[end] == lists_[begin]) ++end;
            lists_[begin]->push_back(values_.Share(copied, static_cast<int32_t>(begin),
                static_cast<int32_t>(end - begin)));
            begin = end;
        }
        values_.Release(copied);
        rows_.clear();
        lists_.clear();
        source_ = nullptr;
    }

private:
    void Append(BaseVector *source, int32_t row, ComplexListType *list)
    {
        if (source_ != nullptr && source_ != source) Flush();
        source_ = source;
        rows_.push_back({0, row});
        lists_.push_back(list);
        if (rows_.size() == ComplexValueStore::kPageRows) Flush();
    }

    ComplexValueStore &values_;
    DataTypeId type_;
    BaseVector *source_ = nullptr;
    std::vector<copy::RowReference> rows_;
    std::vector<ComplexListType *> lists_;
};

ComplexListType *GetList(AggregateState *state)
{
    return reinterpret_cast<ComplexListType *>(ComplexListState::CastState(state)->listAddr);
}
} // namespace

void CollectListComplexAggregator::ProcessSingleInternal(AggregateState *state, BaseVector *vector,
    int32_t rowOffset, int32_t rowCount, const std::shared_ptr<NullsHelper> nullMap)
{
    if (vector == nullptr || rowCount <= 0) return;
    ListAppender appender(values_, targetColTypeId_, rowCount);
    auto *list = GetList(state);
    for (int32_t row = 0; row < rowCount; ++row) {
        if (nullMap == nullptr || !(*nullMap)[row])
            appender.AppendInput(vector, rowOffset + row, list, IsInputRaw());
    }
    appender.Flush();
}

void CollectListComplexAggregator::ProcessGroupInternal(std::vector<AggregateState *> &rowStates,
    BaseVector *vector, int32_t rowOffset, const std::shared_ptr<NullsHelper> nullMap)
{
    if (vector == nullptr || rowStates.empty()) return;
    ListAppender appender(values_, targetColTypeId_, rowStates.size());
    for (size_t row = 0; row < rowStates.size(); ++row) {
        if (nullMap == nullptr || !(*nullMap)[row])
            appender.AppendInput(vector, rowOffset + static_cast<int32_t>(row),
                GetList(rowStates[row] + aggStateOffset), IsInputRaw());
    }
    appender.Flush();
}

void CollectListComplexAggregator::ProcessSortedGroups(const std::vector<SortedGroupRange> &groups,
    VectorBatch *vectorBatch, size_t aggIdx, int32_t filterOffset)
{
    if (filterOffset >= 0) {
        Aggregator::ProcessSortedGroups(groups, vectorBatch, aggIdx, filterOffset);
        return;
    }
    ListAppender appender(values_, targetColTypeId_);
    auto *source = vectorBatch->Get(channels[0]);
    for (const auto &group : groups) {
        auto *list = GetList(group.state + aggStateOffset);
        for (int32_t row = group.rowOffset; row < group.rowOffset + group.rowCount; ++row)
            appender.AppendInput(source, row, list, IsInputRaw());
    }
    appender.Flush();
}

void CollectListComplexAggregator::ExtractValues(const AggregateState *state, std::vector<BaseVector *> &vectors,
    int32_t rowIndex)
{
    auto *output = static_cast<ArrayVector *>(vectors[0]);
    const auto *listState = ComplexListState::ConstCastState(state + aggStateOffset);
    const auto *list = reinterpret_cast<const ComplexListType *>(listState->listAddr);
    if (GetLeafElementTypeFromOutput(GetOutputTypes().GetType(0)) == nullptr) {
        output->SetNull(rowIndex);
        return;
    }
    output->SetNotNull(rowIndex);
    if (list == nullptr || list->empty()) {
        output->SetSize(rowIndex, 0);
        return;
    }

    const int32_t outputOffset = static_cast<int32_t>(output->GetOffset(rowIndex));
    int32_t offset = outputOffset;
    auto *elements = output->GetElementVector().get();
    for (const auto &range : *list) {
        values_.AppendTo(range, elements, offset);
        offset += range.count;
    }
    output->SetSize(rowIndex, offset - outputOffset);
}

void CollectListComplexAggregator::ExtractValuesBatch(std::vector<AggregateState *> &groupStates,
    std::vector<BaseVector *> &vectors, int32_t rowOffset, int32_t rowCount)
{
    for (int32_t rowIndex = 0; rowIndex < rowCount; rowIndex++) {
        ExtractValues(groupStates[rowIndex], vectors, rowOffset + rowIndex);
    }
}

std::vector<DataTypePtr> CollectListComplexAggregator::GetSpillType()
{
    std::vector<DataTypePtr> spillTypes;
    spillTypes.push_back(GetOutputTypes().GetType(0));
    return spillTypes;
}

void CollectListComplexAggregator::ExtractValuesForSpill(std::vector<AggregateState *> &groupStates,
    std::vector<BaseVector *> &vectors)
{
    ExtractValuesBatch(groupStates, vectors, 0, static_cast<int32_t>(groupStates.size()));
}

void CollectListComplexAggregator::ProcessGroupUnspill(std::vector<UnspillRowInfo> &unspillRows,
    int32_t rowCount, int32_t &vectorIndex)
{
    int32_t arrayVecIdx = vectorIndex++;
    ListAppender appender(values_, targetColTypeId_);
    for (int32_t rowIdx = 0; rowIdx < rowCount; rowIdx++) {
        UnspillRowInfo &row = unspillRows[rowIdx];
        if (row.batch == nullptr || arrayVecIdx >= row.batch->GetVectorCount()) continue;
        BaseVector *arrayVec = row.batch->Get(arrayVecIdx);
        if (arrayVec != nullptr)
            appender.AppendInput(arrayVec, row.rowIdx, GetList(row.state + aggStateOffset), false);
    }
    appender.Flush();
}

void CollectListComplexAggregator::ProcessAlignAggSchema(VectorBatch *result, BaseVector *originVector,
    const std::shared_ptr<NullsHelper> nullMap, const bool /* aggFilter */)
{
    const int32_t rowCount = (originVector != nullptr) ? originVector->GetSize() : 0;
    if (rowCount == 0) {
        BaseVector *emptyArr = VectorHelper::CreateComplexVector(GetOutputTypes().GetType(0).get(), 0);
        result->Append(emptyArr);  // batch takes ownership; do not delete
        return;
    }
    if (!IsInputRaw()) {
        BaseVector *sliced = VectorHelper::SliceVector(originVector, 0, rowCount);
        result->Append(sliced);  // batch takes ownership; do not delete
        return;
    }
    type::DataTypePtr outputType = GetOutputTypes().GetType(0);
    ArrayVector *arrayVector = static_cast<ArrayVector *>(
        VectorHelper::CreateComplexVector(outputType.get(), rowCount));
    for (int32_t i = 0; i < rowCount; i++) {
        if ((nullMap != nullptr && (*nullMap)[i]) || originVector->IsNull(i)) {
            arrayVector->SetNull(i);
            arrayVector->SetSize(i, 0);
            continue;
        }
        BaseVector *slice = GetComplexColSlice(originVector, targetColTypeId_, i);
        if (IsComplexSliceNull(slice, targetColTypeId_)) {
            arrayVector->SetNull(i);
            arrayVector->SetSize(i, 0);
        } else {
            BaseVector *owned = CopyComplexSliceToOwned(slice, targetColTypeId_, targetColDataType_.get());
            if (owned != nullptr) {
                // ArrayVector::SetValue expects ArrayVector source for Array<Array<T>>; wrap element slice.
                ArrayVector *wrapped = new ArrayVector(1, std::shared_ptr<BaseVector>(owned));
                wrapped->SetSize(0, static_cast<int32_t>(owned->GetSize()));
                wrapped->SetNotNull(0);
                arrayVector->SetValue(i, wrapped);
                delete wrapped;
            } else {
                arrayVector->SetNull(i);
                arrayVector->SetSize(i, 0);
            }
        }
        if (slice != nullptr) {
            ReleaseComplexSliceCopy(slice, targetColTypeId_);
        }
    }
    result->Append(arrayVector);  // batch takes ownership; do not delete
}

}  // namespace op
}  // namespace omniruntime
