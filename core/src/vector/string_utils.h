/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2022-2022. All rights reserved.
 */
#include <atomic>
#include <string>
// Compat shim: standard headers formerly supplied transitively to downstream files via
// the now-removed memory/memory_trace.h umbrella. Kept here to preserve the include
// contract without a sweeping per-file IWYU change. REVERTIBLE.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "memory/allocator.h"
#include "memory/omni_task_memory_pool.h"
#include "memory/ub_policy.h"
#include "util/compiler_util.h"
#ifndef OMNI_RUNTIME_STRING_UTILS_H
#define OMNI_RUNTIME_STRING_UTILS_H
namespace omniruntime::vec {
static constexpr int32_t INITIAL_STRING_SIZE = 1 << 15; // 32K

class LargeStringBuffer {
    struct InlinePayload {};
    LargeStringBuffer(InlinePayload, size_t bytes, mem::OmniTaskMemoryPool* pool) noexcept
        : pool_(pool),
          capacity(bytes),
          inlinePayload_(true)
    {
    }

public:
    LargeStringBuffer(const LargeStringBuffer&) = delete;
    LargeStringBuffer& operator=(const LargeStringBuffer&) = delete;
    LargeStringBuffer(LargeStringBuffer&&) = delete;
    LargeStringBuffer& operator=(LargeStringBuffer&&) = delete;

    struct Deleter {
        void operator()(LargeStringBuffer* buffer) const noexcept
        {
            if (!buffer)
                return;
            if (!buffer->inlinePayload_) {
                delete buffer;
                return;
            }
            const auto bytes = sizeof(LargeStringBuffer) + buffer->capacity;
            mem::Allocator allocator(buffer->pool_);
            buffer->~LargeStringBuffer();
            allocator.Free(buffer, bytes);
        }
    };
    using Owner = std::unique_ptr<LargeStringBuffer, Deleter>;

    // Allocate header and payload together. At a hard Task limit, reserving even
    // a pointer after the original denial could immediately fail a second time.
    static Owner Create(size_t size, mem::OmniTaskMemoryPool* pool)
    {
        if (!mem::UbBorrowAllowed(pool))
            return Owner(new LargeStringBuffer(size, pool));
        const auto bytes = size ? size : 1;
        if (bytes > std::numeric_limits<int64_t>::max() - sizeof(LargeStringBuffer)) {
            throw std::length_error("String buffer capacity exceeds accounting range");
        }
        mem::Allocator allocator(pool);
        void* storage = allocator.Alloc(sizeof(LargeStringBuffer) + bytes);
        return Owner(::new (storage) LargeStringBuffer(InlinePayload{}, bytes, pool));
    }

    // Both ordinary layouts bill header + capacity. Never copy the owner
    // object itself: the legacy layout owns a live std::unique_ptr<char[]>.
    size_t LocalBytes(mem::OmniTaskMemoryPool* pool) const
    {
        return pool && pool_ == pool && !mem::detail::IsOrdinaryAllocation(this) ?
                   sizeof(LargeStringBuffer) + capacity :
                   0;
    }

    static bool MoveToOrdinaryUb(Owner& owner, mem::OmniTaskMemoryPool* pool, size_t start, size_t end)
    {
        if (!owner || start > end || end > owner->capacity)
            return false;
        const auto bytes = owner->LocalBytes(pool);
        if (!bytes)
            return false;
        auto* storage = pool->tryBorrowPayload(bytes);
        if (!storage)
            return false;
        Owner replacement(::new (storage) LargeStringBuffer(InlinePayload{}, owner->capacity, pool));
        replacement->SetSize(owner->Size());
        if (end > start)
            std::memcpy(replacement->Data() + start, owner->Data() + start, end - start);
        owner.swap(replacement);
        return true;
    }

    LargeStringBuffer(size_t size, omniruntime::mem::OmniTaskMemoryPool* pool) : pool_(pool)
    {
        // Empty strings also need to allocate 1 byte of memory to deal with the null pointer exception.
        capacity = size == 0 ? 1 : size;
        if (capacity > std::numeric_limits<int64_t>::max() - sizeof(LargeStringBuffer)) {
            throw std::length_error("String buffer capacity exceeds accounting range");
        }
        // A fixed-size byte arena: callers track the write cursor in usedSize and grow by copying
        // into a new buffer, so the storage never resizes. Data() must be non-null for StringView
        // descriptors, which std::vector::reserve() does not guarantee; resize() did, but it zeroes
        // the whole capacity -- 32KB (INITIAL_STRING_SIZE) for every VARCHAR and StringView vector,
        // mostly on fresh pages. That memset and its page faults cost TPC-DS q24b about 20% CPU.
        // new char[] (no parentheses) allocates without initializing.
        data.reset(new char[capacity]);
        const int64_t bufferCapacity = sizeof(LargeStringBuffer) + capacity;
        if (pool_)
            pool_->AddMemory(bufferCapacity);
    }

    // No-pool bridge: LargeStringContainer (large_string_container.cpp:15, :105) still
    // constructs without a pool. Do not delete until those callers are pool-threaded.
    [[deprecated("no-pool bridge; large_string_container.cpp:15,105 callers still need pool-threading")]]
    explicit LargeStringBuffer(size_t size)
        : pool_(nullptr)
    {
        capacity = size == 0 ? 1 : size;
        // Same uninitialized fixed-size arena as the pool-bound ctor (Data() must be non-null).
        data.reset(new char[capacity]);
    }

    ~LargeStringBuffer()
    {
        if (!inlinePayload_ && pool_ != nullptr) {
            pool_->SubMemory(sizeof(LargeStringBuffer) + capacity);
        }
    }

    ALWAYS_INLINE uint64_t Capacity()
    {
        return capacity;
    }

    ALWAYS_INLINE uint64_t Size()
    {
        return usedSize;
    }

    ALWAYS_INLINE void SetSize(uint64_t size)
    {
        usedSize = size;
    }

    ALWAYS_INLINE char* Data()
    {
        return inlinePayload_ ? reinterpret_cast<char*>(this + 1) : data.get();
    };

    // Pool this buffer is bound to (nullptr for no-pool bridge instances). Lets
    // LargeStringContainer recover the pool on growth WITHOUT storing its own member
    // (keeps LargeStringContainer's layout ABI-stable across .so boundaries).
    ALWAYS_INLINE omniruntime::mem::OmniTaskMemoryPool* GetPool()
    {
        return pool_;
    }

private:
    // Pool-bound memory tracker. Non-owning; set at ctor, never reassigned.
    // nullptr for no-pool bridge instances.
    omniruntime::mem::OmniTaskMemoryPool* pool_;
    std::unique_ptr<char[]> data;
    uint64_t usedSize = 0;
    uint64_t capacity = 0;
    bool inlinePayload_ = false;
};
static_assert(sizeof(LargeStringBuffer::Owner) == sizeof(void*), "String owner must remain a single pointer");
} // namespace omniruntime::vec
#endif // OMNI_RUNTIME_STRING_UTILS_H
