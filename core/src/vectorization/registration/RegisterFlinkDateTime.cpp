/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink datetime function registration
 *
 * Registers datetime functions that mirror Flink SQL semantics (as opposed to
 * the Velox/Spark-style datetime functions registered in RegisterDateTime.cpp).
 * Each function here is named with a "flink_" prefix so it can coexist with the
 * existing function of the same extraction semantics but different unit/timezone
 * behavior (e.g. flink_year vs year). 
 */

#include <string>
#include "../functions/FlinkDateTimeFunctions.h"
#include "../functions/FlinkFromUnixTime.h"
#include "../functions/FlinkYear.h"
#include "../functions/FlinkQuarter.h"
#include "../functions/FlinkMonth.h"
#include "../functions/FlinkWeek.h"
#include "../functions/FlinkDayOfYear.h"
#include "../functions/FlinkDayOfMonth.h"
#include "../functions/FlinkDayOfWeek.h"
#include "../functions/FlinkHour.h"
#include "../functions/FlinkMinute.h"
#include "../functions/FlinkSecond.h"
#include "../functions/FlinkToTimestamp.h"
#include "../functions/FlinkUnixTimestamp.h"
#include "../functions/CurrentDateTimeFunctions.h"
#include "../functions/Floor.h"
#include "../functions/Ceil.h"
#include "RegistrationHelpers.h"

namespace omniruntime::vectorization {

void RegisterFlinkDatetimeFunctions(const std::string &prefix)
{
    RegisterFlinkFromUnixTimeFunction(prefix + "flink_from_unixtime");
    RegisterFunction<FlinkDateFormatFunction, std::string, int64_t, std::string_view>(
        prefix + "flink_date_format", {OMNI_LONG, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkDateFormatFunction, std::string, int64_t, std::string_view, std::string_view>(
        prefix + "flink_date_format", {OMNI_LONG, OMNI_VARCHAR, OMNI_VARCHAR}, OMNI_VARCHAR);
    RegisterFunction<FlinkDateToStringFunction, std::string, int32_t>(
        prefix + "flink_date_to_string", {OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkTimeToStringFunction, std::string, int64_t>(
        prefix + "flink_time_to_string", {OMNI_LONG}, OMNI_VARCHAR);
    RegisterFunction<FlinkTimestampToStringFunction, std::string, int64_t, int32_t>(
        prefix + "flink_timestamp_to_string", {OMNI_LONG, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkTimestampToLtzFunction, int64_t, int64_t, std::string_view, int32_t>(
        prefix + "flink_timestamp_to_ltz", {OMNI_LONG, OMNI_VARCHAR, OMNI_INT}, OMNI_LONG);
    RegisterFunction<FlinkTimestampLtzToStringFunction, std::string, int64_t, std::string_view, int32_t>(
        prefix + "flink_timestamp_ltz_to_string", {OMNI_LONG, OMNI_VARCHAR, OMNI_INT}, OMNI_VARCHAR);
    RegisterFunction<FlinkTimestampLtzToStringFunction, std::string, int64_t, std::string_view, int32_t>(
        prefix + "flink_timestamp_ltz_to_string", {OMNI_LONG, OMNI_VARCHAR, OMNI_INT}, OMNI_CHAR);
    RegisterFunction<FlinkNumericToTimestampLtzFunction, int64_t, int32_t, int32_t>(
        prefix + "to_timestamp_ltz", {OMNI_INT, OMNI_INT}, OMNI_LONG);
    RegisterFunction<FlinkNumericToTimestampLtzFunction, int64_t, int64_t, int32_t>(
        prefix + "to_timestamp_ltz", {OMNI_LONG, OMNI_INT}, OMNI_LONG);
    RegisterFunction<FlinkNumericToTimestampLtzFunction, int64_t, double, int32_t>(
        prefix + "to_timestamp_ltz", {OMNI_DOUBLE, OMNI_INT}, OMNI_LONG);
    RegisterFunction<FlinkConvertTzFunction, std::string, std::string_view, std::string_view, std::string_view>(
        prefix + "flink_convert_tz", {OMNI_VARCHAR, OMNI_VARCHAR, OMNI_VARCHAR}, OMNI_VARCHAR);

    // flink_year: OMNI_INT (date = days since epoch) / OMNI_LONG (Flink
    // TimestampData = millis since epoch, no session timezone). Distinct from
    // "year" which treats OMNI_LONG as microseconds and applies session tz.
    RegisterFlinkYearFunction(prefix + "flink_year");
    RegisterFlinkYearWithTzFunction(prefix + "flink_year_with_tz");

    // flink_quarter: OMNI_INT (date = days since epoch) / OMNI_LONG (Flink
    // TimestampData = millis since epoch, no session timezone). Returns 1-4.
    // Distinct from "quarter" which does not support OMNI_LONG.
    RegisterFlinkQuarterFunction(prefix + "flink_quarter");
    RegisterFlinkQuarterWithTzFunction(prefix + "flink_quarter_with_tz");

    // flink_month: OMNI_INT (date = days since epoch) / OMNI_LONG (Flink
    // TimestampData = millis since epoch, no session timezone). Returns 1-12.
    // Distinct from "month" which does not support OMNI_LONG.
    RegisterFlinkMonthFunction(prefix + "flink_month");
    RegisterFlinkMonthWithTzFunction(prefix + "flink_month_with_tz");

    // flink_week: OMNI_INT (date = days since epoch) / OMNI_LONG (Flink
    // TimestampData = millis since epoch, no session timezone). Returns ISO
    // 8601 week 1-53. Distinct from "week_of_year" which treats OMNI_LONG as
    // microseconds and also registers DATE32/TIMESTAMP.
    RegisterFlinkWeekFunction(prefix + "flink_week");
    RegisterFlinkWeekWithTzFunction(prefix + "flink_week_with_tz");

    // flink_dayofyear: OMNI_INT (date = days since epoch) / OMNI_LONG (Flink
    // TimestampData = millis since epoch, no session timezone). Returns day of
    // year 1-366. Distinct from "dayofyear" which does not support OMNI_LONG.
    RegisterFlinkDayOfYearFunction(prefix + "flink_dayofyear");
    RegisterFlinkDayOfYearWithTzFunction(prefix + "flink_dayofyear_with_tz");

    // flink_dayofmonth: OMNI_INT (date = days since epoch) / OMNI_LONG (Flink
    // TimestampData = millis since epoch, no session timezone). Returns day of
    // month 1-31. Distinct from "day"/"dayofmonth" which do not support OMNI_LONG.
    RegisterFlinkDayOfMonthFunction(prefix + "flink_dayofmonth");
    RegisterFlinkDayOfMonthWithTzFunction(prefix + "flink_dayofmonth_with_tz");

    // flink_dayofweek: OMNI_INT (date = days since epoch) / OMNI_LONG (Flink
    // TimestampData = millis since epoch, no session timezone). Returns DOW
    // (Sunday=1..Saturday=7), i.e. EXTRACT(DOW FROM date) — NOT ISODOW.
    // Distinct from "dayofweek" which does not support OMNI_LONG.
    RegisterFlinkDayOfWeekFunction(prefix + "flink_dayofweek");
    RegisterFlinkDayOfWeekWithTzFunction(prefix + "flink_dayofweek_with_tz");

    // flink_hour: OMNI_LONG (Flink TimestampData = millis since epoch, no
    // session timezone). Returns hour of day 0-23. Distinct from "hour" which
    // treats OMNI_LONG as microseconds, applies session tz, and registers
    // OMNI_TIMESTAMP. HOUR is a timestamp extractor (no OMNI_INT/DATE support).
    RegisterFlinkHourFunction(prefix + "flink_hour");
    RegisterFlinkHourWithTzFunction(prefix + "flink_hour_with_tz");

    // flink_minute: OMNI_LONG (Flink TimestampData = millis since epoch, no
    // session timezone). Returns minute of hour 0-59. Distinct from "minute"
    // which treats OMNI_LONG as microseconds and registers OMNI_TIMESTAMP.
    // MINUTE is a timestamp extractor (no OMNI_INT/DATE support).
    RegisterFlinkMinuteFunction(prefix + "flink_minute");
    RegisterFlinkMinuteWithTzFunction(prefix + "flink_minute_with_tz");

    // flink_second: OMNI_LONG (Flink TimestampData = millis since epoch, no
    // session timezone). Returns integer second of minute 0-59. Distinct from
    // "second" which treats OMNI_LONG as microseconds and registers
    // OMNI_TIMESTAMP (and a Decimal with-fraction variant). SECOND is a
    // timestamp extractor (no OMNI_INT/DATE support); this returns an INTEGER,
    // not the Decimal variant.
    RegisterFlinkSecondFunction(prefix + "flink_second");
    RegisterFlinkSecondWithTzFunction(prefix + "flink_second_with_tz");

    // flink_to_timestamp: OMNI_VARCHAR/CHAR (1-arg default format, or 2-arg with
    // explicit format) -> OMNI_LONG (Flink TimestampData = millis since epoch, no
    // session timezone). Mirrors Flink TO_TIMESTAMP(string1[, string2]) — wall-clock
    // stored as UTC millis (Flink "under the 'UTC+0' time zone"). Distinct from
    // "get_timestamp" (Spark semantics) which applies session tz and returns micros.
    RegisterFlinkToTimestampFunction(prefix + "flink_to_timestamp");

    // flink_unix_timestamp: 0-arg (current seconds) / 1-arg string (default format) /
    // 2-arg string+format -> OMNI_LONG (epoch seconds). Applies session timezone
    // (unlike flink_to_timestamp). Parse failure returns Long.MIN_VALUE (Flink
    // semantics, not NULL). Distinct from "unix_timestamp"/"to_unix_timestamp"
    // (Spark semantics) which returns NULL on failure and lacks the no-arg form.
    RegisterFlinkUnixTimestampFunction(prefix + "flink_unix_timestamp");
    // _with_tz variant: trailing VARCHAR tz arg (Plan A). The OmniAdaptor
    // appends CommonExecCalc.getZoneId().getId() (table.local-time-zone) as the
    // last operand for UNIX_TIMESTAMP(string[, fmt]) so the session timezone is
    // applied on the Flink path (where QueryConfig.session_timezone is not populated).
    RegisterFlinkUnixTimestampWithTzFunction(prefix + "flink_unix_timestamp_with_tz");
    // Flink LOCALTIME -> TIME(3). Milliseconds since midnight in the session timezone
    // (Flink falls back to ZoneId.systemDefault() when unset). Streaming semantics: the value
    // is re-evaluated on every call, mirroring Flink CurrentTimePointCallGen(isStreaming=true).
    RegisterFunction<LocalTimeFunction, int64_t>(prefix + "flink_localtime", {}, OMNI_LONG);

    // Flink LOCALTIMESTAMP -> TIMESTAMP(3). Session-local wall-clock time treated as UTC
    // millis. Streaming semantics: re-evaluated on every call.
    RegisterFunction<LocalTimestampFunction, int64_t>(prefix + "flink_localtimestamp", {}, OMNI_LONG);

    // Flink CURRENT_ROW_TIMESTAMP() -> TIMESTAMP_LTZ(3). The true UTC instant is re-evaluated
    // on every call (Flink always treats CURRENT_ROW_TIMESTAMP as record-level).
    RegisterFunction<CurrentRowTimestampFunction, int64_t>(prefix + "flink_current_row_timestamp", {}, OMNI_LONG);

    // Flink CURRENT_DATE -> DATE. Days since the Unix epoch for the session-local date.
    // Streaming semantics: re-evaluated on every call.
    RegisterFunction<CurrentDateFunction, int32_t>(prefix + "flink_current_date", {}, OMNI_INT);

    // Flink FLOOR(<temporal> TO <unit>) -> unit-truncated temporal. Registered as
    // flink_floor_time to keep it distinct from Spark's numeric floor.
    RegisterFloorFunction(prefix + "flink_floor_time");
    // TIMESTAMP_LTZ variant: (value, unit); reads the session timezone from
    // QueryConfig, like Flink DateTimeUtils.timestampFloor.
    RegisterFloorWithTzFunction(prefix + "flink_floor_time_with_tz");

    // Flink CEIL(<temporal> TO <unit>) -> unit-rounded-up temporal. Registered as
    // flink_ceil_time to keep it distinct from Spark's numeric ceil.
    RegisterCeilFunction(prefix + "flink_ceil_time");
    // TIMESTAMP_LTZ variant: (value, unit); reads the session timezone from QueryConfig.
    RegisterCeilWithTzFunction(prefix + "flink_ceil_time_with_tz");
}
}
