/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: to_json function implementation
 */

#include "ToJson.h"
#include <double-conversion/double-conversion.h>
#include "type/decimal128.h"
#include <type_traits>
#include <cmath>
#include "vector/vector.h"
#include "type/data_type.h"
#include "util/type_util.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;

namespace {
template <bool isMapKey = false, typename T>
void AppendFloating(T value, std::string &out)
{
    using Converter = double_conversion::DoubleToStringConverter;
    static const Converter format(Converter::EMIT_TRAILING_DECIMAL_POINT |
        Converter::EMIT_TRAILING_ZERO_AFTER_POINT, "Infinity", "NaN", 'E', -3, 7, 0, 0);
    char buffer[32];
    double_conversion::StringBuilder builder(buffer, sizeof(buffer));
    if constexpr (std::is_same_v<T, float>) {
        format.ToShortestSingle(value, &builder);
    } else {
        format.ToShortest(value, &builder);
    }
    const int size = builder.position();
    // Map keys are already enclosed in quotes by appendMapToJson.
    if (!isMapKey && !std::isfinite(value)) {
        out.push_back('"');
        out.append(buffer, size);
        out.push_back('"');
        return;
    }
    // This double-conversion version omits the fraction in 1E7.
    const int first = buffer[0] == '-' ? 1 : 0;
    if (size > first + 1 && buffer[first + 1] == 'E') {
        out.append(buffer, first + 1);
        out.append(".0");
        out.append(buffer + first + 1, size - first - 1);
    } else {
        out.append(buffer, size);
    }
}

// Match BigDecimal.toString, including trailing scale and the -6 exponent boundary.
void AppendDecimal(int128_t value, int scale, std::string &out)
{
    if (value < 0) {
        out.push_back('-');
        value = -value;
    }
    char digits[40];
    auto *end = digits + sizeof(digits);
    auto *begin = end;
    do {
        *--begin = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value);
    const int size = end - begin;
    const int exponent = size - scale - 1;
    if (scale < 0 || exponent < -6) {
        out.push_back(*begin);
        if (size > 1) {
            out.push_back('.');
            out.append(begin + 1, size - 1);
        }
        out.append(exponent >= 0 ? "E+" : "E");
        out.append(std::to_string(exponent));
    } else if (scale == 0) {
        out.append(begin, size);
    } else if (scale >= size) {
        out.append("0.");
        out.append(scale - size, '0');
        out.append(begin, size);
    } else {
        out.append(begin, size - scale);
        out.push_back('.');
        out.append(end - scale, scale);
    }
}
}

void ToJsonFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType,
    BaseVector *&result, ExecutionContext *context) const
{
    auto *inputArg = args.top();
    args.pop();
    // ReleasesInputs() is false: FunctionInputs owns and releases evaluated
    // temporary arguments. Do not delete inputArg here, or temporary slices
    // will be freed twice after this function returns.
    // Input DataType carries struct field names (set by the evaluator); may be null if
    // unavailable, in which case we fall back to field0/field1/... key names.
    const DataType *inputType = (context != nullptr) ? context->GetToJsonInputType() : nullptr;
    int32_t rowSize = inputArg->GetSize();
    auto *stringResult = new Vector<LargeStringContainer<std::string_view>>(rowSize);
    for (int32_t row = 0; row < rowSize; ++row) {
        if (inputArg->IsNull(row)) {
            stringResult->SetNull(row);
            continue;
        }
        std::string jsonStr;
        appendToJson(inputArg, row, inputType, jsonStr);
        std::string_view sv(jsonStr);
        stringResult->SetValue(row, sv);
    }
    result = stringResult;
}

void ToJsonFunction::appendToJson(BaseVector *vec, int32_t row, const DataType *type, std::string &out) const
{
    DataTypeId typeId = (type != nullptr) ? type->GetId() : vec->GetTypeId();
    switch (typeId) {
        case OMNI_ROW: {
            auto *rowVec = static_cast<RowVector *>(vec);
            const RowType *rowType = (type != nullptr) ? static_cast<const RowType *>(type) : nullptr;
            appendRowToJson(rowVec, row, rowType, out);
            break;
        }
        case OMNI_ARRAY: {
            auto *arrVec = static_cast<ArrayVector *>(vec);
            const DataType *elemType =
                (type != nullptr) ? static_cast<const ArrayType *>(type)->ElementType().get() : nullptr;
            appendArrayToJson(arrVec, row, elemType, out);
            break;
        }
        case OMNI_MAP: {
            auto *mapVec = static_cast<MapVector *>(vec);
            const DataType *keyType = nullptr;
            const DataType *valType = nullptr;
            if (type != nullptr) {
                keyType = static_cast<const MapType *>(type)->Key().get();
                valType = static_cast<const MapType *>(type)->Value().get();
            }
            appendMapToJson(mapVec, row, keyType, valType, out);
            break;
        }
        case OMNI_BOOLEAN: {
            bool v = getValueFromVector<bool>(vec, row);
            out.append(v ? "true" : "false");
            break;
        }
        case OMNI_BYTE: {
            int8_t v = getValueFromVector<int8_t>(vec, row);
            out.append(std::to_string(v));
            break;
        }
        case OMNI_SHORT: {
            int16_t v = getValueFromVector<int16_t>(vec, row);
            out.append(std::to_string(v));
            break;
        }
        case OMNI_INT:
        case OMNI_DATE32: {
            int32_t v = getValueFromVector<int32_t>(vec, row);
            out.append(std::to_string(v));
            break;
        }
        case OMNI_LONG:
        case OMNI_TIMESTAMP: {
            out.append(std::to_string(getValueFromVector<int64_t>(vec, row)));
            break;
        }
        case OMNI_DECIMAL64:
        case OMNI_DECIMAL128: {
            if (!type) {
                OMNI_THROW("ToJsonFunction Error:", "Decimal scale is required");
            }
            const int scale = static_cast<const DecimalDataType *>(type)->GetScale();
            const auto value = typeId == OMNI_DECIMAL64 ? getValueFromVector<int64_t>(vec, row)
                : getValueFromVector<Decimal128>(vec, row).ToInt128();
            AppendDecimal(value, scale, out);
            break;
        }
        case OMNI_FLOAT:
            AppendFloating(getValueFromVector<float>(vec, row), out);
            break;
        case OMNI_DOUBLE:
            AppendFloating(getValueFromVector<double>(vec, row), out);
            break;
        case OMNI_VARCHAR:
        case OMNI_CHAR:
        case OMNI_VARBINARY: {
            std::string_view sv = getStringFromVector(vec, row);
            out.push_back('"');
            escapeJsonString(sv, out);
            out.push_back('"');
            break;
        }
        default:
            OMNI_THROW("ToJsonFunction Error:", "Unsupported type");
    }
}

void ToJsonFunction::appendToJsonFromSlice(BaseVector *vec, int32_t startIdx, int32_t count, const DataType *type, std::string &out) const
{
    for (int32_t i = 0; i < count; ++i) {
        if (i > 0) out.push_back(',');
        int32_t readRow = startIdx + i;
        if (vec->IsNull(readRow)) {
            out.append("null");
        } else {
            appendToJson(vec, readRow, type, out);
        }
    }
}

void ToJsonFunction::appendArrayToJson(ArrayVector *arrVec, int32_t row, const DataType *elemType, std::string &out) const
{
    out.push_back('[');
    int64_t startOffset = arrVec->GetOffset(row);
    int64_t arrSize = arrVec->GetSize(row);
    BaseVector *elemVec = arrVec->GetElementVector().get();
    appendToJsonFromSlice(elemVec, static_cast<int32_t>(startOffset), static_cast<int32_t>(arrSize), elemType, out);
    out.push_back(']');
}

void ToJsonFunction::appendMapToJson(MapVector *mapVec, int32_t row, const DataType *keyType, const DataType *valType, std::string &out) const
{
    out.push_back('{');
    int64_t startOffset = mapVec->GetOffset(row);
    int64_t mapSize = mapVec->GetSize(row);
    BaseVector *keyVec = mapVec->GetKeyVector().get();
    BaseVector *valVec = mapVec->GetValueVector().get();
    DataTypeId keyTypeId = (keyType != nullptr) ? keyType->GetId() : keyVec->GetTypeId();
    for (int64_t i = 0; i < mapSize; ++i) {
        if (i > 0) out.push_back(',');
        int32_t idx = static_cast<int32_t>(startOffset + i);
        if (keyTypeId == OMNI_VARCHAR || keyTypeId == OMNI_CHAR) {
            std::string_view keySv = getStringFromVector(keyVec, idx);
            out.push_back('"');
            escapeJsonString(keySv, out);
            out.push_back('"');
        } else {
            out.push_back('"');
            if (keyTypeId == OMNI_FLOAT) {
                AppendFloating<true>(getValueFromVector<float>(keyVec, idx), out);
            } else if (keyTypeId == OMNI_DOUBLE) {
                AppendFloating<true>(getValueFromVector<double>(keyVec, idx), out);
            } else {
                appendToJson(keyVec, idx, keyType, out);
            }
            out.push_back('"');
        }
        out.push_back(':');
        if (valVec->IsNull(idx)) {
            out.append("null");
        } else {
            appendToJson(valVec, idx, valType, out);
        }
    }
    out.push_back('}');
}

void ToJsonFunction::appendRowToJson(RowVector *rowVec, int32_t row, const RowType *rowType, std::string &out) const
{
    out.push_back('{');
    int32_t childCount = rowVec->ChildSize();
    // Use real struct field names when the RowType carries them; otherwise fall back to field{i}.
    bool hasNames = (rowType != nullptr) && (rowType->names().size() >= static_cast<size_t>(childCount));
    bool firstEmitted = false;
    for (int32_t i = 0; i < childCount; ++i) {
        BaseVector *childVec = rowVec->ChildAt(i).get();
        // Spark to_json defaults to ignoreNullFields=true: a struct field whose value is null
        // is omitted from the output (recursively for nested structs). Note this applies only
        // to struct fields; null map values and null array elements are still emitted as null.
        if (childVec->IsNull(row)) {
            continue;
        }
        if (firstEmitted) out.push_back(',');
        firstEmitted = true;
        std::string fieldName = hasNames ? rowType->nameOf(i) : ("field" + std::to_string(i));
        out.push_back('"');
        escapeJsonString(std::string_view(fieldName), out);
        out.append("\":");
        const DataType *childType = (rowType != nullptr) ? rowType->childAt(i).get() : nullptr;
        appendToJson(childVec, row, childType, out);
    }
    out.push_back('}');
}

void ToJsonFunction::escapeJsonString(const std::string_view &s, std::string &out) const
{
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        switch (c) {
            case '"': out.append("\\\""); break;
            case '\\': out.append("\\\\"); break;
            case '\b': out.append("\\b"); break;
            case '\f': out.append("\\f"); break;
            case '\n': out.append("\\n"); break;
            case '\r': out.append("\\r"); break;
            case '\t': out.append("\\t"); break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[7];
                    snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned char>(c));
                    out.append(buf, 6);
                } else {
                    out.push_back(c);
                }
        }
    }
}

template <typename T>
T ToJsonFunction::getValueFromVector(BaseVector *vec, int32_t row) const
{
    Encoding encoding = vec->GetEncoding();
    if (encoding == OMNI_ENCODING_CONST) {
        auto *constVec = static_cast<ConstVector<T> *>(vec);
        return constVec->GetConstValue();
    }
    if (encoding == OMNI_FLAT) {
        auto *flatVec = static_cast<Vector<T> *>(vec);
        return flatVec->GetValue(row);
    }
    if (encoding == OMNI_DICTIONARY) {
        auto *dictVec = static_cast<Vector<DictionaryContainer<T>> *>(vec);
        return dictVec->GetValue(row);
    }
    OMNI_THROW("ToJsonFunction Error:", "Unsupported encoding");
}

std::string_view ToJsonFunction::getStringFromVector(BaseVector *vec, int32_t row) const
{
    Encoding encoding = vec->GetEncoding();
    if (encoding == OMNI_ENCODING_CONST) {
        auto *constVec = static_cast<ConstVector<std::string_view> *>(vec);
        return constVec->GetConstValue();
    }
    if (encoding == OMNI_FLAT) {
        auto *flatVec = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vec);
        return flatVec->GetValue(row);
    }
    if (encoding == OMNI_DICTIONARY) {
        auto *dictVec = static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>> *>(vec);
        return dictVec->GetValue(row);
    }
    OMNI_THROW("ToJsonFunction Error:", "Unsupported encoding for string");
}

template bool ToJsonFunction::getValueFromVector<bool>(BaseVector *, int32_t) const;
template int8_t ToJsonFunction::getValueFromVector<int8_t>(BaseVector *, int32_t) const;
template int16_t ToJsonFunction::getValueFromVector<int16_t>(BaseVector *, int32_t) const;
template int32_t ToJsonFunction::getValueFromVector<int32_t>(BaseVector *, int32_t) const;
template int64_t ToJsonFunction::getValueFromVector<int64_t>(BaseVector *, int32_t) const;
template float ToJsonFunction::getValueFromVector<float>(BaseVector *, int32_t) const;
template double ToJsonFunction::getValueFromVector<double>(BaseVector *, int32_t) const;
}
