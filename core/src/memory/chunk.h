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

#ifndef CHUNK_H
#define CHUNK_H

#include <iostream>
#include <memory>
#include "allocator.h"

namespace omniruntime {
namespace mem {
class Chunk {
public:
    ~Chunk();

    void *GetAddress() const;

    uint64_t GetSizeInBytes();

    static Chunk *NewChunk(Allocator *globalAllocator, uint64_t sizeInByte, bool zeroFill = false)
    {
        void *data = globalAllocator->Alloc(static_cast<int64_t>(sizeInByte));
        if (data != nullptr) {
            return new Chunk(globalAllocator, data, sizeInByte);
        }
        throw OmniException("MEMORY_CHUNK_ERROR", "NewChunk return nullptr error");
    }

protected:
    explicit Chunk(Allocator *allocator, void *address, uint64_t sizeInBytes);

private:
    void *address = nullptr;
    uint64_t sizeInBytes;
    Allocator *allocator = nullptr;
};
} // namespace mem
} // namespace omniruntime
#endif // CHUNK_H
