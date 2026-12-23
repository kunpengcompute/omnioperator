/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef OMNI_RUNTIME_SPLITREADER_H
#define OMNI_RUNTIME_SPLITREADER_H

#include "HiveConfig.h"
#include "HiveConnectorSplit.h"
#include "HiveConnectorUtil.h"
#include "PartitionVectorUtil.h"
#include "vector/vector.h"
#include "type/data_type.h"
#include "TableHandle.h"
#include "memory/memory_pool.h"
#include "memory/omni_task_memory_pool.h"  // per-task accounting pool
#include "OmniOrcPoolAdapter.h"  // ORC reader pool plumbing
#include <type/data_type.h>
#include "reader/Reader.h"
#include <iostream>
#include <chrono>
#include <sstream>
#include <iomanip>
#include <stdexcept>
#include <string_view>

namespace omniruntime::codegen {
class ScanSpec;
} // namespace omniruntime::codegen

namespace omniruntime::connector::hive {
struct HiveConnectorSplit;

class HiveTableHandle;

class HiveColumnHandle;

class HiveConfig;

class SplitReader {
public:
    SplitReader(
        const std::shared_ptr<const hive::HiveConnectorSplit> &hiveSplit_,
        const std::shared_ptr<const HiveTableHandle> &hiveTableHandle_,
        const std::unordered_map<std::string, std::shared_ptr<HiveColumnHandle>> *partitionKeys_,
        const std::shared_ptr<const HiveConfig> &hiveConfig_,
        const type::RowTypePtr &readerOutputType_,
        const std::shared_ptr<codegen::ScanSpec> &scanSpec_,
        omniruntime::mem::OmniTaskMemoryPool *taskPool = nullptr);

    static std::unique_ptr <SplitReader> create(
        const std::shared_ptr <hive::HiveConnectorSplit> &hiveSplit,
        const std::shared_ptr<const HiveTableHandle> &hiveTableHandle,
        const std::unordered_map <std::string, std::shared_ptr<HiveColumnHandle>> *partitionKeys,
        const std::shared_ptr<const HiveConfig> &hiveConfig,
        const type::RowTypePtr &readerOutputType,
        const std::shared_ptr <codegen::ScanSpec> &scanSpec,
        omniruntime::mem::OmniTaskMemoryPool *taskPool = nullptr);

    virtual ~SplitReader() = default;

    uint64_t next(vec::VectorBatch **output_, int *omniTypeId, uint64_t batchLen);

    void prepareSplit(omniruntime::type::RowTypePtr &rowType, uint64_t batchLen);

    bool emptySplit() const
    {
        return emptySplit_;
    }

    std::string toString() const;

    void createReader();

protected:
    std::shared_ptr<const HiveConnectorSplit> hiveSplit_;
    const std::shared_ptr<const HiveTableHandle> hiveTableHandle_;
    const std::unordered_map <std::string, std::shared_ptr<HiveColumnHandle>> *const partitionKeys_;
    const std::shared_ptr<const HiveConfig> hiveConfig_;
    type::RowTypePtr readerOutputType_;
    mem::MemoryPool *const pool_;
    // Per-task accounting pool threaded from TableScanOperator. Charges the
    // missing-field FlatVectors (built via CreateFlatVector(taskPool_, ...)) and
    // the partition-column ConstVectors at SplitReader.cpp:next(). A ConstVector
    // holds a single broadcast value, so its only pool-charged allocation is its
    // validity (nulls) buffer; the threaded pool makes that charge real instead of
    // silently dropping it via the no-pool bridge.
    omniruntime::mem::OmniTaskMemoryPool *const taskPool_;
    // Adapter that lets Apache ORC C++ allocate through our per-task pool.
    // MUST be declared BEFORE baseReader_ — C++ destroys members in reverse
    // declaration order, and the orc::Reader owned by baseReader_ may call
    // adapter->free() during its own destruction, so the adapter must outlive
    // baseReader_. When taskPool_ is null the adapter is still constructed but
    // its malloc/free fall back to std::malloc/free (legacy / test contexts).
    OmniOrcPoolAdapter orcPoolAdapter_;
    std::shared_ptr <codegen::ScanSpec> scanSpec_;
    std::unique_ptr <omniruntime::reader::Reader> baseReader_;
    std::unique_ptr <omniruntime::reader::RowReader> baseRowReader_;
    std::shared_ptr <ReaderOptions> baseReaderOpts_;
    bool emptySplit_;
    bool partitionFilterDiagLogged_ = false;
    omniruntime::type::RowTypePtr rowType_;
    omniruntime::type::RowTypePtr fileRowType_;

    void createRowReader(omniruntime::type::RowTypePtr &rowType, uint64_t batchLen);

    // Evaluate ScanSpec filters that land on Hive partition columns against this
    // split's partition values (Velox testFilters). False → skip the file.
    bool partitionKeysPassFilters();
    bool partitionValuePassesFilter(
        const ::common::Filter *filter, type::DataTypeId typeId, const std::string &val);

    int64_t StringToTimestamp(const std::string &timeStr)
    {
        std::tm tm = {};
        std::istringstream ss(timeStr);

        ss >> std::get_time(&tm, "%Y-%m-%d %H:%M:%S");
        if (ss.fail()) {
            throw std::runtime_error("Failed to parse time string: " + timeStr);
        }
        tm.tm_isdst = 0;

        std::time_t time = timegm(&tm);
        if (time == -1) {
            throw std::runtime_error("UTC time conversion failed");
        }
        auto tp = std::chrono::system_clock::from_time_t(time);

        auto duration = tp.time_since_epoch();
        auto micros = std::chrono::duration_cast<std::chrono::microseconds>(duration);

        return static_cast<int64_t>(micros.count());
    }

    // Convert YYYY-MM-DD to the number of days since 1970-01-01 (DATE32)
    constexpr bool isLeap(int year) {
        return (year % 4 == 0) && (year % 100 != 0 || year % 400 == 0);
    }

    // Days in each month (non-leap year)
    static constexpr int kDaysInMonth[] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };

    int32_t ParseDate32(std::string_view s) {
        if (s.size() != 10 || s[4] != '-' || s[7] != '-') {
            throw std::invalid_argument("Invalid date format: expected YYYY-MM-DD");
        }

        auto parse2 = [&](size_t i) -> int {
            return (s[i] - '0') * 10 + (s[i + 1] - '0');
        };
        int year  = (s[0] - '0') * 1000 + (s[1] - '0') * 100 + (s[2] - '0') * 10 + (s[3] - '0');
        int month = parse2(5);  // 1-based
        int day   = parse2(8);  // 1-based

        if (month < 1 || month > 12 || day < 1) {
            throw std::invalid_argument("Invalid month or day");
        }

        int maxDay = kDaysInMonth[month - 1];
        if (month == 2 && isLeap(year)) maxDay = 29;
        if (day > maxDay) {
            throw std::invalid_argument("Invalid day for month");
        }

        int32_t days = 0;
        for (int y = 1970; y < year; ++y) {
            days += isLeap(y) ? 366 : 365;
        }

        for (int m = 1; m < month; ++m) {
            days += kDaysInMonth[m - 1];
            if (m == 2 && isLeap(year)) days += 1;
        }

        days += (day - 1);

        return days;
    }

    vec::BaseVector* createNullConstVec(omniruntime::type::DataTypeId dataTypeId,
        int32_t batchRowSize) {
        vec::BaseVector *result = nullptr;
        switch (dataTypeId) {
            case omniruntime::type::OMNI_BYTE:
                result = new vec::ConstVector<int8_t>(0, dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_SHORT:
                result = new vec::ConstVector<int16_t>(0, dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_INT:
            case omniruntime::type::OMNI_DATE32:
                result = new vec::ConstVector<int32_t>(0, dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_LONG:
            case omniruntime::type::OMNI_DECIMAL64:
            case omniruntime::type::OMNI_TIMESTAMP:
            case omniruntime::type::OMNI_DATE64:
                result = new vec::ConstVector<int64_t>(0, dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_FLOAT:
                result = new vec::ConstVector<float>(0.0f, dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_DOUBLE:
                result = new vec::ConstVector<double>(0.0, dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_BOOLEAN:
                result = new vec::ConstVector<bool>(false, dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_CHAR:
            case omniruntime::type::OMNI_VARCHAR:
            case omniruntime::type::OMNI_VARBINARY:
                result = new vec::ConstVector<std::string_view>(
                    std::string_view(), dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_DECIMAL128:
                result = new vec::ConstVector<omniruntime::type::Decimal128>(
                    omniruntime::type::Decimal128(0), dataTypeId, batchRowSize, taskPool_);
                break;
            case omniruntime::type::OMNI_STRING_VIEW:
                return CreateStringViewPartitionVector(batchRowSize, nullptr);
            default:
                LogError("createNullConstVec: unsupported data type %d", dataTypeId);
                return nullptr;
        }
        result->SetNulls(0, true, batchRowSize);
        return result;
    }

    // NOTE: For VARCHAR/CHAR types, ConstVector<std::string_view> copies the value into its own
    // storage (ConstVector::MakeOwnedCopy). StringView partition columns get a flat
    // Vector<StringView> that owns its bytes. Neither depends on hiveSplit_ outliving the vector.
    vec::BaseVector* createConstPartitionVec(omniruntime::type::DataTypeId dataTypeId,
        int32_t batchRowSize, const std::string &val) {
        switch (dataTypeId) {
            case omniruntime::type::OMNI_BYTE: {
                int8_t item = static_cast<int8_t>(std::stoi(val));
                return new vec::ConstVector<int8_t>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_SHORT: {
                int16_t item = static_cast<int16_t>(std::stoi(val));
                return new vec::ConstVector<int16_t>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_INT: {
                int32_t item = std::stoi(val);
                return new vec::ConstVector<int32_t>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_DATE32: {
                int32_t item = ParseDate32(val);
                return new vec::ConstVector<int32_t>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_LONG: {
                int64_t item = std::stol(val);
                return new vec::ConstVector<int64_t>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_FLOAT: {
                float item = std::stof(val);
                return new vec::ConstVector<float>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_DOUBLE: {
                double item = std::stod(val);
                return new vec::ConstVector<double>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_BOOLEAN: {
                bool item = (val == "true" || val == "1");
                return new vec::ConstVector<bool>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_CHAR:
            case omniruntime::type::OMNI_VARCHAR:
            case omniruntime::type::OMNI_VARBINARY: {
                return new vec::ConstVector<std::string_view>(
                    std::string_view(val), dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_STRING_VIEW: {
                return CreateStringViewPartitionVector(batchRowSize, &val);
            }
            case omniruntime::type::OMNI_DECIMAL64: {
                auto decimal = omniruntime::type::Decimal128(val);
                int64_t item = static_cast<int64_t>(decimal.ToInt128());
                return new vec::ConstVector<int64_t>(item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_DECIMAL128: {
                auto item = omniruntime::type::Decimal128(val);
                return new vec::ConstVector<omniruntime::type::Decimal128>(
                    item, dataTypeId, batchRowSize, taskPool_);
            }
            case omniruntime::type::OMNI_TIMESTAMP: {
                int64_t item = StringToTimestamp(val);
                return new vec::ConstVector<int64_t>(item, dataTypeId, batchRowSize, taskPool_);
            }
            default:
                LogError("createConstPartitionVec: unsupported data type %d", dataTypeId);
                return nullptr;
        }
    }

    void setPartitionVal(vec::BaseVector *vector, int32_t index, std::string &val) {
        auto dataTypeId = vector->GetTypeId();
        switch (dataTypeId) {
            case omniruntime::type::OMNI_BYTE:{
                int8_t item = static_cast<int8_t>(std::stoi(val));
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_SHORT:{
                int16_t item = static_cast<int16_t>(std::stoi(val));
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_INT: {
                auto item = std::stoi(val);
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_DATE32: {
                auto item = ParseDate32(val);
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_LONG: {
                auto item = std::stol(val);
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_FLOAT: {
                float item = std::stof(val);
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_DOUBLE: {
                auto item = std::stod(val);
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_BOOLEAN: {
                bool item = (val == "true" || val == "1");
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_CHAR:
            case omniruntime::type::OMNI_VARCHAR:
            case omniruntime::type::OMNI_VARBINARY: {
                omniruntime::vec::VectorHelper::SetValue(vector, index, &val);
                break;
            }
            case omniruntime::type::OMNI_DECIMAL64:
            case omniruntime::type::OMNI_DECIMAL128: {
                auto item = omniruntime::type::Decimal128(val);
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            case omniruntime::type::OMNI_TIMESTAMP: {
                auto item = StringToTimestamp(val);
                omniruntime::vec::VectorHelper::SetValue(vector, index, &item);
                break;
            }
            default:
                LogError("No such data type %d", dataTypeId);
                break;
        }
    }
};

void createReader();
} // namespace hive

#endif // OMNI_RUNTIME_SPLITREADER_H
