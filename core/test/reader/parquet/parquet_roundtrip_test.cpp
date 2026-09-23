/**
 * Copyright (C) 2023-2023. Huawei Technologies Co., Ltd. All rights reserved.
 * Licensed to the Apache Software Foundation (ASF) under one
 * or more contributor license agreements.  See the NOTICE file
 * distributed with this work for additional information
 * regarding copyright ownership.  The ASF licenses this file
 * to you under the Apache License, Version 2.0 (the
 * "License"); you may not use this file except in compliance
 * with the License.  You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <arrow/array.h>
#include <arrow/builder.h>
#include <arrow/io/memory.h>
#include <arrow/table.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>
#include <parquet/file_reader.h>
#include <parquet/properties.h>

#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "reader/common/TimeRebaseInfo.h"
#include "reader/parquet/ParquetTypedRecordReader.h"

using omniruntime::reader::MakeRecordReader;
using omniruntime::vec::LargeStringContainer;
using omniruntime::vec::Vector;

namespace {

constexpr int kNumRows = 2048;
constexpr uint32_t kRngSeed = 20260814u;

enum class NullPattern { Required, OptionalNoNulls, RandomNulls, ConsecutiveNullRuns };
enum class EncodeMode { PlainV1, DictV1, PlainV2 };

const char *PatternName(NullPattern p) {
    switch (p) {
        case NullPattern::Required:
            return "required";
        case NullPattern::OptionalNoNulls:
            return "optional_no_nulls";
        case NullPattern::RandomNulls:
            return "random_nulls";
        case NullPattern::ConsecutiveNullRuns:
            return "consecutive_null_runs";
    }
    return "?";
}

const char *EncodeName(EncodeMode m) {
    switch (m) {
        case EncodeMode::PlainV1:
            return "plain_v1";
        case EncodeMode::DictV1:
            return "dict_v1";
        case EncodeMode::PlainV2:
            return "plain_v2";
    }
    return "?";
}

std::vector<uint8_t> MakeNullMask(int n, NullPattern pattern) {
    std::vector<uint8_t> mask(static_cast<size_t>(n), 0);
    if (pattern == NullPattern::Required || pattern == NullPattern::OptionalNoNulls) {
        return mask;
    }
    if (pattern == NullPattern::RandomNulls) {
        std::mt19937 rng(kRngSeed);
        for (int i = 0; i < n; ++i) {
            mask[static_cast<size_t>(i)] = (rng() % 100u) < 35u ? 1 : 0;
        }
        return mask;
    }
    for (int i = 0; i < n; ++i) {
        mask[static_cast<size_t>(i)] = ((i % 256) < 192) ? 1 : 0;
    }
    return mask;
}

std::shared_ptr<parquet::WriterProperties> MakeProps(EncodeMode mode) {
    auto b = parquet::WriterProperties::Builder();
    if (mode == EncodeMode::PlainV2) {
        b.version(parquet::ParquetVersion::PARQUET_2_6);
        b.data_page_version(parquet::ParquetDataPageVersion::V2);
        b.disable_dictionary();
        b.encoding(parquet::Encoding::PLAIN);
    } else if (mode == EncodeMode::DictV1) {
        b.data_page_version(parquet::ParquetDataPageVersion::V1);
        b.enable_dictionary();
        b.encoding(parquet::Encoding::PLAIN);
    } else {
        b.data_page_version(parquet::ParquetDataPageVersion::V1);
        b.disable_dictionary();
        b.encoding(parquet::Encoding::PLAIN);
    }
    return b.build();
}

std::shared_ptr<arrow::Buffer> WriteTableBuf(const std::shared_ptr<arrow::Field> &field,
        const std::shared_ptr<arrow::Array> &array, EncodeMode mode) {
    auto table = arrow::Table::Make(arrow::schema({field}), {array});
    auto sink = arrow::io::BufferOutputStream::Create().ValueOrDie();
    auto st = parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), sink, array->length(), MakeProps(mode));
    EXPECT_TRUE(st.ok()) << st.ToString();
    return sink->Finish().ValueOrDie();
}

struct OpenedColumn {
    std::shared_ptr<parquet::ParquetFileReader> file;
    std::shared_ptr<omniruntime::reader::OmniRecordReader> rec;
    int64_t num_rows = 0;
};

OpenedColumn OpenColumn(const std::shared_ptr<arrow::Buffer> &buf, const std::shared_ptr<arrow::DataType> &type,
        common::TimeRebaseInfo *rebase) {
    OpenedColumn opened;
    opened.file = parquet::ParquetFileReader::Open(std::make_shared<arrow::io::BufferReader>(buf));
    EXPECT_EQ(opened.file->metadata()->num_row_groups(), 1);
    auto rg = opened.file->RowGroup(0);
    auto page_reader = rg->GetColumnPageReader(0);
    const auto *descr = opened.file->metadata()->schema()->Column(0);
    ::parquet::internal::LevelInfo info;
    info.def_level = descr->max_definition_level();
    info.rep_level = descr->max_repetition_level();
    info.repeated_ancestor_def_level = 0;
    opened.num_rows = opened.file->metadata()->num_rows();
    opened.rec = MakeRecordReader(descr, info, arrow::default_memory_pool(), false, type, rebase);
    opened.rec->SetPageReader(std::move(page_reader));
    return opened;
}

template <typename Builder, typename CType>
std::shared_ptr<arrow::Array> FinishArray(Builder &builder, const std::vector<CType> &values,
        const std::vector<uint8_t> &nulls) {
    for (size_t i = 0; i < values.size(); ++i) {
        if (i < nulls.size() && nulls[i]) {
            EXPECT_TRUE(builder.AppendNull().ok());
        } else {
            EXPECT_TRUE(builder.Append(values[i]).ok());
        }
    }
    std::shared_ptr<arrow::Array> array;
    EXPECT_TRUE(builder.Finish(&array).ok());
    return array;
}

template <typename Builder, typename CType>
std::shared_ptr<arrow::Array> BuildFixed(const std::vector<CType> &values, const std::vector<uint8_t> &nulls) {
    Builder builder;
    return FinishArray(builder, values, nulls);
}

template <typename CType, typename VecType>
void CheckVector(omniruntime::vec::BaseVector *base, const std::vector<CType> &values,
        const std::vector<uint8_t> &nulls) {
    auto *vec = dynamic_cast<VecType *>(base);
    ASSERT_NE(vec, nullptr);
    ASSERT_EQ(vec->GetSize(), static_cast<int32_t>(values.size()));
    for (size_t i = 0; i < values.size(); ++i) {
        const bool expect_null = i < nulls.size() && nulls[i];
        if (expect_null) {
            EXPECT_TRUE(vec->IsNull(static_cast<int32_t>(i))) << "row " << i;
        } else {
            EXPECT_FALSE(vec->IsNull(static_cast<int32_t>(i))) << "row " << i;
            if constexpr (std::is_same_v<CType, std::string>) {
                EXPECT_EQ(std::string(vec->GetValue(static_cast<int32_t>(i))), values[i]) << "row " << i;
            } else {
                EXPECT_EQ(vec->GetValue(static_cast<int32_t>(i)), values[i]) << "row " << i;
            }
        }
    }
    delete vec;
}

common::TimeRebaseInfo IdentityRebase() {
    std::unique_ptr<common::JulianGregorianRebase> ts;
    std::unique_ptr<common::JulianGregorianRebase> i96;
    return common::TimeRebaseInfo(ts, common::MODE_CORRECTED, i96, common::MODE_CORRECTED, 0);
}

template <typename CType, typename MakeArray, typename Checker>
void RoundTripColumn(const char *type_name, const std::shared_ptr<arrow::DataType> &arrow_type,
        const std::vector<CType> &values, NullPattern pattern, EncodeMode mode, MakeArray &&make_array,
        Checker &&check, common::TimeRebaseInfo *rebase = nullptr) {
    SCOPED_TRACE(std::string(type_name) + "/" + PatternName(pattern) + "/" + EncodeName(mode));
    const auto nulls = MakeNullMask(static_cast<int>(values.size()), pattern);
    auto field = arrow::field("c", arrow_type, pattern != NullPattern::Required);
    auto array = make_array(values, nulls);
    auto buf = WriteTableBuf(field, array, mode);
    auto opened = OpenColumn(buf, arrow_type, rebase);
    ASSERT_EQ(opened.num_rows, static_cast<int64_t>(values.size()));
    opened.rec->Reserve(opened.num_rows);
    ASSERT_EQ(opened.rec->ReadRecords(opened.num_rows), opened.num_rows);
    check(opened.rec->GetBaseVec(), values, nulls);
}

const std::vector<NullPattern> kPatterns = {NullPattern::Required, NullPattern::OptionalNoNulls,
        NullPattern::RandomNulls, NullPattern::ConsecutiveNullRuns};

std::vector<EncodeMode> ModesForType(bool allow_dict) {
    if (allow_dict) {
        return {EncodeMode::PlainV1, EncodeMode::DictV1, EncodeMode::PlainV2};
    }
    return {EncodeMode::PlainV1, EncodeMode::PlainV2};
}

template <typename Fn>
void ForEachPatternAndMode(bool allow_dict, Fn &&fn) {
    for (auto pattern : kPatterns) {
        for (auto mode : ModesForType(allow_dict)) {
            fn(pattern, mode);
        }
    }
}

template <typename T, typename Fill>
std::vector<T> MakeValues(Fill fill) {
    std::vector<T> values(static_cast<size_t>(kNumRows));
    for (int i = 0; i < kNumRows; ++i) {
        values[static_cast<size_t>(i)] = static_cast<T>(fill(i));
    }
    return values;
}

template <typename Builder, typename CType, typename VecType, typename Fill>
void RunFixedRoundTrips(const char *type_name, const std::shared_ptr<arrow::DataType> &arrow_type, Fill fill,
        bool allow_dict = true) {
    const auto values = MakeValues<CType>(fill);
    ForEachPatternAndMode(allow_dict, [&](NullPattern pattern, EncodeMode mode) {
        RoundTripColumn(type_name, arrow_type, values, pattern, mode,
                [](const std::vector<CType> &v, const std::vector<uint8_t> &n) {
                    return BuildFixed<Builder, CType>(v, n);
                },
                CheckVector<CType, VecType>);
    });
}

template <typename Fill>
void RunStringLikeRoundTrips(const char *type_name, const std::shared_ptr<arrow::DataType> &arrow_type, bool binary,
        Fill fill) {
    const auto values = MakeValues<std::string>(fill);
    ForEachPatternAndMode(true, [&](NullPattern pattern, EncodeMode mode) {
        RoundTripColumn(type_name, arrow_type, values, pattern, mode,
                [binary](const std::vector<std::string> &v, const std::vector<uint8_t> &n) {
                    if (binary) {
                        return BuildFixed<arrow::BinaryBuilder, std::string>(v, n);
                    }
                    return BuildFixed<arrow::StringBuilder, std::string>(v, n);
                },
                CheckVector<std::string, Vector<LargeStringContainer<std::string_view>>>);
    });
}

void RunTimestampRoundTrips() {
    const auto values = MakeValues<int64_t>([](int i) {
        return 1'600'000'000'000'000LL + static_cast<int64_t>(i % 64) * 1'000'000LL;
    });
    auto ts_type = arrow::timestamp(arrow::TimeUnit::MICRO);
    ForEachPatternAndMode(true, [&](NullPattern pattern, EncodeMode mode) {
        auto rebase = IdentityRebase();
        RoundTripColumn("timestamp_us", ts_type, values, pattern, mode,
                [&](const std::vector<int64_t> &v, const std::vector<uint8_t> &n) {
                    arrow::TimestampBuilder builder(ts_type, arrow::default_memory_pool());
                    return FinishArray(builder, v, n);
                },
                CheckVector<int64_t, Vector<int64_t>>, &rebase);
    });
}

}  // namespace

TEST(ParquetRoundTrip, Bool) {
    RunFixedRoundTrips<arrow::BooleanBuilder, bool, Vector<bool>>(
            "bool", arrow::boolean(), [](int i) { return (i % 3) == 0; }, /*allow_dict=*/false);
}

TEST(ParquetRoundTrip, Int8) {
    RunFixedRoundTrips<arrow::Int8Builder, int8_t, Vector<int8_t>>(
            "int8", arrow::int8(), [](int i) { return static_cast<int8_t>((i % 64) - 32); });
}

TEST(ParquetRoundTrip, Int16) {
    RunFixedRoundTrips<arrow::Int16Builder, int16_t, Vector<int16_t>>(
            "int16", arrow::int16(), [](int i) { return static_cast<int16_t>((i % 128) * 17 - 200); });
}

TEST(ParquetRoundTrip, Int32) {
    RunFixedRoundTrips<arrow::Int32Builder, int32_t, Vector<int32_t>>(
            "int32", arrow::int32(), [](int i) { return (i / 8) % 64; });
}

TEST(ParquetRoundTrip, Int64) {
    RunFixedRoundTrips<arrow::Int64Builder, int64_t, Vector<int64_t>>(
            "int64", arrow::int64(), [](int i) { return static_cast<int64_t>((i % 64) * 1000000007LL); });
}

TEST(ParquetRoundTrip, Float) {
    RunFixedRoundTrips<arrow::FloatBuilder, float, Vector<float>>(
            "float", arrow::float32(), [](int i) { return static_cast<float>(i % 32) * 0.5f; });
}

TEST(ParquetRoundTrip, Double) {
    RunFixedRoundTrips<arrow::DoubleBuilder, double, Vector<double>>(
            "double", arrow::float64(), [](int i) { return static_cast<double>(i % 32) * 0.25; });
}

TEST(ParquetRoundTrip, Date32) {
    RunFixedRoundTrips<arrow::Date32Builder, int32_t, Vector<int32_t>>(
            "date32", arrow::date32(), [](int i) { return 18000 + (i % 64); });
}

TEST(ParquetRoundTrip, String) {
    RunStringLikeRoundTrips("string", arrow::utf8(), /*binary=*/false,
            [](int i) { return "s" + std::to_string(i % 48); });
}

TEST(ParquetRoundTrip, Binary) {
    RunStringLikeRoundTrips("binary", arrow::binary(), /*binary=*/true,
            [](int i) { return std::string("b") + std::to_string(i % 40); });
}

TEST(ParquetRoundTrip, TimestampMicros) {
    RunTimestampRoundTrips();
}
