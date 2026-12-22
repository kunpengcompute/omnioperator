/**
 * Copyright (C) 2026-2026. Huawei Technologies Co., Ltd. All rights reserved.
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

// The ORC column writers take CONST-encoded columns. A lazy IF/CASE evaluated by the vectorized
// expression engine returns its literal branch as a ConstVector when every row of a batch picks the
// same branch (e.g. `case when x is not null then 1 else 0 end` with no match in the batch); writing
// such a column used to fail with "Failed to cast to IntegerVectorBatch". Each test writes CONST
// columns next to a flat column and reads the file back.

#include <gtest/gtest.h>
#include <vector/vector_common.h>
#include <memory>
#include <orc/Type.hh>
#include <string>
#include "orc/OrcFile.hh"
#include "reader/orc/OmniRowReaderImpl.hh"
#include "reader/orc/OmniWriter.hh"
#include "reader/orc/OrcFileOverride.hh"
#include "scan_test.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"

#include "vector/string_view.h"

using namespace omniruntime::vec;
using namespace omniruntime::writer;
using namespace omniruntime::reader;

namespace {
using OmniVarcharVector = Vector<LargeStringContainer<std::string_view>>;

class ConstVectorWriteTest : public testing::Test {
protected:
    std::string filename;
    std::vector<BaseVector*> readBatch;

    void SetUp() override
    {
        setenv("TZ", "Asia/Shanghai", 1);
        tzset();
        filename = "/tmp/omni_test/const_write_test_" + std::to_string(std::time(nullptr)) + "_" +
                   ::testing::UnitTest::GetInstance()->current_test_info()->name() + ".orc";
    }

    void TearDown() override
    {
        for (auto v : readBatch) {
            delete v;
        }
        readBatch.clear();
        remove(filename.c_str());
    }

    // rowIndexStride smaller than the batch makes the writer add the batch in several
    // (offset, count) chunks, so the CONST columns are written at non-zero offsets too.
    void Write(std::unique_ptr<orc::Type> schema, const std::vector<BaseVector*>& cols, int32_t numRows,
               uint64_t rowIndexStride)
    {
        UriInfo uri("file", filename, "", "-1");
        std::unique_ptr<orc::OutputStream> outStream = writeFileOverride(uri);
        orc::WriterOptions options;
        options.setMemoryPool(orc::getDefaultPool());
        options.setStripeSize(67108864);
        options.setTimezoneName("GMT");
        options.setRowIndexStride(rowIndexStride);
        std::unique_ptr<OmniWriter> writer = createOmniWriter(*schema, outStream.get(), options);
        auto rowVec = std::make_unique<RowVector>(numRows, cols);
        for (int32_t i = 0; i < numRows; ++i) {
            rowVec->SetNotNull(i);
        }
        writer->add(rowVec.get(), 0, numRows);
        writer->close();
    }

    void Read(int32_t numRows)
    {
        orc::ReaderOptions readerOpts;
        std::unique_ptr<orc::Reader> reader =
            omniCreateReader(readFileOverride(UriInfo("file", filename, "", "-1")), readerOpts);
        orc::RowReaderOptions rowOpts;
        std::unique_ptr<common::JulianGregorianRebase> julian;
        std::unique_ptr<common::PredicateCondition> pred;
        auto readerImpl = dynamic_cast<OmniReaderImpl*>(reader.get());
        ASSERT_NE(readerImpl, nullptr);
        auto rowReader = readerImpl->createRowReader(rowOpts, julian, pred);
        auto omniRowReader = dynamic_cast<OmniRowReaderImpl*>(rowReader.get());
        ASSERT_NE(omniRowReader, nullptr);
        omniRowReader->next(&readBatch, nullptr, numRows);
    }

    static std::string_view StringAt(BaseVector* vec, int32_t row)
    {
        if (vec->GetEncoding() == OMNI_DICTIONARY) {
            return static_cast<Vector<DictionaryContainer<std::string_view>>*>(vec)->GetValue(row);
        }
        return static_cast<OmniVarcharVector*>(vec)->GetValue(row);
    }
};
} // namespace

// The Ctrip q3 shape: INT flags that are 0 for the whole batch, next to a flat key column.
TEST_F(ConstVectorWriteTest, IntConstColumnsNextToFlatColumn)
{
    const int32_t numRows = 2500;
    std::unique_ptr<orc::Type> schema = orc::createPrimitiveType(orc::TypeKind::STRUCT);
    schema->addStructField("orderid", orc::createPrimitiveType(orc::TypeKind::LONG));
    schema->addStructField("is_free", orc::createPrimitiveType(orc::TypeKind::INT));
    schema->addStructField("is_makeup", orc::createPrimitiveType(orc::TypeKind::INT));

    auto key = std::make_unique<Vector<int64_t>>(numRows);
    for (int32_t i = 0; i < numRows; ++i) {
        key->SetValue(i, 1000000L + i);
    }
    auto zero = std::make_unique<ConstVector<int32_t>>(0, omniruntime::type::OMNI_INT, numRows);
    auto one = std::make_unique<ConstVector<int32_t>>(1, omniruntime::type::OMNI_INT, numRows);
    Write(std::move(schema), {key.get(), zero.get(), one.get()}, numRows, 1000);

    Read(numRows);
    ASSERT_EQ(readBatch.size(), 3u);
    auto* r0 = dynamic_cast<Vector<int64_t>*>(readBatch[0]);
    auto* r1 = dynamic_cast<Vector<int32_t>*>(readBatch[1]);
    auto* r2 = dynamic_cast<Vector<int32_t>*>(readBatch[2]);
    ASSERT_NE(r0, nullptr);
    ASSERT_NE(r1, nullptr);
    ASSERT_NE(r2, nullptr);
    for (int32_t i = 0; i < numRows; ++i) {
        ASSERT_EQ(r0->GetValue(i), 1000000L + i) << "row " << i;
        ASSERT_FALSE(r1->IsNull(i)) << "row " << i;
        ASSERT_EQ(r1->GetValue(i), 0) << "row " << i;
        ASSERT_FALSE(r2->IsNull(i)) << "row " << i;
        ASSERT_EQ(r2->GetValue(i), 1) << "row " << i;
    }
}

TEST_F(ConstVectorWriteTest, NullConstColumns)
{
    const int32_t numRows = 64;
    std::unique_ptr<orc::Type> schema = orc::createPrimitiveType(orc::TypeKind::STRUCT);
    schema->addStructField("i", orc::createPrimitiveType(orc::TypeKind::INT));
    schema->addStructField("l", orc::createPrimitiveType(orc::TypeKind::LONG));
    schema->addStructField("s", orc::createPrimitiveType(orc::TypeKind::STRING));

    auto i32 = std::make_unique<ConstVector<int32_t>>(0, omniruntime::type::OMNI_INT, numRows);
    auto i64 = std::make_unique<ConstVector<int64_t>>(0, omniruntime::type::OMNI_LONG, numRows);
    auto str =
        std::make_unique<ConstVector<std::string_view>>(std::string_view(), omniruntime::type::OMNI_VARCHAR, numRows);
    i32->SetNulls(0, true, numRows);
    i64->SetNulls(0, true, numRows);
    str->SetNulls(0, true, numRows);
    Write(std::move(schema), {i32.get(), i64.get(), str.get()}, numRows, 10000);

    Read(numRows);
    ASSERT_EQ(readBatch.size(), 3u);
    for (int32_t i = 0; i < numRows; ++i) {
        ASSERT_TRUE(readBatch[0]->IsNull(i)) << "row " << i;
        ASSERT_TRUE(readBatch[1]->IsNull(i)) << "row " << i;
        ASSERT_TRUE(readBatch[2]->IsNull(i)) << "row " << i;
    }
}

TEST_F(ConstVectorWriteTest, LongDoubleAndVarcharConstColumns)
{
    const int32_t numRows = 1500;
    std::unique_ptr<orc::Type> schema = orc::createPrimitiveType(orc::TypeKind::STRUCT);
    schema->addStructField("l", orc::createPrimitiveType(orc::TypeKind::LONG));
    schema->addStructField("d", orc::createPrimitiveType(orc::TypeKind::DOUBLE));
    schema->addStructField("s", orc::createPrimitiveType(orc::TypeKind::STRING));

    const std::string text = "a_value_longer_than_twelve_bytes";
    auto i64 = std::make_unique<ConstVector<int64_t>>(42L, omniruntime::type::OMNI_LONG, numRows);
    auto dbl = std::make_unique<ConstVector<double>>(2.5, omniruntime::type::OMNI_DOUBLE, numRows);
    auto str = std::make_unique<ConstVector<std::string_view>>(std::string_view(text), omniruntime::type::OMNI_VARCHAR,
                                                               numRows);
    Write(std::move(schema), {i64.get(), dbl.get(), str.get()}, numRows, 1000);

    Read(numRows);
    ASSERT_EQ(readBatch.size(), 3u);
    auto* r0 = dynamic_cast<Vector<int64_t>*>(readBatch[0]);
    auto* r1 = dynamic_cast<Vector<double>*>(readBatch[1]);
    ASSERT_NE(r0, nullptr);
    ASSERT_NE(r1, nullptr);
    for (int32_t i = 0; i < numRows; ++i) {
        ASSERT_EQ(r0->GetValue(i), 42L) << "row " << i;
        ASSERT_EQ(r1->GetValue(i), 2.5) << "row " << i;
        ASSERT_EQ(StringAt(readBatch[2], i), text) << "row " << i;
    }
}

TEST_F(ConstVectorWriteTest, StringViewConstColumn)
{
    const int32_t numRows = 300;
    std::unique_ptr<orc::Type> schema = orc::createPrimitiveType(orc::TypeKind::STRUCT);
    schema->addStructField("inline_sv", orc::createPrimitiveType(orc::TypeKind::STRING));
    schema->addStructField("long_sv", orc::createPrimitiveType(orc::TypeKind::STRING));

    const std::string shortText = "apple";
    const std::string longText = "this_is_a_long_string_over_twelve";
    auto shortSv =
        std::make_unique<ConstVector<StringView>>(StringView(shortText.data(), static_cast<int32_t>(shortText.size())),
                                                  omniruntime::type::OMNI_STRING_VIEW, numRows);
    auto longSv =
        std::make_unique<ConstVector<StringView>>(StringView(longText.data(), static_cast<int32_t>(longText.size())),
                                                  omniruntime::type::OMNI_STRING_VIEW, numRows);
    Write(std::move(schema), {shortSv.get(), longSv.get()}, numRows, 100);

    Read(numRows);
    ASSERT_EQ(readBatch.size(), 2u);
    for (int32_t i = 0; i < numRows; ++i) {
        ASSERT_EQ(StringAt(readBatch[0], i), shortText) << "row " << i;
        ASSERT_EQ(StringAt(readBatch[1], i), longText) << "row " << i;
    }
}
