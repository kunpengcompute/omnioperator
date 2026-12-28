/*
* Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: String Function Registry
 */
#ifndef JSON_UTIL_H
#define JSON_UTIL_H

#include <charconv>
#include <iostream>
#include <string>
#include <optional>
#include "codegen/context_helper.h"
#include "rapidjson/document.h"
#include "rapidjson/reader.h"
#include "rapidjson/stringbuffer.h"
#include "rapidjson/writer.h"
#include "util/relaxed_json.h"

namespace omniruntime::codegen::function {

const char ROOT = '$';
const char DOT = '.';
const char QUOTE = '\'';
const char UNDER_SCORE = '_';
const char OPEN_BRACKET = '[';
const char CLOSE_BRACKET = ']';

class JsonPathTokenizer {
public:
    JsonPathTokenizer() : index_(0) {}

    bool reset(const std::string_view & path)
    {
        path_ = path;
        index_ = 0;
        if (path.empty() || path_[0] != ROOT) return false;
        index_ = 1;
        return true;
    }

    bool hasNext() const
    {
        return index_ < path_.size();
    }

    std::optional<std::string> nextObjectKey()
    {
        if (match(DOT)) {
            return matchDotKey();
        }
        if (match(OPEN_BRACKET)) {
            return matchQuotedSubscriptKey();
        }
        return std::nullopt;
    }

    std::optional<rapidjson::SizeType> nextArrayIndex()
    {
        if (!match(OPEN_BRACKET)) return std::nullopt;
        rapidjson::SizeType index = 0;
        const auto *end = path_.data() + path_.size();
        const auto parsed = std::from_chars(path_.data() + index_, end, index);
        if (parsed.ec != std::errc() || parsed.ptr == end || *parsed.ptr != CLOSE_BRACKET) {
            return std::nullopt;
        }
        index_ = static_cast<int32_t>(parsed.ptr - path_.data()) + 1;
        return index;
    }
private:
    std::string_view path_;
    int32_t index_;

    bool match(char c)
    {
        if (index_ < path_.size() && path_[index_] == c) {
            index_++;
            return true;
        }
        return false;
    }

    std::optional<std::string> matchDotKey()
    {
        size_t start = index_;
        while (index_ < path_.size() && (std::isalnum(path_[index_]) || path_[index_] == UNDER_SCORE)) {
            index_++;
        }
        if (start == index_) return std::nullopt;
        return std::string(path_.substr(start, index_ - start));
    }

    std::optional<std::string> matchQuotedSubscriptKey()
    {
        if (!match(QUOTE)) return std::nullopt;    // match the first QUOTE after OPEN_BRACKET
        size_t start = index_;
        while (index_ < path_.size() &&  path_[index_] != QUOTE) {
            index_++;
        }
        if (!match(QUOTE)) return std::nullopt;    // match the second QUOTE after json path
        if (!match(CLOSE_BRACKET)) return std::nullopt;
        return std::string(path_.substr(start, index_ - start - 2));    // remove two QUOTE characters
    }
};

inline std::optional<std::string> traverse_and_extract(const std::string_view json_sv, JsonPathTokenizer& tok)
{
    rapidjson::Document doc;
    doc.Parse<rapidjson::kParseNoFlags>(json_sv.data(), json_sv.size());
    if (doc.HasParseError() && !json::RetryRelaxedJson(json_sv, [&](std::string_view text) {
            return !doc.Parse(text.data(), text.size()).HasParseError();
        })) {
        return std::nullopt;
    }

    rapidjson::Value* current = &doc;
    while (tok.hasNext()) {
        if (current->IsObject()) {
            auto key = tok.nextObjectKey();
            if (!key || key->empty()) return std::nullopt;
            const auto member = current->FindMember(key->c_str());
            if (member == current->MemberEnd()) return std::nullopt;
            current = &member->value;
        } else if (current->IsArray()) {
            const auto index = tok.nextArrayIndex();
            if (!index || *index >= current->Size()) return std::nullopt;
            current = &(*current)[*index];
        } else {
            return std::nullopt;
        }
    }
    if (current->IsNull()) {
        return std::nullopt;
    } else if (current->IsString()) {
        return std::string(current->GetString(), current->GetStringLength());
    } else {
        rapidjson::StringBuffer buffer;
        rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
        current->Accept(writer);
        return std::string(buffer.GetString(), buffer.GetSize());
    }
}
}
#endif
