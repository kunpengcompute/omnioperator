/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: ArrayConstructor function implementation
 */

#include "ArrayConstructorFunction.h"
#include "ComplexVectorGather.h"
#include "vector/vector_helper.h"
#include "vector/unsafe_vector.h"
#include <algorithm>

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::op;

bool ArrayConstructorFunction::IsValueNull(BaseVector *vec, int32_t row)
{
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        return vec->IsNull(0);
    }
    return vec->IsNull(row);
}

template <typename T>
T ArrayConstructorFunction::GetValue(BaseVector *vec, int32_t row)
{
    // Arguments can arrive dictionary-encoded (the native ORC reader dictionary-encodes low-cardinality
    // columns). Reading the raw value buffer of such a vector yields dictionary indexes instead of the real
    // values, and that buffer is null for container vectors, so resolve the value through the encoding.
    return VectorHelper::GetValueFromVector<T>(vec, row);
}

std::string_view ArrayConstructorFunction::GetStringValue(BaseVector *vec, int32_t row)
{
    if (vec->GetEncoding() == OMNI_ENCODING_CONST) {
        auto *constVec = dynamic_cast<ConstVector<std::string_view> *>(vec);
        if (constVec != nullptr) {
            return constVec->GetConstValue();
        }
        return std::string_view();
    }
    if (vec->GetEncoding() == OMNI_DICTIONARY) {
        // Dictionary-encoded varchar produced by e.g. the native ORC reader.
        // dynamic_cast<Vector<LargeStringContainer<...>>*> on it returns nullptr
        // and would otherwise silently produce empty strings.
        using DictVarcharVector = Vector<DictionaryContainer<std::string_view, LargeStringContainer>>;
        auto *dictVec = dynamic_cast<DictVarcharVector *>(vec);
        if (dictVec != nullptr) {
            return dictVec->GetValue(row);
        }
        return std::string_view();
    }
    using VarcharVector = Vector<LargeStringContainer<std::string_view>>;
    auto *varcharVec = dynamic_cast<VarcharVector *>(vec);
    if (varcharVec != nullptr) {
        return varcharVec->GetValue(row);
    }
    return std::string_view();
}

void ArrayConstructorFunction::ApplyBorrowed(std::stack<BaseVector *> &args, const DataTypePtr &outputType,
    BaseVector *&result, ExecutionContext *context) const
{
    std::vector<BaseVector *> argVectors;
    auto paramNums = context->getInputParamsNUms();
    while (!args.empty() && (paramNums-- > 0)) {
        argVectors.push_back(args.top());
        args.pop();
    }
    std::reverse(argVectors.begin(), argVectors.end());

    int32_t rowSize = context->GetResultRowSize();

    if (argVectors.empty()) {
        ConstructEmptyArray(result, rowSize);
        return;
    }

    DataTypeId elementTypeId = argVectors[0]->GetTypeId();

    switch (elementTypeId) {
        case OMNI_BYTE:
            ConstructArray<int8_t>(argVectors, result, rowSize, elementTypeId);
            break;
        case OMNI_SHORT:
            ConstructArray<int16_t>(argVectors, result, rowSize, elementTypeId);
            break;
        case OMNI_INT:
        case OMNI_DATE32:
            ConstructArray<int32_t>(argVectors, result, rowSize, elementTypeId);
            break;
        case OMNI_LONG:
        case OMNI_TIMESTAMP:
        case OMNI_DECIMAL64:
            ConstructArray<int64_t>(argVectors, result, rowSize, elementTypeId);
            break;
        case OMNI_FLOAT:
            ConstructArray<float>(argVectors, result, rowSize, elementTypeId);
            break;
        case OMNI_DOUBLE:
            ConstructArray<double>(argVectors, result, rowSize, elementTypeId);
            break;
        case OMNI_BOOLEAN:
            ConstructArray<bool>(argVectors, result, rowSize, elementTypeId);
            break;
        case OMNI_DECIMAL128:
            ConstructArray<Decimal128>(argVectors, result, rowSize, elementTypeId);
            break;
        case OMNI_VARCHAR:
        case OMNI_CHAR:
        case OMNI_VARBINARY:
            ConstructArrayVarchar(argVectors, result, rowSize);
            break;
        case OMNI_ARRAY:
            ConstructArrayNested(argVectors, result, rowSize, outputType);
            break;
        case OMNI_MAP:
            ConstructArrayMap(argVectors, result, rowSize, outputType);
            break;
        case OMNI_ROW:
            ConstructArrayStruct(argVectors, result, rowSize);
            break;
        default:
            OMNI_THROW("ArrayConstructorFunction Error:",
                "Unsupported element type: " + std::to_string(elementTypeId));
    }

}

template <typename T>
void ArrayConstructorFunction::ConstructArray(const std::vector<BaseVector *> &argVectors, BaseVector *&result,
    int32_t rowSize, DataTypeId elementTypeId) const
{
    size_t numArgs = argVectors.size();
    int64_t totalElements = static_cast<int64_t>(rowSize) * static_cast<int64_t>(numArgs);

    auto resultElementVec = std::shared_ptr<BaseVector>(
        VectorHelper::CreateFlatVector(static_cast<int32_t>(elementTypeId), static_cast<int32_t>(totalElements)));
    auto *typedResultElementVec = dynamic_cast<Vector<T> *>(resultElementVec.get());
    if (!typedResultElementVec) {
        OMNI_THROW("ArrayConstructorFunction Error:", "Failed to create result element vector");
    }

    auto *arrayResult = new ArrayVector(rowSize, resultElementVec);
    if (numArgs == 1 && argVectors[0]->GetEncoding() == OMNI_ENCODING_CONST) {
        // Keep flat element encoding for existing array consumers, but fill a literal
        // such as array(0) in one pass rather than reading the same argument per row.
        if (IsValueNull(argVectors[0], 0)) {
            typedResultElementVec->SetNulls(0, true, rowSize);
        } else if (rowSize > 0) {
            std::fill_n(unsafe::UnsafeVector::GetRawValues(typedResultElementVec), rowSize,
                GetValue<T>(argVectors[0], 0));
        }
        for (int32_t row = 0; row < rowSize; ++row) {
            arrayResult->SetOffset(row + 1, row + 1);
        }
        result = arrayResult;
        return;
    }
    int64_t offset = 0;

    for (int32_t row = 0; row < rowSize; ++row) {
        arrayResult->SetOffset(row, static_cast<int32_t>(offset));

        for (size_t argIdx = 0; argIdx < numArgs; ++argIdx) {
            if (IsValueNull(argVectors[argIdx], row)) {
                typedResultElementVec->SetNull(static_cast<int32_t>(offset));
            } else {
                T value = GetValue<T>(argVectors[argIdx], row);
                typedResultElementVec->SetValue(static_cast<int32_t>(offset), value);
            }
            offset++;
        }

        arrayResult->SetOffset(row + 1, static_cast<int32_t>(offset));
    }

    result = arrayResult;
}

void ArrayConstructorFunction::ConstructArrayVarchar(const std::vector<BaseVector *> &argVectors,
    BaseVector *&result, int32_t rowSize) const
{
    using VarcharVector = Vector<LargeStringContainer<std::string_view>>;

    size_t numArgs = argVectors.size();
    int64_t totalElements = static_cast<int64_t>(rowSize) * static_cast<int64_t>(numArgs);

    auto resultElementVec = std::shared_ptr<BaseVector>(
        new VarcharVector(static_cast<int32_t>(totalElements)));
    auto *typedResultElementVec = dynamic_cast<VarcharVector *>(resultElementVec.get());
    if (!typedResultElementVec) {
        OMNI_THROW("ArrayConstructorFunction Error:", "Failed to create result varchar vector");
    }

    auto *arrayResult = new ArrayVector(rowSize, resultElementVec);
    int64_t offset = 0;

    for (int32_t row = 0; row < rowSize; ++row) {
        arrayResult->SetOffset(row, static_cast<int32_t>(offset));

        for (size_t argIdx = 0; argIdx < numArgs; ++argIdx) {
            if (IsValueNull(argVectors[argIdx], row)) {
                typedResultElementVec->SetNull(static_cast<int32_t>(offset));
            } else {
                std::string_view value = GetStringValue(argVectors[argIdx], row);
                typedResultElementVec->SetValue(static_cast<int32_t>(offset), value);
            }
            offset++;
        }

        arrayResult->SetOffset(row + 1, static_cast<int32_t>(offset));
    }

    result = arrayResult;
}

void ArrayConstructorFunction::ConstructArrayNested(const std::vector<BaseVector *> &argVectors,
    BaseVector *&result, int32_t rowSize, const DataTypePtr &outputType) const
{
    size_t numArgs = argVectors.size();
    int64_t totalMiddleElements = static_cast<int64_t>(rowSize) * static_cast<int64_t>(numArgs);
    OMNI_CHECK(rowSize >= 0 && totalMiddleElements <= std::numeric_limits<int32_t>::max(),
        "Array constructor result exceeds vector capacity");
    auto arrayType = std::dynamic_pointer_cast<ArrayType>(outputType);
    // Some callers only carry the top-level ARRAY id. Infer the nested element
    // type from the first input in that case; the vector itself is the source
    // of truth for complex child types at this stage.
    if (!arrayType || arrayType->ElementType()->GetId() != OMNI_ARRAY) {
        auto *firstArray = dynamic_cast<ArrayVector *>(argVectors[0]);
        OMNI_CHECK(firstArray && firstArray->GetElementVector(),
            "Nested array constructor expects an array element vector");
        auto innerElementType = std::make_shared<DataType>(firstArray->GetElementVector()->GetTypeId());
        auto inferredNestedType = std::make_shared<ArrayType>(innerElementType);
        arrayType = std::make_shared<ArrayType>(inferredNestedType);
    }
    std::vector<SelectedComplexValue> selected;
    selected.reserve(totalMiddleElements);
    for (int32_t row = 0; row < rowSize; ++row) {
        for (auto *argument : argVectors) {
            OMNI_CHECK(dynamic_cast<ArrayVector *>(argument), "Nested array constructor expects array arguments");
            selected.emplace_back(argument, row);
        }
    }
    auto middle = std::shared_ptr<BaseVector>(GatherComplexValues(selected, arrayType->ElementType()));
    auto outer = std::make_unique<ArrayVector>(rowSize, middle);
    for (int32_t row = 0; row <= rowSize; ++row) {
        outer->SetOffset(row, static_cast<int32_t>(row * numArgs));
    }
    result = outer.release();
}

void ArrayConstructorFunction::ConstructArrayMap(const std::vector<BaseVector *> &argVectors,
    BaseVector *&result, int32_t rowSize, const DataTypePtr &outputType) const
{
    size_t numArgs = argVectors.size();
    auto arrayType = std::dynamic_pointer_cast<ArrayType>(outputType);
    OMNI_CHECK(rowSize >= 0 && static_cast<int64_t>(rowSize) * static_cast<int64_t>(numArgs) <=
            std::numeric_limits<int32_t>::max(), "Array constructor result exceeds vector capacity");
    OMNI_CHECK(arrayType && arrayType->ElementType()->GetId() == OMNI_MAP,
        "Map array constructor requires ARRAY<MAP<...>> output type");
    std::vector<SelectedComplexValue> selected;
    selected.reserve(static_cast<size_t>(rowSize) * numArgs);
    for (int32_t row = 0; row < rowSize; ++row) {
        for (auto *argument : argVectors) {
            OMNI_CHECK(dynamic_cast<MapVector *>(argument), "Map array constructor expects map arguments");
            selected.emplace_back(argument, row);
        }
    }
    auto middle = std::shared_ptr<BaseVector>(GatherComplexValues(selected, arrayType->ElementType()));
    auto outer = std::make_unique<ArrayVector>(rowSize, middle);
    for (int32_t row = 0; row <= rowSize; ++row) {
        outer->SetOffset(row, static_cast<int32_t>(row * numArgs));
    }
    result = outer.release();
}

BaseVector* ArrayConstructorFunction::CreateVectorLike(BaseVector* source, int32_t size)
{
    auto encoding = source->GetEncoding();
    if (encoding == OMNI_ENCODING_STRUCT) {
        auto* srcRow = dynamic_cast<RowVector*>(source);
        std::vector<std::shared_ptr<BaseVector>> children;
        for (int32_t c = 0; c < srcRow->ChildSize(); ++c) {
            children.push_back(std::shared_ptr<BaseVector>(
                CreateVectorLike(srcRow->ChildAt(c).get(), size)));
        }
        return new RowVector(size, children);
    } else if (encoding == OMNI_ENCODING_ARRAY) {
        auto* srcArray = dynamic_cast<ArrayVector*>(source);
        auto elemChild = std::shared_ptr<BaseVector>(
            CreateVectorLike(srcArray->GetElementVector().get(), 0));
        return new ArrayVector(size, elemChild);
    } else if (encoding == OMNI_ENCODING_MAP) {
        auto* srcMap = dynamic_cast<MapVector*>(source);
        auto keyChild = std::shared_ptr<BaseVector>(
            CreateVectorLike(srcMap->GetKeyVector().get(), 0));
        auto valueChild = std::shared_ptr<BaseVector>(
            CreateVectorLike(srcMap->GetValueVector().get(), 0));
        return new MapVector(size, keyChild, valueChild);
    } else {
        return VectorHelper::CreateVector(OMNI_FLAT, source->GetTypeId(), size);
    }
}

void ArrayConstructorFunction::ConstructArrayStruct(const std::vector<BaseVector *> &argVectors,
    BaseVector *&result, int32_t rowSize) const
{
    size_t numArgs = argVectors.size();
    int64_t totalElements = static_cast<int64_t>(rowSize) * static_cast<int64_t>(numArgs);

    RowVector *firstRowArg = nullptr;
    for (size_t argIdx = 0; argIdx < numArgs; ++argIdx) {
        firstRowArg = dynamic_cast<RowVector *>(argVectors[argIdx]);
        if (firstRowArg) break;
    }
    if (!firstRowArg) {
        OMNI_THROW("ArrayConstructorFunction Error:",
            "Expected RowVector for struct array construction");
    }

    auto* elementRow = dynamic_cast<RowVector*>(
        CreateVectorLike(firstRowArg, static_cast<int32_t>(totalElements)));
    auto elementRowVec = std::shared_ptr<BaseVector>(elementRow);

    auto *outerArrayResult = new ArrayVector(rowSize, elementRowVec);
    int64_t offset = 0;

    for (int32_t row = 0; row < rowSize; ++row) {
        outerArrayResult->SetOffset(row, static_cast<int32_t>(offset));
        for (size_t argIdx = 0; argIdx < numArgs; ++argIdx) {
            int32_t elemIdx = static_cast<int32_t>(offset);
            if (IsValueNull(argVectors[argIdx], row)) {
                elementRow->SetNull(elemIdx);
                for (int32_t c = 0; c < elementRow->ChildSize(); ++c) {
                    elementRow->ChildAt(c)->SetNull(elemIdx);
                }
            } else {
                auto *srcRow = dynamic_cast<RowVector*>(argVectors[argIdx]);
                if (!srcRow) {
                    elementRow->SetNull(elemIdx);
                    for (int32_t c = 0; c < elementRow->ChildSize(); ++c) {
                        elementRow->ChildAt(c)->SetNull(elemIdx);
                    }
                } else {
                    elementRow->SetNotNull(elemIdx);
                    for (int32_t c = 0; c < firstRowArg->ChildSize(); ++c) {
                        if (srcRow->ChildAt(c)->IsNull(row)) {
                            elementRow->ChildAt(c)->SetNull(elemIdx);
                        } else {
                            elementRow->ChildAt(c)->SetNotNull(elemIdx);
                            VectorHelper::CopyValue(
                                srcRow->ChildAt(c).get(), row,
                                elementRow->ChildAt(c).get(), elemIdx);
                        }
                    }
                }
            }
            offset++;
        }
        outerArrayResult->SetOffset(row + 1, static_cast<int32_t>(offset));
    }

    result = outerArrayResult;
}

void ArrayConstructorFunction::ConstructEmptyArray(BaseVector *&result, int32_t rowSize) const
{
    auto resultElementVec = std::shared_ptr<BaseVector>(
        VectorHelper::CreateFlatVector(static_cast<int32_t>(OMNI_INT), 0));
    auto *arrayResult = new ArrayVector(rowSize, resultElementVec);

    for (int32_t row = 0; row <= rowSize; ++row) {
        arrayResult->SetOffset(row, 0);
    }

    result = arrayResult;
}

std::shared_ptr<VectorFunction> makeArrayConstructor(const std::string &name,
    const std::vector<DataTypeId> &inputArgs, const config::QueryConfig &)
{
    return std::make_shared<ArrayConstructorFunction>();
}

std::vector<std::shared_ptr<codegen::FunctionSignature>> ArrayConstructorSignatures()
{
    std::vector<std::shared_ptr<codegen::FunctionSignature>> signatures;

    std::vector<DataTypeId> supportedTypes = {
        OMNI_BOOLEAN,
        OMNI_BYTE,
        OMNI_SHORT,
        OMNI_INT,
        OMNI_LONG,
        OMNI_FLOAT,
        OMNI_DOUBLE,
        OMNI_VARCHAR,
        OMNI_CHAR,
        OMNI_DATE32,
        OMNI_TIMESTAMP,
        OMNI_DECIMAL64,
        OMNI_DECIMAL128,
        OMNI_VARBINARY,
        OMNI_ARRAY,
        OMNI_MAP,
        OMNI_ROW
    };

    for (const auto &typeId : supportedTypes) {
        signatures.emplace_back(
            codegen::FunctionSignature::Variadic("array", typeId, OMNI_ARRAY, 1));
    }

    return signatures;
}

template void ArrayConstructorFunction::ConstructArray<int8_t>(const std::vector<BaseVector *> &,
    BaseVector *&, int32_t, DataTypeId) const;
template void ArrayConstructorFunction::ConstructArray<int16_t>(const std::vector<BaseVector *> &,
    BaseVector *&, int32_t, DataTypeId) const;
template void ArrayConstructorFunction::ConstructArray<int32_t>(const std::vector<BaseVector *> &,
    BaseVector *&, int32_t, DataTypeId) const;
template void ArrayConstructorFunction::ConstructArray<int64_t>(const std::vector<BaseVector *> &,
    BaseVector *&, int32_t, DataTypeId) const;
template void ArrayConstructorFunction::ConstructArray<float>(const std::vector<BaseVector *> &,
    BaseVector *&, int32_t, DataTypeId) const;
template void ArrayConstructorFunction::ConstructArray<double>(const std::vector<BaseVector *> &,
    BaseVector *&, int32_t, DataTypeId) const;
template void ArrayConstructorFunction::ConstructArray<bool>(const std::vector<BaseVector *> &,
    BaseVector *&, int32_t, DataTypeId) const;
template void ArrayConstructorFunction::ConstructArray<Decimal128>(const std::vector<BaseVector *> &,
    BaseVector *&, int32_t, DataTypeId) const;

template int8_t ArrayConstructorFunction::GetValue<int8_t>(BaseVector *, int32_t);
template int16_t ArrayConstructorFunction::GetValue<int16_t>(BaseVector *, int32_t);
template int32_t ArrayConstructorFunction::GetValue<int32_t>(BaseVector *, int32_t);
template int64_t ArrayConstructorFunction::GetValue<int64_t>(BaseVector *, int32_t);
template float ArrayConstructorFunction::GetValue<float>(BaseVector *, int32_t);
template double ArrayConstructorFunction::GetValue<double>(BaseVector *, int32_t);
template bool ArrayConstructorFunction::GetValue<bool>(BaseVector *, int32_t);
template Decimal128 ArrayConstructorFunction::GetValue<Decimal128>(BaseVector *, int32_t);

} // namespace omniruntime::vectorization
