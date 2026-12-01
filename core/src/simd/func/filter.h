/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 *
 * Helpers for packed payload decode after compute() has filled bitMark:
 * - GetFilterBit / SetFilterBit: per-row select from the bitMark.
 * - GatherDict: dictionary[id] lookup. aarch64: SVE GatherIndex
 *   (svld1_gather_s32index_s32 / s64index_s64). Tail is scalar.
 * - FilterStore: compact 8 selected values (svcompact). Safe for leftover pack.
 */
#ifndef OMNI_SIMD_FILTER_FUNC_H
#define OMNI_SIMD_FILTER_FUNC_H

#include <cstdint>
#include <cstring>
#include <type_traits>

namespace simd {

inline void SetFilterBit(uint8_t *bits, int32_t idx, bool value) {
    const uint32_t uidx = static_cast<uint32_t>(idx);
    if (value) {
        bits[uidx >> 3] |= static_cast<uint8_t>(1u << (uidx & 7));
    } else {
        bits[uidx >> 3] &= static_cast<uint8_t>(~(1u << (uidx & 7)));
    }
}

inline bool GetFilterBit(const uint8_t *bits, int32_t idx) {
    const uint32_t uidx = static_cast<uint32_t>(idx);
    return (bits[uidx >> 3] >> (uidx & 7)) & 1u;
}

inline int32_t CountFilterBits(const uint8_t *bits, int32_t begin, int32_t end) {
    if (begin >= end) {
        return 0;
    }
    int32_t n = 0;
    int32_t i = begin;
    for (; i < end && (i & 7); ++i) {
        n += GetFilterBit(bits, i) ? 1 : 0;
    }
    for (; i + 8 <= end; i += 8) {
        n += __builtin_popcount(bits[static_cast<uint32_t>(i) >> 3]);
    }
    for (; i < end; ++i) {
        n += GetFilterBit(bits, i) ? 1 : 0;
    }
    return n;
}

#ifndef __aarch64__
/// dst[i] = dictionary[indices[i]].
template <typename T>
inline void GatherDict(const T *dictionary, const int32_t *indices, T *dst, int n) {
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        dst[i + 0] = dictionary[indices[i + 0]];
        dst[i + 1] = dictionary[indices[i + 1]];
        dst[i + 2] = dictionary[indices[i + 2]];
        dst[i + 3] = dictionary[indices[i + 3]];
        dst[i + 4] = dictionary[indices[i + 4]];
        dst[i + 5] = dictionary[indices[i + 5]];
        dst[i + 6] = dictionary[indices[i + 6]];
        dst[i + 7] = dictionary[indices[i + 7]];
    }
    for (; i < n; ++i) {
        dst[i] = dictionary[indices[i]];
    }
}
#endif

inline void FillFilterBits(uint8_t *bits, int32_t begin, int32_t end, bool value) {
    if (begin >= end) {
        return;
    }
    int32_t i = begin;
    for (; i < end && (i & 7); ++i) {
        SetFilterBit(bits, i, value);
    }
    const uint8_t byte = value ? static_cast<uint8_t>(0xFF) : static_cast<uint8_t>(0);
    for (; i + 8 <= end; i += 8) {
        bits[static_cast<uint32_t>(i) >> 3] = byte;
    }
    for (; i < end; ++i) {
        SetFilterBit(bits, i, value);
    }
}

}  // namespace simd

#ifdef __aarch64__
#include "simd/simd.h"

namespace simd {

/// dst[i] = dictionary[indices[i]]. 32-bit: svld1_gather_s32index_s32 (8 lanes on VL=256).
template <typename T>
inline void GatherDict(const T *dictionary, const int32_t *indices, T *dst, int n) {
    int i = 0;
    if constexpr (std::is_same_v<T, int32_t> || std::is_same_v<T, float>) {
        const CappedTag<T, 8> d;
        const RebindToSigned<decltype(d)> di;
        const int lanes = static_cast<int>(Lanes(d));
        if (lanes > 0) {
            for (; i + lanes <= n; i += lanes) {
                StoreU(GatherIndex(d, dictionary, LoadU(di, indices + i)), d, dst + i);
            }
        }
    } else if constexpr (std::is_same_v<T, int64_t> || std::is_same_v<T, double>) {
        const CappedTag<T, 8> d;
        const RebindToSigned<decltype(d)> di;
        const int lanes = static_cast<int>(Lanes(d));
        if (lanes > 0) {
            alignas(16) int64_t wide[8];
            for (; i + lanes <= n; i += lanes) {
                for (int k = 0; k < lanes; ++k) {
                    wide[k] = static_cast<int64_t>(static_cast<uint32_t>(indices[i + k]));
                }
                StoreU(GatherIndex(d, dictionary, Load(di, wide)), d, dst + i);
            }
        }
    }
    for (; i < n; ++i) {
        dst[i] = dictionary[indices[i]];
    }
}

template <typename T>
inline constexpr bool IsFilterStoreType() {
    return std::is_same_v<T, int8_t> || std::is_same_v<T, int16_t> || std::is_same_v<T, int32_t> ||
        std::is_same_v<T, int64_t> || std::is_same_v<T, float> || std::is_same_v<T, double>;
}

template <typename T>
OMNI_INLINE size_t FilterStoreBits(const T *OMNI_RESTRICT src, T *OMNI_RESTRICT dest, uint8_t mask, size_t n) {
    size_t written = 0;
    for (size_t i = 0; i < n; ++i) {
        if (mask & static_cast<uint8_t>(1u << i)) {
            dest[written++] = src[i];
        }
    }
    return written;
}

/// Compact 8 values selected by one bitMark byte. Returns survivor count.
template <typename T>
OMNI_INLINE size_t FilterStore(const T *OMNI_RESTRICT src, T *OMNI_RESTRICT dest, uint8_t mask) {
    if (mask == 0) {
        return 0;
    }
    if (mask == 0xFF) {
        memcpy(dest, src, 8 * sizeof(T));
        return 8;
    }
    
    if constexpr (sizeof(T) < 4) {
        return FilterStoreBits(src, dest, mask, 8);
    } else {
        const CappedTag<T, 8> d;
        const size_t lanes = Lanes(d);
        if (lanes == 0) {
            return FilterStoreBits(src, dest, mask, 8);
        }
        size_t written = 0;
        size_t off = 0;
        while (off < 8) {
            const size_t chunk = (lanes <= 8 - off) ? lanes : (8 - off);
            const uint8_t sub = static_cast<uint8_t>((mask >> off) & ((1u << chunk) - 1));
            if (sub == 0) {
                off += chunk;
                continue;
            }
            if (chunk == lanes) {
                // CompressStore writes a full vector; leftover lanes would overrun dest.
                alignas(8) uint8_t bits[8] = {sub};
                written += CompressBlendedStore(LoadU(d, src + off), LoadMaskBits(d, bits), d, dest + written);
            } else {
                written += FilterStoreBits(src + off, dest + written, sub, chunk);
            }
            off += chunk;
        }
        return written;
    }
}

}  // namespace simd
#endif  // __aarch64__

#endif  // OMNI_SIMD_FILTER_FUNC_H
