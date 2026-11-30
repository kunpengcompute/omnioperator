/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include "SparkPercentileState.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

#include "type/decimal_operations.h"

namespace omniruntime::vectorization {
using namespace type;
namespace {
using Bits = unsigned __int128;
using Key = SparkPercentileState::Key;

// Guava Hashing.murmur3_32().hashInt, as used by Spark 3.5.2 OpenHashSet.
uint32_t SparkHashInt(uint32_t value)
{
    auto rotate = [](uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); };
    uint32_t hash = rotate(value * 0xcc9e2d51U, 15) * 0x1b873593U;
    hash = (rotate(hash, 13) * 5U + 0xe6546b64U) ^ 4U;
    hash = (hash ^ (hash >> 16)) * 0x85ebca6bU;
    hash = (hash ^ (hash >> 13)) * 0xc2b2ae35U;
    return hash ^ (hash >> 16);
}

template <typename To, typename From>
To BitCopy(From value)
{
    static_assert(sizeof(To) == sizeof(From));
    To result;
    std::memcpy(&result, &value, sizeof(value));
    return result;
}

int64_t AddLong(int64_t lhs, int64_t rhs)
{
    return BitCopy<int64_t>(static_cast<uint64_t>(lhs) + static_cast<uint64_t>(rhs));
}

int64_t JavaLong(double value)
{
    if (std::isnan(value)) {
        return 0;
    }
    if (value >= 0x1p63) {
        return std::numeric_limits<int64_t>::max();
    }
    if (value <= -0x1p63) {
        return std::numeric_limits<int64_t>::min();
    }
    return static_cast<int64_t>(value);
}

void PutBig32(std::string &out, uint32_t value)
{
    for (int shift = 24; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>(value >> shift));
    }
}

uint32_t ReadBig32(std::string_view data)
{
    uint32_t result = 0;
    for (size_t i = 0; i < 4; ++i) {
        result = (result << 8) | static_cast<uint8_t>(data[i]);
    }
    return result;
}

void PutLittle(std::string &out, size_t offset, uint64_t value, size_t width)
{
    for (size_t i = 0; i < width; ++i) {
        out[offset + i] = static_cast<char>(value >> (8 * i));
    }
}

uint64_t ReadLittle(std::string_view data, size_t offset, size_t width)
{
    uint64_t result = 0;
    for (size_t i = 0; i < width; ++i) {
        result |= static_cast<uint64_t>(static_cast<uint8_t>(data[offset + i])) << (8 * i);
    }
    return result;
}

size_t ValueWidth(DataTypeId type)
{
    switch (type) {
        case OMNI_BYTE: return 1;
        case OMNI_SHORT: return 2;
        case OMNI_FLOAT:
        case OMNI_INT:
        case OMNI_INTERVAL_MONTHS: return 4;
        default: return 8;
    }
}

// Java Arrays.binarySearch returns a matching index, or the insertion index.
size_t Locate(const std::vector<int64_t> &prefix, int64_t target)
{
    size_t low = 0;
    size_t high = prefix.size();
    while (low < high) {
        const size_t mid = low + (high - low - 1) / 2;
        if (prefix[mid] == target) {
            return mid;
        }
        if (prefix[mid] < target) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}
} // namespace

size_t SparkPercentileState::Hash::operator()(Key key) const
{
    const auto bits = static_cast<Bits>(key);
    return std::hash<uint64_t>{}(static_cast<uint64_t>(bits)) ^
        (std::hash<uint64_t>{}(static_cast<uint64_t>(bits >> 64)) * 0x9e3779b97f4a7c15ULL);
}

Key SparkPercentileState::FloatKey(float value)
{
    return BitCopy<uint32_t>(value);
}

Key SparkPercentileState::DoubleKey(double value)
{
    return BitCopy<uint64_t>(value);
}

Key SparkPercentileState::Normalize(Key key) const
{
    if (type_ == OMNI_FLOAT && std::isnan(BitCopy<float>(static_cast<uint32_t>(key)))) {
        return FloatKey(std::numeric_limits<float>::quiet_NaN());
    }
    if (type_ == OMNI_DOUBLE && std::isnan(BitCopy<double>(static_cast<uint64_t>(key)))) {
        return DoubleKey(std::numeric_limits<double>::quiet_NaN());
    }
    return key;
}

void SparkPercentileState::Add(Key key, int64_t frequency)
{
    if (frequency < 0) {
        OMNI_USER_FAIL("Negative value found in percentile frequency: {}", frequency);
    }
    if (frequency != 0) {
        AddCount(key, frequency);
    }
}

bool SparkPercentileState::IsFloating() const
{
    return type_ == OMNI_FLOAT || type_ == OMNI_DOUBLE;
}

void SparkPercentileState::PlaceFloatingKey(FloatingSlots &slots, uint64_t key) const
{
    const uint32_t boxedHash = static_cast<uint32_t>(type_ == OMNI_DOUBLE ? key ^ (key >> 32) : key);
    const size_t mask = slots.size() - 1;
    size_t slot = SparkHashInt(boxedHash) & mask;
    for (size_t delta = 1; slots[slot]; ++delta) {
        slot = (slot + delta) & mask;
    }
    slots[slot] = key;
}

void SparkPercentileState::AddCount(Key key, int64_t frequency, bool replace)
{
    key = Normalize(key);
    auto [entry, inserted] = counts_.try_emplace(key, 0);
    entry->second = replace ? frequency : AddLong(entry->second, frequency);
    if (!inserted || !IsFloating()) {
        return;
    }
    // Spark's boxed keys distinguish signed zeros, but its stable SQL sort ties
    // them. Track OpenHashSet's slot order independently of the C++ hash table.
    if (floatingSlots_.empty()) {
        floatingSlots_.resize(64);
    }
    PlaceFloatingKey(floatingSlots_, static_cast<uint64_t>(key));
    if (counts_.size() > static_cast<size_t>(0.7 * floatingSlots_.size())) {
        FloatingSlots grown(floatingSlots_.size() * 2);
        for (const auto &slot : floatingSlots_) {
            if (slot) {
                PlaceFloatingKey(grown, *slot);
            }
        }
        floatingSlots_.swap(grown);
    }
}

std::vector<std::pair<Key, int64_t>> SparkPercentileState::Entries() const
{
    if (!IsFloating()) {
        return {counts_.begin(), counts_.end()};
    }
    std::vector<std::pair<Key, int64_t>> result;
    result.reserve(counts_.size());
    for (const auto &slot : floatingSlots_) {
        if (slot) {
            result.emplace_back(*slot, counts_.at(*slot));
        }
    }
    return result;
}

std::string SparkPercentileState::Serialize() const
{
    // UnsafeRow has an 8-byte null word and two 8-byte fixed slots.
    constexpr size_t fixed = 24;
    const bool wide = type_ == OMNI_DECIMAL128;
    const uint32_t length = wide ? fixed + 16 : fixed;
    std::string result;
    const auto writeEntry = [&](Key key, int64_t count) {
        PutBig32(result, length);
        const auto start = result.size();
        result.resize(start + length, '\0');
        PutLittle(result, start + 16, static_cast<uint64_t>(count), 8);
        if (!wide) {
            PutLittle(result, start + 8, static_cast<uint64_t>(key), ValueWidth(type_));
            return;
        }
        const auto bits = static_cast<Bits>(key);
        uint8_t bytes[16];
        for (size_t i = 0; i < 16; ++i) {
            bytes[i] = static_cast<uint8_t>(bits >> (8 * (15 - i)));
        }
        size_t offset = 0;
        while (offset < 15 && ((bytes[offset] == 0 && (bytes[offset + 1] & 0x80) == 0) ||
            (bytes[offset] == 0xff && (bytes[offset + 1] & 0x80) != 0))) {
            ++offset;
        }
        const size_t size = 16 - offset;
        PutLittle(result, start + 8, (static_cast<uint64_t>(fixed) << 32) | size, 8);
        std::memcpy(result.data() + start + fixed, bytes + offset, size);
    };
    if (IsFloating()) {
        for (const auto &slot : floatingSlots_) {
            if (slot) {
                writeEntry(*slot, counts_.at(*slot));
            }
        }
    } else {
        for (const auto &[key, count] : counts_) {
            writeEntry(key, count);
        }
    }
    PutBig32(result, UINT32_MAX);
    return result;
}

void SparkPercentileState::Merge(std::string_view buffer)
{
    // Spark first deserializes to a fresh OpenHashMap, then traverses its slots
    // when merging into the target. Serialized order alone can differ after probing.
    std::optional<SparkPercentileState> decoded;
    if (IsFloating()) {
        decoded.emplace(type_, scale_);
    }
    const bool wide = type_ == OMNI_DECIMAL128;
    const size_t width = ValueWidth(type_);
    while (buffer.size() >= 4) {
        const auto length = ReadBig32(buffer);
        buffer.remove_prefix(4);
        if (length == UINT32_MAX && buffer.empty()) {
            if (decoded) {
                for (const auto &[key, count] : decoded->Entries()) {
                    AddCount(key, count);
                }
            }
            return;
        }
        if (length != (wide ? 40U : 24U) || length > buffer.size() || ReadLittle(buffer, 0, 8) != 0) {
            break;
        }
        Key key;
        if (wide) {
            const auto slot = ReadLittle(buffer, 8, 8);
            const auto offset = slot >> 32;
            const auto size = static_cast<uint32_t>(slot);
            if (offset != 24 || size == 0 || size > 16) {
                break;
            }
            Bits bits = (static_cast<uint8_t>(buffer[offset]) & 0x80) ? ~Bits{0} : 0;
            for (size_t i = 0; i < size; ++i) {
                bits = (bits << 8) | static_cast<uint8_t>(buffer[offset + i]);
            }
            key = BitCopy<Key>(bits);
        } else {
            auto bits = ReadLittle(buffer, 8, width);
            if (type_ == OMNI_FLOAT || type_ == OMNI_DOUBLE) {
                key = bits;
            } else {
                if (width < 8 && (bits & (uint64_t{1} << (width * 8 - 1)))) {
                    bits |= UINT64_MAX << (width * 8);
                }
                key = BitCopy<int64_t>(bits);
            }
        }
        const auto count = BitCopy<int64_t>(ReadLittle(buffer, 16, 8));
        if (decoded) {
            decoded->AddCount(key, count, true);
        } else {
            AddCount(key, count);
        }
        buffer.remove_prefix(length);
    }
    OMNI_FAIL("Malformed Spark percentile aggregate buffer");
}

double SparkPercentileState::ToDouble(Key key) const
{
    switch (type_) {
        case OMNI_FLOAT: return BitCopy<float>(static_cast<uint32_t>(key));
        case OMNI_DOUBLE: return BitCopy<double>(static_cast<uint64_t>(key));
        case OMNI_DECIMAL64:
        case OMNI_DECIMAL128: {
            Decimal128Wrapper<> decimal{Decimal128(key)};
            double result = 0;
            ConvertStringToDouble(result, decimal.SetScale(scale_).ToString());
            return result;
        }
        default: return static_cast<double>(key);
    }
}

bool SparkPercentileState::Less(Key lhs, Key rhs) const
{
    if (type_ != OMNI_FLOAT && type_ != OMNI_DOUBLE) {
        return lhs < rhs;
    }
    const double a = ToDouble(lhs);
    const double b = ToDouble(rhs);
    return a < b || (!std::isnan(a) && std::isnan(b));
}

std::vector<double> SparkPercentileState::Evaluate(const std::vector<double> &percentages, bool reverse) const
{
    if (counts_.empty() || percentages.empty()) {
        return {};
    }
    auto sorted = Entries();
    const auto less = [this, reverse](const auto &a, const auto &b) {
        return reverse ? Less(b.first, a.first) : Less(a.first, b.first);
    };
    if (IsFloating()) {
        std::stable_sort(sorted.begin(), sorted.end(), less);
    } else {
        std::sort(sorted.begin(), sorted.end(), less);
    }
    std::vector<int64_t> prefix;
    prefix.reserve(sorted.size());
    int64_t total = 0;
    for (const auto &entry : sorted) {
        total = AddLong(total, entry.second);
        prefix.push_back(total);
    }
    std::vector<double> result;
    result.reserve(percentages.size());
    for (double p : percentages) {
        const double pos = static_cast<double>(AddLong(total, -1)) * p;
        const auto lower = JavaLong(std::floor(pos));
        const auto upper = JavaLong(std::ceil(pos));
        const auto lowerKey = sorted.at(Locate(prefix, AddLong(lower, 1))).first;
        const auto upperKey = sorted.at(Locate(prefix, AddLong(upper, 1))).first;
        const double lo = ToDouble(lowerKey);
        // Spark tests numeric equality for interpolation, unlike its boxed map keys.
        if (lower == upper || lowerKey == upperKey || (IsFloating() && lo == 0.0 && ToDouble(upperKey) == 0.0)) {
            result.push_back(lo);
        } else {
            // Spark 3.5.2 uses the weighted sum, with each product rounded before addition.
            volatile double left = (static_cast<double>(upper) - pos) * lo;
            volatile double right = (pos - static_cast<double>(lower)) * ToDouble(upperKey);
            result.push_back(left + right);
        }
    }
    return result;
}
} // namespace omniruntime::vectorization
