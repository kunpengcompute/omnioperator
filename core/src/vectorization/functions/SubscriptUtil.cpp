/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: visitor class for expressions
 */

#include "SubscriptUtil.h"
#include "vector/vector_copy.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

namespace {
BaseVector *ProjectArrayStructField(BaseVector *elements, const DataTypePtr &fieldType, int32_t fieldOrdinal,
    int32_t rowCount, int32_t *positions)
{
    auto *structs = dynamic_cast<RowVector *>(elements);
    OMNI_CHECK(structs != nullptr, "get_struct_field expects a row vector");
    OMNI_CHECK(fieldOrdinal < structs->ChildSize(), "get_struct_field ordinal out of range");
    auto *child = structs->ChildAt(fieldOrdinal).get();

    const bool batchCopy = child->GetEncoding() != OMNI_ENCODING_CONST;
    std::vector<copy::RowReference> selected(batchCopy ? rowCount : 0);
    for (int32_t row = 0; row < rowCount; ++row) {
        auto &position = positions[row];
        if (position >= 0 && structs->IsNull(position)) {
            position = -1;
        }
        if (batchCopy) {
            selected[row] = position < 0 ? copy::RowReference{copy::NULL_SOURCE, 0}
                                         : copy::RowReference{0, position};
        }
    }
    if (batchCopy) {
        auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(fieldType.get(), rowCount));
        if (copy::TryAppendRows({child}, selected, result.get())) {
            return result.release();
        }
    }
    // Unsupported layouts still materialize only the requested field.
    return ProjectArrayElements(positions, rowCount, child, fieldType, true);
}

template <bool oneBased, typename Index>
BaseVector *ProjectArraySubscript(ArrayVector *array, BaseVector *indices, const DataTypePtr &outputType,
    int32_t fieldOrdinal)
{
    const auto rowCount = array->GetSize();
    if (rowCount == 0) {
        return ProjectArraySubscriptPositions(nullptr, nullptr, 0, outputType, fieldOrdinal);
    }
    int32_t positions[rowCount];
    memset(positions, -1, sizeof(positions));
    SelectivityVector rows(rowCount);
    rows.setFromBitsNegate(reinterpret_cast<uint64_t *>(unsafe::UnsafeBaseVector::GetNulls(array)), rowCount);
    const auto *offsets = array->GetOffsets();
    rows.applyToSelected([&](int32_t row) {
        if (indices->IsNull(row)) {
            return;
        }
        int64_t index = VectorHelper::GetValueFromVector<Index>(indices, row);
        auto length = offsets[row + 1] - offsets[row];
        if constexpr (oneBased) {
            if (index == 0) {
                OMNI_THROW("Runtime Error:",
                    "The index 0 is invalid!. An index shall be either < 0 or > 0 (the first element has index 1)");
            }
            index = index > 0 ? index - 1 : length + index;
        }
        if (index >= 0 && index < length) {
            positions[row] = offsets[row] + index;
        }
    });

    return ProjectArraySubscriptPositions(array->GetElementVector().get(), positions, rowCount, outputType, fieldOrdinal);
}
} // namespace

BaseVector *ProjectArraySubscriptPositions(BaseVector *elements, int32_t *positions, int32_t rowCount,
    const DataTypePtr &outputType, int32_t fieldOrdinal)
{
    const auto &resultType = fieldOrdinal < 0 ? outputType :
        static_cast<const RowType &>(*outputType).childAt(fieldOrdinal);
    if (rowCount == 0) {
        return VectorHelper::CreateComplexVector(resultType.get(), 0);
    }
    if (elements == nullptr || elements->GetSize() == 0) {
        auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(resultType.get(), rowCount));
        for (int32_t row = 0; row < rowCount; ++row) {
            VectorHelper::SetNull(result.get(), row);
        }
        return result.release();
    }
    if (fieldOrdinal >= 0) {
        return ProjectArrayStructField(elements, resultType, fieldOrdinal, rowCount, positions);
    }
    return ProjectArrayElements(positions, rowCount, elements, outputType);
}

BaseVector *ApplyArraySubscript(BaseVector *array, BaseVector *indices, const DataTypePtr &outputType,
    bool oneBased, int32_t fieldOrdinal)
{
    auto *arrays = static_cast<ArrayVector *>(array);
    if (indices->GetTypeId() == OMNI_INT) {
        return oneBased ? ProjectArraySubscript<true, int32_t>(arrays, indices, outputType, fieldOrdinal)
                        : ProjectArraySubscript<false, int32_t>(arrays, indices, outputType, fieldOrdinal);
    }
    if (oneBased && indices->GetTypeId() == OMNI_LONG) {
        return ProjectArraySubscript<true, int64_t>(arrays, indices, outputType, fieldOrdinal);
    }
    OMNI_THROW("Unsupported type for element_at index {}", std::to_string(indices->GetTypeId()));
}

/// Decode arguments and transform result into a dictionaryVector where the
/// dictionary maintains a mapping from a given row to the index of the input
/// map value vector. This allows us to ensure that element_at is zero-copy.
template <DataTypeId kind>
BaseVector *ApplyMapTyped(const SelectivityVector &rows, BaseVector *mapArg, BaseVector *indexArg,
    ExecutionContext *context)
{
    using KeyType = typename NativeType<kind>::type;
    auto mapVector = reinterpret_cast<MapVector *>(mapArg);
    auto rowSize = mapArg->GetSize();

    // Current element_at(map, key) registration only uses string keys. For
    // safety and simplicity we materialize a new flat vector instead of a
    // dictionary; correctness is preferred over zero-copy here.
    if (indexArg->GetEncoding() == OMNI_ENCODING_CONST) {
        if constexpr (kind == OMNI_VARCHAR || kind == OMNI_CHAR) {
            auto constKeyVector = dynamic_cast<ConstVector<std::string_view> *>(indexArg);
            auto key = constKeyVector->GetConstValue();
            auto keyVector = dynamic_cast<Vector<LargeStringContainer<KeyType>> *>(mapVector->GetKeyVector().get());
            auto valueVector = mapVector->GetValueVector().get();
            auto valueTypeId = valueVector->GetTypeId();
            auto offsets = mapVector->GetOffsets();

            // Create output flat vector of map value type.
            auto *outVec = VectorHelper::CreateVector(OMNI_FLAT, static_cast<int32_t>(valueTypeId), rowSize);

            for (int32_t row = 0; row < rowSize; ++row) {
                int32_t start = offsets[row];
                int32_t end = offsets[row + 1];
                int32_t foundIndex = -1;
                for (int32_t i = start; i < end; ++i) {
                    if (keyVector->GetValue(i) == key) {
                        foundIndex = i;
                        break;
                    }
                }
                if (foundIndex >= 0) {
                    VectorHelper::CopyValue(valueVector, foundIndex, outVec, row);
                } else {
                    outVec->SetNull(row);
                }
            }
            return outVec;
        } else {
            OMNI_THROW("ApplyMapTyped Error:", "Not support Key type!");
        }
    }

    OMNI_THROW("ApplyMapTyped Error:", "Not support Key type!");
}

BaseVector *SubscriptImpl::applyMap(const SelectivityVector &rows, std::vector<BaseVector *> &args,
    ExecutionContext *context) const
{
    auto mapArg = args[1];
    auto indexArg = args[0];

    // Ensure map key type and second argument are the same.
    if (indexArg->GetTypeId() != OMNI_ARRAY) {
        return DYNAMIC_TYPE_DISPATCH(ApplyMapTyped, indexArg->GetTypeId(), rows, mapArg, indexArg, context);
    } else {
        // We use applyMapComplexType when the key type is complex, but also when it
        // provides custom comparison operators because the main difference between
        // applyMapComplexType and applyTyped is that applyMapComplexType calls the
        // Vector's equalValueAt method, which calls the Types custom comparison
        // operator internally.
        OMNI_THROW("ApplyMapTyped Error:", "Not support Key type!");
    }
}
}
