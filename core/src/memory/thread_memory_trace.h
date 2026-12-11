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

#ifndef OMNI_RUNTIME_THREAD_MEMORY_TRACE_H
#define OMNI_RUNTIME_THREAD_MEMORY_TRACE_H

#include <iostream>
#include <unordered_map>

namespace omniruntime {
namespace mem {
/**
 * TLS Object, it is responsible for memory trace per thread.
 *      */
class ThreadMemoryTrace {
public:
    static ThreadMemoryTrace *GetThreadMemoryTrace()
    {
        thread_local ThreadMemoryTrace threadMemoryTrace;
        return &threadMemoryTrace;
    }

    ThreadMemoryTrace();

    ~ThreadMemoryTrace();

    void AddVectorMemory(uintptr_t ptr, int64_t size);

    void RemoveVectorMemory(uintptr_t ptr, int64_t size);

    void AddArenaMemory(uintptr_t ptr, int64_t size);

    void RemoveArenaMemory(uintptr_t ptr, int64_t size);

    std::unordered_map<uintptr_t, int64_t> GetVectorTraced();

    std::unordered_map<uintptr_t, int64_t> GetArenaTraced();

    std::unordered_map<uintptr_t, std::pair<int64_t, std::string>> GetVectorTracedWithLog();

    std::unordered_map<uintptr_t, std::pair<int64_t, std::string>> GetArenaTracedWithLog();

    void ReplaceVectorTracedLog(uintptr_t ptr, const std::string &stack);

    bool HasMemoryLeak();

    void FreeLeakedMemory();

    void Clear();

private:
    // <uintptr, size>, record the size of each vector.
    std::unordered_map<uintptr_t, int64_t> vectorTraced;
    // <uintptr, size>, record the size of each arena.
    std::unordered_map<uintptr_t, int64_t> arenaTraced;

    // <uintptr : pair<size, stackLog>>, record the size and stack of each vector.
    std::unordered_map<uintptr_t, std::pair<int64_t, std::string>> vectorTracedWithLog;
    // <uintptr : pair<size, stackLog>>, record the size and stack of each arena.
    std::unordered_map<uintptr_t, std::pair<int64_t, std::string>> arenaTracedWithLog;
};
} // namespace mem
} // namespace omniruntime
#endif // OMNI_RUNTIME_THREAD_MEMORY_TRACE_H
