/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Regression tests for flatten with complex elements
 */
#include <gtest/gtest.h>
#include "vectorization/functions/ArrayFlattenFunction.h"

using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;

namespace {
std::shared_ptr<ArrayVector> MakeArray(const std::shared_ptr<BaseVector> &elements,
    const std::vector<int32_t> &offsets)
{
    auto result = std::make_shared<ArrayVector>(offsets.size() - 1, elements);
    for (size_t i = 0; i < offsets.size(); ++i) {
        result->SetOffset(i, offsets[i]);
    }
    return result;
}

std::unique_ptr<ArrayVector> Flatten(const std::shared_ptr<ArrayVector> &middle,
    const std::vector<int32_t> &offsets, const DataTypePtr &elementType,
    const std::vector<int32_t> &nullRows = {})
{
    auto input = std::make_unique<ArrayVector>(offsets.size() - 1, middle);
    for (size_t i = 0; i < offsets.size(); ++i) {
        input->SetOffset(i, offsets[i]);
    }
    for (int32_t row : nullRows) {
        input->SetNull(row);
    }
    std::stack<BaseVector *> args;
    args.push(input.release());
    BaseVector *result = nullptr;
    ArrayFlattenFunction().Apply(args, std::make_shared<ArrayType>(elementType), result, nullptr);
    return std::unique_ptr<ArrayVector>(static_cast<ArrayVector *>(result));
}
} // namespace

TEST(ArrayFlattenTest, StructElementsWithNullsAndNonzeroSourceOffsets)
{
    auto ids = std::make_shared<Vector<int32_t>>(5);
    auto names = std::make_shared<Vector<LargeStringContainer<std::string_view>>>(5);
    auto rows = std::make_shared<RowVector>(5,
        std::vector<std::shared_ptr<BaseVector>>{ids, names});
    for (int32_t i = 0; i < 5; ++i) {
        ids->SetValue(i, 10 + i);
        if (i == 2) {
            rows->SetNull(i);
        } else if (i == 3) {
            names->SetNull(i);
        } else {
            names->SetValue(i, std::string_view("neighbor"));
        }
    }
    auto rowType = std::make_shared<RowType>(
        std::vector<DataTypePtr>{std::make_shared<IntDataType>(), std::make_shared<VarcharDataType>()},
        std::vector<std::string>{"id", "name"});

    // Ignore the first inner array; concatenate [row1, null] and [row3].
    auto middle = MakeArray(rows, {0, 1, 3, 4, 5});
    auto result = Flatten(middle, {1, 3, 4, 4}, rowType);
    ASSERT_EQ(result->GetSize(), 3);
    EXPECT_EQ(result->GetSize(0), 3);
    EXPECT_EQ(result->GetSize(1), 1);
    EXPECT_EQ(result->GetSize(2), 0);
    auto *out = dynamic_cast<RowVector *>(result->GetElementVector().get());
    ASSERT_NE(out, nullptr);
    ASSERT_EQ(out->ChildSize(), 2);
    auto *outIds = static_cast<Vector<int32_t> *>(out->ChildAt(0).get());
    auto *outNames = static_cast<Vector<LargeStringContainer<std::string_view>> *>(out->ChildAt(1).get());
    EXPECT_EQ(outIds->GetValue(0), 11);
    EXPECT_TRUE(out->IsNull(1));
    EXPECT_FALSE(out->IsNull(2));
    EXPECT_EQ(outIds->GetValue(2), 13);
    EXPECT_TRUE(outNames->IsNull(2));
    EXPECT_EQ(outIds->GetValue(3), 14);
    EXPECT_EQ(outNames->GetValue(3), "neighbor");
    outIds->SetValue(0, -1);
    EXPECT_EQ(ids->GetValue(1), 11); // Result buffers remain independent of the input.
}

TEST(ArrayFlattenTest, StructWithNestedArrayField)
{
    auto values = std::make_shared<Vector<int32_t>>(3);
    values->SetValue(0, 7);
    values->SetValue(1, 8);
    values->SetValue(2, 9);
    auto field = MakeArray(values, {0, 1, 1, 3});
    field->SetNull(1);
    auto rows = std::make_shared<RowVector>(3, std::vector<std::shared_ptr<BaseVector>>{field});
    auto arrayType = std::make_shared<ArrayType>(std::make_shared<IntDataType>());
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{arrayType},
        std::vector<std::string>{"samples"});
    auto result = Flatten(MakeArray(rows, {0, 1, 3}), {0, 2}, rowType);
    auto *out = static_cast<RowVector *>(result->GetElementVector().get());
    auto *outField = static_cast<ArrayVector *>(out->ChildAt(0).get());
    EXPECT_EQ(result->GetSize(0), 3);
    EXPECT_TRUE(outField->IsNull(1));
    EXPECT_EQ(outField->GetSize(2), 2);
    auto *outValues = static_cast<Vector<int32_t> *>(outField->GetElementVector().get());
    EXPECT_EQ(outValues->GetValue(outField->GetOffset(2)), 8);
    EXPECT_EQ(outValues->GetValue(outField->GetOffset(2) + 1), 9);
}

TEST(ArrayFlattenTest, NullInnerArrayNullsWholeRowAndDoesNotConsumeOutput)
{
    auto values = std::make_shared<Vector<int32_t>>(4);
    values->SetValue(0, 1);
    values->SetValue(1, 2);
    values->SetValue(2, 3);
    values->SetValue(3, 4);
    auto middle = MakeArray(values, {0, 1, 2, 2, 3, 4});
    middle->SetNull(2);
    // A valid prefix, a discarded positive-length interval, then a valid suffix.
    auto result = Flatten(middle, {0, 1, 3, 5, 5, 5}, std::make_shared<IntDataType>(), {3});
    EXPECT_FALSE(result->IsNull(0));
    EXPECT_EQ(result->GetSize(0), 1);
    EXPECT_TRUE(result->IsNull(1));
    EXPECT_EQ(result->GetSize(1), 0);
    EXPECT_FALSE(result->IsNull(2));
    EXPECT_EQ(result->GetSize(2), 2);
    EXPECT_TRUE(result->IsNull(3));
    EXPECT_EQ(result->GetSize(3), 0);
    EXPECT_FALSE(result->IsNull(4));
    EXPECT_EQ(result->GetSize(4), 0);
    auto *out = static_cast<Vector<int32_t> *>(result->GetElementVector().get());
    EXPECT_EQ(out->GetSize(), 3);
    EXPECT_EQ(out->GetValue(0), 1);
    EXPECT_EQ(out->GetValue(1), 3);
    EXPECT_EQ(out->GetValue(2), 4);
}

TEST(ArrayFlattenTest, EmptyStructArraysRetainChildren)
{
    auto rowType = std::make_shared<RowType>(
        std::vector<DataTypePtr>{std::make_shared<IntDataType>()}, std::vector<std::string>{"id"});
    auto rows = std::shared_ptr<BaseVector>(VectorHelper::CreateComplexVector(rowType.get(), 0));
    auto result = Flatten(MakeArray(rows, {0, 0}), {0, 1, 1}, rowType);
    EXPECT_EQ(result->GetSize(0), 0);
    EXPECT_EQ(result->GetSize(1), 0);
    auto *out = dynamic_cast<RowVector *>(result->GetElementVector().get());
    ASSERT_NE(out, nullptr);
    EXPECT_EQ(out->ChildSize(), 1);
    EXPECT_EQ(out->ChildAt(0)->GetTypeId(), OMNI_INT);
}
