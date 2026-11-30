/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "memory/allocator.h"
#include "type/data_type.h"

namespace omniruntime::vectorization {

// The key carries the original integer/decimal or the raw float/double bits.
class SparkPercentileState {
public:
    using Key = type::int128_t;

    SparkPercentileState(type::DataTypeId type, int scale) : type_(type), scale_(scale) {}
    static Key FloatKey(float value);
    static Key DoubleKey(double value);

    void Add(Key key, int64_t frequency);
    void Merge(std::string_view buffer);
    std::string Serialize() const;
    std::vector<double> Evaluate(const std::vector<double> &percentages, bool reverse) const;

private:
    struct Hash {
        size_t operator()(Key key) const;
    };

    template <typename T> struct StateAllocator {
        using value_type = T;
        using is_always_equal = std::true_type;

        StateAllocator() = default;
        template <typename U> StateAllocator(const StateAllocator<U> &) noexcept {}

        T *allocate(size_t count)
        {
            if (count > static_cast<size_t>(INT64_MAX) / sizeof(T)) {
                throw std::bad_alloc();
            }
            return static_cast<T *>(mem::Allocator::GetAllocator()->Alloc(count * sizeof(T)));
        }

        void deallocate(T *p, size_t count) noexcept
        {
            mem::Allocator::GetAllocator()->Free(p, count * sizeof(T));
        }

        template <typename U> bool operator==(const StateAllocator<U> &) const noexcept { return true; }
        template <typename U> bool operator!=(const StateAllocator<U> &) const noexcept { return false; }
    };

    Key Normalize(Key key) const;
    bool IsFloating() const;
    void AddCount(Key key, int64_t frequency, bool replace = false);
    std::vector<std::pair<Key, int64_t>> Entries() const;
    double ToDouble(Key key) const;
    bool Less(Key lhs, Key rhs) const;
    type::DataTypeId type_;
    int scale_;
    std::unordered_map<Key, int64_t, Hash, std::equal_to<Key>, StateAllocator<std::pair<const Key, int64_t>>> counts_;
    using FloatingSlot = std::optional<uint64_t>;
    using FloatingSlots = std::vector<FloatingSlot, StateAllocator<FloatingSlot>>;
    FloatingSlots floatingSlots_;
    void PlaceFloatingKey(FloatingSlots &slots, uint64_t key) const;
};

} // namespace omniruntime::vectorization
