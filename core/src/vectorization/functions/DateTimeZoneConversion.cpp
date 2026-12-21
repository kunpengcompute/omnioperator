/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Explicit tzdb-based timestamp-to-calendar conversion.
 */

#include "DateTimeZoneConversion.h"

#include <algorithm>
#include <limits>
#include <utility>

#include "type/RebaseDate.h"
#include "type/Timestamp.h"
#include "type/tzdb/date.h"
#include "util/config/QueryConfig.h"
#include "util/omni_exception.h"

namespace omniruntime::vectorization::datetime {

namespace {

// tz::validateRange accepts whole calendar years. Fixed-offset rules can
// extend beyond both ends of this range.
constexpr std::chrono::seconds kFirstSupportedSecond =
    date::sys_days(date::year::min() / date::January / 1).time_since_epoch();
constexpr std::chrono::seconds kSupportedEnd =
    date::sys_days(date::year::max() / date::December / 31).time_since_epoch() + date::days{1};

bool TrySubtract(
    std::chrono::seconds value,
    std::chrono::seconds offset,
    std::chrono::seconds &result)
{
    const int64_t valueCount = value.count();
    const int64_t offsetCount = offset.count();
    if ((offsetCount > 0 &&
            valueCount < std::numeric_limits<int64_t>::min() + offsetCount) ||
        (offsetCount < 0 &&
            valueCount > std::numeric_limits<int64_t>::max() + offsetCount)) {
        return false;
    }
    result = std::chrono::seconds(valueCount - offsetCount);
    return true;
}

std::chrono::seconds SaturatingAdd(
    std::chrono::seconds value,
    std::chrono::seconds offset)
{
    const int64_t valueCount = value.count();
    const int64_t offsetCount = offset.count();
    if (offsetCount > 0 &&
        valueCount > std::numeric_limits<int64_t>::max() - offsetCount) {
        return std::chrono::seconds::max();
    }
    if (offsetCount < 0 &&
        valueCount < std::numeric_limits<int64_t>::min() - offsetCount) {
        return std::chrono::seconds::min();
    }
    return std::chrono::seconds(valueCount + offsetCount);
}

// Java renders historical local-mean-time periods with the zone's standard abbreviation
// (e.g. Asia/Shanghai reports "CST" where tzdb has "LMT"), so resolve the standard-time
// abbreviation from a recent instant. The smaller of the January/July offsets is standard time.
std::string StandardTimeAbbreviation(const tz::TimeZone &timeZone)
{
    const auto january = timeZone.getInfo(std::chrono::seconds{1705276800}, true); // 2024-01-15T00:00:00Z
    const auto july = timeZone.getInfo(std::chrono::seconds{1721001600}, true);    // 2024-07-15T00:00:00Z
    const auto &standard = january.offset <= july.offset ? january : july;
    if (standard.abbreviation.empty() || standard.abbreviation == "LMT") {
        return {};
    }
    return standard.abbreviation;
}

} // namespace

ResolvedTimeZone ResolveTimeZone(std::string_view timeZoneName, bool failOnError)
{
    if (timeZoneName.empty()) {
        return {};
    }
    std::string normalizedId = timeZoneName == "Asia/Beijing"
        ? "Asia/Shanghai"
        : std::string(timeZoneName);
    const tz::TimeZone *timeZone = tz::locateZone(normalizedId, failOnError);
    return {timeZone, std::move(normalizedId)};
}

std::optional<int64_t> ConvertSparkLegacyHistoricalUnixTimestamp(
    int64_t localSeconds, const tz::TimeZone *sessionTimeZone, const config::QueryConfig &config)
{
    constexpr int64_t secondsPerDay = 86400;
    constexpr int64_t javaZoneInfoStart = -2208988800LL; // 1900-01-01 00:00:00 UTC
    if (localSeconds >= javaZoneInfoStart + secondsPerDay) {
        return std::nullopt;
    }

    const auto jvmTimeZone = config.SparkJvmTimezone();
    if (jvmTimeZone.empty()) {
        return std::nullopt;
    }
    const auto firstOffset = sessionTimeZone == nullptr ? 0 :
        sessionTimeZone->getInfo(std::chrono::seconds(javaZoneInfoStart), false).offset.count();
    if (localSeconds >= javaZoneInfoStart + firstOffset) {
        return std::nullopt;
    }

    // java.util.TimeZone uses the raw offset before its first transition.
    // The supported region session zone (Asia/Shanghai) uses its raw offset at the Unix epoch.
    const auto sessionRawOffset = sessionTimeZone == nullptr ? 0 :
        sessionTimeZone->getInfo(std::chrono::seconds(0), false).offset.count();
    const auto localDay = static_cast<int32_t>(
        (localSeconds - (secondsPerDay - 1)) / secondsPerDay);
    const auto hybridSeconds = localSeconds +
        (common::rebaseGregorianToJulianDays(localDay) - localDay) * secondsPerDay;
    const auto hybridUtc = hybridSeconds - sessionRawOffset;

    // Spark rebases the parsed instant in the executor's default calendar and zone.
    const auto jvmZone = ResolveTimeZone(jvmTimeZone, false).timeZone;
    const auto jvmRawOffset = config.SparkJvmRawOffsetSeconds();
    const auto jvmLegacyOffset = jvmZone != nullptr && hybridUtc >= javaZoneInfoStart ?
        jvmZone->getInfo(std::chrono::seconds(hybridUtc), false).offset.count() : jvmRawOffset;
    const auto jvmLocalHybrid = hybridUtc + jvmLegacyOffset;
    const auto jvmHybridDay = static_cast<int32_t>(
        (jvmLocalHybrid - (secondsPerDay - 1)) / secondsPerDay);
    // The day-rebase API predates this use and does not mark its lookup method const.
    thread_local common::JulianGregorianRebaseDays rebaseDays;
    const auto gregorianLocal = std::chrono::seconds(jvmLocalHybrid +
        (rebaseDays.RebaseJulianToGregorianDays(jvmHybridDay) - jvmHybridDay) * secondsPerDay);
    if (jvmZone == nullptr) {
        return gregorianLocal.count() - jvmRawOffset;
    }

    // Before 1900, the legacy zone has no transitions. Spark takes the later offset on overlap.
    return jvmZone->to_sys(jvmZone->correct_nonexistent_time(gregorianLocal),
        tz::TimeZone::TChoose::kLatest).count();
}

std::chrono::seconds ConvertLocalToUtc(
    std::chrono::seconds localSeconds,
    const tz::TimeZone *timeZone,
    LocalToUtcState *state)
{
    if (timeZone == nullptr) {
        return localSeconds;
    }

    if (state != nullptr && state->timeZone != timeZone) {
        state->valid = false;
    }

    std::chrono::seconds utcSeconds;
    const bool canReuseState = state != nullptr &&
        state->valid &&
        localSeconds >= state->localBegin &&
        localSeconds < state->localEnd &&
        TrySubtract(localSeconds, state->offset, utcSeconds);
    if (canReuseState) {
        tz::validateRange(tz::time_point<std::chrono::seconds>{localSeconds});
        return utcSeconds;
    }

    utcSeconds = timeZone->to_sys(localSeconds, tz::TimeZone::TChoose::kEarliest);
    if (state == nullptr) {
        return utcSeconds;
    }

    ++state->transitionLookupCount;
    state->timeZone = timeZone;
    state->valid = false;

    try {
        const auto info = timeZone->getInfo(utcSeconds, false);
        std::chrono::seconds expectedUtc;
        if (!TrySubtract(localSeconds, info.offset, expectedUtc) ||
            expectedUtc != utcSeconds) {
            // A nonexistent local time is not part of a reusable linear
            // local-time interval.
            return utcSeconds;
        }

        auto localBegin = SaturatingAdd(info.begin, info.offset);
        const auto localEnd = SaturatingAdd(info.end, info.offset);
        // The first tzdb rule starts at the minimum calendar year, so it
        // has no queryable predecessor even when begin is not seconds::min().
        if (info.begin > kFirstSupportedSecond) {
            const auto previousInfo =
                timeZone->getInfo(info.begin - std::chrono::seconds(1), false);
            const auto previousLocalEnd =
                SaturatingAdd(previousInfo.end, previousInfo.offset);
            if (previousLocalEnd > localBegin) {
                // The overlap belongs to the previous rule under kEarliest.
                localBegin = previousLocalEnd;
            }
        }

        if (localBegin < localEnd &&
            localSeconds >= localBegin &&
            localSeconds < localEnd) {
            state->localBegin = localBegin;
            state->localEnd = localEnd;
            state->offset = info.offset;
            state->valid = true;
        }
    } catch (...) {
        // State population is an optimization and must not change successful
        // conversion behavior at the supported-range boundary.
        state->valid = false;
    }
    return utcSeconds;
}

bool ToCalendar(
    int64_t utcSeconds,
    int32_t microsOfSecond,
    const ResolvedTimeZone &timeZone,
    CalendarTime &result,
    bool requiresZoneName,
    UtcToLocalState *state)
{
    int64_t localSeconds = utcSeconds;
    result = {};
    result.microsOfSecond = microsOfSecond;

    if (timeZone.timeZone != nullptr) {
        const auto instant = std::chrono::seconds(utcSeconds);
        const bool canReuseState = state != nullptr &&
            state->valid &&
            state->timeZone == timeZone.timeZone &&
            instant >= state->begin &&
            instant < state->end &&
            (!requiresZoneName || state->hasAbbreviation);

        std::chrono::seconds offset;
        std::string abbreviation;
        if (canReuseState) {
            offset = state->offset;
            if (requiresZoneName) {
                abbreviation = state->abbreviation;
            }
        } else {
            auto info = timeZone.timeZone->getInfo(instant, requiresZoneName);
            if (state != nullptr) {
                ++state->transitionLookupCount;
            }
            offset = info.offset;
            if (requiresZoneName) {
                abbreviation = info.abbreviation;
            }
            if (state != nullptr) {
                state->timeZone = timeZone.timeZone;
                state->begin = std::max(info.begin, kFirstSupportedSecond);
                state->end = std::min(info.end, kSupportedEnd);
                state->offset = info.offset;
                state->abbreviation = abbreviation;
                state->hasAbbreviation = requiresZoneName;
                state->valid = true;
            }
        }

        const int64_t offsetSeconds = offset.count();
        if ((offsetSeconds > 0 && utcSeconds > std::numeric_limits<int64_t>::max() - offsetSeconds) ||
            (offsetSeconds < 0 && utcSeconds < std::numeric_limits<int64_t>::min() - offsetSeconds)) {
            OMNI_FAIL("Timestamp is outside the supported timezone conversion range: {}", utcSeconds);
        }
        localSeconds += offsetSeconds;
        result.offsetSeconds = static_cast<int32_t>(offsetSeconds);
        if (requiresZoneName) {
            if (timeZone.displayId.rfind("GMT", 0) == 0) {
                result.zoneAbbreviation = timeZone.displayId;
            } else {
                result.zoneAbbreviation = std::move(abbreviation);
                if (result.zoneAbbreviation == "LMT") {
                    auto standardAbbreviation = StandardTimeAbbreviation(*timeZone.timeZone);
                    if (!standardAbbreviation.empty()) {
                        result.zoneAbbreviation = std::move(standardAbbreviation);
                    }
                }
            }
        }
    } else if (requiresZoneName) {
        result.zoneAbbreviation = "GMT";
    }
    return Timestamp::epochToCalendarUtc(localSeconds, result.calendar);
}

bool ToSparkLegacyFromUnixTimeCalendar(
    int64_t utcSeconds,
    int32_t microsOfSecond,
    const ResolvedTimeZone &timeZone,
    const config::QueryConfig &config,
    CalendarTime &result,
    bool requiresZoneName)
{
    constexpr int64_t javaZoneInfoStart = -2208988800LL;
    if (utcSeconds >= javaZoneInfoStart || timeZone.timeZone == nullptr) {
        return false;
    }
    const auto jvmName = config.SparkJvmTimezone();
    if (jvmName.empty()) {
        return false;
    }
    const auto jvmZone = ResolveTimeZone(jvmName, false).timeZone;
    if (jvmZone == nullptr) {
        return false;
    }

    // Spark's LEGACY formatter rebases the instant in the executor JVM's
    // default zone, then formats it using java.util.TimeZone's pre-1900 raw
    // offset for the SQL session zone. tzdb instead applies historical LMT
    // offsets (for example Shanghai +08:05:43), so retain only the JVM's
    // historical-vs-raw offset delta on top of the session raw offset.
    const int64_t jvmHistoricalOffset = jvmZone->getInfo(std::chrono::seconds(utcSeconds), false).offset.count();
    const int64_t jvmRawOffset = config.SparkJvmRawOffsetSeconds();
    const int64_t sessionRawOffset = timeZone.timeZone->getInfo(std::chrono::seconds(0), false).offset.count();
    const int64_t localSeconds = utcSeconds + sessionRawOffset + (jvmHistoricalOffset - jvmRawOffset);
    result = {};
    result.microsOfSecond = microsOfSecond;
    result.offsetSeconds = static_cast<int32_t>(sessionRawOffset);
    if (!Timestamp::epochToCalendarUtc(localSeconds, result.calendar)) {
        return false;
    }
    if (requiresZoneName) {
        result.zoneAbbreviation = timeZone.displayId.rfind("GMT", 0) == 0
            ? timeZone.displayId
            : timeZone.timeZone->getInfo(std::chrono::seconds(0), true).abbreviation;
    }
    return true;
}

} // namespace omniruntime::vectorization::datetime
