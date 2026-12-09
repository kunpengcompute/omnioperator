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

#ifndef NEST_LOOP_JOIN_LOOKUP_WRAPPER_H
#define NEST_LOOP_JOIN_LOOKUP_WRAPPER_H

#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "type/data_types.h"
#include "type/data_type.h"
#include "operator/join/nest_loop_join_lookup.h"

namespace omniruntime {
namespace op {
class NestLoopJoinLookupWrapperOperatorFactory : public OperatorFactory {
public:
    explicit NestLoopJoinLookupWrapperOperatorFactory(
        NestLoopJoinLookupOperatorFactory &nestLoopJoinLookupOperatorFactory);
    ~NestLoopJoinLookupWrapperOperatorFactory() override;
    static NestLoopJoinLookupWrapperOperatorFactory *
    CreateNestLoopJoinLookupWrapperOperatorFactory(std::shared_ptr<const NestedLoopJoinNode> planNode,
                                                   NestedLoopJoinBuildOperatorFactory *builderOperatorFactory,
                                                   const config::QueryConfig &queryConfig);
    Operator *CreateOperator() override;

private:
    NestLoopJoinLookupOperatorFactory *nestLoopJoinLookupOperatorFactory;
};

class NestLoopJoinLookupWrapperOperator : public Operator {
public:
    explicit NestLoopJoinLookupWrapperOperator(NestLoopJoinLookupOperatorFactory &nestLoopJoinLookupOperatorFactory);
    ~NestLoopJoinLookupWrapperOperator() override;
    void InitOperator();
    int32_t AddInput(omniruntime::vec::VectorBatch *vecBatch) override;
    int32_t GetOutput(omniruntime::vec::VectorBatch **outputVecBatch) override;
    OmniStatus Close() override;

    void noMoreInput() override
    {
        noMoreInput_ = true;
        if (nestLoopJoinLookupOperator != nullptr) {
            nestLoopJoinLookupOperator->noMoreInput();
        }
    }

private:
    NestLoopJoinLookupOperator *nestLoopJoinLookupOperator;
    NestLoopJoinLookupOperatorFactory *nestLoopJoinLookupOperatorFactory;
};

} // namespace op
} // namespace omniruntime

#endif
