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

// The ORC string/char/varchar column writers take StringView (OMNI_STRING_VIEW) vectors directly, flat
// or dictionary, in both direct and dictionary ORC encodings. Each test writes a StringView column and
// reads the file back as VARCHAR.

#include <gtest/gtest.h>
#include <vector/vector_common.h>
#include <memory>
#include <optional>
#include <orc/Type.hh>
#include "orc/OrcFile.hh"
#include "reader/orc/OmniRowReaderImpl.hh"
#include "reader/orc/OmniWriter.hh"
#include "reader/orc/OrcFileOverride.hh"
#include "scan_test.h"
#include "vector/string_view.h"
#include "vector/vector.h"
#include "vector/vector_helper.h"

using namespace omniruntime::vec;
using namespace omniruntime::writer;
using namespace omniruntime::reader;

namespace {
using OmniVarcharVector = Vector<LargeStringContainer<std::string_view>>;
using OmniStringViewVector = Vector<StringView>;

const std::vector<std::string> VALUES = {
    "apple",                             // inline
    "abcdefghijkl",                      // 12B inline boundary
    "this_is_a_long_string_over_twelve", // arena
    "",                                  // empty
    "x",                                 // null slot below
    "another_fairly_long_value_here_ok", // arena
    "apple"                              // repeat (dictionary encoding)
};
const std::vector<bool> NULLS = {false, false, false, false, true, false, false};

class StringViewWriteTest : public testing::Test {
protected:
    std::string filename;
    std::vector<BaseVector*> readBatch;

    void SetUp() override
    {
        setenv("TZ", "Asia/Shanghai", 1);
        tzset();
        filename = "/tmp/omni_test/sv_write_test_" + std::to_string(std::time(nullptr)) + "_" +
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

    static std::unique_ptr<OmniStringViewVector> MakeStringViewColumn()
    {
        const auto numRows = static_cast<int32_t>(VALUES.size());
        auto vec = std::make_unique<OmniStringViewVector>(numRows);
        for (int32_t i = 0; i < numRows; ++i) {
            if (NULLS[i]) {
                vec->SetNull(i);
            } else {
                vec->SetValue(i, StringView(VALUES[i].data(), static_cast<int32_t>(VALUES[i].size())));
                vec->SetNotNull(i);
            }
        }
        return vec;
    }

    // dictionaryThreshold 0.0 forces DIRECT encoding, 1.0 lets the writer pick DICTIONARY.
    void WriteColumn(BaseVector* column, std::unique_ptr<orc::Type> colType, double dictionaryThreshold)
    {
        const auto numRows = static_cast<int32_t>(column->GetSize());
        UriInfo uri("file", filename, "", "-1");
        std::unique_ptr<orc::OutputStream> outStream = writeFileOverride(uri);
        std::unique_ptr<orc::Type> schema = orc::createPrimitiveType(orc::TypeKind::STRUCT);
        schema->addStructField("c0", std::move(colType));

        orc::WriterOptions options;
        options.setMemoryPool(orc::getDefaultPool());
        options.setStripeSize(67108864);
        options.setTimezoneName("GMT");
        options.setDictionaryKeySizeThreshold(dictionaryThreshold);
        std::unique_ptr<OmniWriter> writer = createOmniWriter(*schema, outStream.get(), options);

        std::vector<BaseVector*> cols = {column};
        auto rowVec = std::make_unique<RowVector>(numRows, cols);
        for (int32_t i = 0; i < numRows; ++i) {
            rowVec->SetNotNull(i);
        }
        writer->add(rowVec.get(), 0, numRows);
        writer->close();
    }

    void ReadAsVarchar(int32_t numRows)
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

    // Reads the file back and checks each row against expected (nullopt = NULL).
    void ExpectRows(const std::vector<std::optional<std::string>>& expected)
    {
        const auto numRows = static_cast<int32_t>(expected.size());
        ReadAsVarchar(numRows);
        ASSERT_EQ(readBatch.size(), 1u);
        ASSERT_EQ(readBatch[0]->GetSize(), numRows);
        for (int32_t i = 0; i < numRows; ++i) {
            if (!expected[i].has_value()) {
                ASSERT_TRUE(readBatch[0]->IsNull(i)) << "row " << i;
                continue;
            }
            ASSERT_FALSE(readBatch[0]->IsNull(i)) << "row " << i;
            std::string_view actual;
            if (readBatch[0]->GetEncoding() == OMNI_DICTIONARY) {
                actual = static_cast<Vector<DictionaryContainer<std::string_view>>*>(readBatch[0])->GetValue(i);
            } else {
                actual = static_cast<OmniVarcharVector*>(readBatch[0])->GetValue(i);
            }
            ASSERT_EQ(actual, *expected[i]) << "row " << i;
        }
    }

    static std::vector<std::optional<std::string>> Expected(size_t maxBytes = std::string::npos)
    {
        std::vector<std::optional<std::string>> rows;
        for (size_t i = 0; i < VALUES.size(); ++i) {
            if (NULLS[i]) {
                rows.emplace_back(std::nullopt);
            } else {
                rows.emplace_back(VALUES[i].substr(0, maxBytes));
            }
        }
        return rows;
    }
};
} // namespace

TEST_F(StringViewWriteTest, WriteVarcharFromStringViewTruncates)
{
    auto column = MakeStringViewColumn();
    WriteColumn(column.get(), orc::createCharType(orc::TypeKind::VARCHAR, 8), 0.0);
    ExpectRows(Expected(8));
}
