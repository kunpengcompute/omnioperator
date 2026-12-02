/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink SQL JSON_VALUE and JSON_QUERY vector evaluation.
 */

#include "FlinkJson.h"

#include <charconv>
#include <cctype>
#include <array>
#include <memory>
#include <optional>
#include <unordered_map>
#include <rapidjson/stringbuffer.h>
#include <rapidjson/writer.h>

#include "util/JsonSqlScalar.h"
#include "util/omni_exception.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {
using namespace omniruntime::vec;

namespace {
enum class PathStatus { FOUND, EMPTY, ERROR };
enum class ValueBehavior { NULL_RESULT, ERROR, DEFAULT_VALUE };
enum class QueryBehavior { NULL_RESULT, EMPTY_ARRAY, EMPTY_OBJECT, ERROR };
enum class QueryWrapper { WITHOUT, CONDITIONAL, UNCONDITIONAL };

struct PathStep {
    std::string_view key;
    std::optional<rapidjson::SizeType> index;
};

struct PathResult {
    PathStatus status;
    const rapidjson::Value *value = nullptr;
    bool lax = false;
};

// Preserve large integer tokens through RapidJSON's DOM without rounding them to double.
// 0xff is not a valid byte in a UTF-8 string and cannot be produced by a JSON escape.
constexpr char BIG_INTEGER_TAG = static_cast<char>(0xff);

bool IsDigit(char ch)
{
    return ch >= '0' && ch <= '9';
}

std::string PreserveBigIntegers(std::string_view input)
{
    std::string rewritten;
    size_t copied = 0;
    for (size_t pos = 0; pos < input.size();) {
        if (input[pos] == '"') {
            for (++pos; pos < input.size();) {
                char ch = input[pos++];
                if (ch == '"' || (ch == '\\' && pos == input.size())) {
                    break;
                }
                if (ch == '\\') {
                    ++pos;
                }
            }
        } else if (input[pos] == '-' || IsDigit(input[pos])) {
            const size_t start = pos++;
            const size_t digits = start + (input[start] == '-' ? 1 : 0);
            while (pos < input.size() && IsDigit(input[pos])) {
                ++pos;
            }
            const bool fractionOrExponent = pos < input.size() && (input[pos] == '.' ||
                input[pos] == 'e' || input[pos] == 'E');
            if (fractionOrExponent) {
                while (pos < input.size() && (IsDigit(input[pos]) ||
                    std::string_view(".eE+-").find(input[pos]) != std::string_view::npos)) {
                    ++pos;
                }
            } else if (pos - digits > 18 && input[digits] != '0' &&
                (pos == input.size() || std::string_view(" \t\r\n,]}").find(input[pos]) != std::string_view::npos)) {
                rewritten.append(input.substr(copied, start - copied));
                rewritten.push_back('"');
                rewritten.push_back(BIG_INTEGER_TAG);
                rewritten.append(input.substr(start, pos - start));
                rewritten.push_back('"');
                copied = pos;
            }
        } else {
            ++pos;
        }
    }
    if (copied != 0) {
        rewritten.append(input.substr(copied));
    }
    return rewritten;
}

std::string_view BigIntegerToken(const rapidjson::Value &value)
{
    if (value.IsString() && value.GetStringLength() > 0 && value.GetString()[0] == BIG_INTEGER_TAG) {
        return {value.GetString() + 1, value.GetStringLength() - 1};
    }
    return {};
}

std::string_view TrimPath(std::string_view path)
{
    const auto start = path.find_first_not_of(" \t\n\r\f\v");
    if (start == std::string_view::npos) {
        return {};
    }
    return path.substr(start, path.find_last_not_of(" \t\n\r\f\v") - start + 1);
}

bool EqualsIgnoreCase(std::string_view actual, std::string_view expected)
{
    if (actual.size() != expected.size()) {
        return false;
    }
    for (size_t i = 0; i < actual.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(actual[i])) != expected[i]) {
            return false;
        }
    }
    return true;
}

// The planner sends definite paths: root, member access and numeric array subscripts.
bool ReadStep(std::string_view &path, PathStep &step)
{
    if (path.front() == '.') {
        path.remove_prefix(1);
        if (path.empty()) {
            return false;
        }
        if (path.front() != '[') {
            const auto end = path.find_first_of(".[");
            step.key = path.substr(0, end);
            path.remove_prefix(step.key.size());
            return !step.key.empty();
        }
    }
    if (path.front() != '[') {
        return false;
    }
    path.remove_prefix(1);
    if (path.empty()) {
        return false;
    }
    if (path.front() == '\'' || path.front() == '"') {
        const auto end = path.find(path.front(), 1);
        if (end == std::string_view::npos || end + 1 >= path.size() || path[end + 1] != ']') {
            return false;
        }
        step.key = path.substr(1, end - 1);
        path.remove_prefix(end + 2);
        return true;
    }
    const auto end = path.find(']');
    if (end == std::string_view::npos || end == 0) {
        return false;
    }
    rapidjson::SizeType index;
    const auto parsed = std::from_chars(path.data(), path.data() + end, index);
    if (parsed.ec != std::errc() || parsed.ptr != path.data() + end) {
        return false;
    }
    step.index = index;
    path.remove_prefix(end + 1);
    return true;
}

PathResult ResolvePath(rapidjson::Document &document, std::string_view input, std::string_view path)
{
    path = TrimPath(path);
    const auto modeEnd = path.find_first_of(" \t\n\r\f\v");
    const auto mode = path.substr(0, modeEnd);
    const bool lax = EqualsIgnoreCase(mode, "lax");
    if (lax || EqualsIgnoreCase(mode, "strict")) {
        path = modeEnd == std::string_view::npos ? std::string_view{} : TrimPath(path.substr(modeEnd));
    }
    const auto missing = lax ? PathStatus::EMPTY : PathStatus::ERROR;
    if (path.empty() || path.front() != '$') {
        return {PathStatus::ERROR};
    }
    if (input.find(BIG_INTEGER_TAG) != std::string_view::npos) {
        return {missing};
    }
    const auto rewritten = PreserveBigIntegers(input);
    if (!rewritten.empty()) {
        input = rewritten;
    }
    document.Parse<rapidjson::kParseFullPrecisionFlag | rapidjson::kParseStopWhenDoneFlag>(input.data(), input.size());
    if (document.HasParseError()) {
        return {missing};
    }
    // Jayway cannot create a document context from the Java null at the root.
    if (document.IsNull()) {
        return {PathStatus::ERROR};
    }
    path.remove_prefix(1);
    const rapidjson::Value *current = &document;
    while (!path.empty()) {
        PathStep step;
        if (!ReadStep(path, step)) {
            return {PathStatus::ERROR};
        }
        if (step.index.has_value()) {
            if (!current->IsArray() || *step.index >= current->Size()) {
                return {missing};
            }
            current = &(*current)[*step.index];
        } else {
            if (!current->IsObject()) {
                return {missing};
            }
            const rapidjson::Value *match = nullptr;
            for (auto it = current->MemberBegin(); it != current->MemberEnd(); ++it) {
                if (std::string_view(it->name.GetString(), it->name.GetStringLength()) == step.key) {
                    match = &it->value; // Jackson keeps the last value for duplicate members.
                }
            }
            if (match == nullptr) {
                return {missing};
            }
            current = match;
        }
    }
    return {current->IsNull() ? missing : PathStatus::FOUND, current, lax};
}

bool ValueResult(std::string &result, ValueBehavior behavior, const std::string_view *defaultValue, bool empty)
{
    switch (behavior) {
        case ValueBehavior::NULL_RESULT:
            return false;
        case ValueBehavior::DEFAULT_VALUE:
            if (defaultValue == nullptr) {
                return false;
            }
            result.assign(*defaultValue);
            return true;
        case ValueBehavior::ERROR:
            OMNI_THROW("JSON_VALUE", empty ? "Empty result" : "JSON evaluation failed");
    }
    OMNI_THROW("JSON_VALUE", "Unknown behavior");
}

bool IsNullAt(BaseVector *vector, int32_t row)
{
    return vector->IsNull(vector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row);
}

bool QueryResult(std::string &result, QueryBehavior behavior, bool empty)
{
    switch (behavior) {
        case QueryBehavior::NULL_RESULT:
            return false;
        case QueryBehavior::EMPTY_ARRAY:
            result = "[]";
            return true;
        case QueryBehavior::EMPTY_OBJECT:
            result = "{}";
            return true;
        case QueryBehavior::ERROR:
            OMNI_THROW("JSON_QUERY", empty ? "Empty result" : "JSON evaluation failed");
    }
    OMNI_THROW("JSON_QUERY", "Unknown behavior");
}

using JsonWriter = rapidjson::Writer<rapidjson::StringBuffer>;

void WriteQueryValue(JsonWriter &writer, const rapidjson::Value &value)
{
    const auto integer = BigIntegerToken(value);
    if (!integer.empty()) {
        writer.RawValue(integer.data(), integer.size(), rapidjson::kNumberType);
    } else if (value.IsObject()) {
        // Jackson keeps the first insertion position and the last value of each member.
        std::unordered_map<std::string_view, const rapidjson::Value *> members;
        for (const auto &member : value.GetObject()) {
            members[std::string_view(member.name.GetString(), member.name.GetStringLength())] = &member.value;
        }
        writer.StartObject();
        for (const auto &member : value.GetObject()) {
            std::string_view key(member.name.GetString(), member.name.GetStringLength());
            auto found = members.find(key);
            if (found != members.end()) {
                writer.Key(key.data(), member.name.GetStringLength());
                WriteQueryValue(writer, *found->second);
                members.erase(found);
            }
        }
        writer.EndObject();
    } else if (value.IsArray()) {
        writer.StartArray();
        for (const auto &child : value.GetArray()) {
            WriteQueryValue(writer, child);
        }
        writer.EndArray();
    } else if (value.IsDouble()) {
        std::string number;
        util::FormatJsonScalar(value, number);
        writer.RawValue(number.data(), number.size(), rapidjson::kNumberType);
    } else {
        value.Accept(writer);
    }
}
} // namespace

void JsonValueFunction::Apply(std::stack<BaseVector *> &args, const type::DataTypePtr &,
    BaseVector *&result, op::ExecutionContext *context) const
{
    auto release = [](BaseVector *vector) {
        if (vector != nullptr && !vector->GetIsField()) {
            delete vector;
        }
    };
    std::array<std::unique_ptr<BaseVector, decltype(release)>, 6> inputs = {
        { {nullptr, release}, {nullptr, release}, {nullptr, release}, {nullptr, release}, {nullptr, release},
          {nullptr, release} }
    };
    for (auto input = inputs.rbegin(); input != inputs.rend(); ++input) {
        input->reset(args.top());
        args.pop();
    }

    const int32_t size = context->GetResultRowSize();
    auto output = std::make_unique<Vector<LargeStringContainer<std::string_view>>>(size);
    for (int32_t row = 0; row < size; ++row) {
        if (IsNullAt(inputs[0].get(), row) || IsNullAt(inputs[1].get(), row)) {
            output->SetNull(row);
            continue;
        }
        const auto document = VectorHelper::GetStringValueFromVector(inputs[0].get(), row);
        const auto path = VectorHelper::GetStringValueFromVector(inputs[1].get(), row);
        rapidjson::Document parsed;
        const auto found = ResolvePath(parsed, document, path);
        std::string value;
        if (found.status == PathStatus::FOUND && !BigIntegerToken(*found.value).empty()) {
            value.assign(BigIntegerToken(*found.value));
        } else if (found.status != PathStatus::FOUND || !util::FormatJsonScalar(*found.value, value)) {
            const bool empty = found.status == PathStatus::EMPTY || found.lax;
            int32_t behavior = 0;
            VectorHelper::GetValueFromVector(inputs[empty ? 2 : 4].get(), row, behavior);
            auto *defaultInput = inputs[empty ? 3 : 5].get();
            std::string_view defaultValue;
            const bool hasDefault = !IsNullAt(defaultInput, row);
            if (hasDefault) {
                defaultValue = VectorHelper::GetStringValueFromVector(defaultInput, row);
            }
            if (!ValueResult(value, static_cast<ValueBehavior>(behavior), hasDefault ? &defaultValue : nullptr, empty)) {
                output->SetNull(row);
                continue;
            }
        }
        output->SetValue(row, std::string_view(value));
    }
    result = output.release();
}

bool JsonQueryStringFunction::call(std::string &result, std::string_view document, std::string_view path,
    int32_t wrapper, int32_t onEmpty, int32_t onError)
{
    rapidjson::Document parsed;
    const auto found = ResolvePath(parsed, document, path);
    if (found.status != PathStatus::FOUND) {
        const bool empty = found.status == PathStatus::EMPTY;
        return QueryResult(result, static_cast<QueryBehavior>(empty ? onEmpty : onError), empty);
    }
    const auto mode = static_cast<QueryWrapper>(wrapper);
    const bool wrap = mode == QueryWrapper::UNCONDITIONAL ||
        (mode == QueryWrapper::CONDITIONAL && !found.value->IsArray());
    if (!wrap && !found.value->IsArray() && !found.value->IsObject()) {
        const bool empty = found.lax;
        return QueryResult(result, static_cast<QueryBehavior>(empty ? onEmpty : onError), empty);
    }

    rapidjson::StringBuffer buffer;
    JsonWriter writer(buffer);
    if (wrap) {
        writer.StartArray();
    }
    WriteQueryValue(writer, *found.value);
    if (wrap) {
        writer.EndArray();
    }
    result.assign(buffer.GetString(), buffer.GetSize());
    return true;
}

} // namespace omniruntime::vectorization
