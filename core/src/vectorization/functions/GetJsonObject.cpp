/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: get_json_object function implementation
 */

 #include "GetJsonObject.h"
 #include "vector/vector.h"
 #include "util/debug.h"
 #include "rapidjson/document.h"
 #include "rapidjson/stringbuffer.h"
 #include "rapidjson/writer.h"
#include "codegen/functions/dtoa.h"
#include "util/relaxed_json.h"
#include <charconv>
#include <cstring>
 
 namespace omniruntime::vectorization {
 using namespace omniruntime::type;
 using namespace omniruntime::vec;
 using namespace omniruntime::op;
 
 void GetJsonObjectFunction::Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType,
     BaseVector *&result, ExecutionContext *context) const
 {
     if (args.size() < 2) {
         OMNI_THROW("GetJsonObjectFunction Error:", "Requires at least 2 arguments: json string and path");
     }
 
     // Pop arguments in reverse order (stack is LIFO)
     auto *pathArg = args.top();
     args.pop();
     auto *jsonArg = args.top();
     args.pop();
 
     int32_t rowSize = context->GetResultRowSize();
     result = VectorHelper::CreateFlatVector(OMNI_VARCHAR, rowSize);
     if (!result) {
         OMNI_THROW("GetJsonObjectFunction Error:", "Failed to create result vector");
     }
 
     auto *resultVec = dynamic_cast<Vector<LargeStringContainer<std::string_view>> *>(result);
     if (!resultVec) {
         OMNI_THROW("GetJsonObjectFunction Error:", "Result vector is not a string vector");
     }
 
    bool isConstPath = pathArg->GetEncoding() == OMNI_ENCODING_CONST;
    std::string normalizedConstPath;
    bool isConstPathInvalid = false;
    if (isConstPath && rowSize > 0 && !pathArg->IsNull(0)) {
        normalizedConstPath = NormalizeJsonPath(GetStringValue(pathArg, 0));
        isConstPathInvalid = normalizedConstPath == "-1";
    }

     // Process each row
     for (int32_t row = 0; row < rowSize; ++row) {
         // Check if either argument is null
         if (jsonArg->IsNull(row) || pathArg->IsNull(row)) {
             resultVec->SetNull(row);
             continue;
         }
 
         std::string_view jsonStr = GetStringValue(jsonArg, row);
        if (isConstPath) {
            if (isConstPathInvalid) {
                resultVec->SetNull(row);
                continue;
            }
            ProcessJsonPathWithNormalizedPath(jsonStr, normalizedConstPath, resultVec, row);
        } else {
            std::string_view pathStr = GetStringValue(pathArg, row);
            ProcessJsonPath(jsonStr, pathStr, resultVec, row);
        }
     }
 
     delete jsonArg;
     delete pathArg;
 }
 
 void GetJsonObjectFunction::ProcessJsonPath(const std::string_view &jsonStr, const std::string_view &pathStr,
     Vector<LargeStringContainer<std::string_view>> *resultVec, int32_t row) const
 {
     // Validate and normalize the JSON path
     std::string normalizedPath = NormalizeJsonPath(pathStr);
     if (normalizedPath == "-1") {
         resultVec->SetNull(row);
         return;
     }
    ProcessJsonPathWithNormalizedPath(jsonStr, normalizedPath, resultVec, row);
}
 
namespace {
using Pool = rapidjson::MemoryPoolAllocator<>;
using Document = rapidjson::GenericDocument<rapidjson::UTF8<>, Pool, Pool>;

// Keep byte offsets for number tokens instead of rounding large integers to double.
// The input remains alive until the result has been copied into the output vector.
class JsonPathDocument : public Document {
public:
    explicit JsonPathDocument(Pool &pool) : Document(&pool, 256, &pool) {}

    bool ParseInput(std::string_view text)
    {
        // An in-situ reader avoids copying each string and numeric token through
        // the SAX stack. Use private scratch memory, never mutate the input vector.
        char *copy = static_cast<char *>(GetAllocator().Malloc(text.size() + 1));
        std::memcpy(copy, text.data(), text.size());
        copy[text.size()] = '\0';
        text_ = {copy, text.size()};
        rapidjson::InsituStringStream stream(copy);
        rapidjson::GenericReader<rapidjson::UTF8<>, rapidjson::UTF8<>, Pool> reader(&GetAllocator());
        auto parse = [&](Document &) {
            return reader.Parse<rapidjson::kParseNumbersAsStringsFlag | rapidjson::kParseInsituFlag>(stream, *this);
        };
        Populate(parse);
        return !reader.HasParseError();
    }

    bool RawNumber(const char *token, rapidjson::SizeType, bool)
    {
        return Int(static_cast<int>(token - text_.data()));
    }

    bool Extract(const rapidjson::Value &value, std::string_view path, bool quoted,
        std::string &out, unsigned depth = 0) const
    {
        if (depth > 128) {
            return false;
        }
        const auto *node = &value;
        while (!path.empty()) {
            const bool bracket = path.front() == '[';
            if (!bracket && path.front() != '.') {
                return false;
            }
            path.remove_prefix(1);
            size_t end = 0;
            if (bracket) {
                end = path.find(']');
            } else {
                while (end < path.size() && path[end] != '.' && path[end] != '[') {
                    ++end;
                }
            }
            if (bracket && end == path.npos) {
                return false;
            }
            auto key = path.substr(0, end);
            path.remove_prefix(key.size() + (bracket ? 1 : 0));
            if (bracket && node->IsArray()) {
                if (key == "*") {
                    return Wildcard(*node, path, out, depth);
                }
                unsigned index = 0;
                auto parsed = std::from_chars(key.data(), key.data() + key.size(), index);
                if (parsed.ec != std::errc() || parsed.ptr != key.data() + key.size() || index >= node->Size()) {
                    return false;
                }
                node = &(*node)[index];
            } else if (node->IsObject()) {
                rapidjson::Value name(rapidjson::StringRef(key.data(), key.size()));
                auto member = node->FindMember(name);
                if (member == node->MemberEnd() || member->value.IsNull()) {
                    return false;
                }
                node = &member->value;
            } else {
                return false;
            }
        }
        if (!quoted && node->IsString()) {
            out.append(node->GetString(), node->GetStringLength());
            return true;
        }
        if (node->IsInt()) {
            return AppendNumber(text_, node->GetInt(), out);
        }
        rapidjson::StringBuffer buffer;
        NumberWriter writer(buffer, text_);
        if (!node->Accept(writer)) {
            return false;
        }
        out.append(buffer.GetString(), buffer.GetSize());
        return true;
    }

private:
    static bool AppendNumber(std::string_view json, int offset, std::string &out)
    {
        auto token = json.substr(offset);
        size_t end = token.front() == '-' ? 1 : 0;
        while (end < token.size() && token[end] >= '0' && token[end] <= '9') ++end;
        if (end == token.size() || (token[end] != '.' && token[end] != 'e' && token[end] != 'E')) {
            token = token.substr(0, end);
            out.append(token == "-0" ? "0" : token);
            return true;
        }
        // The parser has already validated this token. Stop at its first delimiter.
        while (end < token.size()) {
            char c = token[end];
            if ((c < '0' || c > '9') && c != '.' && c != 'e' && c != 'E' && c != '+' && c != '-') {
                break;
            }
            ++end;
        }
        token = token.substr(0, end);
        rapidjson::Document number;
        number.Parse<rapidjson::kParseFullPrecisionFlag>(token.data(), token.size());
        if (number.HasParseError() || !number.IsNumber()) {
            return false;
        }
        double value = number.GetDouble();
        char buffer[32];
        out.append(buffer, codegen::function::DoubleToString::DoubleToStringConverter(value, buffer));
        return true;
    }

    class NumberWriter : public rapidjson::Writer<rapidjson::StringBuffer> {
    public:
        NumberWriter(rapidjson::StringBuffer &buffer, std::string_view json)
            : rapidjson::Writer<rapidjson::StringBuffer>(buffer), json_(json) {}

        bool Int(int offset)
        {
            std::string number;
            return AppendNumber(json_, offset, number) &&
                RawValue(number.data(), number.size(), rapidjson::kNumberType);
        }

    private:
        std::string_view json_;
    };

    bool Wildcard(const rapidjson::Value &array, std::string_view tail, std::string &out, unsigned depth) const
    {
        const auto start = out.size();
        size_t count = 0;
        for (const auto &item : array.GetArray()) {
            const auto previous = out.size();
            if (count != 0) {
                out.push_back(',');
            }
            if (Extract(item, tail, true, out, depth + 1)) {
                ++count;
            } else {
                out.resize(previous);
            }
        }
        if (count == 0) {
            return false;
        }
        // Spark unwraps a single wildcard match, retaining JSON string quotes.
        if (count > 1) {
            out.insert(start, 1, '[');
            out.push_back(']');
        }
        return true;
    }

    std::string_view text_;
};
}

void GetJsonObjectFunction::ProcessJsonPathWithNormalizedPath(const std::string_view &jsonStr,
    const std::string_view &normalizedPath, Vector<LargeStringContainer<std::string_view>> *resultVec, int32_t row) const
{
    if (normalizedPath.empty()) {
        ProcessRoot(jsonStr, resultVec, row);
        return;
    }
    // Share local scratch space between the SAX reader and the DOM for short rows.
    alignas(8) char storage[2048];
    Pool pool(storage, sizeof(storage));
    JsonPathDocument doc(pool);
    if (!doc.ParseInput(jsonStr) &&
        !json::RetryRelaxedJson(jsonStr, [&](std::string_view text) { return doc.ParseInput(text); })) {
        resultVec->SetNull(row);
        return;
    }
    std::string output;
    if (!doc.Extract(doc, normalizedPath, false, output)) {
        resultVec->SetNull(row);
        return;
    }
    resultVec->SetValue(row, std::string_view(output));
    resultVec->SetNotNull(row);
}

 std::string GetJsonObjectFunction::NormalizeJsonPath(std::string_view pathStr) const
 {
     // Check if path starts with '$'
     if (pathStr.empty() || pathStr[0] != '$') {
         return "-1";
     }
 
     // Dot paths can be read directly from the input vector.
     std::string unquoted;
     std::string_view path = pathStr;
     if (pathStr.find('[') != pathStr.npos) {
         unquoted = RemoveSingleQuotes(std::string(pathStr));
         if (unquoted == "-1") {
             return "-1";
         }
         path = unquoted;
     }
 
     std::string result;
     result.reserve(path.length());
 
     // State machine for parsing
     enum class State {
         kAfterDollar,
         kAfterDot,
         kInToken,
         kInBracket
     };
 
     State state = State::kAfterDollar;
 
     for (size_t i = 1; i < path.length(); ++i) {
         char c = path[i];
 
         if (c == ' ') {
             // Spaces inside dot-tokens and bracket keys are significant key characters
             // (e.g. $.misc['with space'] -> key "with space"). Only spaces outside of
             // keys (after '$', after '.') are insignificant and dropped.
             if (state == State::kInToken || state == State::kInBracket) {
                 result.push_back(c);
             }
             continue;
         }
 
         switch (state) {
             case State::kAfterDollar:
                 if (c == '.') {
                     state = State::kAfterDot;
                     result.push_back(c);
                 } else if (c == '[') {
                     state = State::kInBracket;
                     result.push_back(c);
                 } else {
                     // Invalid: must have . or [ after $
                     return "-1";
                 }
                 break;
 
             case State::kAfterDot:
                 if (c == '.') {
                     // Consecutive dots are invalid
                     return "-1";
                 }
                 result.push_back(c);
                 state = State::kInToken;
                 break;
 
             case State::kInToken:
                 if (c == '.') {
                     result.push_back(c);
                     state = State::kAfterDot;
                 } else if (c == '[') {
                     result.push_back(c);
                     state = State::kInBracket;
                 } else {
                     result.push_back(c);
                 }
                 break;
 
             case State::kInBracket:
                 if (c == ']') {
                     result.push_back(c);
                     state = State::kInToken;
                 } else {
                     result.push_back(c);
                 }
                 break;
         }
     }
 
     // Trailing dot is invalid
     if (state == State::kAfterDot) {
         return "-1";
     }
 
     // If result is empty (just "$"), return empty string
     return result;
 }
 
 // Remove single quotes from bracket notation like $['a']['b'] -> $[a][b]
 std::string GetJsonObjectFunction::RemoveSingleQuotes(const std::string &path) const
 {
     std::string result;
     result.reserve(path.size());
 
     for (size_t i = 0; i < path.size(); ++i) {
         // Skip single quotes inside brackets
         if (path[i] == '[' && i + 1 < path.size()) {
             size_t bracketEnd = path.find(']', i);
             if (bracketEnd == std::string::npos) {
                 return "-1";  // Missing closing bracket
             }
 
             // Copy the opening bracket
             result.push_back('[');
             i++;
 
             // Skip opening quote if present
             if (i < path.size() && path[i] == 0x27) {  // Single quote character
                 i++;
             }
 
             // Copy content until closing quote or bracket
             while (i < bracketEnd) {
                 if (path[i] == 0x27) {  // Skip closing quote
                     i++;
                     break;
                 }
                 result.push_back(path[i]);
                 i++;
             }
 
             // Copy closing bracket
             if (i <= bracketEnd) {
                 result.push_back(']');
                 i = bracketEnd;
             }
         } else {
             result.push_back(path[i]);
         }
     }
 
     return result;
 }
 
 std::string_view GetJsonObjectFunction::GetStringValue(BaseVector *vector, int32_t row) const
 {
     switch (vector->GetEncoding()) {
         case OMNI_FLAT: {
             auto *stringVector = static_cast<Vector<LargeStringContainer<std::string_view>> *>(vector);
             return stringVector->GetValue(row);
         }
         case OMNI_DICTIONARY: {
             auto *dictVector =
                 static_cast<Vector<DictionaryContainer<std::string_view, LargeStringContainer>> *>(vector);
             return dictVector->GetValue(row);
         }
         case OMNI_ENCODING_CONST: {
             auto *constVector = static_cast<ConstVector<std::string_view> *>(vector);
             return constVector->GetConstValue();
         }
         default:
             OMNI_THROW("GetJsonObjectFunction Error:", "Unsupported encoding type");
     }
 }
 }
