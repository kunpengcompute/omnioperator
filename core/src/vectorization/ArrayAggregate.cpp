/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Ordered array aggregate with separate merge and finish lambdas
 */
#include "ExprEval.h"
#include "vector/vector_copy.h"
#include "vectorization/LambdaCapture.h"
#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {
using namespace expressions;
using namespace type;
using namespace vec;
using namespace op;

namespace {
std::unique_ptr<BaseVector> GatherRows(const DataTypePtr &type, const std::vector<BaseVector *> &sources,
    const std::vector<copy::RowReference> &rows)
{
    const auto size = static_cast<int32_t>(rows.size());
    auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(type.get(), size));
    if (copy::TryAppendRows(sources, rows, result.get())) {
        return result;
    }
    for (int32_t row = 0; row < size; ++row) {
        const auto &ref = rows[row];
        auto *source = ref.source == copy::NULL_SOURCE ? nullptr : sources[ref.source];
        if (source == nullptr || source->IsNull(ref.position)) {
            VectorHelper::SetNull(result.get(), row);
        } else {
            VectorHelper::CopyValue(source, ref.position, result.get(), row);
        }
    }
    return result;
}

std::unique_ptr<BaseVector> GatherRows(const DataTypePtr &type, BaseVector *source,
    const std::vector<int32_t> &positions)
{
    std::vector<copy::RowReference> rows;
    rows.reserve(positions.size());
    for (auto position : positions) {
        rows.push_back({0, position});
    }
    return GatherRows(type, {source}, rows);
}
} // namespace

void ExprEval::VisitArrayAggregate(const FuncExpr &e)
{
    const auto &args = e.arguments;
    OMNI_CHECK(args.size() == 3 || args.size() == 4, "aggregate expects three or four arguments");
    const auto *merge = dynamic_cast<LambdaExpr *>(args[2]);
    const auto *finish = args.size() == 4 ? dynamic_cast<LambdaExpr *>(args[3]) : nullptr;
    OMNI_CHECK(merge && merge->GetParamNum() == 2, "aggregate merge requires two parameters");
    OMNI_CHECK(args.size() == 3 || (finish && finish->GetParamNum() == 1),
        "aggregate finish requires one parameter");

    args[0]->Accept(*this);
    std::unique_ptr<BaseVector> input(GetResult());
    auto *arrays = dynamic_cast<ArrayVector *>(input.get());
    OMNI_CHECK(arrays, "aggregate input must be an ArrayVector");
    args[1]->Accept(*this);
    std::unique_ptr<BaseVector> initial(GetResult());

    std::vector<int32_t> validRows;
    validRows.reserve(rowSize);
    for (int32_t row = 0; row < rowSize; ++row) {
        if (!arrays->IsNull(row)) {
            validRows.push_back(row);
        }
    }
    std::vector<copy::RowReference> resultRows(rowSize, {copy::NULL_SOURCE, 0});
    if (validRows.empty()) {
        inputValues_.push(GatherRows(e.dataType, {}, resultRows).release());
        return;
    }

    const auto &stateType = merge->paramTypes_[0];
    const auto &elementType = merge->paramTypes_[1];
    const auto &sourceColumns = vecBatch_.empty() ? capturedParams_ : vecBatch_;
    const auto *selectedRows = context->hasFilter ? SelectedInputRows().data() : nullptr;
    const auto columnCount = static_cast<int32_t>(sourceColumns.size());
    const auto mergeCaptures = BuildLambdaCapturePlan(merge->body_, columnCount);

    // Bind outer columns and parameters only when the active row set changes.
    ExecutionContext lambdaContext;
    lambdaContext.SetConfig(context->queryConfigRef());
    std::vector<std::unique_ptr<BaseVector>> captures;
    std::unique_ptr<ExprEval> evaluator;
    auto bind = [&](const LambdaExpr &lambda, const std::vector<int32_t> &rows,
                    const std::vector<LambdaCapturePath> &plan) {
        evaluator.reset();
        captures.clear();
        lambdaContext.SetResultRowSize(static_cast<int32_t>(rows.size()));
        lambdaContext.SetInputVectors(nullptr);
        evaluator = std::make_unique<ExprEval>(&lambdaContext, true);

        std::vector<int32_t> sourceRows;
        const auto *positions = &rows;
        if (selectedRows != nullptr) {
            sourceRows.reserve(rows.size());
            for (auto row : rows) {
                sourceRows.push_back(selectedRows[row]);
            }
            positions = &sourceRows;
        }
        auto capture = [&](BaseVector *source) {
            if (positions->size() == static_cast<size_t>(inputRowSize) && source->GetSize() == inputRowSize) {
                return source;
            }
            const auto type = source->GetDataType() != nullptr ? source->GetDataType()
                                                               : VectorHelper::GetDataType(source);
            captures.emplace_back(GatherRows(type, source, *positions));
            return captures.back().get();
        };
        evaluator->capturedParams_.resize(sourceColumns.size());
        for (const auto &entry : plan) {
            const auto root = entry.root;
            if (root < 0) {
                continue;
            }
            if (root < static_cast<int32_t>(capturedRootPaths_.size()) && !capturedRootPaths_[root].empty()) {
                evaluator->capturedRootPaths_.resize(sourceColumns.size());
                evaluator->capturedRootVectors_.resize(sourceColumns.size());
                evaluator->capturedRootPaths_[root] = capturedRootPaths_[root];
                auto &target = evaluator->capturedRootVectors_[root];
                for (auto *source : capturedRootVectors_[root]) {
                    target.push_back(source == nullptr ? nullptr : capture(source));
                }
            } else if (sourceColumns[root] != nullptr) {
                evaluator->capturedParams_[root] = capture(sourceColumns[root]);
            }
        }
        for (auto *param : lambdaParams_) {
            evaluator->lambdaParams_.push_back(capture(param));
        }
        evaluator->paramNameToIdxMap = paramNameToIdxMap;
        for (const auto &entry : lambda.paramNameToIdxMap_) {
            evaluator->paramNameToIdxMap[entry.first] = static_cast<int32_t>(lambdaParams_.size()) + entry.second;
        }
        lambdaContext.SetLambdaCaptureInputs(&evaluator->capturedParams_, &evaluator->capturedRootPaths_,
            &evaluator->capturedRootVectors_);
    };
    auto evaluate = [&](const LambdaExpr &lambda, BaseVector *state, BaseVector *elements = nullptr) {
        auto &params = evaluator->lambdaParams_;
        params.resize(lambdaParams_.size());
        params.push_back(state);
        if (elements != nullptr) {
            params.push_back(elements);
        }
        lambdaContext.SetCurrentLambda(nullptr);
        evaluator->VisitExpr(*lambda.body_);
        auto result = std::unique_ptr<BaseVector>(evaluator->GetResult());
        if (lambdaContext.HasError()) {
            OMNI_THROW("OPERATOR_RUNTIME_ERROR", lambdaContext.GetError());
        }
        return result;
    };

    auto activeRows = validRows;
    auto state = validRows.size() == static_cast<size_t>(rowSize) ? std::move(initial)
                                                                 : GatherRows(stateType, initial.get(), validRows);
    initial.reset();
    auto elements = arrays->GetElementVector();
    const std::vector<BaseVector *> elementSource{elements.get()};
    std::vector<std::unique_ptr<BaseVector>> completed;
    std::vector<BaseVector *> completedSources;
    std::vector<int32_t> activeSlots;
    std::vector<int32_t> finishedSlots;
    std::vector<copy::RowReference> elementRows;
    activeSlots.reserve(activeRows.size());
    finishedSlots.reserve(activeRows.size());
    elementRows.reserve(activeRows.size());

    // Round n runs the merge once for every row that has an n-th element.
    // Compact finished states before continuing so only the live rows are evaluated again.
    for (int64_t index = 0;; ++index) {
        activeSlots.clear();
        finishedSlots.clear();
        elementRows.clear();
        for (int32_t slot = 0; slot < static_cast<int32_t>(activeRows.size()); ++slot) {
            const auto row = activeRows[slot];
            if (index < arrays->GetSize(row)) {
                activeSlots.push_back(slot);
                elementRows.push_back({0, static_cast<int32_t>(arrays->GetOffset(row) + index)});
            } else {
                finishedSlots.push_back(slot);
            }
        }
        if (!finishedSlots.empty()) {
            const auto source = static_cast<uint32_t>(completedSources.size());
            for (int32_t slot = 0; slot < static_cast<int32_t>(finishedSlots.size()); ++slot) {
                resultRows[activeRows[finishedSlots[slot]]] = {source, slot};
            }
            completed.emplace_back(activeSlots.empty() ? std::move(state) :
                GatherRows(stateType, state.get(), finishedSlots));
            completedSources.push_back(completed.back().get());
            if (activeSlots.empty()) {
                break;
            }
            state = GatherRows(stateType, state.get(), activeSlots);
            for (size_t slot = 0; slot < activeSlots.size(); ++slot) {
                activeRows[slot] = activeRows[activeSlots[slot]];
            }
            activeRows.resize(activeSlots.size());
        }
        if (evaluator == nullptr || !finishedSlots.empty()) {
            bind(*merge, activeRows, mergeCaptures);
        }
        auto selectedElements = GatherRows(elementType, elementSource, elementRows);
        state = evaluate(*merge, state.get(), selectedElements.get());
    }

    if (finish != nullptr) {
        std::vector<copy::RowReference> finishRows;
        finishRows.reserve(validRows.size());
        for (auto row : validRows) {
            finishRows.push_back(resultRows[row]);
        }
        auto states = GatherRows(stateType, completedSources, finishRows);
        completed.clear();
        bind(*finish, validRows, BuildLambdaCapturePlan(finish->body_, columnCount));
        auto finished = evaluate(*finish, states.get());
        for (int32_t slot = 0; slot < static_cast<int32_t>(validRows.size()); ++slot) {
            resultRows[validRows[slot]] = {0, slot};
        }
        inputValues_.push(GatherRows(e.dataType, {finished.get()}, resultRows).release());
    } else {
        inputValues_.push(GatherRows(e.dataType, completedSources, resultRows).release());
    }
}
} // namespace omniruntime::vectorization
