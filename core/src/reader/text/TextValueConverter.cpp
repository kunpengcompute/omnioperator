/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 */
#include "reader/text/TextValueConverter.h"

#include <double-conversion/double-conversion.h>

#include <limits>
#include <optional>
#include <stack>
#include <stdexcept>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "codegen/func_signature.h"
#include "operator/execution_context.h"
#include "vector/vector_helper.h"
#include "vectorization/VectorFunction.h"
#include "vectorization/functions/Base64Util.h"
#include "vectorization/functions/CastExpr.h"
#include "vectorization/registration/Register.h"

namespace omniruntime::reader::text {
namespace {

using StringVector = vec::Vector<vec::LargeStringContainer<std::string_view>>;

std::string_view DecodeHiveBinary(std::string_view value, std::string& scratch, bool extendedWhitespace)
{
    // LazyBinary attempts lenient Base64 decoding only when the entire field is in the alphabet.
    size_t digits = 0;
    bool padded = false;
    bool urlSafe = false;
    size_t endOfDigits = 0;
    for (size_t index = 0; index < value.size(); ++index) {
        const auto byte = value[index];
        if (byte == '=') {
            padded = true;
        } else if (byte == ' ' || byte == '\t' || byte == '\r' || byte == '\n' ||
            (extendedWhitespace && (byte == '\v' || byte == '\f' || (byte >= '\x1c' && byte <= '\x1f')))) {
            continue;
        } else {
            const bool urlDigit = byte == '-' || byte == '_';
            if (!urlDigit && vectorization::Base64DecodeChar(byte) == 255) {
                return value;
            }
            if (!padded) {
                urlSafe |= urlDigit;
                endOfDigits = index;
                ++digits;
            }
        }
    }
    if (digits < 2) {
        return value;
    }
    // Commons Codec keeps complete groups and discards a single dangling Base64 digit.
    auto input = value.substr(0, endOfDigits + (digits % 4 == 1 ? 0 : 1));
    std::string normalized;
    if (urlSafe) {
        normalized.assign(input);
        for (auto& byte : normalized) {
            if (byte == '-') {
                byte = '+';
            } else if (byte == '_') {
                byte = '/';
            }
        }
        input = normalized;
    }
    scratch.resize(input.size());
    size_t decodedSize = 0;
    const auto status = vectorization::Base64Decode(
        input.data(), input.size(), scratch.data(), scratch.size(), &decodedSize);
    return status.ok() && decodedSize != 0 ? std::string_view(scratch.data(), decodedSize) : value;
}

std::optional<float> ParseHiveFloat(std::string_view value)
{
    // Hive LazyFloat's initial checks run before Java Float.parseFloat trims the input.
    const auto isDigit = [](char byte) { return byte >= '0' && byte <= '9'; };
    if (value.empty() || (value.size() == 1 && !isDigit(value.front())) ||
        (value.size() == 2 && !isDigit(value.front()) && !isDigit(value.back())) ||
        (value.size() == 4 && (value.front() == 'N' || value.front() == 'n'))) {
        return std::nullopt;
    }
    while (!value.empty() && static_cast<unsigned char>(value.front()) <= ' ') {
        value.remove_prefix(1);
    }
    while (!value.empty() && static_cast<unsigned char>(value.back()) <= ' ') {
        value.remove_suffix(1);
    }
    if (value.size() > 1 && (isDigit(value[value.size() - 2]) || value[value.size() - 2] == '.') &&
        std::string_view("fFdD").find(value.back()) != std::string_view::npos) {
        value.remove_suffix(1);
    }
    if (value.empty() || value.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
        return std::nullopt;
    }
    const auto sign = value.front() == '+' || value.front() == '-' ? 1 : 0;
    const auto prefix = value.substr(sign, 2);
    if ((prefix == "0x" || prefix == "0X") && value.find_first_of("pP", sign + 2) == std::string_view::npos) {
        return std::nullopt;
    }
    static const double_conversion::StringToDoubleConverter parser(
        double_conversion::StringToDoubleConverter::ALLOW_HEX_FLOATS, 0, 0, "Infinity", "NaN");
    int consumed = 0;
    // Parse directly to float to avoid rounding to double and then to float.
    const auto size = static_cast<int>(value.size());
    const auto parsed = parser.StringToFloat(value.data(), size, &consumed);
    return consumed == size ? std::optional<float>(parsed) : std::nullopt;
}

std::string_view FormatHiveFloat(float value, std::string& scratch)
{
    using Converter = double_conversion::DoubleToStringConverter;
    static const Converter formatter(
        Converter::EMIT_TRAILING_DECIMAL_POINT | Converter::EMIT_TRAILING_ZERO_AFTER_POINT,
        "Infinity", "NaN", 'E', -3, 7, 0, 0);
    // A float needs at most nine significant digits. Include room for the sign,
    // decimal point, exponent, and terminating null without requiring a newer library constant.
    constexpr size_t FLOAT_TEXT_CAPACITY = 32;
    char buffer[FLOAT_TEXT_CAPACITY];
    double_conversion::StringBuilder builder(buffer, sizeof(buffer));
    // Emit enough digits to read back the same single-precision value.
    if (!formatter.ToShortestSingle(value, &builder)) {
        throw std::runtime_error("Failed to format LazySimple FLOAT value.");
    }
    const auto size = static_cast<size_t>(builder.position());
    builder.Finalize();
    const std::string_view formatted(buffer, size);
    const auto exponent = formatted.find('E');
    if (exponent == std::string_view::npos || formatted.find('.') < exponent) {
        scratch.assign(formatted);
    } else {
        scratch.assign(formatted.substr(0, exponent));
        scratch.append(".0");
        scratch.append(formatted.substr(exponent));
    }
    return scratch;
}

} // namespace

TextValueConverter::TextValueConverter(std::string sessionTimezone, bool binaryExtendedWhitespace)
    : queryConfig_([&sessionTimezone]() {
        std::unordered_map<std::string, std::string> values;
        if (!sessionTimezone.empty()) {
            values[config::QueryConfig::kSessionTimezone] = std::move(sessionTimezone);
        }
        values[config::QueryConfig::kAdjustTimestampToTimezone] = "true";
        return values;
    }()), binaryExtendedWhitespace_(binaryExtendedWhitespace)
{}

std::unique_ptr<vec::BaseVector> TextValueConverter::CastOwned(
    std::unique_ptr<vec::BaseVector> input,
    const type::DataTypePtr& fromType,
    const type::DataTypePtr& toType) const
{
    if (input == nullptr) {
        throw std::runtime_error("Text value conversion input is null.");
    }
    if (fromType->GetId() == toType->GetId()) {
        return input;
    }
    op::ExecutionContext context(4096, input->GetPool());
    context.SetConfig(queryConfig_);
    context.SetResultRowSize(input->GetSize());
    context.SetThrowOnError(false);
    std::stack<vec::BaseVector*> arguments;
    auto* ownedInput = input.release();
    arguments.push(ownedInput);
    vec::BaseVector* result = nullptr;
    vectorization::CastExpr cast(
        fromType,
        toType,
        true,
        std::make_shared<vectorization::CastHooks>(queryConfig_));
    try {
        cast.Apply(arguments, toType, result, &context);
    } catch (...) {
        delete ownedInput;
        throw;
    }
    if (result == nullptr) {
        throw std::runtime_error("Text value conversion returned a null vector.");
    }
    return std::unique_ptr<vec::BaseVector>(result);
}

std::unique_ptr<vec::BaseVector> TextValueConverter::DecodeColumn(
    std::unique_ptr<vec::BaseVector> strings,
    const type::DataTypePtr& targetType,
    const std::string& dateFormat,
    const std::vector<std::string>& timestampFormats) const
{
    if (targetType->GetId() == type::OMNI_DATE32 && !dateFormat.empty()) {
        auto timestamp = DecodeTimestampFormats(std::move(strings), {dateFormat});
        return CastOwned(std::move(timestamp), type::TimestampType(), targetType);
    }
    if (targetType->GetId() == type::OMNI_TIMESTAMP && !timestampFormats.empty()) {
        return DecodeTimestampFormats(std::move(strings), timestampFormats);
    }
    return CastOwned(
        std::move(strings), std::make_shared<type::VarcharDataType>(), targetType);
}

std::unique_ptr<vec::BaseVector> TextValueConverter::DecodeLazySimpleValueColumn(
    std::unique_ptr<vec::BaseVector> strings,
    const type::DataTypePtr& targetType,
    const std::vector<std::string>& timestampFormats) const
{
    const auto typeId = targetType->GetId();
    if (typeId == type::OMNI_TIMESTAMP && !timestampFormats.empty()) {
        return DecodeTimestampFormats(std::move(strings), timestampFormats, true);
    }
    if (typeId == type::OMNI_VARBINARY) {
        const auto size = strings->GetSize();
        auto output = std::unique_ptr<vec::BaseVector>(
            vec::VectorHelper::CreateFlatVector(strings->GetPool(), typeId, size));
        auto& values = static_cast<StringVector&>(*output);
        std::string scratch;
        for (int32_t row = 0; row < size; ++row) {
            if (strings->IsNull(row)) {
                values.SetNull(row);
            } else {
                values.SetValue(row, DecodeHiveBinary(vec::VectorHelper::GetStringValueFromVector(
                    strings.get(), row), scratch, binaryExtendedWhitespace_));
            }
        }
        return output;
    }
    if (typeId == type::OMNI_FLOAT) {
        const auto size = strings->GetSize();
        auto output = std::unique_ptr<vec::BaseVector>(
            vec::VectorHelper::CreateFlatVector(strings->GetPool(), typeId, size));
        auto& values = static_cast<vec::Vector<float>&>(*output);
        for (int32_t row = 0; row < size; ++row) {
            const auto parsed = strings->IsNull(row) ? std::nullopt : ParseHiveFloat(
                vec::VectorHelper::GetStringValueFromVector(strings.get(), row));
            if (parsed) {
                values.SetValue(row, *parsed);
            } else {
                values.SetNull(row);
            }
        }
        return output;
    }
    return DecodeColumn(std::move(strings), targetType);
}

std::unique_ptr<vec::BaseVector> TextValueConverter::EncodeLazySimpleValueColumn(
    vec::BaseVector* source, const type::DataTypePtr& sourceType, int64_t start, int64_t end) const
{
    const auto typeId = sourceType->GetId();
    if (typeId != type::OMNI_VARBINARY && typeId != type::OMNI_FLOAT) {
        return EncodeColumn(source, sourceType, start, end);
    }
    if (source == nullptr || start < 0 || end < start || end > source->GetSize()) {
        throw std::runtime_error("Text writer row range is invalid.");
    }
    auto output = std::unique_ptr<vec::BaseVector>(
        vec::VectorHelper::CreateStringVector(source->GetPool(), static_cast<uint32_t>(end - start)));
    auto& values = static_cast<StringVector&>(*output);
    std::string scratch;
    for (auto row = static_cast<int32_t>(start); row < end; ++row) {
        const auto outputRow = static_cast<int32_t>(row - start);
        if (source->IsNull(row)) {
            values.SetNull(outputRow);
        } else if (typeId == type::OMNI_VARBINARY) {
            const auto value = vec::VectorHelper::GetStringValueFromVector(source, row);
            scratch.resize(vectorization::Base64EncodedSize(value.size()));
            vectorization::Base64Encode(value.data(), value.size(), scratch.data());
            values.SetValue(outputRow, scratch);
        } else {
            const auto value = vec::VectorHelper::GetValueFromVector<float>(source, row);
            values.SetValue(outputRow, FormatHiveFloat(value, scratch));
        }
    }
    return output;
}

std::unique_ptr<vec::BaseVector> TextValueConverter::EncodeColumn(
    vec::BaseVector* source,
    const type::DataTypePtr& sourceType,
    int64_t start,
    int64_t end,
    const std::string& dateFormat,
    const std::string& timestampFormat) const
{
    if (source == nullptr || start < 0 || end < start || end > source->GetSize()) {
        throw std::runtime_error("Text writer row range is invalid.");
    }
    const auto size = static_cast<int32_t>(end - start);
    std::unique_ptr<vec::BaseVector> copied;
    if (source->GetEncoding() == vec::OMNI_FLAT) {
        std::vector<int> positions(static_cast<size_t>(size));
        for (int32_t row = 0; row < size; ++row) {
            positions[row] = static_cast<int>(start + row);
        }
        copied.reset(vec::VectorHelper::CopyPositionsVector(source, positions.data(), 0, size));
    } else {
        // CastExpr requires flat input. CopyPositionsVector preserves dictionary/constant encoding.
        copied.reset(vec::VectorHelper::CreateFlatVector(source->GetPool(), source->GetTypeId(), size));
        for (int32_t row = 0; row < size; ++row) {
            const auto sourceRow = static_cast<int32_t>(start + row);
            if (source->IsNull(sourceRow)) {
                copied->SetNull(row);
            } else {
                vec::VectorHelper::CopyValue(source, sourceRow, copied.get(), row);
            }
        }
    }
    if (sourceType->GetId() == type::OMNI_DATE32 && !dateFormat.empty()) {
        auto timestamp = CastOwned(std::move(copied), sourceType, type::TimestampType());
        return ApplyFormatFunction("DateFormat", std::move(timestamp),
            type::OMNI_TIMESTAMP, type::OMNI_VARCHAR, dateFormat);
    }
    if (sourceType->GetId() == type::OMNI_TIMESTAMP && !timestampFormat.empty()) {
        return ApplyFormatFunction("DateFormat", std::move(copied),
            type::OMNI_TIMESTAMP, type::OMNI_VARCHAR, timestampFormat);
    }
    return CastOwned(
        std::move(copied), sourceType, std::make_shared<type::VarcharDataType>());
}

std::unique_ptr<vec::BaseVector> TextValueConverter::ApplyFormatFunction(
    const std::string& functionName,
    std::unique_ptr<vec::BaseVector> input,
    type::DataTypeId inputType,
    type::DataTypeId outputType,
    const std::string& format) const
{
    vectorization::link_register_functions();
    auto signature = std::make_shared<codegen::FunctionSignature>(
        functionName,
        std::vector<type::DataTypeId>{inputType, type::OMNI_VARCHAR},
        outputType);
    auto function = vectorization::VectorFunction::Find(signature, queryConfig_);
    if (function == nullptr) {
        throw std::runtime_error("Text time conversion function is not registered: " + functionName);
    }
    op::ExecutionContext context(4096, input->GetPool());
    context.SetConfig(queryConfig_);
    context.SetResultRowSize(input->GetSize());
    context.SetThrowOnError(false);
    std::stack<vec::BaseVector*> arguments;
    arguments.push(input.release());
    arguments.push(new vec::ConstVector<std::string_view>(
        std::string_view(format), type::OMNI_VARCHAR, context.GetResultRowSize(), context.GetPool()));
    vec::BaseVector* result = nullptr;
    const auto resultType = outputType == type::OMNI_TIMESTAMP
        ? type::TimestampType()
        : type::VarcharType();
    function->Apply(arguments, resultType, result, &context);
    if (result == nullptr) {
        throw std::runtime_error("Text time conversion returned a null vector.");
    }
    return std::unique_ptr<vec::BaseVector>(result);
}

std::unique_ptr<vec::BaseVector> TextValueConverter::DecodeTimestampFormats(
    std::unique_ptr<vec::BaseVector> strings,
    const std::vector<std::string>& formats,
    bool tryDefaultFormat) const
{
    if (formats.size() == 1 && !tryDefaultFormat) {
        return ApplyFormatFunction("get_timestamp", std::move(strings),
            type::OMNI_VARCHAR, type::OMNI_TIMESTAMP, formats.front());
    }
    const auto size = strings->GetSize();
    std::unique_ptr<vec::BaseVector> output(
        vec::VectorHelper::CreateFlatVector(strings->GetPool(), type::OMNI_TIMESTAMP, size));
    auto* timestamps = static_cast<vec::Vector<int64_t>*>(output.get());
    for (int32_t row = 0; row < size; ++row) {
        output->SetNull(row);
    }
    std::vector<int> positions(static_cast<size_t>(size));
    for (int32_t row = 0; row < size; ++row) {
        positions[static_cast<size_t>(row)] = row;
    }
    const auto fillMissing = [&](vec::BaseVector* candidate) {
        for (int32_t row = 0; row < size; ++row) {
            if (output->IsNull(row) && !candidate->IsNull(row)) {
                timestamps->SetValue(row,
                    vec::VectorHelper::GetValueFromVector<int64_t>(candidate, row));
                output->SetNotNull(row);
            }
        }
    };
    for (const auto& format : formats) {
        std::unique_ptr<vec::BaseVector> copied(vec::VectorHelper::CopyPositionsVector(
            strings.get(), positions.data(), 0, size));
        auto candidate = ApplyFormatFunction("get_timestamp", std::move(copied),
            type::OMNI_VARCHAR, type::OMNI_TIMESTAMP, format);
        fillMissing(candidate.get());
    }
    if (tryDefaultFormat) {
        // Hive tries its standard timestamp parser after the configured patterns.
        auto candidate = DecodeColumn(std::move(strings), type::TimestampType());
        fillMissing(candidate.get());
    }
    return output;
}

} // namespace omniruntime::reader::text
