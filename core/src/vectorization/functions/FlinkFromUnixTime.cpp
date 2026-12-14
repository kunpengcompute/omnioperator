/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink FROM_UNIXTIME with session time zone and locale week rules.
 */

#include "FlinkFromUnixTime.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>
#include <unicode/gregocal.h>

#include "DateTimeZoneConversion.h"
#include "FromUnixTime.h"
#include "SparkDateTimeFormat.h"
#include "util/config/QueryConfig.h"
#include "vector/vector_helper.h"

namespace omniruntime::vectorization {
using namespace omniruntime::type;
using namespace omniruntime::vec;

namespace {
bool SetWeekFields(datetime::CalendarTime &local, int64_t seconds, int firstDay, int minimalDays)
{
    // The session zone offset is already included in the local calendar time.
    UErrorCode status = U_ZERO_ERROR;
    thread_local icu::GregorianCalendar calendar(*icu::TimeZone::getGMT(), icu::Locale::getUS(), status);
    calendar.setFirstDayOfWeek(static_cast<UCalendarDaysOfWeek>(firstDay));
    calendar.setMinimalDaysInFirstWeek(minimalDays);
    calendar.setTime((static_cast<UDate>(seconds) + local.offsetSeconds) * 1000, status);
    local.weekYear = calendar.get(UCAL_YEAR_WOY, status);
    local.weekOfYear = calendar.get(UCAL_WEEK_OF_YEAR, status);
    return U_SUCCESS(status);
}

class FlinkFromUnixTimeFunction : public VectorFunction {
public:
    explicit FlinkFromUnixTimeFunction(bool hasWeekRules) : hasWeekRules_(hasWeekRules) {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &, BaseVector *&result,
        op::ExecutionContext *context) const override
    {
        OMNI_CHECK(args.size() >= (hasWeekRules_ ? 5u : 3u), "Missing flink_from_unixtime arguments");
        auto pop = [&args]() {
            std::unique_ptr<BaseVector> value(args.top());
            args.pop();
            return value;
        };
        auto minimalDays = hasWeekRules_ ? pop() : nullptr;
        auto firstDay = hasWeekRules_ ? pop() : nullptr;
        auto zone = pop();
        auto pattern = pop();
        auto seconds = pop();
        if (result == nullptr) {
            result = VectorHelper::CreateFlatVector(OMNI_VARCHAR, seconds->GetSize());
        }
        auto *output = static_cast<Vector<LargeStringContainer<std::string_view>> *>(result);
        const auto &config = context->queryConfigRef();
        const std::string sessionZone = config.AdjustTimestampToTimezone() ? config.SessionTimezone() : "";
        std::optional<std::string_view> lastPattern;
        std::optional<std::string_view> lastZone;
        datetime::CompiledFormatPattern format;
        datetime::ResolvedTimeZone timeZone;
        datetime::UtcToLocalState zoneState;
        std::vector<char> buffer(64);
        for (int32_t row = 0; row < seconds->GetSize(); ++row) {
            if (seconds->IsNull(row) || pattern->IsNull(row)) {
                output->SetNull(row);
                continue;
            }
            auto patternValue = VectorHelper::GetStringValueFromVector(pattern.get(), row);
            if (lastPattern != patternValue) {
                format = datetime::CompileFormatPattern(
                    patternValue, datetime::FormatterKind::FLINK_FROM_UNIXTIME, false);
                buffer.resize(std::max(buffer.size(), format.maxResultSize));
                lastPattern = patternValue;
            }
            auto zoneId = zone->IsNull(row) ? std::string_view{} :
                VectorHelper::GetStringValueFromVector(zone.get(), row);
            if (zoneId.empty()) {
                zoneId = sessionZone;
            }
            if (lastZone != zoneId) {
                timeZone = datetime::ResolveTimeZone(zoneId, false);
                lastZone = zoneId;
            }
            const auto epochSeconds = VectorHelper::GetValueFromVector<int64_t>(seconds.get(), row);
            const auto ts = ConvertUnixSecondsToSparkTimestamp(epochSeconds);
            datetime::CalendarTime local;
            if (!datetime::ToCalendar(
                ts.seconds, ts.microsOfSecond, timeZone, local, format.requiresZoneName, &zoneState)) {
                output->SetNull(row);
                continue;
            }
            if (format.requiresWeekFields) {
                // The older three-argument signature has Sunday/one-day week rules.
                const int start = firstDay ? VectorHelper::GetValueFromVector<int32_t>(firstDay.get(), row) : 1;
                const int minimum = minimalDays ? VectorHelper::GetValueFromVector<int32_t>(minimalDays.get(), row) : 1;
                if (!SetWeekFields(local, ts.seconds, start, minimum)) {
                    output->SetNull(row);
                    continue;
                }
            }
            const auto length = datetime::FormatDateTimeToBuffer(local, timeZone, format, buffer.data(), buffer.size());
            if (length == 0) {
                output->SetNull(row);
                continue;
            }
            if (length < 0) {
                output->SetValue(row, datetime::FormatDateTime(local, timeZone, format));
            } else {
                output->SetValue(row, std::string_view(buffer.data(), length));
            }
            output->SetNotNull(row);
        }
    }

private:
    const bool hasWeekRules_;
};
} // namespace

void RegisterFlinkFromUnixTimeFunction(const std::string &name)
{
    VectorFunction::RegisterVectorFunction(name, {OMNI_LONG, OMNI_VARCHAR, OMNI_VARCHAR}, OMNI_VARCHAR,
        std::make_shared<FlinkFromUnixTimeFunction>(false));
    VectorFunction::RegisterVectorFunction(name, {OMNI_LONG, OMNI_VARCHAR, OMNI_VARCHAR, OMNI_INT, OMNI_INT},
        OMNI_VARCHAR, std::make_shared<FlinkFromUnixTimeFunction>(true));
}
} // namespace omniruntime::vectorization
