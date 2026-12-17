/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 */
#include "reader/text/TextWriter.h"

#include <arrow/result.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <string>

#include "reader/arrowadapter/FileSystemAdapter.h"
#include "reader/common/Directories.h"
#include "reader/text/LazySimpleComplex.h"
#include "reader/text/LazySimpleSerdeCodec.h"
#include "util/omni_exception.h"
#include "vector/vector_helper.h"

namespace omniruntime::reader::text {

using omniruntime::exception::OmniException;

namespace {

TextFormatOptions DefaultRawLineOptions()
{
    TextFormatOptions options;
    options.sourceKind = TextSourceKind::SPARK_TEXT;
    options.codecKind = TextCodecKind::RAW_LINE;
    options.common.charset = "UTF-8";
    options.common.compressionCodec = "NONE";
    options.dialect = RawLineOptions{};
    return options;
}

bool IsCompatibleVectorType(type::DataTypeId actual, type::DataTypeId expected)
{
    if (actual == expected) {
        return true;
    }
    // Spark row-to-columnar stores BinaryType bytes in a VarcharVec.
    return (expected == type::OMNI_VARBINARY && actual == type::OMNI_VARCHAR) ||
        (expected == type::OMNI_VARCHAR && actual == type::OMNI_CHAR) ||
        (expected == type::OMNI_DATE32 && actual == type::OMNI_INT) ||
        (expected == type::OMNI_TIMESTAMP && actual == type::OMNI_LONG) ||
        (expected == type::OMNI_DECIMAL64 && actual == type::OMNI_LONG);
}

type::RowTypePtr DefaultRawLineSchema()
{
    return ROW(
        std::vector<std::string>{"value"},
        std::vector<type::DataTypePtr>{std::make_shared<type::VarcharDataType>()});
}

} // namespace

TextWriter::TextWriter() : TextWriter(DefaultRawLineOptions(), DefaultRawLineSchema()) {}

TextWriter::TextWriter(TextFormatOptions options, type::RowTypePtr rowType)
    : options_(std::move(options)),
      rowType_(std::move(rowType)),
      codec_(CreateTextCodec(options_)),
      valueConverter_(options_.common.sessionTimezone)
{
    options_.Validate();
    if (rowType_ == nullptr || rowType_->size() == 0) {
        throw std::runtime_error("Text writer schema is empty.");
    }
    if (options_.IsLazySimple()) {
        ValidateLazySimpleSeparators(*rowType_, options_.LazySimple());
    }
    if (options_.IsRawLine()) {
        if (rowType_->size() != 1 || rowType_->childAt(0)->GetId() != type::OMNI_VARCHAR) {
            throw std::runtime_error("RawLine writer requires exactly one String column.");
        }
        return;
    }
    for (int32_t column = 0; column < rowType_->size(); ++column) {
        const auto typeId = rowType_->childAt(column)->GetId();
        if (options_.IsLazySimple() &&
            (IsLazySimpleComplexType(typeId) || typeId == type::OMNI_VARBINARY)) {
            continue;
        }
        switch (typeId) {
            case type::OMNI_BOOLEAN:
            case type::OMNI_BYTE:
            case type::OMNI_SHORT:
            case type::OMNI_INT:
            case type::OMNI_LONG:
            case type::OMNI_FLOAT:
            case type::OMNI_DOUBLE:
            case type::OMNI_VARCHAR:
            case type::OMNI_DECIMAL64:
            case type::OMNI_DECIMAL128:
            case type::OMNI_DATE32:
            case type::OMNI_TIMESTAMP:
                break;
            default:
                throw std::runtime_error("LazySimple writer schema contains an unsupported type.");
        }
    }
}

TextWriter::~TextWriter()
{
    if (outputSink_ != nullptr && !closed_) {
        try {
            outputSink_->Close();
        } catch (...) {
        }
    } else if (output_ != nullptr && !closed_) {
        output_->Close();
    }
}

void TextWriter::Init(const UriInfo& uri)
{
    std::string fileSystemPath;
    auto fileSystemResult = arrow_adapter::FileSystemFromUriOrPath(uri, &fileSystemPath);
    if (!fileSystemResult.ok()) {
        throw OmniException(fileSystemResult.status().ToString().c_str());
    }
    fileSystem_ = std::move(fileSystemResult).ValueUnsafe();
    if (uri.Scheme() == UriInfo::LOCAL_FILE) {
        const auto parentPath = common::getParentPath(fileSystemPath);
        if (!parentPath.empty() && common::createDirectories(parentPath) != 0) {
            OMNI_FAIL("Create local directories fail, path: {}, err msg: {}", parentPath, strerror(errno));
        }
    }
    auto outputResult = fileSystem_->OpenOutputStream(fileSystemPath);
    if (!outputResult.ok()) {
        throw OmniException(outputResult.status().ToString().c_str());
    }
    output_ = std::move(outputResult).ValueUnsafe();
    outputSink_ = CreateTextOutputSink(output_, options_.Compression(),
        options_.common.compressionBlockSize);
    closed_ = false;
    if (options_.IsCsv() && options_.Csv().delimited.emitHeader) {
        std::vector<TextFieldView> fields;
        for (const auto& name : rowType_->names()) {
            fields.push_back({false, name});
        }
        std::string header;
        codec_->EncodeRecord(fields, header);
        header.push_back('\n');
        outputSink_->Write(reinterpret_cast<const uint8_t*>(header.data()), header.size());
    }
}

void TextWriter::Write(vec::BaseVector* vector, int64_t start, int64_t end)
{
    Write(std::vector<vec::BaseVector*>{vector}, start, end);
}

void TextWriter::Write(
    const std::vector<vec::BaseVector*>& vectors, int64_t start, int64_t end)
{
    if (outputSink_ == nullptr || closed_) {
        throw std::runtime_error("Text writer is not open.");
    }
    if (vectors.size() != static_cast<size_t>(rowType_->size())) {
        throw std::runtime_error("Text writer vector count does not match its schema.");
    }
    if (vectors.empty() || vectors.front() == nullptr ||
        start < 0 || end < start || end > vectors.front()->GetSize()) {
        throw std::runtime_error("Text writer row range is invalid.");
    }
    if (start == end) {
        return;
    }
    for (size_t column = 0; column < vectors.size(); ++column) {
        if (vectors[column] == nullptr || vectors[column]->GetSize() != vectors.front()->GetSize()) {
            throw std::runtime_error("Text writer input vectors have inconsistent sizes.");
        }
        const auto actual = vectors[column]->GetTypeId();
        const auto expected = rowType_->childAt(static_cast<int32_t>(column))->GetId();
        if (!IsCompatibleVectorType(actual, expected)) {
            throw std::runtime_error("Text writer input vector type does not match its schema for column " +
                rowType_->nameOf(static_cast<int32_t>(column)) + ": expected " + std::to_string(expected) +
                ", got " + std::to_string(actual) + ".");
        }
    }

    static constexpr char LINE_FEED = '\n';
    auto writeRecord = [this](std::string_view encoded) {
        if (!encoded.empty()) {
            outputSink_->Write(reinterpret_cast<const uint8_t*>(encoded.data()), encoded.size());
        }
        outputSink_->Write(reinterpret_cast<const uint8_t*>(&LINE_FEED), 1);
    };

    if (options_.IsRawLine()) {
        auto* values = vectors.front();
        for (int64_t row = start; row < end; ++row) {
            const auto index = static_cast<int32_t>(row);
            writeRecord(values->IsNull(index) ? std::string_view{}
                                              : vec::VectorHelper::GetStringValueFromVector(values, index));
        }
        return;
    }

    std::string encoded;
    if (options_.IsLazySimple() && std::any_of(vectors.begin(), vectors.end(),
            [](const auto* vector) { return IsLazySimpleComplexType(vector->GetTypeId()); })) {
        const auto& options = options_.LazySimple();
        std::vector<LazySimpleColumnEncoder> columns;
        columns.reserve(vectors.size());
        for (size_t column = 0; column < vectors.size(); ++column) {
            columns.emplace_back(vectors[column], rowType_->childAt(column), start, end, valueConverter_);
        }
        for (auto row = start; row < end; ++row) {
            encoded.clear();
            for (size_t column = 0; column < columns.size(); ++column) {
                if (column != 0) {
                    encoded.push_back(options.delimited.fieldDelimiter);
                }
                columns[column].Append(row, 1, options, encoded);
            }
            writeRecord(encoded);
        }
        return;
    }

    std::vector<std::unique_ptr<vec::BaseVector>> converted(vectors.size());
    const bool useCsvFormats = options_.sourceKind == TextSourceKind::SPARK_CSV;
    const auto& timestampFormats = options_.temporal.timestampFormats;
    std::vector<TextFieldView> fields(vectors.size());
    for (size_t column = 0; column < vectors.size(); ++column) {
        const auto& columnType = rowType_->childAt(static_cast<int32_t>(column));
        if (options_.IsLazySimple()) {
            fields[column].escapeOnWrite = IsLazySimpleStringType(columnType->GetId());
        }
        // Hive binary can also be backed by a varchar vector and still needs Base64 encoding.
        if (columnType->GetId() == type::OMNI_VARCHAR &&
            vectors[column]->GetTypeId() == type::OMNI_VARCHAR) {
            continue;
        }
        if (options_.IsLazySimple()) {
            converted[column] = valueConverter_.EncodeLazySimpleValueColumn(
                vectors[column], columnType, start, end);
        } else {
            converted[column] = valueConverter_.EncodeColumn(
                vectors[column], columnType, start, end,
                useCsvFormats ? options_.temporal.dateFormat : std::string{},
                useCsvFormats && !timestampFormats.empty() ? timestampFormats.front() : std::string{});
        }
    }

    for (int64_t row = 0; row < end - start; ++row) {
        for (size_t column = 0; column < vectors.size(); ++column) {
            auto* values = converted[column] ? converted[column].get() : vectors[column];
            const auto index = static_cast<int32_t>(converted[column] ? row : start + row);
            auto& field = fields[column];
            field.isNull = values->IsNull(index);
            field.value = field.isNull ? std::string_view{}
                                       : vec::VectorHelper::GetStringValueFromVector(values, index);
        }
        codec_->EncodeRecord(fields, encoded);
        writeRecord(encoded);
    }
}

void TextWriter::Close()
{
    if (outputSink_ == nullptr || closed_) {
        return;
    }
    outputSink_->Close();
    closed_ = true;
}

} // namespace omniruntime::reader::text
