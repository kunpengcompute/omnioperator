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
    static const bool kProjectionBatchStatsEnabled = std::getenv("OMNI_PROJECTION_BATCH_STATS") != nullptr;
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
            if (kProjectionBatchStatsEnabled) {
                LogWarn("OMNI_PROJECTION_BATCH_STATS projection_batch_copy type=%d rows=%d",
                    static_cast<int>(typeId), static_cast<int>(size));
            }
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
    if (materialize) {
        // Flat scalar leaves copy in one batch: the scalar CopyPositions handles -1 and NULL
        // source rows with the same per-row semantics as the loop below.
        if (elements->GetEncoding() == OMNI_FLAT && typeId != OMNI_NONE && typeId != OMNI_INVALID) {
            if (kProjectionBatchStatsEnabled) {
                LogWarn("OMNI_PROJECTION_BATCH_STATS projection_batch_copy type=%d rows=%d",
                    static_cast<int>(typeId), static_cast<int>(size));
            }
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
    auto *result = VectorHelper::CreateDictionaryVector(positions, size, elements, typeId);
    for (int32_t row = 0; row < size; ++row) {
        if (positions[row] < 0) {
            result->SetNull(row);
        }
    }
    return result;
}

/// Generic subscript/element_at implementation for both array and map data
/// types.
///
/// Provides four template parameters to configure the behavior:
/// - allowNegativeIndices: if allowed, negative indices accesses elements
/// from
///   last to the first; otherwise, throws.
/// - nullOnNegativeIndices: returns NULL for negative indices instead of the
///   behavior described above.
/// - allowOutOfBound: if allowed, returns NULL for out of bound accesses; if
///   false, throws an exception.
/// - indexStartsAtOne: whether indices start at zero or one.
class SubscriptImpl : public VectorFunction {
public:
    explicit SubscriptImpl() {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        std::vector<BaseVector *> inputs;
        inputs.push_back(args.top());
        args.pop();
        inputs.push_back(args.top());
        args.pop();

        auto size = inputs[1]->GetSize();
        auto nullBits = reinterpret_cast<uint64_t *>(unsafe::UnsafeBaseVector::GetNulls(inputs[1]));
        auto rows = SelectivityVector(size);
        rows.setFromBitsNegate(nullBits, size);
        switch (inputs[1]->GetTypeId()) {
            case OMNI_ARRAY:
                result = applyArray(rows, inputs, context, outputType);
                break;
            case OMNI_MAP:
                result = applyMap(rows, inputs, context);
                break;
            default: OMNI_THROW("SubscriptImpl error:", "Not support type!");
        }
        for (auto input : inputs) {
            if (input != nullptr) {
                delete input;
            }
        }
    }

    BaseVector *applyArray(const SelectivityVector &rows, std::vector<BaseVector *> &args,
        ExecutionContext *context, const DataTypePtr &outputType) const
    {
        auto arrayArg = args[1];
        auto indexArg = args[0];

        switch (indexArg->GetTypeId()) {
            case OMNI_INT:
                return applyArrayTyped<int32_t>(rows, arrayArg, indexArg, context, outputType);
            case OMNI_LONG:
                return applyArrayTyped<int64_t>(rows, arrayArg, indexArg, context, outputType);
            default: OMNI_THROW("Unsupported type for element_at index {}", std::to_string(indexArg->GetTypeId()));
        }
    }

    BaseVector *applyMap(const SelectivityVector &rows, std::vector<BaseVector *> &args,
        ExecutionContext *context) const;

    template <typename I>
    BaseVector *applyArrayTyped(const SelectivityVector &rows, BaseVector *arrayArg, BaseVector *indexArg,
        ExecutionContext *context, const DataTypePtr &outputType) const
    {
        auto rowSize = arrayArg->GetSize();
        int32_t dicIndex[rowSize];
        memset(dicIndex, -1, sizeof(dicIndex));
        auto arrayVector = dynamic_cast<ArrayVector *>(arrayArg);

        auto offset = arrayVector->GetOffsets();
        rows.applyToSelected([&](auto row) {
            if (indexArg->IsNull(row)) {
                return;
            }
            I index = VectorHelper::GetValueFromVector<I>(indexArg, row);
            if (index == 0) {
                OMNI_THROW("Runtime Error:", "The index 0 is invalid!. An index shall be either < 0 or > 0 (the first element has index 1)");
            }
            auto rowArraySize = offset[row+1] - offset[row];
            if (rowArraySize <= 0) {
                dicIndex[row] = -1;
            } else {
                int64_t realIndex;
                if (index > 0) {
                    realIndex = index - 1;
                } else if (index < 0) {
                    realIndex = rowArraySize + index;
                }
                dicIndex[row] = realIndex < 0 || rowArraySize <= realIndex ? -1 : offset[row] + realIndex;
            }
        });

        auto elementVector = arrayVector->GetElementVector();
        return ProjectArrayElements(dicIndex, rowSize, elementVector.get(), outputType);
    }
};

class GetArrayItemFunction : public VectorFunction {
public:
    explicit GetArrayItemFunction() {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        std::vector<BaseVector *> inputs;
        inputs.push_back(args.top());
        args.pop();
        inputs.push_back(args.top());
        args.pop();

        auto size = inputs[1]->GetSize();
        auto nullBits = reinterpret_cast<uint64_t *>(unsafe::UnsafeBaseVector::GetNulls(inputs[1]));
        auto rows = SelectivityVector(size);
        rows.setFromBitsNegate(nullBits, size);

        result = applyArray(rows, inputs, context, outputType);
        for (auto input : inputs) {
            if (input != nullptr) {
                delete input;
            }
        }
    }

    BaseVector *applyArray(const SelectivityVector &rows, std::vector<BaseVector *> &args,
        ExecutionContext *context, const DataTypePtr &outputType) const
    {
        auto arrayArg = args[1];
        auto indexArg = args[0];

        switch (indexArg->GetTypeId()) {
            case OMNI_INT:
                return applyArrayTyped<int32_t>(rows, arrayArg, indexArg, context, outputType);
            default: OMNI_THROW("Unsupported type for element_at index {}", std::to_string(indexArg->GetTypeId()));
        }
    }

    template <typename I>
    BaseVector *applyArrayTyped(const SelectivityVector &rows, BaseVector *arrayArg, BaseVector *indexArg,
        ExecutionContext *context, const DataTypePtr &outputType) const
    {
        auto rowSize = arrayArg->GetSize();
        int32_t dicIndex[rowSize];
        memset(dicIndex, -1, sizeof(dicIndex));
        auto arrayVector = dynamic_cast<ArrayVector *>(arrayArg);

        auto offset = arrayVector->GetOffsets();
        rows.applyToSelected([&](auto row) {
            if (indexArg->IsNull(row)) {
                return;
            }
            I index = VectorHelper::GetValueFromVector<I>(indexArg, row);
            auto rowArraySize = offset[row+1] - offset[row];
            if (rowArraySize <= 0 || index < 0) {
                dicIndex[row] = -1;
            } else {
                dicIndex[row] = rowArraySize <= index ? -1 : offset[row] + index;
            }
        });

        auto elementVector = arrayVector->GetElementVector();
        return ProjectArrayElements(dicIndex, rowSize, elementVector.get(), outputType);
    }
};
}
