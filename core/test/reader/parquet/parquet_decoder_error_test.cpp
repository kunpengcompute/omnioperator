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

#include <gtest/gtest.h>
#include <parquet/exception.h>
#include <initializer_list>
#include <stdexcept>
#include <vector>

#include "parquet_test_helpers.h"
#include "reader/parquet/ParquetDecoder.h"
#include "util/bit_util.h"

using omniruntime::parquet_test::EncodeRepeatedRun;
using omniruntime::reader::ParquetDictDecoderImpl;
using omniruntime::reader::ParquetPlainDecoder;

namespace {

std::vector<uint8_t> MakeRleDictPage(uint8_t bit_width, uint32_t count, uint32_t value) {
    const auto encoded = EncodeRepeatedRun(count, value, 1);
    std::vector<uint8_t> page;
    page.reserve(encoded.size() + 1);
    page.push_back(bit_width);
    page.insert(page.end(), encoded.begin(), encoded.end());
    return page;
}

void BindInt32Dictionary(ParquetDictDecoderImpl<::parquet::Int32Type> &decoder,
        ParquetPlainDecoder<::parquet::Int32Type> &plain, const int32_t *dict_vals, int dict_n) {
    plain.SetData(dict_n, reinterpret_cast<const uint8_t *>(dict_vals),
            static_cast<int>(sizeof(int32_t) * dict_n));
    decoder.SetDict(&plain);
}

void SetBits(uint8_t *bits, std::initializer_list<int> indexes) {
    for (int i : indexes) {
        omniruntime::BitUtil::SetBit(bits, i, true);
    }
}

}  // namespace

TEST(ParquetDictDecoderImpl, DecodeAndDecodeSpacedFromPublicApi) {
    ParquetDictDecoderImpl<::parquet::Int32Type> empty(nullptr);
    EXPECT_NO_THROW(empty.SetData(0, nullptr, 0));
    int32_t indices[1] = {-1};
    EXPECT_EQ(empty.DecodeIndices(0, indices), 0);

    int32_t dict_vals[] = {10, 20, 30};
    auto page = MakeRleDictPage(1, 16, 1);

    ParquetPlainDecoder<::parquet::Int32Type> plain(nullptr);
    ParquetDictDecoderImpl<::parquet::Int32Type> decoder(nullptr);
    BindInt32Dictionary(decoder, plain, dict_vals, 3);
    decoder.SetData(16, page.data(), static_cast<int>(page.size()));

    int32_t out[16];
    ASSERT_EQ(decoder.Decode(out, 16), 16);
    for (int i = 0; i < 16; ++i) {
        EXPECT_EQ(out[i], 20);
    }

    const int32_t *dict_ptr = nullptr;
    int32_t dict_len = 0;
    decoder.GetDictionary(&dict_ptr, &dict_len);
    ASSERT_EQ(dict_len, 3);
    ASSERT_NE(dict_ptr, nullptr);
    EXPECT_EQ(dict_ptr[1], 20);

    ParquetPlainDecoder<::parquet::Int32Type> plain2(nullptr);
    ParquetDictDecoderImpl<::parquet::Int32Type> spaced(nullptr);
    BindInt32Dictionary(spaced, plain2, dict_vals, 3);
    spaced.SetData(16, page.data(), static_cast<int>(page.size()));
    int32_t spaced_out[16];
    ASSERT_EQ(spaced.DecodeSpaced(spaced_out, 16, 0, nullptr, 0), 16);
    for (int i = 0; i < 16; ++i) {
        EXPECT_EQ(spaced_out[i], 20);
    }
}

TEST(ParquetDictDecoderImpl, DecodeSpacedExpandsNulls) {
    int32_t dict_vals[] = {10, 20, 30};
    ParquetPlainDecoder<::parquet::Int32Type> plain(nullptr);
    ParquetDictDecoderImpl<::parquet::Int32Type> decoder(nullptr);
    BindInt32Dictionary(decoder, plain, dict_vals, 3);

    auto page = MakeRleDictPage(1, 3, 1);
    decoder.SetData(5, page.data(), static_cast<int>(page.size()));

    int32_t out[5] = {};
    uint8_t nulls[1] = {0};
    SetBits(nulls, {1, 3});
    ASSERT_EQ(decoder.DecodeSpaced(out, 5, 2, nulls, 0), 5);
    EXPECT_EQ(out[0], 20);
    EXPECT_EQ(out[2], 20);
    EXPECT_EQ(out[4], 20);
    EXPECT_EQ(decoder.values_left(), 0);
}

TEST(ParquetDictDecoderImpl, DecodeIndicesFromPublicApi) {
    auto page = MakeRleDictPage(1, 8, 2);
    ParquetDictDecoderImpl<::parquet::Int32Type> decoder(nullptr);
    decoder.SetData(8, page.data(), static_cast<int>(page.size()));
    int32_t indices[8];
    ASSERT_EQ(decoder.DecodeIndices(8, indices), 8);
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(indices[i], 2);
    }
}

TEST(ParquetPlainDecoder, DecodeSpaced) {
    int32_t dense[] = {7, 8, 9};
    ParquetPlainDecoder<::parquet::Int32Type> decoder(nullptr);
    decoder.SetData(3, reinterpret_cast<const uint8_t *>(dense), static_cast<int>(sizeof(dense)));

    int32_t out[5] = {0, 0, 0, 0, 0};
    uint8_t nulls[1] = {0};
    SetBits(nulls, {1, 3});
    ASSERT_EQ(decoder.DecodeSpaced(out, 5, 2, nulls, 0), 5);
    EXPECT_EQ(out[0], 7);
    EXPECT_EQ(out[2], 8);
    EXPECT_EQ(out[4], 9);

    ParquetPlainDecoder<::parquet::Int32Type> all_null(nullptr);
    all_null.SetData(0, nullptr, 0);
    int32_t null_out[3] = {1, 2, 3};
    uint8_t all_nulls[1] = {0};
    SetBits(all_nulls, {0, 1, 2});
    ASSERT_EQ(all_null.DecodeSpaced(null_out, 3, 3, all_nulls, 0), 3);

    int32_t dense2[] = {4, 5};
    ParquetPlainDecoder<::parquet::Int32Type> none(nullptr);
    none.SetData(2, reinterpret_cast<const uint8_t *>(dense2), static_cast<int>(sizeof(dense2)));
    int32_t out2[2] = {0, 0};
    ASSERT_EQ(none.DecodeSpaced(out2, 2, 0, nullptr, 0), 2);
    EXPECT_EQ(out2[0], 4);
    EXPECT_EQ(out2[1], 5);
    EXPECT_EQ(none.values_left(), 0);
    EXPECT_EQ(none.encoding(), ::parquet::Encoding::PLAIN);
}

TEST(ParquetDictDecoderImpl, InvalidAndTruncatedInputThrows) {
    ParquetDictDecoderImpl<::parquet::Int32Type> decoder(nullptr);
    uint8_t bad_width[] = {33};
    EXPECT_THROW(decoder.SetData(1, bad_width, 1), ::parquet::ParquetException);

    int32_t dict_vals[] = {10, 20, 30};
    ParquetPlainDecoder<::parquet::Int32Type> plain(nullptr);
    ParquetDictDecoderImpl<::parquet::Int32Type> rle(nullptr);
    BindInt32Dictionary(rle, plain, dict_vals, 3);
    std::vector<uint8_t> page = {1, 0x03};
    rle.SetData(8, page.data(), static_cast<int>(page.size()));
    int32_t out[8] = {};
    EXPECT_THROW(rle.Decode(out, 8), ::parquet::ParquetException);

    ParquetDictDecoderImpl<::parquet::Int32Type> idx(nullptr);
    idx.SetData(8, page.data(), static_cast<int>(page.size()));
    int32_t indices[8] = {};
    EXPECT_THROW(idx.DecodeIndices(8, indices), ::parquet::ParquetException);
}
