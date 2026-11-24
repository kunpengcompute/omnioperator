/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: PagesIndex Struct copy regression tests.
 */
#include <initializer_list>
#include <memory>
#include <vector>
#include "gtest/gtest.h"
#include "operator/pages_index.h"
#include "vector/vector_helper.h"
#include "vector/unsafe_vector.h"

using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::vec;

namespace {
template <typename T>
std::shared_ptr<Vector<T>> Flat(std::initializer_list<T> values)
{
    auto result = std::make_shared<Vector<T>>(values.size());
    int32_t row = 0;
    for (auto value : values) {
        result->SetValue(row++, value);
    }
    return result;
}

class CountingRowVector : public RowVector {
public:
    using RowVector::RowVector;
    RowVector *Slice(int offset, int length, bool copy = false) override
    {
        ++slices;
        return RowVector::Slice(offset, length, copy);
    }
    int slices = 0;
};

TEST(PagesIndexStructCopyTest, MixedPagesPreserveRowsNullsAndOwnership)
{
    auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType(), LongType()},
        std::vector<std::string>{"count", "total"});
    DataTypes types(std::vector<DataTypePtr>{IntType(), rowType});
    PagesIndex index(types);
    auto values = Flat<int32_t>({10, 11, 12, 13});
    values->SetNull(2);
    std::shared_ptr<BaseVector> slice(values->Slice(1, 3));
    auto dictionary = Flat<int32_t>({20, 30});
    std::vector<int32_t> ids{1, 0, 1};
    auto container = std::make_shared<DictionaryContainer<int32_t>>(ids, 3,
        unsafe::UnsafeVector::GetValues(dictionary.get()), 2);
    auto encoded = std::make_shared<Vector<DictionaryContainer<int32_t>>>(3, container, nullptr);
    for (int page = 0; page < 2; ++page) {
        std::shared_ptr<BaseVector> counts = page == 0 ? slice : encoded;
        std::shared_ptr<BaseVector> totals;
        if (page == 0) {
            totals = std::make_shared<ConstVector<int64_t>>(100, OMNI_LONG, 3);
        } else {
            totals = Flat<int64_t>({200, 201, 202});
            totals->SetNull(1);
        }
        auto *row = new RowVector(3, std::vector<std::shared_ptr<BaseVector>>{counts, totals});
        if (page == 0) {
            static_cast<BaseVector *>(row)->SetNull(2);
        }
        auto *batch = new VectorBatch(3);
        batch->Append(Flat<int32_t>({page * 10, page * 10 + 1, page * 10 + 2})->Slice(0, 3));
        batch->Append(row);
        index.AddVecBatch(batch);
    }
    index.Prepare();
    std::vector<uint64_t> addresses(index.GetValueAddresses(), index.GetValueAddresses() + 6);
    const int order[] = {5, 0, 4, 1, 4, 2};
    for (int i = 0; i < 6; ++i) {
        index.GetValueAddresses()[i] = addresses[order[i]];
    }
    VectorBatch output(5);
    VectorHelper::AppendVectors(&output, types, 5);
    auto *row = static_cast<RowVector *>(output.Get(1));
    for (int i = 0; i < 5; ++i) {
        row->SetNull(i);
    }
    int32_t columns[] = {0, 1};
    index.GetOutputWithStructCopy(columns, 2, &output, types.GetIds(), 1, 5);
    auto *counts = static_cast<Vector<int32_t> *>(row->ChildAt(0).get());
    auto *totals = static_cast<Vector<int64_t> *>(row->ChildAt(1).get());
    const int tags[] = {0, 11, 1, 11, 2};
    for (int i = 0; i < 5; ++i) {
        EXPECT_EQ(static_cast<Vector<int32_t> *>(output.Get(0))->GetValue(i), tags[i]);
        EXPECT_EQ(row->IsNull(i), i == 4);
        EXPECT_EQ(counts->IsNull(i), i == 2 || i == 4);
        EXPECT_EQ(totals->IsNull(i), i == 1 || i == 3 || i == 4);
    }
    EXPECT_EQ(counts->GetValue(0), 11);
    EXPECT_EQ(counts->GetValue(1), 20);
    EXPECT_EQ(counts->GetValue(3), 20);
    EXPECT_EQ(totals->GetValue(2), 100);

    uint64_t selected[] = {addresses[2], addresses[5]};
    VectorBatch gathered(2);
    VectorHelper::AppendVectors(&gathered, types, 2);
    index.GatherOutputWithStructCopy(columns, 2, &gathered, types.GetIds(), selected, 2);
    EXPECT_EQ(static_cast<Vector<int32_t> *>(gathered.Get(0))->GetValue(0), 2);
    EXPECT_EQ(static_cast<Vector<int32_t> *>(gathered.Get(0))->GetValue(1), 12);
    auto *gatheredRow = static_cast<RowVector *>(gathered.Get(1));
    EXPECT_TRUE(gatheredRow->IsNull(0));
    EXPECT_FALSE(gatheredRow->IsNull(1));
    EXPECT_EQ(static_cast<Vector<int32_t> *>(gatheredRow->ChildAt(0).get())->GetValue(1), 30);

    counts->SetValue(0, -1);
    counts->SetNull(0);
    EXPECT_EQ(values->GetValue(1), 11);
    EXPECT_FALSE(slice->IsNull(0));
    index.Clear();
    slice.reset();
    values.reset();
    encoded.reset();
    container.reset();
    dictionary.reset();
    EXPECT_EQ(counts->GetValue(1), 20);
    EXPECT_EQ(totals->GetValue(2), 100);
}

TEST(PagesIndexStructCopyTest, FastPathIsOptInForFixedWidthLeaves)
{
    for (auto leafType : {LongType(), DoubleType()}) {
        auto rowType = std::make_shared<RowType>(std::vector<DataTypePtr>{IntType(), leafType},
            std::vector<std::string>{"count", "value"});
        DataTypes types(std::vector<DataTypePtr>{rowType});
        std::shared_ptr<BaseVector> leaf = leafType->GetId() == OMNI_LONG
            ? std::static_pointer_cast<BaseVector>(Flat<int64_t>({100, 101}))
            : std::static_pointer_cast<BaseVector>(Flat<double>({100.5, 101.5}));
        auto *source = new CountingRowVector(2,
            std::vector<std::shared_ptr<BaseVector>>{Flat<int32_t>({7, 8}), leaf});
        PagesIndex index(types);
        auto *input = new VectorBatch(2);
        input->Append(source);
        index.AddVecBatch(input);
        index.Prepare();
        VectorBatch output(2);
        VectorHelper::AppendVectors(&output, types, 2);
        int32_t columns[] = {0};
        index.GetOutputWithStructCopy(columns, 1, &output, types.GetIds(), 0, 2);
        EXPECT_EQ(source->slices, 0);
        auto *row = static_cast<RowVector *>(output.Get(0));
        EXPECT_EQ(static_cast<Vector<int32_t> *>(row->ChildAt(0).get())->GetValue(1), 8);
        if (leafType->GetId() == OMNI_DOUBLE) {
            EXPECT_DOUBLE_EQ(static_cast<Vector<double> *>(row->ChildAt(1).get())->GetValue(1), 101.5);
        } else {
            EXPECT_EQ(static_cast<Vector<int64_t> *>(row->ChildAt(1).get())->GetValue(1), 101);
        }
        index.GetOutput(columns, 1, &output, types.GetIds(), 0, 2);
        // Ordinary ROW output now batches contiguous rows from the same page
        // into one Slice+Append operation. The explicit struct-copy path above
        // remains the opt-in path for independently allocated output vectors.
        EXPECT_EQ(source->slices, 1);
    }
}
} // namespace
