/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink-specific vectorized date and time formatting functions
 */

#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <string>
#include <string_view>
#include <fmt/format.h>

#include "FlinkDateTimeParsing.h"
#include "codegen/functions/datetime_functions.h"
#include "type/Timestamp.h"
#include "type/TimestampConversion.h"
#include "type/tz/TimeZoneMap.h"

namespace omniruntime::vectorization {

template <typename T>
struct FlinkDateFormatFunction {
    bool call(std::string &result, int64_t millis, std::string_view pattern)
    {
        return format(result, Timestamp::fromMillis(millis).getSeconds(), pattern);
    }

    bool call(std::string &result, int64_t millis, std::string_view pattern, std::string_view zoneId)
    {
        const auto *zone = tz::locateZone(zoneId, false);
        if (zone == nullptr) {
            return false;
        }
        const auto local = zone->to_local(std::chrono::seconds{Timestamp::fromMillis(millis).getSeconds()});
        return format(result, local.count(), pattern);
    }

private:
    static bool format(std::string &result, int64_t seconds, std::string_view pattern)
    {
        std::tm calendar{};
        if (!Timestamp::epochToCalendarUtc(seconds, calendar)) {
            return false;
        }
        if (pattern == "HH") {
            result = fmt::format("{:02}", calendar.tm_hour);
            return true;
        }
        if (pattern == "HH:mm") {
            result = fmt::format("{:02}:{:02}", calendar.tm_hour, calendar.tm_min);
            return true;
        }
        if (pattern == "yyyy-MM-dd") {
            // DateTimeFormatter's yyyy is year-of-era, including a '+' above four digits.
            int year = calendar.tm_year + 1900;
            int yearOfEra = year > 0 ? year : 1 - year;
            result = fmt::format("{}{:04}-{:02}-{:02}", yearOfEra > 9999 ? "+" : "",
                yearOfEra, calendar.tm_mon + 1, calendar.tm_mday);
            return true;
        }
        return false;
    }
};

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
        options.zeroPaddingYear = true;
        options.dateTimeSeparator = ' ';
        result = Timestamp::fromMillis(millis).toString(options);
        const auto yearEnd = result.find('-', 1);
        if (yearEnd > 4 && yearEnd != std::string::npos) {
            // DateTimeUtils formats the four least significant year digits.
            std::string year = result.substr(yearEnd - 4, 4);
            if (result.front() == '-') {
                for (char &digit : year) {
                    digit = static_cast<char>('0' - (digit - '0'));
                }
            }
            result.replace(0, yearEnd, year);
        }
        result.resize(result.size() - (precision == 0 ? 4 : 3 - precision));
        return true;
    }
};

template <typename T>
struct FlinkTimestampToLtzFunction {
    bool call(int64_t &result, int64_t millis, std::string_view zoneId, int32_t precision)
    {
        static constexpr std::array<int64_t, 4> MILLIS_PER_UNIT{1000, 100, 10, 1};
        if (precision < 0 || precision >= static_cast<int32_t>(MILLIS_PER_UNIT.size())) {
            return false;
        }
        const auto *zone = tz::locateZone(zoneId, false);
        if (zone == nullptr) {
            return false;
        }
        auto local = std::chrono::milliseconds{millis};
        const auto localSeconds = std::chrono::floor<std::chrono::seconds>(local);
        // LocalDateTime.atZone shifts times in a gap forward by its length and
        // uses the earlier offset when clocks repeat a local time.
        local += zone->correct_nonexistent_time(localSeconds) - localSeconds;
        const auto utc = zone->to_sys(local, tz::TimeZone::TChoose::kEarliest);
        const auto unit = MILLIS_PER_UNIT[precision];
        result = utc.count() / unit * unit;
        return true;
    }
};

template <typename T>
struct FlinkTimestampLtzToStringFunction {
    bool call(std::string &result, int64_t millis, std::string_view zoneId, int32_t precision)
    {
        const auto *zone = tz::locateZone(zoneId, false);
        if (zone == nullptr) {
            return false;
        }
        const auto local = zone->to_local(std::chrono::milliseconds{millis});
        return FlinkTimestampToStringFunction<T>().call(result, local.count(), precision);
    }
};

template <typename T>
struct FlinkNumericToTimestampLtzFunction {
    template <typename U>
    bool call(T &result, U value, int32_t precision)
    {
        bool isNull;
        result = codegen::function::ToTimestampLtz(value, false, precision, false, &isNull);
        return !isNull;
    }

    bool call(T &result, double value, int32_t precision)
    {
        bool isNull;
        result = codegen::function::ToTimestampLtzDouble(value, false, precision, false, &isNull);
        return !isNull;
    }
};

template <typename T>
struct FlinkConvertTzFunction {
    bool call(std::string &result, std::string_view input, std::string_view fromZone, std::string_view toZone)
    {
        const auto millis = datetime::ParseFlinkLegacyTimestamp(input, fromZone);
        return millis.has_value() && datetime::FormatFlinkLegacyTimestamp(result, *millis, toZone);
    }
};

} // namespace omniruntime::vectorization
