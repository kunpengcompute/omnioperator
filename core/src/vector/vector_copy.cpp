/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Field-wise vector copies with recursive NULL and offset handling.
 */
#include "vector_copy.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include <type_traits>
#include <unordered_map>
#include "array_vector.h"
#include "map_vector.h"
#include "row_vector.h"

namespace omniruntime::vec::copy {
namespace {
struct RowRange {
    uint32_t source;
    int32_t position;
    int32_t length;
};

struct RowSelection {
    const RowReference *rows;
    int32_t size;
    int32_t sourceOffset = 0;
    const std::vector<RowRange> *ranges = nullptr;
    const std::vector<uint8_t> *nullMask = nullptr;
    const std::vector<int32_t> *maxPositions = nullptr;
    mutable size_t rangeIndex = 0;
    mutable int32_t rangeOffset = 0;

    RowReference At(int32_t row) const
    {
        if (nullMask != nullptr && (*nullMask)[row]) {
            return {NULL_SOURCE, 0};
        }
        if (ranges != nullptr) {
            if (row < rangeOffset) {
                rangeIndex = 0;
                rangeOffset = 0;
            }
            while (row - rangeOffset >= (*ranges)[rangeIndex].length) {
                rangeOffset += (*ranges)[rangeIndex++].length;
            }
            const auto &range = (*ranges)[rangeIndex];
            return {range.source, range.position + (row - rangeOffset)};
        }
        return rows == nullptr ? RowReference{0, sourceOffset + row} : rows[row];
    }
};

struct CopyPlan {
    BaseVector *target;
    int32_t targetOffset;
    std::vector<BaseVector *> sources;
    RowSelection selection;
    std::vector<uint8_t> nullMask;
    std::vector<int32_t> maxPositions;
    std::vector<RowRange> elementRanges;
    std::vector<int32_t> offsets;
    std::vector<std::unique_ptr<CopyPlan>> children;
    void (*write)(CopyPlan &) = nullptr;
};

void CheckRange(int64_t offset, int64_t length, int64_t limit)
{
    if (offset < 0 || length < 0 || offset > limit || length > limit - offset) {
        throw OmniException("OPERATOR_RUNTIME_ERROR", "Vector copy row/range is out of bounds");
    }
}

bool SameType(BaseVector *source, BaseVector *target)
{
    const auto sourceType = source->GetTypeId();
    const auto targetType = target->GetTypeId();
    if (sourceType != targetType) {
        return (sourceType == OMNI_CHAR || sourceType == OMNI_VARCHAR) &&
            (targetType == OMNI_CHAR || targetType == OMNI_VARCHAR);
    }
    if (sourceType == OMNI_DECIMAL64 || sourceType == OMNI_DECIMAL128) {
        auto *src = dynamic_cast<DecimalDataType *>(source->GetDataType().get());
        auto *dst = dynamic_cast<DecimalDataType *>(target->GetDataType().get());
        return src == nullptr || dst == nullptr || *src == *dst;
    }
    return true;
}

// Validate a selection once, then share its per-source bounds with all Struct fields.
void PrepareRows(CopyPlan &plan)
{
    if (plan.selection.maxPositions == nullptr) {
        plan.maxPositions.assign(plan.sources.size(), -1);
        auto add = [&](uint32_t source, int32_t position, int32_t length) {
            if (source == NULL_SOURCE || length == 0) {
                return;
            }
            CheckRange(source, 1, plan.sources.size());
            if (plan.sources[source] != nullptr) {
                CheckRange(position, length, std::numeric_limits<int32_t>::max());
                plan.maxPositions[source] = std::max(plan.maxPositions[source], position + length - 1);
            }
        };
        if (plan.selection.nullMask == nullptr && plan.selection.rows == nullptr) {
            if (plan.selection.ranges != nullptr) {
                for (const auto &range : *plan.selection.ranges) {
                    add(range.source, range.position, range.length);
                }
            } else {
                add(0, plan.selection.sourceOffset, plan.selection.size);
            }
        } else {
            for (int32_t row = 0; row < plan.selection.size; ++row) {
                const auto ref = plan.selection.At(row);
                add(ref.source, ref.position, 1);
            }
        }
        plan.selection.maxPositions = &plan.maxPositions;
    }
    for (size_t source = 0; source < plan.sources.size(); ++source) {
        const int32_t position = (*plan.selection.maxPositions)[source];
        if (position >= 0 && plan.sources[source] != nullptr) {
            CheckRange(position, 1, plan.sources[source]->GetSize());
        }
    }
}

// Only complex parents need a mask. Scalar NULLs are checked in the typed copy loop.
void MaskNullRows(CopyPlan &plan)
{
    for (int32_t row = 0; row < plan.selection.size; ++row) {
        auto ref = plan.selection.At(row);
        bool isNull = ref.source == NULL_SOURCE;
        if (!isNull) {
            auto *source = plan.sources[ref.source];
            isNull = source == nullptr;
            if (!isNull) {
                isNull = source->IsNull(source->GetEncoding() == OMNI_ENCODING_CONST ? 0 : ref.position);
            }
        }
        if (isNull && ref.source != NULL_SOURCE) {
            if (plan.nullMask.empty()) {
                plan.nullMask = plan.selection.nullMask == nullptr ? std::vector<uint8_t>(plan.selection.size, 0)
                    : *plan.selection.nullMask;
            }
            plan.nullMask[row] = 1;
        }
    }
    if (!plan.nullMask.empty()) {
        plan.selection.nullMask = &plan.nullMask;
        plan.selection.maxPositions = nullptr;
        PrepareRows(plan);
    }
}

template <typename T>
using Flat = std::conditional_t<std::is_same_v<T, std::string_view>,
    Vector<LargeStringContainer<std::string_view>>, Vector<T>>;

template <typename T, Encoding encoding>
T ReadValue(BaseVector *source, int32_t row)
{
    if constexpr (encoding == OMNI_ENCODING_CONST) {
        return static_cast<ConstVector<T> *>(source)->GetConstValue();
    } else if constexpr (encoding == OMNI_DICTIONARY) {
        return static_cast<Vector<DictionaryContainer<T>> *>(source)->GetValue(row);
    } else if constexpr (encoding == OMNI_FLAT) {
        return static_cast<Flat<T> *>(source)->GetValue(row);
    } else {
        switch (source->GetEncoding()) {
            case OMNI_ENCODING_CONST: return ReadValue<T, OMNI_ENCODING_CONST>(source, row);
            case OMNI_DICTIONARY: return ReadValue<T, OMNI_DICTIONARY>(source, row);
            default: return ReadValue<T, OMNI_FLAT>(source, row);
        }
    }
}

template <typename T, Encoding encoding>
void CopyField(CopyPlan &plan)
{
    auto *target = static_cast<Flat<T> *>(plan.target);
    target->SetNulls(plan.targetOffset, false, plan.selection.size);
    if constexpr (encoding == OMNI_FLAT && !std::is_same_v<T, std::string_view>) {
        if (plan.selection.rows == nullptr && plan.selection.ranges == nullptr &&
            plan.selection.nullMask == nullptr && plan.sources[0] != nullptr && !plan.sources[0]->HasNull()) {
            auto *source = static_cast<Vector<T> *>(plan.sources[0]);
            std::memcpy(target->GetValuesBuffer() + plan.targetOffset,
                source->GetValuesBuffer() + source->GetOffset() + plan.selection.sourceOffset,
                static_cast<size_t>(plan.selection.size) * sizeof(T));
            return;
        }
        if (plan.selection.rows == nullptr && plan.selection.ranges != nullptr &&
            plan.selection.nullMask == nullptr && std::all_of(plan.sources.begin(), plan.sources.end(),
                [](BaseVector *source) { return source != nullptr && !source->HasNull(); })) {
            auto *destination = target->GetValuesBuffer() + plan.targetOffset;
            for (const auto &range : *plan.selection.ranges) {
                auto *source = static_cast<Vector<T> *>(plan.sources[range.source]);
                std::memcpy(destination, source->GetValuesBuffer() + source->GetOffset() + range.position,
                    static_cast<size_t>(range.length) * sizeof(T));
                destination += range.length;
            }
            return;
        }
    }
    for (int32_t row = 0; row < plan.selection.size; ++row) {
        const auto ref = plan.selection.At(row);
        const int32_t destination = plan.targetOffset + row;
        auto *source = ref.source == NULL_SOURCE ? nullptr : plan.sources[ref.source];
        const auto sourceEncoding = encoding == OMNI_ENCODING_INVALID && source != nullptr
            ? source->GetEncoding() : encoding;
        if (source == nullptr || source->IsNull(sourceEncoding == OMNI_ENCODING_CONST ? 0 : ref.position)) {
            target->SetNull(destination);
        } else {
            target->SetValue(destination, ReadValue<T, encoding>(source, ref.position));
        }
    }
}

template <typename T>
bool PrepareField(CopyPlan &plan)
{
    if (plan.target->GetEncoding() != OMNI_FLAT || dynamic_cast<Flat<T> *>(plan.target) == nullptr) {
        return false;
    }
    Encoding uniform = OMNI_ENCODING_INVALID;
    bool mixed = false;
    for (auto *source : plan.sources) {
        if (source == nullptr) {
            continue;
        }
        const auto encoding = source->GetEncoding();
        if ((encoding == OMNI_FLAT && dynamic_cast<Flat<T> *>(source) == nullptr) ||
            (encoding == OMNI_ENCODING_CONST && dynamic_cast<ConstVector<T> *>(source) == nullptr) ||
            (encoding == OMNI_DICTIONARY && dynamic_cast<Vector<DictionaryContainer<T>> *>(source) == nullptr) ||
            (encoding != OMNI_FLAT && encoding != OMNI_ENCODING_CONST && encoding != OMNI_DICTIONARY)) {
            return false;
        }
        mixed |= uniform != OMNI_ENCODING_INVALID && uniform != encoding;
        uniform = encoding;
    }
    if (mixed) {
        plan.write = CopyField<T, OMNI_ENCODING_INVALID>;
    } else if (uniform == OMNI_ENCODING_CONST) {
        plan.write = CopyField<T, OMNI_ENCODING_CONST>;
    } else if (uniform == OMNI_DICTIONARY) {
        plan.write = CopyField<T, OMNI_DICTIONARY>;
    } else {
        plan.write = CopyField<T, OMNI_FLAT>;
    }
    return true;
}

void WriteParentNulls(CopyPlan &plan)
{
    // BaseVector operations only: child offsets are written in each child's own ascending pass.
    plan.target->SetNulls(plan.targetOffset, false, plan.selection.size);
    for (int32_t row = 0; row < plan.selection.size; ++row) {
        if (plan.selection.At(row).source == NULL_SOURCE) {
            plan.target->SetNull(plan.targetOffset + row);
        }
    }
}

void CopyStruct(CopyPlan &plan)
{
    WriteParentNulls(plan);
}

template <typename Collection>
void CopyCollection(CopyPlan &plan)
{
    WriteParentNulls(plan);
    auto *target = static_cast<Collection *>(plan.target);
    for (size_t row = 0; row < plan.offsets.size(); ++row) {
        target->SetOffset(plan.targetOffset + static_cast<int32_t>(row), plan.offsets[row]);
    }
}

std::unique_ptr<CopyPlan> Prepare(const std::vector<BaseVector *> &sources, RowSelection rows,
    BaseVector *target, int32_t targetOffset);

bool PrepareStruct(CopyPlan &plan)
{
    auto *target = dynamic_cast<RowVector *>(plan.target);
    if (target == nullptr || target->GetEncoding() != OMNI_ENCODING_STRUCT) {
        return false;
    }
    for (auto *source : plan.sources) {
        auto *row = dynamic_cast<RowVector *>(source);
        if (source != nullptr && (row == nullptr || row->GetEncoding() != OMNI_ENCODING_STRUCT ||
            row->ChildSize() != target->ChildSize())) {
            return false;
        }
    }
    MaskNullRows(plan);
    for (int32_t field = 0; field < target->ChildSize(); ++field) {
        std::vector<BaseVector *> fields;
        fields.reserve(plan.sources.size());
        for (auto *source : plan.sources) {
            fields.push_back(source == nullptr ? nullptr : static_cast<RowVector *>(source)->ChildAt(field).get());
        }
        auto child = Prepare(fields, plan.selection, target->ChildAt(field).get(), plan.targetOffset);
        if (child == nullptr) {
            return false;
        }
        plan.children.push_back(std::move(child));
    }
    plan.write = CopyStruct;
    return true;
}

template <typename Collection>
bool PrepareCollection(CopyPlan &plan)
{
    auto *target = dynamic_cast<Collection *>(plan.target);
    const auto encoding = plan.target->GetTypeId() == OMNI_ARRAY ? OMNI_ENCODING_ARRAY : OMNI_ENCODING_MAP;
    if (target == nullptr || target->GetEncoding() != encoding) {
        return false;
    }
    std::vector<BaseVector *> elements;
    std::vector<BaseVector *> values;
    for (auto *source : plan.sources) {
        auto *collection = dynamic_cast<Collection *>(source);
        if (source != nullptr && (collection == nullptr || source->GetEncoding() != encoding)) {
            return false;
        }
        if constexpr (std::is_same_v<Collection, ArrayVector>) {
            elements.push_back(collection == nullptr ? nullptr : collection->GetElementVector().get());
        } else {
            elements.push_back(collection == nullptr ? nullptr : collection->GetKeyVector().get());
            values.push_back(collection == nullptr ? nullptr : collection->GetValueVector().get());
        }
    }
    MaskNullRows(plan);
    int64_t end = target->GetOffset(plan.targetOffset);
    CheckRange(end, 0, std::numeric_limits<int32_t>::max());
    plan.offsets.push_back(static_cast<int32_t>(end));
    for (int32_t row = 0; row < plan.selection.size; ++row) {
        auto ref = plan.selection.At(row);
        if (ref.source != NULL_SOURCE) {
            auto *source = static_cast<Collection *>(plan.sources[ref.source]);
            const int64_t start = source->GetOffset(ref.position);
            const int64_t length = source->GetSize(ref.position);
            if (elements[ref.source] == nullptr) {
                return false;
            }
            CheckRange(start, length, elements[ref.source]->GetSize());
            if constexpr (std::is_same_v<Collection, MapVector>) {
                if (values[ref.source] == nullptr) {
                    return false;
                }
                CheckRange(start, length, values[ref.source]->GetSize());
            }
            CheckRange(end, length, std::numeric_limits<int32_t>::max());
            if (length != 0) {
                if (!plan.elementRanges.empty() && plan.elementRanges.back().source == ref.source &&
                    static_cast<int64_t>(plan.elementRanges.back().position) + plan.elementRanges.back().length == start) {
                    plan.elementRanges.back().length += static_cast<int32_t>(length);
                } else {
                    plan.elementRanges.push_back({ref.source, static_cast<int32_t>(start), static_cast<int32_t>(length)});
                }
            }
            end += length;
        }
        plan.offsets.push_back(static_cast<int32_t>(end));
    }
    RowSelection selection{nullptr, static_cast<int32_t>(end - plan.offsets[0]), 0, &plan.elementRanges};
    BaseVector *targetElements;
    if constexpr (std::is_same_v<Collection, ArrayVector>) {
        targetElements = target->GetElementVector().get();
    } else {
        targetElements = target->GetKeyVector().get();
    }
    auto child = Prepare(elements, selection, targetElements, plan.offsets[0]);
    if (child == nullptr) {
        return false;
    }
    plan.children.push_back(std::move(child));
    if constexpr (std::is_same_v<Collection, MapVector>) {
        child = Prepare(values, selection, target->GetValueVector().get(), plan.offsets[0]);
        if (child == nullptr) {
            return false;
        }
        plan.children.push_back(std::move(child));
    }
    plan.write = CopyCollection<Collection>;
    return true;
}

std::unique_ptr<CopyPlan> Prepare(const std::vector<BaseVector *> &sources, RowSelection rows,
    BaseVector *target, int32_t targetOffset)
{
    CheckRange(targetOffset, rows.size, std::numeric_limits<int32_t>::max());
    if (target == nullptr || target->IsSliced() || target->GetOffset() != 0 || targetOffset > target->GetSize()) {
        return nullptr;
    }
    for (auto *source : sources) {
        if (source != nullptr && (source == target || !SameType(source, target))) {
            return nullptr;
        }
    }
    auto plan = std::make_unique<CopyPlan>();
    plan->target = target;
    plan->targetOffset = targetOffset;
    plan->sources = sources;
    plan->selection = rows;
    PrepareRows(*plan);
    bool supported;
    switch (target->GetTypeId()) {
        case OMNI_BOOLEAN: supported = PrepareField<bool>(*plan); break;
        case OMNI_BYTE: supported = PrepareField<int8_t>(*plan); break;
        case OMNI_SHORT: supported = PrepareField<int16_t>(*plan); break;
        case OMNI_INT:
        case OMNI_DATE32:
        case OMNI_TIME32: supported = PrepareField<int32_t>(*plan); break;
        case OMNI_LONG:
        case OMNI_DATE64:
        case OMNI_TIME64:
        case OMNI_TIMESTAMP:
        case OMNI_DECIMAL64: supported = PrepareField<int64_t>(*plan); break;
        case OMNI_DECIMAL128: supported = PrepareField<Decimal128>(*plan); break;
        case OMNI_FLOAT: supported = PrepareField<float>(*plan); break;
        case OMNI_DOUBLE: supported = PrepareField<double>(*plan); break;
        case OMNI_CHAR:
        case OMNI_VARCHAR:
        case OMNI_VARBINARY: supported = PrepareField<std::string_view>(*plan); break;
        case OMNI_ROW: supported = PrepareStruct(*plan); break;
        case OMNI_ARRAY: supported = PrepareCollection<ArrayVector>(*plan); break;
        case OMNI_MAP: supported = PrepareCollection<MapVector>(*plan); break;
        default: supported = false; break;
    }
    if (!supported) {
        return nullptr;
    }
    return plan;
}

void Execute(CopyPlan &plan)
{
    plan.target->Expand(plan.targetOffset + plan.selection.size);
    if (plan.selection.size != 0) {
        plan.write(plan);
    }
    for (auto &child : plan.children) {
        Execute(*child);
    }
}

bool Append(const std::vector<BaseVector *> &sources, RowSelection rows, BaseVector *target, int32_t targetOffset)
{
    if (rows.size == 0) {
        return true;
    }
    auto plan = Prepare(sources, rows, target, targetOffset);
    if (plan == nullptr) {
        return false;
    }
    Execute(*plan);
    return true;
}
} // namespace

bool TryAppendRows(const std::vector<BaseVector *> &sources, const std::vector<RowReference> &rows,
    BaseVector *target, int32_t targetOffset)
{
    CheckRange(0, rows.size(), std::numeric_limits<int32_t>::max());
    return Append(sources, {rows.data(), static_cast<int32_t>(rows.size())}, target, targetOffset);
}

bool TryAppendRange(BaseVector *source, int32_t sourceOffset, int32_t length,
    BaseVector *target, int32_t targetOffset)
{
    CheckRange(sourceOffset, length, std::numeric_limits<int32_t>::max());
    return Append({source}, {nullptr, length, sourceOffset}, target, targetOffset);
}

bool TryAppendRows(const std::vector<VectorRow> &rows, BaseVector *target, int32_t targetOffset)
{
    CheckRange(0, rows.size(), std::numeric_limits<int32_t>::max());
    std::vector<BaseVector *> sources;
    std::vector<RowReference> references;
    references.reserve(rows.size());
    std::unordered_map<BaseVector *, uint32_t> slots;
    for (const auto &row : rows) {
        if (row.vector == nullptr) {
            references.push_back({NULL_SOURCE, 0});
            continue;
        }
        auto [slot, inserted] = slots.try_emplace(row.vector, static_cast<uint32_t>(sources.size()));
        if (inserted) {
            sources.push_back(row.vector);
        }
        references.push_back({slot->second, row.position});
    }
    return TryAppendRows(sources, references, target, targetOffset);
}
} // namespace omniruntime::vec::copy
