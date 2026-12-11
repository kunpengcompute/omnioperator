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

/*
 * Description: Hash Aggregation Sort Header
 */

#ifndef OMNI_RUNTIME_GROUP_AGGREATION_SORT_H
#define OMNI_RUNTIME_GROUP_AGGREATION_SORT_H

#include <string>
#include "aggregator/aggregator.h"
#include "type/data_types.h"
#include "type/string_ref.h"

namespace omniruntime::op {
class AggregationSort {
public:
    explicit AggregationSort(std::vector<std::unique_ptr<Aggregator>> &aggregators) : aggregators(aggregators)
    {
        for (auto &aggregator : aggregators) {
            aggVectorCounts.emplace_back(aggregator->GetSpillType().size());
        }
    }

    void ResizeKvVector(size_t size)
    {
        kvVec.resize(size);
        kvString.resize(size);
        groupCount = size;
    }

    void ParseHashMapToVector(const omniruntime::type::StringRef &key, AggregateState *value, size_t groupIndex)
    {
        auto &kv = kvVec[groupIndex];
        kv.keyAddr = const_cast<char *>(key.data);
        kv.keyLen = key.size;
        kv.value = value;
    }

    template <typename T> void ParseHashMapToVector(const T &key, AggregateState *value, size_t groupIndex)
    {
        auto &kv = kvVec[groupIndex];
        kvString[groupIndex] = std::to_string(key);
        kv.keyAddr = const_cast<char *>(kvString[groupIndex].c_str());
        kv.keyLen = kvString[groupIndex].size();
        kv.value = value;
    }

    template <typename T> void ParseNullHashMapToVector(const T &key, AggregateState *value, size_t groupIndex)
    {
        auto &kv = kvVec[groupIndex];
        kvString[groupIndex] = std::to_string(key);
        kv.keyAddr = const_cast<char *>(kvString[groupIndex].c_str());
        kv.keyLen = 0;
        kv.value = value;
    }

    void ClearVector()
    {
        kvVec.clear();
        kvString.clear();
    }

    size_t GetRowCount() { return groupCount; }

    void SortKvVector() { std::sort(kvVec.begin(), kvVec.end(), HashKeyCompare); }

    void SetSpillVectorBatch(vec::VectorBatch *spillVecBatch, uint64_t rowOffset);

private:
    std::vector<std::unique_ptr<Aggregator>> &aggregators;
    std::vector<omniruntime::op::KeyValue> kvVec;
    std::vector<std::string> kvString;
    std::vector<AggregateState *> groupStates;
    size_t groupCount = 0;
    std::vector<int32_t> aggVectorCounts;

    static ALWAYS_INLINE bool HashKeyCompare(const omniruntime::op::KeyValue &a, omniruntime::op::KeyValue &b)
    {
        int ret = memcmp(a.keyAddr, b.keyAddr, std::min(a.keyLen, b.keyLen));
        if (ret == 0) {
            return a.keyLen < b.keyLen;
        } else {
            return ret < 0;
        }
    }
};
} // namespace omniruntime::op

#endif // OMNI_RUNTIME_GROUP_AGGREATION_SORT_H
