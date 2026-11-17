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
#include <utility>
#include <vector>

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
        if (typeId == OMNI_ARRAY || typeId == OMNI_MAP || typeId == OMNI_ROW) {
            std::vector<SelectedValue> selected;
            selected.reserve(size);
            for (int32_t row = 0; row < size; ++row) {
                auto conditionRow = condVec->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row;
                auto *source = !condVec->IsNull(conditionRow) &&
                    VectorHelper::GetValueFromVector<bool>(condVec, row) ? trueVec : falseVec;
                selected.emplace_back(source, row);
            }
            auto selectedType = outputType;
            if (typeId == OMNI_MAP && dynamic_cast<MapType *>(selectedType.get()) == nullptr) {
                auto *map = static_cast<MapVector *>(trueVec);
                selectedType = std::make_shared<MapType>(
                    std::make_shared<DataType>(map->GetKeyVector()->GetTypeId()),
                    std::make_shared<DataType>(map->GetValueVector()->GetTypeId()));
            } else if (typeId == OMNI_ARRAY && dynamic_cast<ArrayType *>(selectedType.get()) == nullptr) {
                auto *array = static_cast<ArrayVector *>(trueVec);
                selectedType = std::make_shared<ArrayType>(
                    std::make_shared<DataType>(array->GetElementVector()->GetTypeId()));
            } else if (typeId == OMNI_ROW && dynamic_cast<RowType *>(selectedType.get()) == nullptr) {
                auto *row = static_cast<RowVector *>(trueVec);
                std::vector<std::shared_ptr<DataType>> childTypes;
                childTypes.reserve(row->ChildSize());
                for (int32_t child = 0; child < row->ChildSize(); ++child) {
                    childTypes.emplace_back(std::make_shared<DataType>(row->ChildAt(child)->GetTypeId()));
                }
                selectedType = std::make_shared<RowType>(childTypes);
            }
            result = CopySelectedValues(selected, selectedType);
            return;
        }
        result = VectorHelper::CreateComplexVector(outputType.get(), size);
        for (int32_t row = 0; row < size; ++row) {
            BaseVector* temp = nullptr;
            if (boolVec->IsNull(row)) {
                temp = falseVec;
            } else {
                temp = boolVec->GetValue(row) ? trueVec : falseVec;
            }
            if (temp->IsNull(row)) {
                result->SetNull(row);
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
                default :
                    OMNI_THROW("If expr Error", "Unsupported output type Id:" + std::to_string(typeId));
            }
        }
    }

    // Merge compact branch results in output order, owning all copied values.
    using SelectedValue = std::pair<BaseVector *, int32_t>;

    static BaseVector *CopySelectedValues(const std::vector<SelectedValue> &selected,
        const DataTypePtr &outputType)
    {
        auto size = static_cast<int32_t>(selected.size());
        auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(outputType.get(), size));
        auto typeId = outputType->GetId();
        if (typeId == OMNI_ROW) {
            auto rowType = std::static_pointer_cast<RowType>(outputType);
            auto *target = static_cast<RowVector *>(result.get());
            for (int32_t child = 0; child < rowType->Size(); ++child) {
                std::vector<SelectedValue> children;
                children.reserve(size);
                for (auto [source, position] : selected) {
                    children.emplace_back(source && !source->IsNull(position)
                        ? static_cast<RowVector *>(source)->ChildAt(child).get() : nullptr, position);
                }
                target->ChildAt(child).reset(CopySelectedValues(children, rowType->Type(child)));
            }
        } else if (typeId == OMNI_ARRAY || typeId == OMNI_MAP) {
            std::vector<SelectedValue> children;
            std::vector<SelectedValue> values;
            for (int32_t row = 0; row < size; ++row) {
                auto [source, position] = selected[row];
                if (source && !source->IsNull(position)) {
                    auto *array = typeId == OMNI_ARRAY ? static_cast<ArrayVector *>(source) : nullptr;
                    auto *map = typeId == OMNI_MAP ? static_cast<MapVector *>(source) : nullptr;
                    auto begin = array ? array->GetOffset(position) : map->GetOffset(position);
                    auto length = array ? array->GetSize(position) : map->GetSize(position);
                    if (UNLIKELY(begin < 0 || length < 0 ||
                        length > std::numeric_limits<int32_t>::max() - children.size())) {
                        OMNI_THROW("If expr Error", "Invalid or oversized complex result");
                    }
                    for (int64_t index = begin; index < begin + length; ++index) {
                        children.emplace_back(array ? array->GetElementVector().get() : map->GetKeyVector().get(), index);
                        if (map) {
                            values.emplace_back(map->GetValueVector().get(), index);
                        }
                    }
                }
                if (typeId == OMNI_ARRAY) {
                    static_cast<ArrayVector *>(result.get())->SetOffset(row + 1, children.size());
                } else {
                    static_cast<MapVector *>(result.get())->SetOffset(row + 1, children.size());
                }
            }
            if (typeId == OMNI_ARRAY) {
                auto arrayType = std::static_pointer_cast<ArrayType>(outputType);
                static_cast<ArrayVector *>(result.get())->SetElementVector(
                    std::shared_ptr<BaseVector>(CopySelectedValues(children, arrayType->ElementType())));
            } else {
                auto mapType = std::static_pointer_cast<MapType>(outputType);
                auto *target = static_cast<MapVector *>(result.get());
                target->SetKeyVector(std::shared_ptr<BaseVector>(CopySelectedValues(children, mapType->Key())));
                target->SetValueVector(std::shared_ptr<BaseVector>(CopySelectedValues(values, mapType->Value())));
            }
        }
        // Materialize leaf values so complex results keep flat children across JNI.
        for (int32_t row = 0; row < size; ++row) {
            auto [source, position] = selected[row];
            if (!source || source->IsNull(position)) {
                VectorHelper::SetNull(result.get(), row);
            } else if (typeId != OMNI_ROW && typeId != OMNI_ARRAY && typeId != OMNI_MAP) {
                VectorHelper::CopyValue(source, position, result.get(), row);
            }
        }
        return result.release();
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

};
}
