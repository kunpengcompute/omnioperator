/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark Decimal128 hash input
 */
#pragma once

#include <cstdint>
#include <cstring>

namespace omniruntime::codegen::function {
// BigInteger.toByteArray() uses the shortest signed big-endian encoding.
// Decimal128 already holds two's complement. Count redundant sign bits on
// the magnitude (complement for negatives), but copy the original bits.
struct DecimalHashBytes {
    alignas(uint64_t) int8_t data[16];
    int32_t size;

    DecimalHashBytes(int64_t high, uint64_t low)
    {
        const uint64_t sign = high < 0 ? UINT64_MAX : 0;
        const uint64_t upper = static_cast<uint64_t>(high) ^ sign;
        const uint64_t lower = low ^ sign;
        const int bits = upper ? 128 - __builtin_clzll(upper) : 64 - __builtin_clzll(lower | 1ULL);
        size = bits / 8 + 1;
        // Keep a sign byte even for zero and -1. Never call clz on zero.
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        const uint64_t words[] = {static_cast<uint64_t>(high), low};
#else
        const uint64_t words[] = {__builtin_bswap64(static_cast<uint64_t>(high)), __builtin_bswap64(low)};
#endif
        std::memcpy(data, reinterpret_cast<const int8_t *>(words) + sizeof(words) - size, size);
    }
};
}
