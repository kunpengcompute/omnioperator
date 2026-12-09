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

#ifndef SIMPLE_ARENA_ALLOCATOR_H
#define SIMPLE_ARENA_ALLOCATOR_H

#include <vector>
#include "chunk.h"

namespace omniruntime {
namespace mem {
// this allocator is not thread-safe, and mainly applies for temporary memory usage for operators,
// such as when dealing with types such as varchar/decimal and so on.
class SimpleArenaAllocator {
public:
    explicit SimpleArenaAllocator(int64_t minChunkSize = 4096, Allocator *allocator = Allocator::GetAllocator(),
                                  uint32_t growthFactor = 2, int64_t linearGrowthThreshold = 512 * 1024)
        : minChunkSize(minChunkSize), totalBytes(0), usedBytes(0), availBytes(0), availBuf(nullptr),
          continuousUsedMemoryBytes(0), allocator(allocator), growthFactor(growthFactor),
          linearGrowthThreshold(linearGrowthThreshold)
    {
    }

    ~SimpleArenaAllocator() { ReleaseChunks(false /* retainFirst */); }

    void SetMinChunkSize(uint64_t chunkSize)
    {
        if (chunkSize > minChunkSize) {
            uint32_t bits = 63 - __builtin_clzll(chunkSize);
            uint64_t lower = 1ULL << bits;
            if (lower == chunkSize) {
                minChunkSize = chunkSize;
            } else {
                minChunkSize = 2 * lower;
            }
        }
    }

    uint64_t GetNextSize(uint64_t sizeInBytes)
    {
        if (chunks.empty()) {
            return std::max(sizeInBytes, minChunkSize);
        }
        auto lastChunkSize = chunks.back()->GetSizeInBytes();
        if (lastChunkSize < linearGrowthThreshold) {
            return std::max(sizeInBytes, lastChunkSize * growthFactor);
        } else {
            return ((sizeInBytes + linearGrowthThreshold - 1) / linearGrowthThreshold) * linearGrowthThreshold;
        }
    }

    uint8_t *Allocate(int64_t sizeInBytes)
    {
        if (sizeInBytes == 0) {
            // a non-null pointer is returned if allocated size is 0.
            static int64_t zeroAddress[1];
            return reinterpret_cast<uint8_t *>(&zeroAddress);
        }
        if (availBytes < sizeInBytes) {
            AllocateChunk(GetNextSize(static_cast<uint64_t>(sizeInBytes)));
        }
        continuousUsedMemoryBytes = sizeInBytes;
        uint8_t *ret = availBuf;
        availBuf += sizeInBytes;
        availBytes -= sizeInBytes;
        usedBytes += sizeInBytes;
        continuousUsed = false;
        return ret;
    }

    uint8_t *GetAvailBuf() { return availBuf; }

    uint64_t GetAvailBytes() { return availBytes; }

    uint64_t GetContinuousUsedMemoryBytes() { return continuousUsedMemoryBytes; }

    uint64_t GetMinChunkSize() { return minChunkSize; }

    uint8_t *AllocateContinue(int64_t sizeInBytes, const uint8_t *&start)
    {
        continuousUsed = true;
        // null means a new begin of allocate
        if (start == nullptr) {
            uint8_t *ret = (Allocate(sizeInBytes));
            start = (ret);
            return ret;
        }

        uint8_t *ret = AllocateContinueNotNull(sizeInBytes, start);
        usedBytes += sizeInBytes;
        return ret;
    }

    void Reset()
    {
        if (chunks.empty()) {
            // if there are no chunks, nothing to do.
            return;
        }

        // Release all but the first chunk.
        if (chunks.size() > 1) {
            ReleaseChunks(true);
            chunks.erase(chunks.cbegin() + 1, chunks.cend());
        }

        auto chunk = chunks[0];
        availBuf = reinterpret_cast<uint8_t *>(chunk->GetAddress());
        availBytes = totalBytes = chunk->GetSizeInBytes();
        continuousUsedMemoryBytes = 0;
        usedBytes = 0;
    }

    ALWAYS_INLINE void RollBackContinualMem()
    {
        if (continuousUsed) {
            availBuf -= continuousUsedMemoryBytes;
            availBytes += continuousUsedMemoryBytes;
            usedBytes -= continuousUsedMemoryBytes;
        }
    }

    ALWAYS_INLINE uint64_t TotalBytes() { return totalBytes; }

    ALWAYS_INLINE uint64_t UsedBytes() { return usedBytes; }

    ALWAYS_INLINE uint64_t AvailBytes() { return availBytes; }

    ALWAYS_INLINE Allocator *GetAllocator() { return this->allocator; }

private:
    void AllocateChunk(int64_t sizeInBytes)
    {
        Chunk *chunk = Chunk::NewChunk(allocator, sizeInBytes);

        chunks.emplace_back(chunk);
        availBuf = reinterpret_cast<uint8_t *>(chunk->GetAddress());
        availBytes = sizeInBytes; // left-over bytes in the previous chunk cannot be used anymore.
        totalBytes += sizeInBytes;
    }

    void ReleaseChunks(bool retainFirst)
    {
        for (auto &chunk : chunks) {
            if (retainFirst) {
                // skip freeing first chunk.
                retainFirst = false;
                continue;
            }
            delete chunk;
        }
        continuousUsedMemoryBytes = 0;
    }

    uint8_t *AllocateContinueNotNull(int64_t sizeInBytes, const uint8_t *&start)
    {
        auto *p = const_cast<uint8_t *>(start);
        uint8_t *ret = p;
        if (sizeInBytes == 0) {
            return ret;
        }
        auto newSpace = continuousUsedMemoryBytes + static_cast<uint64_t>(sizeInBytes);
        if (availBytes < sizeInBytes) {
            AllocateChunk(GetNextSize(static_cast<uint64_t>(newSpace)));
            std::copy(start, start + continuousUsedMemoryBytes, availBuf);
            start = availBuf;
            availBuf += continuousUsedMemoryBytes;
            availBytes -= continuousUsedMemoryBytes;
        }
        ret = availBuf;
        availBuf += sizeInBytes;
        continuousUsedMemoryBytes += sizeInBytes;
        availBytes -= sizeInBytes;
        return ret;
    }

    uint64_t minChunkSize;
    uint64_t totalBytes;
    uint64_t usedBytes;
    uint64_t availBytes;
    uint8_t *availBuf;
    // Record the size of the memory used continuously.
    uint64_t continuousUsedMemoryBytes;
    uint32_t continuousUsed = false;
    std::vector<Chunk *> chunks;
    Allocator *allocator;
    uint32_t growthFactor;
    uint64_t linearGrowthThreshold;
};
} // namespace mem
} // namespace omniruntime
#endif // SIMPLE_ARENA_ALLOCATOR_H
