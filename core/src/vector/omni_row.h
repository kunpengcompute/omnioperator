/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2024-2024. All rights reserved.
 * Description: Row buffer Header
 */

#ifndef OMNI_RUNTIME_OMNI_ROW_H
#define OMNI_RUNTIME_OMNI_ROW_H

/*
 * row format:
 * 
 * FixType: isNull(1bit) + neg(1bit) + sizeLength(4bit) | fixValue |
 * Char/Varchar: isNull(1bit) + sizeLength(4bit) | realLength(n bytes) | varcharValue |
 * Array: isNull(1bit) + real_num_ele_size(4bit) | real_num_ele(n bytes) | element1 | element2 | ... |
 * Map: isNull(1bit) | keyArrayEncoding | mapArrayEncoding |
 * Struct: isNull(1bit) + struct_child_size(4bit) | childArrayEncoding | ... |
 */
#include "omni_row_value.h"
#include "memory/simple_arena_allocator.h"
#include <algorithm>
#include <cstdint>
#include <limits>
#include <utility>

namespace omniruntime {
namespace vec {
// Last four bit is encoding for meta size.
inline constexpr uint8_t ENCODING_META_SIZE = 0b00001111;

// Little-endian compact int: copy at most sizeof(T) bytes so a corrupt/oversize
// length prefix cannot smash a stack slot (BYTE is 1 byte, prefix low-4-bits is 0..15).
// Always consume `nBytes` from the stream to stay aligned with the writer.
template <typename T>
ALWAYS_INLINE void ReadCompactLeInt(const uint8_t *src, uint8_t nBytes, T *out)
{
    T value = 0;
    uint8_t n = nBytes;
    if (n > static_cast<uint8_t>(sizeof(T))) {
        n = static_cast<uint8_t>(sizeof(T));
    }
    if (n > 0) {
        std::copy(src, src + n, reinterpret_cast<uint8_t *>(&value));
    }
    *out = value;
}

inline void RequireRowBytes(const uint8_t *row, const uint8_t *end, size_t count)
{
    if (UNLIKELY(end != nullptr && count > static_cast<size_t>(end - row))) {
        throw OmniException("OPERATOR_RUNTIME_ERROR", "Truncated OmniRow");
    }
}

inline int32_t ReadRowCount(uint8_t *&row, const uint8_t *end)
{
    RequireRowBytes(row, end, 1);
    const auto width = *row++ & ENCODING_META_SIZE;
    RequireRowBytes(row, end, width);
    int32_t value = 0;
    ReadCompactLeInt(row, width, &value);
    if (UNLIKELY(width > sizeof(value) || value < 0)) {
        throw OmniException("OPERATOR_RUNTIME_ERROR", "Invalid OmniRow length or count");
    }
    row += width;
    return value;
}

template <type::DataTypeId id, Encoding encoding>
void TransToValue(BaseVector *vec, int32_t rowIndex, BaseSerialize *value)
{
    using T = typename NativeType<id>::type;
    reinterpret_cast<SerializedValue<T, encoding> *>(value)->TransValue(vec, rowIndex);
}

template <type::DataTypeId id, Encoding encoding>
std::unique_ptr<BaseSerialize> GenerateSerValue()
{
    using T = typename NativeType<id>::type;
    return std::make_unique<SerializedValue<T, encoding>>();
}

template <typename T>
struct VectorTypeTraits {
    using type = Vector<T>;
};

template<>
struct VectorTypeTraits<std::string_view> {
    using type = Vector<LargeStringContainer<std::string_view>>;
};

template<>
struct VectorTypeTraits<BaseVector*> {
    using type = ArrayVector;
};

template<>
struct VectorTypeTraits<std::pair<BaseVector*, BaseVector*>> {
    using type = MapVector;
};

template<>
struct VectorTypeTraits<std::vector<BaseVector*>> {
    using type = RowVector;
};


template <type::DataTypeId id> uint8_t *RowToVec(uint8_t *row, BaseVector *vec, int32_t rowIndex, const uint8_t *end = nullptr);

// Helper macro to wrap template function call for code style compliance
#define TMP_FUNC_CALL(FUNC, ...) (FUNC<__VA_ARGS__>)

#define FUNC_CENTER_DEF(CENTER_NAME, FUNC_NAME, TMP_FUNC_PTR) \
    inline const std::vector<FUNC_NAME> CENTER_NAME = { nullptr,\
        TMP_FUNC_PTR<type::OMNI_INT>,                         \
        TMP_FUNC_PTR<type::OMNI_LONG>,                        \
        TMP_FUNC_PTR<type::OMNI_DOUBLE>,                      \
        TMP_FUNC_PTR<type::OMNI_BOOLEAN>,                     \
        TMP_FUNC_PTR<type::OMNI_SHORT>,                       \
        TMP_FUNC_PTR<type::OMNI_LONG>,                        \
        TMP_FUNC_PTR<type::OMNI_DECIMAL128>,                  \
        TMP_FUNC_PTR<type::OMNI_INT>,                         \
        TMP_FUNC_PTR<type::OMNI_LONG>,                        \
        TMP_FUNC_PTR<type::OMNI_INT>,                         \
        TMP_FUNC_PTR<type::OMNI_LONG>,                        \
        TMP_FUNC_PTR<type::OMNI_LONG>,                        \
        nullptr,                                              \
        nullptr,                                              \
        TMP_FUNC_PTR<type::OMNI_VARCHAR>,                     \
        TMP_FUNC_PTR<type::OMNI_VARCHAR>,                     \
        nullptr,                                              \
        TMP_FUNC_PTR<type::OMNI_BYTE>,                        \
        TMP_FUNC_PTR<type::OMNI_INT>,                         \
        TMP_FUNC_PTR<type::OMNI_VARBINARY>,                   \
        nullptr,                                              \
        nullptr,                                              \
        nullptr,                                              \
        nullptr,                                              \
        nullptr,                                              \
        nullptr,                                              \
        nullptr,                                              \
        nullptr,                                              \
        nullptr,                                              \
        TMP_FUNC_PTR<type::OMNI_ARRAY>,                       \
        TMP_FUNC_PTR<type::OMNI_MAP>,                         \
        TMP_FUNC_PTR<type::OMNI_ROW> }

#define FUNC_CENTER_FLAT_DEF(CENTER_NAME, FUNC_NAME, TMP_FUNC_PTR)                 \
    inline const std::vector<FUNC_NAME> CENTER_NAME = { nullptr,                   \
        TMP_FUNC_PTR<type::OMNI_INT, Encoding::OMNI_FLAT>,                         \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_FLAT>,                        \
        TMP_FUNC_PTR<type::OMNI_DOUBLE, Encoding::OMNI_FLAT>,                      \
        TMP_FUNC_PTR<type::OMNI_BOOLEAN, Encoding::OMNI_FLAT>,                     \
        TMP_FUNC_PTR<type::OMNI_SHORT, Encoding::OMNI_FLAT>,                       \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_FLAT>,                        \
        TMP_FUNC_PTR<type::OMNI_DECIMAL128, Encoding::OMNI_FLAT>,                  \
        TMP_FUNC_PTR<type::OMNI_INT, Encoding::OMNI_FLAT>,                         \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_FLAT>,                        \
        TMP_FUNC_PTR<type::OMNI_INT, Encoding::OMNI_FLAT>,                         \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_FLAT>,                        \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_FLAT>,                        \
        nullptr,                                                                   \
        nullptr,                                                                   \
        TMP_FUNC_PTR<type::OMNI_VARCHAR, Encoding::OMNI_FLAT>,                     \
        TMP_FUNC_PTR<type::OMNI_VARCHAR, Encoding::OMNI_FLAT>,                     \
        nullptr,                                                                   \
        TMP_FUNC_PTR<type::OMNI_BYTE, Encoding::OMNI_FLAT>,                        \
        TMP_FUNC_PTR<type::OMNI_INT, Encoding::OMNI_FLAT>,                         \
        TMP_FUNC_PTR<type::OMNI_VARBINARY, Encoding::OMNI_FLAT>,                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        TMP_FUNC_PTR<type::OMNI_ARRAY, Encoding::OMNI_ENCODING_ARRAY>,             \
        TMP_FUNC_PTR<type::OMNI_MAP, Encoding::OMNI_ENCODING_MAP>,                 \
        TMP_FUNC_PTR<type::OMNI_ROW, Encoding::OMNI_ENCODING_STRUCT> }

#define FUNC_CENTER_DICT_DEF(CENTER_NAME, FUNC_NAME, TMP_FUNC_PTR)                 \
    inline const std::vector<FUNC_NAME> CENTER_NAME = { nullptr,                   \
        TMP_FUNC_PTR<type::OMNI_INT, Encoding::OMNI_DICTIONARY>,                   \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_DICTIONARY>,                  \
        TMP_FUNC_PTR<type::OMNI_DOUBLE, Encoding::OMNI_DICTIONARY>,                \
        TMP_FUNC_PTR<type::OMNI_BOOLEAN, Encoding::OMNI_DICTIONARY>,               \
        TMP_FUNC_PTR<type::OMNI_SHORT, Encoding::OMNI_DICTIONARY>,                 \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_DICTIONARY>,                  \
        TMP_FUNC_PTR<type::OMNI_DECIMAL128, Encoding::OMNI_DICTIONARY>,            \
        TMP_FUNC_PTR<type::OMNI_INT, Encoding::OMNI_DICTIONARY>,                   \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_DICTIONARY>,                  \
        TMP_FUNC_PTR<type::OMNI_INT, Encoding::OMNI_DICTIONARY>,                   \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_DICTIONARY>,                  \
        TMP_FUNC_PTR<type::OMNI_LONG, Encoding::OMNI_DICTIONARY>,                  \
        nullptr,                                                                   \
        nullptr,                                                                   \
        TMP_FUNC_PTR<type::OMNI_VARCHAR, Encoding::OMNI_DICTIONARY>,               \
        TMP_FUNC_PTR<type::OMNI_VARCHAR, Encoding::OMNI_DICTIONARY>,               \
        nullptr,                                                                   \
        TMP_FUNC_PTR<type::OMNI_BYTE, Encoding::OMNI_DICTIONARY>,                  \
        TMP_FUNC_PTR<type::OMNI_INT, Encoding::OMNI_DICTIONARY>,                   \
        TMP_FUNC_PTR<type::OMNI_VARBINARY, Encoding::OMNI_DICTIONARY>,             \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr,                                                                   \
        nullptr }

#define FUNC_CENTER_CONST_DEF(CENTER_NAME, FUNC_NAME, TMP_FUNC_PTR)                               \
    inline const std::vector<FUNC_NAME> CENTER_NAME = { nullptr,                                  \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_INT, Encoding::OMNI_ENCODING_CONST),               \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_LONG, Encoding::OMNI_ENCODING_CONST),              \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_DOUBLE, Encoding::OMNI_ENCODING_CONST),            \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_BOOLEAN, Encoding::OMNI_ENCODING_CONST),           \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_SHORT, Encoding::OMNI_ENCODING_CONST),             \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_LONG, Encoding::OMNI_ENCODING_CONST),              \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_DECIMAL128, Encoding::OMNI_ENCODING_CONST),        \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_INT, Encoding::OMNI_ENCODING_CONST),               \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_LONG, Encoding::OMNI_ENCODING_CONST),              \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_INT, Encoding::OMNI_ENCODING_CONST),               \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_LONG, Encoding::OMNI_ENCODING_CONST),              \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_LONG, Encoding::OMNI_ENCODING_CONST),              \
        nullptr,                                                                                  \
        nullptr,                                                                                  \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_VARCHAR, Encoding::OMNI_ENCODING_CONST),           \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_VARCHAR, Encoding::OMNI_ENCODING_CONST),           \
        nullptr,                                                                                  \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_BYTE, Encoding::OMNI_ENCODING_CONST),              \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_INT, Encoding::OMNI_ENCODING_CONST),               \
        TMP_FUNC_CALL(TMP_FUNC_PTR, type::OMNI_VARBINARY, Encoding::OMNI_ENCODING_CONST),         \
        nullptr,                                                                                  \
        nullptr,                                                                                  \
        nullptr,                                                                                  \
        nullptr,                                                                                  \
        nullptr,                                                                                  \
        nullptr,                                                                                  \
        nullptr }

using TransFuncPtr = void (*)(BaseVector *vec, int32_t rowIndex, BaseSerialize *value);
using GenFuncPtr = std::unique_ptr<BaseSerialize> (*)();
using RowToVecFuncPtr = uint8_t *(*)(uint8_t *row, BaseVector *vec, int32_t rowIndex, const uint8_t *end);
using PrintRowFuncPtr = uint8_t *(*)(uint8_t *row);

FUNC_CENTER_DEF(Row2VecFuncCenter, RowToVecFuncPtr, RowToVec);

inline RowToVecFuncPtr GetRowParser(DataTypeId id)
{
    if (UNLIKELY(static_cast<size_t>(id) >= Row2VecFuncCenter.size() || Row2VecFuncCenter[id] == nullptr)) {
        throw OmniException("OPERATOR_RUNTIME_ERROR", "Unsupported OmniRow type");
    }
    return Row2VecFuncCenter[id];
}

inline void CheckTargetVectorRange(BaseVector *vector, int32_t start, int32_t count)
{
    if (UNLIKELY(vector == nullptr || start > vector->GetSize() || count > vector->GetSize() - start)) {
        throw OmniException("OPERATOR_RUNTIME_ERROR", "OmniRow destination range exceeds vector size");
    }
    if (vector->GetEncoding() == OMNI_ENCODING_STRUCT) {
        for (const auto &child : static_cast<RowVector *>(vector)->Children()) {
            CheckTargetVectorRange(child.get(), start, count);
        }
    }
}

template <typename IntLikeType>
inline uint8_t *FixedRowSetVecValue(uint8_t *row, Vector<IntLikeType> *vec, int32_t rowIndex, const uint8_t *end)
{
    IntLikeType value = 0;
    bool negValue = false;
    if (*row & (1 << BaseSerialize::NEG_POS)) {
        negValue = true;
    }
    auto valueLen = (*row) & (0x0F);
    // point to real value
    ++row;
    RequireRowBytes(row, end, valueLen);
    ReadCompactLeInt(row, valueLen, &value);
    if (UNLIKELY(negValue)) {
        value = ~value;
    }
    vec->SetValue(rowIndex, value);
#ifdef DEBUG
    std::string out = "fix value parse value is " + std::to_string(value) + ".";
    LogDebug("Row Handle:%s\n", out.c_str());
#endif
    return row + valueLen;
}

template <typename IntLikeType> inline uint8_t *FixedRowGetValue(uint8_t *row)
{
    bool negValue = false;
    if (*row & (1 << BaseSerialize::NEG_POS)) {
        negValue = true;
    }
    auto valueLen = (*row) & (0x0F);
    // point to real value
    ++row;
#ifdef DEBUG
    IntLikeType value = 0;
    ReadCompactLeInt(row, valueLen, &value);
    std::string out = "fix value parse value is " + std::to_string(negValue ? -value : value) + ".";
    LogDebug("Row Handle:%s\n", out.c_str());
#endif
    return row + valueLen;
}

inline uint8_t *DecimalRowSetVecValue(uint8_t *row, Vector<Decimal128> *vec, int32_t rowIndex, const uint8_t *end)
{
    type::Decimal128 value;
    ++row;
    RequireRowBytes(row, end, BaseSerialize::BIT_16);
    std::copy(row, row + BaseSerialize::BIT_16, reinterpret_cast<uint8_t *>(&value));
    vec->SetValue(rowIndex, value);
#ifdef DEBUG
    std::string out = "Decimal value parse highBits is " + std::to_string(value.HighBits()) + ", lowBits is " +
        std::to_string(value.LowBits());
    LogDebug("Row Handle:%s\n", out.c_str());
#endif
    return row + BaseSerialize::BIT_16;
}

inline uint8_t *DecimalRowGetValue(uint8_t *row)
{
    type::Decimal128 value;
    ++row;
#ifdef DEBUG
    std::copy(row, row + BaseSerialize::BIT_16, reinterpret_cast<uint8_t *>(&value));
    std::string out = "Decimal value parse highBits is " + std::to_string(value.HighBits()) + ", lowBits is " +
        std::to_string(value.LowBits()) + ".";
    LogDebug("Row Handle:%s\n", out.c_str());
#endif
    return row + BaseSerialize::BIT_16;
}

inline uint8_t *BoolRowSetVecValue(uint8_t *row, Vector<bool> *vec, int32_t rowIndex)
{
    bool value = (*row & 0x01);
    vec->SetValue(rowIndex, value);
    return row + BaseSerialize::BIT_1;
}

inline uint8_t *DoubleRowSetVecValue(uint8_t *row, Vector<double> *vec, int32_t rowIndex, const uint8_t *end)
{
    double value;
    ++row;
    RequireRowBytes(row, end, BaseSerialize::BIT_8);
    std::copy(row, row + BaseSerialize::BIT_8, reinterpret_cast<uint8_t *>(&value));
    vec->SetValue(rowIndex, value);
#ifdef DEBUG
    std::string out = "double parse value is " + std::to_string(value);
    LogDebug("Row Handle:%s\n", out.c_str());
#endif
    return row + BaseSerialize::BIT_8;
}

inline uint8_t *DoubleRowGetValue(uint8_t *row)
{
    double value;
    ++row;
#ifdef DEBUG
    std::copy(row, row + BaseSerialize::BIT_8, reinterpret_cast<uint8_t *>(&value));
    std::string out = "double parse value is " + std::to_string(value) + ".";
    LogDebug("Row Handle:%s\n", out.c_str());
#endif
    return row + BaseSerialize::BIT_8;
}

inline uint8_t *StringRowSetVecValue(uint8_t *row, Vector<LargeStringContainer<std::string_view>> *vec,
    int32_t rowIndex, const uint8_t *end)
{
    const auto strLen = ReadRowCount(row, end);
    RequireRowBytes(row, end, strLen);
    std::string_view value{reinterpret_cast<const char *>(row), static_cast<size_t>(strLen)};
    vec->SetValue(rowIndex, value);
#ifdef DEBUG
    std::string out = "str parse value is ";
    out.append(value.data(), value.size());
    out += ".";
    LogDebug("Row Handle:%s\n", out.c_str());
#endif
    return row + strLen;
}

inline uint8_t *StringRowGetValue(uint8_t *row)
{
    auto valueLen = (*row) & ENCODING_META_SIZE;
    // point to strLen value
    ++row;
    int32_t strLen = 0;
    ReadCompactLeInt(row, valueLen, &strLen);
    // point to str
    row += valueLen;
#ifdef DEBUG
    // row will be copied to value 's string buffer
    std::string_view value{ (char *)(row), strLen };
    std::string out = "str parse value is ";
    out.append(value.data(), value.size());
    out += ".";
    LogDebug("Row Handle:%s\n", out.c_str());
#endif
    return row + strLen;
}

inline uint8_t *ReadRowElements(uint8_t *row, const uint8_t *end, BaseVector *vector, int64_t start, int32_t count)
{
    // Even a NULL element has a prefix.
    RequireRowBytes(row, end, count);
    if (UNLIKELY(vector == nullptr || start < 0 || start > std::numeric_limits<int32_t>::max() - count)) {
        throw OmniException("OPERATOR_RUNTIME_ERROR", "Invalid OmniRow collection child range");
    }
    const auto first = static_cast<int32_t>(start);
    const auto limit = first + count;
    vector->Expand(limit);
    if (count > 0) {
        CheckTargetVectorRange(vector, first, count);
        const auto parse = GetRowParser(vector->GetTypeId());
        for (int32_t i = first; i < limit; ++i) {
            row = parse(row, vector, i, end);
        }
    }
    return row;
}

inline uint8_t *ArrayRowSetVecValue(uint8_t *row, ArrayVector *vec, int32_t rowIndex, const uint8_t *end)
{
    const auto count = ReadRowCount(row, end);
    const auto start = vec->GetOffset(rowIndex);
    row = ReadRowElements(row, end, vec->GetElementVector().get(), start, count);
    vec->SetOffset(rowIndex + 1, static_cast<int32_t>(start + count));
    return row;
}

inline uint8_t *ArrayRowGetValue(uint8_t *row)
{
    auto rowArraySize = (*row) & ENCODING_META_SIZE;
    ++row;
    int32_t arraySize = 0;
    ReadCompactLeInt(row, rowArraySize, &arraySize);
    row += rowArraySize;
    return row + arraySize;
}

inline uint8_t *MapRowSetVecValue(uint8_t *row, MapVector *vec, int32_t rowIndex, const uint8_t *end)
{
    ReadRowCount(row, end); // Map prefix, followed by separate key and value arrays.
    const auto keyCount = ReadRowCount(row, end);
    const auto start = vec->GetOffset(rowIndex);
    row = ReadRowElements(row, end, vec->GetKeyVector().get(), start, keyCount);

    const auto valueCount = ReadRowCount(row, end);
    if (UNLIKELY(valueCount != keyCount)) {
        throw OmniException("OPERATOR_RUNTIME_ERROR", "OmniRow map key and value counts differ");
    }
    row = ReadRowElements(row, end, vec->GetValueVector().get(), start, valueCount);
    vec->SetOffset(rowIndex + 1, static_cast<int32_t>(start + keyCount));
    return row;
}
 
inline uint8_t *MapRowGetValue(uint8_t *row)
{
    auto rowMapSize = (*row) & ENCODING_META_SIZE;
    ++row;
    int32_t mapSize = 0;
    ReadCompactLeInt(row, rowMapSize, &mapSize);
    row += rowMapSize;
    return row + mapSize;
}

inline uint8_t *StructRowSetVecValue(uint8_t *row, RowVector *vec, int32_t rowIndex, const uint8_t *end)
{
    const auto childCount = ReadRowCount(row, end);
    RequireRowBytes(row, end, childCount);
    if (UNLIKELY(childCount != vec->ChildSize())) {
        throw OmniException("OPERATOR_RUNTIME_ERROR", "OmniRow struct child count differs from its type");
    }
    for (int32_t i = 0; i < childCount; ++i) {
        const auto count = ReadRowCount(row, end);
        auto &child = vec->ChildAt(i);
        if (UNLIKELY(count != 1 || child == nullptr || rowIndex >= child->GetSize())) {
            throw OmniException("OPERATOR_RUNTIME_ERROR", "Invalid OmniRow struct child range");
        }
        row = GetRowParser(child->GetTypeId())(row, child.get(), rowIndex, end);
    }
    return row;
}

inline uint8_t *StructRowGetValue(uint8_t *row)
{
    auto rowStructSize = (*row) & ENCODING_META_SIZE;
    ++row;
    int32_t structSize = 0;
    ReadCompactLeInt(row, rowStructSize, &structSize);
    row += rowStructSize;
    return row + structSize;
}

template <type::DataTypeId id> uint8_t *RowToVec(uint8_t *row, BaseVector *vec, int32_t rowIndex, const uint8_t *end)
{
    if (row == nullptr || vec == nullptr) {
        return row;
    }

    RequireRowBytes(row, end, BaseSerialize::PrefixLen);
    using Type = typename NativeType<id>::type;
    using VectorType = typename VectorTypeTraits<Type>::type;
    auto *typeVector = reinterpret_cast<VectorType *>(vec);

    // check whether cur value is null, the pos is NULL_POS bit of one first bytes;
    if (*row & (0x1 << BaseSerialize::NULL_POS)) {
        typeVector->SetNull(rowIndex);
        return row + BaseSerialize::PrefixLen;
    } else {
        if constexpr (std::is_same_v<std::string_view, Type>) {
            return StringRowSetVecValue(row, typeVector, rowIndex, end);
        } else if constexpr (std::is_same_v<Type, double>) {
            return DoubleRowSetVecValue(row, typeVector, rowIndex, end);
        } else if constexpr (std::is_same_v<Type, Decimal128>) {
            return DecimalRowSetVecValue(row, typeVector, rowIndex, end);
        } else if constexpr (std::is_same_v<Type, bool>) {
            return BoolRowSetVecValue(row, typeVector, rowIndex);
        } else if constexpr (std::is_same_v<Type, BaseVector*>) {
            return ArrayRowSetVecValue(row, typeVector, rowIndex, end);
        } else if constexpr (std::is_same_v<Type, std::pair<BaseVector*, BaseVector*>>) {
            return MapRowSetVecValue(row, typeVector, rowIndex, end);
        } else if constexpr (std::is_same_v<Type, std::vector<BaseVector*>>) {
            return StructRowSetVecValue(row, typeVector, rowIndex, end);
        } else {
            return FixedRowSetVecValue<Type>(row, typeVector, rowIndex, end);
        }
    }
}

template <type::DataTypeId id> uint8_t *PrintRow(uint8_t *row)
{
    using Type = typename NativeType<id>::type;
    if (*row & (0x1 << BaseSerialize::NULL_POS)) {
#ifdef DEBUG
        std::string out = "the value is null. \n";
        LogDebug("Row Handle:%s\n", out.c_str());
#endif
    } else {
        if constexpr (std::is_same_v<std::string_view, Type>) {
            return StringRowGetValue(row);
        } else if constexpr (std::is_same_v<Type, double>) {
            return DoubleRowGetValue(row);
        } else if constexpr (std::is_same_v<Type, Decimal128>) {
            return DecimalRowGetValue(row);
        } else if constexpr (std::is_same_v<Type, BaseVector*>) {
            return ArrayRowGetValue(row);
        } else if constexpr (std::is_same_v<Type, std::pair<BaseVector*, BaseVector*>>) {
            return MapRowGetValue(row);
        } else if constexpr (std::is_same_v<Type, std::vector<BaseVector*>>) {
            return StructRowGetValue(row);
        } else {
            return FixedRowGetValue<Type>(row);
        }
    }
}

FUNC_CENTER_DEF(PrintRowFuncCenter, PrintRowFuncPtr, PrintRow);
FUNC_CENTER_FLAT_DEF(GenerateFlatValueFuncCenter, GenFuncPtr, GenerateSerValue);
FUNC_CENTER_FLAT_DEF(TransFlatValueFuncCenter, TransFuncPtr, TransToValue);
FUNC_CENTER_DICT_DEF(GenerateDictValueFuncCenter, GenFuncPtr, GenerateSerValue);
FUNC_CENTER_DICT_DEF(TransDictValueFuncCenter, TransFuncPtr, TransToValue);
FUNC_CENTER_CONST_DEF(GenerateConstValueFuncCenter, GenFuncPtr, GenerateSerValue);
FUNC_CENTER_CONST_DEF(TransConstValueFuncCenter, TransFuncPtr, TransToValue);
/*
 * Row buffer is used to trans one row of VectorBatch to row
 * the basic usage of RowBuffer:
 * Traverse All Rows of vb and call as following:
 * 1 RowBuffer.TransValue(vb, i);
 * 2 RowBuffer.FillBuffer();
 * 3 auto *buffer = RowBuffer.TakeRowBuffer();
 * 4 rowBatch.SetRow(index, buffer);
 */
class RowBuffer {
public:
    // used for test
    explicit RowBuffer(std::vector<DataTypePtr> &types, int32_t keyColumnSize = 0)
        : columnSize(types.size()), keyColumn(keyColumnSize)
    {
        oneRow.resize(columnSize);
        transFuns.resize(columnSize);
        for (int i = 0; i < types.size(); i++) {
            ConstructFuncById(i, types[i]->GetId());
        }
    }

    RowBuffer(std::vector<type::DataTypeId> &types, std::vector<Encoding> &encodings, int32_t keyColumnSize = 0)
        : columnSize(types.size()), keyColumn(keyColumnSize)
    {
        oneRow.resize(columnSize);
        transFuns.resize(columnSize);
        for (int i = 0; i < types.size(); i++) {
            ConstructFuncById(i, types[i], encodings[i]);
        }
    }

    ~RowBuffer() {}

    void TransValue(BaseVector **vecs, int32_t rowIndex)
    {
        for (int32_t i = 0; i < columnSize; ++i) {
            transFuns[i](vecs[i], rowIndex, oneRow[i].get());
        }
    }

    void TransValueFromVectorBatch(vec::VectorBatch *vb, int32_t index)
    {
        for (int32_t i = 0; i < columnSize; ++i) {
            transFuns[i](vb->Get(i), index, oneRow[i].get());
        }
    }

    int32_t CalculateCompactLength(int32_t endColumn)
    {
        int64_t ret = 0;
        for (int32_t i = 0; i < endColumn; ++i) {
            auto len = oneRow[i]->CompactLength();
            ret += len;
        }
        return CheckCompactRowLength(ret);
    }

    int32_t FillBuffer(SimpleArenaAllocator &arena)
    {
        oneRowLen = CalculateCompactLength(columnSize);
        originBuffer = (uint8_t *)(arena.Allocate(oneRowLen));
        writeBuffer = originBuffer;
        for (int32_t i = 0; i < columnSize; ++i) {
            writeBuffer = oneRow[i]->WriteBuffer(writeBuffer);
        }
#ifdef DEBUG
        LogDebug("originBuffer + oneRowLen - writeBuffer = %d\n", originBuffer + oneRowLen - writeBuffer);
#endif
        return oneRowLen;
    }

    int32_t FillBuffer()
    {
        oneRowLen = CalculateCompactLength(columnSize);
        originBuffer = (uint8_t *)(mem::Allocator::GetAllocator()->Alloc(oneRowLen));
        writeBuffer = originBuffer;
        try {
            for (int32_t i = 0; i < columnSize; ++i) {
                writeBuffer = oneRow[i]->WriteBuffer(writeBuffer);
            }
        } catch (...) {
            mem::Allocator::GetAllocator()->Free(originBuffer, oneRowLen);
            originBuffer = nullptr;
            throw;
        }
#ifdef DEBUG
        LogDebug("originBuffer + oneRowLen - writeBuffer = %d\n", originBuffer + oneRowLen - writeBuffer);
#endif
        return oneRowLen;
    }

    int32_t CalculateHashPos()
    {
        return CalculateCompactLength(keyColumn);
    }

    uint8_t *GetRowBuffer()
    {
        return originBuffer;
    }

    uint8_t *TakeRowBuffer()
    {
        auto *retBuffer = originBuffer;
        originBuffer = nullptr;
        return retBuffer;
    }

    BaseSerialize *GetOneOfRow(int32_t index)
    {
        return oneRow[index].get();
    }

    // this api can be called after FillBuffer()
    int32_t GetCurRowLen()
    {
        return oneRowLen;
    }

private:
    void ConstructFuncById(int32_t i, DataTypeId id, Encoding encoding = OMNI_FLAT)
    {
        if (LIKELY(encoding == OMNI_FLAT)) {
            oneRow[i] = GenerateFlatValueFuncCenter[id]();
            transFuns[i] = TransFlatValueFuncCenter[id];
        } else if (encoding == OMNI_DICTIONARY) {
            oneRow[i] = GenerateDictValueFuncCenter[id]();
            transFuns[i] = TransDictValueFuncCenter[id];
        } else if (encoding == OMNI_ENCODING_ARRAY) {
            oneRow[i] = GenerateFlatValueFuncCenter[id]();
            transFuns[i] = TransFlatValueFuncCenter[id];
        } else if (encoding == OMNI_ENCODING_MAP) {
            oneRow[i] = GenerateFlatValueFuncCenter[id]();
            transFuns[i] = TransFlatValueFuncCenter[id];
        } else if (encoding == OMNI_ENCODING_STRUCT) {
            oneRow[i] = GenerateFlatValueFuncCenter[id]();
            transFuns[i] = TransFlatValueFuncCenter[id];
        } else if (encoding == OMNI_ENCODING_CONST) {
            oneRow[i] = GenerateConstValueFuncCenter[id]();
            transFuns[i] = TransConstValueFuncCenter[id];
        } else {
            // OMNI_ENCODING_CONTAINER is only used for the agg avg partial in olk. row shuffle is not supported.
            std::string message = "encoding type " + std::to_string(static_cast<int>(encoding)) + " is not supported for omni row";
            throw omniruntime::exception::OmniException("Encoding Unsupported", message);
        }
    }

    std::vector<std::unique_ptr<BaseSerialize>> oneRow;
    std::vector<TransFuncPtr> transFuns;
    int32_t oneRowLen;
    // it is necessaries for shuffle when calculate partition id
    // key column is 0 -> keyColumn
    int32_t keyColumn;
    uint8_t *originBuffer;
    uint8_t *writeBuffer;
    int32_t columnSize;
};

class RowBatch;

class RowParser {
public:
    RowParser(const std::vector<DataTypeId> &types)
    {
        ResizeFuncs(types.size());
        for (int i = 0; i < types.size(); ++i) {
            PushBackFunc(types[i]);
        }
    }

    RowParser(const std::vector<DataTypeId> &types, std::vector<BaseVector *> vectors)
        : RowParser(types)
    {
        if (vectors.size() != types.size()) {
            throw OmniException("OPERATOR_RUNTIME_ERROR", "OmniRow destination vectors do not match schema");
        }
        for (size_t i = 0; i < types.size(); ++i) {
            auto *vector = vectors[i];
            if (vector == nullptr) {
                throw OmniException("OPERATOR_RUNTIME_ERROR", "Missing OmniRow destination vector");
            }
            const auto actual = vector->GetTypeId();
            const auto encoding = vector->GetEncoding();
            const auto expectedEncoding = actual == type::OMNI_ARRAY ? OMNI_ENCODING_ARRAY :
                actual == type::OMNI_MAP ? OMNI_ENCODING_MAP :
                actual == type::OMNI_ROW ? OMNI_ENCODING_STRUCT : OMNI_FLAT;
            if (static_cast<size_t>(actual) >= Row2VecFuncCenter.size() ||
                Row2VecFuncCenter[actual] != typeParser[i] || encoding != expectedEncoding) {
                throw OmniException("OPERATOR_RUNTIME_ERROR", "OmniRow destination vector type does not match schema");
            }
        }
        vecs = std::move(vectors);
    }

    RowParser(std::vector<DataTypePtr> &typeIds)
    {
        ResizeFuncs(typeIds.size());
        for (int i = 0; i < typeIds.size(); ++i) {
            PushBackFunc(typeIds[i]->GetId());
        }
    }

    // Compatibility entry point for native adapters that supply only a row address.
    void ParseOneRow(uint8_t *row, BaseVector **vectors, int32_t rowIndex)
    {
        CheckTargetRange(vectors, rowIndex, 1);
        ParseFields(row, nullptr, vectors, rowIndex);
    }

    void ParseOneRow(uint8_t *row, int32_t length, BaseVector **vectors, int32_t rowIndex)
    {
        CheckTargetRange(vectors, rowIndex, 1);
        ParseFields(row, GetRowEnd(row, length), vectors, rowIndex);
    }

    void ParseOnRow(uint8_t *row, int32_t rowIndex)
    {
        ParseOneRow(row, vecs.data(), rowIndex);
    }

    void ParseOnRow(uint8_t *row, int32_t length, int32_t rowIndex)
    {
        ParseOneRow(row, length, vecs.data(), rowIndex);
    }

    void ParseRowBatch(const RowBatch &batch);

    void PrintOneRow(uint8_t *row)
    {
        for (int i = 0; i < typeParser.size(); ++i) {
            auto printFunc = printParser[i];
            row = printFunc(row);
        }
    }

private:
    static const uint8_t *GetRowEnd(uint8_t *row, int32_t length)
    {
        if (UNLIKELY(length < 0 || (row == nullptr && length != 0))) {
            throw OmniException("OPERATOR_RUNTIME_ERROR", "Invalid OmniRow buffer");
        }
        return length == 0 ? row : row + length;
    }

    void CheckTargetRange(BaseVector **vectors, int32_t start, int32_t count)
    {
        if (UNLIKELY(start < 0 || count < 0)) {
            throw OmniException("OPERATOR_RUNTIME_ERROR", "Invalid OmniRow destination range");
        }
        for (size_t i = 0; i < typeParser.size(); ++i) {
            CheckTargetVectorRange(vectors[i], start, count);
        }
    }

    void ParseFields(uint8_t *row, const uint8_t *end, BaseVector **vectors, int32_t rowIndex)
    {
        if (UNLIKELY(row == nullptr && !typeParser.empty())) {
            throw OmniException("OPERATOR_RUNTIME_ERROR", "Missing OmniRow data");
        }
        for (size_t i = 0; i < typeParser.size(); ++i) {
            row = typeParser[i](row, vectors[i], rowIndex, end);
        }
    }

    void ResizeFuncs(int32_t size)
    {
        typeParser.reserve(size);
        printParser.reserve(size);
    }

    void PushBackFunc(DataTypeId id)
    {
        typeParser.push_back(GetRowParser(id));
        printParser.push_back(PrintRowFuncCenter[id]);
    }

    std::vector<RowToVecFuncPtr> typeParser;
    std::vector<PrintRowFuncPtr> printParser;
    std::vector<BaseVector *> vecs;
};

class RowInfo {
public:
    uint8_t *row = nullptr;
    int32_t length = 0;
    bool ownsRow = false;

    RowInfo(uint8_t *row, int32_t length, bool ownsRow = false) : row(row), length(length), ownsRow(ownsRow) {}

    RowInfo() = default;

    RowInfo(const RowInfo &) = delete;
    RowInfo &operator=(const RowInfo &) = delete;

    RowInfo(RowInfo &&other) noexcept : row(other.row), length(other.length), ownsRow(other.ownsRow)
    {
        other.row = nullptr;
        other.length = 0;
        other.ownsRow = false;
    }

    RowInfo &operator=(RowInfo &&other) noexcept
    {
        if (this != &other) {
            RowInfo replacement(std::move(other));
            std::swap(row, replacement.row);
            std::swap(length, replacement.length);
            std::swap(ownsRow, replacement.ownsRow);
        }
        return *this;
    }

    ~RowInfo()
    {
        if (ownsRow && row != nullptr) {
            mem::Allocator::GetAllocator()->Free(row, length);
        }
    }
};

// friend for shuffle
class RowBatch {
public:
    explicit RowBatch(int32_t rowCount, bool transferOnGet = false)
        : rowArray(rowCount), transferOnGet(transferOnGet) {}

    RowBatch(int32_t rowCount, const std::vector<DataTypeId> &typeIds)
        : rowArray(rowCount), types(typeIds) {}

    void Resize(int32_t rowCount)
    {
        rowArray.resize(rowCount);
    }

    int32_t GetRowCount() const
    {
        return rowArray.size();
    }

    void SetTypes(std::vector<DataTypeId> typeIds)
    {
        types = std::move(typeIds);
    }

    void SetRow(int32_t index, std::unique_ptr<RowInfo> info)
    {
        rowArray[index] = std::move(info);
    }

    RowInfo *Get(int32_t index)
    {
        // The row shuffle adapter adopts each row returned by VectorHelper's batch.
        return transferOnGet ? rowArray[index].release() : rowArray[index].get();
    }

    const RowInfo *BorrowRow(int32_t index) const
    {
        return rowArray[index].get();
    }

    void PrintRowBatch(std::vector<DataTypeId> types)
    {
        auto parser = std::make_unique<RowParser>(types);
        for (int i = 0; i < rowArray.size(); ++i) {
            std::string out = "--------row info--------";
            LogDebug("Row Handle:%s\n", out.c_str());
            parser->PrintOneRow(rowArray[i]->row);
        }
    }

private:
    std::vector<std::unique_ptr<RowInfo>> rowArray;
    std::vector<DataTypeId> types;
    bool transferOnGet = false;
};

inline void RowParser::ParseRowBatch(const RowBatch &batch)
{
    const auto count = batch.GetRowCount();
    CheckTargetRange(vecs.data(), 0, count);
    for (int32_t i = 0; i < count; ++i) {
        const auto *row = batch.BorrowRow(i);
        if (row == nullptr) {
            throw OmniException("OPERATOR_RUNTIME_ERROR", "Missing OmniRow in row batch");
        }
        ParseFields(row->row, GetRowEnd(row->row, row->length), vecs.data(), i);
    }
}
}
}
#endif // OMNI_RUNTIME_OMNI_ROW_H
