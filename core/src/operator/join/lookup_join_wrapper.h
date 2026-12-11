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
 * @Description: lookup join implementations
 */

#ifndef LOOKUP_JOIN_WRAPPER_H
#define LOOKUP_JOIN_WRAPPER_H

#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "type/data_types.h"
#include "type/data_type.h"
#include "hash_builder_expr.h"
#include "operator/join/lookup_join_expr.h"
#include "operator/join/lookup_outer_join_expr.h"

namespace omniruntime {
namespace op {
class LookupJoinWrapperOperatorFactory : public OperatorFactory {
public:
    LookupJoinWrapperOperatorFactory(LookupJoinWithExprOperatorFactory &lookupJoinWithExprOperatorFactory,
                                     LookupOuterJoinWithExprOperatorFactory &lookupOuterJoinWithExprOperatorFactory,
                                     bool isNeedOuterJoin);
    ~LookupJoinWrapperOperatorFactory() override;
    static LookupJoinWrapperOperatorFactory *
    CreateLookupJoinWrapperOperatorFactory(std::shared_ptr<const HashJoinNode> planNode,
                                           HashBuilderWithExprOperatorFactory *hashBuilderOperatorFactory,
                                           const config::QueryConfig &queryConfig);
    Operator *CreateOperator() override;

private:
    LookupJoinWithExprOperatorFactory *lookupJoinWithExprOperatorFactory;
    LookupOuterJoinWithExprOperatorFactory *lookupOuterJoinWithExprOperatorFactory;
    bool isNeedOuterJoin;
};

class LookupJoinWrapperOperator : public Operator {
public:
    LookupJoinWrapperOperator(LookupJoinWithExprOperator &lookupJoinWithExprOperatorFactory,
                              LookupOuterJoinWithExprOperator &lookupOuterJoinWithExprOperatorFactory,
                              bool isNeedOuterJoin);
    ~LookupJoinWrapperOperator() override;
    int32_t AddInput(omniruntime::vec::VectorBatch *vecBatch) override;
    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;
    OmniStatus Close() override;

    void noMoreInput() override
    {
        noMoreInput_ = true;
        lookupJoinWithExprOperator->noMoreInput();
    }

    void setNoMoreInput(bool noMoreInput) override
    {
        noMoreInput_ = noMoreInput;
        lookupJoinWithExprOperator->setNoMoreInput(noMoreInput);
    }

private:
    LookupOuterJoinWithExprOperator *lookupOuterJoinWithExprOperator;
    LookupJoinWithExprOperator *lookupJoinWithExprOperator;
    bool isNeedOuterJoin;
};

} // namespace op
} // namespace omniruntime

#endif
