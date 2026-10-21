/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2024-2024. All rights reserved.
 * Description: Row buffer Header
 */

#ifndef OMNI_RUNTIME_OMNI_ROW_VALUE_H
#define OMNI_RUNTIME_OMNI_ROW_VALUE_H

#include "vector.h"
#include "omni_row.h"
#include "array_vector.h"
#include "map_vector.h"
#include "row_vector.h"
#include "type/data_types.h"
#include "type/data_types.h"
#include "vector_batch.h"
#include "util/debug.h"
#include <memory>
#include <string>
#include <type_traits>
/*
 * row format:
 * 
 * FixType: isNull(1bit) + neg(1bit) + sizeLength(4bit) | fixValue |
 * Char/Varchar: isNull(1bit) + sizeLength(4bit) | realLength(n bytes) | varcharValue |
 * Array: isNull(1bit) + real_num_ele_size(4bit) | real_num_ele(n bytes) | element1 | element2 | ... |
 * Map: isNull(1bit) | keyArrayEncoding | mapArrayEncoding |
 * Struct: isNull(1bit) + struct_child_size(4bit) | childArrayEncoding | ... |
 */
namespace omniruntime {
namespace vec {
class RowBuffer;

template <typename T>
struct TypeTraits {
    using type = Vector<T>;
};

template<>
struct TypeTraits<std::string_view> {
    using type = Vector<LargeStringContainer<std::string_view>>;
};

template<>
struct TypeTraits<BaseVector*> {
    using type = ArrayVector;
};

template<>
struct TypeTraits<std::pair<BaseVector*, BaseVector*>> {
    using type = MapVector;
};

template<>
struct TypeTraits<std::vector<BaseVector*>> {
    using type = RowVector;
};

class BaseSerialize {
public:
    static constexpr int32_t PrefixLen = 1;
    static constexpr int32_t BIT_64 = 64;
    static constexpr int32_t BIT_8 = 8;
    static constexpr int32_t BIT_1 = 1;
    static constexpr int32_t BIT_16 = 16;
    static constexpr int8_t FIX_BIT = 0;
    static constexpr int8_t NULL_POS = 5;
    static constexpr int8_t NEG_POS = 4;

    // Compact integer payload width in bytes. Never call clzll(0) (UB); never
    // exceed sizeof(T) so WriteBuffer cannot memcpy past a 1-byte int8_t.
    template <typename T>
    static uint8_t CompactNonNegLen(T nonNeg)
    {
        using U = typename std::make_unsigned<T>::type;
        const U u = static_cast<U>(nonNeg);
        if (u == 0) {
            return 1;
        }
        const unsigned long long ull = static_cast<unsigned long long>(u);
        uint8_t n = static_cast<uint8_t>((BIT_64 - __builtin_clzll(ull) + BIT_8) / BIT_8);
        const uint8_t maxN = static_cast<uint8_t>(sizeof(T));
        return n > maxN ? maxN : n;
    }

    /* *
     * @brief Translates the specified row from the given BaseVector into a local storage.
     *
     * This method takes a specific row (identified by rowIndex) from the provided BaseVector
     * and converts or copies its content to the local storage structure of the derived class.
     * The specific way of translation or storage is dependent on the implementation in the derived class.
     *
     * @param baseVector Pointer to the BaseVector from which the row is to be translated.
     * @param rowIndex The index of the row in the BaseVector that needs to be translated.
     */
    virtual void TransValue(BaseVector *baseVector, int32_t rowIndex)
    {
        throw exception::OmniException("BaseSerialize", "not implement");
    }

    /* *
     * @brief Computes the size of the compressed data buffer, including metadata.
     *
     * This method calculates the total size required to store the locally converted data
     * into a compressed buffer. The size includes both the metadata and the actual compressed
     * data. The method returns the computed size as an integer.
     *
     * @return The total size of the buffer needed to store the compressed data and metadata.
     */
    virtual int32_t CompactLength()
    {
        throw exception::OmniException("BaseSerialize", "not implement");
    }

    /* *
     * @brief Writes the locally stored data into the specified memory buffer and returns the
     * pointer to the subsequent available buffer location for further data storage.
     *
     * This method compresses data and copies metadata and data into the provided memory buffer `writeBuffer`.
     * After writing the data, it returns a pointer to the subsequent available buffer location,
     * which can be used for further data storage.
     *
     * @param writeBuffer Pointer to the memory buffer where the data will be written.
     * @return A pointer to the subsequent available buffer location after the written data.
     */
    virtual uint8_t *WriteBuffer(uint8_t *writeBuffer)
    {
        throw exception::OmniException("BaseSerialize", "WriteBuffer not implement");
    }

    /* *
     * @brief just for debug print in ut or e2e test
     */
    virtual void Print()
    {
        throw exception::OmniException("BaseSerialize", "Print not implement");
    }

    void Reset()
    {
        isNull = false;
    }

    void SetNull()
    {
        isNull = true;
    }

    virtual ~BaseSerialize() = default;

protected:
    bool isNull = false;
};

template <typename T, Encoding encoding = OMNI_FLAT> class SerializedValue : public BaseSerialize {
public:
    // set value from vector row
    void TransValue(BaseVector *baseVector, int32_t rowIndex)
    {
        if constexpr (encoding == OMNI_ENCODING_CONST) {
            // ConstVector: NullsBuffer has only 1 element, must check index 0 (not rowIndex).
            // The constant value is the same for every row in the batch.
            if (baseVector->IsNull(0)) {
                SetNull();
            } else {
                isNull = false;
                value = reinterpret_cast<ConstVector<T> *>(baseVector)->GetConstValue();
            }
        } else if (baseVector->IsNull(rowIndex)) {
            SetNull();
        } else {
            isNull = false;
            if constexpr (encoding == OMNI_FLAT) {
                value = reinterpret_cast<VectorType *>(baseVector)->GetValue(rowIndex);
            } else if constexpr (encoding == OMNI_DICTIONARY) {
                value = reinterpret_cast<DicVectorType *>(baseVector)->GetValue(rowIndex);
            } else if constexpr (encoding == OMNI_ENCODING_ARRAY) {
                value = reinterpret_cast<ArrayVector *>(baseVector)->GetValue(rowIndex);
            } else if constexpr (encoding == OMNI_ENCODING_MAP) {
                value = reinterpret_cast<MapVector *>(baseVector)->GetValue(rowIndex);
            } else if constexpr (encoding == OMNI_ENCODING_STRUCT) {
                value = reinterpret_cast<RowVector *>(baseVector)->GetValue(rowIndex);
            } else {
                // OMNI_ENCODING_CONTAINER is only used for the agg avg partial in olk. row shuffle is not supported.
                std::string message = "encoding type " + std::to_string(static_cast<int>(encoding)) + " is not supported for omni row";
                throw omniruntime::exception::OmniException("Encoding Unsupported", message);
            }
        }
    }

    // set value from row
    void SetValue(T setValue)
    {
        isNull = false;
        value = setValue;
    }

    /* *
     * length is final length
     * @return
     */
    int32_t CompactLength()
    {
        if (isNull) {
            return PrefixLen;
        }

        if constexpr (std::is_same_v<T, std::string_view>) {
            // for varchar
            uint8_t rowLenSize = CalMetaSize();
            return PrefixLen + rowLenSize + value.length();
        } else if constexpr (std::is_same_v<T, BaseVector*>) {
            return CompactArrayLength(value);
        } else if constexpr (std::is_same_v<T, std::pair<BaseVector*, BaseVector*>>) {
            // for map, there is two array
            return CompactMapLength();
        } else if constexpr (std::is_same_v<T, std::vector<BaseVector*>>) {
            return CompactStructLength();
        } else {
            return PrefixLen + CalMetaSize();
        }
    }

    /**
     * Compute the array final length
     */
    int32_t CompactArrayLength(BaseVector* bv)
    {
        if (isNull) {
            return PrefixLen;
        }
        int32_t arraySize = bv->GetSize();
        uint8_t arrayMetaSize = CompactNonNegLen(arraySize);
        return PrefixLen + arrayMetaSize + CompactBaseVectorLength(bv);
    }

    /**
     * Compute the map final length
     */
    int32_t CompactMapLength()
    {
        if (isNull) {
            return PrefixLen;
        }
        return PrefixLen + CompactArrayLength(value.first) + CompactArrayLength(value.second);
    }

    int32_t CompactStructLength()
    {
        if (isNull) {
            return PrefixLen;
        }
        uint8_t structMetaSize = CompactNonNegLen(value.size());
        int32_t total_length = PrefixLen + structMetaSize;
        for (auto i = 0; i < value.size(); i++) {
            total_length += CompactArrayLength(value[i]);
        }
        return total_length;
    }

    int32_t CompactBaseVectorLength(BaseVector* bv)
    {
        DataTypeId arrayDataTypeId = bv->GetTypeId();
        switch (arrayDataTypeId) {
            case OMNI_BYTE:
                return CalElementSize<OMNI_BYTE>(bv);
                break;
            case OMNI_SHORT:
                return CalElementSize<OMNI_SHORT>(bv);
                break;
            case OMNI_INT:
                return CalElementSize<OMNI_INT>(bv);
                break;
            case OMNI_DATE32:
                return CalElementSize<OMNI_DATE32>(bv);
                break;
            case OMNI_LONG:
                return CalElementSize<OMNI_LONG>(bv);
                break;
            case OMNI_TIMESTAMP:
                return CalElementSize<OMNI_TIMESTAMP>(bv);
                break;
            case OMNI_DECIMAL64:
                return CalElementSize<OMNI_DECIMAL64>(bv);
                break;
            case OMNI_DECIMAL128:
                return CalElementSize<OMNI_DECIMAL128>(bv);
                break;
            case OMNI_CHAR:
                return CalElementSize<OMNI_CHAR>(bv);
                break;
            case OMNI_VARCHAR:
                return CalElementSize<OMNI_VARCHAR>(bv);
                break;
            case OMNI_DOUBLE:
                return CalElementSize<OMNI_DOUBLE>(bv);
                break;
            case OMNI_BOOLEAN:
                return CalElementSize<OMNI_BOOLEAN>(bv);
                break;
            case OMNI_VARBINARY:
                return CalElementSize<OMNI_VARBINARY>(bv);
                break;
            case OMNI_ARRAY:
                return CalArrayElementSize(bv);
                break;
            case OMNI_ROW:
                return CalStructElementSize(bv);
                break;
            case OMNI_MAP:
                return CalMapElementSize(bv);
            default:
                throw omniruntime::exception::OmniException(
                    "UNSUPPORTED_ERROR",
                    "This type not supported yet: typeId=" +
                        std::to_string(static_cast<int32_t>(bv->GetTypeId())) +
                        ", encoding=" +
                        std::to_string(static_cast<int32_t>(bv->GetEncoding())) +
                        ", size=" + std::to_string(bv->GetSize()));
        }
    }

    // Payload byte count. Must be int32_t: uint8_t truncated ARRAY encodings >255 bytes.
    template <DataTypeId id>
    int32_t CalElementSize(BaseVector* bv)
    {
        int32_t elementSize = 0;
        int32_t arraySize = bv->GetSize();
        using elementT = typename NativeType<id>::type;
        if (bv->GetEncoding() == OMNI_DICTIONARY) {
            SerializedValue<elementT, OMNI_DICTIONARY> serializedValue;
            for (int32_t index = 0; index < arraySize; index++) {
                serializedValue.TransValue(bv, index);
                elementSize += serializedValue.CompactLength();
            }
        } else if (bv->GetEncoding() == OMNI_ENCODING_CONST) {
            SerializedValue<elementT, OMNI_ENCODING_CONST> serializedValue;
            for (int32_t index = 0; index < arraySize; index++) {
                serializedValue.TransValue(bv, index);
                elementSize += serializedValue.CompactLength();
            }
        } else {
            SerializedValue<elementT> serializedValue;
            for (int32_t index = 0; index < arraySize; index++) {
                serializedValue.TransValue(bv, index);
                elementSize += serializedValue.CompactLength();
            }
        }
        return elementSize;
    }

    // array (OMNI_ARRAY) element size computed via SerializedValue<BaseVector*, OMNI_ENCODING_ARRAY>
    // so TransValue goes to ArrayVector::GetValue (correct virtual dispatch) instead of a flat Vector<T> cast.
    int32_t CalArrayElementSize(BaseVector* bv)
    {
        int32_t elementSize = 0;
        int32_t arraySize = bv->GetSize();
        auto *arrayVector = static_cast<ArrayVector *>(bv);
        SerializedValue<BaseVector*, OMNI_ENCODING_ARRAY> serializedValue;
        for (int32_t index = 0; index < arraySize; index++) {

            if (bv->IsNull(index)) {
                serializedValue.SetNull();
            } else {
                const int64_t startOffset = arrayVector->GetOffset(index);
                const int64_t elementCount = arrayVector->GetSize(index);
                // Slice returns an owning raw pointer. Keep it alive while CompactLength
                // recursively inspects the element vector, then release it on this scope exit.
                std::unique_ptr<BaseVector> elementVector(
                    arrayVector->GetElementVector()->Slice(startOffset, elementCount, false));
                serializedValue.SetValue(elementVector.get());
                elementSize += serializedValue.CompactLength();
                continue;
            }
            elementSize += serializedValue.CompactLength();
        }
        return elementSize;
    }

    // struct (OMNI_ROW) element size computed via SerializedValue<std::vector<BaseVector*>, OMNI_ENCODING_STRUCT>
    // so TransValue goes to RowVector::GetValue (correct virtual dispatch) instead of a flat Vector<T> cast.
    int32_t CalStructElementSize(BaseVector* bv)
    {
        int32_t elementSize = 0;
        int32_t arraySize = bv->GetSize();
        auto *rowVector = static_cast<RowVector *>(bv);
        // Collect children exactly like RowVector::GetValue (write path) does: children_ only.
        // Size calc and serialization must stay symmetric, otherwise the census computed here
        // no longer matches the bytes written by SerializeStructElements (FillBuffer invariant).
        std::vector<BaseVector *> children;
        children.reserve(rowVector->ChildSize());
        for (int32_t childIndex = 0; childIndex < rowVector->ChildSize(); ++childIndex) {
            children.push_back(rowVector->ChildAt(childIndex).get());
        }
        SerializedValue<std::vector<BaseVector*>, OMNI_ENCODING_STRUCT> serializedValue;
        for (int32_t index = 0; index < arraySize; index++) {
            if (bv->IsNull(index)) {
                serializedValue.SetNull();
                elementSize += serializedValue.CompactLength();
                continue;
            }

            std::vector<std::unique_ptr<BaseVector>> childVectors;
            std::vector<BaseVector *> childPointers;
            childVectors.reserve(children.size());
            childPointers.reserve(children.size());
            for (auto *child : children) {
                childVectors.emplace_back(child->Slice(index, 1, false));
                childPointers.push_back(childVectors.back().get());
            }
            serializedValue.SetValue(std::move(childPointers));
            elementSize += serializedValue.CompactLength();
        }
        return elementSize;
    }

    // map (OMNI_MAP) element size computed via SerializedValue<std::pair<BaseVector*, BaseVector*>, OMNI_ENCODING_MAP>
    // so TransValue goes to MapVector::GetValue (correct virtual dispatch) instead of a flat Vector<T> cast.
    int32_t CalMapElementSize(BaseVector* bv)
    {
        int32_t elementSize = 0;
        int32_t arraySize = bv->GetSize();
        auto *mapVector = static_cast<MapVector *>(bv);
        SerializedValue<std::pair<BaseVector*, BaseVector*>, OMNI_ENCODING_MAP> serializedValue;
        for (int32_t index = 0; index < arraySize; index++) {
            if (bv->IsNull(index)) {
                serializedValue.SetNull();
            } else {
                const int64_t startOffset = mapVector->GetOffset(index);
                const int64_t elementCount = mapVector->GetSize(index);
                // Both slices are owned only for this length calculation.
                std::unique_ptr<BaseVector> keyVector(
                    mapVector->GetKeyVector()->Slice(startOffset, elementCount, false));
                std::unique_ptr<BaseVector> valueVector(
                    mapVector->GetValueVector()->Slice(startOffset, elementCount, false));
                serializedValue.SetValue(std::make_pair(keyVector.get(), valueVector.get()));
                elementSize += serializedValue.CompactLength();
                continue;
            }
            elementSize += serializedValue.CompactLength();
        }
        return elementSize;
    }

    /* *
     * 1. If the data is a string, the function checks whether the string is empty and sets a flag accordingly.
     * The function then takes the length of the string and stores the length in a buffer.
     * Finally, the function copies the contents of the string into the buffer.
     * 2. If the data is of Decimal128 type, floating point type,
     * or Boolean type, the function copies the data to the buffer.
     * 3.  If the data is an integer type, and the data is negative,
     * the function inverts the data and sets a flag accordingly.
     * The function then calculates the number of bytes required for the data and copies the data into the buffer.
     *
     * @return a pointer to the buffer, pointing to the next free position.
     */
    uint8_t CalMetaSize()
    {
        if constexpr (std::is_same_v<T, std::string_view>) {
            // for varchar
            return CompactNonNegLen(value.length());
        } else if constexpr (std::is_same_v<T, double>) {
            return BIT_8;
        } else if constexpr (std::is_same_v<T, type::Decimal128>) {
            // decimal is fix 16 bit
            return BIT_16;
        } else if constexpr (std::is_same_v<T, bool>) {
            // bool value is in meta data
            return 0;
        } else {
            auto tmp = value;
            if (value < 0) {
                tmp = ~value;
            }
            return CompactNonNegLen(tmp);
        }
    }

    /* *
     *
     * @param writeBuffer : start point
     * @return writeBuffer + CompactLength()
     */
    uint8_t *WriteBuffer(uint8_t *writeBuffer) override
    {
        if constexpr (std::is_same_v<T, std::string_view>) {
            return WriteVarcharBuffer(writeBuffer);
        } else if constexpr (std::is_same_v<T, BaseVector*>) {
            return WriteArrayBuffer(writeBuffer);
        } else if constexpr (std::is_same_v<T, std::pair<BaseVector*, BaseVector*>>) {
            return WriteMapBuffer(writeBuffer);
        } else if constexpr (std::is_same_v<T, std::vector<BaseVector*>>) {
            return WriteStructBuffer(writeBuffer);
        } else {
            if (isNull) {
                *writeBuffer = (FIX_BIT | (0x1 << NULL_POS));
                ++writeBuffer;
                return writeBuffer;
            }
            if constexpr (std::is_same_v<T, type::Decimal128>) {
                // fix len for decimal
                *writeBuffer = (FIX_BIT | (0x0 << NULL_POS) | BIT_16);
                ++writeBuffer;
                std::copy(reinterpret_cast<uint8_t *>(&value), reinterpret_cast<uint8_t *>(&value) + BIT_16,
                    writeBuffer);
                return writeBuffer + BIT_16;
            } else if constexpr (std::is_same_v<T, double>) {
                // fix len for decimal
                *writeBuffer = (FIX_BIT | (0x0 << NULL_POS) | BIT_8);
                ++writeBuffer;
                std::copy(reinterpret_cast<uint8_t *>(&value), reinterpret_cast<uint8_t *>(&value) + BIT_8,
                    writeBuffer);
#ifdef DEBUG
                LogDebug("double offset is %d\n", 1 + BIT_8);
#endif
                return writeBuffer + BIT_8;
            } else if constexpr (std::is_same_v<T, bool>) {
                // bool is too simple, so we put value in last bit of meta value
                *writeBuffer = (FIX_BIT | (0x0 << NULL_POS) | (value & 0x01));
                return writeBuffer + BIT_1;
            } else {
                return WriteFixValueNoNullBuffer(writeBuffer);
            }
        }
    }

private:
    uint8_t *WriteFixValueNoNullBuffer(uint8_t *writeBuffer)
    {
        auto tmp = value;
        bool neg = false;
        if (value < 0) {
            tmp = ~value;
            neg = true;
        }
        uint8_t rowLenSize = CompactNonNegLen(tmp);
        *writeBuffer = (FIX_BIT | (isNull << NULL_POS) | (neg << NEG_POS) | rowLenSize);
        ++writeBuffer;
        std::copy(reinterpret_cast<uint8_t *>(&tmp), reinterpret_cast<uint8_t *>(&tmp) + rowLenSize, writeBuffer);
#ifdef DEBUG
        LogDebug("fix value offset is %d\n", 1 + rowLenSize);
#endif
        return writeBuffer + rowLenSize;
    }

    uint8_t *WriteVarcharBuffer(uint8_t *writeBuffer)
    {
        if (isNull) {
            *writeBuffer = (FIX_BIT | (0x1 << NULL_POS));
            ++writeBuffer;
            return writeBuffer;
        }
        int32_t len = value.length();
        uint8_t rowLenSize = CalMetaSize();
        *writeBuffer = (FIX_BIT | (isNull << NULL_POS) | rowLenSize);
        ++writeBuffer;
        std::copy(reinterpret_cast<uint8_t *>(&len), reinterpret_cast<uint8_t *>(&len) + rowLenSize, writeBuffer);
        writeBuffer += rowLenSize;
        std::copy(reinterpret_cast<const uint8_t *>(value.data()),
            reinterpret_cast<const uint8_t *>(value.data()) + value.size(), writeBuffer);
#ifdef DEBUG
        LogDebug("row write str value: offset in writebuffer is %d\n", 1 + rowLenSize + value.size());
#endif
        return writeBuffer + value.size();
    }

    uint8_t *WriteArrayBuffer(uint8_t *writeBuffer)
    {
        return WriteBaseVectorBuffer(writeBuffer, value);
    }

    uint8_t *WriteBaseVectorBuffer(uint8_t *writeBuffer, BaseVector* bv)
    {
        if (isNull || bv == nullptr) {
            *writeBuffer = (FIX_BIT | (0x1 << NULL_POS));
            ++writeBuffer;
            return writeBuffer;
        }

        int32_t arraySize = bv->GetSize();
        uint8_t rowArraySize = CompactNonNegLen(arraySize);
        *writeBuffer = (FIX_BIT | (isNull << NULL_POS) | rowArraySize);
        ++writeBuffer;
        std::copy(reinterpret_cast<uint8_t *>(&arraySize), reinterpret_cast<uint8_t *>(&arraySize) + rowArraySize, writeBuffer);
        writeBuffer += rowArraySize;
        return SerializedVector(writeBuffer, bv);
    }

    uint8_t *SerializedVector(uint8_t *writeBuffer, BaseVector* bv)
    {
        Encoding arrayEncoding = bv->GetEncoding();
        DataTypeId arrayDataTypeId = bv->GetTypeId();
        switch (arrayDataTypeId) {
            case OMNI_BYTE:
                return SerializeArrayElements<OMNI_BYTE>(writeBuffer, bv);
                break;
            case OMNI_SHORT:
                return SerializeArrayElements<OMNI_SHORT>(writeBuffer, bv);
                break;
            case OMNI_INT:
                return SerializeArrayElements<OMNI_INT>(writeBuffer, bv);
                break;
            case OMNI_DATE32:
                return SerializeArrayElements<OMNI_DATE32>(writeBuffer, bv);
                break;
            case OMNI_LONG:
                return SerializeArrayElements<OMNI_LONG>(writeBuffer, bv);
                break;
            case OMNI_TIMESTAMP:
                return SerializeArrayElements<OMNI_TIMESTAMP>(writeBuffer, bv);
                break;
            case OMNI_DECIMAL64:
                return SerializeArrayElements<OMNI_DECIMAL64>(writeBuffer, bv);
                break;
            case OMNI_DECIMAL128:
                return SerializeArrayElements<OMNI_DECIMAL128>(writeBuffer, bv);
                break;
            case OMNI_CHAR:
                return SerializeArrayElements<OMNI_CHAR>(writeBuffer, bv);
                break;
            case OMNI_VARCHAR:
                return SerializeArrayElements<OMNI_VARCHAR>(writeBuffer, bv);
                break;
            case OMNI_DOUBLE:
                return SerializeArrayElements<OMNI_DOUBLE>(writeBuffer, bv);
                break;
            case OMNI_BOOLEAN:
                return SerializeArrayElements<OMNI_BOOLEAN>(writeBuffer, bv);
                break;
            case OMNI_VARBINARY:
                return SerializeArrayElements<OMNI_VARBINARY>(writeBuffer, bv);
                break;
            case OMNI_ARRAY:
                return SerializeArrayElem(writeBuffer, bv);
                break;
            case OMNI_ROW:
                return SerializeStructElements(writeBuffer, bv);
                break;
            case OMNI_MAP:
                return SerializeMapElements(writeBuffer, bv);
            default:
                throw omniruntime::exception::OmniException(
                    "UNSUPPORTED_ERROR",
                    "This type not supported yet: typeId=" +
                        std::to_string(static_cast<int32_t>(bv->GetTypeId())) +
                        ", encoding=" +
                        std::to_string(static_cast<int32_t>(bv->GetEncoding())) +
                        ", size=" + std::to_string(bv->GetSize()));
        }
    }

    template <DataTypeId id>
    uint8_t* SerializeArrayElements(uint8_t* writeBuffer, BaseVector* bv)
    {
        int32_t arraySize = bv->GetSize();
        using elementT = typename NativeType<id>::type;
        if (bv->GetEncoding() == OMNI_DICTIONARY) {
            SerializedValue<elementT, OMNI_DICTIONARY> serializedValue;
            for (int32_t index = 0; index < arraySize; index++) {
                serializedValue.TransValue(bv, index);
                writeBuffer = serializedValue.WriteBuffer(writeBuffer);
            }
        } else if (bv->GetEncoding() == OMNI_ENCODING_CONST) {
            SerializedValue<elementT, OMNI_ENCODING_CONST> serializedValue;
            for (int32_t index = 0; index < arraySize; index++) {
                serializedValue.TransValue(bv, index);
                writeBuffer = serializedValue.WriteBuffer(writeBuffer);
            }
        } else {
            SerializedValue<elementT> serializedValue;
            for (int32_t index = 0; index < arraySize; index++) {
                serializedValue.TransValue(bv, index);
                writeBuffer = serializedValue.WriteBuffer(writeBuffer);
            }
        }
        delete bv;
        return writeBuffer;
    }

    uint8_t *SerializeArrayElem(uint8_t *writeBuffer, BaseVector* bv)
    {
        int32_t arraySize = bv->GetSize();
        SerializedValue<BaseVector*, OMNI_ENCODING_ARRAY> serializedValue;
        for (int32_t index = 0; index < arraySize; index++) {
            serializedValue.TransValue(bv, index);
            writeBuffer = serializedValue.WriteBuffer(writeBuffer);
        }
        delete bv;
        return writeBuffer;
    }

    uint8_t *SerializeStructElements(uint8_t *writeBuffer, BaseVector* bv)
    {
        int32_t arraySize = bv->GetSize();
        SerializedValue<std::vector<BaseVector*>, OMNI_ENCODING_STRUCT> serializedValue;
        for (int32_t index = 0; index < arraySize; index++) {
            serializedValue.TransValue(bv, index);
            writeBuffer = serializedValue.WriteBuffer(writeBuffer);
        }
        delete bv;
        return writeBuffer;
    }

    uint8_t *SerializeMapElements(uint8_t *writeBuffer, BaseVector* bv)
    {
        int32_t arraySize = bv->GetSize();
        SerializedValue<std::pair<BaseVector*, BaseVector*>, OMNI_ENCODING_MAP> serializedValue;
        for (int32_t index = 0; index < arraySize; index++) {
            serializedValue.TransValue(bv, index);
            writeBuffer = serializedValue.WriteBuffer(writeBuffer);
        }
        delete bv;
        return writeBuffer;
    }

    uint8_t *WriteMapBuffer(uint8_t *writeBuffer)
    {
        if (isNull) {
            *writeBuffer = (FIX_BIT | (0x1 << NULL_POS));
            ++writeBuffer;
            return writeBuffer;
        }

        *writeBuffer = FIX_BIT;
        ++writeBuffer;
        writeBuffer = WriteBaseVectorBuffer(writeBuffer, value.first);
        writeBuffer = WriteBaseVectorBuffer(writeBuffer, value.second);
        return writeBuffer;
    }

    uint8_t *WriteStructBuffer(uint8_t *writeBuffer)
    {
        if (isNull) {
            *writeBuffer = (FIX_BIT | (0x1 << NULL_POS));
            ++writeBuffer;
            return writeBuffer;
        }

        int32_t structSize = value.size();
        uint8_t rowStructSize = CompactNonNegLen(structSize);
        *writeBuffer = (FIX_BIT | rowStructSize);
        ++writeBuffer;
        std::copy(reinterpret_cast<uint8_t *>(&structSize), reinterpret_cast<uint8_t *>(&structSize) + rowStructSize, writeBuffer);
        writeBuffer += rowStructSize;

        // For struct, consider as multi ARRAY to serialize.
        for (auto i = 0; i < structSize; i++) {
            writeBuffer = WriteBaseVectorBuffer(writeBuffer, value[i]);
        }
        return writeBuffer;
    }

    using VectorType = std::conditional_t<std::is_same_v<T, std::string_view>,
        Vector<LargeStringContainer<std::string_view>>, Vector<T>>;
    using DicVectorType = Vector<DictionaryContainer<T>>;
    T value;
};

/*
 * Zero-materialization row serialization (exp-005 / P2-1): serialize one row of a complex
 * column straight from the source vector keyed by (vector, rowIndex), instead of materializing
 * a one-row slice tree per row (RowVector::GetValue / ArrayVector::GetValue / MapVector::GetValue
 * in TransValue) and re-slicing inside CompactLength. Equivalence per type (source row i; null
 * rows return PrefixLen on both paths):
 * - ARRAY: GetValue(i) is elements->Slice(off, n) and slice element k === source element off+k
 *   (value, null bit, nested offsets), so per-element recursion over [off, off+n) matches
 *   CompactArrayLength(slice) / WriteBaseVectorBuffer(slice) byte for byte.
 * - ROW: GetValue(i) fields are child->Slice(i, 1) and slice element 0 === source child row i,
 *   so the single-element-array encoding of (child, i) matches WriteBaseVectorBuffer(childSlice)
 *   exactly (CompactNonNegLen(1) == 1).
 * - MAP: key/value segment recursion over [off, off+n) matches the sliced pair from GetValue(i).
 * Scalars keep the SerializedValue path on a stack instance (no allocation), same as the legacy
 * per-element loops in CalElementSize / SerializeArrayElements.
 */
namespace rowdirect {

inline int32_t CompactAtRow(BaseVector *vec, int32_t rowIndex);
inline uint8_t *WriteAtRow(BaseVector *vec, int32_t rowIndex, uint8_t *writeBuffer);

using CompactAtRowFuncPtr = int32_t (*)(BaseVector *, int32_t);
using WriteAtRowFuncPtr = uint8_t *(*)(BaseVector *, int32_t, uint8_t *);

template <type::DataTypeId id, Encoding encoding = OMNI_FLAT>
int32_t CompactScalarAtRow(BaseVector *vec, int32_t rowIndex)
{
    using T = typename NativeType<id>::type;
    SerializedValue<T, encoding> value;
    value.TransValue(vec, rowIndex);
    return value.CompactLength();
}

template <type::DataTypeId id, Encoding encoding = OMNI_FLAT>
uint8_t *WriteScalarAtRow(BaseVector *vec, int32_t rowIndex, uint8_t *writeBuffer)
{
    using T = typename NativeType<id>::type;
    SerializedValue<T, encoding> value;
    value.TransValue(vec, rowIndex);
    return value.WriteBuffer(writeBuffer);
}

#define TMP_DIRECT_FUNC_CALL(FUNC, ...) (FUNC<__VA_ARGS__>)

#define DIRECT_ROW_CENTER_DEF(COMPACT_CENTER, WRITE_CENTER, ENCODING_VAL)                             \
    static std::vector<CompactAtRowFuncPtr> COMPACT_CENTER = { nullptr,                               \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_INT, ENCODING_VAL),                       \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                      \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_DOUBLE, ENCODING_VAL),                    \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_BOOLEAN, ENCODING_VAL),                   \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_SHORT, ENCODING_VAL),                     \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                      \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_DECIMAL128, ENCODING_VAL),                \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_INT, ENCODING_VAL),                       \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                      \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_INT, ENCODING_VAL),                       \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                      \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_VARCHAR, ENCODING_VAL),                   \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_VARCHAR, ENCODING_VAL),                   \
        nullptr,                                                                                      \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_BYTE, ENCODING_VAL),                      \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_INT, ENCODING_VAL),                       \
        TMP_DIRECT_FUNC_CALL(CompactScalarAtRow, type::OMNI_VARBINARY, ENCODING_VAL),                 \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr };                                                                                    \
    static std::vector<WriteAtRowFuncPtr> WRITE_CENTER = { nullptr,                                   \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_INT, ENCODING_VAL),                         \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                        \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_DOUBLE, ENCODING_VAL),                      \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_BOOLEAN, ENCODING_VAL),                     \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_SHORT, ENCODING_VAL),                       \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                        \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_DECIMAL128, ENCODING_VAL),                  \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_INT, ENCODING_VAL),                         \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                        \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_INT, ENCODING_VAL),                         \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                        \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_LONG, ENCODING_VAL),                        \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_VARCHAR, ENCODING_VAL),                     \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_VARCHAR, ENCODING_VAL),                     \
        nullptr,                                                                                      \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_BYTE, ENCODING_VAL),                        \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_INT, ENCODING_VAL),                         \
        TMP_DIRECT_FUNC_CALL(WriteScalarAtRow, type::OMNI_VARBINARY, ENCODING_VAL),                   \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr,                                                                                      \
        nullptr };

DIRECT_ROW_CENTER_DEF(CompactFlatAtRowCenter, WriteFlatAtRowCenter, OMNI_FLAT)
DIRECT_ROW_CENTER_DEF(CompactDictAtRowCenter, WriteDictAtRowCenter, OMNI_DICTIONARY)
DIRECT_ROW_CENTER_DEF(CompactConstAtRowCenter, WriteConstAtRowCenter, OMNI_ENCODING_CONST)

inline CompactAtRowFuncPtr LookupCompactFunc(Encoding enc, type::DataTypeId id)
{
    const std::vector<CompactAtRowFuncPtr> *table = nullptr;
    switch (enc) {
        case OMNI_FLAT:
            table = &CompactFlatAtRowCenter;
            break;
        case OMNI_DICTIONARY:
            table = &CompactDictAtRowCenter;
            break;
        case OMNI_ENCODING_CONST:
            table = &CompactConstAtRowCenter;
            break;
        default:
            break;
    }
    if (table == nullptr || static_cast<size_t>(id) >= table->size() || (*table)[id] == nullptr) {
        throw exception::OmniException("UNSUPPORTED_ERROR",
            "rowdirect: unsupported scalar column typeId=" + std::to_string(static_cast<int>(id)) +
            " encoding=" + std::to_string(static_cast<int>(enc)));
    }
    return (*table)[id];
}

inline WriteAtRowFuncPtr LookupWriteFunc(Encoding enc, type::DataTypeId id)
{
    const std::vector<WriteAtRowFuncPtr> *table = nullptr;
    switch (enc) {
        case OMNI_FLAT:
            table = &WriteFlatAtRowCenter;
            break;
        case OMNI_DICTIONARY:
            table = &WriteDictAtRowCenter;
            break;
        case OMNI_ENCODING_CONST:
            table = &WriteConstAtRowCenter;
            break;
        default:
            break;
    }
    if (table == nullptr || static_cast<size_t>(id) >= table->size() || (*table)[id] == nullptr) {
        throw exception::OmniException("UNSUPPORTED_ERROR",
            "rowdirect: unsupported scalar column typeId=" + std::to_string(static_cast<int>(id)) +
            " encoding=" + std::to_string(static_cast<int>(enc)));
    }
    return (*table)[id];
}

inline int32_t CompactArraySegmentAtRow(BaseVector *elements, int32_t offset, int32_t n)
{
    int32_t len = BaseSerialize::PrefixLen + BaseSerialize::CompactNonNegLen(n);
    for (int32_t k = 0; k < n; ++k) {
        len += CompactAtRow(elements, offset + k);
    }
    return len;
}

inline int32_t CompactArrayAtRow(ArrayVector *vec, int32_t rowIndex)
{
    if (vec->IsNull(rowIndex)) {
        return BaseSerialize::PrefixLen;
    }
    int64_t offset = vec->GetOffset(rowIndex);
    int32_t n = static_cast<int32_t>(vec->GetSize(rowIndex));
    return CompactArraySegmentAtRow(vec->GetElementVector().get(), static_cast<int32_t>(offset), n);
}

inline int32_t CompactMapAtRow(MapVector *vec, int32_t rowIndex)
{
    if (vec->IsNull(rowIndex)) {
        return BaseSerialize::PrefixLen;
    }
    int64_t offset = vec->GetOffset(rowIndex);
    int32_t n = static_cast<int32_t>(vec->GetSize(rowIndex));
    return BaseSerialize::PrefixLen
        + CompactArraySegmentAtRow(vec->GetKeyVector().get(), static_cast<int32_t>(offset), n)
        + CompactArraySegmentAtRow(vec->GetValueVector().get(), static_cast<int32_t>(offset), n);
}

inline int32_t CompactRowAtRow(RowVector *vec, int32_t rowIndex)
{
    if (vec->IsNull(rowIndex)) {
        return BaseSerialize::PrefixLen;
    }
    int32_t childCount = vec->ChildSize();
    // Each field is written as a single-element array (WriteBaseVectorBuffer of child->Slice(i,1)):
    // PrefixLen + CompactNonNegLen(1) == PrefixLen + 1, then the one field element.
    int32_t len = BaseSerialize::PrefixLen + BaseSerialize::CompactNonNegLen(childCount);
    for (int32_t c = 0; c < childCount; ++c) {
        len += BaseSerialize::PrefixLen + 1 + CompactAtRow(vec->ChildAt(c).get(), rowIndex);
    }
    return len;
}

inline uint8_t *WriteArraySegmentAtRow(BaseVector *elements, int32_t offset, int32_t n, uint8_t *writeBuffer)
{
    uint8_t metaSize = BaseSerialize::CompactNonNegLen(n);
    *writeBuffer = (BaseSerialize::FIX_BIT | metaSize);
    ++writeBuffer;
    std::copy(reinterpret_cast<const uint8_t *>(&n), reinterpret_cast<const uint8_t *>(&n) + metaSize, writeBuffer);
    writeBuffer += metaSize;
    for (int32_t k = 0; k < n; ++k) {
        writeBuffer = WriteAtRow(elements, offset + k, writeBuffer);
    }
    return writeBuffer;
}

inline uint8_t *WriteArrayAtRow(ArrayVector *vec, int32_t rowIndex, uint8_t *writeBuffer)
{
    if (vec->IsNull(rowIndex)) {
        *writeBuffer = (BaseSerialize::FIX_BIT | (0x1 << BaseSerialize::NULL_POS));
        return writeBuffer + BaseSerialize::PrefixLen;
    }
    int64_t offset = vec->GetOffset(rowIndex);
    int32_t n = static_cast<int32_t>(vec->GetSize(rowIndex));
    return WriteArraySegmentAtRow(vec->GetElementVector().get(), static_cast<int32_t>(offset), n, writeBuffer);
}

inline uint8_t *WriteMapAtRow(MapVector *vec, int32_t rowIndex, uint8_t *writeBuffer)
{
    if (vec->IsNull(rowIndex)) {
        *writeBuffer = (BaseSerialize::FIX_BIT | (0x1 << BaseSerialize::NULL_POS));
        return writeBuffer + BaseSerialize::PrefixLen;
    }
    *writeBuffer = BaseSerialize::FIX_BIT;
    ++writeBuffer;
    int64_t offset = vec->GetOffset(rowIndex);
    int32_t n = static_cast<int32_t>(vec->GetSize(rowIndex));
    writeBuffer = WriteArraySegmentAtRow(vec->GetKeyVector().get(), static_cast<int32_t>(offset), n, writeBuffer);
    return WriteArraySegmentAtRow(vec->GetValueVector().get(), static_cast<int32_t>(offset), n, writeBuffer);
}

inline uint8_t *WriteRowAtRow(RowVector *vec, int32_t rowIndex, uint8_t *writeBuffer)
{
    if (vec->IsNull(rowIndex)) {
        *writeBuffer = (BaseSerialize::FIX_BIT | (0x1 << BaseSerialize::NULL_POS));
        return writeBuffer + BaseSerialize::PrefixLen;
    }
    int32_t childCount = vec->ChildSize();
    uint8_t metaSize = BaseSerialize::CompactNonNegLen(childCount);
    *writeBuffer = (BaseSerialize::FIX_BIT | metaSize);
    ++writeBuffer;
    std::copy(reinterpret_cast<const uint8_t *>(&childCount),
        reinterpret_cast<const uint8_t *>(&childCount) + metaSize, writeBuffer);
    writeBuffer += metaSize;
    for (int32_t c = 0; c < childCount; ++c) {
        // Single-element array encoding of field c: meta byte (FIX_BIT | 1) + one count byte.
        *writeBuffer = (BaseSerialize::FIX_BIT | 0x1);
        ++writeBuffer;
        *writeBuffer = 0x1;
        ++writeBuffer;
        writeBuffer = WriteAtRow(vec->ChildAt(c).get(), rowIndex, writeBuffer);
    }
    return writeBuffer;
}

inline int32_t CompactAtRow(BaseVector *vec, int32_t rowIndex)
{
    switch (vec->GetTypeId()) {
        case type::OMNI_ARRAY:
            return CompactArrayAtRow(static_cast<ArrayVector *>(vec), rowIndex);
        case type::OMNI_MAP:
            return CompactMapAtRow(static_cast<MapVector *>(vec), rowIndex);
        case type::OMNI_ROW:
            return CompactRowAtRow(static_cast<RowVector *>(vec), rowIndex);
        default:
            return LookupCompactFunc(vec->GetEncoding(), vec->GetTypeId())(vec, rowIndex);
    }
}

inline uint8_t *WriteAtRow(BaseVector *vec, int32_t rowIndex, uint8_t *writeBuffer)
{
    switch (vec->GetTypeId()) {
        case type::OMNI_ARRAY:
            return WriteArrayAtRow(static_cast<ArrayVector *>(vec), rowIndex, writeBuffer);
        case type::OMNI_MAP:
            return WriteMapAtRow(static_cast<MapVector *>(vec), rowIndex, writeBuffer);
        case type::OMNI_ROW:
            return WriteRowAtRow(static_cast<RowVector *>(vec), rowIndex, writeBuffer);
        default:
            return LookupWriteFunc(vec->GetEncoding(), vec->GetTypeId())(vec, rowIndex, writeBuffer);
    }
}

// Complex columns eligible for the direct path; unexpected encodings stay on the legacy path.
inline bool IsDirectColumn(type::DataTypeId id, Encoding enc)
{
    if (id != type::OMNI_ARRAY && id != type::OMNI_MAP && id != type::OMNI_ROW) {
        return false;
    }
    return enc == OMNI_FLAT || enc == OMNI_ENCODING_ARRAY || enc == OMNI_ENCODING_MAP
        || enc == OMNI_ENCODING_STRUCT;
}

} // namespace rowdirect
}
}
#endif // OMNI_RUNTIME_OMNI_ROW_VALUE_H
