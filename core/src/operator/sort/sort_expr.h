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

#ifndef __SORT_EXPR_H__
#define __SORT_EXPR_H__

#include <memory>
#include "operator/operator_factory.h"
#include "operator/projection/projection.h"
#include "operator/sort/sort.h"
#include "type/data_types.h"

namespace omniruntime {
namespace op {
class SortWithExprOperatorFactory : public OperatorFactory {
public:
    static SortWithExprOperatorFactory *
    CreateSortWithExprOperatorFactory(const type::DataTypes &sourceTypes, int32_t *outputCols, int32_t outputColsCount,
                                      const std::vector<omniruntime::expressions::Expr *> &sortKeys,
                                      int32_t *sortAscendings, int32_t *sortNullFirsts, int32_t sortKeysCount,
                                      const OperatorConfig &operatorConfig);
    static SortWithExprOperatorFactory *CreateSortWithExprOperatorFactory(std::shared_ptr<const OrderByNode> planNode,
                                                                          const config::QueryConfig &queryConfig);

    static SortWithExprOperatorFactory *
    CreateSortWithExprOperatorFactory(const type::DataTypes &sourceTypes, int32_t *outputCols, int32_t outputColsCount,
                                      const std::vector<omniruntime::expressions::Expr *> &sortKeys,
                                      int32_t *sortAscendings, int32_t *sortNullFirsts, int32_t sortKeysCount);

    SortWithExprOperatorFactory(const type::DataTypes &sourceTypes, int32_t *outputCols, int32_t outputColsCount,
                                const std::vector<omniruntime::expressions::Expr *> &sortKeys, int32_t *sortAscendings,
                                int32_t *sortNullFirsts, int32_t sortKeysCount, const OperatorConfig &operatorConfig);

    ~SortWithExprOperatorFactory() override;

    Operator *CreateOperator() override;

private:
    std::unique_ptr<DataTypes> sourceTypes;
    std::vector<int32_t> sortCols;
    std::vector<std::unique_ptr<Projection>> projections;
    SortOperatorFactory *sortOperatorFactory;
};

class SortWithExprOperator : public Operator {
public:
    SortWithExprOperator(const type::DataTypes &sourceTypes, std::vector<std::unique_ptr<Projection>> &projections,
                         SortOperator *sortOperator);

    ~SortWithExprOperator() override;

    int32_t AddInput(omniruntime::vec::VectorBatch *inputVecBatch) override;

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

    uint64_t GetSpilledBytes() override;
    void setNoMoreInput(bool noMoreInput) override
    {
        noMoreInput_ = noMoreInput;
        sortOperator->setNoMoreInput(noMoreInput);
    }

    void noMoreInput() override
    {
        noMoreInput_ = true;
        sortOperator->noMoreInput();
    }

private:
    DataTypes sourceTypes;
    std::vector<std::unique_ptr<Projection>> &projections;
    SortOperator *sortOperator;
};
} // namespace op
} // namespace omniruntime
#endif // __SORT_EXPR_H__
