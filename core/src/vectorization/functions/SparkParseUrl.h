/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Spark parse_url scalar function
 */

#pragma once

#include <string>
#include <string_view>

#include "util/compiler_util.h"

namespace omniruntime::vectorization {

namespace spark_parse_url {
bool Extract(std::string &result, std::string_view url, std::string_view part, std::string_view extraScopeChars);
bool ExtractQueryValue(std::string &result, std::string_view url, std::string_view key, std::string_view extraScopeChars);
} // namespace spark_parse_url

template <typename T>
struct SparkParseUrlFunction {
    ALWAYS_INLINE bool call(std::string &result, const std::string_view &url, const std::string_view &part,
        const std::string_view &extraScopeChars)
    {
        return spark_parse_url::Extract(result, url, part, extraScopeChars);
    }

    ALWAYS_INLINE bool call(std::string &result, const std::string_view &url, const std::string_view &part,
        const std::string_view &key, const std::string_view &extraScopeChars)
    {
        return part == "QUERY" && spark_parse_url::ExtractQueryValue(result, url, key, extraScopeChars);
    }
};

} // namespace omniruntime::vectorization
