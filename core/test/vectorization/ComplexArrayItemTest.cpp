/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include "vector/vector_helper.h"
#include "vectorization/ExprEval.h"
#include "vectorization/functions/SubscriptUtil.h"
#include "vectorization/functions/If.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime::type;
using namespace omniruntime::vec;
using namespace omniruntime::expressions;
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

TEST(ArrayStructFieldTest, DirectFieldProjectionPreservesNullsAndOwnsResult)
{
    RegisterFunctions::RegisterAllFunctions("");
    auto fieldType = std::make_shared<ArrayType>(IntType());
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType(), fieldType},
        std::vector<std::string>{"unused", "items"});
    auto arrayType = std::make_shared<ArrayType>(rowType);

    constexpr int32_t rowCount = 8;
    for (bool oneBased : {false, true}) {
        auto child = MakeElements(fieldType, 6);
        child->BaseVector::SetNull(2);
        auto structs = std::make_shared<RowVector>(6,
            std::vector<std::shared_ptr<BaseVector>>{MakeElements(IntType(), 6, 19), child});
        // A NULL Struct may still have valid child data.
        structs->BaseVector::SetNull(1);
        auto *array = new ArrayVector(rowCount, structs);
        const int32_t offsets[] = {0, 1, 2, 3, 4, 5, 5, 5, 6};
        for (int32_t i = 0; i <= rowCount; ++i) {
            array->SetOffset(i, offsets[i]);
        }
        array->BaseVector::SetNull(3);
        auto *indices = new Vector<int32_t>(rowCount);
        const int32_t indexValues[] = {oneBased ? -1 : 0, oneBased ? 1 : 0, oneBased ? 1 : 0,
            0, oneBased ? 1 : 0, oneBased ? 1 : 0, oneBased ? -2 : -1, oneBased ? 1 : 0};
        for (int32_t i = 0; i < rowCount; ++i) {
            indices->SetValue(i, indexValues[i]);
        }
        indices->SetNull(4);
        auto batch = std::make_unique<VectorBatch>(rowCount);
        batch->Append(array);
        batch->Append(indices);

        ExecutionContext context;
        context.SetResultRowSize(rowCount);
        ExprEval eval(batch.get(), &context);
        std::unique_ptr<BaseVector> results[2];
        for (int32_t ordinal = 0; ordinal < 2; ++ordinal) {
            auto *item = new FuncExpr(oneBased ? "element_at" : "get_array_item",
                {new FieldExpr(0, arrayType), new FieldExpr(1, IntType())}, rowType);
            FuncExpr field("get_struct_field", {item, new LiteralExpr(ordinal, IntType())}, rowType->Type(ordinal));
            ASSERT_NE(item->vectorFunction, nullptr);
            ASSERT_NE(field.vectorFunction, nullptr);
            eval.VisitExpr(field);
            results[ordinal].reset(eval.GetResult());
            if (oneBased && ordinal == 1) {
                indices->SetValue(5, 0);
                EXPECT_THROW(eval.VisitExpr(field), omniruntime::exception::OmniException);
            }
        }

        batch.reset();
        structs.reset();
        child.reset();
        ASSERT_EQ(results[0]->GetTypeId(), OMNI_INT);
        ASSERT_EQ(results[1]->GetTypeId(), OMNI_ARRAY);
        for (auto row : {0, 2, rowCount - 1}) {
            CheckValue(results[0].get(), row, 19);
        }
        for (auto row : {0, rowCount - 1}) {
            CheckValue(results[1].get(), row);
        }
        for (auto row : {1, 3, 4, 5, 6}) {
            EXPECT_TRUE(results[0]->IsNull(row)) << row;
            EXPECT_TRUE(results[1]->IsNull(row)) << row;
        }
        EXPECT_TRUE(results[1]->IsNull(2));
    }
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
