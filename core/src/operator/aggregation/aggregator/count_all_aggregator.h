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
 * Description: Count aggregate
 */

#ifndef OMNI_RUNTIME_COUNT_ALL_AGGREGATOR_H
#define OMNI_RUNTIME_COUNT_ALL_AGGREGATOR_H

#include "count_column_aggregator.h"

namespace omniruntime {
namespace op {
template <DataTypeId IN_ID, DataTypeId OUT_ID> class CountAllAggregator : public CountColumnAggregator<IN_ID, OUT_ID> {
public:
    ~CountAllAggregator() override = default;

    static std::unique_ptr<Aggregator> Create(const DataTypes &inputTypes, const DataTypes &outputTypes,
                                              std::vector<int32_t> &channels, bool inRaw, bool outPartial,
                                              bool isOverflowAsNull)
    {
        if constexpr (OUT_ID != OMNI_LONG) {
            LogError("Error in count all aggregator: Expecting long output type. Got %s",
                     TypeUtil::TypeToStringLog(OUT_ID).c_str());
            return nullptr;
        }
        // OUT_ID == OMNI_LONG
        if (!inRaw && IN_ID != OMNI_LONG) {
            LogError("Error in count all aggregator: Expecting long intput type " // codespell:ignore intput
                     "for partial input. Got %s",
                     TypeUtil::TypeToStringLog(IN_ID).c_str());
            return nullptr;
        } else {
            if (!TypedAggregator::CheckTypes("count all", inputTypes, outputTypes, IN_ID, OUT_ID)) {
                return nullptr;
            }
            return std::unique_ptr<CountAllAggregator<IN_ID, OUT_ID>>(
                new CountAllAggregator<IN_ID, OUT_ID>(outputTypes, channels, inRaw, outPartial, isOverflowAsNull));
        }
    }

    void ProcessAlignAggSchema(VectorBatch *result, BaseVector *originVector,
                               const std::shared_ptr<NullsHelper> nullMap, const bool aggFilter) override
    {
        int rowCount = result->GetRowCount();
        auto countVector = reinterpret_cast<Vector<int64_t> *>(VectorHelper::CreateFlatVector(OMNI_LONG, rowCount));
        int64_t *valueAddr = reinterpret_cast<int64_t *>(GetValuesFromVector<OMNI_LONG>(countVector));
        // each element is initialized to 1.
        std::fill_n(valueAddr, rowCount, 1);
        result->Append(countVector);
    }

protected:
    CountAllAggregator(const DataTypes &outputTypes, std::vector<int32_t> &channels, const bool inputRaw,
                       const bool outputPartial, const bool isOverflowAsNull)
        : CountColumnAggregator<IN_ID, OUT_ID>(OMNI_AGGREGATION_TYPE_COUNT_ALL, outputTypes, channels, inputRaw,
                                               outputPartial, isOverflowAsNull)
    {
    }

    virtual ALWAYS_INLINE BaseVector *GetVector(VectorBatch *vectorBatch, const int32_t rowOffset,
                                                const int32_t rowCount, std::shared_ptr<NullsHelper> *nullMap,
                                                const size_t channelIdx) override
    {
        if (CountColumnAggregator<IN_ID, OUT_ID>::inputRaw) {
            *nullMap = nullptr;
            return nullptr;
        } else {
            return TypedAggregator::GetVector(vectorBatch, rowOffset, rowCount, nullMap, channelIdx);
        }
    }
};
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_COUNT_ALL_AGGREGATOR_H
