/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: In expression implementation for SimpleFunction framework
 */

#include "vectorization/SimpleFunction.h"
#include "./vectorization/VectorReaders.h"
#include "type/data_type.h"
#include "vector/string_view.h"
#include "../SimpleFunctionMetadata.h"
#include "../registration/SimpleFunctionRegistry.h"

#include <algorithm>
#include <set>
#include <type_traits>
#include <unordered_set>
#include <vector>

namespace omniruntime::vectorization {
namespace {
// Lookup set for IN. A short literal list (the common TPC-DS shape: a handful of categories, states
// or months) is scanned linearly -- equality checks the length (and the StringView prefix) first, so
// most misses cost a compare or two. Longer lists use a hash set. Types without a std::hash (and
// bool) keep the ordered set.
template <typename T>
class InLookup {
public:
    void Insert(const T &value)
    {
        if constexpr (kHashable) {
            if (std::find(small_.begin(), small_.end(), value) == small_.end()) {
                small_.push_back(value);
            }
        }
        set_.insert(value);
    }

    ALWAYS_INLINE bool Contains(const T &value) const
    {
        if constexpr (kHashable) {
            if (small_.size() <= kLinearLimit) {
                for (const auto &element : small_) {
                    if (element == value) {
                        return true;
                    }
                }
                return false;
            }
        }
        return set_.find(value) != set_.end();
    }

private:
    static constexpr size_t kLinearLimit = 8;
    static constexpr bool kHashable = (std::is_integral_v<T> && !std::is_same_v<T, bool>) ||
        std::is_floating_point_v<T> || std::is_same_v<T, std::string_view> || std::is_same_v<T, vec::StringView>;
    std::vector<T> small_;
    std::conditional_t<kHashable, std::unordered_set<T>, std::set<T>> set_;
};

template <typename TInput>
struct InFunctionOuter {
    template <typename TExecCtx>
    struct InFunctionInner {
        ALWAYS_INLINE void initialize(const std::vector<type::DataTypeId> & /*inputTypes*/, const config::QueryConfig &,
            const TInput * /*searchTerm*/, const ArrayView<true, TInput> *searchElements)
        {
            if (searchElements == nullptr) {
                return;
            }

            for (const auto &entry : *searchElements) {
                if (!entry.has_value()) {
                    hasNull_ = true;
                    continue;
                }
                elements_.Insert(entry.value());
            }
        }

        ALWAYS_INLINE bool callNullable(bool &result, const TInput *searchTerm, const ArrayView<true, TInput> * /*array*/)
        {
            if (searchTerm == nullptr) {
                return false;
            }

            result = elements_.Contains(*searchTerm);
            if (hasNull_ && !result) {
                return false;
            }
            return true;
        }

    private:
        InLookup<TInput> elements_;
        bool hasNull_{false};
    };

    template <typename T>
    using Inner = typename InFunctionOuter<TInput>::template InFunctionInner<T>;
};

template <typename T>
void registerInFn(const std::string &prefix, const DataTypeId &typeId)
{
    RegisterFunction<InFunctionOuter<T>::template Inner, bool, T, ArrayView<true, T>>(prefix + "in",
        {typeId, OMNI_ARRAY}, OMNI_BOOLEAN);
}
} // namespace

void registerIn(const std::string &prefix)
{
    registerInFn<bool>(prefix, OMNI_BOOLEAN);
    registerInFn<int8_t>(prefix, OMNI_BYTE);
    registerInFn<int16_t>(prefix, OMNI_SHORT);
    registerInFn<int32_t>(prefix, OMNI_INT);
    registerInFn<int32_t>(prefix, OMNI_DATE32);
    registerInFn<int64_t>(prefix, OMNI_LONG);
    registerInFn<int64_t>(prefix, OMNI_TIMESTAMP);
    registerInFn<float>(prefix, OMNI_FLOAT);
    registerInFn<double>(prefix, OMNI_DOUBLE);
    registerInFn<std::string_view>(prefix, OMNI_VARCHAR);
    registerInFn<vec::StringView>(prefix, OMNI_STRING_VIEW);
    registerInFn<Decimal128>(prefix, OMNI_DECIMAL128);
}
}
