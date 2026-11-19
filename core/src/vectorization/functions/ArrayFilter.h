/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */

#pragma once
#include "vectorization/VectorFunction.h"
#include "vectorization/ExprEval.h"
#include "vectorization/LambdaCapture.h"
#include "vector/array_vector.h"
#include "type/data_operations.h"
#include <algorithm>
#include <limits>
#include <memory>
#include <vector>

namespace omniruntime::vectorization {
    using namespace omniruntime::type;
    using namespace omniruntime::vec;
    using namespace omniruntime::op;

    class ArrayFilterVectorFunction : public VectorFunction {
    public:
        void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
                   ExecutionContext *context) const override
        {
            auto source = TakeArray(args);
            auto elements = source->GetElementVector();
            auto predicate = EvaluatePredicate(*source, elements.get(), context);
            if (IsConstantMatch(predicate.get())) {
                result = source.release();
                return;
            }

            const int32_t elementCount = elements ? elements->GetSize() : 0;
            std::vector<int32_t> positions;
            auto output = MakeFilteredArray(*source, predicate.get(), elementCount, positions);

            if (positions.empty()) {
                auto arrayType = std::dynamic_pointer_cast<ArrayType>(outputType);
                if (arrayType && arrayType->ElementType() != nullptr) {
                    VectorHelper::EmptyArrayProjection(output.get(), arrayType->ElementType());
                } else {
                    VectorHelper::EmptyArrayProjection(output.get(), elements ? elements->GetTypeId() : OMNI_NONE);
                }
            } else if (positions.size() == static_cast<size_t>(elementCount)) {
                output->SetElementVector(elements);
            } else {
                output->SetElementVectorFromRaw(
                    elements->CopyPositions(positions.data(), 0, static_cast<int32_t>(positions.size())));
            }
            result = output.release();
        }

        template <typename Project>
        std::unique_ptr<ArrayVector> ProjectMatches(std::stack<BaseVector *> &args, ExecutionContext *context,
                                                    Project project) const
        {
            auto source = TakeArray(args);
            auto elements = source->GetElementVector();
            auto predicate = EvaluatePredicate(*source, elements.get(), context);
            const int32_t elementCount = elements ? elements->GetSize() : 0;
            std::vector<int32_t> positions;
            auto output = MakeFilteredArray(*source, predicate.get(), elementCount, positions);
            const auto count = IsConstantMatch(predicate.get()) ? elementCount : static_cast<int32_t>(positions.size());
            const auto *selected = count == elementCount ? nullptr : positions.data();
            output->SetElementVectorFromRaw(project(elements.get(), selected, count));
            return output;
        }

        BaseVector *CountMatches(std::stack<BaseVector *> &args, bool legacySizeOfNull,
                                 ExecutionContext *context) const
        {
            auto source = TakeArray(args);
            auto elements = source->GetElementVector();
            auto predicate = EvaluatePredicate(*source, elements.get(), context);
            auto result = std::make_unique<Vector<int32_t>>(source->GetSize());
            VisitFilteredRows(*source, predicate.get(), elements ? elements->GetSize() : 0,
                [&](int32_t row, int64_t count) {
                    if (count < 0 && !legacySizeOfNull) {
                        result->SetNull(row);
                    } else {
                        if (count > std::numeric_limits<int32_t>::max()) {
                            OMNI_THROW("SizeFunction Error:",
                                "Array size " + std::to_string(count) + " exceeds int32_t range");
                        }
                        result->SetValue(row, static_cast<int32_t>(count));
                    }
                },
                [](int32_t) {});
            return result.release();
        }

    private:
        static std::unique_ptr<ArrayVector> MakeFilteredArray(ArrayVector &source, BaseVector *predicate,
            int32_t elementCount, std::vector<int32_t> &positions)
        {
            auto output = std::make_unique<ArrayVector>(source.GetSize());
            if (IsConstantMatch(predicate)) {
                for (int32_t row = 0; row < source.GetSize(); ++row) {
                    if (source.IsNull(row)) {
                        output->SetNull(row);
                    }
                    output->SetOffset(row + 1, source.GetOffset(row + 1));
                }
                return output;
            }
            if (predicate && predicate->GetEncoding() != OMNI_ENCODING_CONST) {
                positions.reserve(elementCount);
            }
            int32_t offset = 0;
            VisitFilteredRows(source, predicate, elementCount,
                [&](int32_t row, int64_t count) {
                    if (count < 0) {
                        output->SetNull(row);
                    } else {
                        offset += static_cast<int32_t>(count);
                    }
                    output->SetOffset(row + 1, offset);
                },
                [&](int32_t position) { positions.push_back(position); });
            return output;
        }

        static std::unique_ptr<ArrayVector> TakeArray(std::stack<BaseVector *> &args)
        {
            std::unique_ptr<BaseVector> input(args.top());
            args.pop();
            auto *array = dynamic_cast<ArrayVector *>(input.get());
            if (array == nullptr) {
                OMNI_THROW("FILTER_ERROR", "Input vector is not a valid ArrayVector");
            }
            input.release();
            return std::unique_ptr<ArrayVector>(array);
        }

        static std::unique_ptr<BaseVector> EvaluatePredicate(ArrayVector &source, BaseVector *elements,
                                                              ExecutionContext *context)
        {
            const auto *lambda = context->GetCurrentLambda();
            if (lambda == nullptr) {
                OMNI_THROW("FILTER_ERROR", "Lambda expression is null for filter function");
            }
            if (lambda->GetParamNum() != 1) {
                OMNI_THROW("FILTER_ERROR", "filter only supports lambda with single parameter");
            }
            const int32_t rowCount = source.GetSize();
            if (rowCount == 0 || source.GetNullCount() == rowCount || elements == nullptr || elements->GetSize() == 0) {
                return nullptr;
            }

            const int32_t elementCount = elements->GetSize();
            elements->SetIsField(true);
            const int32_t previousRowCount = context->GetResultRowSize();
            context->SetResultRowSize(elementCount);
            ExprEval lambdaEval(context, true);
            lambdaEval.paramNameToIdxMap = lambda->paramNameToIdxMap_;
            lambdaEval.lambdaParams_.push_back(elements);
            std::vector<std::unique_ptr<BaseVector>> capturedOwned;

            const bool hadFilter = context->hasFilter;
            const auto *hadCaptureInputs = context->GetLambdaCaptureInputs();
            const auto *hadCapturePaths = context->GetLambdaCaptureInputPaths();
            const auto *hadCaptureVectors = context->GetLambdaCaptureInputPathVectors();
            auto restoreContext = [&]() {
                context->hasFilter = hadFilter;
                context->SetLambdaCaptureInputs(hadCaptureInputs, hadCapturePaths, hadCaptureVectors);
                context->SetResultRowSize(previousRowCount);
            };
            try {
                BuildLambdaCapturedVectors(
                    context, &source, elementCount, capturedOwned, lambdaEval.capturedParams_, lambda->GetBody(),
                    lambdaEval.capturedRootPaths_, lambdaEval.capturedRootVectors_);
                context->SetLambdaCaptureInputs(&lambdaEval.capturedParams_, &lambdaEval.capturedRootPaths_,
                    &lambdaEval.capturedRootVectors_);
                context->hasFilter = false;
                lambda->GetBody()->Accept(lambdaEval);
            } catch (...) {
                restoreContext();
                throw;
            }
            restoreContext();
            std::unique_ptr<BaseVector> result(lambdaEval.GetResult());
            if (!result) {
                OMNI_THROW("FILTER_ERROR", "Lambda execute return null result");
            }
            return result;
        }

        static bool IsConstantMatch(BaseVector *predicate)
        {
            return predicate && predicate->GetEncoding() == OMNI_ENCODING_CONST && !predicate->IsNull(0) &&
                static_cast<ConstVector<bool> *>(predicate)->GetConstValue();
        }

        // A negative count denotes a NULL array. NULL predicate results never match.
        template <typename OnRow, typename OnMatch>
        static void VisitFilteredRows(ArrayVector &source, BaseVector *predicate, int32_t elementCount,
                                      OnRow onRow, OnMatch onMatch)
        {
            const bool hasPerElementPredicate = predicate && predicate->GetEncoding() != OMNI_ENCODING_CONST;
            const bool allMatch = IsConstantMatch(predicate);
            const int64_t predicateSize = hasPerElementPredicate ? predicate->GetSize() : 0;
            for (int32_t row = 0; row < source.GetSize(); ++row) {
                if (source.IsNull(row)) {
                    onRow(row, -1);
                    continue;
                }
                if (!hasPerElementPredicate) {
                    onRow(row, allMatch ? source.GetSize(row) : 0);
                    continue;
                }
                const int64_t begin = source.GetOffset(row);
                const int64_t end = source.GetOffset(row + 1);
                if (begin < 0 || end < begin || end > elementCount) {
                    OMNI_THROW("FILTER_ERROR", "Invalid array offsets in filter");
                }
                const int32_t predicateEnd = static_cast<int32_t>(std::min(end, predicateSize));
                int32_t count = 0;
                for (int32_t index = static_cast<int32_t>(begin); index < predicateEnd; ++index) {
                    if (!predicate->IsNull(index) && VectorHelper::GetValueFromVector<bool>(predicate, index)) {
                        onMatch(index);
                        ++count;
                    }
                }
                onRow(row, count);
            }
        }
    };
}
