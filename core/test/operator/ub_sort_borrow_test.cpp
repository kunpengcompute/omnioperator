/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Driver-level cumulative UB borrow stats sampling regression.
 */
#include <gtest/gtest.h>
#include <memory>
#include "compute/driver.h"
#include "operator/operator.h"

namespace omniruntime::test::ubspill {
namespace {
TEST(UbSortBorrowTest, DriverSamplesCumulativeBorrowOnlyOnce)
{
    class SampleOperator final : public op::Operator {
    public:
        SampleOperator() : op::Operator(nullptr) {}
        int32_t AddInput(vec::VectorBatch*) override
        {
            return 0;
        }
        int32_t GetOutput(vec::VectorBatch**) override
        {
            return 0;
        }
    };
    compute::OmniDriver driver;
    auto node = std::make_shared<SampleOperator>();
    node->setUbBorrowEnabled(true);
    driver.operators()->push_back(node);
    node->stats().ubBorrowedBytes = 128;
    node->stats().ubBeforeReclaimBytes = 64;
    for (int poll = 0; poll < 2; ++poll) {
        const auto stats = driver.pipelineStats();
        ASSERT_EQ(stats.operatorStats.size(), 1U);
        EXPECT_EQ(stats.operatorStats.front().ubBorrowedBytes, 128U);
        EXPECT_EQ(stats.operatorStats.front().ubBeforeReclaimBytes, 64U);
    }
    node->stats().ubBorrowedBytes += 32;
    driver.close();
    const auto finalStats = driver.pipelineStats();
    EXPECT_EQ(finalStats.operatorStats.front().ubBorrowedBytes, 160U);
    EXPECT_EQ(finalStats.operatorStats.front().ubBeforeReclaimBytes, 64U);
}
} // namespace
} // namespace omniruntime::test::ubspill
