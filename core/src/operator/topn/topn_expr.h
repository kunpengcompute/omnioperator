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

#ifndef OMNI_RUNTIME_TOPN_EXPR_H
#define OMNI_RUNTIME_TOPN_EXPR_H

#include "operator/projection/projection.h"
#include "operator/topn/topn.h"

namespace omniruntime::op {
class TopNWithExprOperatorFactory : public OperatorFactory {
public:
    TopNWithExprOperatorFactory(const type::DataTypes &sourceDataTypes, int32_t limit, int32_t offset,
                                const std::vector<omniruntime::expressions::Expr *> &sortKeys, int32_t *sortAscendings,
                                int32_t *sortNullFirsts, int32_t sortKeyCount, OverflowConfig *overflowConfig);

    ~TopNWithExprOperatorFactory() override;

    static TopNWithExprOperatorFactory *CreateTopNWithExprOperatorFactory(std::shared_ptr<const TopNNode> planNode,
                                                                          const config::QueryConfig &queryConfig);

    Operator *CreateOperator() override;

private:
    std::unique_ptr<DataTypes> sourceTypes;
    std::vector<int32_t> sortCols;
    std::vector<std::unique_ptr<Projection>> projections;
    std::unique_ptr<TopNOperatorFactory> topNOperatorFactory;
};

class TopNWithExprOperator : public Operator {
public:
    TopNWithExprOperator(const type::DataTypes &sourceTypes, std::vector<std::unique_ptr<Projection>> &projections,
                         TopNOperator *topNOperator);

    ~TopNWithExprOperator() override;

    int32_t AddInput(omniruntime::vec::VectorBatch *inputVecBatch) override;

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

    void setNoMoreInput(bool noMoreInput) override
    {
        noMoreInput_ = noMoreInput;
        topNOperator->setNoMoreInput(noMoreInput);
    }

    void noMoreInput() override
    {
        noMoreInput_ = true;
        topNOperator->noMoreInput();
    }

private:
    omniruntime::type::DataTypes sourceTypes;
    std::vector<std::unique_ptr<Projection>> &projections;
    TopNOperator *topNOperator;
};
} // namespace omniruntime::op
#endif // OMNI_RUNTIME_TOPN_EXPR_H
