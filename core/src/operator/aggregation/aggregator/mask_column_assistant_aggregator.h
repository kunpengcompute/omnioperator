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

#ifndef OMNI_MASK_COLUMN_ASSISTANT_AGGREGATOR_H
#define OMNI_MASK_COLUMN_ASSISTANT_AGGREGATOR_H

#include "aggregator.h"

namespace omniruntime {
namespace op {
class MaskColAggregator : public Aggregator {
public:
    MaskColAggregator(int32_t maskColumnId, std::unique_ptr<Aggregator> realAggregator)
        : Aggregator(realAggregator->GetType(), realAggregator->GetInputTypes(), realAggregator->GetOutputTypes(),
                     realAggregator->GetInputChannels(), realAggregator->IsInputRaw(),
                     realAggregator->IsOutputPartial(), realAggregator->IsOverflowAsNull()),
          maskColumnId(maskColumnId), realAggregator(std::move(realAggregator))
    {
    }

    ~MaskColAggregator() override = default;

    void SetExecutionContext(ExecutionContext *executionContext) override
    {
        realAggregator->SetExecutionContext(executionContext);
    }

    void SetStatisticalAggregate(bool statisticalAggregate) override
    {
        realAggregator->SetStatisticalAggregate(statisticalAggregate);
    }

    bool IsStatisticalAggregate() const override { return realAggregator->IsStatisticalAggregate(); }

    size_t GetStateSize() override { return realAggregator->GetStateSize(); }

    void ProcessGroup(AggregateState *state, VectorBatch *vectorBatch, int32_t rowIndex) override
    {
        BaseVector *maskVector = vectorBatch->Get(maskColumnId);
        if (maskVector->IsNull(rowIndex)) {
            return;
        }

        if (static_cast<Vector<bool> *>(maskVector)->GetValue(rowIndex)) {
            realAggregator->ProcessGroup(state, vectorBatch, rowIndex);
        }
    }

    void ExtractValuesForSpill(std::vector<AggregateState *> &groupStates, std::vector<BaseVector *> &vectors) override
    {
        realAggregator->ExtractValuesForSpill(groupStates, vectors);
    }

    void ExtractValues(const AggregateState *state, std::vector<BaseVector *> &vectors, int32_t rowIndex) override
    {
        realAggregator->ExtractValues(state, vectors, rowIndex);
    }

    void ExtractValuesBatch(std::vector<AggregateState *> &groupStates, std::vector<BaseVector *> &vectors,
                            int32_t rowOffset, int32_t rowCount) override
    {
        realAggregator->ExtractValuesBatch(groupStates, vectors, rowOffset, rowCount);
    }

    // adaptive partial aggregation
    void AlignAggSchemaWithFilter(VectorBatch *result, VectorBatch *inputVecBatch, const int32_t filterIndex) override
    {
        realAggregator->AlignAggSchemaWithFilter(result, inputVecBatch, filterIndex);
    }

    // adaptive partial aggregation
    void AlignAggSchema(VectorBatch *result, VectorBatch *inputVecBatch) override
    {
        realAggregator->AlignAggSchema(result, inputVecBatch);
    }

    bool IsInputRaw() const override { return realAggregator->IsInputRaw(); }

    bool IsOutputPartial() const override { return realAggregator->IsOutputPartial(); }

    bool IsOverflowAsNull() const { return realAggregator->IsOverflowAsNull(); }

    FunctionType GetType() const override { return realAggregator->GetType(); }

    const DataTypes &GetInputTypes() const override { return realAggregator->GetInputTypes(); }

    const DataTypes &GetOutputTypes() const override { return realAggregator->GetOutputTypes(); }

    const std::vector<int32_t> &GetInputChannels() const { return realAggregator->GetInputChannels(); }

private:
    int32_t maskColumnId;
    std::unique_ptr<Aggregator> realAggregator;
};
} // namespace op
} // namespace omniruntime

#endif // OMNI_MASK_COLUMN_ASSISTANT_AGGREGATOR_H
