/*
* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: visitor class for expressions
 */
#pragma once
#include <limits>
#include "vectorization/VectorFunction.h"
#include "vectorization/ExprEval.h"
#include "vector/array_vector.h"
#include "vector/vector_helper.h"
#include "vector/vector_copy.h"
#include "type/data_operations.h"

namespace omniruntime::vectorization {
    using namespace omniruntime::type;
    using namespace omniruntime::vec;
    using namespace omniruntime::op;

    class ArrayFlattenFunction : public VectorFunction {
    public:
        explicit ArrayFlattenFunction () {}

        void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
            ExecutionContext *context) const override
        {
            std::unique_ptr<BaseVector> inputVec(args.top());
            args.pop();

            auto *outerArray = dynamic_cast<ArrayVector *>(inputVec.get());
            if (!outerArray) {
                OMNI_THROW("ArrayFlattenFunction Error:", "Expected ArrayVector input");
            }

            const int32_t rowSize = outerArray->GetSize();
            auto *middleArray = dynamic_cast<ArrayVector *>(outerArray->GetElementVector().get());
            if (!middleArray) {
                OMNI_THROW("ArrayFlattenFunction Error:", "Expected nested ArrayVector");
            }

            auto innerElementVec = middleArray->GetElementVector();
            DataTypeId innerTypeId = innerElementVec ? innerElementVec->GetTypeId() : OMNI_INT;

            int64_t totalFlatElements = 0;
            struct CopySpan {
                int64_t source;
                int64_t length;
                int64_t target;
            };
            std::vector<CopySpan> spans;
            std::vector<uint8_t> nullRows(rowSize, 0);
            for (int32_t row = 0; row < rowSize; ++row) {
                if (outerArray->IsNull(row)) {
                    nullRows[row] = 1;
                    continue;
                }
                int64_t rowElements = 0;
                int64_t outerStart = outerArray->GetOffset(row);
                int64_t outerLen = outerArray->GetSize(row);
                for (int64_t mid = outerStart; mid < outerStart + outerLen; ++mid) {
                    if (middleArray->IsNull(mid)) {
                        // Spark flatten returns NULL if any inner array is NULL.
                        nullRows[row] = 1;
                        break;
                    }
                    rowElements += middleArray->GetSize(mid);
                }
                if (!nullRows[row]) {
                    if (rowElements > 0) {
                        const auto start = middleArray->GetOffset(outerStart);
                        // Inner arrays share one element column. Merge only adjacent
                        // source ranges; data discarded by a NULL output row is skipped.
                        if (!spans.empty() && spans.back().source + spans.back().length == start) {
                            spans.back().length += rowElements;
                        } else {
                            spans.push_back({start, rowElements, totalFlatElements});
                        }
                    }
                    totalFlatElements += rowElements;
                }
            }
            if (totalFlatElements > std::numeric_limits<int32_t>::max()) {
                OMNI_THROW("ArrayFlattenFunction Error:", "Flattened element count exceeds vector capacity");
            }

            std::shared_ptr<BaseVector> flatElements;
            auto *arrayType = dynamic_cast<ArrayType *>(outputType.get());
            if (arrayType) {
                // The element schema is required to construct ROW/MAP/ARRAY children.
                flatElements.reset(VectorHelper::CreateComplexVector(arrayType->ElementType().get(),
                    static_cast<int32_t>(totalFlatElements)));
            } else if (TypeUtil::IsStringType(innerTypeId)) {
                using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
                flatElements = std::shared_ptr<BaseVector>(
                    new VarcharVector(static_cast<int32_t>(totalFlatElements)));
            } else {
                flatElements = std::shared_ptr<BaseVector>(
                    VectorHelper::CreateFlatVector(static_cast<int32_t>(innerTypeId),
                        static_cast<int32_t>(totalFlatElements)));
            }

            auto resultArray = std::make_unique<ArrayVector>(rowSize, flatElements);
            int64_t flatOffset = 0;

            for (int32_t row = 0; row < rowSize; ++row) {
                resultArray->SetOffset(row, static_cast<int32_t>(flatOffset));

                if (nullRows[row]) {
                    resultArray->SetNull(row);
                    resultArray->SetOffset(row + 1, static_cast<int32_t>(flatOffset));
                    continue;
                }

                int64_t outerStart = outerArray->GetOffset(row);
                int64_t outerLen = outerArray->GetSize(row);
                if (outerLen > 0) {
                    flatOffset += middleArray->GetOffset(outerStart + outerLen) - middleArray->GetOffset(outerStart);
                }
                resultArray->SetOffset(row + 1, static_cast<int32_t>(flatOffset));
            }

            if (innerElementVec && !spans.empty()) {
                copy::RangeCopier copier;
                for (const auto &span : spans) {
                    const auto source = static_cast<int32_t>(span.source);
                    const auto length = static_cast<int32_t>(span.length);
                    const auto target = static_cast<int32_t>(span.target);
                    if (!copier.TryAppend(innerElementVec.get(), source, length, flatElements.get(), target)) {
                        // Preserve support for layouts outside the shared copier.
                        std::unique_ptr<BaseVector> slice(innerElementVec->Slice(source, length, false));
                        VectorHelper::AppendVector(flatElements.get(), target, slice.get(), length);
                    }
                }
            }
            result = resultArray.release();
        }
    };
}
