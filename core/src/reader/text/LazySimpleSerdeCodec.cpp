/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 */
#include "reader/text/LazySimpleSerdeCodec.h"

#include <algorithm>
#include <stdexcept>

namespace omniruntime::reader::text {

std::string_view UnescapeLazySimpleString(
    std::string_view value, const DelimitedOptions& options, std::string& storage)
{
    if (!options.escapeEnabled || value.find(options.escapeChar) == std::string_view::npos) {
        return value;
    }
    const auto offset = storage.size();
    for (size_t index = 0; index < value.size(); ++index) {
        auto byte = value[index];
        if (byte == options.escapeChar && index + 1 < value.size()) {
            byte = value[++index];
            if (byte == 'n') {
                byte = '\n';
            } else if (byte == 'r') {
                byte = '\r';
            }
        }
        storage.push_back(byte);
    }
    return std::string_view(storage).substr(offset);
}

void AppendLazySimpleField(std::string_view value, bool escape,
    const LazySimpleOptions& options, std::string& output)
{
    const auto& delimited = options.delimited;
    if (!escape || !delimited.escapeEnabled) {
        output.append(value);
        return;
    }
    for (const char byte : value) {
        if (byte == delimited.escapeChar || byte == delimited.fieldDelimiter ||
            (options.collectionDelimiter != '\0' && byte == options.collectionDelimiter) ||
            (options.mapKeyDelimiter != '\0' && byte == options.mapKeyDelimiter) ||
            options.separators.find(byte) != std::string::npos) {
            output.push_back(delimited.escapeChar);
            if (byte == '\n' || byte == '\r') {
                output.push_back(byte == '\n' ? 'n' : 'r');
                continue;
            }
        }
        output.push_back(byte);
    }
}

LazySimpleSerdeCodec::LazySimpleSerdeCodec(
    LazySimpleOptions options,
    const std::vector<int32_t>& projectedFieldIndices,
    size_t fileFieldCount,
    std::vector<bool> rawProjectedFields)
    : options_(std::move(options)), projectionEnabled_(true), fileFieldCount_(fileFieldCount),
      rawProjectedFields_(std::move(rawProjectedFields))
{
    if (options_.lastColumnTakesRest && fileFieldCount_ == 0) {
        throw std::runtime_error("LazySimple last-column-takes-rest requires the full file schema.");
    }
    projectedFields_.reserve(projectedFieldIndices.size());
    for (size_t outputIndex = 0; outputIndex < projectedFieldIndices.size(); ++outputIndex) {
        if (projectedFieldIndices[outputIndex] < 0) {
            throw std::runtime_error("LazySimple projected field index must be non-negative.");
        }
        projectedFields_.push_back(
            {static_cast<size_t>(projectedFieldIndices[outputIndex]), outputIndex});
    }
    std::stable_sort(
        projectedFields_.begin(),
        projectedFields_.end(),
        [](const ProjectedField& left, const ProjectedField& right) {
            return left.sourceIndex < right.sourceIndex;
        });
}

void LazySimpleSerdeCodec::DecodeField(
    std::string_view raw,
    DecodedTextRecord& output,
    TextFieldView& field) const
{
    const auto& delimited = options_.delimited;
    if (raw == delimited.nullLiteral) {
        field = {true, {}};
        return;
    }
    field = {false, UnescapeLazySimpleString(raw, delimited, output.storage)};
}

void LazySimpleSerdeCodec::AppendDecodedField(
    std::string_view raw, DecodedTextRecord& output) const
{
    output.fields.emplace_back();
    DecodeField(raw, output, output.fields.back());
}

void LazySimpleSerdeCodec::DecodeProjectedRecord(
    std::string_view record, DecodedTextRecord& output) const
{
    output.Reset();
    output.storage.reserve(record.size());
    output.fields.resize(projectedFields_.size(), TextFieldView{true, {}});
    if (projectedFields_.empty()) {
        return;
    }

    const auto& delimited = options_.delimited;
    auto projected = projectedFields_.cbegin();
    size_t sourceIndex = 0;
    size_t fieldStart = 0;
    auto decodeIfProjected = [&](std::string_view raw) {
        if (projected == projectedFields_.cend() || projected->sourceIndex != sourceIndex) {
            return false;
        }
        TextFieldView field;
        const bool keepRaw = !rawProjectedFields_.empty() && rawProjectedFields_[projected->outputIndex];
        if (keepRaw) {
            field = {raw == delimited.nullLiteral, raw};
        } else {
            DecodeField(raw, output, field);
        }
        do {
            output.fields[projected->outputIndex] = field;
            ++projected;
        } while (projected != projectedFields_.cend() &&
            projected->sourceIndex == sourceIndex);
        return projected == projectedFields_.cend();
    };

    if (options_.lastColumnTakesRest && fileFieldCount_ == 1) {
        decodeIfProjected(record);
        return;
    }

    for (size_t index = 0; index < record.size(); ++index) {
        if (delimited.escapeEnabled && record[index] == delimited.escapeChar &&
            index + 1 < record.size()) {
            ++index;
            continue;
        }
        if (record[index] != delimited.fieldDelimiter) {
            continue;
        }
        if (decodeIfProjected(record.substr(fieldStart, index - fieldStart))) {
            return;
        }
        ++sourceIndex;
        fieldStart = index + 1;
        if (options_.lastColumnTakesRest && sourceIndex + 1 == fileFieldCount_) {
            break;
        }
    }
    decodeIfProjected(record.substr(fieldStart));
}

void LazySimpleSerdeCodec::DecodeRecord(
    std::string_view record, DecodedTextRecord& output) const
{
    if (projectionEnabled_) {
        DecodeProjectedRecord(record, output);
        return;
    }
    output.Reset();
    output.storage.reserve(record.size());
    const auto& delimited = options_.delimited;
    size_t fieldStart = 0;
    for (size_t index = 0; index < record.size(); ++index) {
        if (delimited.escapeEnabled && record[index] == delimited.escapeChar &&
            index + 1 < record.size()) {
            ++index;
            continue;
        }
        if (record[index] == delimited.fieldDelimiter) {
            AppendDecodedField(record.substr(fieldStart, index - fieldStart), output);
            fieldStart = index + 1;
        }
    }
    AppendDecodedField(record.substr(fieldStart), output);
}

void LazySimpleSerdeCodec::EncodeRecord(
    const std::vector<TextFieldView>& fields, std::string& output) const
{
    output.clear();
    const auto& delimited = options_.delimited;
    for (size_t fieldIndex = 0; fieldIndex < fields.size(); ++fieldIndex) {
        if (fieldIndex > 0) {
            output.push_back(delimited.fieldDelimiter);
        }
        const auto& field = fields[fieldIndex];
        if (field.isNull) {
            output.append(delimited.nullLiteral);
            continue;
        }
        AppendLazySimpleField(field.value, field.escapeOnWrite, options_, output);
    }
}

} // namespace omniruntime::reader::text
