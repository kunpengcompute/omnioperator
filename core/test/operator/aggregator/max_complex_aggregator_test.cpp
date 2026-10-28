// Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
#include <gtest/gtest.h>
#include <limits>
#include "operator/aggregation/aggregator/max_complex_aggregator.h"
#include "operator/aggregation/sort_aggregation.h"
#include "vector/vector_helper.h"
#include "util/type_util.h"

namespace omniruntime::op {
using namespace vec;
using namespace type;

TEST(MaxComplexAggregatorTest, BatchedSortedGroupsTransferCarryAcrossInputBoundaries)
{
    DataTypes keyTypes(std::vector<DataTypePtr>{IntType()});
    DataTypes valueTypes(std::vector<DataTypePtr>{std::make_shared<ArrayType>(IntType())});
    std::vector<uint32_t> keys{0}, functions{OMNI_AGGREGATION_TYPE_MAX}, masks;
    std::vector<std::vector<uint32_t>> columns{{1}};
    std::vector<DataTypes> inputs{valueTypes}, outputs{valueTypes};
    OperatorConfig config;
    SortAggregationOperatorFactory factory(keys, keyTypes, columns, inputs, outputs, functions, masks,
        {true}, {false}, {0}, config, AggregationNode::Step::K_SINGLE);
    factory.Init();
    std::unique_ptr<Operator> op(factory.CreateOperator());
    auto batch = [](std::initializer_list<int32_t> groupKeys, std::initializer_list<int32_t> values) {
        auto *result = new VectorBatch(static_cast<int32_t>(values.size()));
        auto *key = new Vector<int32_t>(values.size());
        auto elements = std::make_shared<Vector<int32_t>>(values.size());
        auto *arrays = new ArrayVector(values.size(), elements);
        for (size_t row = 0; row < values.size(); ++row) {
            key->SetValue(row, groupKeys.begin()[row]);
            elements->SetValue(row, values.begin()[row]);
            arrays->SetSize(row, 1);
        }
        result->Append(key);
        result->Append(arrays);
        return result;
    };
    op->AddInput(batch({1, 1, 2}, {1, 7, 3}));
    op->AddInput(batch({2, 3}, {9, 4}));
    op->AddInput(batch({4}, {5})); // Previous group ends before this batch's first row.
    op->setNoMoreInput(true);
    VectorBatch *output = nullptr;
    ASSERT_EQ(op->GetOutput(&output), 4);
    ASSERT_NE(output, nullptr);
    auto *arrays = static_cast<ArrayVector *>(output->Get(1));
    auto *values = static_cast<Vector<int32_t> *>(arrays->GetElementVector().get());
    const int32_t expected[] = {7, 9, 4, 5};
    for (int32_t row = 0; row < 4; ++row) {
        EXPECT_EQ(static_cast<Vector<int32_t> *>(output->Get(0))->GetValue(row), row + 1);
        EXPECT_EQ(arrays->GetSize(row), 1);
        EXPECT_EQ(values->GetValue(arrays->GetOffset(row)), expected[row]);
    }
    VectorHelper::FreeVecBatch(output);
    op->Close();
}

TEST(MaxComplexAggregatorTest, SortedRunOwnsWinnerAcrossBatches)
{
    DataTypes types(std::vector<DataTypePtr>{std::make_shared<ArrayType>(IntType())});
    std::vector<int32_t> channels{0};
    auto agg = MaxComplexAggregator::Create(types, types, channels, true, false, false, OMNI_ARRAY);
    agg->SetStateOffset(0);
    auto state = std::make_unique<AggregateState[]>(agg->GetStateSize());
    agg->InitState(state.get());
    std::vector<AggregateState *> rowStates{state.get()};
    auto makeBatch = [](const std::vector<int32_t> &values) {
        auto *batch = new VectorBatch(static_cast<int32_t>(values.size()));
        auto elements = std::make_shared<Vector<int32_t>>(values.size());
        auto *arrays = new ArrayVector(values.size(), elements);
        for (size_t i = 0; i < values.size(); ++i) {
            elements->SetValue(i, values[i]);
            arrays->SetSize(i, 1);
        }
        batch->Append(arrays);
        return batch;
    };
    auto *first = makeBatch({100, 1, 9, 0});
    static_cast<ArrayVector *>(first->Get(0))->SetNull(3);
    agg->ProcessSortedGroup(rowStates, first, 1, 3, 0, -1);
    VectorHelper::FreeVecBatch(first);

    auto *output = VectorHelper::CreateComplexVector(types.GetType(0).get(), 2);
    std::vector<BaseVector *> vectors{output};
    agg->ExtractValues(state.get(), vectors, 0);
    auto *second = makeBatch({8, 12, 5});
    agg->ProcessSortedGroup(rowStates, second, 0, 3, 0, -1);
    VectorHelper::FreeVecBatch(second);
    agg->ExtractValues(state.get(), vectors, 1);
    agg->DestroyState(state.get());

    auto *arrays = static_cast<ArrayVector *>(output);
    auto *elements = static_cast<Vector<int32_t> *>(arrays->GetElementVector().get());
    ASSERT_EQ(arrays->GetSize(0), 1);
    ASSERT_EQ(arrays->GetSize(1), 1);
    EXPECT_EQ(elements->GetValue(arrays->GetOffset(0)), 9);
    EXPECT_EQ(elements->GetValue(arrays->GetOffset(1)), 12);
    delete output;
}
TEST(MaxComplexAggregatorTest, SortedRunPreservesComparisonOrderWithNaN)
{
    DataTypes types(std::vector<DataTypePtr>{std::make_shared<ArrayType>(DoubleType())});
    std::vector<int32_t> channels{0};
    auto agg = MaxComplexAggregator::Create(types, types, channels, true, false, false, OMNI_ARRAY);
    agg->SetStateOffset(0);
    auto state = std::make_unique<AggregateState[]>(agg->GetStateSize());
    agg->InitState(state.get());
    std::vector<AggregateState *> rowStates{state.get()};
    auto *batch = new VectorBatch(3);
    auto elements = std::make_shared<Vector<double>>(3);
    elements->SetValue(0, 1.0);
    elements->SetValue(1, std::numeric_limits<double>::quiet_NaN());
    elements->SetValue(2, 2.0);
    auto *arrays = new ArrayVector(3, elements);
    for (int32_t row = 0; row < 3; ++row) {
        arrays->SetSize(row, 1);
    }
    batch->Append(arrays);
    agg->ProcessSortedGroup(rowStates, batch, 0, 1, 0, -1);
    agg->ProcessSortedGroup(rowStates, batch, 1, 2, 0, -1);
    VectorHelper::FreeVecBatch(batch);
    std::unique_ptr<BaseVector> output(VectorHelper::CreateComplexVector(types.GetType(0).get(), 1));
    std::vector<BaseVector *> vectors{output.get()};
    agg->ExtractValues(state.get(), vectors, 0);
    agg->DestroyState(state.get());
    auto *values = static_cast<Vector<double> *>(static_cast<ArrayVector *>(output.get())->GetElementVector().get());
    EXPECT_DOUBLE_EQ(values->GetValue(0), 2.0);
}
} // namespace omniruntime::op
