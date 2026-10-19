/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include "vector/vector_helper.h"
#include "vectorization/functions/SubscriptUtil.h"
#include "vectorization/functions/If.h"

using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::vectorization;
using namespace omniruntime::op;

namespace {
std::shared_ptr<BaseVector> MakeElements(const DataTypePtr &type, int32_t size, int32_t value = 7)
{
    if (type->GetId() == OMNI_INT) {
        auto values = std::make_shared<Vector<int32_t>>(size);
        for (int32_t i = 0; i < size; ++i) {
            values->SetValue(i, value);
        }
        return values;
    }
    if (type->GetId() == OMNI_ROW) {
        auto rowType = std::static_pointer_cast<RowType>(type);
        return std::make_shared<RowVector>(size,
            std::vector<std::shared_ptr<BaseVector>>{MakeElements(rowType->Children()[0], size, value)});
    }
    if (type->GetId() == OMNI_ARRAY) {
        auto arrayType = std::static_pointer_cast<ArrayType>(type);
        auto arrays = std::make_shared<ArrayVector>(size, MakeElements(arrayType->ElementType(), size, value));
        for (int32_t i = 0; i <= size; ++i) {
            arrays->SetOffset(i, i);
        }
        return arrays;
    }
    auto mapType = std::static_pointer_cast<MapType>(type);
    auto maps = std::make_shared<MapVector>(size, MakeElements(IntType(), size, value),
        MakeElements(mapType->Value(), size, value));
    for (int32_t i = 0; i <= size; ++i) {
        maps->SetOffset(i, i);
    }
    return maps;
}

void CheckValue(BaseVector *value, int32_t row, int32_t expected = 7)
{
    ASSERT_FALSE(value->IsNull(row));
    switch (value->GetTypeId()) {
        case OMNI_ROW:
            CheckValue(static_cast<RowVector *>(value)->ChildAt(0).get(), row, expected);
            break;
        case OMNI_ARRAY: {
            auto *arrays = static_cast<ArrayVector *>(value);
            ASSERT_EQ(arrays->GetSize(row), 1);
            CheckValue(arrays->GetElementVector().get(), arrays->GetOffset(row), expected);
            break;
        }
        case OMNI_MAP: {
            auto *maps = static_cast<MapVector *>(value);
            ASSERT_EQ(maps->GetSize(row), 1);
            CheckValue(maps->GetKeyVector().get(), maps->GetOffset(row), expected);
            CheckValue(maps->GetValueVector().get(), maps->GetOffset(row), expected);
            break;
        }
        default:
            EXPECT_EQ(value->GetEncoding(), OMNI_FLAT);
            EXPECT_EQ(VectorHelper::GetValueFromVector<int32_t>(value, row), expected);
    }
}

class ComplexArrayItemTest : public testing::TestWithParam<DataTypePtr> {};

TEST_P(ComplexArrayItemTest, NullsBoundsAndIndependentOwnership)
{
    for (bool oneBased : {false, true}) {
        auto elements = MakeElements(GetParam(), 14);
        for (int32_t i = 1; i < 14; i += 2) {
            // Preserve the source offsets; NULL entries may retain unused child data.
            elements->BaseVector::SetNull(i);
        }
        auto arrays = std::make_unique<ArrayVector>(8, elements);
        const int32_t offsets[] = {0, 2, 2, 4, 6, 8, 10, 12, 14};
        for (int32_t i = 0; i <= 8; ++i) {
            arrays->SetOffset(i, offsets[i]);
        }
        arrays->BaseVector::SetNull(2);
        auto indices = std::make_unique<Vector<int32_t>>(8);
        const int32_t zeroIndices[] = {0, 0, 0, 1, 3, -1, 0, 0};
        const int32_t oneIndices[] = {1, 1, 1, 2, 3, -3, 1, -2};
        for (int32_t i = 0; i < 8; ++i) {
            indices->SetValue(i, oneBased ? oneIndices[i] : zeroIndices[i]);
        }
        indices->SetNull(6);
        std::stack<BaseVector *> args;
        args.push(arrays.release());
        args.push(indices.release());
        ExecutionContext context;
        context.SetResultRowSize(8);
        BaseVector *raw = nullptr;
        if (oneBased) {
            SubscriptImpl().Apply(args, GetParam(), raw, &context);
        } else {
            GetArrayItemFunction().Apply(args, GetParam(), raw, &context);
        }
        std::unique_ptr<BaseVector> result(raw);
        elements.reset();
        ASSERT_EQ(result->GetTypeId(), GetParam()->GetId());
        CheckValue(result.get(), 0);
        for (int32_t i = 1; i <= 6; ++i) {
            EXPECT_TRUE(result->IsNull(i)) << i;
        }
        CheckValue(result.get(), 7);
    }
}

TEST_P(ComplexArrayItemTest, NestedIfSelectsBranchesAndPreservesNulls)
{
    auto trueValues = MakeElements(GetParam(), 6, 7);
    auto falseValues = MakeElements(GetParam(), 6, 19);
    trueValues->BaseVector::SetNull(3);
    falseValues->BaseVector::SetNull(4);
    auto condition = std::make_unique<Vector<bool>>(6);
    for (int32_t row = 0; row < 6; ++row) {
        condition->SetValue(row, row != 1 && row != 4);
    }
    condition->SetNull(2);
    std::unique_ptr<BaseVector> trueInput(trueValues->Slice(0, 6, false));
    std::unique_ptr<BaseVector> falseInput(falseValues->Slice(0, 6, false));
    std::stack<BaseVector *> args;
    auto prefix = std::make_unique<Vector<int32_t>>(6);
    args.push(prefix.get());
    args.push(condition.release());
    args.push(trueInput.release());
    args.push(falseInput.release());
    ExecutionContext context;
    context.SetResultRowSize(6);
    BaseVector *raw = nullptr;
    IfFunction().Apply(args, GetParam(), raw, &context);
    std::unique_ptr<BaseVector> result(raw);
    trueValues.reset();
    falseValues.reset();
    ASSERT_EQ(args.size(), 1);
    ASSERT_EQ(args.top(), prefix.get());
    CheckValue(result.get(), 0, 7);
    CheckValue(result.get(), 1, 19);
    CheckValue(result.get(), 2, 19);
    EXPECT_TRUE(result->IsNull(3));
    EXPECT_TRUE(result->IsNull(4));
    CheckValue(result.get(), 5, 7);
}

INSTANTIATE_TEST_SUITE_P(ComplexTypes, ComplexArrayItemTest, testing::Values(
    std::make_shared<RowType>(std::vector<DataTypePtr>{IntType()}, std::vector<std::string>{"value"}),
    std::make_shared<ArrayType>(IntType()),
    std::make_shared<MapType>(IntType(), IntType()),
    std::make_shared<RowType>(std::vector<DataTypePtr>{std::make_shared<ArrayType>(IntType())},
        std::vector<std::string>{"value"}),
    std::make_shared<MapType>(IntType(), std::make_shared<ArrayType>(IntType())),
    std::make_shared<ArrayType>(std::make_shared<RowType>(std::vector<DataTypePtr>{IntType()},
        std::vector<std::string>{"value"})),
    std::make_shared<RowType>(std::vector<DataTypePtr>{
        std::make_shared<MapType>(IntType(), std::make_shared<ArrayType>(IntType()))},
        std::vector<std::string>{"value"})));
} // namespace
