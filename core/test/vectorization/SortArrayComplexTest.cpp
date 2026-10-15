/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Regression tests for sort_array with complex elements
 */
#include <gtest/gtest.h>
#include <cmath>
#include <limits>
#include "vectorization/functions/SortArrayFunction.h"

using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using namespace omniruntime::op;

namespace {
std::unique_ptr<ArrayVector> Sort(std::unique_ptr<ArrayVector> input, bool ascending)
{
    ExecutionContext context;
    context.SetResultRowSize(input->GetSize());
    std::stack<BaseVector *> args;
    args.push(input.release());
    args.push(new ConstVector<bool>(ascending, OMNI_BOOLEAN));
    BaseVector *result = nullptr;
    SortArrayFunction().Apply(args, std::make_shared<DataType>(OMNI_ARRAY), result, &context);
    return std::unique_ptr<ArrayVector>(static_cast<ArrayVector *>(result));
}

std::unique_ptr<ArrayVector> Array(const std::shared_ptr<BaseVector> &elements,
    const std::vector<int32_t> &offsets)
{
    auto array = std::make_unique<ArrayVector>(offsets.size() - 1, elements);
    for (size_t i = 0; i < offsets.size(); ++i) {
        array->SetOffset(i, offsets[i]);
    }
    return array;
}
} // namespace

TEST(SortArrayComplexTest, StructLexicographicAscendingAndDescending)
{
    for (bool ascending : {true, false}) {
        auto keys = std::make_shared<Vector<int32_t>>(6);
        auto names = std::make_shared<Vector<LargeStringContainer<std::string_view>>>(6);
        auto rows = std::make_shared<RowVector>(6,
            std::vector<std::shared_ptr<BaseVector>>{keys, names});
        int32_t key[] = {9, 1, 1, 0, 1, 0};
        for (int i = 0; i < 6; ++i) {
            keys->SetValue(i, key[i]);
            if (i == 3) {
                rows->SetNull(i);
            } else if (i == 4) {
                names->SetNull(i);
            } else {
                names->SetValue(i, i == 1 ? "b" : "a");
            }
        }
        // Nonzero source offset, two nonempty rows, and an empty row.
        auto result = Sort(Array(rows, {1, 5, 6, 6}), ascending);
        auto *out = dynamic_cast<RowVector *>(result->GetElementVector().get());
        ASSERT_NE(out, nullptr);
        auto *outKeys = static_cast<Vector<int32_t> *>(out->ChildAt(0).get());
        auto *outNames = static_cast<Vector<LargeStringContainer<std::string_view>> *>(out->ChildAt(1).get());
        EXPECT_EQ(result->GetSize(0), 4);
        EXPECT_EQ(result->GetSize(1), 1);
        EXPECT_EQ(result->GetSize(2), 0);
        EXPECT_TRUE(out->IsNull(ascending ? 0 : 3));
        EXPECT_TRUE(outNames->IsNull(ascending ? 1 : 2));
        EXPECT_EQ(outNames->GetValue(ascending ? 2 : 1), "a");
        EXPECT_EQ(outNames->GetValue(ascending ? 3 : 0), "b");
        EXPECT_EQ(outKeys->GetValue(4), 0);
    }
}

TEST(SortArrayComplexTest, NestedStructFloatingPointNaNsAndSignedZero)
{
    for (bool ascending : {true, false}) {
        auto values = std::make_shared<Vector<double>>(5);
        double data[] = {std::numeric_limits<double>::quiet_NaN(), 2.0, -0.0, 0.0, -1.0};
        for (int i = 0; i < 5; ++i) {
            values->SetValue(i, data[i]);
        }
        auto nested = std::make_shared<RowVector>(5, std::vector<std::shared_ptr<BaseVector>>{values});
        auto rows = std::make_shared<RowVector>(5, std::vector<std::shared_ptr<BaseVector>>{nested});
        auto result = Sort(Array(rows, {0, 5}), ascending);
        auto *outRows = static_cast<RowVector *>(result->GetElementVector().get());
        auto *outNested = static_cast<RowVector *>(outRows->ChildAt(0).get());
        auto *out = static_cast<Vector<double> *>(outNested->ChildAt(0).get());
        EXPECT_TRUE(std::isnan(out->GetValue(ascending ? 4 : 0)));
        EXPECT_EQ(out->GetValue(ascending ? 0 : 4), -1.0);
        EXPECT_EQ(out->GetValue(ascending ? 3 : 1), 2.0);
        EXPECT_EQ(out->GetValue(2), 0.0);
    }
}

TEST(SortArrayComplexTest, NestedArrayFieldWithNullAndPrefix)
{
    for (bool ascending : {true, false}) {
        auto values = std::make_shared<Vector<int32_t>>(3);
        values->SetValue(0, 1);
        values->SetValue(1, 2);
        values->SetValue(2, 1);
        // Fields: [1,2], [1], [], NULL.
        auto field = std::shared_ptr<ArrayVector>(Array(values, {0, 2, 3, 3, 3}).release());
        field->SetNull(3);
        auto rows = std::make_shared<RowVector>(4, std::vector<std::shared_ptr<BaseVector>>{field});
        auto result = Sort(Array(rows, {0, 4}), ascending);
        auto *outRows = static_cast<RowVector *>(result->GetElementVector().get());
        auto *out = static_cast<ArrayVector *>(outRows->ChildAt(0).get());
        EXPECT_TRUE(out->IsNull(ascending ? 0 : 3));
        EXPECT_EQ(out->GetSize(ascending ? 1 : 2), 0);
        EXPECT_EQ(out->GetSize(ascending ? 2 : 1), 1);
        EXPECT_EQ(out->GetSize(ascending ? 3 : 0), 2);
        auto *outValues = static_cast<Vector<int32_t> *>(out->GetElementVector().get());
        EXPECT_EQ(outValues->GetValue(out->GetOffset(ascending ? 3 : 0) + 1), 2);
    }
}

TEST(SortArrayComplexTest, SlicedStructElementsAndNullField)
{
    auto keys = std::make_shared<Vector<int32_t>>(4);
    keys->SetValue(0, 99);
    keys->SetValue(1, 3);
    keys->SetValue(2, 2);
    keys->SetNull(3);
    auto rows = std::make_shared<RowVector>(4, std::vector<std::shared_ptr<BaseVector>>{keys});
    auto sliced = std::shared_ptr<BaseVector>(rows->Slice(1, 3));
    auto result = Sort(Array(sliced, {0, 3}), true);
    auto *outRows = static_cast<RowVector *>(result->GetElementVector().get());
    auto *out = static_cast<Vector<int32_t> *>(outRows->ChildAt(0).get());
    EXPECT_TRUE(out->IsNull(0));
    EXPECT_EQ(out->GetValue(1), 2);
    EXPECT_EQ(out->GetValue(2), 3);
}

TEST(SortArrayComplexTest, NullAndEmptyArraysKeepStructSchema)
{
    auto rows = std::make_shared<RowVector>(0,
        std::vector<std::shared_ptr<BaseVector>>{std::make_shared<Vector<int32_t>>(0)});
    auto input = Array(rows, {0, 0, 0});
    input->SetNull(0);
    auto result = Sort(std::move(input), true);
    EXPECT_TRUE(result->IsNull(0));
    EXPECT_FALSE(result->IsNull(1));
    EXPECT_EQ(result->GetSize(1), 0);
    auto *out = dynamic_cast<RowVector *>(result->GetElementVector().get());
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(out->ChildSize(), 1);
}

TEST(SortArrayComplexTest, ArrayElementsWithNullsAndEmptyArrays)
{
    auto values = std::make_shared<Vector<int32_t>>(3);
    values->SetValue(0, 2);
    values->SetValue(1, 1);
    values->SetValue(2, 2);
    // [2], [], [1,2], NULL -> NULL, [], [1,2], [2].
    auto elements = std::shared_ptr<ArrayVector>(Array(values, {0, 1, 1, 3, 3}).release());
    elements->SetNull(3);
    auto result = Sort(Array(elements, {0, 4}), true);
    auto *out = static_cast<ArrayVector *>(result->GetElementVector().get());
    EXPECT_TRUE(out->IsNull(0));
    EXPECT_EQ(out->GetSize(1), 0);
    EXPECT_EQ(out->GetSize(2), 2);
    EXPECT_EQ(out->GetSize(3), 1);
    auto *outValues = static_cast<Vector<int32_t> *>(out->GetElementVector().get());
    EXPECT_EQ(outValues->GetValue(0), 1);
    EXPECT_EQ(outValues->GetValue(1), 2);
    EXPECT_EQ(outValues->GetValue(2), 2);
}

TEST(SortArrayComplexTest, DictionaryEncodedStructField)
{
    auto dictionary = std::make_shared<Vector<int32_t>>(3);
    dictionary->SetValue(0, 30);
    dictionary->SetValue(1, 10);
    dictionary->SetValue(2, 20);
    int32_t indices[] = {0, 1, 2, 1};
    auto field = std::shared_ptr<BaseVector>(VectorHelper::CreateDictionary(indices, 4, dictionary.get()));
    auto rows = std::make_shared<RowVector>(4, std::vector<std::shared_ptr<BaseVector>>{field});
    auto result = Sort(Array(rows, {0, 4}), true);
    auto *outRows = static_cast<RowVector *>(result->GetElementVector().get());
    auto *out = static_cast<Vector<DictionaryContainer<int32_t>> *>(outRows->ChildAt(0).get());
    EXPECT_EQ(out->GetValue(0), 10);
    EXPECT_EQ(out->GetValue(1), 10);
    EXPECT_EQ(out->GetValue(2), 20);
    EXPECT_EQ(out->GetValue(3), 30);
}

TEST(SortArrayComplexTest, PrimitiveArrayStillSorts)
{
    auto values = std::make_shared<Vector<int32_t>>(3);
    values->SetValue(0, 3);
    values->SetValue(1, 1);
    values->SetValue(2, 2);
    auto result = Sort(Array(values, {0, 3}), false);
    auto *out = static_cast<Vector<int32_t> *>(result->GetElementVector().get());
    EXPECT_EQ(out->GetValue(0), 3);
    EXPECT_EQ(out->GetValue(1), 2);
    EXPECT_EQ(out->GetValue(2), 1);
}
