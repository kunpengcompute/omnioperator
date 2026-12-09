/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * OmniOperator is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

/*
 * @Description: array hash table
 */

#ifndef OMNI_RUNTIME_ARRAY_MAP_H
#define OMNI_RUNTIME_ARRAY_MAP_H

#include "base_hash_map.h"

namespace omniruntime {
namespace op {
/**
 * Array Map
 * - Customized for join
 * - Use key as index in table
 * - Do not support Rehash
 */
template <typename ValueType, typename Allocator,
          std::enable_if_t<std::is_move_constructible_v<ValueType> &&
                           (std::is_move_assignable_v<ValueType> || std::is_copy_assignable_v<ValueType>)> * = nullptr>
// template <typename ValueType, typename Allocator>
class ArrayMap {
public:
    using Slot = ValueType;
    using ResultType = InsertResult<ValueType>;

public:
    ArrayMap(int64_t defaultSize = 16)
    {
        allocator.Allocate(defaultSize * sizeof(Slot), &address);
        allocator.Allocate(sizeof(Slot), &nullAddress);
        isAssigned = new bool[defaultSize];
        memset_sp(isAssigned, sizeof(bool) * defaultSize, 0, sizeof(bool) * defaultSize);
        slots = reinterpret_cast<Slot *>(address);
        nullSlot = reinterpret_cast<Slot>(nullAddress);
        elementsSize = 0;
        capacity = defaultSize * sizeof(Slot);
        size = defaultSize;
    }

    ArrayMap(const ArrayMap &) = delete;

    ArrayMap(ArrayMap &&o) = delete;

    ArrayMap &operator=(const ArrayMap &) = delete;

    ArrayMap &operator=(ArrayMap &&) = delete;

    size_t GetElementsSize() const { return elementsSize; }

    ALWAYS_INLINE void AddElementsSize(size_t size) { elementsSize += size; }

    InsertResult<ValueType> InsertJoinKeysToHashmap(size_t pos)
    {
        bool inserted = false;

        if (not isAssigned[pos]) {
            inserted = true;
            isAssigned[pos] = true;
            ++elementsSize;
        }
        return InsertResult<ValueType>(slots[pos], inserted);
    }

    InsertResult<ValueType> InsertNullKeysToHashmap()
    {
        bool inserted = false;

        if (!isNullAssigned) {
            inserted = true;
            isNullAssigned = true;
        }
        return InsertResult<ValueType>(nullSlot, inserted);
    }

    ALWAYS_INLINE InsertResult<ValueType> FindValueFromHashmap(int64_t pos)
    {
        return InsertResult<ValueType>(slots[pos], isAssigned[pos]);
    }

    ALWAYS_INLINE InsertResult<ValueType> EmptyResult() { return InsertResult<ValueType>(slots[0], false); }

    ALWAYS_INLINE bool *GetAssigned() { return isAssigned; }

    ALWAYS_INLINE ValueType *GetSlots() { return slots; }

    ALWAYS_INLINE size_t Size() const { return size; }

    ALWAYS_INLINE ValueType TransformPtr(int64_t ptr) { return reinterpret_cast<ValueType>(ptr); }

    template <class Func> void ForEachValue(Func &&func)
    {
        int remainNum = elementsSize;
        int index = 0;
        while (remainNum) {
            while (not isAssigned[index]) {
                ++index;
            }
            func(slots[index], index);
            ++index;
            --remainNum;
        }
        if (isNullAssigned) {
            func(nullSlot, -1);
        }
        return;
    }

    template <class Func> void OutputEachValue(Func &&func, uint32_t &index, int remainNum)
    {
        while (remainNum) {
            while (not isAssigned[index]) {
                ++index;
            }
            func(slots[index], index);
            ++index;
            --remainNum;
        }
        // dont deal with nullSlot, it is in slots[0]
    }

    ~ArrayMap()
    {
        if constexpr (not std::is_trivially_destructible<Slot>::value) {
            DeconstructAllSlot();
        }
        allocator.Release(address, capacity);
        allocator.Release(nullAddress, sizeof(Slot));
        delete[] isAssigned;
    }

private:
    void DeconstructAllSlot()
    {
        int remainNum = elementsSize;
        int index = 0;
        while (remainNum) {
            while (not isAssigned[index]) {
                ++index;
            }
            slots[index].~Slot();
            ++index;
            --remainNum;
        }
        nullSlot.~Slot();
        return;
    }

    uint8_t *address;
    uint8_t *nullAddress;
    Allocator allocator;
    ValueType *slots;
    ValueType nullSlot;
    bool *isAssigned = nullptr;
    bool isNullAssigned = false;
    size_t elementsSize;
    uint64_t capacity;
    int64_t size;
};

template <typename ValueType> using DefaultArrayMap = ArrayMap<ValueType *, OmniHashmapAllocator>;
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_ARRAY_MAP_H
