/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Shared UTF-8 case conversion for vectorized and generated expressions.
 */
#pragma once
#include <algorithm>
#include "util/compiler_util.h"
#include <string>
#include <string_view>
#include "UnicodeUpper.h"
#include "LowerCase.h"

namespace omniruntime::vectorization {
/// upper function
/// upper(string) -> string
/// Converts the input string to uppercase. ASCII fast path; UTF-8 mirrors Spark/Velox upper,
/// including Greek sigma/final-sigma to Σ and Latin dotted specials.
/// Empty string returns empty string. NULL input yields NULL output.
template <typename T>
struct UpperFunction {
    ALWAYS_INLINE bool call(std::string& result, const std::string_view& input)
    {
        if (IsAsciiString(input)) {
            result.resize(input.size());
            for (size_t i = 0; i < input.size(); ++i) {
                unsigned char c = static_cast<unsigned char>(input[i]);
                result[i] = (c >= 'a' && c <= 'z') ? static_cast<char>(c - 32) : input[i];
            }
            return true;
        }

        return ConvertUnicode(result, input);
    }

    static NO_INLINE bool ConvertUnicode(std::string &result, std::string_view input)
    {
        result.clear();
        result.reserve(input.size() * 2);
        size_t pos = 0;
        while (pos < input.size()) {
            int byteLen = 0;
            int32_t codePoint = Utf8FirstCodepoint(input.data() + pos, input.size() - pos, byteLen);
            if (codePoint < 0 || byteLen <= 0) {
                result.append(input.data() + pos, input.size() - pos);
                return true;
            }

            if (codePoint < 128) {
                result.push_back(static_cast<char>(codePoint >= 'a' && codePoint <= 'z' ? codePoint - 32 : codePoint));
            } else if (const char *expanded = unicode::UpperExpansion(codePoint)) {
                result.append(expanded);
            } else {
                AppendUtf8Codepoint(result, unicode::Map(codePoint, unicode::Upper, codePoint));
            }
            pos += static_cast<size_t>(byteLen);
        }
        return true;
    }

    ALWAYS_INLINE bool callNullable(std::string& result, const std::string_view* input)
    {
        if (input == nullptr) {
            return false;
        }
        return call(result, *input);
    }
};

} // namespace omniruntime::vectorization
