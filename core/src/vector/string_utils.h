/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * OmniOperator is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include <string>
#include <atomic>
#include "util/compiler_util.h"
#include "memory/thread_memory_manager.h"

#ifndef OMNI_RUNTIME_STRING_UTILS_H
#define OMNI_RUNTIME_STRING_UTILS_H
namespace omniruntime::vec {
static constexpr int32_t INITIAL_STRING_SIZE = 1 << 15; // 32K

class LargeStringBuffer {
public:
    LargeStringBuffer(size_t size)
    {
        // Empty strings also need to allocate 1 byte of memory to deal with the null pointer exception.
        capacity = size == 0 ? 1 : size;
        data.reserve(capacity);
        int64_t bufferCapacity = sizeof(LargeStringBuffer) + capacity;
        omniruntime::mem::ThreadMemoryManager::ReportMemory(bufferCapacity);
        omniruntime::mem::MemoryTrace::AddArenaMemory(reinterpret_cast<uintptr_t>(this), bufferCapacity);
    }

    ~LargeStringBuffer()
    {
        int64_t bufferCapacity = sizeof(LargeStringBuffer) + capacity;
        omniruntime::mem::ThreadMemoryManager::ReclaimMemory(bufferCapacity);
        omniruntime::mem::MemoryTrace::SubArenaMemory(reinterpret_cast<uintptr_t>(this), bufferCapacity);
    }

    ALWAYS_INLINE uint64_t Capacity() { return capacity; }

    ALWAYS_INLINE uint64_t Size() { return usedSize; }

    ALWAYS_INLINE void SetSize(uint64_t size) { usedSize = size; }

    ALWAYS_INLINE char *Data() { return data.data(); };

private:
    std::vector<char> data;
    uint64_t usedSize = 0;
    uint64_t capacity = 0;
    std::atomic<int32_t> referenceCount;
};
} // namespace omniruntime::vec

#endif // OMNI_RUNTIME_STRING_UTILS_H
