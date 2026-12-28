/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 */

#include "operator/hashmap/vector_analyzer.h"
#include <vector>
#include "gtest/gtest.h"
#include "util/test_util.h"
#include "vector/unsafe_vector.h"
#include "vector/vector_helper.h"

using namespace std;
using namespace omniruntime::vec;
using namespace omniruntime::op;
using namespace omniruntime::TestUtil;

namespace VectorAnalyzerTest {

const int32_t DATA_SIZE = 3;

TEST(VectorAnalyzerTest, TestHashMode)
{
    ConfigUtil::SetAggHashTableRule(AggHashTableRule::ARRAY);
    int32_t data01[DATA_SIZE] = {0, 1, 2};      // int
    double data02[DATA_SIZE] = {6.6, 5.5, 4.4}; // double
    int64_t data03[DATA_SIZE] = {1, 2, 3};      // long
    int64_t data04[DATA_SIZE] = {11, 22, 33};   // decimal64

    // check data type
    // two columnar not support
    std::vector<DataTypePtr> types1 = {IntType(), DoubleType()};
    DataTypes sourceTypes1(types1);
    VectorBatch* vecBatch1 = CreateVectorBatch(sourceTypes1, DATA_SIZE, data01, data02);
    std::vector<ColumnIndex> groupByIndex1(2, ColumnIndex());
    groupByIndex1[0] = {0, IntType(), IntType()};
    groupByIndex1[1] = {1, DoubleType(), DoubleType()};
    auto vector_analyzer1 = VectorAnalyzer(groupByIndex1);
    EXPECT_FALSE(vector_analyzer1.DecideHashMode(vecBatch1));
    EXPECT_FALSE(vector_analyzer1.IsArrayHashTableType());
    VectorHelper::FreeVecBatch(vecBatch1);

    // double data type not support
    std::vector<DataTypePtr> types2 = {DoubleType()};
    DataTypes sourceTypes2(types2);
    VectorBatch* vecBatch2 = CreateVectorBatch(sourceTypes2, DATA_SIZE, data02);
    std::vector<ColumnIndex> groupByIndex2(1, ColumnIndex());
    groupByIndex2[0] = {0, DoubleType(), DoubleType()};
    auto vector_analyzer2 = VectorAnalyzer(groupByIndex2);
    EXPECT_FALSE(vector_analyzer2.DecideHashMode(vecBatch2));
    EXPECT_FALSE(vector_analyzer2.IsArrayHashTableType());
    VectorHelper::FreeVecBatch(vecBatch2);

    // long data type support
    std::vector<DataTypePtr> types3 = {LongType()};
    DataTypes sourceTypes3(types3);
    VectorBatch* vecBatch3 = CreateVectorBatch(sourceTypes3, DATA_SIZE, data03);
    std::vector<ColumnIndex> groupByIndex3(1, ColumnIndex());
    groupByIndex3[0] = {0, LongType(), LongType()};
    auto vector_analyzer3 = VectorAnalyzer(groupByIndex3);
    EXPECT_TRUE(vector_analyzer3.DecideHashMode(vecBatch3));
    EXPECT_TRUE(vector_analyzer3.IsArrayHashTableType());
    VectorHelper::FreeVecBatch(vecBatch3);

    // decimal64 data type support
    std::vector<DataTypePtr> types4 = {Decimal64Type(10, 2)};
    DataTypes sourceTypes4(types4);
    VectorBatch* vecBatch4 = CreateVectorBatch(sourceTypes4, DATA_SIZE, data04);
    std::vector<ColumnIndex> groupByIndex4(1, ColumnIndex());
    groupByIndex4[0] = {0, Decimal64Type(), Decimal64Type()};
    auto vector_analyzer4 = VectorAnalyzer(groupByIndex4);
    EXPECT_TRUE(vector_analyzer4.DecideHashMode(vecBatch4));
    EXPECT_TRUE(vector_analyzer4.IsArrayHashTableType());
    VectorHelper::FreeVecBatch(vecBatch4);

    // OMNI_BYTE must not enter array table (factory selects serialized hashmap).
    std::vector<DataTypePtr> types5 = {ByteType()};
    DataTypes sourceTypes5(types5);
    int8_t data05[DATA_SIZE] = {1, 1, 2};
    VectorBatch* vecBatch5 = CreateVectorBatch(sourceTypes5, DATA_SIZE, data05);
    std::vector<ColumnIndex> groupByIndex5(1, ColumnIndex());
    groupByIndex5[0] = {0, ByteType(), ByteType()};
    auto vector_analyzer5 = VectorAnalyzer(groupByIndex5);
    EXPECT_FALSE(vector_analyzer5.DecideHashMode(vecBatch5));
    EXPECT_FALSE(vector_analyzer5.IsArrayHashTableType());
    VectorHelper::FreeVecBatch(vecBatch5);
}

} // namespace VectorAnalyzerTest
