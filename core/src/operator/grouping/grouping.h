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

#pragma once
#include "plannode/planNode.h"
#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "operator/expand/expand.h"
#include "operator/aggregation/non_group_aggregation_expr.h"

namespace omniruntime::op {
class GroupingOperatorFactory final : public OperatorFactory {
public:
    GroupingOperatorFactory(const std::shared_ptr<const GroupingNode> &groupingNode,
                            const config::QueryConfig &queryConfig)
        : groupingNode_(groupingNode), queryConfig_(queryConfig)
    {
    }

    Operator *CreateOperator() override;

    static GroupingOperatorFactory *
    CreateGroupingOperatorFactory(const std::shared_ptr<const GroupingNode> &aggPlanNode,
                                  const config::QueryConfig &queryConfig);

private:
    std::shared_ptr<const GroupingNode> groupingNode_;
    config::QueryConfig queryConfig_;
};

class GroupingOperator final : public Operator {
public:
    GroupingOperator(const std::shared_ptr<const GroupingNode> &groupingNode, config::QueryConfig &queryConfig);

    ~GroupingOperator() override
    {
        for (auto expression : groupByKeys_) {
            delete expression;
        }
        for (auto expressions : aggsKeys_) {
            for (auto expression : expressions) {
                delete expression;
            }
        }
    }

    int32_t AddInput(VectorBatch *vecBatch) override;

    int32_t GetOutput(VectorBatch **resultVecBatch) override;

    OmniStatus Close() override;

    static std::shared_ptr<OperatorFactory>
    CreateOperatorFactory(const std::shared_ptr<const AggregationNode> &aggregationNode,
                          const config::QueryConfig &queryConfig);

    std::shared_ptr<OperatorFactory>
    GroupingOperator::CreateResidualOperatorFactory(const std::shared_ptr<const AggregationNode> &aggregationNode,
                                                    const DataTypesPtr &sourceTypes, int rollUpSize,
                                                    const config::QueryConfig &queryConfig);

private:
    uint32_t index_ = 1;
    std::shared_ptr<OperatorFactory> aggFactor_;
    std::shared_ptr<OperatorFactory> residualAggFactor_;
    std::vector<std::shared_ptr<ExpressionEvaluator>> expressionEvaluators_;
    std::shared_ptr<AggregationWithExprOperator> aggregationWithExprOperator_;
    std::shared_ptr<const AggregationNode> aggPlanNode_;
    std::shared_ptr<ExpandOperator> expandOperator_;
    std::shared_ptr<Operator> aggOperator_;
    std::vector<std::shared_ptr<Operator>> aggOperators_;
    bool hasInput = false;
    config::QueryConfig queryConfig_;

    std::vector<ExprPtr> groupByKeys_;
    std::vector<std::vector<ExprPtr>> aggsKeys_;
};
} // namespace omniruntime::op
