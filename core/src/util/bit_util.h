/*
 * Copyright (c) Facebook, Inc. and its affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef OMNI_RUNTIME_BIT_UTIL_H
#define OMNI_RUNTIME_BIT_UTIL_H

#include <stdint.h>
#include <math.h>

namespace omniruntime {
class BitUtil {
public:
    constexpr static uint8_t kZeroBitmasks[] = {
        static_cast<uint8_t>(~(1 << 0)),
        static_cast<uint8_t>(~(1 << 1)),
        static_cast<uint8_t>(~(1 << 2)),
        static_cast<uint8_t>(~(1 << 3)),
        static_cast<uint8_t>(~(1 << 4)),
        static_cast<uint8_t>(~(1 << 5)),
        static_cast<uint8_t>(~(1 << 6)),
        static_cast<uint8_t>(~(1 << 7)),
    };

    template <typename T, typename U>
    constexpr static inline T RoundUp(T value, U factor)
    {
        return (value + (factor - 1)) / factor * factor;
    }

    template <typename T, typename U>
    constexpr static inline T divRoundUp(T value, U factor)
    {
        if (UNLIKELY(factor == 0)) return 0;
        return (value + (factor - 1)) / factor;
    }

    static inline uint64_t nextPowerOfTwo(uint64_t size)
    {
        if (size == 0) return 0;
        int32_t bits = 63 - __builtin_clzll(size);
        uint64_t lower = 1ULL << bits;
        return (lower == size) ? size : 2 * lower;
    }

    constexpr static inline int32_t Nbytes(int32_t bits)
    {
        return static_cast<int32_t>(RoundUp(static_cast<int64_t>(bits), 8) / 8);
    }

    constexpr static inline uint64_t Nwords(int32_t bits)
    {
        return RoundUp(bits, 64) / 64;
    }

    constexpr static inline uint64_t LowMask(int32_t bits)
    {
        return (1UL << bits) - 1;
    }

    constexpr static inline uint64_t HighMask(int32_t bits)
    {
        return LowMask(bits) << (64 - bits);
    }

    template <typename T>
    static inline bool IsBitSet(const T *bits, int32_t idx)
    {
        return bits[idx / (sizeof(bits[0]) * 8)] & (static_cast<T>(1) << (idx & ((sizeof(bits[0]) * 8) - 1)));
    }

    template <typename T>
    static inline void SetBit(T *bits, uint32_t idx)
    {
        auto bitsAs8Bit = reinterpret_cast<uint8_t *>(bits);
        bitsAs8Bit[idx / 8] |= (1 << (idx % 8));
    }

    template <typename T>
    static inline void ClearBit(T *bits, uint32_t idx)
    {
        auto bitsAs8Bit = reinterpret_cast<uint8_t *>(bits);
        bitsAs8Bit[idx / 8] &= kZeroBitmasks[idx % 8];
    }

    template <typename T>
    static inline void SetBit(T *bits, uint32_t idx, bool value)
    {
        value ? SetBit(bits, idx) : ClearBit(bits, idx);
    }

    template <typename PartialWordFunc, typename FullWordFunc>
    static inline void ForEachWord(int32_t begin, int32_t end, PartialWordFunc partialWordFunc,
        FullWordFunc fullWordFunc)
    {
        if (begin >= end) {
            return;
        }
        const auto firstWord = RoundUp(static_cast<int64_t>(begin), 64);
        int32_t lastWord = end & ~63L;
        if (lastWord < firstWord) {
            partialWordFunc(lastWord / 64, LowMask(end - lastWord) & HighMask(firstWord - begin));
            return;
        }
        if (begin != firstWord) {
            partialWordFunc(begin / 64, HighMask(firstWord - begin));
        }
        for (auto i = firstWord; i < lastWord; i += 64) {
            fullWordFunc(i / 64);
        }
        if (end != lastWord) {
            partialWordFunc(lastWord / 64, LowMask(end - lastWord));
        }
    }

    template <typename PartialWordFunc, typename FullWordFunc>
    static inline bool testWords(int32_t begin, int32_t end, PartialWordFunc partialWordFunc, FullWordFunc fullWordFunc)
    {
        if (begin >= end) {
            return true;
        }
        const auto firstWord = RoundUp(static_cast<int64_t>(begin), 64);
        int32_t lastWord = end & ~63L;
        if (lastWord < firstWord) {
            return partialWordFunc(lastWord / 64, LowMask(end - lastWord) & HighMask(firstWord - begin));
        }
        if (begin != firstWord) {
            if (!partialWordFunc(begin / 64, HighMask(firstWord - begin))) {
                return false;
            }
        }
        for (auto i = firstWord; i < lastWord; i += 64) {
            if (!fullWordFunc(i / 64)) {
                return false;
            }
        }
        if (end != lastWord) {
            return partialWordFunc(lastWord / 64, LowMask(end - lastWord));
        }
        return true;
    }

    template <typename Callable>
    static void ForEachBit(const uint64_t *bits, int32_t begin, int32_t end, bool isSet, Callable func)
    {
        static constexpr uint64_t kAllSet = -1ULL;
        ForEachWord(begin, end, [isSet, bits, func](int32_t idx, uint64_t mask) {
                auto word = (isSet ? bits[idx] : ~bits[idx]) & mask;
                if (!word) {
                    return;
                }
                while (word) {
                    func(idx * 64 + __builtin_ctzll(word));
                    word &= word - 1;
                }
            }, [isSet, bits, func](int32_t idx) {
                auto word = (isSet ? bits[idx] : ~bits[idx]);
                if (kAllSet == word) {
                    const size_t start = idx * 64;
                    const size_t end = (idx + 1) * 64;
                    for (size_t row = start; row < end; ++row) {
                        func(row);
                    }
                } else {
                    while (word) {
                        func(idx * 64 + __builtin_ctzll(word));
                        word &= word - 1;
                    }
                }
            });
    }

    /// Invokes a function for each set bit.
    template <typename Callable>
    static inline void ForEachSetBit(const uint64_t *bits, int32_t begin, int32_t end, Callable func)
    {
        ForEachBit(bits, begin, end, true, func);
    }

    static inline void FillBits(uint64_t *bits, int32_t begin, int32_t end, bool value)
    {
        ForEachWord(begin, end, [bits, value](int32_t idx, uint64_t mask) {
                if (value) {
                    bits[idx] |= static_cast<uint64_t>(-1) & mask;
                } else {
                    bits[idx] &= ~mask;
                }
            }, [bits, value](int32_t idx) { bits[idx] = value ? -1 : 0; });
    }

    static inline int32_t CountBits(const uint64_t *bits, int32_t begin, int32_t end)
    {
        int32_t count = 0;
        ForEachWord(begin, end,
            [&count, bits](int32_t idx, uint64_t mask) { count += __builtin_popcountll(bits[idx] & mask); },
            [&count, bits](int32_t idx) { count += __builtin_popcountll(bits[idx]); });
        return count;
    }

    static inline bool HasBitSet(const uint64_t *bits, int32_t begin, int32_t end)
    {
        return !testWords(begin, end, [bits](int32_t idx, uint64_t mask) {
                uint64_t word = bits[idx] & mask;
                return !word;
            }, [bits](int32_t idx) {
                uint64_t word = bits[idx];
                return !word;
            });
    }

    template <typename T>
    static inline T LoadBits(const uint64_t *source, uint64_t bitOffset, uint8_t numBits)
    {
        constexpr int32_t kBitSize = 8 * sizeof(T);
        auto address = reinterpret_cast<uint64_t>(source) + bitOffset / 8;
        T word = *reinterpret_cast<const T *>(address);
        auto bit = bitOffset & 7;
        if (!bit) {
            return word;
        }
        if (numBits + bit <= kBitSize) {
            return word >> bit;
        }
        uint8_t lastByte = reinterpret_cast<const uint8_t *>(address)[sizeof(T)];
        uint64_t lastBits = static_cast<T>(lastByte) << (kBitSize - bit);
        return (word >> bit) | lastBits;
    }

    template <typename T>
    static inline void StoreBits(uint64_t *target, uint64_t offset, uint64_t word, uint8_t numBits)
    {
        constexpr int32_t kBitSize = 8 * sizeof(T);
        T *address = reinterpret_cast<T *>(reinterpret_cast<uint64_t>(target) + (offset / 8));
        auto bitOffset = offset & 7;
        uint64_t mask = (numBits == 64 ? ~0UL : ((1UL << numBits) - 1)) << bitOffset;
        *address = (*address & ~mask) | (mask & (word << bitOffset));
        if (numBits + bitOffset > kBitSize) {
            uint8_t *lastByteAddress = reinterpret_cast<uint8_t *>(address) + sizeof(T);
            uint8_t lastByteBits = bitOffset + numBits - kBitSize;
            uint8_t lastByteMask = (1 << lastByteBits) - 1;
            *lastByteAddress = (*lastByteAddress & ~lastByteMask) | (lastByteMask & (word >> (kBitSize - bitOffset)));
        }
    }

    static inline void CopyBits(const uint64_t *source, uint64_t sourceOffset, uint64_t *target, uint64_t targetOffset,
        uint64_t numBits)
    {
        uint64_t i = 0;
        for (; i + 64 <= numBits; i += 64) {
            uint64_t word = LoadBits<uint64_t>(source, i + sourceOffset, 64);
            StoreBits<uint64_t>(target, targetOffset + i, word, 64);
        }
        if (i + 32 <= numBits) {
            auto lastWord = LoadBits<uint32_t>(source, sourceOffset + i, 32);
            StoreBits<uint32_t>(target, targetOffset + i, lastWord, 32);
            i += 32;
        }
        if (i + 16 <= numBits) {
            auto lastWord = LoadBits<uint16_t>(source, sourceOffset + i, 16);
            StoreBits<uint16_t>(target, targetOffset + i, lastWord, 16);
            i += 16;
        }
        for (; i < numBits; i += 8) {
            auto copyBits = std::min<uint64_t>(numBits - i, 8);
            auto lastWord = LoadBits<uint8_t>(source, sourceOffset + i, copyBits);
            StoreBits<uint8_t>(target, targetOffset + i, lastWord, copyBits);
        }
    }

    static inline uint64_t HashMix(const uint64_t upper, const uint64_t lower)
    {
        const uint64_t kMul = 0x9ddfea08eb382d69ULL;
        uint64_t a = (lower ^ upper) * kMul;
        a ^= (a >> 47);
        uint64_t b = (upper ^ a) * kMul;
        b ^= (b >> 47);
        b *= kMul;
        return b;
    }

    static inline void Negate(uint64_t *bits, int32_t size)
    {
        int32_t i = 0;
        for (; i + 64 <= size; i += 64) {
            auto wordPtr = bits + i / 64;
            *wordPtr = ~*wordPtr;
        }
        auto *bitsAs8Bit = reinterpret_cast<uint8_t *>(bits);
        for (; i + 8 <= size; i += 8) {
            bitsAs8Bit[i / 8] = ~bitsAs8Bit[i / 8];
        }
        for (; i < size; ++i) {
            SetBit(bitsAs8Bit, i, !IsBitSet(bits, i));
        }
    }

    template <bool negate>
    static inline void AndRange(uint64_t *target, const uint64_t *left, const uint64_t *right, int32_t begin,
        int32_t end)
    {
        ForEachWord(begin, end, [target, left, right](int32_t idx, uint64_t mask) {
                target[idx] = (target[idx] & ~mask) | (mask & left[idx] & (negate ? ~right[idx] : right[idx]));
            }, [target, left, right](int32_t idx) {
                target[idx] = left[idx] & (negate ? ~right[idx] : right[idx]);
            });
    }

    template <bool negate>
    static inline void OrRange(uint64_t *target, const uint64_t *left, const uint64_t *right, int32_t begin,
        int32_t end)
    {
        ForEachWord(begin, end, [target, left, right](int32_t idx, uint64_t mask) {
                target[idx] = (target[idx] & ~mask) | (mask & (left[idx] | (negate ? ~right[idx] : right[idx])));
            }, [target, left, right](int32_t idx) {
                target[idx] = left[idx] | (negate ? ~right[idx] : right[idx]);
            });
    }

    // Bit-wise OR: target = left OR right
    static inline void OrBits(uint64_t *target, const uint64_t *left, const uint64_t *right, int32_t begin, int32_t end)
    {
        OrRange<false>(target, left, right, begin, end);
    }

    // Bit-wise in-place OR: target = target OR right
    static inline void OrBits(uint64_t *target, const uint64_t *right, int32_t begin, int32_t end)
    {
        OrRange<false>(target, target, right, begin, end);
    }

    // Bit-wise AND: target = left AND right
    static inline void AndBits(uint64_t *target, const uint64_t *left, const uint64_t *right, int32_t begin,
        int32_t end)
    {
        AndRange<false>(target, left, right, begin, end);
    }

    // Bit-wise in-place AND: target = target AND right
    static inline void AndBits(uint64_t *target, const uint64_t *right, int32_t begin, int32_t end)
    {
        AndRange<false>(target, target, right, begin, end);
    }

    // Bit-wise AND NOT: target = left AND !right
    static inline void AndWithNegatedBits(uint64_t *target, const uint64_t *left, const uint64_t *right, int32_t begin,
        int32_t end)
    {
        AndRange<true>(target, left, right, begin, end);
    }

    // Bit-wise in-place AND NOT: target = target AND !right
    static inline void AndWithNegatedBits(uint64_t *target, const uint64_t *right, int32_t begin, int32_t end)
    {
        AndRange<true>(target, target, right, begin, end);
    }

    static inline int32_t FindFirstBit(const uint64_t *bits, int32_t begin, int32_t end)
    {
        int32_t found = -1;
        testWords(begin, end, [bits, &found](int32_t idx, uint64_t mask) {
                uint64_t word = bits[idx] & mask;
                if (word) {
                    found = idx * 64 + __builtin_ctzll(word);
                    return false;
                }
                return true;
            }, [bits, &found](int32_t idx) {
                uint64_t word = bits[idx];
                if (word) {
                    found = idx * 64 + __builtin_ctzll(word);
                    return false;
                }
                return true;
            });
        return found;
    }

    /// Invokes a function for each batch of bits (partial or full words)
    /// in a given range in descending order of address.
    ///
    /// @param begin first bit to check (inclusive)
    /// @param end last bit to check (exclusive)
    /// @param partialWordFunc function to invoke for a partial word;
    ///  takes index of the word and mask; returns a boolean which terminates
    ///  the loop if false
    /// @param fullWordFunc function to invoke for a full word;
    ///  takes index of the word; returns a boolean which terminates
    ///  the loop if false
    /// @return true if completed full loop, false if terminated early
    template <typename PartialWordFunc, typename FullWordFunc>
    static inline bool TestWordsReverse(int32_t begin, int32_t end, PartialWordFunc partialWordFunc,
        FullWordFunc fullWordFunc)
    {
        if (begin >= end) {
            return true;
        }
        const auto firstWord = RoundUp(static_cast<int64_t>(begin), 64);
        int32_t lastWord = end & ~63L;
        if (lastWord < firstWord) {
            return partialWordFunc(lastWord / 64, LowMask(end - lastWord) & HighMask(firstWord - begin));
        }
        if (end != lastWord) {
            if (!partialWordFunc(lastWord / 64, LowMask(end - lastWord))) {
                return false;
            }
        }
        for (int32_t i = lastWord - 64; i >= firstWord; i -= 64) {
            if (!fullWordFunc(i / 64)) {
                return false;
            }
        }
        if (begin != firstWord) {
            return partialWordFunc(begin / 64, HighMask(firstWord - begin));
        }
        return true;
    }

    static inline int32_t FindLastBit(const uint64_t *bits, int32_t begin, int32_t end, bool value = true)
    {
        int32_t found = -1;
        TestWordsReverse(begin, end, [bits, &found, value](int32_t idx, uint64_t mask) {
                uint64_t word = (value ? bits[idx] : ~bits[idx]) & mask;
                if (word) {
                    found = idx * 64 + 63 - __builtin_clzll(word);
                    return false;
                }
                return true;
            }, [bits, &found, value](int32_t idx) {
                uint64_t word = value ? bits[idx] : ~bits[idx];
                if (word) {
                    found = idx * 64 + 63 - __builtin_clzll(word);
                    return false;
                }
                return true;
            });
        return found;
    }

    static inline int32_t findLastUnsetBit(const uint64_t *bits, int32_t begin, int32_t end)
    {
        return FindLastBit(bits, begin, end, false);
    }

    static inline bool IsAllSet(const uint64_t *bits, int32_t begin, int32_t end, bool value = true)
    {
        if (begin >= end) {
            return true;
        }
        uint64_t word = value ? -1 : 0;
        return testWords(begin, end, [bits, word](int32_t idx, uint64_t mask) {
                return (word & mask) == (bits[idx] & mask);
            }, [bits, word](int32_t idx) { return word == bits[idx]; });
    }
};
}

#endif // OMNI_RUNTIME_BIT_UTIL_H
