/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2020-2021. All rights reserved.
 */

#include "topn_expr.h"
#include "operator/util/operator_util.h"

namespace omniruntime::op {
TopNWithExprOperatorFactory::TopNWithExprOperatorFactory(const type::DataTypes &sourceDataTypes, int32_t limit,
    int32_t offset, const std::vector<omniruntime::expressions::Expr *> &sortKeys, int32_t *sortAsc,
    int32_t *sortNullFirsts, int32_t sortKeyCount, OverflowConfig *overflowConfig)
{
    std::vector<DataTypePtr> newSourceTypes;
    OperatorUtil::CreateProjections(sourceDataTypes, sortKeys, newSourceTypes, this->projections, this->sortCols,
        overflowConfig);

    this->sourceTypes = std::make_unique<DataTypes>(newSourceTypes);
    this->topNOperatorFactory = std::make_unique<TopNOperatorFactory>(*sourceTypes,
    limit, offset, this->sortCols.data(), sortAsc, sortNullFirsts, sortKeyCount);
}

TopNWithExprOperatorFactory::TopNWithExprOperatorFactory(const type::DataTypes &sourceDataTypes, int32_t limit,
        int32_t offset, const std::vector<omniruntime::expressions::Expr *> &sortKeys, int32_t *sortAsc,
        int32_t *sortNullFirsts, int32_t sortKeyCount, OverflowConfig *overflowConfig, const config::QueryConfig &queryConfig)
    : TopNWithExprOperatorFactory(sourceDataTypes, limit, offset, sortKeys, sortAsc, sortNullFirsts, sortKeyCount, overflowConfig)
{
    this->queryConfig_ = queryConfig;
}

TopNWithExprOperatorFactory *TopNWithExprOperatorFactory::CreateTopNWithExprOperatorFactory(
    std::shared_ptr<const TopNNode> planNode, const config::QueryConfig &queryConfig)
{
    auto dataTypes = planNode->GetSourceTypes();
    int32_t cnt = planNode->Count();
    auto sortCols = planNode->GetSortCols();
    auto sortAscending = planNode->GetSortAscending();
    auto sortNullFirsts = planNode->GetNullFirsts();
    size_t sortColCnt = sortCols.size();
    auto overflowConfig = queryConfig.IsOverFlowASNull() == true ? new OverflowConfig(OVERFLOW_CONFIG_NULL)
                                                                         : new OverflowConfig(OVERFLOW_CONFIG_EXCEPTION);
    auto pOperatorFactory = new TopNWithExprOperatorFactory(*dataTypes.get(), cnt, 0, sortCols, sortAscending.data(),
        sortNullFirsts.data(), sortColCnt, overflowConfig, queryConfig);
    pOperatorFactory->outputColumnCount_ = planNode->OutputType()->GetSize();
    delete overflowConfig;
    overflowConfig = nullptr;
    return pOperatorFactory;
}

TopNWithExprOperatorFactory::~TopNWithExprOperatorFactory() = default;

// Pool-bound override forwards pool to inner factory.
Operator *TopNWithExprOperatorFactory::CreateOperator(omniruntime::mem::OmniTaskMemoryPool *pool)
{
    auto topNOperator = static_cast<TopNOperator *>(topNOperatorFactory->CreateOperator(pool));
    auto pOperator =
        new TopNWithExprOperator(pool, *sourceTypes, projections, topNOperator, queryConfig_, outputColumnCount_);
    return pOperator;
}

// Pool-bound ctor — same body, chains Operator(pool).
TopNWithExprOperator::TopNWithExprOperator(omniruntime::mem::OmniTaskMemoryPool *pool,
    const type::DataTypes &sourceTypes, std::vector<std::unique_ptr<Projection>> &projections,
    TopNOperator *topNOperator, const config::QueryConfig &queryConfig, int32_t outputColumnCount)
    : Operator(pool), sourceTypes(sourceTypes), projections(projections), topNOperator(topNOperator),
      outputColumnCount_(outputColumnCount)
{
    executionContext->SetConfig(queryConfig);
}

TopNWithExprOperator::~TopNWithExprOperator()
{
    delete topNOperator;
}

int32_t TopNWithExprOperator::AddInput(VectorBatch *inputVecBatch)
{
    if (inputVecBatch->GetRowCount() <= 0) {
        VectorHelper::FreeVecBatch(inputVecBatch);
        this->ResetInputVecBatch();
        return 0;
    }

    auto *newInputVecBatch =
        OperatorUtil::ProjectVectors(inputVecBatch, sourceTypes, projections, executionContext.get());
    VectorHelper::FreeVecBatch(inputVecBatch);
    this->inputVecBatch = nullptr;

    topNOperator->SetInputVecBatch(newInputVecBatch);
    topNOperator->AddInput(newInputVecBatch);
    SetStatus(topNOperator->GetStatus());
    return 0;
}

int32_t TopNWithExprOperator::GetOutput(VectorBatch **outputVecBatch)
{
    topNOperator->GetOutput(outputVecBatch);
    if (*outputVecBatch && outputColumnCount_ >= 0) {
        auto *batch = *outputVecBatch;
        if (batch->GetVectorCount() < outputColumnCount_) {
            VectorHelper::FreeVecBatch(batch);
            *outputVecBatch = nullptr;
            throw OmniException("INVALID_VECTOR_BATCH", "TopN output is narrower than its declared schema");
        }
        // Computed sorting columns are private scratch columns. Do not leak them
        // across a planned edge (q36 CASE key). Match VectorBatch's alias-safe
        // destruction: retained columns and repeated pointers must not be freed.
        for (int32_t i = outputColumnCount_; i < batch->GetVectorCount(); ++i) {
            auto *extra = batch->Get(i);
            bool shared = false;
            for (int32_t j = 0; j < i; ++j) shared = shared || batch->Get(j) == extra;
            if (!shared) delete extra;
        }
        batch->ResizeVectorCount(outputColumnCount_);
    }
    SetStatus(topNOperator->GetStatus());
    return 0;
}

OmniStatus TopNWithExprOperator::Close()
{
    topNOperator->Close();
    return OMNI_STATUS_NORMAL;
}
}
