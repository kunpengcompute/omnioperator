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
#include <arrow/util/rle_encoding.h>
#include <gtest/gtest.h>
#include <parquet/arrow/writer.h>
#include <parquet/file_reader.h>
#include <parquet/properties.h>

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "parquet_test_helpers.h"
#include "reader/common/PredicateCondition.h"
#include "reader/parquet/OmniParquetRleDecoder.h"
#include "reader/parquet/ParquetDefLevelFastPath.h"
#include "reader/parquet/ParquetTypedRecordReader.h"
#include "simd/func/filter.h"

using omniruntime::parquet_test::EncodeRepeatedRun;
using omniruntime::parquet_test::EncodeUleb32;
using omniruntime::reader::CanUseAllPresentFastPath;
using omniruntime::reader::DataPageV1DefinitionLevelsAllPresent;
using omniruntime::reader::DictFilterCache;
using omniruntime::reader::FilterBitCombine;
using omniruntime::reader::FilterResult;
using omniruntime::reader::MakeRecordReader;
using omniruntime::reader::OmniParquetRleDecoder;
using omniruntime::reader::RleDefinitionLevelsAllPresent;
using omniruntime::vec::BaseVector;
using omniruntime::vec::Vector;

namespace {

std::vector<uint8_t> EncodeRleValues(const std::vector<uint32_t>& values, int bit_width) {
    const int n = values.size();
    const int min_size = ::arrow::util::RleEncoder::MinBufferSize(bit_width);
    const int max_size = ::arrow::util::RleEncoder::MaxBufferSize(bit_width, std::max(n, 8));
    std::vector<uint8_t> buf(std::max(min_size, max_size) + 256);
    ::arrow::util::RleEncoder encoder(buf.data(), static_cast<int>(buf.size()), bit_width);
    for (uint32_t v : values) {
        EXPECT_TRUE(encoder.Put(v));
    }
    buf.resize(encoder.Flush());
    return buf;
}

std::vector<uint8_t> PrefixV1(const std::vector<uint8_t>& rle) {
    std::vector<uint8_t> out(4 + rle.size());
    const int32_t n = static_cast<int32_t>(rle.size());
    std::memcpy(out.data(), &n, 4);
    std::memcpy(out.data() + 4, rle.data(), rle.size());
    return out;
}

struct WriteOpts {
    bool dictionary = false;
    bool nullable = true;
    parquet::ParquetDataPageVersion page_version = parquet::ParquetDataPageVersion::V1;
    int64_t data_pagesize = 1024 * 1024;
};

std::shared_ptr<parquet::WriterProperties> MakeWriterProps(const WriteOpts& opts) {
    auto builder_props = parquet::WriterProperties::Builder();
    builder_props.data_page_version(opts.page_version);
    builder_props.data_pagesize(opts.data_pagesize);
    if (opts.page_version == parquet::ParquetDataPageVersion::V2) {
        builder_props.version(parquet::ParquetVersion::PARQUET_2_6);
    }
    if (opts.dictionary) {
        builder_props.enable_dictionary();
        builder_props.encoding(parquet::Encoding::PLAIN);
    } else {
        builder_props.disable_dictionary();
        builder_props.encoding(parquet::Encoding::PLAIN);
    }
    return builder_props.build();
}

std::shared_ptr<arrow::Buffer> WriteInt32Parquet(const std::vector<int32_t>& values, const std::vector<bool>& is_null,
        const WriteOpts& opts = {}) {
    arrow::Int32Builder builder;
    for (size_t i = 0; i < values.size(); ++i) {
        if (i < is_null.size() && is_null[i]) {
            EXPECT_TRUE(builder.AppendNull().ok());
        } else {
            EXPECT_TRUE(builder.Append(values[i]).ok());
        }
    }
    std::shared_ptr<arrow::Array> array;
    EXPECT_TRUE(builder.Finish(&array).ok());
    auto table = arrow::Table::Make(arrow::schema({arrow::field("c", arrow::int32(), opts.nullable)}), {array});
    auto sink = arrow::io::BufferOutputStream::Create().ValueOrDie();
    EXPECT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), sink,
            values.size(), MakeWriterProps(opts)).ok());
    return sink->Finish().ValueOrDie();
}

std::shared_ptr<arrow::Buffer> WriteInt32TwoRowGroups(const std::vector<int32_t>& rg0,
        const std::vector<int32_t>& rg1, const WriteOpts& opts = {}) {
    auto append = [](arrow::Int32Builder* b, const std::vector<int32_t>& v) {
        for (int32_t x : v) EXPECT_TRUE(b->Append(x).ok());
    };
    arrow::Int32Builder b0, b1;
    append(&b0, rg0);
    append(&b1, rg1);
    std::shared_ptr<arrow::Array> a0, a1;
    EXPECT_TRUE(b0.Finish(&a0).ok());
    EXPECT_TRUE(b1.Finish(&a1).ok());
    auto schema = arrow::schema({arrow::field("c", arrow::int32(), opts.nullable)});
    auto table = arrow::ConcatenateTables({arrow::Table::Make(schema, {a0}), arrow::Table::Make(schema, {a1})}).ValueOrDie();
    auto sink = arrow::io::BufferOutputStream::Create().ValueOrDie();
    EXPECT_TRUE(parquet::arrow::WriteTable(*table, arrow::default_memory_pool(), sink,
            rg0.size(), MakeWriterProps(opts)).ok());
    return sink->Finish().ValueOrDie();
}

struct OpenedColumn {
    std::shared_ptr<parquet::ParquetFileReader> file;
    std::shared_ptr<omniruntime::reader::OmniRecordReader> rec;
    int64_t num_rows = 0;
};

OpenedColumn OpenColumnReader(const std::shared_ptr<arrow::Buffer>& buf, const std::shared_ptr<arrow::DataType>& type) {
    OpenedColumn opened;
    opened.file = parquet::ParquetFileReader::Open(std::make_shared<arrow::io::BufferReader>(buf));
    EXPECT_EQ(opened.file->metadata()->num_row_groups(), 1);
    auto rg = opened.file->RowGroup(0);
    auto page_reader = rg->GetColumnPageReader(0);
    const auto* descr = opened.file->metadata()->schema()->Column(0);
    ::parquet::internal::LevelInfo info;
    info.def_level = descr->max_definition_level();
    info.rep_level = descr->max_repetition_level();
    info.repeated_ancestor_def_level = 0;
    opened.num_rows = opened.file->metadata()->num_rows();
    opened.rec = MakeRecordReader(descr, info, arrow::default_memory_pool(), false, type, nullptr);
    opened.rec->SetPageReader(std::move(page_reader));
    return opened;
}

void ReadInt32AndCheck(const std::shared_ptr<arrow::Buffer>& buf, const std::vector<int32_t>& values,
        const std::vector<bool>& is_null, int64_t first_batch = -1) {
    auto opened = OpenColumnReader(buf, arrow::int32());
    auto& rec = opened.rec;
    ASSERT_EQ(opened.num_rows, values.size());
    rec->Reserve(opened.num_rows);
    if (first_batch > 0 && first_batch < opened.num_rows) {
        ASSERT_EQ(rec->ReadRecords(first_batch), first_batch);
        ASSERT_EQ(rec->ReadRecords(opened.num_rows - first_batch), opened.num_rows - first_batch);
    } else {
        ASSERT_EQ(rec->ReadRecords(opened.num_rows), opened.num_rows);
    }
    auto* vec = dynamic_cast<Vector<int32_t>*>(rec->GetBaseVec());
    ASSERT_NE(vec, nullptr);
    ASSERT_EQ(vec->GetSize(), values.size());
    for (size_t i = 0; i < values.size(); ++i) {
        const bool expect_null = i < is_null.size() && is_null[i];
        if (expect_null) {
            EXPECT_TRUE(vec->IsNull(i)) << "row " << i;
        } else {
            EXPECT_FALSE(vec->IsNull(i)) << "row " << i;
            EXPECT_EQ(vec->GetValue(i), values[i]) << "row " << i;
        }
    }
    delete vec;
}

WriteOpts DictWriteOpts(bool nullable = false, int64_t pagesize = 1024 * 1024) {
    WriteOpts o;
    o.dictionary = true;
    o.nullable = nullable;
    o.data_pagesize = pagesize;
    return o;
}

template <typename T>
void ExpectPackedFill(const std::vector<uint8_t>& encoded, int bw, const T* dict, int dlen, uint8_t* bits,
        int n, T fill, int expect_packed, int32_t row_off = 0, bool check_poison = false) {
    OmniParquetRleDecoder dec(encoded.data(), static_cast<int>(encoded.size()), bw);
    std::vector<T> out(n, static_cast<T>(-1));
    int32_t packed_n = 0, off = row_off;
    EXPECT_EQ(dec.GetBatchWithDictPacked(dict, dlen, out.data(), n, bits, &off, &packed_n), n);
    EXPECT_EQ(packed_n, expect_packed);
    EXPECT_EQ(off, row_off + n);
    for (int i = 0; i < expect_packed; ++i) EXPECT_EQ(out[i], fill);
    if (check_poison && expect_packed < n) {
        EXPECT_EQ(out[expect_packed], static_cast<T>(-1));
    }
}

template <typename Pred>
OpenedColumn ReadInt32DictCache(const std::shared_ptr<arrow::Buffer>& buf, Pred& pred, int32_t n) {
    auto opened = OpenColumnReader(buf, arrow::int32());
    pred.init(n);
    std::memset(pred.MutableBitMark(), 0, omniruntime::BitUtil::Nbytes(n));
    opened.rec->SetDictCacheFilter(&pred, 0, pred.MutableBitMark(), n);
    opened.rec->Reserve(opened.num_rows);
    EXPECT_EQ(opened.rec->ReadRecords(opened.num_rows), opened.num_rows);
    return opened;
}

struct TwoRgReader {
    std::shared_ptr<parquet::ParquetFileReader> file;
    std::shared_ptr<omniruntime::reader::OmniRecordReader> rec;
};

TwoRgReader OpenInt32TwoRg(const std::shared_ptr<arrow::Buffer>& buf) {
    TwoRgReader o;
    o.file = parquet::ParquetFileReader::Open(std::make_shared<arrow::io::BufferReader>(buf));
    EXPECT_EQ(o.file->metadata()->num_row_groups(), 2);
    const auto *descr = o.file->metadata()->schema()->Column(0);
    ::parquet::internal::LevelInfo info;
    info.def_level = descr->max_definition_level();
    info.rep_level = descr->max_repetition_level();
    info.repeated_ancestor_def_level = 0;
    o.rec = MakeRecordReader(descr, info, arrow::default_memory_pool(), false, arrow::int32(), nullptr);
    return o;
}

template <typename Pred>
uint8_t *ReadTwoRgDictCache(TwoRgReader& o, Pred& pred, int n0, int n1) {
    const int32_t total = n0 + n1;
    pred.init(total);
    uint8_t *bits = pred.MutableBitMark();
    std::memset(bits, 0, omniruntime::BitUtil::Nbytes(total));
    o.rec->SetDictCacheFilter(&pred, 0, bits, total);
    o.rec->Reserve(total);
    o.rec->SetPageReader(o.file->RowGroup(0)->GetColumnPageReader(0));
    EXPECT_EQ(o.rec->ReadRecords(n0), n0);
    o.rec->SetPageReader(o.file->RowGroup(1)->GetColumnPageReader(0));
    EXPECT_EQ(o.rec->ReadRecords(n1), n1);
    return bits;
}

OpenedColumn ReadPackedInt32(const std::shared_ptr<arrow::Buffer>& buf, uint8_t* bits) {
    auto opened = OpenColumnReader(buf, arrow::int32());
    opened.rec->SetPackedSelectBits(bits);
    opened.rec->Reserve(opened.num_rows);
    EXPECT_EQ(opened.rec->ReadRecords(opened.num_rows), opened.num_rows);
    return opened;
}

void ExpectInt32Vec(omniruntime::reader::OmniRecordReader *rec, const std::vector<int32_t> &want,
        const std::vector<bool> *nulls = nullptr) {
    auto *vec = dynamic_cast<Vector<int32_t> *>(rec->GetBaseVec());
    ASSERT_NE(vec, nullptr);
    ASSERT_EQ(vec->GetSize(), static_cast<int32_t>(want.size()));
    for (size_t i = 0; i < want.size(); ++i) {
        if (nulls != nullptr && i < nulls->size() && (*nulls)[i]) {
            EXPECT_TRUE(vec->IsNull(static_cast<int32_t>(i))) << "i=" << i;
        } else {
            EXPECT_FALSE(vec->IsNull(static_cast<int32_t>(i))) << "i=" << i;
            EXPECT_EQ(vec->GetValue(static_cast<int32_t>(i)), want[i]) << "i=" << i;
        }
    }
    delete vec;
}

}  // namespace

TEST(ParquetDefLevelFastPath, AllPresentAndRejected) {
    const int n = 4096;
    auto rle = EncodeRepeatedRun(n, 1, 1);
    EXPECT_TRUE(RleDefinitionLevelsAllPresent(rle.data(), static_cast<int>(rle.size()), 1, n, 1));
    auto v1 = PrefixV1(rle);
    EXPECT_TRUE(DataPageV1DefinitionLevelsAllPresent(v1.data(), static_cast<int>(v1.size()), 1, n, ::parquet::Encoding::RLE));
    auto r1 = EncodeRepeatedRun(1000, 1, 1);
    auto r2 = EncodeRepeatedRun(500, 1, 1);
    r1.insert(r1.end(), r2.begin(), r2.end());
    EXPECT_TRUE(RleDefinitionLevelsAllPresent(r1.data(), static_cast<int>(r1.size()), 1, 1500, 1));
    EXPECT_TRUE(CanUseAllPresentFastPath(1, 0));
    EXPECT_FALSE(CanUseAllPresentFastPath(0, 0));
    EXPECT_FALSE(CanUseAllPresentFastPath(1, 1));
    EXPECT_FALSE(CanUseAllPresentFastPath(2, 0));

    auto null_run = EncodeRepeatedRun(128, 0, 1);
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(null_run.data(), static_cast<int>(null_run.size()), 1, 128, 1));
    auto mixed = EncodeRepeatedRun(100, 1, 1);
    auto nulls = EncodeRepeatedRun(10, 0, 1);
    mixed.insert(mixed.end(), nulls.begin(), nulls.end());
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(mixed.data(), static_cast<int>(mixed.size()), 1, 110, 1));
    const uint32_t groups = 2;
    auto lit = EncodeUleb32((groups << 1) | 1u);
    lit.insert(lit.end(), groups, 0xff);
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(lit.data(), static_cast<int>(lit.size()), 1, 16, 1));
    EXPECT_FALSE(DataPageV1DefinitionLevelsAllPresent(v1.data(), static_cast<int>(v1.size()), 1, 64,
            ::parquet::Encoding::BIT_PACKED));
    auto truncated = EncodeUleb32(8u << 1);
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(truncated.data(), static_cast<int>(truncated.size()), 1, 8, 1));
    auto zero = EncodeRepeatedRun(0, 1, 1);
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(zero.data(), static_cast<int>(zero.size()), 1, 8, 1));
    uint8_t dummy = 0x02;
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(nullptr, 0, 1, 10, 1));
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(&dummy, 0, 1, 10, 1));
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(&dummy, 1, 1, 0, 1));
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(&dummy, 1, 0, 8, 1));
    EXPECT_FALSE(RleDefinitionLevelsAllPresent(&dummy, 1, 33, 8, 1));
    uint8_t tiny[3] = {1, 2, 3};
    EXPECT_FALSE(DataPageV1DefinitionLevelsAllPresent(tiny, 3, 1, 8, ::parquet::Encoding::RLE));
    EXPECT_FALSE(DataPageV1DefinitionLevelsAllPresent(nullptr, 8, 1, 8, ::parquet::Encoding::RLE));
    std::vector<uint8_t> zero_len(8, 0);
    EXPECT_FALSE(DataPageV1DefinitionLevelsAllPresent(zero_len.data(), 8, 1, 8, ::parquet::Encoding::RLE));
    std::vector<uint8_t> too_long(8, 0);
    const int32_t too_n = 16;
    std::memcpy(too_long.data(), &too_n, 4);
    EXPECT_FALSE(DataPageV1DefinitionLevelsAllPresent(too_long.data(), 8, 1, 8, ::parquet::Encoding::RLE));
    EXPECT_FALSE(DataPageV1DefinitionLevelsAllPresent(zero_len.data(), 8, 2, 8, ::parquet::Encoding::RLE));
}

TEST(OmniParquetRleDecoder, GetBatch) {
    int32_t err[8];
    EXPECT_EQ(OmniParquetRleDecoder(nullptr, 0, 1).GetBatch(err, 8), 0);
    const uint8_t literal_header[] = {0x03};
    EXPECT_EQ(OmniParquetRleDecoder(literal_header, 1, 1).GetBatch(err, 8), 0);
    auto hdr = EncodeUleb32(16u << 1);
    EXPECT_EQ(OmniParquetRleDecoder(hdr.data(), static_cast<int>(hdr.size()), 1).GetBatch(err, 8), 0);

    auto encoded = EncodeRepeatedRun(40, 9, 1);
    OmniParquetRleDecoder dec;
    dec.Reset(encoded.data(), static_cast<int>(encoded.size()), 1);
    int32_t first[7], rest[33];
    ASSERT_EQ(dec.GetBatch(first, 7), 7);
    ASSERT_EQ(dec.GetBatch(rest, 33), 33);
    for (int i = 0; i < 7; ++i) EXPECT_EQ(first[i], 9);
    for (int i = 0; i < 33; ++i) EXPECT_EQ(rest[i], 9);

    for (int n : {1, 17, 65}) {
        auto fill = EncodeRepeatedRun(n, 5, 1);
        OmniParquetRleDecoder d(fill.data(), static_cast<int>(fill.size()), 1);
        std::vector<int32_t> out(n, -1);
        ASSERT_EQ(d.GetBatch(out.data(), n), n);
        for (int i = 0; i < n; ++i) EXPECT_EQ(out[i], 5) << "n=" << n;
    }

    std::vector<uint32_t> mixed(24, 3u);
    for (int i = 0; i < 24; ++i) mixed.push_back(i & 1u);
    mixed.insert(mixed.end(), 16, 2u);
    auto mix_enc = EncodeRleValues(mixed, 2);
    OmniParquetRleDecoder mix(mix_enc.data(), static_cast<int>(mix_enc.size()), 2);
    std::vector<int32_t> mix_out(mixed.size());
    ASSERT_EQ(mix.GetBatch(mix_out.data(), static_cast<int>(mix_out.size())), static_cast<int>(mix_out.size()));
    for (size_t i = 0; i < mixed.size(); ++i) EXPECT_EQ(mix_out[i], mixed[i]);

    auto tenc = EncodeRepeatedRun(48, 1, 1);
    {
        OmniParquetRleDecoder d(tenc.data(), static_cast<int>(tenc.size()), 1);
        int64_t out[48];
        ASSERT_EQ(d.GetBatch(out, 48), 48);
        for (int i = 0; i < 48; ++i) EXPECT_EQ(out[i], 1);
    }
    {
        OmniParquetRleDecoder d(tenc.data(), static_cast<int>(tenc.size()), 1);
        int16_t out[48];
        ASSERT_EQ(d.GetBatch(out, 48), 48);
        for (int i = 0; i < 48; ++i) EXPECT_EQ(out[i], 1);
    }
}

TEST(OmniParquetRleDecoder, GetBatchWithDict) {
    auto oob = EncodeRepeatedRun(8, 5, 1);
    const int32_t tiny_dict[] = {100, 200};
    int32_t oob_out[8] = {};
    EXPECT_EQ(OmniParquetRleDecoder(oob.data(), static_cast<int>(oob.size()), 1).GetBatchWithDict(tiny_dict, 2, oob_out, 8), 0);

    auto rep = EncodeRepeatedRun(16, 1, 1);
    OmniParquetRleDecoder rdec(rep.data(), static_cast<int>(rep.size()), 1);
    int32_t rout[16];
    ASSERT_EQ(rdec.GetBatchWithDict(tiny_dict, 2, rout, 16), 16);
    for (int i = 0; i < 16; ++i) EXPECT_EQ(rout[i], 200);

    std::vector<uint32_t> idx(40);
    for (int i = 0; i < 40; ++i) idx[i] = i % 3;
    auto lit = EncodeRleValues(idx, 2);
    auto check = [&](const auto *dict, int dlen) {
        using T = std::decay_t<decltype(dict[0])>;
        OmniParquetRleDecoder d(lit.data(), static_cast<int>(lit.size()), 2);
        T out[40];
        ASSERT_EQ(d.GetBatchWithDict(dict, dlen, out, 40), 40);
        for (int i = 0; i < 40; ++i) EXPECT_EQ(out[i], dict[idx[i]]);
    };
    const int32_t i32[] = {10, 20, 30};
    const int64_t i64[] = {100, 200, 300};
    const float f32[] = {1.5f, 2.5f, 3.5f};
    const double f64[] = {1.25, 2.5, 4.0};
    const int16_t i16[] = {11, 22, 33};
    check(i32, 3);
    check(i64, 3);
    check(f32, 3);
    check(f64, 3);
    check(i16, 3);

    {
        OmniParquetRleDecoder d(rep.data(), static_cast<int>(rep.size()), 1);
        const float fdict[] = {1.5f, 2.5f};
        float out[16];
        ASSERT_EQ(d.GetBatchWithDict(fdict, 2, out, 16), 16);
        for (int i = 0; i < 16; ++i) EXPECT_EQ(out[i], 2.5f);
    }
    {
        OmniParquetRleDecoder d(rep.data(), static_cast<int>(rep.size()), 1);
        const double ddict[] = {1.25, 3.5};
        double out[16];
        ASSERT_EQ(d.GetBatchWithDict(ddict, 2, out, 16), 16);
        for (int i = 0; i < 16; ++i) EXPECT_EQ(out[i], 3.5);
    }

    std::vector<uint32_t> tail(7);
    for (int i = 0; i < 7; ++i) tail[i] = i & 1u;
    auto small = EncodeRleValues(tail, 1);
    OmniParquetRleDecoder tdec(small.data(), static_cast<int>(small.size()), 1);
    const int32_t tdict[] = {4, 8};
    int32_t tout[7];
    ASSERT_EQ(tdec.GetBatchWithDict(tdict, 2, tout, 7), 7);
    for (int i = 0; i < 7; ++i) EXPECT_EQ(tout[i], tdict[tail[i]]);

    std::vector<uint32_t> wide(600);
    for (int i = 0; i < 600; ++i) wide[i] = i & 1u;
    auto wenc = EncodeRleValues(wide, 1);
    OmniParquetRleDecoder wdec(wenc.data(), static_cast<int>(wenc.size()), 1);
    std::vector<int32_t> wout(wide.size());
    ASSERT_EQ(wdec.GetBatchWithDict(tdict, 2, wout.data(), static_cast<int>(wout.size())), static_cast<int>(wout.size()));
    for (size_t i = 0; i < wide.size(); ++i) EXPECT_EQ(wout[i], tdict[wide[i]]);
}

TEST(ParquetTypedRecordReader, BatchedReadAndMultiplePages) {
    const int n = 1200;
    std::vector<int32_t> values(n);
    std::vector<bool> is_null(n);
    for (int i = 0; i < n; ++i) {
        values[i] = i;
        is_null[i] = i >= 1100;
    }
    ReadInt32AndCheck(WriteInt32Parquet(values, is_null, WriteOpts{}), values, is_null, /*first_batch=*/256);

    const int m = 4096;
    std::vector<int32_t> pages(m);
    for (int i = 0; i < m; ++i) pages[i] = i;
    WriteOpts opts;
    opts.data_pagesize = 1024;
    ReadInt32AndCheck(WriteInt32Parquet(pages, {}, opts), pages, {});
}

#ifdef __aarch64__
TEST(SimdFilterStore, MasksNoOverrun) {
    constexpr int kMasks[] = {0, 0x01, 0x80, 0x0F, 0xF0, 0x33, 0xCC, 0x5A, 0xA5, 0x7F, 0xFE, 0xFF};
    auto check = [&](auto dummy, bool all_masks) {
        using T = decltype(dummy);
        T src[8];
        for (int i = 0; i < 8; ++i) src[i] = static_cast<T>(i + 1);
        const int mask_hi = all_masks ? 256 : static_cast<int>(sizeof(kMasks) / sizeof(kMasks[0]));
        for (int mi = 0; mi < mask_hi; ++mi) {
            const int mask = all_masks ? mi : kMasks[mi];
            T expected[8];
            size_t expected_n = 0;
            for (int i = 0; i < 8; ++i) {
                if (mask & (1 << i)) expected[expected_n++] = src[i];
            }
            std::vector<uint8_t> raw(expected_n * sizeof(T) + 256, 0xA5);
            T *dest = reinterpret_cast<T *>(raw.data());
            const size_t n = simd::FilterStore(src, dest, static_cast<uint8_t>(mask));
            ASSERT_EQ(n, expected_n) << "mask=" << mask;
            for (size_t i = 0; i < n; ++i) EXPECT_EQ(dest[i], expected[i]) << "mask=" << mask;
            for (size_t i = n * sizeof(T); i < raw.size(); ++i) {
                EXPECT_EQ(raw[i], 0xA5) << "overrun mask=" << mask;
            }
        }
    };
    check(int8_t{}, false);
    check(int16_t{}, false);
    check(int32_t{}, true);
    check(int64_t{}, false);
    check(float{}, false);
    check(double{}, false);

    double src[8];
    for (int i = 0; i < 8; ++i) src[i] = i + 1;
    constexpr int64_t kPoison = 0x1111222233334444LL;
    for (int mask : {0x5A, 0xA5, 0x7F, 0x01, 0x80}) {
        const size_t n = __builtin_popcount(static_cast<unsigned>(mask));
        std::vector<uint8_t> raw(n * sizeof(double) + 16 * sizeof(int64_t));
        auto *dest = reinterpret_cast<double *>(raw.data());
        auto *neighbor = reinterpret_cast<int64_t *>(raw.data() + n * sizeof(double));
        for (int i = 0; i < 16; ++i) neighbor[i] = kPoison;
        ASSERT_EQ(simd::FilterStore(src, dest, static_cast<uint8_t>(mask)), n) << "mask=" << mask;
        for (int i = 0; i < 16; ++i) EXPECT_EQ(neighbor[i], kPoison) << "mask=" << mask;
    }
}

TEST(SimdGatherDict, MatchesScalarLookup) {
    auto check = [](auto dummy) {
        using T = decltype(dummy);
        T dict[17];
        for (int i = 0; i < 17; ++i) dict[i] = static_cast<T>(i * 3 + 1);
        const int32_t indices[] = {0, 16, 3, 3, 1, 15, 8, 2, 9, 0, 16, 7, 4, 5, 6, 10, 11, 12, 13};
        for (int n : {0, 1, 7, 8, 9, 19}) {
            std::vector<T> got(static_cast<size_t>(n) + 4, static_cast<T>(-1));
            simd::GatherDict(dict, indices, got.data(), n);
            for (int i = 0; i < n; ++i) EXPECT_EQ(got[static_cast<size_t>(i)], dict[indices[i]]) << "n=" << n;
            for (int i = n; i < n + 4; ++i) EXPECT_EQ(got[static_cast<size_t>(i)], static_cast<T>(-1));
        }
    };
    check(int32_t{});
    check(int64_t{});
    check(float{});
    check(double{});
}
#endif

TEST(PredicateCondition, CollectFilterColumnsAndDictCachePlan) {
    using common::AndPredicateCondition;
    using common::LeafPredicateCondition;
    using common::NotPredicateCondition;
    using common::OrPredicateCondition;

    auto cache_cols = [](common::PredicateCondition *pred) {
        common::DictCachePlan plan;
        common::BuildDictCachePlan(pred, plan);
        return plan.CacheCols();
    };
    auto plan_empty = [](common::PredicateCondition *pred) {
        common::DictCachePlan plan;
        common::BuildDictCachePlan(pred, plan);
        return plan.Empty();
    };
    {
        LeafPredicateCondition<int32_t> leaf(common::GREATER_THAN_OR_EQUAL, 2, 0);
        std::set<int32_t> cols;
        leaf.CollectFilterColumns(cols);
        ASSERT_EQ(cols.size(), 1u);
        EXPECT_EQ(*cols.begin(), 2);
        common::DictCachePlan leaf_plan;
        common::BuildDictCachePlan(&leaf, leaf_plan);
        EXPECT_TRUE(leaf_plan.CanPackHits());
        EXPECT_FALSE(leaf_plan.WritesOrIntoMain());
    }
    {
        auto a = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 0, 1);
        auto b = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 3, 4);
        AndPredicateCondition and_pred(std::move(a), std::move(b));
        std::set<int32_t> cols;
        and_pred.CollectFilterColumns(cols);
        EXPECT_EQ(cols.count(0), 1u);
        EXPECT_EQ(cols.count(3), 1u);
    }
    {
        auto inner = std::make_unique<LeafPredicateCondition<int32_t>>(common::IS_NULL, 1, 0);
        NotPredicateCondition not_pred(std::move(inner));
        std::set<int32_t> cols;
        not_pred.CollectFilterColumns(cols);
        ASSERT_EQ(cols.size(), 1u);
        EXPECT_EQ(*cols.begin(), 1);
    }
    {
        LeafPredicateCondition<int8_t> always(common::TRUE, 0, 1);
        std::set<int32_t> cols;
        always.CollectFilterColumns(cols);
        EXPECT_TRUE(cols.empty());
    }

    const std::set<int32_t> one{0};
    {
        auto ge = std::make_unique<LeafPredicateCondition<int32_t>>(common::GREATER_THAN_OR_EQUAL, 0, 0);
        auto lt = std::make_unique<LeafPredicateCondition<int32_t>>(common::LESS_THAN, 0, 5);
        AndPredicateCondition pred(std::move(ge), std::move(lt));
        EXPECT_FALSE(plan_empty(&pred));
        EXPECT_EQ(cache_cols(&pred), one);
    }
    {
        auto ge = std::make_unique<LeafPredicateCondition<int32_t>>(common::GREATER_THAN_OR_EQUAL, 0, 0);
        auto nn = std::make_unique<LeafPredicateCondition<int32_t>>(common::IS_NOT_NULL, 0, 0);
        AndPredicateCondition pred(std::move(ge), std::move(nn));
        EXPECT_FALSE(plan_empty(&pred));
        EXPECT_EQ(cache_cols(&pred), one);
    }
    {
        LeafPredicateCondition<int32_t> is_null(common::IS_NULL, 0, 0);
        EXPECT_TRUE(plan_empty(&is_null));
    }
    {
        auto inner = std::make_unique<LeafPredicateCondition<int32_t>>(common::IS_NOT_NULL, 0, 0);
        NotPredicateCondition not_pred(std::move(inner));
        EXPECT_TRUE(plan_empty(&not_pred));
    }
    // NOT (a > 10) → invert a comparison; still one dict cache
    {
        auto inner = std::make_unique<LeafPredicateCondition<int32_t>>(common::GREATER_THAN, 0, 10);
        NotPredicateCondition not_pred(std::move(inner));
        EXPECT_FALSE(plan_empty(&not_pred));
        EXPECT_EQ(cache_cols(&not_pred), one);
        const int32_t hit = 10, miss = 11;
        EXPECT_TRUE(not_pred.EvalDictValue(0, &hit).pass);
        EXPECT_FALSE(not_pred.EvalDictValue(0, &miss).pass);
    }
    {
        auto a = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 0, 1);
        auto b = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 1, 2);
        AndPredicateCondition and_pred(std::move(a), std::move(b));
        EXPECT_FALSE(plan_empty(&and_pred));
        EXPECT_EQ(cache_cols(&and_pred), (std::set<int32_t>{0, 1}));
        const int32_t v0 = 1, v1 = 2, miss = 0;
        EXPECT_TRUE(and_pred.EvalDictValue(0, &v0).pass);
        EXPECT_FALSE(and_pred.EvalDictValue(0, &miss).pass);
        EXPECT_TRUE(and_pred.EvalDictValue(1, &v1).pass);
        EXPECT_FALSE(and_pred.EvalDictValue(1, &miss).pass);
    }
    // a=1 OR a=2 → one combined cache for a
    {
        auto a1 = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 0, 1);
        auto a2 = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 0, 2);
        OrPredicateCondition or_pred(std::move(a1), std::move(a2));
        EXPECT_FALSE(plan_empty(&or_pred));
        EXPECT_EQ(cache_cols(&or_pred), one);
        const int32_t one_v = 1, two_v = 2, miss = 3;
        EXPECT_TRUE(or_pred.EvalDictValue(0, &one_v).pass);
        EXPECT_TRUE(or_pred.EvalDictValue(0, &two_v).pass);
        EXPECT_FALSE(or_pred.EvalDictValue(0, &miss).pass);
    }
    // a>10 OR b=1 → cache both, combine with OR (full-length bits, no pack_hits)
    {
        auto a = std::make_unique<LeafPredicateCondition<int32_t>>(common::GREATER_THAN, 0, 10);
        auto b = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 1, 1);
        OrPredicateCondition or_pred(std::move(a), std::move(b));
        EXPECT_FALSE(plan_empty(&or_pred));
        EXPECT_EQ(cache_cols(&or_pred), (std::set<int32_t>{0, 1}));
        common::DictCachePlan or_plan;
        common::BuildDictCachePlan(&or_pred, or_plan);
        EXPECT_TRUE(or_plan.WritesOrIntoMain());
        EXPECT_FALSE(or_plan.CanPackHits());
        const int32_t a_hit = 11, a_miss = 10, b_hit = 1, b_miss = 0;
        EXPECT_TRUE(or_pred.EvalDictValue(0, &a_hit).pass);
        EXPECT_FALSE(or_pred.EvalDictValue(0, &a_miss).pass);
        EXPECT_TRUE(or_pred.EvalDictValue(1, &b_hit).pass);
        EXPECT_FALSE(or_pred.EvalDictValue(1, &b_miss).pass);
    }
    // a>10 AND (b=1 OR b=2) → a and b each own a cache
    {
        auto a = std::make_unique<LeafPredicateCondition<int32_t>>(common::GREATER_THAN, 0, 10);
        auto b1 = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 1, 1);
        auto b2 = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 1, 2);
        auto b_or = std::make_unique<OrPredicateCondition>(std::move(b1), std::move(b2));
        AndPredicateCondition pred(std::move(a), std::move(b_or));
        EXPECT_FALSE(plan_empty(&pred));
        EXPECT_EQ(cache_cols(&pred), (std::set<int32_t>{0, 1}));
        const int32_t a_hit = 11, a_miss = 10, b_hit = 2, b_miss = 3;
        EXPECT_TRUE(pred.EvalDictValue(0, &a_hit).pass);
        EXPECT_FALSE(pred.EvalDictValue(0, &a_miss).pass);
        EXPECT_TRUE(pred.EvalDictValue(1, &b_hit).pass);
        EXPECT_FALSE(pred.EvalDictValue(1, &b_miss).pass);
    }
    // a>10 AND (b=1 OR c=2) → a AND-cache, b and c OR-group caches
    {
        auto a = std::make_unique<LeafPredicateCondition<int32_t>>(common::GREATER_THAN, 0, 10);
        auto b = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 1, 1);
        auto c = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 2, 2);
        auto bc = std::make_unique<OrPredicateCondition>(std::move(b), std::move(c));
        AndPredicateCondition pred(std::move(a), std::move(bc));
        EXPECT_FALSE(plan_empty(&pred));
        EXPECT_EQ(cache_cols(&pred), (std::set<int32_t>{0, 1, 2}));
        common::DictCachePlan plan;
        common::BuildDictCachePlan(&pred, plan);
        EXPECT_EQ(plan.and_cols, (std::set<int32_t>{0}));
        ASSERT_EQ(plan.or_groups.size(), 1u);
        EXPECT_EQ(plan.or_groups[0].cols, (std::set<int32_t>{1, 2}));
        EXPECT_TRUE(plan.remaining.empty());
        EXPECT_FALSE(plan.CanPackHits());
        EXPECT_FALSE(plan.WritesOrIntoMain());
    }
    // a>1 AND (a=1 OR b=1 OR c=1) → all remaining
    {
        auto a1 = std::make_unique<LeafPredicateCondition<int32_t>>(common::GREATER_THAN, 0, 1);
        auto a2 = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 0, 1);
        auto b = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 1, 1);
        auto c = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 2, 1);
        auto or_g = std::make_unique<OrPredicateCondition>(std::move(a2), std::move(b));
        or_g = std::make_unique<OrPredicateCondition>(std::move(or_g), std::move(c));
        AndPredicateCondition pred(std::move(a1), std::move(or_g));
        EXPECT_TRUE(plan_empty(&pred));
        EXPECT_EQ(cache_cols(&pred), (std::set<int32_t>{}));
        common::DictCachePlan plan;
        common::BuildDictCachePlan(&pred, plan);
        EXPECT_EQ(plan.and_cols, (std::set<int32_t>{}));
        ASSERT_EQ(plan.or_groups.size(), 0u);
        ASSERT_EQ(plan.remaining.size(), 2u);
        EXPECT_FALSE(plan.CanPackHits());
        EXPECT_FALSE(plan.WritesOrIntoMain());
    }
    // a AND NOT(b OR c) → only a (NOT wrapping OR stays remaining)
    {
        auto a = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 0, 1);
        auto b = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 1, 2);
        auto c = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 2, 3);
        auto inner = std::make_unique<OrPredicateCondition>(std::move(b), std::move(c));
        auto neg = std::make_unique<NotPredicateCondition>(std::move(inner));
        AndPredicateCondition pred(std::move(a), std::move(neg));
        EXPECT_FALSE(plan_empty(&pred));
        EXPECT_EQ(cache_cols(&pred), (std::set<int32_t>{0}));
    }
    // (a AND b) OR c → AND inside OR, no cache
    {
        auto a = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 0, 1);
        auto b = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 1, 2);
        auto inner = std::make_unique<AndPredicateCondition>(std::move(a), std::move(b));
        auto c = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 2, 3);
        OrPredicateCondition mixed(std::move(inner), std::move(c));
        EXPECT_TRUE(plan_empty(&mixed));
        EXPECT_TRUE(cache_cols(&mixed).empty());
    }
}

TEST(PredicateCondition, ComputeAnyQueryOnSparseBatchWithNulls) {
    using common::AndPredicateCondition;
    using common::LeafPredicateCondition;
    using common::NotPredicateCondition;
    using common::OrPredicateCondition;

    auto *a = new Vector<int32_t>(4), *b = new Vector<int32_t>(4);
    a->SetValue(0, 0); a->SetValue(1, 10); a->SetValue(2, 0); a->SetValue(3, 99); a->SetNull(1);
    b->SetValue(0, 4); b->SetValue(1, 4); b->SetValue(2, 7); b->SetValue(3, 4);
    std::vector<BaseVector *> batch{a, nullptr, b};
    auto expect_bits = [](uint8_t *bits, std::initializer_list<bool> want) {
        int i = 0;
        for (bool w : want) {
            EXPECT_EQ(simd::GetFilterBit(bits, i), w) << "i=" << i;
            ++i;
        }
    };
    {
        auto ge = std::make_unique<LeafPredicateCondition<int32_t>>(common::GREATER_THAN_OR_EQUAL, 0, 0);
        auto nn = std::make_unique<LeafPredicateCondition<int32_t>>(common::IS_NOT_NULL, 0, 0);
        auto range = std::make_unique<AndPredicateCondition>(std::move(ge), std::move(nn));
        auto eqb = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 2, 4);
        AndPredicateCondition and_pred(std::move(range), std::move(eqb));
        and_pred.init(4);
        expect_bits(and_pred.compute(batch).trueBits, {true, false, false, true});
    }
    {
        auto is_null = std::make_unique<LeafPredicateCondition<int32_t>>(common::IS_NULL, 0, 0);
        auto eq = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 2, 4);
        OrPredicateCondition or_pred(std::move(is_null), std::move(eq));
        or_pred.init(4);
        expect_bits(or_pred.compute(batch).trueBits, {true, true, false, true});
    }
    {
        auto child = std::make_unique<LeafPredicateCondition<int32_t>>(common::EQUAL_TO, 0, 0);
        NotPredicateCondition not_pred(std::move(child));
        not_pred.init(4);
        expect_bits(not_pred.compute(batch).trueBits, {false, false, false, true});
    }
    delete a;
    delete b;
}

TEST(OmniParquetRleDecoder, GetBatchWithDictPacked) {
    std::vector<uint32_t> idx(32);
    for (int i = 0; i < 32; ++i) idx[i] = static_cast<uint32_t>(i % 8);
    auto encoded = EncodeRleValues(idx, 3);
    const int64_t dict64[8] = {10, 20, 30, 40, 50, 60, 70, 80};
    uint8_t bits[4] = {0x5A, 0xFF, 0x03, 0x00};
    OmniParquetRleDecoder dec(encoded.data(), static_cast<int>(encoded.size()), 3);
    std::vector<int64_t> packed(32, -1);
    int32_t packed_n = 0, off = 0;
    ASSERT_EQ(dec.GetBatchWithDictPacked(dict64, 8, packed.data(), 32, bits, &off, &packed_n), 32);
    int w = 0;
    for (int i = 0; i < 32; ++i) {
        if (simd::GetFilterBit(bits, i)) {
            ASSERT_LT(w, packed_n);
            EXPECT_EQ(packed[w], dict64[idx[i]]) << "i=" << i;
            ++w;
        }
    }
    EXPECT_EQ(packed_n, w);

    {
        auto fail_run = EncodeRepeatedRun(16, 0, 1), pass_run = EncodeRepeatedRun(8, 1, 1);
        fail_run.insert(fail_run.end(), pass_run.begin(), pass_run.end());
        uint8_t b[4] = {};
        for (int i = 16; i < 24; ++i) simd::SetFilterBit(b, i, true);
        const int32_t dict[] = {111, 222};
        ExpectPackedFill(fail_run, 1, dict, 2, b, 24, 222, 8);
    }
    {
        auto enc = EncodeRepeatedRun(32, 0, 1);
        uint8_t b[8] = {};
        const int32_t dict[] = {99};
        ExpectPackedFill(enc, 1, dict, 1, b, 32, 99, 0);
    }
    {
        auto enc = EncodeRepeatedRun(16, 0, 1);
        uint8_t b[4];
        std::memset(b, 0xFF, sizeof(b));
        const int32_t dict[] = {42};
        ExpectPackedFill(enc, 1, dict, 1, b, 16, 42, 16);
    }
    {
        std::vector<uint32_t> z(8, 0);
        auto enc = EncodeRleValues(z, 1);
        uint8_t b[2] = {0xFF, 0};
        const int32_t dict[] = {7};
        ExpectPackedFill(enc, 1, dict, 1, b, 8, 7, 8);
    }
    {
        auto enc = EncodeRepeatedRun(8, 0, 1);
        uint8_t b[2] = {0x55, 0};
        const int32_t dict[] = {99};
        ExpectPackedFill(enc, 1, dict, 1, b, 8, 99, 4, 0, true);
    }
    {
        std::vector<uint32_t> z(8, 1);
        auto enc = EncodeRleValues(z, 1);
        uint8_t b[4] = {};
        for (int i = 3; i < 11; ++i) simd::SetFilterBit(b, i, i % 2 == 1);
        const int32_t dict[] = {1, 42};
        ExpectPackedFill(enc, 1, dict, 2, b, 8, 42, 4, 3);
    }
    {
        uint8_t b[4] = {};
        const int32_t dict[8] = {0, 1, 2, 3, 4, 5, 6, 7};
        ExpectPackedFill(encoded, 3, dict, 8, b, 32, 0, 0);
    }
}

TEST(ParquetTypedRecordReader, PackedSelect) {
    std::vector<int32_t> values(32);
    for (int i = 0; i < 32; ++i) values[i] = i % 8;
    auto buf = WriteInt32Parquet(values, std::vector<bool>(32, false), DictWriteOpts(true));
    uint8_t bits[8] = {};
    for (int i = 0; i < 32; i += 2) simd::SetFilterBit(bits, i, true);
    auto opened = ReadPackedInt32(buf, bits);
    EXPECT_TRUE(opened.rec->UsedPackedSelect());
    std::vector<int32_t> even;
    for (int i = 0; i < 16; ++i) even.push_back(values[i * 2]);
    ExpectInt32Vec(opened.rec.get(), even);

    const int spaced_n = 64;
    std::vector<int32_t> spaced_v(spaced_n);
    std::vector<bool> is_null(spaced_n);
    for (int i = 0; i < spaced_n; ++i) {
        spaced_v[i] = 10 * (i + 1);
        is_null[i] = (i == 1 || i == 4);
    }
    auto spaced_buf = WriteInt32Parquet(spaced_v, is_null, DictWriteOpts(true, 64));
    std::vector<uint8_t> sbits(omniruntime::BitUtil::Nbytes(spaced_n), 0);
    for (int i : {0, 1, 2, 5}) simd::SetFilterBit(sbits.data(), i, true);
    auto spaced = ReadPackedInt32(spaced_buf, sbits.data());
    EXPECT_FALSE(spaced.rec->UsedPackedSelect());
    ExpectInt32Vec(spaced.rec.get(), spaced_v, &is_null);

    const int dense_n = 4000, spaced_tail = 4000, n = dense_n + spaced_tail;
    std::vector<int32_t> mix(n);
    std::vector<bool> mix_null(n, false);
    for (int i = 0; i < n; ++i) {
        mix[i] = i % 17;
        if (i >= dense_n) mix_null[i] = (i % 10 == 0);
    }
    auto mix_buf = WriteInt32Parquet(mix, mix_null, DictWriteOpts(true, 256));
    std::vector<uint8_t> mbits(omniruntime::BitUtil::Nbytes(n), 0);
    int32_t pass = 0;
    for (int i = 0; i < n; ++i) {
        if ((i & 1) == 0) {
            simd::SetFilterBit(mbits.data(), i, true);
            ++pass;
        }
    }
    auto mix_opened = ReadPackedInt32(mix_buf, mbits.data());
    EXPECT_TRUE(mix_opened.rec->UsedPackedSelect());
    auto *vec = dynamic_cast<Vector<int32_t> *>(mix_opened.rec->GetBaseVec());
    ASSERT_NE(vec, nullptr);
    ASSERT_EQ(vec->GetSize(), pass);
    int32_t w = 0;
    for (int i = 0; i < n; ++i) {
        if ((i & 1) != 0) continue;
        EXPECT_EQ(vec->IsNull(w), mix_null[i]) << "i=" << i;
        if (!mix_null[i]) {
            EXPECT_EQ(vec->GetValue(w), mix[i]) << "i=" << i;
        }
        ++w;
    }
    delete vec;
}

TEST(OmniParquetRleDecoder, GetBatchWithDictFilterCache) {
    std::vector<uint32_t> idx(32);
    for (int i = 0; i < 32; ++i) idx[i] = i % 8;
    auto encoded = EncodeRleValues(idx, 3);
    const int32_t dict[8] = {0, 1, 2, 3, 4, 5, 6, 7};
    uint8_t cache[8 + 4];
    std::memset(cache, static_cast<int>(FilterResult::kUnknown), sizeof(cache));
    int evals = 0;
    auto eval = [](void* ctx, const void* p) {
        ++*static_cast<int*>(ctx);
        return *static_cast<const int32_t*>(p) < 5;
    };
    DictFilterCache filter{cache, eval, &evals, FilterBitCombine::kSet};
    OmniParquetRleDecoder dec(encoded.data(), static_cast<int>(encoded.size()), 3);
    std::vector<int32_t> out(32, -1);
    uint8_t row_bits[4] = {};
    int32_t row_off = 0;
    ASSERT_EQ(dec.GetBatchWithDict(dict, 8, out.data(), 32, row_bits, &row_off, &filter), 32);
    EXPECT_EQ(row_off, 32);
    EXPECT_EQ(evals, 8);
    for (int i = 0; i < 32; ++i) {
        EXPECT_EQ(out[i], dict[idx[i]]);
        EXPECT_EQ(simd::GetFilterBit(row_bits, i), dict[idx[i]] < 5) << "i=" << i;
    }
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(cache[i], dict[i] < 5 ? static_cast<uint8_t>(FilterResult::kSuccess)
                                        : static_cast<uint8_t>(FilterResult::kFailure));
    }

    std::vector<uint32_t> small_idx = {0, 0, 1, 1};
    auto small = EncodeRleValues(small_idx, 1);
    const int32_t sdict[2] = {3, 9};
    uint8_t scache[2 + 4];
    std::memset(scache, static_cast<int>(FilterResult::kUnknown), sizeof(scache));
    int sevals = 0;
    DictFilterCache sfilter{scache, eval, &sevals, FilterBitCombine::kSet};
    OmniParquetRleDecoder sdec(small.data(), static_cast<int>(small.size()), 1);
    int32_t sout[4] = {};
    uint8_t sbits[1] = {};
    int32_t soff = 0;
    ASSERT_EQ(sdec.GetBatchWithDict(sdict, 2, sout, 4, sbits, &soff, &sfilter), 4);
    EXPECT_EQ(sevals, 2);
    EXPECT_TRUE(simd::GetFilterBit(sbits, 0));
    EXPECT_TRUE(simd::GetFilterBit(sbits, 1));
    EXPECT_FALSE(simd::GetFilterBit(sbits, 2));
    EXPECT_FALSE(simd::GetFilterBit(sbits, 3));
    uint8_t and_bits[1] = {0xFF};
    DictFilterCache and_filter{scache, eval, &sevals, FilterBitCombine::kAnd};
    OmniParquetRleDecoder and_dec(small.data(), static_cast<int>(small.size()), 1);
    int32_t and_out[4] = {};
    int32_t and_off = 0;
    int evals_before = sevals;
    ASSERT_EQ(and_dec.GetBatchWithDict(sdict, 2, and_out, 4, and_bits, &and_off, &and_filter), 4);
    EXPECT_EQ(sevals, evals_before);
    EXPECT_TRUE(simd::GetFilterBit(and_bits, 0));
    EXPECT_FALSE(simd::GetFilterBit(and_bits, 2));
    uint8_t or_bits[1] = {0x08};
    DictFilterCache or_filter{scache, eval, &sevals, FilterBitCombine::kOr};
    OmniParquetRleDecoder or_dec(small.data(), static_cast<int>(small.size()), 1);
    int32_t or_out[4] = {};
    int32_t or_off = 0;
    ASSERT_EQ(or_dec.GetBatchWithDict(sdict, 2, or_out, 4, or_bits, &or_off, &or_filter), 4);
    EXPECT_TRUE(simd::GetFilterBit(or_bits, 0));
    EXPECT_TRUE(simd::GetFilterBit(or_bits, 1));
    EXPECT_FALSE(simd::GetFilterBit(or_bits, 2));
    EXPECT_TRUE(simd::GetFilterBit(or_bits, 3));

    auto renc = EncodeRepeatedRun(16, 1, 1);
    OmniParquetRleDecoder rdec(renc.data(), static_cast<int>(renc.size()), 1);
    const int32_t rdict[] = {100, 200};
    uint8_t rcache[2 + 4];
    std::memset(rcache, static_cast<int>(FilterResult::kUnknown), sizeof(rcache));
    int revals = 0;
    auto req = [](void* ctx, const void* p) {
        ++*static_cast<int*>(ctx);
        return *static_cast<const int32_t*>(p) == 200;
    };
    DictFilterCache rfilter{rcache, req, &revals, FilterBitCombine::kSet};
    int32_t rout[16];
    uint8_t rbits[2] = {};
    int32_t roff = 0;
    ASSERT_EQ(rdec.GetBatchWithDict(rdict, 2, rout, 16, rbits, &roff, &rfilter), 16);
    EXPECT_EQ(revals, 1);
    EXPECT_EQ(rcache[0], static_cast<uint8_t>(FilterResult::kUnknown));
    EXPECT_EQ(rcache[1], static_cast<uint8_t>(FilterResult::kSuccess));
    for (int i = 0; i < 16; ++i) {
        EXPECT_EQ(rout[i], 200);
        EXPECT_TRUE(simd::GetFilterBit(rbits, i));
    }

    // pack_hits: write only passing rows, still fill bitMark for every input row
    {
        OmniParquetRleDecoder pdec(encoded.data(), static_cast<int>(encoded.size()), 3);
        uint8_t pcache[8 + 4];
        std::memset(pcache, static_cast<int>(FilterResult::kUnknown), sizeof(pcache));
        int pevals = 0;
        DictFilterCache pfilter{pcache, eval, &pevals, FilterBitCombine::kSet, true};
        std::vector<int32_t> pout(32, -1);
        uint8_t pbits[4] = {};
        int32_t poff = 0;
        int32_t packed_n = -1;
        ASSERT_EQ(pdec.GetBatchWithDict(dict, 8, pout.data(), 32, pbits, &poff, &pfilter, &packed_n), 32);
        EXPECT_EQ(poff, 32);
        EXPECT_EQ(packed_n, 20);  // i%8 < 5 → 5 of every 8, four times
        EXPECT_EQ(pevals, 8);
        int32_t w = 0;
        for (int i = 0; i < 32; ++i) {
            EXPECT_EQ(simd::GetFilterBit(pbits, i), dict[idx[i]] < 5) << "i=" << i;
            if (dict[idx[i]] < 5) {
                EXPECT_EQ(pout[w++], dict[idx[i]]);
            }
        }
        EXPECT_EQ(w, 20);
        EXPECT_EQ(pout[20], -1);
    }
}

TEST(ParquetTypedRecordReader, DictCache) {
    using common::AndPredicateCondition;
    using common::GREATER_THAN_OR_EQUAL;
    using common::IS_NOT_NULL;
    using common::LESS_THAN;
    using common::LeafPredicateCondition;
    std::vector<int32_t> values(32);
    for (int i = 0; i < 32; ++i) values[i] = i % 8;
    {
        auto ge = std::make_unique<LeafPredicateCondition<int32_t>>(GREATER_THAN_OR_EQUAL, 0, 0);
        auto lt = std::make_unique<LeafPredicateCondition<int32_t>>(LESS_THAN, 0, 5);
        AndPredicateCondition pred(std::move(ge), std::move(lt));
        auto opened = ReadInt32DictCache(WriteInt32Parquet(values, {}, DictWriteOpts(false)), pred, 32);
        EXPECT_TRUE(opened.rec->DictCacheFilledBits());
        auto *vec = dynamic_cast<Vector<int32_t> *>(opened.rec->GetBaseVec());
        uint8_t *bits = pred.MutableBitMark();
        ASSERT_NE(vec, nullptr);
        for (int i = 0; i < 32; ++i) {
            EXPECT_EQ(vec->GetValue(i), values[i]);
            EXPECT_EQ(simd::GetFilterBit(bits, i), values[i] < 5) << "i=" << i;
        }
        delete vec;
    }
    {
        LeafPredicateCondition<int32_t> pred(GREATER_THAN_OR_EQUAL, 0, 4);
        auto opened = ReadInt32DictCache(WriteInt32Parquet(values, {}, DictWriteOpts(true)), pred, 32);
        EXPECT_TRUE(opened.rec->DictCacheFilledBits());
        uint8_t *bits = pred.MutableBitMark();
        for (int i = 0; i < 32; ++i) EXPECT_EQ(simd::GetFilterBit(bits, i), values[i] >= 4) << "i=" << i;
        delete opened.rec->GetBaseVec();
    }
    {
        std::vector<int32_t> v = {10, 20, 30, 40};
        std::vector<bool> is_null = {false, true, false, false};
        auto ge = std::make_unique<LeafPredicateCondition<int32_t>>(GREATER_THAN_OR_EQUAL, 0, 0);
        auto nn = std::make_unique<LeafPredicateCondition<int32_t>>(IS_NOT_NULL, 0, 0);
        AndPredicateCondition pred(std::move(ge), std::move(nn));
        auto opened = ReadInt32DictCache(WriteInt32Parquet(v, is_null, DictWriteOpts(true)), pred, 4);
        // Spaced pages skip dict-cache; DecodeSpaced still expands nulls. compute() fills bitMark.
        EXPECT_FALSE(opened.rec->DictCacheFilledBits());
        auto *vec = dynamic_cast<Vector<int32_t> *>(opened.rec->GetBaseVec());
        ASSERT_NE(vec, nullptr);
        EXPECT_TRUE(vec->IsNull(1));
        EXPECT_EQ(vec->GetValue(0), 10);
        EXPECT_EQ(vec->GetValue(2), 30);
        EXPECT_EQ(vec->GetValue(3), 40);
        delete vec;
    }
    {
        LeafPredicateCondition<int32_t> pred(GREATER_THAN_OR_EQUAL, 0, 4);
        auto opened = ReadInt32DictCache(WriteInt32Parquet({1, 2, 3, 4, 5, 6, 7, 8}, {}, WriteOpts{}), pred, 8);
        EXPECT_FALSE(opened.rec->DictCacheFilledBits());
        delete opened.rec->GetBaseVec();
    }
    {
        auto ge = std::make_unique<LeafPredicateCondition<int32_t>>(GREATER_THAN_OR_EQUAL, 0, 0);
        auto lt = std::make_unique<LeafPredicateCondition<int32_t>>(LESS_THAN, 0, 5);
        AndPredicateCondition pred(std::move(ge), std::move(lt));
        auto opened = OpenColumnReader(WriteInt32Parquet(values, {}, DictWriteOpts(false)), arrow::int32());
        pred.init(32);
        std::memset(pred.MutableBitMark(), 0, omniruntime::BitUtil::Nbytes(32));
        opened.rec->SetDictCacheFilter(&pred, 0, pred.MutableBitMark(), 32, FilterBitCombine::kSet, true);
        opened.rec->Reserve(opened.num_rows);
        EXPECT_EQ(opened.rec->ReadRecords(opened.num_rows), opened.num_rows);
        EXPECT_TRUE(opened.rec->DictCacheFilledBits());
        EXPECT_TRUE(opened.rec->UsedPackedSelect());
        auto *vec = dynamic_cast<Vector<int32_t> *>(opened.rec->GetBaseVec());
        ASSERT_NE(vec, nullptr);
        ASSERT_EQ(vec->GetSize(), 20);
        int32_t w = 0;
        uint8_t *bits = pred.MutableBitMark();
        for (int i = 0; i < 32; ++i) {
            EXPECT_EQ(simd::GetFilterBit(bits, i), values[i] < 5) << "i=" << i;
            if (values[i] < 5) {
                EXPECT_EQ(vec->GetValue(w++), values[i]);
            }
        }
        delete vec;
    }
}

TEST(ParquetTypedRecordReader, DictCacheInvalidatesAcrossRowGroups) {
    using common::AndPredicateCondition;
    using common::GREATER_THAN_OR_EQUAL;
    using common::LESS_THAN;
    using common::LeafPredicateCondition;
    const int card = 64, n0 = 128, n1 = 64;
    std::vector<int32_t> rg0(n0), rg1(n1);
    for (int i = 0; i < n0; ++i) rg0[i] = i % card;
    for (int i = 0; i < n1; ++i) rg1[i] = card - 1 - i;
    auto o = OpenInt32TwoRg(WriteInt32TwoRowGroups(rg0, rg1, DictWriteOpts(false)));
    auto ge = std::make_unique<LeafPredicateCondition<int32_t>>(GREATER_THAN_OR_EQUAL, 0, 0);
    auto lt = std::make_unique<LeafPredicateCondition<int32_t>>(LESS_THAN, 0, 32);
    AndPredicateCondition pred(std::move(ge), std::move(lt));
    uint8_t *bits = ReadTwoRgDictCache(o, pred, n0, n1);
    EXPECT_TRUE(o.rec->DictCacheFilledBits());
    auto *vec = dynamic_cast<Vector<int32_t> *>(o.rec->GetBaseVec());
    ASSERT_NE(vec, nullptr);
    ASSERT_EQ(vec->GetSize(), n0 + n1);
    for (int i = 0; i < n0; ++i) {
        EXPECT_EQ(vec->GetValue(i), rg0[i]);
        EXPECT_EQ(simd::GetFilterBit(bits, i), rg0[i] < 32) << "rg0 i=" << i;
    }
    for (int i = 0; i < n1; ++i) {
        EXPECT_EQ(vec->GetValue(n0 + i), rg1[i]);
        EXPECT_EQ(simd::GetFilterBit(bits, n0 + i), rg1[i] < 32) << "rg1 i=" << i;
    }
    delete vec;

    const int n = 64;
    std::vector<int32_t> a(n), b(n);
    for (int i = 0; i < n; ++i) {
        a[i] = i;
        b[i] = 100 + i;
    }
    auto o2 = OpenInt32TwoRg(WriteInt32TwoRowGroups(a, b, DictWriteOpts(false)));
    LeafPredicateCondition<int32_t> pred2(LESS_THAN, 0, 32);
    uint8_t *bits2 = ReadTwoRgDictCache(o2, pred2, n, n);
    EXPECT_TRUE(o2.rec->DictCacheFilledBits());
    for (int i = 0; i < n; ++i) {
        EXPECT_EQ(simd::GetFilterBit(bits2, i), a[i] < 32) << "rg0 i=" << i;
        EXPECT_FALSE(simd::GetFilterBit(bits2, n + i)) << "rg1 i=" << i;
    }
    delete o2.rec->GetBaseVec();
}
