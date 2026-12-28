/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#ifndef OMNI_RUNTIME_GLOBAL_DECIMAL_SUM_H
#define OMNI_RUNTIME_GLOBAL_DECIMAL_SUM_H

#include "operator/aggregation/vector_getter.h"

namespace omniruntime::op {
// Spark's global buffer can temporarily exceed decimal(38,s) before cancellation.
// Keep the signed low word plus wraps * 2^128. Even INT64_MAX inputs fit because
// each unscaled input has magnitude < 2^127. Only global states get the extra word.
#pragma pack(push, 1)
template <typename State>
struct GlobalDecimalState : State {
    int64_t wraps;

    bool OutsideDecimalRange() const
    {
        const auto low = this->value.ToInt128();
        return wraps != 0 || low > DECIMAL128_MAX_VALUE || low < DECIMAL128_MIN_VALUE;
    }

    static inline void Add(int128_t &low, int64_t &high, int128_t value)
    {
        if (__builtin_add_overflow(low, value, &low)) {
            high += value < 0 ? -1 : 1;
        }
    }

    template <typename Read>
    int64_t Accumulate(int32_t size, const NullsHelper *nulls, Read read)
    {
        auto low = this->value.ToInt128();
        int64_t high = wraps;
        int64_t count = size;
        if (nulls == nullptr) {
            for (int32_t i = 0; i < size; ++i) {
                Add(low, high, read(i));
            }
        } else {
            for (int32_t i = 0; i < size; ++i) {
                if ((*nulls)[i]) {
                    --count;
                } else {
                    Add(low, high, read(i));
                }
            }
        }
        this->value = Decimal128(low);
        wraps = high;
        return count;
    }

    int64_t AddRaw(BaseVector *vector, int32_t offset, int32_t size, const NullsHelper *nulls)
    {
        if (vector->GetEncoding() == vec::OMNI_ENCODING_CONST) {
            const auto value = static_cast<vec::ConstVector<Decimal128> *>(vector)->GetConstValue().ToInt128();
            return Accumulate(size, nulls, [value](int32_t) { return value; });
        }
        if (vector->GetEncoding() == vec::OMNI_DICTIONARY) {
            auto *values = static_cast<Decimal128 *>(GetValuesFromDict<OMNI_DECIMAL128>(vector));
            const auto *ids = GetIdsFromDict<OMNI_DECIMAL128>(vector) + offset;
            return Accumulate(size, nulls, [=](int32_t i) { return values[ids[i]].ToInt128(); });
        }
        auto *values = static_cast<Decimal128 *>(GetValuesFromVector<OMNI_DECIMAL128>(vector)) + offset;
        return Accumulate(size, nulls, [=](int32_t i) { return values[i].ToInt128(); });
    }

    void Merge(const Decimal128 &partial)
    {
        auto low = this->value.ToInt128();
        int64_t high = wraps;
        Add(low, high, partial.ToInt128());
        this->value = Decimal128(low);
        wraps = high;
    }
};
#pragma pack(pop)
} // namespace omniruntime::op
#endif
