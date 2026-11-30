/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>

#include "operator/aggregation/non_group_aggregation.h"
#include "vector/vector_helper.h"

namespace omniruntime::op {
using namespace type;
using namespace vec;

TEST(PercentileAggregationTest, PartialFinalMergesWeightedIntervalMicros)
{
    auto interval = std::make_shared<IntervalDayTimeDataType>();
    auto binary = VarBinaryType();
    std::vector<uint32_t> types{OMNI_AGGREGATION_TYPE_PERCENTILE};
    std::vector<uint32_t> masks{static_cast<uint32_t>(-1)};
    DataTypes rawTypes({interval, LongType()});
    DataTypes bufferTypes({binary});
    std::vector<std::vector<uint32_t>> rawChannels{{0, 1}};
    std::vector<std::vector<uint32_t>> bufferChannels{{0}};
    std::vector<DataTypes> partialOutputs{bufferTypes};
    std::vector<DataTypes> finalOutputs{DataTypes({interval})};
    auto partial = std::make_unique<AggregationOperatorFactory>(rawTypes, types,
        rawChannels, masks, partialOutputs,
        std::vector<bool>{true}, std::vector<bool>{true}, false);
    partial->SetPercentileOptions({{0, {interval, {0.5}, false, false}}});
    partial->Init();
    auto final = std::make_unique<AggregationOperatorFactory>(bufferTypes, types,
        bufferChannels, masks, finalOutputs,
        std::vector<bool>{false}, std::vector<bool>{false}, false);
    final->SetPercentileOptions({{0, {interval, {0.5}, false, false}}});
    final->Init();

    auto deleteOperator = [](Operator *op) { Operator::DeleteOperator(op); };
    std::unique_ptr<Operator, decltype(deleteOperator)> finalOp(final->CreateOperator(), deleteOperator);
    for (int64_t value : {1, 3}) {
        std::unique_ptr<Operator, decltype(deleteOperator)> partialOp(partial->CreateOperator(), deleteOperator);
        auto *batch = new VectorBatch(2);
        auto *values = new Vector<int64_t>(2, OMNI_INTERVAL_DAY_TIME);
        auto *weights = new Vector<int64_t>(2);
        values->SetValue(0, value);
        weights->SetValue(0, 2);
        values->SetValue(1, -1000);
        weights->SetNull(1);
        batch->Append(values);
        batch->Append(weights);
        partialOp->AddInput(batch);
        VectorBatch *buffer = nullptr;
        partialOp->GetOutput(&buffer);
        ASSERT_NE(buffer, nullptr);
        finalOp->AddInput(buffer);
    }
    VectorBatch *result = nullptr;
    finalOp->GetOutput(&result);
    ASSERT_NE(result, nullptr);
    EXPECT_EQ(result->Get(0)->GetTypeId(), OMNI_INTERVAL_DAY_TIME);
    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_INTERVAL_DAY_TIME>(result->Get(0), 0), 2);
    VectorHelper::FreeVecBatch(result);
}
} // namespace omniruntime::op
