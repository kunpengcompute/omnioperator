/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2024-2026. All rights reserved.
 */

#include <algorithm>
#include <limits>
#include "large_string_container.h"
#include "memory/thread_memory_manager.h"

namespace omniruntime::vec {
template<typename RAW_DATA_TYPE>
LargeStringContainer<RAW_DATA_TYPE>::LargeStringContainer(int valueSize, int capacityInBytes) : size(valueSize)
{
    if (valueSize < 0) {
        // throw size exceeded exception
        throw omniruntime::exception::OmniException("STRING_CONTAINER_ERROR", "string container size invalid");
    }
    bufferSupplier = std::make_unique<LargeStringBuffer>(capacityInBytes);
    offsets.resize(static_cast<size_t>(valueSize) + 1);
    // Initialize offsets to zero to ensure correct string position calculations
    std::fill(offsets.begin(), offsets.end(), 0);
}

template<typename RAW_DATA_TYPE>
void LargeStringContainer<RAW_DATA_TYPE>::SetValue(int index, const std::string_view &value)
{
    const auto nextPosition = lastOffsetPosition + 1;
    const auto start = offsets[std::min(static_cast<uint32_t>(index), nextPosition)];
    const auto valueSize = value.size();
    constexpr auto maxOffset = std::numeric_limits<int32_t>::max();
    if (UNLIKELY(start < 0 || valueSize > static_cast<size_t>(maxOffset - start))) {
        throw omniruntime::exception::OmniException("STRING_CONTAINER_ERROR", "String offset exceeds int32_t");
    }
    const auto needCapacityInBytes = start + static_cast<int32_t>(valueSize);
    // A string_view from this container (or one of its slices) may alias the old buffer.
    std::unique_ptr<LargeStringBuffer> previousBuffer;
    char *charBuffer = GetBufferWithSpace(needCapacityInBytes, &previousBuffer);
    FillSlots(index); // rescue offset for null values

    // Avoid memcpy when valueSize is 0: empty string_view.data() may be nullptr, causing SIGSEGV on aarch64
    if (valueSize > 0) {
        memmove(charBuffer + start, value.data(), valueSize);
    }
    offsets[index + 1] = needCapacityInBytes;
    lastOffsetPosition = index;
}

/* *
 * set the element at the index position to null
 * @param index
 *         */
template<typename RAW_DATA_TYPE>
void LargeStringContainer<RAW_DATA_TYPE>::SetNull(int32_t index)
{
    FillSlots(index); // rescue offset for null values
    offsets[index + 1] = offsets[index];
    lastOffsetPosition = index;
}

template<typename RAW_DATA_TYPE>
void LargeStringContainer<RAW_DATA_TYPE>::FillSlots(int index)
{
    for (int i = lastOffsetPosition + 1; i < index; ++i) {
        offsets[i + 1] = offsets[i];
    }
    lastOffsetPosition = index - 1;
}

template<typename RAW_DATA_TYPE>
size_t LargeStringContainer<RAW_DATA_TYPE>::GetCapacityInBytes()
{
    return bufferSupplier->Capacity();
}

template<typename RAW_DATA_TYPE>
int64_t LargeStringContainer<RAW_DATA_TYPE>::GetContainerCapacity()
{
    int64_t containerCapacity = sizeof(LargeStringContainer) + (static_cast<int64_t>(size) + 1) * sizeof(int32_t);
    return containerCapacity;
}

template<typename RAW_DATA_TYPE>
char* LargeStringContainer<RAW_DATA_TYPE>::GetBufferWithSpace(size_t needCapacityInBytes,
    std::unique_ptr<LargeStringBuffer> *previousBuffer)
{
    if (UNLIKELY(needCapacityInBytes > std::numeric_limits<int32_t>::max())) {
        throw omniruntime::exception::OmniException("STRING_CONTAINER_ERROR", "String capacity exceeds int32_t");
    }
    // Check if the last buffer has enough space.
    if (bufferSupplier->Capacity() > 0 && needCapacityInBytes <= bufferSupplier->Capacity()) {
        return bufferSupplier->Data();
    }

    uint64_t initCapacityInBytes = bufferSupplier->Capacity() ? bufferSupplier->Capacity() : INITIAL_STRING_SIZE;
    uint64_t toCapacityInBytes = initCapacityInBytes;
    while (toCapacityInBytes < needCapacityInBytes) {
        toCapacityInBytes = std::min<uint64_t>(toCapacityInBytes * 2, std::numeric_limits<int32_t>::max());
    }

    // expand buffer.
    return ExpandBufferToCapacity(toCapacityInBytes, previousBuffer);
}

template<typename RAW_DATA_TYPE>
char* LargeStringContainer<RAW_DATA_TYPE>::ExpandBufferToCapacity(size_t toCapacityInBytes,
    std::unique_ptr<LargeStringBuffer> *previousBuffer)
{
    if (UNLIKELY(toCapacityInBytes > std::numeric_limits<int32_t>::max())) {
        throw omniruntime::exception::OmniException("STRING_CONTAINER_ERROR", "String capacity exceeds int32_t");
    }
    const auto oldCapacity = bufferSupplier->Capacity();
    if (toCapacityInBytes <= oldCapacity) {
        return bufferSupplier->Data();
    }

    auto newBuffer = std::make_unique<LargeStringBuffer>(toCapacityInBytes);
    if (oldCapacity > 0) {
        memcpy(newBuffer->Data(), bufferSupplier->Data(), oldCapacity);
    }
    if (previousBuffer != nullptr) {
        *previousBuffer = std::move(bufferSupplier);
    }
    bufferSupplier = std::move(newBuffer);
    return bufferSupplier->Data();
}

template<typename RAW_DATA_TYPE>
void LargeStringContainer<RAW_DATA_TYPE>::Expand(int32_t needSize)
{
    if (needSize < 0) {
        throw omniruntime::exception::OmniException("STRING_CONTAINER_ERROR", "string container size invalid");
    }
    const int32_t oldSize = size;
    // Reserve() can grow the container ahead of the vector's logical size. A later
    // Vector::Expand() within that reservation must not shrink offsets: vector::resize
    // would retain the allocation while memory accounting incorrectly reclaimed it.
    if (needSize <= oldSize) {
        return;
    }
    const size_t offsetCount = static_cast<size_t>(needSize) + 1;
    // The ctor reports GetContainerCapacity() by the creation row count while ~Vector
    // reclaims it by the FINAL row count, so the offsets growth bytes must be reported
    // here; otherwise every grow leaves accounted permanently lower by 4*(grown rows).
    const int64_t delta = static_cast<int64_t>(sizeof(int32_t)) *
        (static_cast<int64_t>(needSize) - static_cast<int64_t>(oldSize));
    // Report before allocating so a memory-cap failure leaves the container
    // untouched. Roll the report back if std::vector growth itself fails.
    omniruntime::mem::ThreadMemoryManager::ReportMemory(delta);
    try {
        offsets.resize(offsetCount);
    } catch (...) {
        omniruntime::mem::ThreadMemoryManager::ReclaimMemory(delta);
        throw;
    }
    size = needSize;
}

template<typename RAW_DATA_TYPE>
void LargeStringContainer<RAW_DATA_TYPE>::ResetForReuse(int32_t rowCount)
{
    const auto offsetCount = rowCount < 0 ? size_t{0} : static_cast<size_t>(rowCount) + 1;
    if (offsetCount > offsets.size()) {
        offsets.resize(offsetCount);
    }
    std::fill_n(offsets.begin(), offsetCount, 0);
    lastOffsetPosition = -1;
}

template class LargeStringContainer<std::string_view>;
}