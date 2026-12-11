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
 * Description: Expand operator header
 */

#ifndef __EXPAND_H__
#define __EXPAND_H__

#include <vector>
#include "codegen/expr_evaluator.h"
#include "expression/expressions.h"
#include "operator/execution_context.h"
#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "operator/status.h"
#include "plannode/planNode.h"
#include "type/data_types.h"
#include "util/config/QueryConfig.h"
#include "vector/vector_common.h"

namespace omniruntime {
namespace op {
using namespace vec;
using namespace codegen;

class ExpandOperator : public Operator {
public:
    explicit ExpandOperator(std::vector<std::shared_ptr<ExpressionEvaluator>> &exprEvaluators)
        : projectedVecs(nullptr), exprEvaluators(exprEvaluators)
    {
    }

    ~ExpandOperator() override = default;

    int32_t AddInput(VectorBatch *vecBatch) override;

    int32_t GetOutput(VectorBatch **outputVecBatch) override;

    OmniStatus Close() override;

    bool needsInput() override;

private:
    VectorBatch *projectedVecs = nullptr;
    std::vector<std::shared_ptr<ExpressionEvaluator>> &exprEvaluators;
    // Used to indicate the index of fieldProjections_.
    size_t rowIndex_{0};
};

class ExpandOperatorFactory : public OperatorFactory {
public:
    explicit ExpandOperatorFactory(std::vector<std::shared_ptr<ExpressionEvaluator>> &&exprEvaluators)
        : exprEvaluators(std::move(exprEvaluators))
    {
        for (const auto &evaluator : this->exprEvaluators) {
            evaluator->ProjectFuncGeneration();
        }
    }

    ~ExpandOperatorFactory() override = default;

    omniruntime::op::Operator *CreateOperator() override;

private:
    std::vector<std::shared_ptr<ExpressionEvaluator>> exprEvaluators;
};

ExpandOperatorFactory *CreateExpandOperatorFactory(std::shared_ptr<const ExpandNode> expandNode,
                                                   const config::QueryConfig &queryConfig);
} // namespace op
} // namespace omniruntime

#endif
