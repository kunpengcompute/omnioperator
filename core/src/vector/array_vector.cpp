/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: arrayVector  implementation
 */

#include "array_vector.h"
#include <limits>
#include <numeric>
#include "vector_helper.h"
#include "util/debug.h"

namespace omniruntime::vec {

BaseVector* ArrayVector::GetValue(int index)
{
    if (UNLIKELY(index < 0 || index >= size)) {
        std::string message("slice vector out of range(needed size:%d, real size:%d).", index,
            size);
        throw OmniException("OPERATOR_RUNTIME_ERROR", message);
    }

    int64_t startOffset = GetOffset(index);
    int64_t arraySize = GetSize(index);

    return GetElementVector()->Slice(startOffset, arraySize, false);
}

void ArrayVector::Append(BaseVector *other, int positionOffset, int length)
{
    auto *otherArrayVector = static_cast<ArrayVector *>(other);

    if (length <= 0) {
        return;
    }
    if (positionOffset < 0) {
        std::string message = "Invalid append position";
        throw OmniException("ARRAYVECTOR_APPEND_ERROR", message);
    }

    int32_t newSize = positionOffset + length;
    Expand(newSize);

    /*
     * Bulk fast path: when the elements of source rows [0, length) form one contiguous block
     * starting at element 0, copy them with a single AppendVector instead of per-row
     * GetValue/SetValue element slices. The block is contiguous exactly when every null row has
     * size 0 (the invariant maintained by SetNull/SetSize), which is equivalent to
     * sumNonNull == GetOffset(length) given GetOffset(0) == 0 (fresh vectors and top-level
     * Slices are zero-filled and never write offsets[0]). Any other shape falls back to the
     * original per-row loop below, so behavior only changes on provably equivalent inputs.
     */
    bool canBulk = length <= otherArrayVector->GetSize() && otherArrayVector->GetOffset(0) == 0;
    int64_t sumNonNull = 0;
    if (canBulk) {
        for (int i = 0; i < length; i++) {
            if (!otherArrayVector->IsNull(i)) {
                sumNonNull += otherArrayVector->GetSize(i);
            }
        }
        canBulk = sumNonNull == otherArrayVector->GetOffset(length);
    }
    if (canBulk) {
        for (int i = 0; i < length; i++) {
            int newIndex = positionOffset + i;
            if (otherArrayVector->IsNull(i)) {
                SetNull(newIndex);
            } else {
                SetSize(newIndex, static_cast<int32_t>(otherArrayVector->GetSize(i)));
            }
        }
        if (sumNonNull > 0) {
            if (elements.get() == nullptr) {
                std::string message("elementVector of ArrayVector is nullptr, please SetElementVector first.");
                throw OmniException("OPERATOR_RUNTIME_ERROR", message);
            }
            int64_t dstElemBase = GetOffset(positionOffset);
            elements->Expand(static_cast<int32_t>(dstElemBase + sumNonNull));
            VectorHelper::AppendVector(elements.get(), static_cast<int32_t>(dstElemBase),
                otherArrayVector->GetElementVector().get(), static_cast<int32_t>(sumNonNull));
        }
        return;
    }

    int newIndex = positionOffset;
    for (int i = 0; i < length; i++) {
        if (otherArrayVector->IsNull(i)) {
            SetNull(newIndex);
        } else {
            auto tmp = otherArrayVector->GetValue(i);
            SetValue(newIndex, tmp);
            delete tmp;
        }
        newIndex++;
    }
}

/**
 * Array<String> => String
 * @param index
 * @param separator separator is not nullptr
 * @return
 */
std::string ArrayVector::GetValueToString(int index, const std::string_view &separator) const {
    auto vector = static_cast<Vector<LargeStringContainer<std::string_view>> *>(elements.get());
    std::string result = "";
    bool first = false;
    for (int32_t i = offsets[index]; i < offsets[index + 1]; ++i) {
        if (first) {
            if (!vector->IsNull(i)) {
                result += separator;
                result += vector->GetValue(i);
            }
        } else {
            if (!vector->IsNull(i)) {
                result = vector->GetValue(i);
                first = true;
            }
        }
    }
    return result;
}

void ArrayVector::SetValue(int index, BaseVector *value)
{
    if (value == nullptr) {
        SetNull(index);
        return;
    }

    int valueSize = value->GetSize();
    if (valueSize > 0) {
        int elementVectorSize = GetOffset(index);
        if (elements.get() == nullptr) {
            std::string message("elementVector of ArrayVector is nullptr, please SetElementVector first.");
            throw OmniException("OPERATOR_RUNTIME_ERROR", message);
        }
        elements->Expand(elementVectorSize + valueSize);
        VectorHelper::AppendVector(elements.get(), elementVectorSize, value, valueSize);
    }
    SetSize(index, valueSize);
}

std::shared_ptr<BaseVector> ArrayVector::GetArrayAt(int64_t index, bool copy)
{
    if (UNLIKELY(index < 0 || index >= size)) {
        std::string message("index out of range(needed size:%d, real size:%d).", index,
            size);
        throw OmniException("OPERATOR_RUNTIME_ERROR", message);
    }

    if (IsNull(index)) {
        return nullptr;
    }

    int64_t startOffset = GetOffset(index);
    int64_t arraySize = GetSize(index);

    return std::shared_ptr<BaseVector>(GetElementVector()->Slice(startOffset, arraySize, false));
}

ArrayVector *ArrayVector::Slice(int positionOffset, int length, bool isCopy)
{
    if (UNLIKELY(positionOffset + length > size)) {
        std::string message("slice vector out of range(needed size:%d, real size:%d).", positionOffset + length,
            size);
        throw OmniException("OPERATOR_RUNTIME_ERROR", message);
    }
    auto sliced = std::make_unique<ArrayVector>(length);
    sliced->isSliced = true;
    int32_t startOffset = GetOffset(positionOffset);
    for (int i = 0; i < length; ++i) {
        sliced->SetOffset(i + 1, GetOffset(positionOffset + 1 + i) - startOffset);
    }
    for (int i = 0; i < length; ++i) {
        if (IsNull(positionOffset + i)) {
            sliced->SetNull(i);
        }
    }
    sliced->SetElementVector(std::shared_ptr<BaseVector>(GetElementVector()->Slice(startOffset, sliced->GetOffset(length), isCopy)));
    return sliced.release();
}

/* *
 * Copies the values of the vector at the indicated positions
 * @param positions
 * @param offset
 * @param length
 */
ArrayVector *ArrayVector::CopyPositions(const int *positions, int positionOffset, int length)
{
    if (UNLIKELY((positions == nullptr) || (length < 0))) {
        LogError("ArrayVector::CopyPositions invalid input: positions=%p positionOffset=%d length=%d vectorSize=%d",
            static_cast<const void *>(positions), positionOffset, length, static_cast<int>(GetSize()));
        std::string message = "ArrayVector positions is null or the input length is incorrect: " + std::to_string(length) + ".";
        throw OmniException("OPERATOR_RUNTIME_ERROR", message);
    }
    auto newArrayVector = std::make_unique<ArrayVector>(length);
    auto startPositions = positions + positionOffset;

    for (int32_t i = 0; i < length; i++) {
        int position = startPositions[i];
        // position == -1 means that this position in newArrayVector should be set to NULL.
        if (UNLIKELY(position == -1)) {
            newArrayVector->SetNull(i);
            continue;
        }
        if (UNLIKELY(IsNull(position))) {
            newArrayVector->SetNull(i);
            continue;
        }
        int elementIndex = this->GetOffset(position);
        int elementSize = this->GetSize(position);
        if (UNLIKELY(elementIndex < 0 || elementSize < 0)) {
            // Corrupt offsets would propagate a negative length into the child CopyPositions
            // and surface as a confusing error far from the corrupted row; fail fast here.
            LogError("ArrayVector::CopyPositions corrupt offsets at position=%d: startOffset=%d endOffset=%d "
                "rowIdxInBatch=%d positionOffset=%d length=%d vectorSize=%d",
                position, elementIndex, elementIndex + elementSize, i, positionOffset, length,
                static_cast<int>(GetSize()));
            std::string message = "ArrayVector CopyPositions source offsets are corrupt at position: "
                + std::to_string(position) + ", startOffset=" + std::to_string(elementIndex)
                + ", size=" + std::to_string(elementSize) + ".";
            throw OmniException("OPERATOR_RUNTIME_ERROR", message);
        }
        newArrayVector->SetSize(i, elementSize);
    }

    auto elementVector = this->GetElementVector();
    const auto *targetOffsets = newArrayVector->GetOffsets();
    const auto elementLength = targetOffsets[length];
    if (UNLIKELY(elementLength > std::numeric_limits<int32_t>::max())) {
        OMNI_THROW("OPERATOR_RUNTIME_ERROR", "Array CopyPositions result exceeds int32_t element count");
    }
    if (UNLIKELY(elementLength == 0)) {
        // need create concreate vector, not BaseVector
        auto elementDataType = VectorHelper::GetDataType(elementVector.get());
        newArrayVector->SetElementVectorFromRaw(VectorHelper::CreateComplexVector(elementDataType.get(), elementLength));
    } else {
        auto elementPositions = std::unique_ptr<int[]>(new int[elementLength]);
        for (int32_t row = 0; row < length; ++row) {
            const auto begin = targetOffsets[row];
            const auto end = targetOffsets[row + 1];
            if (begin != end) {
                std::iota(elementPositions.get() + begin, elementPositions.get() + end,
                    static_cast<int>(GetOffset(startPositions[row])));
            }
        }
        auto newElementVector = elementVector->CopyPositions(elementPositions.get(), 0, elementLength);
        newArrayVector->SetElementVectorFromRaw(newElementVector);
    }

    return newArrayVector.release();
}

void ArrayVector::Expand(int32_t needCapacity)
{
    CheckRequestedCapacity(needCapacity);
    if (needCapacity <= size) {
        return;
    }

    if (needCapacity <= capacity) {
        size = needCapacity;
        return;
    }

    const int32_t newCapacity = ExpandedCapacity(capacity, needCapacity);
    auto newOffsetsBuffer = std::make_shared<AlignedBuffer<int64_t>>(static_cast<size_t>(newCapacity) + 1, true);
    if (offsetsBuffer != nullptr) {
        const auto oldOffsetBytes = (static_cast<size_t>(size) + 1) * sizeof(int64_t);
        memcpy(newOffsetsBuffer->GetBuffer(), offsetsBuffer->GetBuffer(), oldOffsetBytes);
    }

    auto newNullsBuffer = std::make_shared<NullsBuffer>(newCapacity);
    if (nullsBuffer != nullptr) {
        newNullsBuffer->SetNulls(0, nullsBuffer.get(), size);
    }

    offsetsBuffer = std::move(newOffsetsBuffer);
    offsets = offsetsBuffer->GetBuffer();
    nullsBuffer = std::move(newNullsBuffer);
    capacity = newCapacity;
    size = needCapacity;
}

}
