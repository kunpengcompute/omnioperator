/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark SQL floating extrema.
 */
#pragma once

#include "state_flag_operation.h"
#include "type/floating_point_util.h"

namespace omniruntime::op {
// Spark orders NaN above infinity. Test the exceptional operand only for unordered pairs.
template <bool isMax, typename T>
inline T FloatingExtreme(T current, T value)
{
    if (__builtin_expect(std::isunordered(value, current), false)) {
        return type::FloatingPointUtil::IsNaN(isMax ? value : current) ? value : current;
    }
    return (isMax ? value > current : value < current) ? value : current;
}

template <bool isMax, typename T>
inline void MergeFloatingBatch(T &result, AggValueState &flag, T batch)
{
    if (flag == AggValueState::EMPTY_VALUE ||
        (isMax ? type::FloatingPointUtil::GreaterThan(batch, result)
               : type::FloatingPointUtil::LessThan(batch, result))) {
        result = batch;
    }
    flag = AggValueState::NORMAL;
}
} // namespace omniruntime::op

#ifdef __ARM_FEATURE_SVE
#include <arm_sve.h>
#endif
#include <cstdint>
#include <limits>
#include <type_traits>

namespace omniruntime::op {
template <bool isMax, typename T, bool dictionary, bool nullable>
inline bool ReduceFloating(const T *values, const int32_t *indices, const uint8_t *nulls, int32_t count, T &out)
{
    static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
    if (count <= 0) {
        return false;
    }
#ifdef __ARM_FEATURE_SVE
    constexpr bool wide = std::is_same_v<T, double>;
    const int32_t lanes = wide ? svcntd() : svcntw();
    auto reduce = [&](auto state) {
        // Count NaNs as valid rows even when the minimum ignores them.
        svbool_t valid = svpfalse_b();
        auto step = [&](auto accumulator, int64_t i, svbool_t pg) {
            if constexpr (nullable) {
                if constexpr (wide) {
                    pg = svcmpeq_n_u64(pg, svld1ub_u64(pg, nulls + i), 0);
                } else {
                    pg = svcmpeq_n_u32(pg, svld1ub_u32(pg, nulls + i), 0);
                }
                valid = svorr_b_z(svptrue_b8(), valid, pg);
            }
            auto load = [&]() {
                if constexpr (!dictionary) {
                    return svld1(pg, values + i);
                } else if constexpr (wide) {
                    return svld1_gather_s64index_f64(pg, values, svld1sw_s64(pg, indices + i));
                } else {
                    return svld1_gather_s32index_f32(pg, values, svld1_s32(pg, indices + i));
                }
            };
            auto x = load();
            if constexpr (isMax) {
                return svmax_m(pg, accumulator, x);
            } else {
                return svminnm_m(svcmpeq(pg, x, x), accumulator, x);
            }
        };
        // Independent accumulators avoid a loop-carried dependency on every load.
        auto other = state;
        int64_t i = 0;
        for (; i <= count - 2 * lanes; i += 2 * lanes) {
            state = step(state, i, svptrue_b8());
            other = step(other, i + lanes, svptrue_b8());
        }
        for (; i < count; i += lanes) {
            const int64_t end = count;
            state = step(state, i, wide ? svwhilelt_b64(i, end) : svwhilelt_b32(i, end));
        }
        state = isMax ? svmax_x(svptrue_b8(), state, other) : svminnm_x(svptrue_b8(), state, other);
        if (nullable && !svptest_any(svptrue_b8(), valid)) {
            return false;
        }
        if constexpr (isMax) {
            out = svmaxv(svptrue_b8(), state);
        } else {
            out = svminnmv(svptrue_b8(), state);
        }
        return true;
    };
    // MAX propagates NaNs. MIN keeps its NaN seed only for an all-NaN batch.
    constexpr T init = isMax ? -std::numeric_limits<T>::infinity() : std::numeric_limits<T>::quiet_NaN();
    if constexpr (wide) {
        return reduce(svdup_n_f64(init));
    } else {
        return reduce(svdup_n_f32(init));
    }
#else
    bool valid = false;
    T result = isMax ? -std::numeric_limits<T>::infinity() : std::numeric_limits<T>::quiet_NaN();
    for (int32_t i = 0; i < count; ++i) {
        if (nullable && nulls[i]) {
            continue;
        }
        result = FloatingExtreme<isMax>(result, values[dictionary ? indices[i] : i]);
        valid = true;
    }
    out = result;
    return valid;
#endif
}
} // namespace omniruntime::op
