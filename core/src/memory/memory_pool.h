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

#ifndef __MEMORY_POOL_H__
#define __MEMORY_POOL_H__
#pragma once

#include <iostream>

namespace omniruntime {
namespace mem {
class MemoryPool {
public:
    virtual void Allocate(int64_t size, uint8_t **buffer, bool zeroFill = false) = 0;

    virtual void Release(uint8_t *buffer) = 0;

    virtual ~MemoryPool() {}

    virtual uint64_t GetPreferredSize(uint64_t size) = 0;

protected:
    MemoryPool() = default;
};

MemoryPool *GetMemoryPool();
} // namespace mem
} // namespace omniruntime
#endif // MEMORY_POOL_H
