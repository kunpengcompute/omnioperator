/*
 * @Copyright: Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * @Description: lookup join implementations
 */

#ifndef LOOKUP_JOIN_WRAPPER_H
#define LOOKUP_JOIN_WRAPPER_H

#include "hash_builder_expr.h"
#include "operator/join/lookup_join_expr.h"
#include "operator/join/lookup_outer_join_expr.h"
#include "operator/operator.h"
#include "operator/operator_factory.h"
#include "type/data_type.h"
#include "type/data_types.h"

namespace omniruntime {
namespace op {
class LookupJoinWrapperOperatorFactory : public OperatorFactory {
public:
    LookupJoinWrapperOperatorFactory(LookupJoinWithExprOperatorFactory& lookupJoinWithExprOperatorFactory,
                                     LookupOuterJoinWithExprOperatorFactory& lookupOuterJoinWithExprOperatorFactory,
                                     bool isNeedOuterJoin);
    ~LookupJoinWrapperOperatorFactory() override;
    static LookupJoinWrapperOperatorFactory* CreateLookupJoinWrapperOperatorFactory(
        std::shared_ptr<const HashJoinNode> planNode, HashBuilderOperatorFactory* hashBuilderOperatorFactory,
        const config::QueryConfig& queryConfig);
    Operator* CreateOperator(mem::OmniTaskMemoryPool* pool) override;

private:
    LookupJoinWithExprOperatorFactory* lookupJoinWithExprOperatorFactory;
    LookupOuterJoinWithExprOperatorFactory* lookupOuterJoinWithExprOperatorFactory;
    bool isNeedOuterJoin;
};

class LookupJoinWrapperOperator : public Operator {
public:
    LookupJoinWrapperOperator(mem::OmniTaskMemoryPool* pool,
                              LookupJoinWithExprOperator& lookupJoinWithExprOperatorFactory,
                              LookupOuterJoinWithExprOperator& lookupOuterJoinWithExprOperatorFactory,
                              bool isNeedOuterJoin);
    ~LookupJoinWrapperOperator() override;
    int32_t AddInput(omniruntime::vec::VectorBatch* vecBatch) override;
    int32_t GetOutput(omniruntime::vec::VectorBatch** outputVecBatch) override;
    BlockingReason IsBlocked(ContinueFuture* future) override;
    bool needsInput() override;
    OmniStatus Close() override;

    std::array<uint64_t, 3> StringViewFilterStats() const override
    {
        return lookupJoinWithExprOperator ? lookupJoinWithExprOperator->StringViewFilterStats() :
                                            std::array<uint64_t, 3>{0, 0, 0};
    }

    bool hasPendingDynamicFilters() const override
    {
        return lookupJoinWithExprOperator != nullptr && lookupJoinWithExprOperator->hasPendingDynamicFilters();
    }

    std::unordered_map<uint32_t, ::common::FilterPtr> getPendingDynamicFilters() override
    {
        if (lookupJoinWithExprOperator == nullptr) {
            return {};
        }
        return lookupJoinWithExprOperator->getPendingDynamicFilters();
    }

    void clearPendingDynamicFilters() override
    {
        if (lookupJoinWithExprOperator != nullptr) {
            lookupJoinWithExprOperator->clearPendingDynamicFilters();
        }
    }

    void onDynamicFiltersPushed(size_t appliedCount) override
    {
        if (lookupJoinWithExprOperator != nullptr) {
            lookupJoinWithExprOperator->onDynamicFiltersPushed(appliedCount);
        }
    }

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

    LookupJoinWithExprOperator* GetLookupJoinWithExprOperator() const
    {
        return lookupJoinWithExprOperator;
    }

private:
    LookupOuterJoinWithExprOperator* lookupOuterJoinWithExprOperator;
    LookupJoinWithExprOperator* lookupJoinWithExprOperator;
    bool isNeedOuterJoin;
};

} // namespace op
} // namespace omniruntime

#endif
