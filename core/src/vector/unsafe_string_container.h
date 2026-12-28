/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2022-2022. All rights reserved.
 */

#ifndef OMNI_RUNTIME_UNSAFE_STRING_CONTAINER_H
#define OMNI_RUNTIME_UNSAFE_STRING_CONTAINER_H

#include <algorithm>
#include "dictionary_container.h"
#include "large_string_container.h"

namespace omniruntime::vec::unsafe {
/**
 * get raw pointer of values in StringContainer.
 * it is unrecommended to call this class due to high risk of manipulating raw pointer.
 */
class UnsafeStringContainer {
public:
    static ALWAYS_INLINE char* GetValues(LargeStringContainer<std::string_view>* container)
    {
        if (UNLIKELY(container->IsBorrowed())) {
            return const_cast<char*>(container->SharedValues());
        }
        return container->bufferSupplier->Data();
    }

    static ALWAYS_INLINE int32_t* GetOffsets(LargeStringContainer<std::string_view>* container)
    {
        if (UNLIKELY(container->IsBorrowed())) {
            return const_cast<int32_t*>(container->SharedOffsets());
        }
        return container->offsets.data();
    }

    static ALWAYS_INLINE char* ExpandBufferToCapacity(LargeStringContainer<std::string_view>* container,
                                                      size_t toCapacityInBytes)
    {
        return container->ExpandBufferToCapacity(toCapacityInBytes);
    }

    static ALWAYS_INLINE size_t GetCapacityInBytes(LargeStringContainer<std::string_view>* container)
    {
        return container->GetCapacityInBytes();
    }

    // Offsets stay local. A slice still uses the original byte positions,
    // and trailing NULL rows may have untouched offsets.
    static size_t PayloadBytes(const std::shared_ptr<LargeStringContainer<std::string_view>>& strings,
                               mem::OmniTaskMemoryPool* pool, int32_t offset, int32_t count, bool move)
    {
        if (!strings || strings.use_count() != 1 || strings->IsBorrowed() || offset < 0 || count <= 0 ||
            static_cast<uint64_t>(offset) + count >= strings->offsets.size())
            return 0;
        auto& body = strings->bufferSupplier;
        const auto bytes = body->LocalBytes(pool);
        if (!bytes || !move)
            return bytes;
        const auto first = strings->offsets.begin() + offset;
        const auto bounds = std::minmax_element(first, first + count + 1);
        if (*bounds.first < 0 || !LargeStringBuffer::MoveToOrdinaryUb(body, pool, *bounds.first, *bounds.second))
            return 0;
        return bytes;
    }

    // for UT test
    static char* GetBufferWithSpace(LargeStringContainer<std::string_view>* container, size_t needCapacityInBytes)
    {
        return container->GetBufferWithSpace(needCapacityInBytes);
    }

    // for UT test
    static char* GetStringBufferAddr(LargeStringContainer<std::string_view>* container)
    {
        return GetValues(container);
    }
};
} // namespace omniruntime::vec::unsafe

#endif // OMNI_RUNTIME_UNSAFE_STRING_CONTAINER_H
