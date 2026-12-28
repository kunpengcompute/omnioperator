/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include <memory>
#include "vector/unsafe_vector.h"

namespace omniruntime::vec {
namespace {
struct Storage {
    alignas(64) uint8_t nulls[64]{};
    int64_t values[3]{5, 6, 7};
    int32_t offsets[4]{0, 1, 1, 3};
    char data[4]{"abc"};
};

TEST(UbSharedViewTest, SlicesRetainReadOnlyValuesAndOffsetsUntilLastReference)
{
    auto owner = std::make_shared<Storage>();
    std::weak_ptr<Storage> alive(owner);
    using Strings = Vector<LargeStringContainer<std::string_view>>;
    std::unique_ptr<BaseVector> valueSlice;
    std::unique_ptr<BaseVector> stringSlice;
    {
        auto bits = mem::AlignedBuffer<uint8_t>::Borrow(owner->nulls, sizeof(owner->nulls), owner);
        NullsBuffer nulls(3, bits);
        auto values = mem::AlignedBuffer<int64_t>::Borrow(owner->values, 3, owner);
        Vector<int64_t> keys(3, OMNI_FLAT, &nulls, values, nullptr, type::OMNI_LONG);
        keys.SetSliced(true);
        auto storage = LargeStringContainer<std::string_view>::Borrow(3, owner->offsets, owner->data, 3, owner);
        Strings payload(3, storage, &nulls, nullptr, type::OMNI_VARCHAR);
        payload.SetSliced(true);
        EXPECT_THROW(values->AllocateReuse(1, false), std::logic_error);
        EXPECT_THROW(keys.SetValue(0, 9), std::logic_error);
        EXPECT_THROW(keys.SetValues(0, owner->values, 2), std::logic_error);
        EXPECT_THROW(keys.SetNull(0), std::logic_error);
        EXPECT_THROW(keys.SetNotNull(0), std::logic_error);
        EXPECT_THROW(keys.SetNulls(0, true, 2), std::logic_error);
        EXPECT_THROW(keys.SetNullFlag(true), std::logic_error);
        EXPECT_THROW(payload.SetValue(0, "x"), std::logic_error);
        EXPECT_THROW(payload.SetNull(0), std::logic_error);
        EXPECT_THROW(payload.Expand(4), std::logic_error);
        EXPECT_THROW(storage->ResetForReuse(3), std::logic_error);
        EXPECT_THROW(unsafe::UnsafeStringVector::ExpandStringBuffer(&payload, 4), std::logic_error);
        // Both slices have local unaligned null bitmaps. Values/offsets must
        // retain the owner on their own, independently of the original bitmap.
        valueSlice.reset(keys.Slice(1, 2));
        stringSlice.reset(payload.Slice(1, 2));
    }
    owner.reset();
    ASSERT_FALSE(alive.expired());
    EXPECT_FALSE(valueSlice->GetNullsBuffer()->IsBorrowed());
    EXPECT_THROW(valueSlice->SetNull(0), std::logic_error);
    EXPECT_THROW(valueSlice->SetNullFlag(true), std::logic_error);
    EXPECT_THROW(stringSlice->SetNulls(0, true, 1), std::logic_error);
    EXPECT_FALSE(valueSlice->HasNull());
    EXPECT_FALSE(stringSlice->HasNull());
    EXPECT_EQ(static_cast<Vector<int64_t>*>(valueSlice.get())->GetValue(1), 7);
    valueSlice.reset();
    ASSERT_FALSE(alive.expired());
    EXPECT_EQ(static_cast<Strings*>(stringSlice.get())->GetValue(1), "bc");
    stringSlice.reset();
    EXPECT_TRUE(alive.expired());
}

TEST(UbSharedViewTest, RejectMissingPinAndKeepOrdinaryBuffersWritable)
{
    Storage owned;
    EXPECT_THROW(mem::AlignedBuffer<int64_t>::Borrow(owned.values, 3, {}), std::invalid_argument);
    EXPECT_THROW(LargeStringContainer<std::string_view>::Borrow(3, owned.offsets, owned.data, 3, {}),
                 std::invalid_argument);
    mem::OmniTaskMemoryPool task(nullptr);
    {
        Vector<int64_t> local(3, &task);
        local.SetValue(1, 9);
        local.SetNull(2);
        EXPECT_EQ(local.GetValue(1), 9);
        EXPECT_TRUE(local.IsNull(2));
        EXPECT_FALSE(unsafe::UnsafeVector::GetValues(&local)->IsBorrowed());
        EXPECT_FALSE(local.GetNullsBuffer()->IsBorrowed());
        std::unique_ptr<BaseVector> slice(local.Slice(1, 2));
        slice->SetNull(0);
        EXPECT_TRUE(slice->IsNull(0));
        EXPECT_FALSE(local.IsNull(1));
    }
    EXPECT_EQ(task.currentBytes(), 0);
}
} // namespace
} // namespace omniruntime::vec
