/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: If conditional function for vectorized expressions
 */

#pragma once
#include "vectorization/VectorFunction.h"
#include "vector/array_vector.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"
#include "vector/vector_helper.h"
#include "type/data_operations.h"
#include "util/debug.h"
#include "vector/unsafe_vector.h"
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

class IfFunction : public VectorFunction {
public:
    explicit IfFunction() {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        std::unique_ptr<BaseVector> falseOwner(args.top());
        args.pop();
        std::unique_ptr<BaseVector> trueOwner(args.top());
        args.pop();
        std::unique_ptr<BaseVector> condOwner(args.top());
        args.pop();
        auto *falseVec = falseOwner.get();
        auto *trueVec = trueOwner.get();
        auto *condVec = condOwner.get();
        auto *boolVec = static_cast<Vector<bool> *>(condVec);
        auto size = context->GetResultRowSize();
        DataTypeId typeId = outputType->GetId();
        if (typeId == OMNI_ARRAY && CanCopyIntArrays(trueVec, falseVec)) {
            result = CopyIntArrays(condVec, static_cast<ArrayVector *>(trueVec),
                static_cast<ArrayVector *>(falseVec), size);
            return;
        }
        CreateResultVector(typeId, size, trueVec, result);
        for (int32_t row = 0; row < size; ++row) {
            BaseVector* temp = nullptr;
            if (boolVec->IsNull(row)) {
                temp = falseVec;
            } else {
                temp = boolVec->GetValue(row) ? trueVec : falseVec;
            }
            if (temp->IsNull(row)) {
                if (typeId == OMNI_ARRAY) {
                    static_cast<ArrayVector *>(result)->SetNull(row);
                } else if (typeId == OMNI_MAP) {
                    static_cast<MapVector *>(result)->SetNull(row);
                } else {
                    result->SetNull(row);
                }
                continue;
            }
            switch (typeId) {
                case OMNI_BOOLEAN :
                {
                    auto res = VectorHelper::GetValueFromVector<bool>(temp, row);
                    VectorHelper::SetValue(result, row, &res);
                    break;
                }
                case OMNI_BYTE :
                {
                    auto res = VectorHelper::GetValueFromVector<int8_t>(temp, row);
                    VectorHelper::SetValue(result, row, &res);
                    break;
                }
                case OMNI_SHORT :
                {
                    auto res = VectorHelper::GetValueFromVector<int16_t>(temp, row);
                    VectorHelper::SetValue(result, row, &res);
                    break;
                }
                case OMNI_INT :
                case OMNI_DATE32 :
                {
                    auto res = VectorHelper::GetValueFromVector<int32_t>(temp, row);
                    VectorHelper::SetValue(result, row, &res);
                    break;
                }
                case OMNI_LONG :
                case OMNI_DATE64 :
                case OMNI_TIMESTAMP :
                case OMNI_DECIMAL64 :
                {
                    auto res = VectorHelper::GetValueFromVector<int64_t>(temp, row);
                    VectorHelper::SetValue(result, row, &res);
                    break;
                }
                case OMNI_FLOAT :
                {
                    auto res = VectorHelper::GetValueFromVector<float>(temp, row);
                    VectorHelper::SetValue(result, row, &res);
                    break;
                }
                case OMNI_DOUBLE :
                {
                    auto res = VectorHelper::GetValueFromVector<double>(temp, row);
                    VectorHelper::SetValue(result, row, &res);
                    break;
                }
                case OMNI_VARCHAR :
                case OMNI_VARBINARY :
                {
                    auto res = VectorHelper::GetStringValueFromVector(temp, row);
                    static_cast<Vector<LargeStringContainer<std::string_view>> *>(result)->SetValue(row, res);
                    break;
                }
                case OMNI_DECIMAL128 :
                {
                    auto res = VectorHelper::GetValueFromVector<Decimal128>(temp, row);
                    VectorHelper::SetValue(result, row, &res);
                    break;
                }
                case OMNI_ARRAY :
                {
                    CopyArrayValue(temp, result, row);
                    break;
                }
                case OMNI_MAP :
                {
                    CopyMapValue(temp, result, row);
                    break;
                }
                case OMNI_ROW :
                {
                    CopyRowValue(temp, result, row);
                    break;
                }
                default :
                    OMNI_THROW("If expr Error", "Unsupported output type Id:" + std::to_string(typeId));
            }
        }
    }

private:
    static bool CanCopyIntArrays(BaseVector *trueVec, BaseVector *falseVec)
    {
        auto trueElements = static_cast<ArrayVector *>(trueVec)->GetElementVector();
        auto falseElements = static_cast<ArrayVector *>(falseVec)->GetElementVector();
        return trueElements != nullptr && falseElements != nullptr &&
            trueElements->GetTypeId() == OMNI_INT && falseElements->GetTypeId() == OMNI_INT &&
            trueElements->GetEncoding() == OMNI_FLAT && falseElements->GetEncoding() == OMNI_FLAT;
    }

    static ArrayVector *SelectArray(BaseVector *condition, ArrayVector *trueArray,
        ArrayVector *falseArray, int32_t row)
    {
        auto conditionRow = condition->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row;
        return !condition->IsNull(conditionRow) && VectorHelper::GetValueFromVector<bool>(condition, row)
            ? trueArray : falseArray;
    }

    static ArrayVector *CopyIntArrays(BaseVector *condition, ArrayVector *trueArray,
        ArrayVector *falseArray, int32_t size)
    {
        // Compute offsets first, then allocate the element buffer once. In particular,
        // CASE ... THEN array(0) ... ELSE [] needs no per-row Slice/Expand/Append.
        auto result = std::make_unique<ArrayVector>(size);
        auto *trueElements = static_cast<Vector<int32_t> *>(trueArray->GetElementVector().get());
        auto *falseElements = static_cast<Vector<int32_t> *>(falseArray->GetElementVector().get());
        int64_t elementCount = 0;
        for (int32_t row = 0; row < size; ++row) {
            auto *source = SelectArray(condition, trueArray, falseArray, row);
            if (source->IsNull(row)) {
                result->SetNull(row);
                continue;
            }
            auto length = source->GetSize(row);
            auto start = source->GetOffset(row);
            auto sourceSize = source == trueArray ? trueElements->GetSize() : falseElements->GetSize();
            if (UNLIKELY(length < 0 || start < 0 ||
                start > sourceSize || length > sourceSize - start ||
                length > std::numeric_limits<int32_t>::max() - elementCount)) {
                OMNI_THROW("If expr Error", "Invalid or oversized array result");
            }
            elementCount += length;
            result->SetOffset(row + 1, static_cast<int32_t>(elementCount));
        }

        auto elements = std::make_shared<Vector<int32_t>>(static_cast<int32_t>(elementCount));
        result->SetElementVector(elements);
        auto *destValues = unsafe::UnsafeVector::GetRawValues(elements.get());
        const bool trueHasNull = trueElements->HasNull();
        const bool falseHasNull = falseElements->HasNull();
        auto *trueValues = unsafe::UnsafeVector::GetRawValues(trueElements);
        auto *falseValues = unsafe::UnsafeVector::GetRawValues(falseElements);
        for (int32_t row = 0; row < size; ++row) {
            auto length = result->GetSize(row);
            if (length == 0) {
                continue;
            }
            auto *source = SelectArray(condition, trueArray, falseArray, row);
            auto *sourceElements = source == trueArray ? trueElements : falseElements;
            auto start = source->GetOffset(row);
            auto destOffset = result->GetOffset(row);
            auto *sourceValues = source == trueArray ? trueValues : falseValues;
            std::memcpy(destValues + destOffset, sourceValues + start,
                static_cast<size_t>(length) * sizeof(int32_t));
            if (source == trueArray ? trueHasNull : falseHasNull) {
                for (int64_t i = 0; i < length; ++i) {
                    if (sourceElements->IsNull(static_cast<int32_t>(start + i))) {
                        elements->SetNull(static_cast<int32_t>(destOffset + i));
                    }
                }
            }
        }
        return result.release();
    }

    void CreateResultVector(DataTypeId typeId, int32_t size, BaseVector *sourceVec,
        BaseVector *&result) const
    {
        switch (typeId) {
            case OMNI_ARRAY :
            {
                auto *srcArray = static_cast<ArrayVector *>(sourceVec);
                auto elemVec = std::shared_ptr<BaseVector>(
                    VectorHelper::CreateFlatVector(srcArray->GetElementVector()->GetTypeId(), 0));
                result = new ArrayVector(size, elemVec);
                break;
            }
            case OMNI_MAP :
            {
                auto *srcMap = static_cast<MapVector *>(sourceVec);
                auto keyVec = std::shared_ptr<BaseVector>(
                    VectorHelper::CreateFlatVector(srcMap->GetKeyVector()->GetTypeId(), 0));
                auto valVec = std::shared_ptr<BaseVector>(
                    VectorHelper::CreateFlatVector(srcMap->GetValueVector()->GetTypeId(), 0));
                result = new MapVector(size, keyVec, valVec);
                break;
            }
            case OMNI_ROW :
            {
                auto *srcRow = static_cast<RowVector *>(sourceVec);
                auto *resRow = new RowVector(size);
                for (int32_t c = 0; c < srcRow->ChildSize(); ++c) {
                    auto childTypeId = srcRow->ChildAt(c)->GetTypeId();
                    resRow->AddChild(VectorHelper::CreateFlatVector(childTypeId, size));
                }
                result = resRow;
                break;
            }
            default :
                result = VectorHelper::CreateFlatVector(typeId, size);
                break;
        }
    }

    void CopyArrayValue(BaseVector *source, BaseVector *result, int32_t row) const
    {
        auto *srcArray = static_cast<ArrayVector *>(source);
        auto *resArray = static_cast<ArrayVector *>(result);
        BaseVector *elemSlice = srcArray->GetValue(row);
        resArray->SetValue(row, elemSlice);
        delete elemSlice;
    }

    void CopyMapValue(BaseVector *source, BaseVector *result, int32_t row) const
    {
        auto *srcMap = static_cast<MapVector *>(source);
        auto *resMap = static_cast<MapVector *>(result);
        int64_t mapEntryCount = srcMap->GetSize(row);
        int64_t srcStartOffset = srcMap->GetOffset(row);
        int64_t resStartOffset = resMap->GetOffset(row);

        if (mapEntryCount > 0) {
            BaseVector *resKeys = const_cast<BaseVector *>(resMap->GetKeyVector().get());
            VectorHelper::ExpandElementVector(resKeys, resKeys->GetTypeId(),
                static_cast<int32_t>(resStartOffset + mapEntryCount));
            BaseVector *srcKeySlice = srcMap->GetKeyVector()->Slice(
                static_cast<int>(srcStartOffset), static_cast<int>(mapEntryCount));
            VectorHelper::AppendVector(resKeys, static_cast<int32_t>(resStartOffset),
                srcKeySlice, static_cast<int32_t>(mapEntryCount));
            delete srcKeySlice;

            BaseVector *resValues = const_cast<BaseVector *>(resMap->GetValueVector().get());
            VectorHelper::ExpandElementVector(resValues, resValues->GetTypeId(),
                static_cast<int32_t>(resStartOffset + mapEntryCount));
            BaseVector *srcValSlice = srcMap->GetValueVector()->Slice(
                static_cast<int>(srcStartOffset), static_cast<int>(mapEntryCount));
            VectorHelper::AppendVector(resValues, static_cast<int32_t>(resStartOffset),
                srcValSlice, static_cast<int32_t>(mapEntryCount));
            delete srcValSlice;
        }
        resMap->SetSize(row, static_cast<int32_t>(mapEntryCount));
    }

    void CopyRowValue(BaseVector *source, BaseVector *result, int32_t row) const
    {
        auto *srcRow = static_cast<RowVector *>(source);
        auto *resRow = static_cast<RowVector *>(result);

        for (int32_t c = 0; c < srcRow->ChildSize(); ++c) {
            BaseVector *srcChild = srcRow->ChildAt(c).get();
            BaseVector *resChild = resRow->ChildAt(c).get();
            if (srcChild->IsNull(row)) {
                resChild->SetNull(row);
            } else {
                VectorHelper::CopyValue(srcChild, row, resChild, row);
            }
        }
    }
};
}
