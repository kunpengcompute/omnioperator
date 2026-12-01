/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Vector copy type, NULL, offset and ownership contracts.
 */
#include "gtest/gtest.h"
#include "vector/vector_copy.h"
#include "vector/vector_helper.h"
#include "vector/unsafe_vector.h"

using namespace omniruntime::vec;
using namespace omniruntime::type;

namespace {
using Strings = Vector<LargeStringContainer<std::string_view>>;

template <typename T>
void CheckFixedWidth(DataTypeId type, T value)
{
    Vector<T> flat(3, type);
    for (int i = 0; i < 3; ++i) {
        flat.SetValue(i, value);
    }
    flat.SetNull(1);
    ConstVector<T> constant(value, type, 3);
    std::vector<int32_t> ids{2, 0, 1};
    auto container = std::make_shared<DictionaryContainer<T>>(ids, 3,
        unsafe::UnsafeVector::GetValues(&flat), 3);
    Vector<DictionaryContainer<T>> dictionary(3, container, nullptr, type);
    Vector<T> output(4, type);
    output.SetNulls(0, true, 4);
    ASSERT_TRUE(copy::TryAppendRows({&flat, &constant, &dictionary},
        {{0, 2}, {0, 1}, {1, 2}, {2, 1}}, &output));
    EXPECT_TRUE(output.IsNull(1));
    for (auto row : {0, 2, 3}) {
        EXPECT_FALSE(output.IsNull(row));
        EXPECT_EQ(output.GetValue(row), value);
    }
    ASSERT_TRUE(copy::TryAppendRange(&constant, 0, 1, &output, 1));
    EXPECT_FALSE(output.IsNull(1));
    constant.SetNull(0);
    ASSERT_TRUE(copy::TryAppendRange(&constant, 2, 1, &output, 1));
    EXPECT_TRUE(output.IsNull(1));
}

void CheckStrings(DataTypeId type)
{
    Strings flat(3, 64, type);
    flat.SetValue(0, "before");
    const std::string_view bytes("a\0b", 3);
    flat.SetValue(1, bytes);
    flat.SetValue(2, "");
    std::vector<int32_t> ids{2, 1, 0};
    auto container = std::make_shared<DictionaryContainer<std::string_view>>(ids, 3,
        unsafe::UnsafeStringVector::GetContainer(&flat), 3);
    Vector<DictionaryContainer<std::string_view>> dictionary(3, container, nullptr, type);
    std::unique_ptr<BaseVector> flatSlice(flat.Slice(1, 2));
    std::unique_ptr<BaseVector> dictSlice(dictionary.Slice(1, 2));
    ConstVector<std::string_view> constant("constant", type, 2);
    Strings output(5, 64, type == OMNI_CHAR ? OMNI_VARCHAR : type);
    ASSERT_TRUE(copy::TryAppendRows({flatSlice.get(), &constant, dictSlice.get()},
        {{0, 0}, {0, 1}, {1, 1}, {2, 0}}, &output));
    constant.SetNull(0);
    ASSERT_TRUE(copy::TryAppendRange(&constant, 1, 1, &output, 4));
    flat.SetValue(1, "changed");
    EXPECT_EQ(output.GetValue(0), bytes);
    EXPECT_EQ(output.GetValue(1), "");
    EXPECT_EQ(output.GetValue(2), "constant");
    EXPECT_EQ(output.GetValue(3), bytes);
    EXPECT_TRUE(output.IsNull(4));
}

TEST(VectorCopyTest, ScalarTypesAndEncodings)
{
    CheckFixedWidth<bool>(OMNI_BOOLEAN, true);
    CheckFixedWidth<int8_t>(OMNI_BYTE, -7);
    CheckFixedWidth<int16_t>(OMNI_SHORT, -37);
    CheckFixedWidth<int32_t>(OMNI_INT, -123);
    CheckFixedWidth<int64_t>(OMNI_LONG, 12345678901L);
    CheckFixedWidth<float>(OMNI_FLOAT, 1.25f);
    CheckFixedWidth<double>(OMNI_DOUBLE, -2.5);
    CheckFixedWidth<int32_t>(OMNI_DATE32, 20000);
    CheckFixedWidth<int64_t>(OMNI_DATE64, 123456789L);
    CheckFixedWidth<int32_t>(OMNI_TIME32, 123);
    CheckFixedWidth<int64_t>(OMNI_TIME64, 456);
    CheckFixedWidth<int64_t>(OMNI_TIMESTAMP, 123456789L);
    CheckFixedWidth<int64_t>(OMNI_DECIMAL64, -789);
    CheckFixedWidth<Decimal128>(OMNI_DECIMAL128, Decimal128(123));
    for (auto type : {OMNI_CHAR, OMNI_VARCHAR, OMNI_VARBINARY}) {
        CheckStrings(type);
    }

    Vector<int32_t> flat(5);
    for (int i = 0; i < 5; ++i) {
        flat.SetValue(i, i * 10);
    }
    std::unique_ptr<BaseVector> slice(flat.Slice(1, 4));
    Vector<int32_t> output(3);
    output.SetValue(0, -1);
    ASSERT_TRUE(copy::TryAppendRange(slice.get(), 1, 2, &output, 1));
    EXPECT_EQ(output.GetValue(0), -1);
    EXPECT_EQ(output.GetValue(1), 20);
    EXPECT_EQ(output.GetValue(2), 30);
}

std::unique_ptr<BaseVector> ComplexInput(DataType *type)
{
    std::unique_ptr<BaseVector> source(VectorHelper::CreateComplexVector(type, 3));
    auto *row = static_cast<RowVector *>(source.get());
    auto *text = static_cast<Strings *>(row->ChildAt(0).get());
    text->SetValue(0, "a");
    text->SetValue(1, "bb");
    text->SetValue(2, "ccc");
    std::vector<int32_t> ids{2, -1, 1}; // Parent NULL must mask the invalid dictionary id.
    auto dict = std::make_shared<DictionaryContainer<std::string_view>>(ids, 3,
        unsafe::UnsafeStringVector::GetContainer(text), 3);
    row->Set(0, new Vector<DictionaryContainer<std::string_view>>(3, dict, nullptr, OMNI_VARCHAR));
    auto *nested = static_cast<RowVector *>(row->ChildAt(1).get());
    auto *numbers = static_cast<Vector<double> *>(nested->ChildAt(0).get());
    numbers->SetValue(0, 1.5);
    numbers->SetValue(2, 3.5);
    nested->SetNull(2);
    auto *array = static_cast<ArrayVector *>(row->ChildAt(2).get());
    auto *strings = static_cast<Strings *>(array->GetElementVector().get());
    strings->Expand(3);
    strings->SetValue(0, "x");
    strings->SetNull(1);
    strings->SetValue(2, "z");
    const int offsets[] = {0, 2, 2, 3};
    for (int i = 0; i <= 3; ++i) {
        array->SetOffset(i, offsets[i]);
    }
    auto *map = static_cast<MapVector *>(row->ChildAt(3).get());
    auto *keys = static_cast<Vector<int32_t> *>(map->GetKeyVector().get());
    keys->Expand(2);
    keys->SetValue(0, 7);
    keys->SetValue(1, 8);
    auto *arrays = static_cast<ArrayVector *>(map->GetValueVector().get());
    arrays->Expand(2);
    auto *values = static_cast<Vector<int64_t> *>(arrays->GetElementVector().get());
    values->Expand(3);
    for (int i = 0; i < 3; ++i) {
        values->SetValue(i, (i + 1) * 10);
    }
    arrays->SetOffset(1, 1);
    arrays->SetOffset(2, 3);
    map->SetOffset(1, 1);
    map->SetOffset(2, 1);
    map->SetOffset(3, 2);
    source->SetNull(1);
    return source;
}

TEST(VectorCopyTest, NestedCollectionsPreserveOffsetsNullsAndOwnership)
{
    auto nestedType = std::make_shared<RowType>(std::vector<DataTypePtr>{DoubleType()},
        std::vector<std::string>{"number"});
    auto mapType = std::make_shared<MapType>(IntType(), std::make_shared<ArrayType>(LongType()));
    RowType type(std::vector<DataTypePtr>{VarcharType(), nestedType,
        std::make_shared<ArrayType>(VarcharType()), mapType},
        std::vector<std::string>{"text", "nested", "array", "map"});
    auto source = ComplexInput(&type);
    std::unique_ptr<BaseVector> output(VectorHelper::CreateComplexVector(&type, 4));
    ASSERT_TRUE(copy::TryAppendRange(source.get(), 2, 1, output.get()));
    ASSERT_TRUE(copy::TryAppendRows({source.get()}, {{0, 0}, {0, 1}, {copy::NULL_SOURCE, -1}}, output.get(), 1));
    source.reset();
    auto *row = static_cast<RowVector *>(output.get());
    EXPECT_FALSE(row->IsNull(0));
    EXPECT_FALSE(row->IsNull(1));
    EXPECT_TRUE(row->IsNull(2));
    EXPECT_TRUE(row->IsNull(3));
    EXPECT_EQ(static_cast<Strings *>(row->ChildAt(0).get())->GetValue(0), "bb");
    EXPECT_EQ(static_cast<Strings *>(row->ChildAt(0).get())->GetValue(1), "ccc");
    EXPECT_TRUE(row->ChildAt(0)->IsNull(3));
    auto *nested = static_cast<RowVector *>(row->ChildAt(1).get());
    EXPECT_TRUE(nested->IsNull(0));
    EXPECT_TRUE(nested->ChildAt(0)->IsNull(0));
    EXPECT_DOUBLE_EQ(static_cast<Vector<double> *>(nested->ChildAt(0).get())->GetValue(1), 1.5);
    auto *array = static_cast<ArrayVector *>(row->ChildAt(2).get());
    const int offsets[] = {0, 1, 3, 3, 3};
    for (int i = 0; i <= 4; ++i) {
        EXPECT_EQ(array->GetOffset(i), offsets[i]);
    }
    auto *strings = static_cast<Strings *>(array->GetElementVector().get());
    EXPECT_EQ(strings->GetValue(0), "z");
    EXPECT_EQ(strings->GetValue(1), "x");
    EXPECT_TRUE(strings->IsNull(2));
    auto *map = static_cast<MapVector *>(row->ChildAt(3).get());
    EXPECT_EQ(map->GetOffset(4), 2);
    EXPECT_EQ(static_cast<Vector<int32_t> *>(map->GetKeyVector().get())->GetValue(0), 8);
    auto *arrays = static_cast<ArrayVector *>(map->GetValueVector().get());
    EXPECT_EQ(arrays->GetOffset(1), 2);
    auto *values = static_cast<Vector<int64_t> *>(arrays->GetElementVector().get());
    EXPECT_EQ(values->GetValue(0), 20);
    EXPECT_EQ(values->GetValue(2), 10);
}

TEST(VectorCopyTest, RangeCopierRebindsAfterNullsAndUnsupportedLayouts)
{
    ArrayType type(IntType());
    std::unique_ptr<BaseVector> source(VectorHelper::CreateComplexVector(&type, 3));
    std::unique_ptr<BaseVector> output(VectorHelper::CreateComplexVector(&type, 3));
    auto *array = static_cast<ArrayVector *>(source.get());
    auto *elements = static_cast<Vector<int32_t> *>(array->GetElementVector().get());
    elements->Expand(2);
    elements->SetValue(0, 7);
    elements->SetValue(1, 8);
    array->SetSize(0, 0);
    array->SetSize(1, 0);
    array->SetSize(2, 2);
    array->SetNull(0);
    copy::RangeCopier copier;
    ASSERT_TRUE(copier.TryAppend(source.get(), 0, 1, output.get()));
    Vector<int32_t> scalar(1), scalarOutput(1);
    scalar.SetValue(0, 42);
    ASSERT_FALSE(copier.TryAppend(&scalar, 0, 1, output.get(), 1));
    ASSERT_TRUE(copier.TryAppend(&scalar, 0, 1, &scalarOutput));
    EXPECT_EQ(scalarOutput.GetValue(0), 42);
    ASSERT_TRUE(copier.TryAppend(source.get(), 1, 1, output.get(), 1));
    ASSERT_TRUE(copier.TryAppend(source.get(), 2, 1, output.get(), 2));
    source.reset();
    ConstVector<int32_t> replacement(9, OMNI_INT, 1);
    ASSERT_TRUE(copier.TryAppend(&replacement, 0, 1, &scalarOutput));
    EXPECT_EQ(scalarOutput.GetValue(0), 9);
    auto *result = static_cast<ArrayVector *>(output.get());
    EXPECT_TRUE(result->IsNull(0));
    EXPECT_FALSE(result->IsNull(1));
    EXPECT_EQ(result->GetSize(1), 0);
    EXPECT_EQ(result->GetOffset(2), 0);
    EXPECT_EQ(result->GetSize(2), 2);
    auto *values = static_cast<Vector<int32_t> *>(result->GetElementVector().get());
    EXPECT_EQ(values->GetValue(0), 7);
    EXPECT_EQ(values->GetValue(1), 8);
}

TEST(VectorCopyTest, SelectedVectorRowsPreserveOrderAndNulls)
{
    Vector<int32_t> first(2), second(1), output(6);
    first.SetValue(0, 10);
    first.SetValue(1, 20);
    second.SetValue(0, 30);
    output.SetValue(0, -1);
    ASSERT_TRUE(copy::TryAppendRows(std::vector<copy::VectorRow>{
        {&first, 1}, {nullptr, -99}, {&second, 0}, {&first, 0}, {&first, 1}}, &output, 1));
    EXPECT_EQ(output.GetValue(0), -1);
    EXPECT_EQ(output.GetValue(1), 20);
    EXPECT_TRUE(output.IsNull(2));
    EXPECT_EQ(output.GetValue(3), 30);
    EXPECT_EQ(output.GetValue(4), 10);
    EXPECT_EQ(output.GetValue(5), 20);
    EXPECT_TRUE(copy::TryAppendRows(std::vector<copy::VectorRow>{}, nullptr));
}

TEST(VectorCopyTest, UnsupportedLayoutDoesNotPartiallyWriteAndEmptyDoesNotRead)
{
    auto value = std::make_shared<Vector<int32_t>>(1);
    value->SetValue(0, 7);
    auto unsupported = std::make_shared<Vector<int64_t>>(1, OMNI_CONTAINER);
    RowVector source(1, std::vector<std::shared_ptr<BaseVector>>{value, unsupported});
    auto result = std::make_shared<Vector<int32_t>>(1);
    result->SetValue(0, 99);
    RowVector target(1, std::vector<std::shared_ptr<BaseVector>>{
        result, std::make_shared<Vector<int64_t>>(1, OMNI_CONTAINER)});
    EXPECT_FALSE(copy::TryAppendRange(&source, 0, 1, &target));
    EXPECT_EQ(result->GetValue(0), 99);
    EXPECT_TRUE(copy::TryAppendRows({}, {}, nullptr));
    EXPECT_TRUE(copy::TryAppendRange(nullptr, 0, 0, nullptr));
    std::unique_ptr<BaseVector> slice(value->Slice(0, 1));
    EXPECT_FALSE(copy::TryAppendRange(value.get(), 0, 1, slice.get()));

    auto emptyField = std::make_shared<RowVector>(1,
        std::vector<std::shared_ptr<BaseVector>>{nullptr});
    ArrayVector array(1, emptyField);
    array.SetSize(0, 1);
    auto outputField = std::make_shared<Vector<int32_t>>(0);
    ArrayVector output(1, std::make_shared<RowVector>(0,
        std::vector<std::shared_ptr<BaseVector>>{outputField}));
    ASSERT_TRUE(copy::TryAppendRange(&array, 0, 1, &output));
    EXPECT_TRUE(outputField->IsNull(0));
}
} // namespace
