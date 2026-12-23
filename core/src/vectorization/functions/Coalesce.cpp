/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: Coalesce function implementation for vectorized conditional expressions
 */

#include "Coalesce.h"
#include "vector/vector.h"
#include <algorithm>

namespace omniruntime::vectorization {
    using namespace omniruntime::type;
    using namespace omniruntime::vec;

void CoalesceFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType,
                            BaseVector *&result, ExecutionContext *context) const {
    std::vector<BaseVector *> argVectors;
    argVectors.push_back(args.top());
    args.pop();
    argVectors.push_back(args.top());
    args.pop();
    std::reverse(argVectors.begin(), argVectors.end());
    // Per-task pool is threaded to all CoalesceXxx helpers via DispatchCoalesce.
    DispatchCoalesce(argVectors, outputType, result, context->GetPool());

    for (auto* vec : argVectors) {
        delete vec;
    }
}

void CoalesceFunction::DispatchCoalesce(const std::vector<BaseVector *> &argVectors,
                                        const DataTypePtr &outputType, BaseVector *&result,
                                        omniruntime::mem::OmniTaskMemoryPool *pool) const {
    DataTypeId outputTypeId = outputType->GetId();

    if (TypeUtil::IsStringType(outputTypeId) || outputTypeId == OMNI_STRING_VIEW) {
        CoalesceString(argVectors, result, outputType, pool);
    } else if (outputTypeId == OMNI_BOOLEAN) {
        CoalesceBoolean(argVectors, result, outputType, pool);
    } else if (outputTypeId == OMNI_ARRAY) {
        CoalesceArray(argVectors, result, outputType, pool);
    } else if (outputTypeId == OMNI_MAP) {
        CoalesceMap(argVectors, result, outputType, pool);
    } else if (outputTypeId == OMNI_ROW) {
        CoalesceRow(argVectors, result, outputType, pool);
    } else {
        switch (outputTypeId) {
            case OMNI_BYTE:
                CoalesceNumeric<int8_t>(argVectors, result, outputType, pool);
                break;
            case OMNI_SHORT:
                CoalesceNumeric<int16_t>(argVectors, result, outputType, pool);
                break;
            case OMNI_INT:
            case OMNI_DATE32:
                CoalesceNumeric<int32_t>(argVectors, result, outputType, pool);
                break;
            case OMNI_LONG:
            case OMNI_TIMESTAMP:
            case OMNI_DECIMAL64:
                CoalesceNumeric<int64_t>(argVectors, result, outputType, pool);
                break;
            case OMNI_FLOAT:
                CoalesceNumeric<float>(argVectors, result, outputType, pool);
                break;
            case OMNI_DOUBLE:
                CoalesceNumeric<double>(argVectors, result, outputType, pool);
                break;
            case OMNI_DECIMAL128:
                CoalesceNumeric<Decimal128>(argVectors, result, outputType, pool);
                break;
            default:
                OMNI_THROW("Coalesce function Error",
                        "Unsupported output type: " + TypeUtil::TypeToString(outputTypeId));
        }
    }
}

namespace {
// Resolves an argument's encoding once per batch and hands `fn` a per-row reader, so the row
// loops below contain no virtual calls or encoding switches.
template<typename T, typename Fn>
void WithValueReader(BaseVector *vec, Fn &&fn)
{
    switch (vec->GetEncoding()) {
        case OMNI_FLAT: {
            auto *flat = static_cast<Vector<T> *>(vec);
            fn([flat](int32_t row) { return flat->GetValue(row); });
            return;
        }
        case OMNI_ENCODING_CONST: {
            T value = static_cast<ConstVector<T> *>(vec)->GetConstValue();
            fn([value](int32_t) { return value; });
            return;
        }
        case OMNI_DICTIONARY: {
            auto *dict = static_cast<Vector<DictionaryContainer<T>> *>(vec);
            fn([dict](int32_t row) { return dict->GetValue(row); });
            return;
        }
        default:
            OMNI_THROW("Coalesce function Error", "Unsupported encoding type");
    }
}

// String readers return StringView (by value, inline payload travels with it) for StringView
// inputs and std::string_view for VARCHAR-like inputs.
template<typename Fn>
void WithStringReader(BaseVector *vec, Fn &&fn)
{
    const auto encoding = vec->GetEncoding();
    if (vec->GetTypeId() == OMNI_STRING_VIEW) {
        if (encoding == OMNI_FLAT) {
            auto *flat = static_cast<Vector<StringView> *>(vec);
            fn([flat](int32_t row) { return flat->GetValue(row); });
        } else if (encoding == OMNI_ENCODING_CONST) {
            StringView value = static_cast<ConstVector<StringView> *>(vec)->GetConstValueRef();
            fn([value](int32_t) { return value; });
        } else if (encoding == OMNI_DICTIONARY) {
            auto *dict = static_cast<Vector<DictionaryContainer<StringView>> *>(vec);
            fn([dict](int32_t row) { return dict->GetValue(row); });
        } else {
            OMNI_THROW("Coalesce function Error", "Unsupported encoding type for StringView string");
        }
        return;
    }
    if (!TypeUtil::IsStringType(vec->GetTypeId())) {
        OMNI_THROW("Coalesce function Error",
                   "Unsupported string input type: " + TypeUtil::TypeToString(vec->GetTypeId()));
    }
    if (encoding == OMNI_FLAT) {
        auto *flat = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vec);
        fn([flat](int32_t row) { return flat->GetValue(row); });
    } else if (encoding == OMNI_ENCODING_CONST) {
        std::string_view value = static_cast<ConstVector<std::string_view> *>(vec)->GetConstValue();
        fn([value](int32_t) { return value; });
    } else if (encoding == OMNI_DICTIONARY) {
        auto *dict = static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>> *>(vec);
        fn([dict](int32_t row) { return dict->GetValue(row); });
    } else {
        OMNI_THROW("Coalesce function Error", "Unsupported encoding type for string");
    }
}

ALWAYS_INLINE void PutString(Vector<StringView> *out, int32_t row, const StringView &value)
{
    out->SetValue(row, value);
}

ALWAYS_INLINE void PutString(Vector<StringView> *out, int32_t row, std::string_view value)
{
    out->SetValue(row, StringView(value.data(), static_cast<int32_t>(value.size())));
}

ALWAYS_INLINE void PutString(Vector<LargeStringContainer<std::string_view>> *out, int32_t row,
    const StringView &value)
{
    out->SetValue(row, std::string_view(value.data(), value.size()));
}

ALWAYS_INLINE void PutString(Vector<LargeStringContainer<std::string_view>> *out, int32_t row,
    std::string_view value)
{
    out->SetValue(row, value);
}

// Row loop shared by all scalar outputs: take arg0 when it is not null, else arg1, else NULL.
// arg0 without nulls never consults arg1; arg1 without nulls skips its null check.
template<typename Get0, typename Get1, typename Put, typename PutNull>
ALWAYS_INLINE void CoalesceRows(BaseVector *arg0, BaseVector *arg1, int32_t size, const Get0 &get0,
    const Get1 &get1, const Put &put, const PutNull &putNull)
{
    if (!arg0->HasNull()) {
        for (int32_t row = 0; row < size; ++row) {
            put(row, get0(row));
        }
        return;
    }
    const bool arg1HasNull = arg1->HasNull();
    for (int32_t row = 0; row < size; ++row) {
        if (!arg0->IsNull(row)) {
            put(row, get0(row));
        } else if (!arg1HasNull || !arg1->IsNull(row)) {
            put(row, get1(row));
        } else {
            putNull(row);
        }
    }
}

// StringView output whose non-inline values all come from a flat StringView arg0 can share
// arg0's string arena instead of copying payload bytes (same model as CopyPositions). arg1
// values used for null arg0 rows must then be inline; otherwise the caller copies.
template<typename Get1>
bool CanShareFirstArena(BaseVector *arg0, BaseVector *arg1, int32_t size, const Get1 &get1)
{
    if (!arg0->HasNull()) {
        return true;
    }
    const bool arg1HasNull = arg1->HasNull();
    for (int32_t row = 0; row < size; ++row) {
        if (arg0->IsNull(row) && (!arg1HasNull || !arg1->IsNull(row))) {
            const StringView value = get1(row);
            if (!value.isInline()) {
                return false;
            }
        }
    }
    return true;
}
}

template<typename T>
void CoalesceFunction::CoalesceNumeric(const std::vector<BaseVector *> &argVectors,
                                       BaseVector *&result, const DataTypePtr &outputType,
        omniruntime::mem::OmniTaskMemoryPool *pool) const {
    auto size = argVectors[0]->GetSize();
    result = VectorHelper::CreateFlatVector(pool, outputType->GetId(), size);
    auto *out = static_cast<Vector<T> *>(result);
    auto put = [out](int32_t row, T value) { out->SetValue(row, value); };
    auto putNull = [out](int32_t row) { out->SetNull(row); };
    WithValueReader<T>(argVectors[0], [&](auto get0) {
        WithValueReader<T>(argVectors[1], [&](auto get1) {
            CoalesceRows(argVectors[0], argVectors[1], size, get0, get1, put, putNull);
        });
    });
}

void CoalesceFunction::CoalesceString(const std::vector<BaseVector *> &argVectors,
                                     BaseVector *&result, const DataTypePtr &outputType,
        omniruntime::mem::OmniTaskMemoryPool *pool) const {
    auto size = argVectors[0]->GetSize();
    BaseVector *arg0 = argVectors[0];
    BaseVector *arg1 = argVectors[1];

    if (outputType->GetId() == OMNI_STRING_VIEW && arg0->GetTypeId() == OMNI_STRING_VIEW &&
        arg0->GetEncoding() == OMNI_FLAT && arg1->GetTypeId() == OMNI_STRING_VIEW) {
        auto *src0 = static_cast<Vector<StringView> *>(arg0);
        bool shared = false;
        WithStringReader(arg1, [&](auto get1) {
            if constexpr (std::is_same_v<decltype(get1(0)), StringView>) {
                if (!CanShareFirstArena(arg0, arg1, size, get1)) {
                    return;
                }
                auto *out = new Vector<StringView>(size, *src0);
                result = out;
                shared = true;
                auto put = [out](int32_t row, const StringView &value) { out->SetNoCopy(row, value); };
                auto putNull = [out](int32_t row) { out->SetNull(row); };
                auto get0 = [src0](int32_t row) { return src0->GetValue(row); };
                CoalesceRows(arg0, arg1, size, get0, get1, put, putNull);
            }
        });
        if (shared) {
            return;
        }
    }

    result = VectorHelper::CreateFlatVector(pool, outputType->GetId(), size);
    auto run = [&](auto *out) {
        auto put = [out](int32_t row, const auto &value) { PutString(out, row, value); };
        auto putNull = [out](int32_t row) { out->SetNull(row); };
        WithStringReader(arg0, [&](auto get0) {
            WithStringReader(arg1, [&](auto get1) {
                CoalesceRows(arg0, arg1, size, get0, get1, put, putNull);
            });
        });
    };
    if (outputType->GetId() == OMNI_STRING_VIEW) {
        run(static_cast<Vector<StringView> *>(result));
    } else {
        run(static_cast<Vector<LargeStringContainer<std::string_view>> *>(result));
    }
}

void CoalesceFunction::CoalesceBoolean(const std::vector<BaseVector *> &argVectors,
                                      BaseVector *&result, const DataTypePtr &outputType,
        omniruntime::mem::OmniTaskMemoryPool *pool) const {
    CoalesceNumeric<bool>(argVectors, result, outputType, pool);
}

void CoalesceFunction::CoalesceArray(const std::vector<BaseVector *> &argVectors,
                                     BaseVector *&result, const DataTypePtr &outputType,
        omniruntime::mem::OmniTaskMemoryPool *pool) const {
    auto size = argVectors[0]->GetSize();

    result = VectorHelper::CreateComplexVector(pool, outputType.get(), size);
    auto *resultArray = static_cast<ArrayVector *>(result);

    for (int32_t row = 0; row < size; ++row) {
        bool found = false;
        for (size_t argIdx = 0; argIdx < argVectors.size(); ++argIdx) {
            if (!argVectors[argIdx]->IsNull(row)) {
                auto *srcArray = static_cast<ArrayVector *>(argVectors[argIdx]);
                BaseVector *elemSlice = srcArray->GetValue(row);
                resultArray->SetValue(row, elemSlice);
                delete elemSlice;
                found = true;
                break;
            }
        }
        if (!found) {
            resultArray->SetNull(row);
        }
    }
}

void CoalesceFunction::CoalesceMap(const std::vector<BaseVector *> &argVectors,
                                   BaseVector *&result, const DataTypePtr &outputType,
        omniruntime::mem::OmniTaskMemoryPool *pool) const {
    auto size = argVectors[0]->GetSize();
    std::vector<int32_t> sourceIdx(size, -1);
    for (int32_t row = 0; row < size; ++row) {
        for (size_t argIdx = 0; argIdx < argVectors.size(); ++argIdx) {
            if (!argVectors[argIdx]->IsNull(row)) {
                sourceIdx[row] = static_cast<int32_t>(argIdx);
                break;
            }
        }
    }

    auto *firstSrcMap = static_cast<MapVector *>(argVectors[0]);

    result = VectorHelper::CreateComplexVector(pool, outputType.get(), size);
    auto *resultMap = static_cast<MapVector *>(result);

    int64_t totalElements = 0;

    for (int32_t row = 0; row < size; ++row) {
        if (sourceIdx[row] < 0) {
            resultMap->SetNull(row);
            continue;
        }

        auto *srcMap = static_cast<MapVector *>(argVectors[sourceIdx[row]]);
        int64_t mapEntryCount = srcMap->GetSize(row);
        int64_t srcStartOffset = srcMap->GetOffset(row);

        if (mapEntryCount > 0) {
            auto keyVec = resultMap->GetKeyVector();
            auto valVec = resultMap->GetValueVector();

            BaseVector *keySlice = srcMap->GetKeyVector()->Slice(srcStartOffset, mapEntryCount);
            BaseVector *valSlice = srcMap->GetValueVector()->Slice(srcStartOffset, mapEntryCount);

            VectorHelper::ExpandElementVector(keyVec.get(), keyVec->GetTypeId(),
                                              totalElements + mapEntryCount);
            VectorHelper::AppendVector(keyVec.get(), totalElements,
                                       keySlice,
                                       static_cast<int32_t>(mapEntryCount));

            VectorHelper::ExpandElementVector(valVec.get(), valVec->GetTypeId(),
                                              totalElements + mapEntryCount);
            VectorHelper::AppendVector(valVec.get(), totalElements,
                                       valSlice,
                                       static_cast<int32_t>(mapEntryCount));

            delete keySlice;
            delete valSlice;
        }

        resultMap->SetSize(row, static_cast<int32_t>(mapEntryCount));
        totalElements += mapEntryCount;
    }
}

void CoalesceFunction::CoalesceRow(const std::vector<BaseVector *> &argVectors,
                                   BaseVector *&result, const DataTypePtr &outputType,
        omniruntime::mem::OmniTaskMemoryPool *pool) const {
    auto size = argVectors[0]->GetSize();

    std::vector<int32_t> sourceIdx(size, -1);
    for (int32_t row = 0; row < size; ++row) {
        for (size_t argIdx = 0; argIdx < argVectors.size(); ++argIdx) {
            if (!argVectors[argIdx]->IsNull(row)) {
                sourceIdx[row] = static_cast<int32_t>(argIdx);
                break;
            }
        }
    }

    result = VectorHelper::CreateComplexVector(pool, outputType.get(), size);
    auto *resultRow = static_cast<RowVector *>(result);

    for (int32_t row = 0; row < size; ++row) {
        if (sourceIdx[row] < 0) {
            resultRow->SetNull(row);
            for (int32_t childIdx = 0; childIdx < resultRow->ChildSize(); ++childIdx) {
                resultRow->ChildAt(childIdx)->SetNull(row);
            }
            continue;
        }

        auto *srcRow = static_cast<RowVector *>(argVectors[sourceIdx[row]]);

        for (int32_t childIdx = 0; childIdx < resultRow->ChildSize(); ++childIdx) {
            BaseVector *srcChild = srcRow->ChildAt(childIdx).get();
            BaseVector *dstChild = resultRow->ChildAt(childIdx).get();

            if (srcChild->IsNull(row)) {
                if (TypeUtil::IsStringType(dstChild->GetTypeId()) || dstChild->GetTypeId() == OMNI_STRING_VIEW) {
                    SetStringNullToVector(dstChild, row);
                } else {
                    dstChild->SetNull(row);
                }
            } else {
                DataTypeId childTypeId = srcChild->GetTypeId();
                switch (childTypeId) {
                    case OMNI_BOOLEAN: {
                        auto val = static_cast<Vector<bool> *>(srcChild)->GetValue(row);
                        static_cast<Vector<bool> *>(dstChild)->SetValue(row, val);
                        break;
                    }
                    case OMNI_BYTE: {
                        auto val = static_cast<Vector<int8_t> *>(srcChild)->GetValue(row);
                        static_cast<Vector<int8_t> *>(dstChild)->SetValue(row, val);
                        break;
                    }
                    case OMNI_SHORT: {
                        auto val = static_cast<Vector<int16_t> *>(srcChild)->GetValue(row);
                        static_cast<Vector<int16_t> *>(dstChild)->SetValue(row, val);
                        break;
                    }
                    case OMNI_INT:
                    case OMNI_DATE32: {
                        auto val = static_cast<Vector<int32_t> *>(srcChild)->GetValue(row);
                        static_cast<Vector<int32_t> *>(dstChild)->SetValue(row, val);
                        break;
                    }
                    case OMNI_LONG:
                    case OMNI_TIMESTAMP:
                    case OMNI_DECIMAL64: {
                        auto val = static_cast<Vector<int64_t> *>(srcChild)->GetValue(row);
                        static_cast<Vector<int64_t> *>(dstChild)->SetValue(row, val);
                        break;
                    }
                    case OMNI_FLOAT: {
                        auto val = static_cast<Vector<float> *>(srcChild)->GetValue(row);
                        static_cast<Vector<float> *>(dstChild)->SetValue(row, val);
                        break;
                    }
                    case OMNI_DOUBLE: {
                        auto val = static_cast<Vector<double> *>(srcChild)->GetValue(row);
                        static_cast<Vector<double> *>(dstChild)->SetValue(row, val);
                        break;
                    }
                    case OMNI_VARCHAR:
                    case OMNI_CHAR:
                    case OMNI_VARBINARY:
                    case OMNI_STRING_VIEW: {
                        std::string strVal = GetStringValueFromVector(srcChild, row);
                        SetStringValueToVector(dstChild, row, strVal);
                        break;
                    }
                    case OMNI_DECIMAL128: {
                        auto val = static_cast<Vector<Decimal128> *>(srcChild)->GetValue(row);
                        static_cast<Vector<Decimal128> *>(dstChild)->SetValue(row, val);
                        break;
                    }
                    default:
                        OMNI_THROW("Coalesce function Error",
                                   "Unsupported child type in ROW: " +
                                   TypeUtil::TypeToString(childTypeId));
                }
            }
        }
    }
}

std::string CoalesceFunction::GetStringValueFromVector(BaseVector *vec, int32_t row) const {
    Encoding encoding = vec->GetEncoding();

    if (vec->GetTypeId() == OMNI_STRING_VIEW) {
        if (encoding == OMNI_ENCODING_CONST) {
            const StringView &sv = static_cast<ConstVector<StringView> *>(vec)->GetConstValueRef();
            return std::string(sv.data(), sv.size());
        } else if (encoding == OMNI_FLAT) {
            const StringView &sv = static_cast<Vector<StringView> *>(vec)->GetValueRef(row);
            return std::string(sv.data(), sv.size());
        } else if (encoding == OMNI_DICTIONARY) {
            StringView sv = static_cast<Vector<DictionaryContainer<StringView>> *>(vec)->GetValue(row);
            return std::string(sv.data(), sv.size());
        } else {
            OMNI_THROW("Coalesce function Error", "Unsupported encoding type for StringView string");
        }
    }

    if (!TypeUtil::IsStringType(vec->GetTypeId())) {
        OMNI_THROW("Coalesce function Error",
                   "Unsupported string input type: " + TypeUtil::TypeToString(vec->GetTypeId()));
    }

    std::string_view value;
    if (encoding == OMNI_ENCODING_CONST) {
        value = static_cast<ConstVector<std::string_view> *>(vec)->GetConstValue();
    } else if (encoding == OMNI_FLAT) {
        value = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vec)->GetValue(row);
    } else if (encoding == OMNI_DICTIONARY) {
        value = static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>> *>(vec)->GetValue(row);
    } else {
        OMNI_THROW("Coalesce function Error", "Unsupported encoding type for string");
    }
    return std::string(value.data(), value.size());
}

void CoalesceFunction::SetStringValueToVector(BaseVector *vec, int32_t row,
                                             const std::string_view &value) const {
    if (vec->GetTypeId() == OMNI_STRING_VIEW) {
        auto *resultVec = static_cast<Vector<StringView> *>(vec);
        resultVec->SetValue(row, StringView(value.data(), static_cast<int32_t>(value.size())));
        resultVec->SetNotNull(row);
        return;
    }

    if (TypeUtil::IsStringType(vec->GetTypeId())) {
        auto *resultVec = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vec);
        resultVec->SetValue(row, value);
        resultVec->SetNotNull(row);
        return;
    }

    OMNI_THROW("Coalesce function Error",
               "Unsupported string output type: " + TypeUtil::TypeToString(vec->GetTypeId()));
}

void CoalesceFunction::SetStringNullToVector(BaseVector *vec, int32_t row) const {
    if (vec->GetTypeId() == OMNI_STRING_VIEW) {
        static_cast<Vector<StringView> *>(vec)->SetNull(row);
        return;
    }

    if (TypeUtil::IsStringType(vec->GetTypeId())) {
        static_cast<Vector<LargeStringContainer<std::string_view>> *>(vec)->SetNull(row);
        return;
    }

    vec->SetNull(row);
}

// Explicit template instantiations
template void CoalesceFunction::CoalesceNumeric<int8_t>(const std::vector<BaseVector *> &, BaseVector *&, const DataTypePtr &, omniruntime::mem::OmniTaskMemoryPool *) const;
template void CoalesceFunction::CoalesceNumeric<int16_t>(const std::vector<BaseVector *> &, BaseVector *&, const DataTypePtr &, omniruntime::mem::OmniTaskMemoryPool *) const;
template void CoalesceFunction::CoalesceNumeric<int32_t>(const std::vector<BaseVector *> &, BaseVector *&, const DataTypePtr &, omniruntime::mem::OmniTaskMemoryPool *) const;
template void CoalesceFunction::CoalesceNumeric<int64_t>(const std::vector<BaseVector *> &, BaseVector *&, const DataTypePtr &, omniruntime::mem::OmniTaskMemoryPool *) const;
template void CoalesceFunction::CoalesceNumeric<float>(const std::vector<BaseVector *> &, BaseVector *&, const DataTypePtr &, omniruntime::mem::OmniTaskMemoryPool *) const;
template void CoalesceFunction::CoalesceNumeric<double>(const std::vector<BaseVector *> &, BaseVector *&, const DataTypePtr &, omniruntime::mem::OmniTaskMemoryPool *) const;
template void CoalesceFunction::CoalesceNumeric<bool>(const std::vector<BaseVector *> &, BaseVector *&, const DataTypePtr &, omniruntime::mem::OmniTaskMemoryPool *) const;
template void CoalesceFunction::CoalesceNumeric<Decimal128>(const std::vector<BaseVector *> &, BaseVector *&, const DataTypePtr &, omniruntime::mem::OmniTaskMemoryPool *) const;

}
