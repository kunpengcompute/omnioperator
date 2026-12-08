/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Default Flink SQL timestamp parsing and legacy calendar conversion.
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace omniruntime::vectorization::datetime {

std::optional<int64_t> ParseFlinkTimestamp(std::string_view input);
std::optional<int64_t> ParseFlinkTimestamp(std::string_view input, std::string_view pattern);
std::optional<int64_t> ParseFlinkLegacyTimestamp(std::string_view input, std::string_view zone);
std::optional<int64_t> ParseFlinkLegacyTimestamp(
    std::string_view input, std::string_view zone, std::string_view pattern);
bool FormatFlinkLegacyTimestamp(std::string &result, int64_t millis, std::string_view zone);

} // namespace omniruntime::vectorization::datetime
