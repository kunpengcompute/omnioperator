/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Ordered array aggregate with separate merge and finish lambdas
 */
#include "ExprEval.h"
#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {
using namespace expressions;
using namespace vec;
using namespace op;

namespace {
std::unique_ptr<BaseVector> MaterializeAggregateScalar(std::unique_ptr<BaseVector> value)
{
    if (value->GetEncoding() != OMNI_ENCODING_CONST) {
        return value;
    }
    if (value->IsNull(0)) {
        auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateFlatVector(value->GetTypeId(), 1));
        VectorHelper::SetNull(result.get(), 0);
        return result;
    }
    return std::unique_ptr<BaseVector>(VectorHelper::CastConstVectorToVector(value.release()));
}
} // namespace

void ExprEval::VisitArrayAggregate(const FuncExpr &e)
{
    const auto &args = e.arguments;
    OMNI_CHECK(args.size() == 3 || args.size() == 4, "aggregate expects three or four arguments");
    auto *merge = dynamic_cast<LambdaExpr *>(args[2]);
    auto *finish = args.size() == 4 ? dynamic_cast<LambdaExpr *>(args[3]) : nullptr;
    OMNI_CHECK(merge && merge->GetParamNum() == 2, "aggregate merge requires two parameters");
    OMNI_CHECK(args.size() == 3 || (finish && finish->GetParamNum() == 1),
        "aggregate finish requires one parameter");

    args[0]->Accept(*this);
    std::unique_ptr<BaseVector> input(GetResult());
    auto *arrays = dynamic_cast<ArrayVector *>(input.get());
    OMNI_CHECK(arrays, "aggregate input must be an ArrayVector");
    args[1]->Accept(*this);
    std::unique_ptr<BaseVector> initial(GetResult());
    auto output = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(e.dataType.get(), rowSize));

    std::vector<int32_t> sourceRows;
    if (context->hasFilter) {
        for (int32_t i = 0; i < inputRowSize; ++i) {
            if (context->GetIsSelectRow()[i]) {
                sourceRows.push_back(i);
            }
        }
        OMNI_CHECK(sourceRows.size() == static_cast<size_t>(rowSize), "aggregate selected row count mismatch");
    }
    for (int32_t row = 0; row < rowSize; ++row) {
        if (arrays->IsNull(row)) {
            VectorHelper::SetNull(output.get(), row);
            continue;
        }
        auto state = MaterializeAggregateScalar(std::unique_ptr<BaseVector>(
            VectorHelper::SliceVector(initial.get(), row, 1)));

        // A private context keeps nested/sibling lambdas and filter state isolated.
        ExecutionContext lambdaContext;
        lambdaContext.SetConfig(context->queryConfigRef());
        auto batch = std::make_unique<VectorBatch>(1);
        int32_t sourceRow = context->hasFilter ? sourceRows[row] : row;
        for (auto *column : vecBatch_) {
            batch->Append(VectorHelper::CopyPositionsVector(column, &sourceRow, 0, 1));
        }
        std::vector<std::unique_ptr<BaseVector>> captured;
        for (auto *param : lambdaParams_) {
            captured.emplace_back(VectorHelper::SliceVector(param, sourceRow, 1));
        }
        auto evaluate = [&](const LambdaExpr &lambda, const std::vector<BaseVector *> &params) {
            lambdaContext.SetResultRowSize(1);
            ExprEval evaluator(batch.get(), &lambdaContext);
            evaluator.paramNameToIdxMap = paramNameToIdxMap;
            for (auto &param : captured) {
                evaluator.lambdaParams_.push_back(param.get());
            }
            int32_t base = evaluator.lambdaParams_.size();
            for (const auto &entry : lambda.paramNameToIdxMap_) {
                evaluator.paramNameToIdxMap[entry.first] = base + entry.second;
            }
            evaluator.lambdaParams_.insert(evaluator.lambdaParams_.end(), params.begin(), params.end());
            lambda.body_->Accept(evaluator);
            return MaterializeAggregateScalar(std::unique_ptr<BaseVector>(evaluator.GetResult()));
        };
        auto elements = arrays->GetElementVector();
        int64_t start = arrays->GetOffset(row);
        for (int64_t i = 0; i < arrays->GetSize(row); ++i) {
            auto element = std::unique_ptr<BaseVector>(VectorHelper::SliceVector(elements.get(), start + i, 1));
            state = evaluate(*merge, {state.get(), element.get()});
        }
        if (finish) {
            state = evaluate(*finish, {state.get()});
        }
        VectorHelper::AppendVector(output.get(), row, state.get(), 1);
    }
    inputValues_.push(output.release());
}
} // namespace omniruntime::vectorization
