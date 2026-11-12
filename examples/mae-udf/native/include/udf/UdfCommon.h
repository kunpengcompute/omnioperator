// Shared types and helpers for MAE Native UDFs.
#pragma once

#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mae::udf {
using Int = std::optional<int32_t>;
using Long = std::optional<int64_t>;
using Binary = std::optional<std::string_view>;
using String = std::optional<std::string>;

inline int32_t Signed32(uint32_t bits)
{
    int32_t result;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

inline int64_t Signed64(uint64_t bits)
{
    int64_t result;
    std::memcpy(&result, &bits, sizeof(result));
    return result;
}

inline bool IsAbnormal(Int value)
{
    return value && (*value == 0 || *value == 1);
}

inline bool IsX2CauseAbnormal(int32_t cause)
{
    switch (cause) {
        case 256:
        case 257:
        case 258:
        case 260:
        case 279:
        case 299:
        case 303: return true;
        default: return false;
    }
}

inline bool TargetEffective(Long node, Int cell, Int pci, Int frequency)
{
    return node && cell && pci && frequency && *node >= 0 && *cell >= 0 &&
        *pci >= 0 && *pci <= 511 && *frequency >= 0;
}
} // namespace mae::udf
