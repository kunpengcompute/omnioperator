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
 * @Description: nested loop join builder implementations
 */

#ifndef __NEST_LOOP_JOIN_BUILDER_H__
#define __NEST_LOOP_JOIN_BUILDER_H__

#include <memory>

#include "common_join.h"
#include "join_hash_table_variants.h"
#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "plannode/planNode.h"

namespace omniruntime {
namespace op {
class NestedLoopJoinBuildOperatorFactory : public OperatorFactory {
public:
    NestedLoopJoinBuildOperatorFactory(DataTypes buildTypes, int32_t *buildOutputCols, int32_t buildOutputColsCount);

    static NestedLoopJoinBuildOperatorFactory *
    CreateNestedLoopJoinBuildOperatorFactory(std::shared_ptr<const NestedLoopJoinNode> planNode);

    ~NestedLoopJoinBuildOperatorFactory() = default;

    omniruntime::op::Operator *CreateOperator() override;

    VectorBatch *GetBuildVectorBatch();

    DataTypes &GetBuildDataTypes();

    std::vector<int32_t> &GetbuildOutputCols();

private:
    DataTypes buildTypes;
    std::unique_ptr<VectorBatch> vectorBatch;
    std::vector<int32_t> buildOutputCols;
};

class NestedLoopJoinBuildOperator : public Operator {
public:
    NestedLoopJoinBuildOperator(std::unique_ptr<VectorBatch> &vectorBatch, DataTypes &buildTypes);

    ~NestedLoopJoinBuildOperator() = default;

    int32_t AddInput(omniruntime::vec::VectorBatch *vecBatch) override;

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

private:
    std::unique_ptr<VectorBatch> &inputVectorBatch;
    std::vector<VectorBatch *> inputVectorBatches;
    DataTypes &buildTypes;
    int32_t inputRowCnt = 0;
};
} // namespace op
} // namespace omniruntime
#endif
