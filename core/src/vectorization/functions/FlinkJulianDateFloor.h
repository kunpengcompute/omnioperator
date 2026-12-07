/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Port of Flink/Calcite julianDateFloor used by temporal FLOOR/CEIL.
 */

#ifndef OMNI_RUNTIME_FLINK_JULIAN_DATE_FLOOR_H
#define OMNI_RUNTIME_FLINK_JULIAN_DATE_FLOOR_H

#include <cstdint>
#include <string_view>
#include "type/date32.h"
#include "type/tz/TimeZoneMap.h"

namespace omniruntime::vectorization {
namespace flink_temporal {

// Epoch Julian day number of 1970-01-01 (same as Timestamp::kJulianToUnixEpochDays).
constexpr int64_t kEpochJulian = 2440588LL;
// Calcite/Flink switch from the Julian to the Gregorian calendar after this Julian day
// (1582-10-15). Keep the same threshold as DateTimeUtils.julianDateFloor.
constexpr int64_t kGregorianResetJulian = 2299160LL;
constexpr int64_t kMillisPerDay = 86400000LL;
constexpr int64_t kMillisPerHour = 3600000LL;

// Port of the private DateTimeUtils.ymdToUnixDate: proleptic-Gregorian date -> unix days.
inline int64_t YmdToUnixDate(int64_t year, int64_t month, int64_t day)
{
    int64_t a = (14 - month) / 12;
    int64_t y = year + 4800 - a;
    int64_t m = month + 12 * a - 3;
    int64_t julian = day + (153 * m + 2) / 5 + 365 * y + y / 4 - y / 100 + y / 400 - 32045;
    return julian - kEpochJulian;
}

// Returns true for the truncation levels routed through julianDateFloor. DAY and the
// sub-day levels keep their existing arithmetic implementations (they already match
// Flink: DATE DAY ceil is +1, TIMESTAMP DAY uses ceil(millis, MILLIS_PER_DAY)).
inline bool IsJulianDateFloorLevel(type::DateTruncMode level)
{
    return level == type::DateTruncMode::TRUNC_TO_WEEK ||
        level == type::DateTruncMode::TRUNC_TO_MONTH ||
        level == type::DateTruncMode::TRUNC_TO_QUARTER ||
        level == type::DateTruncMode::TRUNC_TO_YEAR;
}

// Port of DateTimeUtils.julianDateFloor for WEEK/MONTH/QUARTER/YEAR.
//   julian: Julian day number (daysSinceEpoch + kEpochJulian)
//   floor : true for FLOOR, false for CEIL
// Returns the resulting unix day (days since 1970-01-01).
inline int64_t JulianDateFloor(type::DateTruncMode level, int64_t julian, bool floor)
{
    // Algorithm from "Astronomical Algorithms" by Jean Meeus, 1998 (same as Calcite).
    int64_t b = 0;
    int64_t c = 0;
    if (julian > kGregorianResetJulian) {
        int64_t a = julian + 32044;
        b = (4 * a + 3) / 146097;
        c = a - b * 146097 / 4;
    } else {
        b = 0;
        c = julian + 32082;
    }
    int64_t d = (4 * c + 3) / 1461;
    int64_t e = c - (1461 * d) / 4;
    int64_t m = (5 * e + 2) / 153;
    int64_t day = e - (153 * m + 2) / 5 + 1;
    int64_t month = m + 3 - 12 * (m / 10);
    int64_t quarter = (month + 2) / 3;
    int64_t year = b * 100 + d - 4800 + (m / 10);

    switch (level) {
        case type::DateTruncMode::TRUNC_TO_YEAR:
            if (!floor && (month > 1 || day > 1)) {
                ++year;
            }
            return YmdToUnixDate(year, 1, 1);
        case type::DateTruncMode::TRUNC_TO_QUARTER:
            // Same condition as Flink/Calcite julianDateFloor (month > 1 || day > 1).
            // This intentionally makes a quarter-start date (e.g. Apr 1) ceil to the
            // next quarter, matching Flink 1.16.3 rather than "stay on boundary".
            if (!floor && (month > 1 || day > 1)) {
                ++quarter;
            }
            return YmdToUnixDate(year, quarter * 3 - 2, 1);
        case type::DateTruncMode::TRUNC_TO_MONTH:
            if (!floor && day > 1) {
                ++month;
            }
            return YmdToUnixDate(year, month, 1);
        case type::DateTruncMode::TRUNC_TO_WEEK: {
            int64_t dow = (julian + 1) % 7; // sun=0, sat=6
            if (dow < 0) {
                dow += 7;
            }
            int64_t offset = dow;
            if (!floor && offset > 0) {
                offset -= 7;
            }
            return YmdToUnixDate(year, month, day) - offset;
        }
        default:
            return YmdToUnixDate(year, 1, 1);
    }
}

// Units for which Flink's TIMESTAMP_LTZ FLOOR/CEIL applies the session timezone
// (DateTimeUtils.timestampFloor/timestampCeil handle HOUR and the calendar units;
// MINUTE/SECOND fall back to plain arithmetic with no timezone shift).
inline bool IsTzAwareLevel(type::DateTruncMode level)
{
    return level == type::DateTruncMode::TRUNC_TO_HOUR ||
        level == type::DateTruncMode::TRUNC_TO_DAY ||
        level == type::DateTruncMode::TRUNC_TO_WEEK ||
        level == type::DateTruncMode::TRUNC_TO_MONTH ||
        level == type::DateTruncMode::TRUNC_TO_QUARTER ||
        level == type::DateTruncMode::TRUNC_TO_YEAR;
}

// Resolve a session zone-id string, falling back to UTC for empty/unknown ids
// (same lenient behavior used elsewhere in the vectorized datetime layer).
inline const tz::TimeZone *ResolveSessionTimeZone(const std::string_view &tzView)
{
    if (!tzView.empty()) {
        if (const tz::TimeZone *zone = tz::locateZone(tzView, /*failOnError=*/false)) {
            return zone;
        }
    }
    return tz::locateZone("UTC", /*failOnError=*/false);
}

// Equivalent to Flink TimeZone.getOffset(ts): local wall-clock minus UTC instant
// at this millisecond, i.e. DST-aware.
inline int64_t TzOffsetMillis(const tz::TimeZone *zone, int64_t millis)
{
    if (zone == nullptr) {
        return 0;
    }
    return zone->to_local(tz::TimeZone::milliseconds{millis}).count() - millis;
}

// Port of DateTimeUtils.timestampFloor/timestampCeil for TIMESTAMP_LTZ.
//   millis: epoch millis (UTC instant)
//   zone  : session timezone (nullptr => UTC)
inline int64_t TzTimestampFloorCeil(type::DateTruncMode level, int64_t millis, bool floor,
    const tz::TimeZone *zone)
{
    const int64_t offset = TzOffsetMillis(zone, millis);
    const int64_t utcTs = millis + offset;

    switch (level) {
        case type::DateTruncMode::TRUNC_TO_HOUR: {
            const int64_t r = utcTs % kMillisPerHour;
            const int64_t base = floor
                ? (r < 0 ? utcTs - r - kMillisPerHour : utcTs - r)
                : (r > 0 ? utcTs - r + kMillisPerHour : utcTs - r);
            return base - offset;
        }
        case type::DateTruncMode::TRUNC_TO_DAY: {
            const int64_t r = utcTs % kMillisPerDay;
            const int64_t base = floor
                ? (r < 0 ? utcTs - r - kMillisPerDay : utcTs - r)
                : (r > 0 ? utcTs - r + kMillisPerDay : utcTs - r);
            return base - offset;
        }
        case type::DateTruncMode::TRUNC_TO_WEEK:
        case type::DateTruncMode::TRUNC_TO_MONTH:
        case type::DateTruncMode::TRUNC_TO_QUARTER:
        case type::DateTruncMode::TRUNC_TO_YEAR: {
            // Same toward-zero division as Flink's (int)(utcTs / MILLIS_PER_DAY).
            const int64_t days = utcTs / kMillisPerDay;
            const int64_t resDays = JulianDateFloor(level, days + kEpochJulian, floor);
            return resDays * kMillisPerDay - offset;
        }
        default:
            return millis;
    }
}

} // namespace flink_temporal
} // namespace omniruntime::vectorization

#endif // OMNI_RUNTIME_FLINK_JULIAN_DATE_FLOOR_H
