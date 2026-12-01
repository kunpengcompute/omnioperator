/**
 * Copyright (C) 2023-2023. Huawei Technologies Co., Ltd. All rights reserved.
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <algorithm>
#include <cstdint>
#include <climits>
#include <type_traits>

#include <arrow/util/bit_stream_utils.h>
#include <arrow/util/bit_util.h>
#include <arrow/util/macros.h>

#ifdef __aarch64__
#include "simd/simd.h"
#endif
#include "simd/func/filter.h"

namespace omniruntime::reader {

// Per-dictionary-index filter outcome. Same layout as Velox dwio::common::FilterResult.
enum class FilterResult : uint8_t { kFailure = 0, kUnknown = 0x40, kSuccess = 0x80 };

enum class FilterBitCombine : uint8_t { kSet = 0, kAnd = 1, kOr = 2 };

using DictValueFilterFn = bool (*)(void* ctx, const void* dict_val);

struct DictFilterCache {
    uint8_t* cache = nullptr;
    DictValueFilterFn eval = nullptr;
    void* eval_ctx = nullptr;
    FilterBitCombine combine = FilterBitCombine::kSet;
    bool pack_hits = false;
};

inline void ApplyFilterBit(uint8_t* bits, int32_t idx, bool pass, FilterBitCombine combine) {
    if (combine == FilterBitCombine::kSet) {
        simd::SetFilterBit(bits, idx, pass);
    } else if (combine == FilterBitCombine::kAnd) {
        if (!pass) {
            simd::SetFilterBit(bits, idx, false);
        }
    } else if (pass) {
        simd::SetFilterBit(bits, idx, true);
    }
}

inline void ApplyFilterByte(uint8_t* bits, int32_t byte_aligned_idx, uint8_t mask, FilterBitCombine combine) {
    uint8_t& slot = bits[static_cast<uint32_t>(byte_aligned_idx) >> 3];
    if (combine == FilterBitCombine::kSet) {
        slot = mask;
    } else if (combine == FilterBitCombine::kAnd) {
        slot &= mask;
    } else {
        slot |= mask;
    }
}

inline void FillFilterBitsCombine(uint8_t* bits, int32_t begin, int32_t end, bool pass, FilterBitCombine combine) {
    if (combine == FilterBitCombine::kSet) {
        simd::FillFilterBits(bits, begin, end, pass);
    } else if (combine == FilterBitCombine::kAnd) {
        if (!pass) {
            simd::FillFilterBits(bits, begin, end, false);
        }
    } else if (pass) {
        simd::FillFilterBits(bits, begin, end, true);
    }
}

template <typename T>
inline bool ResolveFilterCache(uint8_t* cache, int32_t idx, const T& val, DictValueFilterFn eval, void* ctx) {
    uint8_t s = cache[idx];
    if (ARROW_PREDICT_FALSE(s == static_cast<uint8_t>(FilterResult::kUnknown))) {
        const bool pass = eval != nullptr && eval(ctx, &val);
        s = pass ? static_cast<uint8_t>(FilterResult::kSuccess) : static_cast<uint8_t>(FilterResult::kFailure);
        cache[idx] = s;
    }
    return s == static_cast<uint8_t>(FilterResult::kSuccess);
}

namespace detail {

#ifdef __aarch64__

template <typename T>
inline constexpr bool IsSimdFillType() {
    return std::is_same_v<T, int32_t> || std::is_same_v<T, int64_t> || std::is_same_v<T, float> ||
           std::is_same_v<T, double>;
}

template <typename T>
inline void FillRepeated(T* out, T val, int count) {
    if constexpr (IsSimdFillType<T>()) {
        const simd::ScalableTag<T> d;
        const size_t lanes = simd::Lanes(d);
        const size_t n = count;
        if (n < lanes) {
            simd::SafeFillN(n, val, d, out);
            return;
        }

        const auto v = simd::Set(d, val);
        const size_t l2 = lanes * 2;
        const size_t l3 = lanes * 3;
        const size_t l4 = lanes * 4;
        const size_t l8 = lanes * 8;
        size_t i = 0;
        for (; i + l8 <= n; i += l8) {
            T* p = out + i;
            simd::StoreU(v, d, p);
            simd::StoreU(v, d, p + lanes);
            simd::StoreU(v, d, p + l2);
            simd::StoreU(v, d, p + l3);
            simd::StoreU(v, d, p + l4);
            simd::StoreU(v, d, p + l4 + lanes);
            simd::StoreU(v, d, p + l4 + l2);
            simd::StoreU(v, d, p + l4 + l3);
        }
        for (; i + lanes <= n; i += lanes) {
            simd::StoreU(v, d, out + i);
        }
        if (i < n) {
            simd::SafeFillN(n - i, val, d, out + i);
        }
    } else {
        std::fill(out, out + count, val);
    }
}

#else  // !__aarch64__

template <typename T>
inline void FillRepeated(T* out, T val, int count) {
    std::fill(out, out + count, val);
}

#endif  // __aarch64__


inline bool IndicesInRange(const int32_t* indices, int length, int32_t dictionary_length) {
    uint32_t max_idx = 0;
    for (int i = 0; i < length; ++i) {
        max_idx = std::max(max_idx, static_cast<uint32_t>(indices[i]));
    }
    return max_idx < static_cast<uint32_t>(dictionary_length);
}

}  // namespace detail

// Fast Parquet RLE decoder for trusted, non-null dictionary pages.
class OmniParquetRleDecoder {
public:
    OmniParquetRleDecoder(const uint8_t* buffer, int buffer_len, int bit_width)
            : bit_reader_(buffer, buffer_len),
              bit_width_(bit_width),
              current_value_(0),
              repeat_count_(0),
              literal_count_(0) {}

    OmniParquetRleDecoder() : bit_width_(-1), current_value_(0), repeat_count_(0), literal_count_(0) {}

    void Reset(const uint8_t* buffer, int buffer_len, int bit_width) {
        bit_reader_.Reset(buffer, buffer_len);
        bit_width_ = bit_width;
        current_value_ = 0;
        repeat_count_ = 0;
        literal_count_ = 0;
    }

    template <typename T>
    int GetBatch(T* values, int batch_size) {
        int values_read = 0;
        auto* out = values;

        while (values_read < batch_size) {
            const int remaining = batch_size - values_read;

            if (repeat_count_ > 0) {
                const int repeat_batch = std::min(remaining, repeat_count_);
                detail::FillRepeated(out, static_cast<T>(current_value_), repeat_batch);

                repeat_count_ -= repeat_batch;
                values_read += repeat_batch;
                out += repeat_batch;
            } else if (literal_count_ > 0) {
                const int literal_batch = std::min(remaining, literal_count_);
                const int actual_read = bit_reader_.GetBatch(bit_width_, out, literal_batch);
                if (ARROW_PREDICT_FALSE(actual_read != literal_batch)) {
                    return values_read;
                }
                literal_count_ -= literal_batch;
                values_read += literal_batch;
                out += literal_batch;
            } else {
                if (!NextCounts<T>()) return values_read;
            }
        }

        return values_read;
    }

    template <typename T>
    int GetBatchWithDict(const T* dictionary, int32_t dictionary_length, T* values, int batch_size,
                         uint8_t* row_bits = nullptr, int32_t* row_off = nullptr,
                         const DictFilterCache* filter = nullptr, int32_t* packed_written = nullptr) {
        const bool scatter = filter != nullptr && filter->cache != nullptr && row_bits != nullptr && row_off != nullptr;
        const bool pack = scatter && filter->pack_hits;
        int values_read = 0;
        int32_t npack = 0;
        auto* out = values;

        while (values_read < batch_size) {
            const int remaining = batch_size - values_read;

            if (repeat_count_ > 0) {
                T val;
                if (!RepeatDictValue(dictionary, dictionary_length, &val)) {
                    return values_read;
                }
                const int repeat_batch = std::min(remaining, repeat_count_);
                if (scatter) {
                    const bool pass = ResolveFilterCache(filter->cache, static_cast<int32_t>(current_value_), val,
                                                         filter->eval, filter->eval_ctx);
                    FillFilterBitsCombine(row_bits, *row_off, *row_off + repeat_batch, pass, filter->combine);
                    *row_off += repeat_batch;
                    if (pack) {
                        if (pass) {
                            detail::FillRepeated(out, val, repeat_batch);
                            out += repeat_batch;
                            npack += repeat_batch;
                        }
                    } else {
                        detail::FillRepeated(out, val, repeat_batch);
                        out += repeat_batch;
                    }
                } else {
                    detail::FillRepeated(out, val, repeat_batch);
                    out += repeat_batch;
                }
                repeat_count_ -= repeat_batch;
                values_read += repeat_batch;
            } else if (literal_count_ > 0) {
                int32_t indices[kLiteralBuf];
                const int literal_batch = LiteralChunk(remaining);
                if (!ReadLiteralIndices(indices, literal_batch, dictionary_length)) {
                    return values_read;
                }
                if (scatter) {
                    const int32_t written = ScatterDictPass(dictionary, indices, literal_batch, out, filter,
                                                            row_bits, *row_off, pack);
                    *row_off += literal_batch;
                    if (pack) {
                        out += written;
                        npack += written;
                    } else {
                        out += literal_batch;
                    }
                } else {
                    LookupDict(dictionary, indices, out, literal_batch);
                    out += literal_batch;
                }
                literal_count_ -= literal_batch;
                values_read += literal_batch;
            } else {
                if (!NextCounts<int32_t>()) return values_read;
            }
        }

        if (packed_written != nullptr) {
            *packed_written = pack ? npack : batch_size;
        }
        return values_read;
    }

    // Consume `batch_size` indices; write only rows whose bitMark is set (left-pack).
    // Returns indices consumed. `*packed_written` is the number of values written to `values`.
    template <typename T>
    int GetBatchWithDictPacked(const T* dictionary, int32_t dictionary_length, T* values, int batch_size,
                               const uint8_t* row_bits, int32_t* row_off, int32_t* packed_written) {
        int values_read = 0;
        int32_t n = packed_written != nullptr ? *packed_written : 0;
        auto* out = values;

        while (values_read < batch_size) {
            const int remaining = batch_size - values_read;

            if (repeat_count_ > 0) {
                T val;
                if (!RepeatDictValue(dictionary, dictionary_length, &val)) {
                    break;
                }
                const int repeat_batch = std::min(remaining, repeat_count_);
                const int npass = simd::CountFilterBits(row_bits, *row_off, *row_off + repeat_batch);
                if (npass == repeat_batch) {
                    detail::FillRepeated(out + n, val, repeat_batch);
                    n += repeat_batch;
                } else if (npass > 0) {
                    for (int i = 0; i < repeat_batch; ++i) {
                        if (simd::GetFilterBit(row_bits, *row_off + i)) {
                            out[n++] = val;
                        }
                    }
                }
                *row_off += repeat_batch;
                repeat_count_ -= repeat_batch;
                values_read += repeat_batch;
            } else if (literal_count_ > 0) {
                int32_t indices[kLiteralBuf];
                const int literal_batch = LiteralChunk(remaining);

                if (simd::CountFilterBits(row_bits, *row_off, *row_off + literal_batch) == 0) {
                    if (ARROW_PREDICT_FALSE(!SkipLiteralBits(literal_batch))) {
                        break;
                    }
                    *row_off += literal_batch;
                    literal_count_ -= literal_batch;
                    values_read += literal_batch;
                    continue;
                }

                if (!ReadLiteralIndices(indices, literal_batch, dictionary_length)) {
                    break;
                }
                int x = 0;
#ifdef __aarch64__
                if constexpr (simd::IsFilterStoreType<T>()) {
                    while (x + 8 <= literal_batch && ((*row_off + x) & 7) == 0) {
                        const uint8_t mask = row_bits[(*row_off + x) >> 3];
                        if (mask == 0) {
                            x += 8;
                            continue;
                        }
                        if (mask == 0xFF) {
                            LookupDict(dictionary, indices + x, out + n, 8);
                            n += 8;
                            x += 8;
                            continue;
                        }
                        T tmp[8];
                        LookupDict(dictionary, indices + x, tmp, 8);
                        n += static_cast<int32_t>(simd::FilterStore(tmp, out + n, mask));
                        x += 8;
                    }
                }
#endif
                for (; x < literal_batch; ++x) {
                    if (simd::GetFilterBit(row_bits, *row_off + x)) {
                        out[n++] = dictionary[indices[x]];
                    }
                }
                *row_off += literal_batch;
                literal_count_ -= literal_batch;
                values_read += literal_batch;
            } else {
                if (!NextCounts<int32_t>()) {
                    break;
                }
            }
        }

        if (packed_written != nullptr) {
            *packed_written = n;
        }
        return values_read;
    }

private:
    static constexpr int kLiteralBuf = 512;

    template <typename T>
    bool RepeatDictValue(const T* dictionary, int32_t dictionary_length, T* val) {
        const auto idx = static_cast<int32_t>(current_value_);
        if (ARROW_PREDICT_FALSE(static_cast<uint32_t>(idx) >= static_cast<uint32_t>(dictionary_length))) {
            return false;
        }
        *val = dictionary[idx];
        return true;
    }

    template <typename T>
    static void LookupDict(const T* dictionary, const int32_t* indices, T* out, int n) {
        simd::GatherDict(dictionary, indices, out, n);
    }

    // One 8-wide cache gather → pass/unknown bitmasks. `cache` needs 4 readable bytes past max index.
    static void GatherCacheBytes8(const uint8_t* cache, const int32_t* indices, uint8_t* pass_mask, uint8_t* unk_mask) {
#ifdef __aarch64__
        const simd::CappedTag<int32_t, 8> d;
        if (simd::Lanes(d) == 8) {
            const simd::RebindToSigned<decltype(d)> di;
            const auto idx = simd::LoadU(di, indices);
            const auto words = simd::GatherOffset(d, reinterpret_cast<const int32_t *>(cache), idx);
            const auto low = simd::And(words, simd::Set(d, 0xff));
            alignas(8) uint8_t pass_bits[8] = {};
            alignas(8) uint8_t unk_bits[8] = {};
            simd::StoreMaskBits(d, simd::Eq(low, simd::Set(d, static_cast<int32_t>(FilterResult::kSuccess))), pass_bits);
            simd::StoreMaskBits(d, simd::Eq(low, simd::Set(d, static_cast<int32_t>(FilterResult::kUnknown))), unk_bits);
            *pass_mask = pass_bits[0];
            *unk_mask = unk_bits[0];
            return;
        }
#endif
        uint8_t pass = 0;
        uint8_t unk = 0;
        for (int k = 0; k < 8; ++k) {
            const uint8_t s = cache[indices[k]];
            if (s == static_cast<uint8_t>(FilterResult::kSuccess)) {
                pass |= static_cast<uint8_t>(1u << k);
            } else if (s == static_cast<uint8_t>(FilterResult::kUnknown)) {
                unk |= static_cast<uint8_t>(1u << k);
            }
        }
        *pass_mask = pass;
        *unk_mask = unk;
    }

    int LiteralChunk(int remaining) const {
        return std::min(remaining, std::min(literal_count_, kLiteralBuf));
    }

    bool ReadLiteralIndices(int32_t* indices, int n, int32_t dictionary_length) {
        if (ARROW_PREDICT_FALSE(bit_reader_.GetBatch(bit_width_, indices, n) != n)) {
            return false;
        }
        return detail::IndicesInRange(indices, n, dictionary_length);
    }

    bool SkipLiteralBits(int n) {
        return bit_reader_.Advance(static_cast<int64_t>(bit_width_) * n);
    }

    template <typename T>
    static int32_t ScatterDictPass(const T* dictionary, const int32_t* indices, int n, T* out,
                                   const DictFilterCache* filter, uint8_t* row_bits, int32_t row_off, bool pack) {
        int32_t written = 0;
        for (int x = 0; x < n; ) {
            if (((row_off + x) & 7) == 0 && x + 8 <= n) {
                uint8_t mask = 0;
                uint8_t unk = 0;
                GatherCacheBytes8(filter->cache, indices + x, &mask, &unk);
                if (unk != 0) {
                    for (int k = 0; k < 8; ++k) {
                        if ((unk & static_cast<uint8_t>(1u << k)) == 0) {
                            continue;
                        }
                        const int32_t idx = indices[x + k];
                        if (ResolveFilterCache(filter->cache, idx, dictionary[idx], filter->eval, filter->eval_ctx)) {
                            mask |= static_cast<uint8_t>(1u << k);
                        }
                    }
                }
                ApplyFilterByte(row_bits, row_off + x, mask, filter->combine);
                if (pack) {
                    if (mask != 0) {
                        T tmp[8];
                        LookupDict(dictionary, indices + x, tmp, 8);
#ifdef __aarch64__
                        if constexpr (simd::IsFilterStoreType<T>()) {
                            written += static_cast<int32_t>(simd::FilterStore(tmp, out + written, mask));
                        } else
#endif
                        for (int k = 0; k < 8; ++k) {
                            if (mask & static_cast<uint8_t>(1u << k)) {
                                out[written++] = tmp[k];
                            }
                        }
                    }
                } else {
                    LookupDict(dictionary, indices + x, out + x, 8);
                    written += 8;
                }
                x += 8;
                continue;
            }
            const int32_t idx = indices[x];
            const T val = dictionary[idx];
            const bool pass = ResolveFilterCache(filter->cache, idx, val, filter->eval, filter->eval_ctx);
            ApplyFilterBit(row_bits, row_off + x, pass, filter->combine);
            if (pack) {
                if (pass) {
                    out[written++] = val;
                }
            } else {
                out[x] = val;
                ++written;
            }
            ++x;
        }
        return pack ? written : n;
    }

    template <typename T>
    bool NextCounts() {
        uint32_t indicator_value = 0;
        if (!bit_reader_.GetVlqInt(&indicator_value)) {
            return false;
        }

        const uint32_t count = indicator_value >> 1;
        if (indicator_value & 1) {
            if (ARROW_PREDICT_FALSE(count == 0 || count > static_cast<uint32_t>(INT32_MAX) / 8)) {
                return false;
            }
            literal_count_ = count * 8;
        } else {
            if (ARROW_PREDICT_FALSE(count == 0 || count > static_cast<uint32_t>(INT32_MAX))) {
                return false;
            }
            repeat_count_ = static_cast<int32_t>(count);
            T value = {};
            if (!bit_reader_.GetAligned<T>(::arrow::bit_util::CeilDiv(bit_width_, 8), &value)) {
                return false;
            }
            current_value_ = static_cast<uint64_t>(value);
        }
        return true;
    }

    ::arrow::bit_util::BitReader bit_reader_;
    int bit_width_;
    uint64_t current_value_;
    int32_t repeat_count_;
    int32_t literal_count_;
};

}  // namespace omniruntime::reader
