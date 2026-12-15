/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2023-2024. All rights reserved.
 * Description: date time functions implementation
 */

#include "datetime_functions.h"
#include "codegen/context_helper.h"
#include "type/Timestamp.h"
#include "type/date32.h"
#include "codegen/time_util.h"
#include "util/TimeUtils.h"
#include "type/tzdb/tzdb_list.h"
#include "vectorization/functions/DateTimePlus.h"
#include "vectorization/functions/DateTimeZoneConversion.h"
#include <algorithm>
#include <stdexcept>

namespace omniruntime::codegen::function {
namespace {
    constexpr std::pair<const char*, const char*> kOmniTimeFormatMap[] = {
        {"yyyy-MM-dd", "%Y-%m-%d"},
        {"yyyy-MM-dd HH:mm:ss", "%Y-%m-%d %H:%M:%S"},
        {"%Y-%m-%d %H:%M:%S", "%Y-%m-%d %H:%M:%S"},
        {"%Y-%m-%d", "%Y-%m-%d"},
    };

    constexpr size_t kOmniTimeFormatMapSize = std::size(kOmniTimeFormatMap);

    const char* FindOmniTimeFormat(std::string_view format) {
        for (size_t i = 0; i < kOmniTimeFormatMapSize; ++i) {
            if (format == kOmniTimeFormatMap[i].first) {
                return kOmniTimeFormatMap[i].second;
            }
        }
        return nullptr;
    }
} // anonymous namespace

extern "C" DLLEXPORT int64_t UnixTimestampFromStr(int64_t contextPtr,
    const char *timeStr, int32_t timeLen, bool isNullTimeStr,
    const char *fmtStr, int32_t fmtLen, bool isNullFmtStr, const char *tzStr, int32_t tzLen, bool isNullTzStr,
    const char *policyStr, int32_t policyLen, bool isNullPolStr, bool *retIsNull)
{
    if (isNullTimeStr || isNullFmtStr || fmtLen == 0 || timeLen == 0) {
        *retIsNull = true;
        return 0;
    }
    std::string timeStr1(timeStr, timeLen);
    std::string fmtStr1(fmtStr, fmtLen);
    std::string fmtOmniTimeStr = toOmniTimeFormat(fmtStr1);
    int fmtOmniTimeStrLen = fmtOmniTimeStr.length();
    if (!TimeUtil::IsTimeValid(timeStr, timeLen, fmtOmniTimeStr.c_str(),
                               fmtOmniTimeStrLen, policyStr)) {
        *retIsNull = true;
        return 0;
    }
    struct tm timeInfo = { 0 };
    strptime(timeStr1.c_str(), fmtOmniTimeStr.c_str(), &timeInfo);
    if (contextPtr != 0 && timeInfo.tm_year <= 0 && !isNullTzStr && !isNullPolStr &&
        std::string_view(policyStr, policyLen) == "LEGACY") {
        const auto zone = vectorization::datetime::ResolveTimeZone(std::string_view(tzStr, tzLen), false);
        const auto legacySeconds = vectorization::datetime::ConvertSparkLegacyHistoricalUnixTimestamp(
            Timestamp::calendarUtcToEpoch(timeInfo), zone.timeZone, GetQueryConfig(contextPtr));
        if (legacySeconds.has_value()) {
            return *legacySeconds;
        }
    }
    setenv("TZ", TimeZoneUtil::GetTZ(tzStr), 1);
    tzset();
    time_t timeStamp = mktime(&timeInfo);
    if (TimeZoneUtil::JudgeDSTByUnixTimestampFromStr(tzStr, tzLen, &timeInfo, timeStr, timeLen, fmtStr, fmtLen)) {
        timeStamp -= type::SECOND_OF_HOUR;
    }
    return timeStamp;
}

extern "C" DLLEXPORT int64_t UnixTimestampFromDate(int32_t date, const char *fmtStr, int32_t fmtLen,
   const char *tzStr, int32_t tzLen, const char *policyStr, int32_t policyLen, bool isNull)
{
    if (isNull) {
        return 0;
    }
    setenv("TZ", TimeZoneUtil::GetTZ(tzStr), 1);
    tzset();
    time_t desiredTime = type::SECOND_OF_DAY * date;
    struct tm ltm;
    localtime_r(&desiredTime, &ltm);
    time_t result = desiredTime - ltm.tm_gmtoff;
    result += TimeZoneUtil::AdjustDSTByUnixTimestampFromDate(tzStr, tzLen, &ltm, desiredTime) * type::SECOND_OF_HOUR;
    return static_cast<int64_t>(result);
}

extern "C" DLLEXPORT char *FromUnixTimeWithoutTz(int64_t contextPtr, int64_t timestamp, const char *fmtStr,
                                                   int32_t fmtLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        *outLen = 0;
        return nullptr;
    }

    struct tm ltm;
    int64_t adjusted_seconds = (timestamp >= 0) ? (timestamp / 1000) : ((timestamp - 999) / 1000);
    gmtime_r(&adjusted_seconds, &ltm);
    std::string fmt(fmtStr, fmtLen);
    int32_t resultLen = fmtLen + 3;
    auto result = ArenaAllocatorMalloc(contextPtr, resultLen);
    int ret = strftime(result, resultLen, fmt.c_str(), &ltm);
    *outLen = ret;
    return result;
}

extern "C" DLLEXPORT char *FromUnixTimeWithTz(int64_t contextPtr, int64_t timestamp, const char *fmtStr,
                                                       int32_t fmtLen, const char *tzStr, int32_t tzLen, bool isNull, int32_t *outLen)
{
    if (isNull) {
        *outLen = 0;
        return nullptr;
    }
    int64_t timeStampVal = (timestamp >= 0) ? (timestamp / 1000) : ((timestamp - 999) / 1000);
    setenv("TZ", TimeZoneUtil::GetTZ(tzStr), 1);
    tzset();
    struct tm ltm;
    localtime_r(&timeStampVal, &ltm);
    int32_t resultLen = fmtLen + 3;
    auto result = ArenaAllocatorMalloc(contextPtr, resultLen);
    std::string fmt(fmtStr, fmtLen);
    auto ret = strftime(result, resultLen, fmt.c_str(), &ltm);
    *outLen = ret;
    return result;
}

extern "C" DLLEXPORT char *FromUnixTime(int64_t contextPtr, bool *isNull, int64_t timestamp, const char *fmtStr,
    int32_t fmtLen, const char *tzStr, int32_t tzLen, int32_t *outLen)
{
    time_t timeStampVal = timestamp;
    struct tm ltm;
    bool usedLegacyCalendar = false;
    if (contextPtr != 0) {
        const auto &queryConfig = GetQueryConfig(contextPtr);
        if (queryConfig.SparkLegacyTimeParserPolicy() == "LEGACY" && tzStr != nullptr) {
            const auto zone = vectorization::datetime::ResolveTimeZone(
                std::string_view(tzStr, static_cast<size_t>(tzLen)), false);
            vectorization::datetime::CalendarTime calendar;
            if (vectorization::datetime::ToSparkLegacyFromUnixTimeCalendar(
                    timestamp, 0, zone, queryConfig, calendar,
                    std::string_view(fmtStr, static_cast<size_t>(fmtLen)).find('%') != std::string_view::npos)) {
                ltm = calendar.calendar;
#if defined(__GLIBC__)
                ltm.tm_gmtoff = calendar.offsetSeconds;
                ltm.tm_zone = calendar.zoneAbbreviation.empty()
                    ? const_cast<char *>("GMT")
                    : const_cast<char *>(calendar.zoneAbbreviation.c_str());
#endif
                usedLegacyCalendar = true;
            }
        }
    }
    if (!usedLegacyCalendar) {
        setenv("TZ", TimeZoneUtil::GetTZ(tzStr), 1);
        tzset();
        localtime_r(&timeStampVal, &ltm);
        if (!TimeZoneUtil::JudgeDSTByFromUnixTime(tzStr, tzLen, &ltm)) {
            timeStampVal -= type::SECOND_OF_HOUR;
            localtime_r(&timeStampVal, &ltm);
        }
    }
    int32_t resultLen = fmtLen + 3;
    auto result = ArenaAllocatorMalloc(contextPtr, resultLen);

    std::string localFmt;
    const char* finalFormat = nullptr;

    std::string_view fmtView(fmtStr, fmtLen);
    const char* cached = FindOmniTimeFormat(fmtView);
    if (cached) {
        finalFormat = cached;
    } else {
        localFmt = toOmniTimeFormat(std::string(fmtStr, fmtLen));
        finalFormat = localFmt.c_str();
    }

    auto ret = strftime(result, resultLen, finalFormat, &ltm);
    *isNull = static_cast<int32_t>(ret) == 0;
    *outLen = ret;
    return result;
}

std::string toOmniTimeFormat(const std::string &format)
{
    std::string result = format;
    const std::pair<std::string, std::string> replacements[] = {
        {"yyyy", "%Y"}, {"MM", "%m"}, {"dd", "%d"},
        {"HH", "%H"},   {"mm", "%M"}, {"ss", "%S"}};
    for (const auto &[from, to] : replacements) {
        size_t pos = 0;
        while ((pos = result.find(from, pos)) != std::string::npos) {
            result.replace(pos, from.length(), to);
            pos += to.length();
        }
    }
    return result;
}

extern "C" DLLEXPORT char *FromUnixTimeRetNull(int64_t contextPtr, bool *isNull, int64_t timestamp, const char *fmtStr,
    int32_t fmtLen, const char *tzStr, int32_t tzLen, int32_t *outLen)
{
    return FromUnixTime(contextPtr, isNull, timestamp, fmtStr, fmtLen, tzStr, tzLen, outLen);
}

extern "C" DLLEXPORT int32_t DateTrunc(int64_t contextPtr, int32_t days, const char *levelStr, int32_t len)
{
    type::DateTruncMode level = type::Date32::ParseTruncLevel(std::string(levelStr, len));
    int32_t result;
    if (type::Date32::TruncDate(days, level, result) != type::Status::CONVERT_SUCCESS) {
        std::ostringstream errorMessage;
        errorMessage << "The level is not supported yet: " << std::string(levelStr, len);
        SetError(contextPtr, errorMessage.str());
        return 0;
    }
    return result;
}

extern "C" DLLEXPORT int32_t DateTruncRetNull(bool *isNull, int32_t days, const char *levelStr, int32_t len)
{
    type::DateTruncMode level = type::Date32::ParseTruncLevel(std::string(levelStr, len));
    int32_t result = 0;
    if (type::Date32::TruncDate(days, level, result) != type::Status::CONVERT_SUCCESS) {
        *isNull = true;
    }
    return result;
}

extern "C" DLLEXPORT int32_t GetHourFromTimestamp(int64_t timestamp, bool isNull)
{
    if (isNull) {
        return 0;
    }
    int64_t totalHours = timestamp / type::SECOND_OF_HOUR / 1000;
    int32_t result = totalHours % 24;

    return result;
}

extern "C" DLLEXPORT int32_t GetHourFromTimestampWithTz(int64_t timestamp, const char *tzStr, int32_t tzLen, bool isNull)
{
    if (isNull) {
        return 0;
    }
    int64_t timeStampVal = (timestamp >= 0) ? (timestamp / 1000) : ((timestamp - 999) / 1000);
    setenv("TZ", TimeZoneUtil::GetTZ(tzStr), 1);
    tzset();
    struct tm ltm;
    localtime_r(&timeStampVal, &ltm);
    // 格式化为字符串
    char buffer[80];
    strftime(buffer, sizeof(buffer), "%H", &ltm);
    return atoi(buffer);
}

extern "C" DLLEXPORT int32_t DateAdd(int32_t right, int32_t left)
{
    return right + left;
}

extern "C" DLLEXPORT int32_t HourFunction(int64_t timestamp)
{
    auto t = Timestamp::fromMicros(timestamp);
    tz::TimeZone tz("Asia/Shanghai", 1980, tzdb::locate_zone("Asia/Shanghai"));
    return util::GetDateTime(t, &tz).tm_hour;
}

extern "C" DLLEXPORT char *DateFormat(int64_t contextPtr, int64_t timestamp, const char *fmtStr, int32_t fmtLen,
    bool isNull, int32_t *outLen)
{
    if (isNull) {
        *outLen = 0;
        return nullptr;
    }
    if (fmtStr == nullptr || std::memcmp(fmtStr, "yyyy-MM-dd", fmtLen) != 0 ) {
        *outLen = 0;
        SetError(contextPtr, " Error: date_format now only support formatStr = \"yyyy-MM-dd\" ! ");
        return nullptr;
    }
    const auto &queryConfig = GetQueryConfig(contextPtr);
    std::string sessionTimeZone = queryConfig.SessionTimezone();
    const char *tzStr = sessionTimeZone.empty() ? "UTC" : sessionTimeZone.c_str();
    time_t timeStampVal = timestamp / 1e6;
    setenv("TZ",TimeZoneUtil::GetTZ(tzStr), 1);
    tzset();
    struct tm ltm;
    localtime_r(&timeStampVal, &ltm);
    int32_t resultLen = fmtLen + 3;
    auto result = ArenaAllocatorMalloc(contextPtr, resultLen);
    std::string fmtStr1(fmtStr, fmtLen);
    std::string fmtOmniTimeStr = toOmniTimeFormat(fmtStr1);
    auto ret = strftime(result, resultLen, fmtOmniTimeStr.c_str(), &ltm);
    if (ret == 0) {
        SetError(contextPtr, " Error: date_format strftime failed ! ");
        *outLen = 0;
        return nullptr;
    }
    *outLen = ret;
    return result;
}

extern "C" DLLEXPORT int32_t DateDiff(int32_t endDate, bool endIsNull, int32_t startDate, bool startIsNull, bool *retIsNull)
{
    if (endIsNull || startIsNull) {
        *retIsNull = true;
        return 0;
    }
    return endDate - startDate;
}
// Valid epoch time range constants (same as Flink's DateTimeUtils)
static constexpr int64_t MIN_EPOCH_MILLS = -62167219200000LL;     // '0000-01-01 00:00:00.000 UTC+0'
static constexpr int64_t MAX_EPOCH_MILLS = 253402300799999LL;     // '9999-12-31 23:59:59.999 UTC+0'
static constexpr int64_t MIN_EPOCH_SECONDS = -62167219200LL;       // '0000-01-01 00:00:00 UTC+0'
static constexpr int64_t MAX_EPOCH_SECONDS = 253402300799LL;       // '9999-12-31 23:59:59 UTC+0'
static constexpr int64_t MILLIS_PER_SECOND = 1000LL;
static constexpr int64_t MILLIS_PER_DAY = 86400000LL;

extern "C" DLLEXPORT int64_t DateAddDays(int64_t timestamp, bool isNullTimestamp, int32_t days, bool isNullDays, bool* retIsNull)
{
    if (isNullTimestamp || isNullDays) {
        *retIsNull = true;
        return 0;
    }
    
    int64_t daysInMillis = static_cast<int64_t>(days) * MILLIS_PER_DAY;
    int64_t result = timestamp + daysInMillis;
    
    if (result < MIN_EPOCH_MILLS || result > MAX_EPOCH_MILLS) {
        *retIsNull = true;
        return 0;
    }
    
    *retIsNull = false;
    return result;
}

extern "C" DLLEXPORT int32_t DateTimePlusYearMonthDate(int32_t date, bool isNullDate,
    int32_t months, bool isNullMonths, bool *retIsNull)
{
    if (isNullDate || isNullMonths) {
        *retIsNull = true;
        return 0;
    }
    int32_t result = 0;
    *retIsNull = !vectorization::detail::AddMonthsToDate(date, months, result);
    return result;
}

extern "C" DLLEXPORT int64_t DateTimePlusYearMonthTimestamp(int64_t timestampMillis, bool isNullTimestamp,
    int32_t months, bool isNullMonths, bool *retIsNull)
{
    if (isNullTimestamp || isNullMonths) {
        *retIsNull = true;
        return 0;
    }
    int64_t result = 0;
    *retIsNull = !vectorization::detail::AddMonthsToTimestamp(timestampMillis, months, result);
    return result;
}

extern "C" DLLEXPORT int64_t TimePlusYearMonth(int64_t timeMillis, bool isNullTime,
    int32_t months, bool isNullMonths, bool *retIsNull)
{
    (void)months;
    *retIsNull = isNullTime || isNullMonths;
    return *retIsNull ? 0 : timeMillis;
}

extern "C" DLLEXPORT int32_t DateTimePlusDayTimeDate(int32_t date, bool isNullDate,
    int64_t intervalMillis, bool isNullInterval, bool *retIsNull)
{
    if (isNullDate || isNullInterval) {
        *retIsNull = true;
        return 0;
    }
    const int64_t intervalDays = intervalMillis / vectorization::detail::MILLIS_PER_DAY;
    if (intervalDays < std::numeric_limits<int32_t>::min()
        || intervalDays > std::numeric_limits<int32_t>::max()) {
        *retIsNull = true;
        return 0;
    }
    *retIsNull = false;
    return vectorization::detail::Int32FromBits(
        static_cast<uint32_t>(date) + static_cast<uint32_t>(intervalDays));
}

extern "C" DLLEXPORT int64_t DateTimePlusDayTimeDateTimestamp(int32_t date, bool isNullDate,
    int64_t intervalMillis, bool isNullInterval, bool *retIsNull)
{
    if (isNullDate || isNullInterval) {
        *retIsNull = true;
        return 0;
    }
    *retIsNull = false;
    const int64_t dateMillis = static_cast<int64_t>(date) * vectorization::detail::MILLIS_PER_DAY;
    return vectorization::detail::AddInt64Wrapping(dateMillis, intervalMillis);
}

extern "C" DLLEXPORT int64_t DateTimePlusDayTimeTimestamp(int64_t timestampMillis, bool isNullTimestamp,
    int64_t intervalMillis, bool isNullInterval, bool *retIsNull)
{
    if (isNullTimestamp || isNullInterval) {
        *retIsNull = true;
        return 0;
    }
    *retIsNull = false;
    return vectorization::detail::AddInt64Wrapping(timestampMillis, intervalMillis);
}

namespace {
int64_t NegateInt64Wrapping(int64_t value)
{
    return vectorization::detail::Int64FromBits(uint64_t{0} - static_cast<uint64_t>(value));
}
}

extern "C" DLLEXPORT int32_t DateTimeMinusDayTimeDate(int32_t date, bool isNullDate,
    int64_t intervalMillis, bool isNullInterval, bool *retIsNull)
{
    return DateTimePlusDayTimeDate(date, isNullDate, NegateInt64Wrapping(intervalMillis),
        isNullInterval, retIsNull);
}

extern "C" DLLEXPORT int64_t DateTimeMinusDayTimeDateTimestamp(int32_t date, bool isNullDate,
    int64_t intervalMillis, bool isNullInterval, bool *retIsNull)
{
    return DateTimePlusDayTimeDateTimestamp(date, isNullDate, NegateInt64Wrapping(intervalMillis),
        isNullInterval, retIsNull);
}

extern "C" DLLEXPORT int64_t DateTimeMinusDayTimeTimestamp(int64_t timestampMillis, bool isNullTimestamp,
    int64_t intervalMillis, bool isNullInterval, bool *retIsNull)
{
    return DateTimePlusDayTimeTimestamp(timestampMillis, isNullTimestamp,
        NegateInt64Wrapping(intervalMillis), isNullInterval, retIsNull);
}

extern "C" DLLEXPORT int64_t ToTimestampLtz(int64_t numeric, bool isNull1,
                                            int32_t precision, bool isNull2,
                                            bool* retIsNull) {
  
  if (isNull1 || isNull2) {
    *retIsNull = true;
    return 0;
  }
  
  *retIsNull = false;
  
  switch (precision) {
    case 0: {
      // precision=0: input is epoch seconds
      if (numeric >= MIN_EPOCH_SECONDS && numeric <= MAX_EPOCH_SECONDS) {
        int64_t epochMills = numeric * MILLIS_PER_SECOND;
        if (epochMills >= MIN_EPOCH_MILLS && epochMills <= MAX_EPOCH_MILLS) {
          return epochMills;
        }
      }
      *retIsNull = true;
      return 0;
    }
    case 3: {
      // precision=3: input is epoch milliseconds
      if (numeric >= MIN_EPOCH_MILLS && numeric <= MAX_EPOCH_MILLS) {
        return numeric;
      }
      *retIsNull = true;
      return 0;
    }
    default: {
      // Unsupported precision, set return null (equivalent to Flink's TableException)
      *retIsNull = true;
      return 0;
    }
  }
}

extern "C" DLLEXPORT int64_t ToTimestampLtzInt(int32_t numeric, bool isNull1,
                                            int32_t precision, bool isNull2,
                                            bool* retIsNull) {
  
  if (isNull1 || isNull2) {
    *retIsNull = true;
    return 0;
  }
  
  *retIsNull = false;
  
  int64_t numeric64 = static_cast<int64_t>(numeric);
  
  switch (precision) {
    case 0: {
      // precision=0: input is epoch seconds
      // For INT type, the range is more limited than BIGINT
      // INT range: -2147483648 to 2147483647
      // For precision=0, valid epoch seconds range needs to be within INT bounds
      // MIN_EPOCH_SECONDS = -62167219200LL (too small for INT)
      // MAX_EPOCH_SECONDS = 253402300799LL (too large for INT)
      // So INT with precision=0 can only represent a subset of valid timestamps
      // The valid INT range for epoch seconds is approximately:
      // -2147483648 seconds = 1930-03-19 to 2147483647 seconds = 2038-01-19
      // We still apply the validation to ensure it's a reasonable timestamp
      int64_t epochMills = numeric64 * MILLIS_PER_SECOND;
      if (epochMills >= MIN_EPOCH_MILLS && epochMills <= MAX_EPOCH_MILLS) {
        return epochMills;
      }
      *retIsNull = true;
      return 0;
    }
    case 3: {
      // precision=3: input is epoch milliseconds
      // For INT type with precision=3, the range is very limited
      // INT range: -2147483648 to 2147483647 milliseconds
      // This represents timestamps from approximately 1969-12-31 to 1970-01-26
      // We still validate against the full range
      if (numeric64 >= MIN_EPOCH_MILLS && numeric64 <= MAX_EPOCH_MILLS) {
        return numeric64;
      }
      *retIsNull = true;
      return 0;
    }
    default: {
      // Unsupported precision, set return null (equivalent to Flink's TableException)
      *retIsNull = true;
      return 0;
    }
  }
}

extern "C" DLLEXPORT int64_t CurrentTimestamp()
{
    auto now = std::chrono::system_clock::now();
    auto duration = now.time_since_epoch();
    int64_t epochMillis = std::chrono::duration_cast<std::chrono::milliseconds>(duration).count();
    return epochMillis;
}

extern "C" DLLEXPORT int64_t CurrentWatermark(int64_t contextPtr, bool* retIsNull)
{
    int64_t currentWatermark = GetExecutionContext(contextPtr)->GetCurrentWatermark();
    *retIsNull = currentWatermark == INT64_MIN;
    return currentWatermark;
}
}
