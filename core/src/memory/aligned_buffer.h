/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2023-2023. All rights reserved.
 */


#ifndef OMNI_RUNTIME_ALIGNED_BUFFER_H
#define OMNI_RUNTIME_ALIGNED_BUFFER_H
#include <limits>
#include "allocator.h"
#include "util/omni_exception.h"

namespace omniruntime::mem {
template <typename RAW_DATA_TYPE> class AlignedBuffer {
public:
    AlignedBuffer() : buffer(nullptr), capacity(0)
    {
        allocator = Allocator::GetAllocator();
    }

    AlignedBuffer(size_t size, bool zerofill = false) : AlignedBuffer()
    {
        AllocateReuse(size, zerofill);
    }

    ~AlignedBuffer()
    {
        Release();
    }

    ALWAYS_INLINE RAW_DATA_TYPE *AllocateReuse(size_t size, bool zerofill)
    {
        if (UNLIKELY(size > std::numeric_limits<int64_t>::max() / sizeof(RAW_DATA_TYPE))) {
            throw exception::OmniException("OPERATOR_RUNTIME_ERROR", "Aligned buffer size exceeds allocator range");
        }
        const size_t newCapacity = size * sizeof(RAW_DATA_TYPE);
        if (buffer == nullptr || capacity < newCapacity) {
            Release();
            buffer = reinterpret_cast<RAW_DATA_TYPE *>(allocator->Alloc(newCapacity, zerofill));
            capacity = newCapacity;
        } else if (zerofill) {
            memset(buffer, 0, newCapacity);
        }
        return buffer;
    }

    ALWAYS_INLINE RAW_DATA_TYPE *GetBuffer()
    {
        return buffer;
    }

    ALWAYS_INLINE RAW_DATA_TYPE GetValue(int32_t index)
    {
        return buffer[index];
    }

private:
    ALWAYS_INLINE void Release()
    {
        if (buffer != nullptr) {
            allocator->Free(buffer, capacity);
        }
        buffer = nullptr;
        capacity = 0;
    }

    RAW_DATA_TYPE *buffer;
    size_t capacity;
    Allocator *allocator;
};
}


#endif // OMNI_RUNTIME_ALIGNED_BUFFER_H
