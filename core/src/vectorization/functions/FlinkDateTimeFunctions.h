/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink-specific vectorized date and time formatting functions
 */

#pragma once

#include <cstdint>
#include <string>

#include "type/Timestamp.h"
#include "type/TimestampConversion.h"

namespace omniruntime::vectorization {

template <typename T>
struct FlinkDateToStringFunction {
    void call(std::string &result, int32_t days)
    {
        result = type::util::ToIso8601(days);
    }
};

template <typename T>
struct FlinkTimeToStringFunction {
    void call(std::string &result, int64_t millis)
    {
        TimestampToStringOptions options;
        options.precision = TimestampPrecision::kMilliseconds;
        options.mode = TimestampToStringOptions::Mode::kTimeOnly;
        result = Timestamp::fromMillis(millis).toString(options);
        result.resize(result.size() - 4);
    }
};

template <typename T>
struct FlinkTimestampToStringFunction {
    bool call(std::string &result, int64_t millis, int32_t precision)
    {
        if (precision < 0 || precision > 3) {
            return false;
        }
        TimestampToStringOptions options;
        options.precision = TimestampPrecision::kMilliseconds;
        options.leadingPositiveSign = true;
        options.zeroPaddingYear = true;
        options.dateTimeSeparator = ' ';
        result = Timestamp::fromMillis(millis).toString(options);
        result.resize(result.size() - (precision == 0 ? 4 : 3 - precision));
        return true;
    }
};

} // namespace omniruntime::vectorization
