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

#ifndef OMNI_RUNTIME_ALLOCATOR_H
#define OMNI_RUNTIME_ALLOCATOR_H

#include <jemalloc/jemalloc.h>
#include "memory_pool.h"
#include "thread_memory_manager.h"
#include "memory_trace.h"

namespace omniruntime::mem {
class Allocator {
public:
    static ALWAYS_INLINE Allocator *GetAllocator()
    {
        static Allocator globalAllocator;
        return &globalAllocator;
    }

    ALWAYS_INLINE void *Alloc(int64_t size, bool zeroFill = false)
    {
        // memory usage statistics. If the memory_cap_exceed exception is thrown, the memory is not allocated.
        ThreadMemoryManager::ReportMemory(size);
        uint8_t *data = nullptr;
        pool->Allocate(size, &data, zeroFill);
        MemoryTrace::AddArenaMemory(reinterpret_cast<uintptr_t>(data), size);
        return data;
    }

    ALWAYS_INLINE void Free(void *data, int64_t size)
    {
        // memory usage statistics
        ThreadMemoryManager::ReclaimMemory(size);
        MemoryTrace::SubArenaMemory(reinterpret_cast<uintptr_t>(reinterpret_cast<uint8_t *>(data)), size);
        pool->Release(reinterpret_cast<uint8_t *>(data));
    }

private:
    Allocator() {};
    ~Allocator() {};
    MemoryPool *pool = GetMemoryPool();
};
} // namespace omniruntime::mem

#endif // OMNI_RUNTIME_ALLOCATOR_H
