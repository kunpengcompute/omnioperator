/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <ctime>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

#include "DatetimeIntervalDetail.h"
#include "Sequence.h"
#include "type/tzdb/tzdb_list.h"
#include "vector/array_vector.h"
#include "vector/row_vector.h"
#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {
namespace {
using namespace omniruntime::type;
using namespace omniruntime::vec;
using omniruntime::op::ExecutionContext;

using Wide = __int128;
constexpr int64_t MICROS_SECOND = 1000000;
constexpr int64_t MICROS_DAY = type::SECOND_OF_DAY * MICROS_SECOND;
constexpr int64_t MAX_LENGTH = std::numeric_limits<int32_t>::max() - 15;

int64_t CheckedLong(Wide value)
{
    if (value < std::numeric_limits<int64_t>::min() || value > std::numeric_limits<int64_t>::max()) {
        throw std::overflow_error("sequence timestamp or length overflow");
    }
    return static_cast<int64_t>(value);
}

template <int64_t Divisor>
int64_t FloorDiv(Wide value)
{
    static_assert(Divisor > 0);
    return CheckedLong(value / Divisor - (value % Divisor < 0));
}

int32_t SparkSequenceLength(int64_t start, int64_t stop, int64_t step)
{
    if (start == stop) {
        return 1;
    }
    if (step == 0 || ((stop > start) != (step > 0))) {
        throw std::invalid_argument("Illegal sequence boundaries: " + std::to_string(start) + " to " +
            std::to_string(stop) + " by " + std::to_string(step));
    }
    const Wide delta = static_cast<Wide>(stop) - start;
    const Wide count = 1 + delta / step;
    if (count > MAX_LENGTH) {
        throw std::length_error("sequence exceeds maximum array length");
    }
    // Spark 3.5.2 also rejects subtraction overflow when the quotient fits.
    CheckedLong(delta);
    return static_cast<int32_t>(count);
}

// Gluten uses Spark's ZoneId to pass fixed offsets as seconds. Named zones use the existing tzdb.
class CalendarZone {
public:
    explicit CalendarZone(std::string_view id) : id_(id)
    {
        if (id == "Z" || id == "UTC" || id == "GMT" || id == "UT") {
            return;
        }
        constexpr std::string_view offsetPrefix = "offset:";
        if (id.rfind(offsetPrefix, 0) == 0) {
            id.remove_prefix(offsetPrefix.size());
            const auto end = id.data() + id.size();
            const auto parsed = std::from_chars(id.data(), end, fixedOffset_);
            if (parsed.ec != std::errc() || parsed.ptr != end || fixedOffset_ < -18 * 3600 ||
                fixedOffset_ > 18 * 3600) {
                throw std::invalid_argument("Invalid sequence time zone offset");
            }
            return;
        }
        rules_ = tzdb::locate_zone(id);
    }

    bool Matches(std::string_view id) const
    {
        return id_ == id;
    }

    int64_t Offset(Wide instant) const
    {
        if (!rules_) {
            return fixedOffset_;
        }
        return rules_->get_info(date::sys_seconds{std::chrono::seconds{FloorDiv<MICROS_SECOND>(instant)}})
            .offset.count();
    }

    Wide Instant(Wide local, int64_t preferred, bool startOfDay = false) const
    {
        if (!rules_) {
            return local - fixedOffset_ * MICROS_SECOND;
        }
        const auto info = rules_->get_info(date::local_seconds{std::chrono::seconds{FloorDiv<MICROS_SECOND>(local)}});
        // LocalDate.atStartOfDay picks the instant of transition in a gap.
        // ZonedDateTime.plusDays/plusMonths shifts a nonexistent time by the gap
        // and retains the previous offset in an overlap when it is still valid.
        if (info.result == tzdb::local_info::nonexistent && startOfDay) {
            return static_cast<Wide>(info.second.begin.time_since_epoch().count()) * MICROS_SECOND;
        }
        const auto offset = info.result == tzdb::local_info::ambiguous && !startOfDay &&
            info.second.offset.count() == preferred ? info.second.offset : info.first.offset;
        return local - offset.count() * MICROS_SECOND;
    }

private:
    std::string_view id_;
    const tzdb::time_zone *rules_ = nullptr;
    int64_t fixedOffset_ = 0;
};

// Month addition clamps the original day of month to the new month's last day.
int64_t MonthAdjustedDay(int64_t epochDay, int32_t months)
{
    std::tm calendar{};
    if (!Timestamp::epochToCalendarUtc(CheckedLong(static_cast<Wide>(epochDay) * type::SECOND_OF_DAY), calendar)) {
        throw std::overflow_error("sequence calendar date out of range");
    }
    const int64_t monthIndex = static_cast<int64_t>(calendar.tm_mon) + months;
    const int64_t yearOffset = FloorDiv<12>(monthIndex);
    const int year = static_cast<int>(calendar.tm_year + type::TM_YEAR_BASE + yearOffset);
    const int month = static_cast<int>(monthIndex - yearOffset * 12 + 1);
    const int day = std::min(calendar.tm_mday, detail::LastDayOfMonth(year, month));
    int64_t result = 0;
    if (!type::Date32::DaysSinceEpochFromDate(year, month, day, result)) {
        throw std::overflow_error("sequence calendar date out of range");
    }
    return result;
}

Wide AddCalendar(Wide instant, int32_t amount, bool addMonths, const CalendarZone &zone)
{
    if (amount == 0) {
        return instant;
    }
    const auto offset = zone.Offset(instant);
    const Wide local = instant + offset * MICROS_SECOND;
    Wide shift = amount;
    if (addMonths) {
        const auto epochDay = FloorDiv<MICROS_DAY>(local);
        shift = MonthAdjustedDay(epochDay, amount) - epochDay;
    }
    return zone.Instant(local + shift * MICROS_DAY, offset);
}

// A null destination sizes this row. Otherwise write into the preallocated array.
template <typename T>
int32_t EvaluateTemporalSequence(int64_t start, int64_t stop, int32_t months, int32_t days, int64_t micros,
    bool defaultStep, std::string_view zone, std::optional<CalendarZone> &cachedZone, T *values)
{
    constexpr bool date = std::is_same_v<T, int32_t>;
    if (defaultStep) {
        days = start <= stop ? 1 : -1;
        months = 0;
        micros = 0;
    }
    if (date && months == 0 && days == 0) {
        throw std::invalid_argument("sequence step must be of day granularity if start and end values are dates");
    }
    if (months == 0 && (date ? micros == 0 : days == 0)) {
        const int64_t step = date ? days : micros;
        const int32_t count = SparkSequenceLength(start, stop, step);
        if (values) {
            for (int32_t i = 0; i < count; ++i) {
                values[i] = static_cast<T>(static_cast<Wide>(start) + static_cast<Wide>(i) * step);
            }
        }
        return count;
    }

    if (!cachedZone || !cachedZone->Matches(zone)) {
        cachedZone.emplace(zone);
    }
    const auto &clock = *cachedZone;
    if (date) {
        start = CheckedLong(clock.Instant(static_cast<Wide>(start) * MICROS_DAY, 0, true));
        stop = CheckedLong(clock.Instant(static_cast<Wide>(stop) * MICROS_DAY, 0, true));
    }
    // Spark uses 28 days per month only to size and validate the range.
    const uint64_t estimate = static_cast<uint64_t>(months) * 28 * MICROS_DAY +
        static_cast<uint64_t>(days) * MICROS_DAY + static_cast<uint64_t>(micros);
    const int64_t estimatedStep = detail::Int64FromBits(estimate);
    SparkSequenceLength(start, stop, estimatedStep);
    const int64_t sign = estimatedStep > 0 ? 1 : -1;
    const int64_t exclusiveStop = detail::AddInt64Wrapping(stop, sign);
    int64_t current = start;
    int32_t count = 0;
    while ((current < exclusiveStop) != (sign < 0)) {
        if (count == MAX_LENGTH) {
            throw std::length_error("sequence exceeds maximum array length");
        }
        if (values) {
            values[count] = static_cast<T>(date ?
                FloorDiv<MICROS_DAY>(static_cast<Wide>(current) + clock.Offset(current) * MICROS_SECOND) : current);
        }
        const int64_t i = ++count;
        // Always anchor at start; iterative addition would drift after February.
        auto next = AddCalendar(start, detail::Int32FromBits(static_cast<uint32_t>(i) * months), true, clock);
        next = AddCalendar(next, detail::Int32FromBits(static_cast<uint32_t>(i) * days), false, clock);
        const auto elapsed = detail::Int64FromBits(static_cast<uint64_t>(i) * micros);
        current = CheckedLong(next + elapsed);
    }
    return count;
}

// The existing NULL bitmap rounds the signed child length up to a byte.
constexpr int32_t MAX_BATCH_ELEMENTS = std::numeric_limits<int32_t>::max() - 7;

bool IsInputNull(BaseVector *v, int32_t row)
{
    return !v || v->IsNull(v->GetEncoding() == OMNI_ENCODING_CONST && v->GetSize() <= 1 ? 0 : row);
}

// The evaluator shares its stack with sibling expressions. Pop only this call's arguments.
class SequenceArguments {
public:
    SequenceArguments(std::stack<BaseVector *> &stack, size_t count) : count_(count)
    {
        if (stack.size() < count) {
            OMNI_THROW("Sequence error:", "Too few operands on the evaluation stack");
        }
        for (size_t i = count; i > 0; --i) {
            args_[i - 1].reset(stack.top());
            stack.pop();
        }
        if (count == 4 && args_[2] && args_[2]->GetTypeId() == OMNI_ROW) {
            auto *interval = dynamic_cast<RowVector *>(args_[2].get());
            if (!interval) {
                OMNI_THROW("Sequence error:", "Invalid CalendarInterval vector");
            }
            if (interval->ChildSize() != 3) {
                OMNI_THROW("Sequence error:", "Expected three CalendarInterval fields");
            }
            const std::array<DataTypeId, 3> types{OMNI_INT, OMNI_INT, OMNI_LONG};
            for (size_t i = 0; i < calendar_.size(); ++i) {
                calendar_[i] = interval->ChildAt(i).get();
                if (!calendar_[i] || calendar_[i]->GetTypeId() != types[i]) {
                    OMNI_THROW("Sequence error:", "Expected CalendarInterval fields (int, int, bigint)");
                }
            }
        }
    }

    BaseVector *operator[](size_t i) const { return args_[i].get(); }
    BaseVector *CalendarPart(size_t i) const { return calendar_[i]; }

    bool IsNull(int32_t row) const
    {
        for (size_t i = 0; i < count_; ++i) {
            if (IsInputNull(args_[i].get(), row)) {
                return true;
            }
        }
        return calendar_[0] && (IsInputNull(calendar_[0], row) || IsInputNull(calendar_[1], row) ||
            IsInputNull(calendar_[2], row));
    }
private:
    std::array<std::unique_ptr<BaseVector>, 4> args_;
    std::array<BaseVector *, 3> calendar_{};
    size_t count_;
};

// Size all rows before allocating the flat child. Null rows occupy no child elements.
template <typename T, typename EvaluateRow>
BaseVector *BuildSequenceArray(const SequenceArguments &args, const DataTypePtr &outputType, int32_t rows,
    EvaluateRow evaluate)
{
    auto array = std::make_unique<ArrayVector>(rows);
    int64_t total = 0;
    for (int32_t row = 0; row < rows; ++row) {
        if (args.IsNull(row)) {
            array->SetNull(row);
            continue;
        }
        const int32_t length = evaluate(row, nullptr);
        total += length;
        if (total > MAX_BATCH_ELEMENTS) {
            OMNI_THROW("Sequence error:", "Array elements exceed the maximum Omni vector size");
        }
        array->SetSize(row, length);
    }
    const auto childType = static_cast<const ArrayType &>(*outputType).ElementType()->GetId();
    auto child = std::make_shared<Vector<T>>(static_cast<int32_t>(total), childType);
    for (int32_t row = 0; row < rows; ++row) {
        if (array->GetSize(row) > 0) {
            evaluate(row, child->GetValuesBuffer() + array->GetOffset(row));
        }
    }
    array->SetElementVector(child);
    return array.release();
}

template <typename T>
class IntegralSequence final : public VectorFunction {
public:
    explicit IntegralSequence(size_t arity) : arity_(arity) {}

    void Apply(std::stack<BaseVector *> &stack, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        SequenceArguments args(stack, arity_);
        result = BuildSequenceArray<T>(args, outputType, context->GetResultRowSize(), [&](int32_t row, T *values) {
            const int64_t start = VectorHelper::GetValueFromVector<T>(args[0], row);
            const int64_t stop = VectorHelper::GetValueFromVector<T>(args[1], row);
            const int64_t step = arity_ == 3 ? VectorHelper::GetValueFromVector<T>(args[2], row) :
                (start <= stop ? 1 : -1);
            const int32_t length = SparkSequenceLength(start, stop, step);
            if (values) {
                for (int32_t i = 0; i < length; ++i) {
                    values[i] = static_cast<T>(start + static_cast<Wide>(step) * i);
                }
            }
            return length;
        });
    }
private:
    size_t arity_;
};

template <typename T>
class TemporalSequence final : public VectorFunction {
public:
    TemporalSequence(size_t arity, DataTypeId intervalType)
        : arity_(arity), intervalType_(intervalType) {}

    void Apply(std::stack<BaseVector *> &stack, const DataTypePtr &outputType, BaseVector *&result,
        ExecutionContext *context) const override
    {
        SequenceArguments args(stack, arity_);
        std::optional<CalendarZone> cachedZone;
        result = BuildSequenceArray<T>(args, outputType, context->GetResultRowSize(), [&](int32_t row, T *values) {
            int32_t months = 0;
            int32_t days = 0;
            int64_t micros = 0;
            if (args.CalendarPart(0)) {
                months = VectorHelper::GetValueFromVector<int32_t>(args.CalendarPart(0), row);
                days = VectorHelper::GetValueFromVector<int32_t>(args.CalendarPart(1), row);
                micros = VectorHelper::GetValueFromVector<int64_t>(args.CalendarPart(2), row);
            } else if (intervalType_ == OMNI_INT || intervalType_ == OMNI_INTERVAL_MONTHS) {
                months = VectorHelper::GetValueFromVector<int32_t>(args[2], row);
            } else if (intervalType_ == OMNI_LONG || intervalType_ == OMNI_INTERVAL_DAY_TIME) {
                const auto duration = VectorHelper::GetValueFromVector<int64_t>(args[2], row);
                days = static_cast<int32_t>(duration / MICROS_DAY);
                micros = duration % MICROS_DAY;
            }
            const auto zone = VectorHelper::GetStringValueFromVector(args[arity_ - 1], row);
            const int64_t start = VectorHelper::GetValueFromVector<T>(args[0], row);
            const int64_t stop = VectorHelper::GetValueFromVector<T>(args[1], row);
            return EvaluateTemporalSequence(start, stop, months, days, micros, arity_ == 3, zone, cachedZone, values);
        });
    }
private:
    size_t arity_;
    DataTypeId intervalType_;
};

} // namespace

std::shared_ptr<VectorFunction> MakeSequenceFunction(DataTypeId endpointType, size_t arity, DataTypeId step)
{
    switch (endpointType) {
        case OMNI_BYTE:
            return std::make_shared<IntegralSequence<int8_t>>(arity);
        case OMNI_SHORT:
            return std::make_shared<IntegralSequence<int16_t>>(arity);
        case OMNI_INT:
            return std::make_shared<IntegralSequence<int32_t>>(arity);
        case OMNI_LONG:
            return std::make_shared<IntegralSequence<int64_t>>(arity);
        case OMNI_DATE32:
            return std::make_shared<TemporalSequence<int32_t>>(arity, step);
        case OMNI_TIMESTAMP:
            return std::make_shared<TemporalSequence<int64_t>>(arity, step);
        default:
            throw std::invalid_argument("Unsupported sequence endpoint type");
    }
}
} // namespace omniruntime::vectorization
