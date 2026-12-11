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
 * @Description: window group limit operator implementations
 */

#ifndef OMNI_RUNTIME_WINDOW_GROUP_LIMIT_EXPR_H
#define OMNI_RUNTIME_WINDOW_GROUP_LIMIT_EXPR_H

#include "operator/window/window_group_limit.h"
#include "operator/projection/projection.h"

namespace omniruntime::op {
class WindowGroupLimitWithExprOperatorFactory : public OperatorFactory {
public:
    WindowGroupLimitWithExprOperatorFactory(const type::DataTypes &sourceDataTypes, int32_t n,
                                            const std::string funcName,
                                            const std::vector<omniruntime::expressions::Expr *> &partitionKeys,
                                            const std::vector<omniruntime::expressions::Expr *> &sortKeys,
                                            std::vector<int32_t> &sortAscendings, std::vector<int32_t> &sortNullFirsts,
                                            OverflowConfig *overflowConfig);

    ~WindowGroupLimitWithExprOperatorFactory() override;

    Operator *CreateOperator() override;

private:
    std::unique_ptr<DataTypes> sourceTypes;
    std::vector<int32_t> partitionCols;
    std::vector<int32_t> sortCols;
    std::vector<std::unique_ptr<Projection>> projections;
    std::unique_ptr<WindowGroupLimitOperatorFactory> windowGroupLimitOperatorFactory;
};

class WindowGroupLimitWithExprOperator : public Operator {
public:
    WindowGroupLimitWithExprOperator(const type::DataTypes &sourceTypes, std::vector<int32_t> &partitionCols,
                                     std::vector<int32_t> &sortCols,
                                     std::vector<std::unique_ptr<Projection>> &projections,
                                     WindowGroupLimitOperator *windowGroupLimitOperator);

    ~WindowGroupLimitWithExprOperator() override;

    int32_t AddInput(omniruntime::vec::VectorBatch *inputVecBatch) override;

    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

private:
    omniruntime::type::DataTypes sourceTypes;
    std::vector<int32_t> partitionCols;
    std::vector<int32_t> sortCols;
    std::vector<std::unique_ptr<Projection>> &projections;
    WindowGroupLimitOperator *windowGroupLimitOperator;
};
} // namespace omniruntime::op
#endif // OMNI_RUNTIME_WINDOW_GROUP_LIMIT_EXPR_H
