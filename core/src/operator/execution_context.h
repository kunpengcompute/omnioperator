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

#ifndef EXECUTION_CONTEXT_H
#define EXECUTION_CONTEXT_H

#include "memory/simple_arena_allocator.h"

namespace omniruntime {
namespace op {
// execution context during operator
class ExecutionContext {
public:
    explicit ExecutionContext(int64_t minChunkSize = 4096) : arena(minChunkSize) {}

    ~ExecutionContext() = default;

    mem::SimpleArenaAllocator *GetArena() { return &arena; }

    void SetError(std::string &message)
    {
        hasError = true;
        errorMessage = message;
    }

    bool HasError() const { return hasError; }

    std::string GetError() const { return errorMessage; }

    void ResetError() { hasError = false; }

private:
    mem::SimpleArenaAllocator arena;
    bool hasError = false;
    std::string errorMessage;
};
} // namespace op
} // namespace omniruntime
#endif // EXECUTION_CONTEXT_H
