/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#ifndef OMNI_RUNTIME_SORTED_GROUP_BOUNDARIES_H
#define OMNI_RUNTIME_SORTED_GROUP_BOUNDARIES_H

#include <algorithm>
#include <cmath>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

#include "vector/array_vector.h"
#include "vector/row_vector.h"
#include "vector/vector_helper.h"

namespace omniruntime::vec {

namespace detail {
// Bind the physical representation once per key, including nested children.
struct GroupKey {
    BaseVector *vector;
    using Equal = bool (*)(const GroupKey &, int32_t, int32_t);
    Equal equal;
    std::vector<GroupKey> children;

    bool SameValue(int32_t left, int32_t right) const
    {
        if (vector->GetEncoding() == OMNI_ENCODING_CONST) {
            return true;
        }
        const bool leftNull = vector->IsNull(left);
        const bool rightNull = vector->IsNull(right);
        return leftNull || rightNull ? leftNull == rightNull : equal(*this, left, right);
    }
};

template <DataTypeId typeId>
GroupKey::Equal ScalarEquality()
{
    return [](const GroupKey &key, int32_t left, int32_t right) {
        const auto a = VectorHelper::GetFlatValue<typeId>(key.vector, left);
        const auto b = VectorHelper::GetFlatValue<typeId>(key.vector, right);
        if constexpr (std::is_floating_point_v<decltype(a)>) {
            return a == b || (std::isnan(a) && std::isnan(b));
        }
        return a == b;
    };
}

inline std::optional<GroupKey> BindGroupKey(BaseVector *vector, int32_t rowCount)
{
    if (vector == nullptr || vector->GetSize() < rowCount) {
        return std::nullopt;
    }

    switch (vector->GetEncoding()) {
        case OMNI_ENCODING_ARRAY: {
            auto *array = static_cast<ArrayVector *>(vector);
            const auto elementCount = array->GetOffset(rowCount);
            if (elementCount < 0 || elementCount > std::numeric_limits<int32_t>::max()) {
                return std::nullopt;
            }
            auto element = BindGroupKey(array->GetElementVector().get(), static_cast<int32_t>(elementCount));
            if (!element) {
                return std::nullopt;
            }
            return GroupKey{vector, [](const GroupKey &key, int32_t left, int32_t right) {
                auto *array = static_cast<ArrayVector *>(key.vector);
                const auto length = array->GetSize(left);
                if (length != array->GetSize(right)) {
                    return false;
                }
                const auto leftStart = array->GetOffset(left);
                const auto rightStart = array->GetOffset(right);
                for (int64_t i = 0; i < length; ++i) {
                    if (!key.children.front().SameValue(leftStart + i, rightStart + i)) {
                        return false;
                    }
                }
                return true;
            }, {std::move(*element)}};
        }
        case OMNI_ENCODING_STRUCT: {
            auto *row = static_cast<RowVector *>(vector);
            auto children = row->GetRawChildren();
            if (children.empty()) {
                for (const auto &child : row->Children()) {
                    children.push_back(child.get());
                }
            }
            GroupKey key{vector, [](const GroupKey &key, int32_t left, int32_t right) {
                return std::all_of(key.children.begin(), key.children.end(), [&](const GroupKey &child) {
                    return child.SameValue(left, right);
                });
            }, {}};
            key.children.reserve(children.size());
            for (auto *child : children) {
                auto bound = BindGroupKey(child, rowCount);
                if (!bound) {
                    return std::nullopt;
                }
                key.children.push_back(std::move(*bound));
            }
            return key;
        }
        case OMNI_FLAT:
        case OMNI_DICTIONARY:
        case OMNI_ENCODING_CONST:
            try {
                return GroupKey{vector, DYNAMIC_TYPE_DISPATCH(ScalarEquality, vector->GetTypeId()), {}};
            } catch (const exception::OmniException &) {
                // The common vector type dispatch rejects unrepresented scalar types.
                return std::nullopt;
            }
        default:
            return std::nullopt;
    }
}
} // namespace detail

inline std::optional<std::vector<int32_t>> FindSortedGroupStarts(
    const std::vector<BaseVector *> &keyVectors, int32_t rowCount)
{
    if (rowCount < 0) {
        return std::nullopt;
    }
    if (rowCount == 0) {
        return std::vector<int32_t>{};
    }

    std::vector<detail::GroupKey> keys;
    keys.reserve(keyVectors.size());
    for (auto *vector : keyVectors) {
        auto key = detail::BindGroupKey(vector, rowCount);
        if (!key) {
            return std::nullopt;
        }
        keys.push_back(std::move(*key));
    }

    std::vector<int32_t> starts{0};
    for (int32_t row = 1; row < rowCount; ++row) {
        if (std::any_of(keys.begin(), keys.end(), [&](const detail::GroupKey &key) {
            return !key.SameValue(row - 1, row);
        })) {
            starts.push_back(row);
        }
    }
    return starts;
}
} // namespace omniruntime::vec

#endif // OMNI_RUNTIME_SORTED_GROUP_BOUNDARIES_H
