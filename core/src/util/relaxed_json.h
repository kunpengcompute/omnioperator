/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark-compatible JSON input for get_json_object
 */
#pragma once

#include <algorithm>
#include <string>
#include <string_view>

namespace omniruntime::json {
inline void AppendUnicodeEscape(std::string &out, unsigned code)
{
    constexpr char hex[] = "0123456789ABCDEF";
    out += "\\u";
    for (int shift = 12; shift >= 0; shift -= 4) {
        out.push_back(hex[(code >> shift) & 15]);
    }
}

// Only retry non-standard input accepted by Spark's Jackson parser. Preserve
// escaped quotes and leave control characters outside strings to the parser.
inline std::string NormalizeRelaxedJson(std::string_view input)
{
    std::string out;
    out.reserve(input.size());
    char quote = 0;
    for (size_t i = 0; i < input.size(); ++i) {
        char c = input[i];
        if (quote && c == '\\' && i + 1 < input.size()) {
            if (input[i + 1] != '\'') {
                out.push_back(c);
            }
            out.push_back(input[++i]);
        } else if (!quote && (c == '\'' || c == '"')) {
            quote = c;
            out.push_back('"');
        } else if (quote && c == quote) {
            quote = 0;
            out.push_back('"');
        } else if (quote && static_cast<unsigned char>(c) < 0x20) {
            AppendUnicodeEscape(out, c);
        } else {
            if (quote == '\'' && c == '"') {
                out.push_back('\\');
            }
            out.push_back(c);
        }
    }
    return out;
}

// Keep the second parse and all quote scanning off the valid JSON path.
// The callback must consume the normalized text before it returns.
template <typename Parse>
[[gnu::cold]] bool RetryRelaxedJson(std::string_view input, Parse parse)
{
    if (std::none_of(input.begin(), input.end(), [](unsigned char c) {
            return c == '\'' || c < 0x20;
        })) {
        return false;
    }
    return parse(NormalizeRelaxedJson(input));
}
} // namespace omniruntime::json
