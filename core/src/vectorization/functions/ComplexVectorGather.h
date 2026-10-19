/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#pragma once

#include <limits>
#include <memory>
#include <utility>
#include <vector>
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {
using SelectedComplexValue = std::pair<vec::BaseVector *, int32_t>;

inline vec::BaseVector *GatherComplexValues(const std::vector<SelectedComplexValue> &selected,
    const type::DataTypePtr &outputType)
{
    using namespace type;
    using namespace vec;
    OMNI_CHECK(selected.size() <= std::numeric_limits<int32_t>::max(), "Complex result exceeds vector capacity");
    auto size = static_cast<int32_t>(selected.size());
    auto result = std::unique_ptr<BaseVector>(VectorHelper::CreateComplexVector(outputType.get(), size));
    auto typeId = outputType->GetId();
    if (typeId == OMNI_ROW) {
        auto rowType = std::static_pointer_cast<RowType>(outputType);
        auto *target = static_cast<RowVector *>(result.get());
        for (int32_t child = 0; child < rowType->Size(); ++child) {
            std::vector<SelectedComplexValue> children;
            children.reserve(size);
            for (auto [source, position] : selected) {
                children.emplace_back(source && !source->IsNull(position)
                    ? static_cast<RowVector *>(source)->ChildAt(child).get() : nullptr, position);
            }
            target->ChildAt(child).reset(GatherComplexValues(children, rowType->Type(child)));
        }
    } else if (typeId == OMNI_ARRAY || typeId == OMNI_MAP) {
        std::vector<SelectedComplexValue> children;
        std::vector<SelectedComplexValue> values;
        for (int32_t row = 0; row < size; ++row) {
            auto [source, position] = selected[row];
            if (source && !source->IsNull(position)) {
                auto *array = typeId == OMNI_ARRAY ? static_cast<ArrayVector *>(source) : nullptr;
                auto *map = typeId == OMNI_MAP ? static_cast<MapVector *>(source) : nullptr;
                auto begin = array ? array->GetOffset(position) : map->GetOffset(position);
                auto length = array ? array->GetSize(position) : map->GetSize(position);
                auto *child = array ? array->GetElementVector().get() : map->GetKeyVector().get();
                OMNI_CHECK(begin >= 0 && length >= 0 && begin <= child->GetSize() &&
                    length <= child->GetSize() - begin &&
                    length <= std::numeric_limits<int32_t>::max() - static_cast<int64_t>(children.size()),
                    "Invalid or oversized complex result");
                if (map) {
                    OMNI_CHECK(begin <= map->GetValueVector()->GetSize() &&
                        length <= map->GetValueVector()->GetSize() - begin, "Invalid map value offsets");
                }
                for (int64_t index = begin; index < begin + length; ++index) {
                    children.emplace_back(child, index);
                    if (map) {
                        values.emplace_back(map->GetValueVector().get(), index);
                    }
                }
            }
            if (typeId == OMNI_ARRAY) {
                static_cast<ArrayVector *>(result.get())->SetOffset(row + 1, children.size());
            } else {
                static_cast<MapVector *>(result.get())->SetOffset(row + 1, children.size());
            }
        }
        if (typeId == OMNI_ARRAY) {
            auto arrayType = std::static_pointer_cast<ArrayType>(outputType);
            static_cast<ArrayVector *>(result.get())->SetElementVector(
                std::shared_ptr<BaseVector>(GatherComplexValues(children, arrayType->ElementType())));
        } else {
            auto mapType = std::static_pointer_cast<MapType>(outputType);
            auto *target = static_cast<MapVector *>(result.get());
            target->SetKeyVector(std::shared_ptr<BaseVector>(GatherComplexValues(children, mapType->Key())));
            target->SetValueVector(std::shared_ptr<BaseVector>(GatherComplexValues(values, mapType->Value())));
        }
    }
    // Materialize leaves so nested results keep flat children across JNI.
    for (int32_t row = 0; row < size; ++row) {
        auto [source, position] = selected[row];
        if (!source || source->IsNull(position)) {
            VectorHelper::SetNull(result.get(), row);
        } else if (typeId != OMNI_ROW && typeId != OMNI_ARRAY && typeId != OMNI_MAP) {
            VectorHelper::CopyValue(source, position, result.get(), row);
        }
    }
    return result.release();
}
} // namespace omniruntime::vectorization
