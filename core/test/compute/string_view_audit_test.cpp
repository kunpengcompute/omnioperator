/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#include "vector/string_view_audit.h"
#include "gtest/gtest.h"
#include "type/data_types.h"
#include "vector/string_view.h"

using namespace omniruntime::vec;
using namespace omniruntime::type;

TEST(StringViewAuditTest, ValidatesEveryBatchAndKeepsUnobservedSeparate)
{
    StringViewAudit audit("strict");
    DataTypes types(std::vector<DataTypePtr>{std::make_shared<StringViewDataType>()});
    audit.Declare("scan/output", types);
    EXPECT_EQ(audit.Snapshot()["edges"][0]["status"], "UNOBSERVED");
    VectorBatch batch(2);
    auto strings = std::make_unique<Vector<StringView>>(2);
    strings->SetValue(0, StringView("a"));
    strings->SetValue(1, StringView("a_long_owned_string_value"));
    batch.Append(strings.release());
    audit.Check("scan/output", &batch);
    audit.Check("scan/output", &batch);
    EXPECT_EQ(audit.Snapshot()["edges"][0]["status"], "PASS");
    EXPECT_EQ(audit.Snapshot()["edges"][0]["batches"], 2);
    VectorBatch wrong(2);
    wrong.Append(new Vector<int32_t>(2));
    EXPECT_THROW(audit.Check("scan/output", &wrong), std::exception);
}

TEST(StringViewAuditTest, RejectsVarcharAndInvalidMode)
{
    EXPECT_THROW(StringViewAudit("typo"), std::invalid_argument);
    StringViewAudit strict("strict");
    DataTypes types(std::vector<DataTypePtr>{VarcharDataType::Instance()});
    EXPECT_THROW(strict.Declare("project/output", types), std::exception);
    StringViewAudit report("report");
    report.Declare("project/output", types);
    EXPECT_EQ(report.Snapshot()["edges"][0]["status"], "FAIL");
}

TEST(StringViewAuditTest, RecursesIntoArraysAndDoesNotCountZeroRowsAsCoverage)
{
    StringViewAudit audit("strict");
    auto sv = std::make_shared<StringViewDataType>();
    DataTypes types(std::vector<DataTypePtr>{std::make_shared<ArrayType>(sv)});
    audit.Declare("expand/output", types);
    VectorBatch empty(0);
    empty.Append(new ArrayVector(0, std::make_shared<Vector<StringView>>(0)));
    audit.Check("expand/output", &empty);
    EXPECT_EQ(audit.Snapshot()["edges"][0]["status"], "UNOBSERVED");
    StringViewAudit other("strict");
    EXPECT_TRUE(other.Snapshot()["edges"].empty());
    DataTypes bad(std::vector<DataTypePtr>{std::make_shared<ArrayType>(VarcharDataType::Instance())});
    EXPECT_THROW(other.Declare("nested/output", bad), std::exception);
}

TEST(StringViewAuditTest, ReportModeRecordsMissingVectorsWithoutFailingTheTask)
{
    StringViewAudit audit("report");
    VectorBatch batch(1);
    batch.Append(nullptr);
    EXPECT_NO_THROW(audit.Check("broken/output", &batch));
    EXPECT_EQ(audit.Snapshot()["edges"][0]["status"], "FAIL");
    StringViewAudit strict("strict");
    EXPECT_THROW(strict.Check("broken/output", &batch), std::exception);
    StringViewAudit off("off");
    EXPECT_NO_THROW(off.Check("broken/output", &batch));
    EXPECT_TRUE(off.Snapshot()["edges"].empty());
}

TEST(StringViewAuditTest, RecursesThroughMapAndRowSchemas)
{
    StringViewAudit audit("strict");
    auto key = std::make_shared<Vector<StringView>>(1);
    key->SetValue(0, StringView("map_key"));
    auto value = std::make_shared<Vector<int32_t>>(1);
    value->SetValue(0, 7);
    auto* map = new MapVector(1, key, value);
    std::vector<DataTypePtr> children{StringViewDataType::Instance()};
    auto rowType = std::make_shared<RowType>(children, std::vector<std::string>{"s"});
    auto rowValue = std::make_shared<Vector<StringView>>(1);
    rowValue->SetValue(0, StringView("row_non_inline_owned_value"));
    auto* row = new RowVector(1, std::vector<std::shared_ptr<BaseVector>>{rowValue});
    DataTypes types(std::vector<DataTypePtr>{
        std::make_shared<MapType>(StringViewDataType::Instance(), IntDataType::Instance()), rowType});
    audit.Declare("nested/output", types);
    VectorBatch batch(1);
    batch.Append(map);
    batch.Append(row);
    EXPECT_NO_THROW(audit.Check("nested/output", &batch));
    EXPECT_EQ(audit.Snapshot()["edges"][0]["status"], "PASS");
}

TEST(StringViewAuditTest, FilterCountersAccumulateDriversWithoutDoubleCounting)
{
    StringViewAudit audit("report");
    audit.ObserveFilter("join/output", 2, 1500, 1024, 1);
    audit.ObserveFilter("join/output", 2, 1500, 1024, 1);
    audit.ObserveFilter("join/output", 1, 300, 300, 2);
    audit.ObserveFilter("join/output", 0, 0, 0, 3);
    audit.ObserveFilter("join/output", 3, 1700, 1024, 1);
    const auto edge = audit.Snapshot()["edges"][0];
    EXPECT_EQ(edge["join_filter"]["calls"], 4);
    EXPECT_EQ(edge["join_filter"]["candidate_rows"], 2000);
    EXPECT_EQ(edge["join_filter"]["max_batch_rows"], 1024);
    EXPECT_EQ(edge["status"], "UNOBSERVED");
}
