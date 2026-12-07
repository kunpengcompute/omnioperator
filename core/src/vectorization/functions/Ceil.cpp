/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Ceil function implementation
 */

#include "Ceil.h"
#include "vector/vector.h"
#include "../VectorFunction.h"
#include "vectorization/SelectivityVector.h"
#include "type/Timestamp.h"
#include "type/date32.h"
#include "FlinkJulianDateFloor.h"
#include "vector/vector_helper.h"
#include "util/bit_util.h"
#include <cstring>
#include <string>
#include <string_view>
#include <limits>

namespace omniruntime::vectorization {
using namespace omniruntime::vec;
using namespace omniruntime::type;

namespace {
constexpr int64_t kSecondsInDay = 86400LL;

class CeilFunction : public VectorFunction {
public:
    explicit CeilFunction(bool hasTz) : hasTz_(hasTz) {}

    void Apply(std::stack<BaseVector *> &args, const DataTypePtr &outputType, BaseVector *&result,
        op::ExecutionContext *context) const override
    {
        if (args.size() < 2) {
            return;
        }

        const auto formatArg = args.top();
        args.pop();
        const auto valueArg = args.top();
        args.pop();

        // TIMESTAMP_LTZ variant: the session timezone is populated into QueryConfig
        // by the Calc operator description (description["sessionTimezone"]).
        const tz::TimeZone *tzZone = nullptr;
        if (hasTz_) {
            const std::string sessionTz = context->queryConfigRef().SessionTimezone();
            tzZone = flink_temporal::ResolveSessionTimeZone(sessionTz);
        }

        const auto size = valueArg->GetSize();

        if (result == nullptr) {
            result = VectorHelper::CreateFlatVector(outputType->GetId(), size);
        }

        const auto valueTypeId = valueArg->GetTypeId();

        const auto *valueNulls = reinterpret_cast<uint64_t *>(unsafe::UnsafeBaseVector::GetNulls(valueArg));
        auto *resultNulls = reinterpret_cast<uint64_t *>(unsafe::UnsafeBaseVector::GetNulls(result));
        auto nullsSize = BitUtil::Nbytes(size);
        memcpy(resultNulls, valueNulls, nullsSize);

        SelectivityVector rows(size);
        rows.setFromBitsNegate(valueNulls, size);

        bool formatIsConst = (formatArg->GetEncoding() == OMNI_ENCODING_CONST);
        std::string constFormat;
        DateTruncMode constLevel = DateTruncMode::TRUNC_INVALID;

        if (formatIsConst) {
            auto *constFormatVec = reinterpret_cast<ConstVector<std::string_view> *>(formatArg);
            std::string_view formatView = constFormatVec->GetConstValue();
            constFormat = std::string(formatView);
            constLevel = Date32::ParseTruncLevel(constFormat);
        }

        const auto *formatNulls = reinterpret_cast<uint64_t *>(unsafe::UnsafeBaseVector::GetNulls(formatArg));
        Vector<LargeStringContainer<std::string_view>> *formatVector = nullptr;
        if (!formatIsConst) {
            formatVector = dynamic_cast<Vector<LargeStringContainer<std::string_view>> *>(formatArg);
        }

        if (valueTypeId == OMNI_INT) {
            auto *valueVector = reinterpret_cast<Vector<int32_t> *>(valueArg);
            const auto *valueRaw = unsafe::UnsafeVector::GetRawValues(valueVector);
            auto *resultVector = reinterpret_cast<Vector<int32_t> *>(result);
            auto *resultRaw = unsafe::UnsafeVector::GetRawValues(resultVector);

            rows.applyToSelected([&](vector_size_t i) {
                if (!formatIsConst) {
                    if (formatNulls && BitUtil::IsBitSet(formatNulls, i)) {
                        result->SetNull(i);
                        return;
                    }
                }

                DateTruncMode level;
                if (formatIsConst) {
                    level = constLevel;
                } else {
                    std::string_view formatView = formatVector->GetValue(i);
                    std::string formatStr(formatView);
                    level = Date32::ParseTruncLevel(formatStr);
                }

                if (level == DateTruncMode::TRUNC_INVALID) {
                    result->SetNull(i);
                    return;
                }

                int32_t daysSinceEpoch = valueRaw[i];
                int64_t resultDays;
                if (flink_temporal::IsJulianDateFloorLevel(level)) {
                    int64_t julian = static_cast<int64_t>(daysSinceEpoch) + flink_temporal::kEpochJulian;
                    resultDays = flink_temporal::JulianDateFloor(level, julian, false);
                } else {
                    Timestamp ts = Timestamp::fromDate(daysSinceEpoch);
                    Timestamp truncated;
                    if (Timestamp::CeilTime(ts, level, truncated) != CONVERT_SUCCESS) {
                        result->SetNull(i);
                        return;
                    }
                    resultDays = truncated.getSeconds() / kSecondsInDay;
                    if (level == DateTruncMode::TRUNC_TO_DAY) {
                        resultDays += 1; // CEIL(date TO DAY)->date + 1
                    }
                }
                if (resultDays < std::numeric_limits<int32_t>::min() ||
                    resultDays > std::numeric_limits<int32_t>::max()) {
                    result->SetNull(i);
                    return;
                }
                resultRaw[i] = static_cast<int32_t>(resultDays);
                result->SetNotNull(i);
            });
        } else if (valueTypeId == OMNI_LONG) {
            auto *valueVector = reinterpret_cast<Vector<int64_t> *>(valueArg);
            const auto *valueRaw = unsafe::UnsafeVector::GetRawValues(valueVector);
            auto *resultVector = reinterpret_cast<Vector<int64_t> *>(result);
            auto *resultRaw = unsafe::UnsafeVector::GetRawValues(resultVector);

            rows.applyToSelected([&](vector_size_t i) {
                if (!formatIsConst) {
                    if (formatNulls && BitUtil::IsBitSet(formatNulls, i)) {
                        result->SetNull(i);
                        return;
                    }
                }

                DateTruncMode level;
                if (formatIsConst) {
                    level = constLevel;
                } else {
                    std::string_view formatView = formatVector->GetValue(i);
                    std::string formatStr(formatView);
                    level = Date32::ParseTruncLevel(formatStr);
                }

                if (level == DateTruncMode::TRUNC_INVALID) {
                    result->SetNull(i);
                    return;
                }

                int64_t millis = valueRaw[i];
                if (hasTz_ && flink_temporal::IsTzAwareLevel(level)) {
                    // TIMESTAMP_LTZ: shift to session-local wall clock, ceil, shift back.
                    resultRaw[i] = flink_temporal::TzTimestampFloorCeil(level, millis, false, tzZone);
                    result->SetNotNull(i);
                } else if (flink_temporal::IsJulianDateFloorLevel(level)) {
                    int64_t date = millis / flink_temporal::kMillisPerDay;
                    int64_t julian = date + flink_temporal::kEpochJulian;
                    resultRaw[i] = flink_temporal::JulianDateFloor(level, julian, false) *
                        flink_temporal::kMillisPerDay;
                    result->SetNotNull(i);
                } else {
                    Timestamp ts = Timestamp::fromMillis(millis);
                    Timestamp truncated;
                    if (Timestamp::CeilTime(ts, level, truncated) == CONVERT_SUCCESS) {
                        resultRaw[i] = truncated.toMillis();
                        result->SetNotNull(i);
                    } else {
                        result->SetNull(i);
                    }
                }
            });
        }

        delete formatArg;
        delete valueArg;
    }

private:
    const bool hasTz_;
};
} // namespace

void RegisterCeilFunction(const std::string &name)
{
    auto ceilFunction = std::make_shared<CeilFunction>(false);
    VectorFunction::RegisterVectorFunction(name, {OMNI_LONG, OMNI_VARCHAR}, OMNI_LONG, ceilFunction);
    VectorFunction::RegisterVectorFunction(name, {OMNI_INT, OMNI_VARCHAR}, OMNI_INT, ceilFunction);
}

void RegisterCeilWithTzFunction(const std::string &name)
{
    // TIMESTAMP_LTZ variant: value ceiled in the session timezone (read from
    // QueryConfig), matching Flink DateTimeUtils.timestampCeil.
    auto ceilFunction = std::make_shared<CeilFunction>(true);
    VectorFunction::RegisterVectorFunction(name, {OMNI_LONG, OMNI_VARCHAR}, OMNI_LONG, ceilFunction);
}
}
