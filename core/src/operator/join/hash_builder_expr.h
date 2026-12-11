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
 * @Description: sort implementations
 */

#ifndef __HASH_BUILDER_EXPR_H__
#define __HASH_BUILDER_EXPR_H__

#include <cstdint>
#include "operator/operator_factory.h"
#include "type/data_types.h"
#include "operator/projection/projection.h"
#include "operator/join/hash_builder.h"

namespace omniruntime {
namespace op {
class HashBuilderWithExprOperatorFactory : public OperatorFactory {
public:
    static HashBuilderWithExprOperatorFactory *
    CreateHashBuilderWithExprOperatorFactory(JoinType joinType, const type::DataTypes &buildTypes,
                                             const std::vector<omniruntime::expressions::Expr *> &buildHashKeys,
                                             int32_t hashTableCount, OverflowConfig *overflowConfig);

    static HashBuilderWithExprOperatorFactory *
    CreateHashBuilderWithExprOperatorFactory(JoinType joinType, BuildSide buildSide, const type::DataTypes &buildTypes,
                                             const std::vector<omniruntime::expressions::Expr *> &buildHashKeys,
                                             int32_t hashTableCount, OverflowConfig *overflowConfig);

    static HashBuilderWithExprOperatorFactory *
    CreateHashBuilderWithExprOperatorFactory(std::shared_ptr<const HashJoinNode> planNode,
                                             const config::QueryConfig &queryConfig);

    HashBuilderWithExprOperatorFactory(JoinType joinType, const DataTypes &buildTypes,
                                       const std::vector<omniruntime::expressions::Expr *> &buildHashKeys,
                                       int32_t hashTableCount, OverflowConfig *overflowConfig);

    HashBuilderWithExprOperatorFactory(JoinType joinType, BuildSide buildSide, const DataTypes &buildTypes,
                                       const std::vector<omniruntime::expressions::Expr *> &buildHashKeys,
                                       int32_t hashTableCount, OverflowConfig *overflowConfig);

    ~HashBuilderWithExprOperatorFactory() override;

    omniruntime::op::Operator *CreateOperator() override;

    HashBuilderOperatorFactory *GetHashBuilderOperatorFactory() { return operatorFactory; }

private:
    std::unique_ptr<DataTypes> buildTypes;
    std::vector<int32_t> buildHashCols;
    std::vector<std::unique_ptr<Projection>> projections;
    HashBuilderOperatorFactory *operatorFactory;
};

class HashBuilderWithExprOperator : public Operator {
public:
    HashBuilderWithExprOperator(const DataTypes &buildTypes, std::vector<std::unique_ptr<Projection>> &projections,
                                HashBuilderOperator *hashBuilderOperator);

    ~HashBuilderWithExprOperator() override;

    int32_t AddInput(omniruntime::vec::VectorBatch *vecBatch) override;

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

    void noMoreInput() override
    {
        noMoreInput_ = true;
        hashBuilderOperator->noMoreInput();
    }

    void setNoMoreInput(bool noMoreInput) override
    {
        noMoreInput_ = noMoreInput;
        hashBuilderOperator->setNoMoreInput(noMoreInput);
    }

private:
    const DataTypes buildTypes;
    std::vector<std::unique_ptr<Projection>> &projections;
    HashBuilderOperator *hashBuilderOperator;
};
} // namespace op
} // namespace omniruntime

#endif // __HASH_BUILDER_EXPR_H__
