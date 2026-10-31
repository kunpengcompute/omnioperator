// Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
#include <gtest/gtest.h>
#include "operator/aggregation/aggregator/aggregator_factory.h"
#include "operator/aggregation/aggregator/max_complex_aggregator.h"
#include "operator/aggregation/aggregator/min_complex_aggregator.h"

namespace omniruntime::op {
using namespace vec;
using namespace type;

static DataTypePtr NullTestRowType(const std::vector<DataTypePtr> &fields)
{
    std::vector<std::string> names;
    for (size_t i = 0; i < fields.size(); ++i) names.push_back("f" + std::to_string(i));
    return std::make_shared<RowType>(fields, names);
}

// Non-null outer rows: (NULL, 100), (empty array/non-null struct(NULL), 0), (NULL, 100).
static std::unique_ptr<BaseVector> NullableChildren(const DataTypePtr &rowType)
{
    std::unique_ptr<BaseVector> value(VectorHelper::CreateComplexVector(rowType.get(), 3));
    auto *rows = static_cast<RowVector *>(value.get());
    auto *child = rows->ChildAt(0).get();
    if (child->GetTypeId() == OMNI_ROW) {
        auto *fields = static_cast<RowVector *>(child)->ChildAt(0).get();
        static_cast<Vector<int32_t> *>(fields)->SetValue(0, 999); // Hidden payload must not be compared.
        fields->SetNull(1);
    }
    child->BaseVector::SetNull(0);
    child->BaseVector::SetNull(2);
    auto *tie = static_cast<Vector<int32_t> *>(rows->ChildAt(1).get());
    tie->SetValue(0, 100);
    tie->SetValue(1, 0);
    tie->SetValue(2, 100);
    return value;
}

TEST(ComplexNullSemanticsTest, ComparisonsAndExtremaRespectNestedNulls)
{
    for (auto childType : {DataTypePtr(std::make_shared<ArrayType>(IntType())), NullTestRowType({IntType()})}) {
        auto rowType = NullTestRowType({childType, IntType()});
        auto source = NullableChildren(rowType);
        EXPECT_LT(CompareComplexRowsAt(source.get(), 0, source.get(), 1, OMNI_ROW, rowType.get()), 0);
        EXPECT_GT(CompareComplexRowsAt(source.get(), 1, source.get(), 0, OMNI_ROW, rowType.get()), 0);
        ComplexSliceHolder a(GetComplexColSlice(source.get(), OMNI_ROW, 0));
        ComplexSliceHolder b(GetComplexColSlice(source.get(), OMNI_ROW, 1));
        EXPECT_LT(CompareComplexSlice(a.get(), b.get(), OMNI_ROW, rowType.get()), 0);
        EXPECT_LT(CompareComplexRowAt(source.get(), 0, b.get(), OMNI_ROW, rowType.get()), 0);
        // The same nullable complex values also occur as array elements.
        auto *children = static_cast<RowVector *>(source.get())->ChildAt(0).get();
        auto arrayType = std::make_shared<ArrayType>(childType);
        EXPECT_LT(detail::CompareArrayElementsAt(children, 0, 1, children, 1, 1, arrayType.get()), 0);

        for (bool maximum : {false, true}) {
            for (int mode = 0; mode < 3; ++mode) { // Hash, batched sorted, saved winner across calls.
                DataTypes types(std::vector<DataTypePtr>{rowType});
                std::vector<int32_t> channels{0};
                auto agg = maximum ? MaxComplexAggregator::Create(types, types, channels, true, false, false, OMNI_ROW)
                    : MinComplexAggregator::Create(types, types, channels, true, false, false, OMNI_ROW);
                agg->SetStateOffset(0);
                auto state = std::make_unique<AggregateState[]>(agg->GetStateSize());
                agg->InitState(state.get());
                auto *batch = new VectorBatch(3);
                batch->Append(NullableChildren(rowType).release());
                if (mode == 0) {
                    agg->ProcessGroup(state.get(), batch, 0, 3);
                } else if (mode == 1) {
                    agg->ProcessSortedGroups({{state.get(), 0, 3}}, batch, 0, -1);
                } else {
                    agg->ProcessSortedGroups({{state.get(), 0, 1}}, batch, 0, -1);
                    agg->ProcessSortedGroups({{state.get(), 1, 2}}, batch, 0, -1);
                }
                VectorHelper::FreeVecBatch(batch);
                std::unique_ptr<BaseVector> output(VectorHelper::CreateComplexVector(rowType.get(), 1));
                std::vector<BaseVector *> vectors{output.get()};
                agg->ExtractValues(state.get(), vectors, 0);
                EXPECT_EQ(static_cast<RowVector *>(output.get())->ChildAt(0)->IsNull(0), !maximum);
                agg->DestroyState(state.get());
            }
        }
        // collect_set must distinguish a NULL complex field from a non-null field containing NULL.
        auto values = NullableChildren(rowType);
        auto *ties = static_cast<Vector<int32_t> *>(static_cast<RowVector *>(values.get())->ChildAt(1).get());
        for (int row = 0; row < 3; ++row) ties->SetValue(row, 0);
        ComplexSliceHolder c(GetComplexColSlice(values.get(), OMNI_ROW, 0));
        ComplexSliceHolder d(GetComplexColSlice(values.get(), OMNI_ROW, 1));
        ComplexSliceHolder e(GetComplexColSlice(values.get(), OMNI_ROW, 2));
        ComplexSetType distinct(ComplexSliceSetComparator{OMNI_ROW, rowType.get()});
        distinct.insert(c.get()); distinct.insert(d.get()); distinct.insert(e.get());
        EXPECT_EQ(distinct.size(), 2);
    }
}

TEST(ComplexNullSemanticsTest, ListAndSetMergeSkipNullValuesWithoutDroppingValidSiblings)
{
    for (auto valueType : {DataTypePtr(std::make_shared<ArrayType>(IntType())),
            NullTestRowType({IntType()}), DataTypePtr(std::make_shared<MapType>(IntType(), IntType()))}) {
        for (bool set : {false, true}) {
            if (set && valueType->GetId() == OMNI_MAP) continue; // Maps are not orderable.
            for (bool hasValidValue : {false, true}) {
                auto listType = std::make_shared<ArrayType>(valueType);
                auto elements = std::shared_ptr<BaseVector>(VectorHelper::CreateComplexVector(valueType.get(), 3));
                elements->BaseVector::SetNull(0);
                elements->BaseVector::SetNull(2);
                if (valueType->GetId() == OMNI_ROW) static_cast<RowVector *>(elements.get())->ChildAt(0)->SetNull(1);
                if (valueType->GetId() == OMNI_MAP) {
                    auto *map = static_cast<MapVector *>(elements.get());
                    map->GetKeyVector()->Expand(1);
                    map->GetValueVector()->Expand(1);
                    static_cast<Vector<int32_t> *>(map->GetKeyVector().get())->SetValue(0, 7);
                    map->GetValueVector()->SetNull(0);
                    map->SetSize(1, 1);
                    map->SetSize(2, 0);
                }
                if (!hasValidValue) elements->BaseVector::SetNull(1);
                auto *input = new VectorBatch(1);
                auto *list = new ArrayVector(1, elements);
                list->SetSize(0, 3);
                input->Append(list);
                DataTypes types(std::vector<DataTypePtr>{listType});
                std::vector<int32_t> channels{0};
                CollectListAggregatorFactory lists;
                CollectSetAggregatorFactory sets;
                auto agg = set ? sets.CreateAggregator(types, types, channels, false, false, false)
                    : lists.CreateAggregator(types, types, channels, false, false, false);
                agg->SetStateOffset(0);
                auto state = std::make_unique<AggregateState[]>(agg->GetStateSize());
                auto restored = std::make_unique<AggregateState[]>(agg->GetStateSize());
                agg->InitState(state.get());
                agg->InitState(restored.get());
                agg->ProcessGroup(state.get(), input, 0, 1);
                std::vector<UnspillRowInfo> spilled{{restored.get(), input, 0}};
                int32_t column = 0;
                agg->ProcessGroupUnspill(spilled, 1, column);
                VectorHelper::FreeVecBatch(input);
                std::unique_ptr<BaseVector> output(VectorHelper::CreateComplexVector(listType.get(), 2));
                std::vector<BaseVector *> vectors{output.get()};
                std::vector<AggregateState *> states{state.get(), restored.get()};
                agg->ExtractValuesBatch(states, vectors, 0, 2);
                auto *result = static_cast<ArrayVector *>(output.get());
                ASSERT_EQ(result->GetSize(0), hasValidValue ? 1 : 0);
                ASSERT_EQ(result->GetSize(1), result->GetSize(0));
                if (hasValidValue) {
                    auto *kept = result->GetElementVector().get();
                    EXPECT_FALSE(kept->IsNull(0));
                    if (valueType->GetId() == OMNI_ROW) EXPECT_TRUE(static_cast<RowVector *>(kept)->ChildAt(0)->IsNull(0));
                    if (valueType->GetId() == OMNI_MAP) EXPECT_TRUE(static_cast<MapVector *>(kept)->GetValueVector()->IsNull(0));
                }
                agg->DestroyState(state.get());
                agg->DestroyState(restored.get());
            }
        }
    }
}
} // namespace omniruntime::op
