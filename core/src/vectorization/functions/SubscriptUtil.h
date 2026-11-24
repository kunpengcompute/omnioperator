/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: visitor class for expressions
 */

#pragma once
#include <cstdlib>
#include "vectorization/VectorFunction.h"
#include "vectorization/SelectivityVector.h"
#include "util/debug.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

inline bool CanBatchCopyProjectedElements(BaseVector *elements, const DataTypePtr &outputType)
{
    // Complex vectors use dedicated encodings (ARRAY/MAP/STRUCT); const and dictionary sources
    // keep the recursive path (const CopyPositions ignores positions, dictionary output would
    // violate the flat-children JNI contract).
    const auto encoding = elements->GetEncoding();
    if (encoding == OMNI_ENCODING_CONST || encoding == OMNI_DICTIONARY) {
        return false;
    }
    // The recursive path materializes flat children (JNI boundary contract); batch CopyPositions
    // would keep nested dictionary encodings, so fall back in that case.
    if (VectorHelper::HasDictionaryChild(elements)) {
        return false;
    }
    // Batch copy reuses the source shape as the output, so require an exact type match;
    // physically compatible mismatches (VARCHAR vs CHAR) keep the recursive path.
    auto srcType = VectorHelper::GetDataType(elements);
    return srcType != nullptr && *srcType == *outputType;
}

inline BaseVector *ProjectArrayElements(int32_t *positions, int32_t size, BaseVector *elements,
    const DataTypePtr &outputType, bool materialize = false)
{
    if (size == 0) {
        return VectorHelper::CreateComplexVector(outputType.get(), 0);
    }
    auto typeId = elements->GetTypeId();
    if (typeId == OMNI_ROW || typeId == OMNI_ARRAY || typeId == OMNI_MAP) {
        std::vector<int32_t> selected(size);
        for (int32_t row = 0; row < size; ++row) {
            selected[row] = positions[row] < 0 || elements->IsNull(positions[row]) ? -1 : positions[row];
        }
        if (CanBatchCopyProjectedElements(elements, outputType)) {
            // One batch CopyPositions replaces the per-child recursive materialization; NULL
            // semantics are identical: -1 and NULL source rows become NULL rows in the copy.

            return elements->CopyPositions(selected.data(), 0, size);
        }
        std::unique_ptr<BaseVector> result;
        if (typeId == OMNI_ROW) {
            auto *source = static_cast<RowVector *>(elements);
            auto rowType = std::static_pointer_cast<RowType>(outputType);
            auto rows = std::make_unique<RowVector>(size);
            for (int32_t child = 0; child < source->ChildSize(); ++child) {
                rows->AddChild(ProjectArrayElements(selected.data(), size, source->ChildAt(child).get(),
                    rowType->Type(child), true));
            }
            result = std::move(rows);
        } else {
            result.reset(VectorHelper::CreateComplexVector(outputType.get(), size));
            auto *arrays = typeId == OMNI_ARRAY ? static_cast<ArrayVector *>(elements) : nullptr;
            auto *maps = typeId == OMNI_MAP ? static_cast<MapVector *>(elements) : nullptr;
            std::vector<int32_t> childPositions;
            // Build offsets explicitly: NULL rows consume no child positions.
            for (int32_t row = 0; row < size; ++row) {
                if (selected[row] >= 0) {
                    auto begin = arrays ? arrays->GetOffset(selected[row]) : maps->GetOffset(selected[row]);
                    auto length = arrays ? arrays->GetSize(selected[row]) : maps->GetSize(selected[row]);
                    for (int64_t index = begin; index < begin + length; ++index) {
                        childPositions.push_back(index);
                    }
                }
                if (arrays) {
                    static_cast<ArrayVector *>(result.get())->SetOffset(row + 1, childPositions.size());
                } else {
                    static_cast<MapVector *>(result.get())->SetOffset(row + 1, childPositions.size());
                }
            }
            if (arrays) {
                auto arrayType = std::static_pointer_cast<ArrayType>(outputType);
                static_cast<ArrayVector *>(result.get())->SetElementVector(std::shared_ptr<BaseVector>(
                    ProjectArrayElements(childPositions.data(), childPositions.size(),
                        arrays->GetElementVector().get(), arrayType->ElementType(), true)));
            } else {
                auto mapType = std::static_pointer_cast<MapType>(outputType);
                auto *target = static_cast<MapVector *>(result.get());
                target->SetKeyVector(std::shared_ptr<BaseVector>(ProjectArrayElements(childPositions.data(),
                    childPositions.size(), maps->GetKeyVector().get(), mapType->Key(), true)));
                target->SetValueVector(std::shared_ptr<BaseVector>(ProjectArrayElements(childPositions.data(),
                    childPositions.size(), maps->GetValueVector().get(), mapType->Value(), true)));
            }
        }
        for (int32_t row = 0; row < size; ++row) {
            if (selected[row] < 0) {
                VectorHelper::SetNull(result.get(), row);
            }
        }
        return result.release();
    }
    // Complex vectors cross JNI with flat children; nested dictionary children are unsupported.
    if (materialize || elements->GetEncoding() != OMNI_FLAT) {
        // Flat scalar leaves copy in one batch: the scalar CopyPositions handles -1 and NULL
        // source rows with the same per-row semantics as the loop below.
        if (elements->GetEncoding() == OMNI_FLAT && typeId != OMNI_NONE && typeId != OMNI_INVALID) {

            return elements->CopyPositions(positions, 0, size);
        }
        auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(outputType.get(), size));
        for (int32_t row = 0; row < size; ++row) {
            if (positions[row] < 0 || elements->IsNull(positions[row])) {
                VectorHelper::SetNull(result.get(), row);
            } else {
                VectorHelper::CopyValue(elements, positions[row], result.get(), row);
            }
        }
        return result.release();
    }
    return VectorHelper::CreateDictionaryVector(positions, size, elements, typeId, true);
}

BaseVector *ApplyArraySubscript(BaseVector *array, BaseVector *indices, const DataTypePtr &outputType,
    bool oneBased, int32_t fieldOrdinal = -1);
BaseVector *ProjectArraySubscriptPositions(BaseVector *elements, int32_t *positions, int32_t rowCount,
    const DataTypePtr &outputType, int32_t fieldOrdinal);

class SubscriptImpl : public ReadOnlyVectorFunction {
public:
    explicit SubscriptImpl() : ReadOnlyVectorFunction(2) {}

    void ApplyBorrowed(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        auto *index = args.top();
        args.pop();
        auto *input = args.top();
        args.pop();
        if (input->GetTypeId() == OMNI_ARRAY) {
            result = ApplyArraySubscript(input, index, outputType, true);
        } else if (input->GetTypeId() == OMNI_MAP) {
            std::vector<BaseVector *> inputs{index, input};
            auto size = input->GetSize();
            SelectivityVector rows(size);
            rows.setFromBitsNegate(reinterpret_cast<uint64_t *>(unsafe::UnsafeBaseVector::GetNulls(input)), size);
            result = applyMap(rows, inputs, context);
        } else {
            OMNI_THROW("SubscriptImpl error:", "Not support type!");
        }
    }

    BaseVector *applyMap(const SelectivityVector &rows, std::vector<BaseVector *> &args,
        ExecutionContext *context) const;
};

class GetArrayItemFunction : public ReadOnlyVectorFunction {
public:
    explicit GetArrayItemFunction() : ReadOnlyVectorFunction(2) {}

    void ApplyBorrowed(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *) const override
    {
        auto *index = args.top();
        args.pop();
        auto *array = args.top();
        args.pop();
        result = ApplyArraySubscript(array, index, outputType, false);
    }
};
}
