/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 */
#include "reader/text/LazySimpleComplex.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <unordered_set>

#include "reader/text/LazySimpleSerdeCodec.h"
#include "vector/array_vector.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"
#include "vector/vector_helper.h"

namespace omniruntime::reader::text {
namespace {

using Field = std::optional<std::string_view>;

size_t SeparatorDepth(const type::DataType& type)
{
    switch (type.GetId()) {
        case type::OMNI_ARRAY:
            return 1 + SeparatorDepth(*static_cast<const type::ArrayType&>(type).ElementType());
        case type::OMNI_MAP: {
            const auto& map = static_cast<const type::MapType&>(type);
            return 2 + std::max(SeparatorDepth(*map.Key()), SeparatorDepth(*map.Value()));
        }
        case type::OMNI_ROW: {
            const auto& row = static_cast<const type::RowType&>(type);
            size_t childDepth = 0;
            for (int32_t child = 0; child < row.size(); ++child) {
                childDepth = std::max(childDepth, SeparatorDepth(*row.childAt(child)));
            }
            return 1 + childDepth;
        }
        default:
            return 0;
    }
}

bool IsIntegral(type::DataTypeId id)
{
    return id == type::OMNI_BYTE || id == type::OMNI_SHORT ||
        id == type::OMNI_INT || id == type::OMNI_LONG;
}

bool IsEscaped(std::string_view value, size_t index, const DelimitedOptions& options)
{
    return options.escapeEnabled && value[index] == options.escapeChar && index + 1 < value.size();
}

size_t FindSeparator(std::string_view value, char separator, const DelimitedOptions& options)
{
    for (size_t index = 0; index < value.size(); ++index) {
        if (IsEscaped(value, index, options)) {
            ++index;
        } else if (value[index] == separator) {
            return index;
        }
    }
    return std::string_view::npos;
}

Field NextField(std::string_view& rest, bool& hasField, char separator, const DelimitedOptions& options)
{
    if (!hasField) {
        return std::nullopt;
    }
    const auto end = FindSeparator(rest, separator, options);
    const auto field = rest.substr(0, end);
    hasField = end != std::string_view::npos;
    if (hasField) {
        rest.remove_prefix(end + 1);
    }
    return field;
}

bool IsNull(Field field, const LazySimpleOptions& options)
{
    return !field || *field == options.delimited.nullLiteral;
}

bool IsHiveBoolean(std::string_view value)
{
    const std::string_view expected = value.size() == 4 ? "true" : "false";
    return value.size() == expected.size() &&
        std::equal(value.begin(), value.end(), expected.begin(),
            [](unsigned char actual, char lower) { return (actual | 0x20) == lower; });
}

int32_t VectorSize(size_t size)
{
    if (size > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        throw std::runtime_error("LazySimple vector exceeds the maximum size.");
    }
    return static_cast<int32_t>(size);
}

std::unique_ptr<vec::BaseVector> DecodeLeaf(
    const std::vector<Field>& fields, const type::DataTypePtr& type,
    const LazySimpleOptions& options, const TextValueConverter& converter,
    const std::vector<std::string>& timestampFormats, mem::OmniTaskMemoryPool* pool)
{
    const auto size = VectorSize(fields.size());
    if (size == 0) {
        return std::unique_ptr<vec::BaseVector>(vec::VectorHelper::CreateFlatVector(pool, type->GetId(), 0));
    }
    std::unique_ptr<vec::BaseVector> values(vec::VectorHelper::CreateStringVector(pool, size));
    auto* strings = static_cast<vec::Vector<vec::LargeStringContainer<std::string_view>>*>(values.get());
    const auto typeId = type->GetId();
    const bool integral = IsIntegral(typeId);
    std::string scratch;
    for (int32_t index = 0; index < size; ++index) {
        const auto field = fields[index];
        // Hive integral parsers reject whitespace. Keep the SQL cast for range checking
        // and truncation of valid fractional input.
        if (IsNull(field, options) ||
            (integral && field->find_first_not_of("0123456789+-.") != std::string_view::npos) ||
            (typeId == type::OMNI_BOOLEAN && !IsHiveBoolean(*field))) {
            strings->SetNull(index);
        } else {
            auto value = *field;
            if (IsLazySimpleStringType(typeId)) {
                scratch.clear();
                value = UnescapeLazySimpleString(value, options.delimited, scratch);
            } else if (typeId == type::OMNI_BOOLEAN) {
                value = value.size() == 4 ? "true" : "false";
            }
            strings->SetValue(index, value);
        }
    }
    return converter.DecodeLazySimpleValueColumn(std::move(values), type, timestampFormats);
}

template <typename Collection>
void SetCollectionRows(
    Collection& vector, const std::vector<int32_t>& ends,
    const std::vector<Field>& fields, const LazySimpleOptions& options)
{
    for (int32_t row = 0; row < vector.GetSize(); ++row) {
        if (IsNull(fields[row], options)) {
            vector.SetNull(row);
        } else {
            vector.GetOffsets()[row + 1] = ends[row];
        }
    }
}

std::unique_ptr<vec::BaseVector> DecodeValues(
    const std::vector<Field>& fields, const type::DataTypePtr& type, size_t level,
    const LazySimpleOptions& options, const TextValueConverter& converter,
    const std::vector<std::string>& timestampFormats, mem::OmniTaskMemoryPool* pool)
{
    if (!IsLazySimpleComplexType(type->GetId())) {
        return DecodeLeaf(fields, type, options, converter, timestampFormats, pool);
    }
    const auto count = VectorSize(fields.size());
    const auto separator = options.separators.at(level);
    if (type->GetId() == type::OMNI_ROW) {
        const auto& rowType = static_cast<const type::RowType&>(*type);
        std::vector<std::vector<Field>> values(rowType.size());
        for (auto field : fields) {
            auto rest = field.value_or(std::string_view{});
            bool hasField = !IsNull(field, options);
            for (auto& child : values) {
                child.push_back(NextField(rest, hasField, separator, options.delimited));
            }
        }
        auto rows = std::make_unique<vec::RowVector>(count, pool);
        for (int32_t child = 0; child < rowType.size(); ++child) {
            rows->AddChild(DecodeValues(values[child], rowType.childAt(child), level + 1,
                options, converter, timestampFormats, pool));
        }
        for (int32_t row = 0; row < count; ++row) {
            if (IsNull(fields[row], options)) {
                rows->SetNull(row);
            }
        }
        return rows;
    }

    const bool isMap = type->GetId() == type::OMNI_MAP;
    const char keySeparator = isMap ? options.separators.at(level + 1) : '\0';
    std::vector<int32_t> ends;
    ends.reserve(count);
    std::vector<Field> keys;
    std::vector<Field> values;
    std::unordered_set<std::string> seen;
    std::string scratch;
    for (auto field : fields) {
        if (!IsNull(field, options) && !field->empty()) {
            seen.clear();
            for (size_t start = 0; start <= field->size();) {
                const auto rest = field->substr(start);
                const auto end = FindSeparator(rest, separator, options.delimited);
                const auto entry = rest.substr(0, end);
                start += entry.size() + 1;
                if (!isMap) {
                    values.emplace_back(entry);
                    continue;
                }
                const auto keyEnd = FindSeparator(entry, keySeparator, options.delimited);
                const auto key = entry.substr(0, keyEnd);
                scratch.clear();
                if (IsNull(key, options) ||
                    !seen.emplace(UnescapeLazySimpleString(key, options.delimited, scratch)).second) {
                    continue;
                }
                keys.emplace_back(key);
                values.emplace_back(keyEnd == std::string_view::npos
                    ? Field{} : Field{entry.substr(keyEnd + 1)});
            }
        }
        ends.push_back(VectorSize(values.size()));
    }
    if (isMap) {
        const auto& mapType = static_cast<const type::MapType&>(*type);
        auto maps = std::make_unique<vec::MapVector>(count,
            DecodeValues(keys, mapType.Key(), level + 2, options, converter, timestampFormats, pool),
            DecodeValues(values, mapType.Value(), level + 2, options, converter, timestampFormats, pool), pool);
        SetCollectionRows(*maps, ends, fields, options);
        return maps;
    }
    const auto& arrayType = static_cast<const type::ArrayType&>(*type);
    auto arrays = std::make_unique<vec::ArrayVector>(count,
        DecodeValues(values, arrayType.ElementType(), level + 1, options, converter, timestampFormats, pool), pool);
    SetCollectionRows(*arrays, ends, fields, options);
    return arrays;
}

} // namespace

bool IsLazySimpleComplexType(type::DataTypeId type)
{
    return type == type::OMNI_ARRAY || type == type::OMNI_MAP || type == type::OMNI_ROW;
}

void ValidateLazySimpleSeparators(const type::RowType& schema, const LazySimpleOptions& options)
{
    for (int32_t column = 0; column < schema.size(); ++column) {
        const auto depth = SeparatorDepth(*schema.childAt(column));
        if (depth != 0 && options.separators.size() <= depth) {
            // The first separator splits the top-level fields.
            throw std::runtime_error("LazySimple column " + schema.nameOf(column) + " requires " +
                std::to_string(depth + 1) + " bytes in text.lazy_simple_separators, got " +
                std::to_string(options.separators.size()) + ".");
        }
    }
}

std::unique_ptr<vec::BaseVector> DecodeLazySimpleColumn(
    const std::vector<std::optional<std::string>>& raw,
    const type::DataTypePtr& type, const LazySimpleOptions& options, const TextValueConverter& converter,
    const std::vector<std::string>& timestampFormats, mem::OmniTaskMemoryPool* pool)
{
    std::vector<Field> fields;
    fields.reserve(raw.size());
    for (const auto& field : raw) {
        fields.push_back(field ? Field{*field} : std::nullopt);
    }
    return DecodeValues(fields, type, 1, options, converter, timestampFormats, pool);
}

LazySimpleColumnEncoder::LazySimpleColumnEncoder(
    vec::BaseVector* vector, const type::DataTypePtr& type, int64_t begin, int64_t end,
    const TextValueConverter& converter)
    : vector_(vector), begin_(begin)
{
    switch (type->GetId()) {
        case type::OMNI_ARRAY: {
            auto* array = dynamic_cast<vec::ArrayVector*>(vector);
            if (!array) {
                throw std::runtime_error("LazySimple writer requires an ArrayVector.");
            }
            children_.emplace_back(array->GetElementVector().get(),
                static_cast<const type::ArrayType&>(*type).ElementType(),
                array->GetOffset(begin), array->GetOffset(end), converter);
            break;
        }
        case type::OMNI_MAP: {
            auto* map = dynamic_cast<vec::MapVector*>(vector);
            if (!map) {
                throw std::runtime_error("LazySimple writer requires a MapVector.");
            }
            const auto& mapType = static_cast<const type::MapType&>(*type);
            children_.emplace_back(map->GetKeyVector().get(), mapType.Key(),
                map->GetOffset(begin), map->GetOffset(end), converter);
            children_.emplace_back(map->GetValueVector().get(), mapType.Value(),
                map->GetOffset(begin), map->GetOffset(end), converter);
            break;
        }
        case type::OMNI_ROW: {
            auto* row = dynamic_cast<vec::RowVector*>(vector);
            const auto& rowType = static_cast<const type::RowType&>(*type);
            if (!row || row->ChildSize() != rowType.size()) {
                throw std::runtime_error("LazySimple writer requires a matching RowVector.");
            }
            for (int32_t child = 0; child < rowType.size(); ++child) {
                children_.emplace_back(row->ChildAt(child).get(),
                    rowType.childAt(child), begin, end, converter);
            }
            break;
        }
        default:
            if (begin != end) {
                strings_ = converter.EncodeLazySimpleValueColumn(vector, type, begin, end);
            }
            escapeLeaf_ = IsLazySimpleStringType(type->GetId());
            break;
    }
}

void LazySimpleColumnEncoder::Append(
    int64_t row, size_t level, const LazySimpleOptions& options, std::string& out) const
{
    if (vector_->IsNull(row)) {
        out.append(options.delimited.nullLiteral);
        return;
    }
    if (strings_) {
        const auto index = static_cast<int32_t>(row - begin_);
        if (strings_->IsNull(index)) {
            out.append(options.delimited.nullLiteral);
        } else {
            AppendLazySimpleField(vec::VectorHelper::GetStringValueFromVector(strings_.get(), index),
                escapeLeaf_, options, out);
        }
        return;
    }

    const auto separator = options.separators.at(level);
    switch (vector_->GetTypeId()) {
        case type::OMNI_ARRAY: {
            auto* array = static_cast<vec::ArrayVector*>(vector_);
            const auto begin = array->GetOffset(row);
            for (auto index = begin; index < array->GetOffset(row + 1); ++index) {
                if (index != begin) {
                    out.push_back(separator);
                }
                children_[0].Append(index, level + 1, options, out);
            }
            break;
        }
        case type::OMNI_MAP: {
            auto* map = static_cast<vec::MapVector*>(vector_);
            const auto begin = map->GetOffset(row);
            for (auto index = begin; index < map->GetOffset(row + 1); ++index) {
                if (index != begin) {
                    out.push_back(separator);
                }
                children_[0].Append(index, level + 2, options, out);
                out.push_back(options.separators.at(level + 1));
                children_[1].Append(index, level + 2, options, out);
            }
            break;
        }
        case type::OMNI_ROW:
            for (size_t child = 0; child < children_.size(); ++child) {
                if (child != 0) {
                    out.push_back(separator);
                }
                children_[child].Append(row, level + 1, options, out);
            }
            break;
        default:
            throw std::runtime_error("LazySimple writer is missing its encoded column.");
    }
}

} // namespace omniruntime::reader::text
