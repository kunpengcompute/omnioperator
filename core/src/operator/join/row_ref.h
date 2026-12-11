/*
 * Copyright (c) 2023 Huawei Technologies Co., Ltd. All rights reserved.
 * The OmniOperator contributions to this file are licensed under Mulan PSL v2.
 * You can use these contributions according to the terms and conditions of the
 * Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 *
 * @Description: RowRef implementation, borrowed from Doris.
 *
 * This file has been modified for OmniOperator.
 * The following third-party notices and license terms apply to the
 * corresponding third-party portions.
 *
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */

#ifndef __ROWREF_H__
#define __ROWREF_H__

#include "memory/simple_arena_allocator.h"

struct RowRef {
    uint32_t rowIdx = 0;
    uint32_t vecBatchIdx = 0;

    RowRef() = default;
    RowRef(uint32_t rowIdx, uint32_t vecBatchIdx) : rowIdx(rowIdx), vecBatchIdx(vecBatchIdx) {}
};

template <typename RowRefType> struct Batch {
    explicit Batch(Batch<RowRefType> *parent) : next(parent), size(0) {}

    bool IsFull() const { return size == MAX_SIZE; }

    Batch<RowRefType> *Insert(RowRefType &&rowRef, omniruntime::mem::SimpleArenaAllocator &pool)
    {
        if (IsFull()) {
            auto rowBatch = reinterpret_cast<Batch<RowRefType> *>(pool.Allocate(sizeof(Batch<RowRefType>)));
            *rowBatch = Batch<RowRefType>(this);
            rowBatch->Insert(std::move(rowRef), pool);
            return rowBatch;
        }

        rowRefs[size++] = std::move(rowRef);
        return this;
    }

    static constexpr size_t MAX_SIZE = 7;

    Batch<RowRefType> *next = nullptr;
    uint32_t size;
    RowRefType rowRefs[MAX_SIZE];
};

template <typename RowRefListType> class ForwardIterator {
public:
    using RowRefType = typename RowRefListType::RowRefType;
    ForwardIterator() : root(nullptr), isHead(false), rowBatch(nullptr), posInBatch(0) {}

    explicit ForwardIterator(RowRefListType *begin) : root(begin), isHead(true), rowBatch(root->next), posInBatch(0) {}

    RowRefType &operator*()
    {
        if (isHead) {
            return *root;
        }
        return rowBatch->rowRefs[posInBatch];
    }

    RowRefType *operator->() { return &(**this); }

    bool operator==(const ForwardIterator<RowRefListType> &rhs) const
    {
        if (IsOk() != rhs.IsOk()) {
            return false;
        }
        if (isHead && rhs.isHead) {
            return true;
        }
        return rowBatch == rhs.rowBatch && posInBatch == rhs.posInBatch;
    }

    bool operator!=(const ForwardIterator<RowRefListType> &rhs) const { return !(*this == rhs); }

    void operator++()
    {
        if (isHead) {
            isHead = false;
            return;
        }

        if (rowBatch) {
            ++posInBatch;
            if (posInBatch >= rowBatch->size) {
                rowBatch = rowBatch->next;
                posInBatch = 0;
            }
        }
    }

    bool IsOk() const { return isHead || rowBatch; }

    static ForwardIterator<RowRefListType> End() { return ForwardIterator(); }

private:
    RowRefListType *root;
    bool isHead;
    Batch<RowRefType> *rowBatch;
    size_t posInBatch;
};

struct RowRefList : RowRef {
    using RowRefType = RowRef;

    RowRefList() = default;
    RowRefList(uint32_t rowIdx, uint32_t vecBatchIdx) : RowRef(rowIdx, vecBatchIdx) {}

    ForwardIterator<RowRefList> Begin() { return ForwardIterator<RowRefList>(this); }

    static ForwardIterator<RowRefList> End() { return ForwardIterator<RowRefList>::End(); }

    void Insert(RowRef &&rowRef, omniruntime::mem::SimpleArenaAllocator &pool)
    {
        rowCnt++;

        if (!next) {
            next = reinterpret_cast<Batch<RowRefType> *>(pool.Allocate(sizeof(Batch<RowRefType>)));
            *next = Batch<RowRefType>(nullptr);
        }
        next = next->Insert(std::move(rowRef), pool);
    }

    uint32_t GetRowCount() { return rowCnt; }

private:
    friend class ForwardIterator<RowRefList>;

    Batch<RowRefType> *next = nullptr;
    uint32_t rowCnt = 1;
};

struct RowRefWithFlag : public RowRef {
    bool visited;

    RowRefWithFlag() = default;
    RowRefWithFlag(uint32_t rowIdx, uint32_t vecBatchIdx, bool isVisited = false)
        : RowRef(rowIdx, vecBatchIdx), visited(isVisited)
    {
    }
};

struct RowRefListWithFlags : RowRefWithFlag {
    using RowRefType = RowRefWithFlag;

    RowRefListWithFlags() = default;
    RowRefListWithFlags(uint32_t rowIdx, uint32_t vecBatchIdx) : RowRefWithFlag(rowIdx, vecBatchIdx) {}

    ForwardIterator<RowRefListWithFlags> Begin() { return ForwardIterator<RowRefListWithFlags>(this); }

    static ForwardIterator<RowRefListWithFlags> End() { return ForwardIterator<RowRefListWithFlags>::End(); }

    void Insert(RowRefWithFlag &&rowRef, omniruntime::mem::SimpleArenaAllocator &pool)
    {
        rowCnt++;

        if (!next) {
            next = reinterpret_cast<Batch<RowRefType> *>(pool.Allocate(sizeof(Batch<RowRefType>)));
            *next = Batch<RowRefType>(nullptr);
        }
        next = next->Insert(std::move(rowRef), pool);
    }

    uint32_t GetRowCount() { return rowCnt; }

private:
    friend class ForwardIterator<RowRefListWithFlags>;

    Batch<RowRefType> *next = nullptr;
    uint32_t rowCnt = 1;
};

#endif
