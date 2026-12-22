/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2026. All rights reserved.
 * Description: Unit tests for MinBy aggregator: factory, ProcessGroup, GetSpillType,
 *              ExtractValuesForSpill, ProcessGroupUnspill for all supported scalar type pairs.
 */

#include <memory>
#include <vector>
#include <gtest/gtest.h>
#include <limits>
#include "operator/aggregation/aggregator/aggregator_factory.h"
#include "operator/aggregation/aggregator/aggregator_util.h"
#include "operator/aggregation/aggregator/aggregator.h"
#include "vector/vector_helper.h"
#include "type/data_type.h"
#include "type/decimal128.h"
#include "util/type_util.h"
#include "util/test_util.h"
#include "operator/execution_context.h"

namespace omniruntime {
using namespace omniruntime::vec;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace TestUtil;

static std::unique_ptr<AggregateState[]> NewAndInitState(Aggregator *agg, int32_t off = 0)
{
    auto state = std::make_unique<AggregateState[]>(agg->GetStateSize());
    agg->SetStateOffset(off);
    agg->InitState(state.get());
    return state;
}

template <typename T> static void CheckMinByFloatingKeys(DataTypePtr keyType)
{
    MinByAggregatorFactory factory;
    DataTypes input(std::vector<DataTypePtr>{IntType(), keyType});
    DataTypes output(std::vector<DataTypePtr>{IntType()});
    std::vector<int32_t> channels{0, 1};
    ExecutionContext context;
    auto agg = factory.CreateAggregator(input, output, channels, true, false, false);
    ASSERT_NE(agg, nullptr);
    agg->SetExecutionContext(&context);
    const T nan = std::numeric_limits<T>::quiet_NaN();
    const T inf = std::numeric_limits<T>::infinity();
    int32_t values[] = {1, 2, 3, 4, 5, 6, 7, 8, 9};
    T keys[] = {nan, nan, inf, -inf, nan, -T(0), T(0), nan, -inf};
    for (int mode = 0; mode < 3; ++mode) {
        auto state = NewAndInitState(agg.get());
        auto check = [&](int offset, int count, int expected) {
            auto *batch = CreateVectorBatch(input, count, values + offset, keys + offset);
            if (offset == 5) {
                batch->Get(1)->SetNull(2);
            } else if (offset == 8) {
                batch->Get(0)->SetNull(0);
            }
            if (mode == 0) {
                agg->ProcessGroup(state.get(), batch, 0, count);
            } else if (mode == 1) {
                std::vector<AggregateState *> rows(count, state.get());
                agg->ProcessGroup(rows, batch, 0);
            } else {
                std::vector<UnspillRowInfo> rows;
                for (int i = 0; i < count; ++i) {
                    rows.push_back(UnspillRowInfo{state.get(), batch, i});
                }
                int32_t index = 0;
                agg->ProcessGroupUnspill(rows, count, index);
            }
            VectorHelper::FreeVecBatch(batch);
            Vector<int32_t> result(1);
            std::vector<BaseVector *> out{&result};
            agg->ExtractValues(state.get(), out, 0);
            ASSERT_EQ(result.IsNull(0), expected == 0) << mode << "/" << offset;
            if (expected != 0) {
                EXPECT_EQ(result.GetValue(0), expected) << mode << "/" << offset;
            }
        };
        check(0, 1, 1);
        check(1, 1, 2);
        check(2, 3, 4);
        state = NewAndInitState(agg.get());
        check(5, 3, 7);
        check(8, 1, 0);
    }
}

TEST(MinByAggregatorTest, FloatingKeyOrdering)
{
    CheckMinByFloatingKeys<float>(FloatType());
    CheckMinByFloatingKeys<double>(DoubleType());
}

// ---- Factory: create for each supported (col1, col2) scalar pair ----

TEST(MinByAggregatorTest, FactoryIntInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryIntVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryLongLong)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{LongType(), LongType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{LongType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryDoubleDouble)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{DoubleType(), DoubleType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{DoubleType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryBooleanInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{BooleanType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{BooleanType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryShortShort)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{ShortType(), ShortType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{ShortType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryFloatFloat)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{FloatType(), FloatType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{FloatType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryDecimal128Varchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{Decimal128Type(10, 2), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{Decimal128Type(10, 2)});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryVarcharVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{VarcharType(10)});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryCharChar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{CharType(10), CharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{CharType(10)});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

// Complex type: target=ARRAY, sort key=scalar -> MinByComplexAggregator
TEST(MinByAggregatorTest, FactoryArrayInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    auto arrayType = std::make_shared<ArrayType>(IntType());
    DataTypes inputTypes(std::vector<DataTypePtr>{arrayType, IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{arrayType});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

// Complex type: target=ARRAY, sort key=VARCHAR -> MinByComplexVarcharAggregator
TEST(MinByAggregatorTest, FactoryArrayVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    auto arrayType = std::make_shared<ArrayType>(IntType());
    DataTypes inputTypes(std::vector<DataTypePtr>{arrayType, VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{arrayType});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

// Complex type: target=MAP, sort key=scalar/varchar
TEST(MinByAggregatorTest, FactoryMapInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    auto mapType = std::make_shared<MapType>(IntType(), IntType());
    DataTypes inputTypes(std::vector<DataTypePtr>{mapType, IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{mapType});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryMapVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    auto mapType = std::make_shared<MapType>(IntType(), IntType());
    DataTypes inputTypes(std::vector<DataTypePtr>{mapType, VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{mapType});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

// Complex type: target=ROW, sort key=scalar/varchar
TEST(MinByAggregatorTest, FactoryRowInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    std::vector<DataTypePtr> fieldTypes = {IntType()};
    auto rowType = std::make_shared<RowType>(fieldTypes, std::vector<std::string>{"f0"});
    DataTypes inputTypes(std::vector<DataTypePtr>{rowType, IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{rowType});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

TEST(MinByAggregatorTest, FactoryRowVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    std::vector<DataTypePtr> fieldTypes = {IntType()};
    auto rowType = std::make_shared<RowType>(fieldTypes, std::vector<std::string>{"f0"});
    DataTypes inputTypes(std::vector<DataTypePtr>{rowType, VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{rowType});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);
    EXPECT_GT(agg->GetStateSize(), 0u);
}

// ---- ProcessGroup + ExtractValues: min_by picks target with minimum sort key ----
// Use outputPartial=false so ExtractValues expects a single final result vector (not target+sortKey).

TEST(MinByAggregatorTest, ProcessGroupExtractValuesIntInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    // Rows: (target, key) = (10, 3), (20, 1), (30, 2). Min key=1 -> target=20.
    int32_t targetCol[] = {10, 20, 30};
    int32_t keyCol[] = {3, 1, 2};
    VectorBatch *vecBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{IntType(), IntType()}), 3, targetCol, keyCol);
    ASSERT_EQ(vecBatch->GetRowCount(), 3);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, 3);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 20);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

TEST(MinByAggregatorTest, ProcessGroupExtractValuesLongLong)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{LongType(), LongType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{LongType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    int64_t targetCol[] = {100, 200, 300};
    int64_t keyCol[] = {30, 10, 20};
    VectorBatch *vecBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{LongType(), LongType()}), 3, targetCol, keyCol);
    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, 3);

    Vector<int64_t> *outVec = new Vector<int64_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int64_t> *>(extractVectors[0])->GetValue(0), 200);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

TEST(MinByAggregatorTest, ProcessGroupExtractValuesDoubleDouble)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{DoubleType(), DoubleType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{DoubleType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    double targetCol[] = {1.1, 2.2, 3.3};
    double keyCol[] = {3.0, 1.0, 2.0};
    VectorBatch *vecBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{DoubleType(), DoubleType()}), 3, targetCol, keyCol);
    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, 3);

    Vector<double> *outVec = new Vector<double>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_DOUBLE_EQ(static_cast<Vector<double> *>(extractVectors[0])->GetValue(0), 2.2);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

TEST(MinByAggregatorTest, ProcessGroupExtractValuesIntVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    int32_t targetCol[] = {10, 20, 30};
    std::string keyCol[] = {"c", "a", "b"};
    VectorBatch *vecBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{IntType(), VarcharType(10)}), 3, targetCol, keyCol);
    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, 3);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 20);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// Sort aggregation calls ProcessGroup(state, batch, rowIndex) one row at a time (rowIndex may be > 0).
TEST(MinByAggregatorTest, ProcessGroupVarcharVarchar_SingleRowAtNonZeroIndex)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{VarcharType(10)});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    std::string targetCol[] = {"za", "zb", "winner"};
    std::string keyCol[] = {"z", "y", "a"};
    VectorBatch *vecBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)}), 3, targetCol, keyCol);
    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 2);

    using VarcharVec = Vector<LargeStringContainer<std::string_view>>;
    VarcharVec *outVec = new VarcharVec(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(std::string(outVec->GetValue(0)), "winner");

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// Varchar+Varchar: min_by by string key (lex order). Keys "a","b","c" -> min "a" -> target "aa".
TEST(MinByAggregatorTest, ProcessGroupExtractValuesVarcharVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{VarcharType(10)});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    std::string targetCol[] = {"aa", "bb", "cc"};
    std::string keyCol[] = {"a", "b", "c"};
    VectorBatch *vecBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)}), 3, targetCol, keyCol);
    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, 3);

    using VarcharVec = Vector<LargeStringContainer<std::string_view>>;
    VarcharVec *outVec = new VarcharVec(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(std::string(outVec->GetValue(0)), "aa");

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// ---- GetSpillType: returns [target_type, sort_key_type] ----

TEST(MinByAggregatorTest, GetSpillTypeIntInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);

    auto spillTypes = agg->GetSpillType();
    ASSERT_EQ(spillTypes.size(), 2u);
    EXPECT_EQ(spillTypes[0]->GetId(), OMNI_INT);
    EXPECT_EQ(spillTypes[1]->GetId(), OMNI_INT);
}

TEST(MinByAggregatorTest, GetSpillTypeIntVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    auto spillTypes = agg->GetSpillType();
    ASSERT_EQ(spillTypes.size(), 2u);
    EXPECT_EQ(spillTypes[0]->GetId(), OMNI_INT);
    EXPECT_EQ(spillTypes[1]->GetId(), OMNI_VARCHAR);
}

TEST(MinByAggregatorTest, GetSpillTypeVarcharVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{VarcharType(10)});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    auto spillTypes = agg->GetSpillType();
    ASSERT_EQ(spillTypes.size(), 2u);
    EXPECT_EQ(spillTypes[0]->GetId(), OMNI_VARCHAR);
    EXPECT_EQ(spillTypes[1]->GetId(), OMNI_VARCHAR);
}

// ---- ExtractValuesForSpill: state -> vectors[0]=target, vectors[1]=sort key ----

TEST(MinByAggregatorTest, ExtractValuesForSpillIntInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, true, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    int32_t targetCol[] = {42};
    int32_t keyCol[] = {7};
    VectorBatch *vecBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{IntType(), IntType()}), 1, targetCol, keyCol);
    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, 1);

    Vector<int32_t> *spillTarget = new Vector<int32_t>(1);
    Vector<int32_t> *spillKey = new Vector<int32_t>(1);
    std::vector<AggregateState *> states = {state.get()};
    std::vector<BaseVector *> spillVectors = {spillTarget, spillKey};
    agg->ExtractValuesForSpill(states, spillVectors);

    EXPECT_FALSE(spillTarget->IsNull(0));
    EXPECT_FALSE(spillKey->IsNull(0));
    EXPECT_EQ(spillTarget->GetValue(0), 42);
    EXPECT_EQ(spillKey->GetValue(0), 7);

    VectorHelper::FreeVecBatch(vecBatch);
    delete spillTarget;
    delete spillKey;
}

// ---- ProcessGroupUnspill: merge spilled rows into state, then ExtractValues ----

TEST(MinByAggregatorTest, ProcessGroupUnspillIntInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());
    agg->SetStateOffset(0);

    const int32_t groupCount = 1;
    std::vector<AggregateState *> groupStates(groupCount);
    std::unique_ptr<AggregateState[]> stateBuf =
        std::make_unique<AggregateState[]>(agg->GetStateSize() * groupCount);
    for (int32_t i = 0; i < groupCount; i++) {
        groupStates[i] = stateBuf.get() + i * agg->GetStateSize();
    }
    agg->InitStates(groupStates);

    // Spill batch: 2 rows (target, key) = (100, 5), (200, 2). Min key=2 -> target=200.
    Vector<int32_t> *spillTarget = new Vector<int32_t>(2);
    spillTarget->SetValue(0, 100);
    spillTarget->SetValue(1, 200);
    Vector<int32_t> *spillKey = new Vector<int32_t>(2);
    spillKey->SetValue(0, 5);
    spillKey->SetValue(1, 2);
    VectorBatch *spillBatch = new VectorBatch(2);
    spillBatch->Append(spillTarget);
    spillBatch->Append(spillKey);

    std::vector<UnspillRowInfo> unspillRows(2);
    unspillRows[0] = UnspillRowInfo{groupStates[0], spillBatch, 0};
    unspillRows[1] = UnspillRowInfo{groupStates[0], spillBatch, 1};

    int32_t vectorIndex = 0;
    agg->ProcessGroupUnspill(unspillRows, 2, vectorIndex);
    EXPECT_EQ(vectorIndex, 2);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(groupStates[0], extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 200);

    VectorHelper::FreeVecBatch(spillBatch);
    delete outVec;
}

TEST(MinByAggregatorTest, ProcessGroupUnspillLongLong)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{LongType(), LongType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{LongType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());
    agg->SetStateOffset(0);

    std::vector<AggregateState *> groupStates(1);
    std::unique_ptr<AggregateState[]> stateBuf =
        std::make_unique<AggregateState[]>(agg->GetStateSize());
    groupStates[0] = stateBuf.get();
    agg->InitStates(groupStates);

    Vector<int64_t> *spillTarget = new Vector<int64_t>(2);
    spillTarget->SetValue(0, 1000);
    spillTarget->SetValue(1, 2000);
    Vector<int64_t> *spillKey = new Vector<int64_t>(2);
    spillKey->SetValue(0, 50);
    spillKey->SetValue(1, 10);
    VectorBatch *spillBatch = new VectorBatch(2);
    spillBatch->Append(spillTarget);
    spillBatch->Append(spillKey);

    std::vector<UnspillRowInfo> unspillRows(2);
    unspillRows[0] = UnspillRowInfo{groupStates[0], spillBatch, 0};
    unspillRows[1] = UnspillRowInfo{groupStates[0], spillBatch, 1};

    int32_t vectorIndex = 0;
    agg->ProcessGroupUnspill(unspillRows, 2, vectorIndex);

    Vector<int64_t> *outVec = new Vector<int64_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(groupStates[0], extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int64_t> *>(extractVectors[0])->GetValue(0), 2000);

    VectorHelper::FreeVecBatch(spillBatch);
    delete outVec;
}

TEST(MinByAggregatorTest, ProcessGroupUnspillDoubleDouble)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{DoubleType(), DoubleType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{DoubleType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());
    agg->SetStateOffset(0);

    std::vector<AggregateState *> groupStates(1);
    std::unique_ptr<AggregateState[]> stateBuf =
        std::make_unique<AggregateState[]>(agg->GetStateSize());
    groupStates[0] = stateBuf.get();
    agg->InitStates(groupStates);

    Vector<double> *spillTarget = new Vector<double>(2);
    spillTarget->SetValue(0, 1.5);
    spillTarget->SetValue(1, 2.5);
    Vector<double> *spillKey = new Vector<double>(2);
    spillKey->SetValue(0, 10.0);
    spillKey->SetValue(1, 2.0);
    VectorBatch *spillBatch = new VectorBatch(2);
    spillBatch->Append(spillTarget);
    spillBatch->Append(spillKey);

    std::vector<UnspillRowInfo> unspillRows(2);
    unspillRows[0] = UnspillRowInfo{groupStates[0], spillBatch, 0};
    unspillRows[1] = UnspillRowInfo{groupStates[0], spillBatch, 1};

    int32_t vectorIndex = 0;
    agg->ProcessGroupUnspill(unspillRows, 2, vectorIndex);

    Vector<double> *outVec = new Vector<double>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(groupStates[0], extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_DOUBLE_EQ(static_cast<Vector<double> *>(extractVectors[0])->GetValue(0), 2.5);

    VectorHelper::FreeVecBatch(spillBatch);
    delete outVec;
}

TEST(MinByAggregatorTest, ProcessGroupUnspillIntVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());
    agg->SetStateOffset(0);

    std::vector<AggregateState *> groupStates(1);
    std::unique_ptr<AggregateState[]> stateBuf =
        std::make_unique<AggregateState[]>(agg->GetStateSize());
    groupStates[0] = stateBuf.get();
    agg->InitStates(groupStates);

    int32_t targetData[] = {88, 99};
    std::string keyData[] = {"z", "a"};
    VectorBatch *spillBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{IntType(), VarcharType(10)}), 2, targetData, keyData);

    std::vector<UnspillRowInfo> unspillRows(2);
    unspillRows[0] = UnspillRowInfo{groupStates[0], spillBatch, 0};
    unspillRows[1] = UnspillRowInfo{groupStates[0], spillBatch, 1};

    int32_t vectorIndex = 0;
    agg->ProcessGroupUnspill(unspillRows, 2, vectorIndex);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(groupStates[0], extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 99);

    VectorHelper::FreeVecBatch(spillBatch);
    delete outVec;
}

// Varchar+Varchar unspill: (target, key) = ("xx", "z"), ("yy", "a") -> min key "a" -> target "yy".
TEST(MinByAggregatorTest, ProcessGroupUnspillVarcharVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{VarcharType(10)});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());
    agg->SetStateOffset(0);

    std::vector<AggregateState *> groupStates(1);
    std::unique_ptr<AggregateState[]> stateBuf =
        std::make_unique<AggregateState[]>(agg->GetStateSize());
    groupStates[0] = stateBuf.get();
    agg->InitStates(groupStates);

    std::string targetData[] = {"xx", "yy"};
    std::string keyData[] = {"z", "a"};
    VectorBatch *spillBatch = CreateVectorBatch(
        DataTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)}), 2, targetData, keyData);

    std::vector<UnspillRowInfo> unspillRows(2);
    unspillRows[0] = UnspillRowInfo{groupStates[0], spillBatch, 0};
    unspillRows[1] = UnspillRowInfo{groupStates[0], spillBatch, 1};

    int32_t vectorIndex = 0;
    agg->ProcessGroupUnspill(unspillRows, 2, vectorIndex);

    using VarcharVec = Vector<LargeStringContainer<std::string_view>>;
    VarcharVec *outVec = new VarcharVec(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(groupStates[0], extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(std::string(outVec->GetValue(0)), "yy");

    VectorHelper::FreeVecBatch(spillBatch);
    delete outVec;
}

TEST(MinByAggregatorTest, ProcessGroupUnspillSkipsNullRow)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());
    agg->SetStateOffset(0);

    std::vector<AggregateState *> groupStates(1);
    std::unique_ptr<AggregateState[]> stateBuf =
        std::make_unique<AggregateState[]>(agg->GetStateSize());
    groupStates[0] = stateBuf.get();
    agg->InitStates(groupStates);

    Vector<int32_t> *spillTarget = new Vector<int32_t>(2);
    spillTarget->SetValue(0, 10);
    spillTarget->SetNull(1);
    Vector<int32_t> *spillKey = new Vector<int32_t>(2);
    spillKey->SetValue(0, 1);
    spillKey->SetValue(1, 0);
    VectorBatch *spillBatch = new VectorBatch(2);
    spillBatch->Append(spillTarget);
    spillBatch->Append(spillKey);

    std::vector<UnspillRowInfo> unspillRows(2);
    unspillRows[0] = UnspillRowInfo{groupStates[0], spillBatch, 0};
    unspillRows[1] = UnspillRowInfo{groupStates[0], spillBatch, 1};

    int32_t vectorIndex = 0;
    agg->ProcessGroupUnspill(unspillRows, 2, vectorIndex);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(groupStates[0], extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 10);

    VectorHelper::FreeVecBatch(spillBatch);
    delete outVec;
}

// ---- ConstVector tests: ProcessGroup with ConstVector columns ----

// ConstVector target (col1), FlatVector sort key (col2) - scalar types
TEST(MinByAggregatorTest, ProcessGroupConstTargetIntInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    // Build VectorBatch: col1=ConstVector(42), col2=FlatVector{3,1,2}
    const int32_t rowCount = 3;
    auto *constTarget = new ConstVector<int32_t>(42, OMNI_INT, rowCount);
    auto *keyVec = new Vector<int32_t>(rowCount);
    keyVec->SetValue(0, 3);
    keyVec->SetValue(1, 1);
    keyVec->SetValue(2, 2);
    VectorBatch *vecBatch = new VectorBatch(rowCount);
    vecBatch->Append(constTarget);
    vecBatch->Append(keyVec);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, rowCount);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    // min key = 1 -> target = 42 (const)
    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 42);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// FlatVector target (col1), ConstVector sort key (col2) - scalar types
TEST(MinByAggregatorTest, ProcessGroupConstKeyIntInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    // Build VectorBatch: col1=FlatVector{10,20,30}, col2=ConstVector(5)
    const int32_t rowCount = 3;
    auto *targetVec = new Vector<int32_t>(rowCount);
    targetVec->SetValue(0, 10);
    targetVec->SetValue(1, 20);
    targetVec->SetValue(2, 30);
    auto *constKey = new ConstVector<int32_t>(5, OMNI_INT, rowCount);
    VectorBatch *vecBatch = new VectorBatch(rowCount);
    vecBatch->Append(targetVec);
    vecBatch->Append(constKey);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, rowCount);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    // All keys equal (5), last processed row wins with <= -> target = 30
    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 30);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// Both ConstVector target and sort key
TEST(MinByAggregatorTest, ProcessGroupBothConstIntInt)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    const int32_t rowCount = 3;
    auto *constTarget = new ConstVector<int32_t>(99, OMNI_INT, rowCount);
    auto *constKey = new ConstVector<int32_t>(7, OMNI_INT, rowCount);
    VectorBatch *vecBatch = new VectorBatch(rowCount);
    vecBatch->Append(constTarget);
    vecBatch->Append(constKey);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, rowCount);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 99);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// ConstVector target with Long type sort key
TEST(MinByAggregatorTest, ProcessGroupConstTargetLongLong)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{LongType(), LongType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{LongType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    const int32_t rowCount = 3;
    auto *constTarget = new ConstVector<int64_t>(100L, OMNI_LONG, rowCount);
    auto *keyVec = new Vector<int64_t>(rowCount);
    keyVec->SetValue(0, 30L);
    keyVec->SetValue(1, 10L);
    keyVec->SetValue(2, 20L);
    VectorBatch *vecBatch = new VectorBatch(rowCount);
    vecBatch->Append(constTarget);
    vecBatch->Append(keyVec);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, rowCount);

    Vector<int64_t> *outVec = new Vector<int64_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    // min key = 10 -> target = 100 (const)
    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int64_t> *>(extractVectors[0])->GetValue(0), 100L);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// ConstVector target with Double type
TEST(MinByAggregatorTest, ProcessGroupConstTargetDoubleDouble)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{DoubleType(), DoubleType()});
    DataTypes outputTypes(std::vector<DataTypePtr>{DoubleType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    const int32_t rowCount = 3;
    auto *constTarget = new ConstVector<double>(5.5, OMNI_DOUBLE, rowCount);
    auto *keyVec = new Vector<double>(rowCount);
    keyVec->SetValue(0, 3.0);
    keyVec->SetValue(1, 1.0);
    keyVec->SetValue(2, 2.0);
    VectorBatch *vecBatch = new VectorBatch(rowCount);
    vecBatch->Append(constTarget);
    vecBatch->Append(keyVec);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, rowCount);

    Vector<double> *outVec = new Vector<double>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    // min key = 1.0 -> target = 5.5 (const)
    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_DOUBLE_EQ(static_cast<Vector<double> *>(extractVectors[0])->GetValue(0), 5.5);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// ConstVector target (Int), Varchar sort key (FlatVector)
TEST(MinByAggregatorTest, ProcessGroupConstTargetIntVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    const int32_t rowCount = 3;
    auto *constTarget = new ConstVector<int32_t>(42, OMNI_INT, rowCount);
    std::string keyData[] = {"c", "a", "b"};
    auto *keyVec = new Vector<LargeStringContainer<std::string_view>>(rowCount);
    for (int i = 0; i < rowCount; i++) {
        keyVec->SetValue(i, std::string_view(keyData[i].data(), keyData[i].size()));
    }
    VectorBatch *vecBatch = new VectorBatch(rowCount);
    vecBatch->Append(constTarget);
    vecBatch->Append(keyVec);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, rowCount);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    // min key = "a" -> target = 42 (const)
    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 42);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// FlatVector target (Int), ConstVector varchar sort key
TEST(MinByAggregatorTest, ProcessGroupConstVarcharKeyIntVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{IntType()});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    const int32_t rowCount = 3;
    int32_t targetData[] = {10, 20, 30};
    auto *targetVec = new Vector<int32_t>(rowCount);
    for (int i = 0; i < rowCount; i++) {
        targetVec->SetValue(i, targetData[i]);
    }
    std::string constKeyStr = "xyz";
    auto *constKey = new ConstVector<std::string_view>(
        std::string_view(constKeyStr.data(), constKeyStr.size()), OMNI_VARCHAR, rowCount);
    VectorBatch *vecBatch = new VectorBatch(rowCount);
    vecBatch->Append(targetVec);
    vecBatch->Append(constKey);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, rowCount);

    Vector<int32_t> *outVec = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    // All keys equal ("xyz"), first processed row wins (equal keys will update state) -> target = 30
    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(extractVectors[0])->GetValue(0), 30);

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

// ConstVector target (Varchar), Varchar sort key (FlatVector)
TEST(MinByAggregatorTest, ProcessGroupConstTargetVarcharVarchar)
{
    MinByAggregatorFactory factory;
    std::vector<int32_t> channels = {0, 1};
    DataTypes inputTypes(std::vector<DataTypePtr>{VarcharType(10), VarcharType(10)});
    DataTypes outputTypes(std::vector<DataTypePtr>{VarcharType(10)});
    auto agg = factory.CreateAggregator(inputTypes, outputTypes, channels, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto executionContext = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(executionContext.get());

    const int32_t rowCount = 3;
    std::string constTargetStr = "hello";
    auto *constTarget = new ConstVector<std::string_view>(
        std::string_view(constTargetStr.data(), constTargetStr.size()), OMNI_VARCHAR, rowCount);
    std::string keyData[] = {"c", "a", "b"};
    auto *keyVec = new Vector<LargeStringContainer<std::string_view>>(rowCount);
    for (int i = 0; i < rowCount; i++) {
        keyVec->SetValue(i, std::string_view(keyData[i].data(), keyData[i].size()));
    }
    VectorBatch *vecBatch = new VectorBatch(rowCount);
    vecBatch->Append(constTarget);
    vecBatch->Append(keyVec);

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), vecBatch, 0, rowCount);

    using VarcharVec = Vector<LargeStringContainer<std::string_view>>;
    VarcharVec *outVec = new VarcharVec(1);
    std::vector<BaseVector *> extractVectors = {outVec};
    agg->ExtractValues(state.get(), extractVectors, 0);

    // min key = "a" -> target = "hello" (const)
    EXPECT_FALSE(outVec->IsNull(0));
    EXPECT_EQ(std::string(outVec->GetValue(0)), "hello");

    VectorHelper::FreeVecBatch(vecBatch);
    delete outVec;
}

} // namespace omniruntime
