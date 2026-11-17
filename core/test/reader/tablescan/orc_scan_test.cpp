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
#include <algorithm>
#include <orc/sargs/SearchArgument.hh>
#include "scan_test.h"
#include <vector/vector_common.h>
#include "vector/vector_copy.h"
#include "reader/Reader.h"
#include "reader/ReaderFactory.h"
#include "reader/common/UriInfo.h"
#include "reader/orc/OrcFileOverride.hh"
#include "reader/ReaderOptions.h"
#include "reader/orc/OmniWriter.hh"
#include "util/type_util.h"

using omniruntime::reader::GetLiteral;
using omniruntime::reader::BuildLeaves;
using omniruntime::reader::PredicateOperatorType;

TEST(OrcSchemaMappingTest, ResolvesNormalizedScanNames)
{
    using namespace omniruntime::type;
    using namespace omniruntime::vec;
    using namespace omniruntime::reader;
    const std::string path = "/tmp/omni_test/orc_normalized_scan_names.orc";
    UriInfo uri("file", path, "", "-1");
    {
        auto stream = writeFileOverride(uri);
        auto schema = ::orc::createPrimitiveType(::orc::TypeKind::STRUCT);
        schema->addStructField("logHead.neId", ::orc::createPrimitiveType(::orc::TypeKind::LONG));
        schema->addStructField("logHead.cellId", ::orc::createPrimitiveType(::orc::TypeKind::INT));
        ::orc::WriterOptions writerOptions;
        auto writer = omniruntime::writer::createOmniWriter(*schema, stream.get(), writerOptions);
        auto neId = std::make_shared<Vector<int64_t>>(1);
        auto cellId = std::make_shared<Vector<int32_t>>(1);
        neId->SetValue(0, 944538);
        cellId->SetValue(0, 7);
        neId->SetNotNull(0);
        cellId->SetNotNull(0);
        std::vector<std::shared_ptr<BaseVector>> children = {neId, cellId};
        RowVector row(1, children);
        row.SetNotNull(0);
        writer->add(&row, 0, 1);
        writer->close();
    }
    auto options = std::make_shared<ReaderOptions>();
    options->ParseEnhanceJson("{}");
    options->SetUri(std::make_shared<UriInfo>("file", path, "", "-1"));
    options->SetOrcReaderOptions(std::make_shared<::orc::ReaderOptions>());
    auto rowOptions = std::make_shared<::orc::RowReaderOptions>();
    options->SetOrcRowReaderOptions(rowOptions);
    options->GetAllColumnsList() = {"logHead.neId", "logHead.cellId"};
    options->SetIncludedColumnsList({"logHead.cellId", "logHead.neId"});
    // Same normalization as ConverterUtils.collectAttributeNamesWithoutExprId.
    auto querySchema = ROW({"loghead.cellid", "loghead.neid"}, {IntType(), LongType()});
    options->SetRowType(querySchema);
    options->SetFileRowType(querySchema);
    auto reader = GetReaderFactory(omniruntime::codegen::FileFormat::ORC)->CreateReader(options);
    rowOptions->include(options->GetIncludedColumnsList());
    auto rowReader = reader->CreateRowReader();
    std::vector<BaseVector *> *batch = nullptr;
    const auto rowCount = rowReader->Next(&batch, nullptr, 4096);
    std::vector<std::unique_ptr<BaseVector>> columns;
    for (auto *column : *batch) columns.emplace_back(column);
    delete batch;
    remove(path.c_str());
    ASSERT_EQ(rowCount, 1);
    ASSERT_EQ(columns.size(), 2);
    ASSERT_FALSE(columns[0]->IsNull(0));
    ASSERT_FALSE(columns[1]->IsNull(0));
    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_INT>(columns[0].get(), 0), 7);
    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_LONG>(columns[1].get(), 0), 944538);
}

TEST(OrcSchemaMappingTest, ReordersDecodedColumnsByName)
{
    using namespace omniruntime::type;
    using namespace omniruntime::vec;
    using namespace omniruntime::reader;
    const std::vector<std::string> names = {"c1", "c2", "c4", "c13"};
    const std::vector<DataTypePtr> types = {IntType(), VarcharType(), LongType(), Date32Type()};
    auto read = [&](const std::vector<int> &fields, bool filter = false)
        -> std::vector<std::unique_ptr<BaseVector>> {
        auto options = std::make_shared<ReaderOptions>();
        nlohmann::json enhancement;
        if (filter) {
            const auto index = std::find(fields.begin(), fields.end(), 2) - fields.begin();
            nlohmann::json predicate = {{"op", common::GREATER_THAN}, {"index", index},
                {"dataType", OMNI_LONG}, {"value", "20000"}};
            enhancement["vecPredicateCondition"] = predicate.dump();
        }
        options->ParseEnhanceJson(enhancement.is_null() ? "{}" : enhancement.dump());
        options->SetBatchLen(4096);
        options->SetUri(std::make_shared<UriInfo>(
            "file", std::string(PROJECT_PATH) + "/../resources/orc_data_all_type", "", "-1"));
        options->SetOrcReaderOptions(std::make_shared<::orc::ReaderOptions>());
        auto rowOptions = std::make_shared<::orc::RowReaderOptions>();
        std::list<std::string> included;
        std::vector<std::string> outputNames;
        std::vector<DataTypePtr> outputTypes;
        for (int field : fields) {
            outputNames.push_back(field < 0 ? "missing" : names[field]);
            outputTypes.push_back(field < 0 ? IntType() : types[field]);
            included.push_back(outputNames.back());
        }
        rowOptions->include(included);
        options->SetIncludedColumnsList(included);
        options->GetAllColumnsList().assign(names.begin(), names.end());
        options->SetOrcRowReaderOptions(rowOptions);
        auto schema = ROW(std::move(outputNames), std::move(outputTypes));
        options->SetRowType(schema);
        options->SetFileRowType(schema);
        auto reader = GetReaderFactory(omniruntime::codegen::FileFormat::ORC)->CreateReader(options);
        rowOptions->include(options->GetIncludedColumnsList());
        auto rows = reader->CreateRowReader();
        std::vector<std::vector<std::unique_ptr<BaseVector>>> batches;
        int32_t totalRows = 0;
        while (true) {
            std::vector<BaseVector *> *batch = nullptr;
            const auto rowCount = rows->Next(&batch, nullptr, 4096);
            if (rowCount == 0) {
                delete batch;
                break;
            }
            std::vector<std::unique_ptr<BaseVector>> ownedBatch;
            ownedBatch.reserve(batch->size());
            for (auto *column : *batch) ownedBatch.emplace_back(column);
            totalRows += static_cast<int32_t>(rowCount);
            batches.emplace_back(std::move(ownedBatch));
            delete batch;
        }
        if (batches.empty()) return {};
        std::vector<std::unique_ptr<BaseVector>> result;
        result.reserve(batches.front().size());
        for (size_t column = 0; column < batches.front().size(); ++column) {
            auto merged = std::unique_ptr<BaseVector>(VectorHelper::CreateFlatVector(
                batches.front()[column]->GetTypeId(), totalRows));
            int32_t targetOffset = 0;
            for (const auto &batch : batches) {
                EXPECT_TRUE(copy::TryAppendRange(batch[column].get(), 0, batch[column]->GetSize(),
                    merged.get(), targetOffset));
                targetOffset += batch[column]->GetSize();
            }
            result.emplace_back(std::move(merged));
        }
        return result;
    };
    auto expected = read({0, 1, 2, 3});
    ASSERT_EQ(expected.size(), names.size());
    const std::vector<std::vector<int>> projections = {{2, 1, 3, 0}, {3, 0}, {-1, 2, 0}};
    for (const auto &fields : projections) {
        auto actual = read(fields);
        ASSERT_EQ(actual.size(), fields.size());
        for (size_t column = 0; column < fields.size(); ++column) {
            const int source = fields[column];
            ASSERT_EQ(actual[column]->GetSize(), expected[0]->GetSize());
            for (int row = 0; row < actual[column]->GetSize(); ++row) {
                if (source < 0) {
                    EXPECT_TRUE(actual[column]->IsNull(row));
                    continue;
                }
                ASSERT_EQ(actual[column]->GetTypeId(), expected[source]->GetTypeId());
                ASSERT_EQ(actual[column]->IsNull(row), expected[source]->IsNull(row));
                if (actual[column]->IsNull(row)) continue;
                if (source == 1) {
                    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_VARCHAR>(actual[column].get(), row),
                        VectorHelper::GetFlatValue<OMNI_VARCHAR>(expected[source].get(), row));
                } else if (source == 2) {
                    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_LONG>(actual[column].get(), row),
                        VectorHelper::GetFlatValue<OMNI_LONG>(expected[source].get(), row));
                } else {
                    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_INT>(actual[column].get(), row),
                        VectorHelper::GetFlatValue<OMNI_INT>(expected[source].get(), row));
                }
            }
        }
    }
    for (bool missingFirst : {false, true}) {
        auto filtered = read(missingFirst ? std::vector<int>{-1, 2, 0} : std::vector<int>{2, 0}, true);
        const int valueColumn = missingFirst ? 1 : 0;
        ASSERT_EQ(filtered.size(), valueColumn + 2);
        int selected = 0;
        for (int row = 0; row < expected[0]->GetSize(); ++row) {
            if (expected[2]->IsNull(row) || VectorHelper::GetFlatValue<OMNI_LONG>(expected[2].get(), row) <= 20000) continue;
            ASSERT_LT(selected, filtered[valueColumn]->GetSize());
            EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_LONG>(filtered[valueColumn].get(), selected),
                VectorHelper::GetFlatValue<OMNI_LONG>(expected[2].get(), row));
            EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_INT>(filtered[valueColumn + 1].get(), selected),
                VectorHelper::GetFlatValue<OMNI_INT>(expected[0].get(), row));
            if (missingFirst) EXPECT_TRUE(filtered[0]->IsNull(selected));
            ++selected;
        }
        EXPECT_EQ(selected, filtered[valueColumn]->GetSize());
    }
}

/* 
 * CREATE TABLE `orc_test` ( `c1` int, `c2` varChar(60), `c3` string, `c4` bigint,
 * `c5` char(40), `c6` float, `c7` double, `c8` decimal(9,8), `c9` decimal(18,5),
 * `c10` boolean, `c11` smallint, `c12` timestamp, `c13` date)stored as orc;
 * 
 * insert into  `orc_test` values (10, "varchar_1", "string_type_1", 10000, "char_1",
 * 11.11, 1111.1111, 121.1111, 131.1111, true, 11, '2021-12-01 01:00:11', '2021-12-01');
 * insert into  `orc_test` values (20, "varchar_2", NULL, 20000, "char_2",
 * 11.22, 1111.2222, 121.2222, 131.2222, true, 12, '2021-12-01 01:22:11', '2021-12-02');
 * insert into  `orc_test` values (30, "varchar_3", "string_type_3", NULL, "char_2",
 * 11.33, 1111.333, 121.3333, 131.2222, NULL, 13, '2021-12-01 01:33:11', '2021-12-03');
 * insert into  `orc_test` values (40, "varchar_4", "string_type_4", 40000, NULL,
 * 11.44, NULL, 121.2222, 131.44, false, 14, '2021-12-01 01:44:11', '2021-12-04');
 * insert into  `orc_test` values (50, "varchar_5", "string_type_5", 50000, "char_5",
 * 11.55, 1111.55, 121.55, 131.55, true, 15, '2021-12-01 01:55:11', '2021-12-05');
 * 
 */
class ScanTest : public testing::Test {
protected:
    // run before each case...
    virtual void SetUp() override
    {
        auto readerOpts = std::make_shared<omniruntime::reader::ReaderOptions>();
        readerOpts->ParseEnhanceJson("{}");

        auto orcReaderOptions = std::make_shared<::orc::ReaderOptions>();
        ::orc::MemoryPool *pool = ::orc::getDefaultPool();
        orcReaderOptions->setMemoryPool(*pool);
        orcReaderOptions->setTailLocation(std::numeric_limits<uint64_t>::max());
        const std::string SerializedFileTail = "";
        orcReaderOptions->setSerializedFileTail(SerializedFileTail);
        readerOpts->SetOrcReaderOptions(std::move(orcReaderOptions));
        readerOpts->SetOrcRowReaderOptions(std::make_shared<::orc::RowReaderOptions>());

        std::string filename = "/../resources/orc_data_all_type";
        filename = PROJECT_PATH + filename;
        auto uriInfo = std::make_shared<UriInfo>("file", filename, "", "-1");
        readerOpts->SetUri(uriInfo);

        omniruntime::type::RowTypePtr emptyRowType = omniruntime::type::ROW({}, {});
        omniruntime::type::RowTypePtr emptyFileRowType = omniruntime::type::ROW({}, {});
        readerOpts->SetRowType(emptyRowType);
        readerOpts->SetFileRowType(emptyFileRowType);

        std::unique_ptr<omniruntime::reader::Reader> reader =
                omniruntime::reader::GetReaderFactory(omniruntime::codegen::FileFormat::ORC)->CreateReader(readerOpts);

        std::list<std::string> includedColumns = {"c1", "c2", "c3", "c4", "c5", "c7", "c8", "c9", "c10", "c11", "c13"};
        readerOpts->GetOrcRowReaderOptions().include(includedColumns);

        auto readerPtr = static_cast<omniruntime::reader::Reader*>(reader.get());
        rowReader = readerPtr->CreateRowReader().release();
        omniruntime::reader::RowReader *rowReaderPtr = (omniruntime::reader::RowReader*) rowReader;
        rowReaderPtr->Next(&recordBatch, nullptr, 4096);
    }

    // run after each case...
    virtual void TearDown() override {
        if (recordBatch != nullptr) {
            for (auto vec : *recordBatch) {
                delete vec;
            }
            delete recordBatch;
            recordBatch = nullptr;
        }

        delete rowReader;
        rowReader = nullptr;
    }

    omniruntime::reader::RowReader *rowReader;
    std::vector<omniruntime::vec::BaseVector*>* recordBatch;
};

TEST_F(ScanTest, test_literal_get_long)
{
    ::orc::Literal tmpLit(0L);

    // test get long
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::LONG), "655361");
    ASSERT_EQ(tmpLit.getLong(), 655361);
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::LONG), "-655361");
    ASSERT_EQ(tmpLit.getLong(), -655361);
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::LONG), "0");
    ASSERT_EQ(tmpLit.getLong(), 0);
}

TEST_F(ScanTest, test_literal_get_float)
{
    ::orc::Literal tmpLit(0L);

    // test get float
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::FLOAT), "12345.6789");
    ASSERT_EQ(tmpLit.getFloat(), 12345.6789);
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::FLOAT), "-12345.6789");
    ASSERT_EQ(tmpLit.getFloat(), -12345.6789);
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::FLOAT), "0");
    ASSERT_EQ(tmpLit.getFloat(), 0);
}

TEST_F(ScanTest, test_literal_get_string)
{
    ::orc::Literal tmpLit(0L);

    // test get string
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::STRING), "testStringForLit");
    ASSERT_EQ(tmpLit.getString(), "testStringForLit");
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::STRING), "");
    ASSERT_EQ(tmpLit.getString(), "");
}

TEST_F(ScanTest, test_literal_get_date)
{
    ::orc::Literal tmpLit(0L);

    // test get date
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::DATE), "987654321");
    ASSERT_EQ(tmpLit.getDate(), 987654321);
}

TEST_F(ScanTest, test_literal_get_decimal)
{
    ::orc::Literal tmpLit(0L);

    // test get decimal
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::DECIMAL), "199999999999998.998000 22 6");
    ASSERT_EQ(tmpLit.getDecimal().toString(), "199999999999998.998000");
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::DECIMAL), "10.998000 10 6");
    ASSERT_EQ(tmpLit.getDecimal().toString(), "10.998000");
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::DECIMAL), "-10.998000 10 6");
    ASSERT_EQ(tmpLit.getDecimal().toString(), "-10.998000");
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::DECIMAL), "9999.999999 10 6");
    ASSERT_EQ(tmpLit.getDecimal().toString(), "9999.999999");
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::DECIMAL), "-0.000000 10 6");
    ASSERT_EQ(tmpLit.getDecimal().toString(), "0.000000");
}

TEST_F(ScanTest, test_literal_get_bool)
{
    ::orc::Literal tmpLit(0L);

    // test get bool
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::BOOLEAN), "true");
    ASSERT_EQ(tmpLit.getBool(), true);
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::BOOLEAN), "True");
    ASSERT_EQ(tmpLit.getBool(), true);
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::BOOLEAN), "false");
    ASSERT_EQ(tmpLit.getBool(), false);
    GetLiteral(tmpLit, (int)(::orc::PredicateDataType::BOOLEAN), "False");
    ASSERT_EQ(tmpLit.getBool(), false);
    std::string tmpStr = "";
    try {
        GetLiteral(tmpLit, (int)(::orc::PredicateDataType::BOOLEAN), "exception");
    } catch (std::exception &e) {
        tmpStr = e.what();
    }
    ASSERT_EQ(tmpStr, "Invalid input for stringToBool.");
}

TEST_F(ScanTest, test_correctness_intVec)
{
    // int type, "c1"
    auto *olbInt = (omniruntime::vec::Vector<int32_t> *)((*recordBatch)[0]);
    ASSERT_EQ(olbInt->GetValue(0), 10);
}

TEST_F(ScanTest, test_correctness_varCharVec)
{
    // varchar type, "c2"
    auto *olbVc = (omniruntime::vec::Vector<omniruntime::vec::LargeStringContainer<std::string_view>> *)(
            (*recordBatch)[1]);
    std::string_view actualStr = olbVc->GetValue(0);
    ASSERT_EQ(actualStr, "varchar_1");
}

TEST_F(ScanTest, test_correctness_stringVec)
{
    // string type, "c3"
    auto *olbStr = (omniruntime::vec::Vector<omniruntime::vec::LargeStringContainer<std::string_view>> *)(
            (*recordBatch)[2]);
    std::string_view actualStr = olbStr->GetValue(0);
    ASSERT_EQ(actualStr, "string_type_1");
}

TEST_F(ScanTest, test_correctness_longVec)
{
    // bigint type, "c4"
    auto *olbLong = (omniruntime::vec::Vector<int64_t> *)((*recordBatch)[3]);
    ASSERT_EQ(olbLong->GetValue(0), 10000);
}

TEST_F(ScanTest, test_correctness_charVec)
{
    // char type, "c5"
    auto *olbChar = (omniruntime::vec::Vector<omniruntime::vec::LargeStringContainer<std::string_view>> *)(
            (*recordBatch)[4]);
    std::string_view actualStr = olbChar->GetValue(0);
    ASSERT_EQ(actualStr, "char_1");
}

TEST_F(ScanTest, test_correctness_doubleVec)
{
    // double type, "c7"
    auto *olbDouble = (omniruntime::vec::Vector<double> *)((*recordBatch)[5]);
    ASSERT_EQ(olbDouble->GetValue(0), 1111.1111);
}

TEST_F(ScanTest, test_correctness_booleanVec)
{
    // boolean type, "c10"
    auto *olbBoolean = (omniruntime::vec::Vector<bool> *)((*recordBatch)[8]);
    ASSERT_EQ(olbBoolean->GetValue(0), true);
}

TEST_F(ScanTest, test_correctness_shortVec)
{
    // short type, "c11"
    auto *olbShort = (omniruntime::vec::Vector<short> *)((*recordBatch)[9]);
    ASSERT_EQ(olbShort->GetValue(0), 11);
}

TEST_F(ScanTest, test_build_leafs)
{
    std::vector<::orc::Literal> litList;
    std::string leafNameString;
    std::unique_ptr<::orc::SearchArgumentBuilder> builder = ::orc::SearchArgumentFactory::newBuilder();
    (*builder).startAnd();
    ::orc::Literal lit(100L);

    // test EQUALS
    BuildLeaves(PredicateOperatorType::EQUALS, litList, lit, "leaf-0", ::orc::PredicateDataType::LONG, *builder);

    // test LESS_THAN
    BuildLeaves(PredicateOperatorType::LESS_THAN, litList, lit, "leaf-1", ::orc::PredicateDataType::LONG, *builder);

    // test LESS_THAN_EQUALS
    BuildLeaves(PredicateOperatorType::LESS_THAN_EQUALS, litList, lit, "leaf-1", ::orc::PredicateDataType::LONG,
        *builder);

    // test NULL_SAFE_EQUALS
    BuildLeaves(PredicateOperatorType::NULL_SAFE_EQUALS, litList, lit, "leaf-1", ::orc::PredicateDataType::LONG,
        *builder);

    // test IS_NULL
    BuildLeaves(PredicateOperatorType::IS_NULL, litList, lit, "leaf-1", ::orc::PredicateDataType::LONG, *builder);

    // test BETWEEN
    std::string tmpStr = "";
    try {
        BuildLeaves(PredicateOperatorType::BETWEEN, litList, lit, "leaf-1", ::orc::PredicateDataType::LONG, *builder);
    } catch (std::exception &e) {
        tmpStr = e.what();
    }
    ASSERT_EQ(tmpStr, "table scan buildLeaves BETWEEN is not supported!");

    std::string result = ((*builder).end().build())->toString();
    std::string buildString =
        "leaf-0 = (leaf-0 = 100), leaf-1 = (leaf-1 < 100), leaf-2 = (leaf-1 <= 100), leaf-3 = (leaf-1 null_safe_= "
        "100), leaf-4 = (leaf-1 is null), expr = (and leaf-0 leaf-1 leaf-2 leaf-3 leaf-4)";

    ASSERT_EQ(buildString, result);
}
