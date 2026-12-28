/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2021. All rights reserved.
 */

#include <gtest/gtest.h>
#include "memory/omni_task_memory_pool.h"
#include "memory/pool_listener.h"
#include "memory/reservation_denied.h"
#include "test/util/test_util.h"
#include "vector/array_vector.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"
#include "vector/vector_common.h"

using namespace omniruntime::vec;
using namespace omniruntime::TestUtil;

namespace VectorHelperTest {
TEST(VectorHelper, setAndGetValue)
{
    // int32 test
    auto vector1 = std::make_unique<Vector<int32_t>>(10);
    int32_t value1 = 100;
    VectorHelper::SetValue(vector1.get(), 5, &value1);
    EXPECT_EQ(vector1->GetValue(5), value1);

    // int64 test
    auto vector2 = std::make_unique<Vector<int64_t>>(10);
    int64_t value2 = 1000;
    VectorHelper::SetValue(vector2.get(), 5, &value2);
    EXPECT_EQ(vector2->GetValue(5), value2);

    // int16 test
    auto vector3 = std::make_unique<Vector<int16_t>>(10);
    int16_t value3 = 100;
    VectorHelper::SetValue(vector3.get(), 5, &value3);
    EXPECT_EQ(vector3->GetValue(5), value3);

    // double test
    auto vector4 = std::make_unique<Vector<double>>(10);
    double value4 = 33.333;
    VectorHelper::SetValue(vector4.get(), 5, &value4);
    EXPECT_EQ(vector4->GetValue(5), value4);

    // boolean test
    auto vector5 = std::make_unique<Vector<bool>>(10);
    bool value5 = true;
    VectorHelper::SetValue(vector5.get(), 5, &value5);
    EXPECT_EQ(vector5->GetValue(5), value5);

    // varchar test
    auto vector6 = std::make_unique<Vector<LargeStringContainer<std::string_view>>>(10);
    std::string value6 = "testvectorhelper";
    VectorHelper::SetValue(vector6.get(), 5, &value6);
    EXPECT_EQ(vector6->GetValue(5), value6);

    // decimal test
    auto vector7 = std::make_unique<Vector<Decimal128>>(10);
    Decimal128 value7(111, 222);
    VectorHelper::SetValue(vector7.get(), 5, &value7);
    EXPECT_EQ(vector7->GetValue(5), value7);
}

TEST(VectorHelper, printVectorValue)
{
    int32_t value_size = 10;
    auto varcharVec = std::make_unique<Vector<LargeStringContainer<std::string_view>>>(value_size);
    std::string value = "testvectorhelper";
    VectorHelper::SetValue(varcharVec.get(), 5, &value);
    for (int32_t rowIndex = 0; rowIndex < value_size; ++rowIndex) {
        VectorHelper::PrintVectorValue(varcharVec.get(), rowIndex);
    }
}

namespace {
class DenyPositiveGrowthListener final : public omniruntime::mem::PoolListener {
public:
    bool wouldSpill(int64_t delta) override
    {
        return armed && delta > 0;
    }

    void allocationChanged(int64_t delta) override
    {
        if (wouldSpill(delta)) {
            ++denials;
            throw omniruntime::mem::ReservationDenied("off-pool complex copy must not charge source pool");
        }
        billed += delta;
    }

    bool armed = false;
    int denials = 0;
    int64_t billed = 0;
};
} // namespace

TEST(VectorHelper, copyComplexWithNullsFromBoundPoolToOffPoolDoesNotChargeSrcPool)
{
    using namespace omniruntime::type;
    DenyPositiveGrowthListener listener;
    omniruntime::mem::OmniTaskMemoryPool srcPool(&listener);

    auto innerArrType = std::make_shared<ArrayType>(IntType());
    auto nestedMapType = std::make_shared<MapType>(VarcharType(), innerArrType);
    std::vector<DataTypePtr> rowFields{innerArrType, nestedMapType};
    auto nestedRowType = std::make_shared<RowType>(rowFields);

    constexpr int32_t kRows = 3;
    std::unique_ptr<BaseVector> srcRowOwner(VectorHelper::CreateComplexVector(&srcPool, nestedRowType.get(), kRows));
    auto* srcRow = static_cast<RowVector*>(srcRowOwner.get());
    auto* srcArr = static_cast<ArrayVector*>(srcRow->ChildAt(0).get());
    auto* srcMap = static_cast<MapVector*>(srcRow->ChildAt(1).get());

    auto* srcMapKeys = static_cast<Vector<LargeStringContainer<std::string_view>>*>(srcMap->GetKeyVector().get());
    auto* srcMapVals = static_cast<ArrayVector*>(srcMap->GetValueVector().get());

    // Row 0: ([10, NULL, 30], {"k0": [1, 2]})
    srcRow->SetNotNull(0);
    {
        std::unique_ptr<Vector<int32_t>> e0(new Vector<int32_t>(3, nullptr));
        e0->SetValue(0, 10);
        e0->SetNull(1);
        e0->SetValue(2, 30);
        srcArr->SetValue(0, e0.get());

        srcMap->SetNotNull(0);
        srcMap->SetSize(0, 1);
        srcMapKeys->Expand(1);
        srcMapKeys->SetValue(0, "k0");
        srcMapVals->Expand(1);
        std::unique_ptr<Vector<int32_t>> mv0(new Vector<int32_t>(2, nullptr));
        mv0->SetValue(0, 1);
        mv0->SetValue(1, 2);
        srcMapVals->SetValue(0, mv0.get());
    }
    // Row 1: NULL row
    srcRow->SetNull(1);
    // Row 2: ([], {"k1": NULL, "k2": []})
    srcRow->SetNotNull(2);
    {
        std::unique_ptr<Vector<int32_t>> e2(new Vector<int32_t>(0, nullptr));
        srcArr->SetValue(2, e2.get());

        srcMap->SetNotNull(2);
        srcMap->SetSize(2, 2);
        srcMapKeys->Expand(3);
        srcMapKeys->SetValue(1, "k1");
        srcMapKeys->SetValue(2, "k2");
        srcMapVals->Expand(3);
        srcMapVals->SetNull(1);
        std::unique_ptr<Vector<int32_t>> mv2(new Vector<int32_t>(0, nullptr));
        srcMapVals->SetValue(2, mv2.get());
    }

    srcPool.releaseUnusedReservation();
    const int64_t billedBeforeCopy = listener.billed;
    listener.armed = true;

    std::unique_ptr<BaseVector> dstRowOwner(VectorHelper::CreateComplexVector(nullptr, nestedRowType.get(), kRows));
    for (int32_t r = 0; r < kRows; ++r) {
        VectorHelper::CopyValue(srcRow, r, dstRowOwner.get(), r);
    }

    EXPECT_EQ(listener.denials, 0);
    EXPECT_EQ(listener.billed, billedBeforeCopy);
    EXPECT_EQ(dstRowOwner->GetPool(), nullptr);

    auto* dstRow = static_cast<RowVector*>(dstRowOwner.get());
    EXPECT_FALSE(dstRow->IsNull(0));
    EXPECT_TRUE(dstRow->IsNull(1));
    EXPECT_FALSE(dstRow->IsNull(2));

    auto* dstArr = static_cast<ArrayVector*>(dstRow->ChildAt(0).get());
    EXPECT_EQ(dstArr->GetSize(0), 3);
    EXPECT_EQ(dstArr->GetSize(1), 0);
    EXPECT_EQ(dstArr->GetSize(2), 0);
    auto* dstArrElems = static_cast<Vector<int32_t>*>(dstArr->GetElementVector().get());
    EXPECT_EQ(dstArrElems->GetValue(0), 10);
    EXPECT_TRUE(dstArrElems->IsNull(1));
    EXPECT_EQ(dstArrElems->GetValue(2), 30);

    auto* dstMap = static_cast<MapVector*>(dstRow->ChildAt(1).get());
    EXPECT_EQ(dstMap->GetSize(0), 1);
    EXPECT_EQ(dstMap->GetSize(1), 0);
    EXPECT_EQ(dstMap->GetSize(2), 2);
    auto* dstKeys = static_cast<Vector<LargeStringContainer<std::string_view>>*>(dstMap->GetKeyVector().get());
    auto* dstVals = static_cast<ArrayVector*>(dstMap->GetValueVector().get());
    EXPECT_EQ(dstKeys->GetValue(0), "k0");
    EXPECT_EQ(dstVals->GetSize(0), 2);
    EXPECT_EQ(dstKeys->GetValue(1), "k1");
    EXPECT_TRUE(dstVals->IsNull(1));
    EXPECT_EQ(dstKeys->GetValue(2), "k2");
    EXPECT_EQ(dstVals->GetSize(2), 0);

    listener.armed = false;
    dstRowOwner.reset();
    srcRowOwner.reset();
    EXPECT_EQ(srcPool.currentBytes(), 0);
}

TEST(VectorHelper, copyValueClearsStaleNullsHandlesConstAndNonZeroSlice)
{
    using namespace omniruntime::type;
    DenyPositiveGrowthListener listener;
    omniruntime::mem::OmniTaskMemoryPool srcPool(&listener);

    auto arrType = std::make_shared<ArrayType>(IntType());
    auto mapType = std::make_shared<MapType>(VarcharType(), IntType());
    std::vector<DataTypePtr> rowFields{IntType(), arrType};
    auto rowType = std::make_shared<RowType>(rowFields);

    // Build source with 3 rows and slice rows [1, 2] to test non-zero slice offset.
    std::unique_ptr<BaseVector> srcArrOwner(VectorHelper::CreateComplexVector(&srcPool, arrType.get(), 3));
    auto* srcArr = static_cast<ArrayVector*>(srcArrOwner.get());
    {
        std::unique_ptr<Vector<int32_t>> r0(new Vector<int32_t>(1, nullptr));
        r0->SetNull(0);
        srcArr->SetValue(0, r0.get()); // [NULL]

        std::unique_ptr<Vector<int32_t>> r1(new Vector<int32_t>(2, nullptr));
        r1->SetValue(0, 7);
        r1->SetNull(1);
        srcArr->SetValue(1, r1.get()); // [7, NULL]

        std::unique_ptr<Vector<int32_t>> r2(new Vector<int32_t>(1, nullptr));
        r2->SetValue(0, 99);
        srcArr->SetValue(2, r2.get()); // [99]
    }
    std::unique_ptr<ArrayVector> slicedArr(srcArr->Slice(1, 2, false));

    std::unique_ptr<BaseVector> srcMapOwner(VectorHelper::CreateComplexVector(&srcPool, mapType.get(), 2));
    auto* srcMap = static_cast<MapVector*>(srcMapOwner.get());
    auto* srcMapK = static_cast<Vector<LargeStringContainer<std::string_view>>*>(srcMap->GetKeyVector().get());
    auto* srcMapV = static_cast<Vector<int32_t>*>(srcMap->GetValueVector().get());
    srcMap->SetSize(0, 1);
    srcMapK->Expand(1);
    srcMapV->Expand(1);
    srcMapK->SetValue(0, "k");
    srcMapV->SetNull(0); // {"k": NULL}
    srcMap->SetSize(1, 1);
    srcMapK->Expand(2);
    srcMapV->Expand(2);
    srcMapK->SetValue(1, "k");
    srcMapV->SetValue(1, 42); // {"k": 42}

    std::unique_ptr<BaseVector> srcRowOwner(VectorHelper::CreateComplexVector(&srcPool, rowType.get(), 2));
    auto* srcRow = static_cast<RowVector*>(srcRowOwner.get());
    static_cast<Vector<int32_t>*>(srcRow->ChildAt(0).get())->SetNull(0);
    {
        std::unique_ptr<Vector<int32_t>> r0(new Vector<int32_t>(1, nullptr));
        r0->SetNull(0);
        static_cast<ArrayVector*>(srcRow->ChildAt(1).get())->SetValue(0, r0.get());
    }
    static_cast<Vector<int32_t>*>(srcRow->ChildAt(0).get())->SetValue(1, 55);
    {
        std::unique_ptr<Vector<int32_t>> r1(new Vector<int32_t>(1, nullptr));
        r1->SetValue(0, 88);
        static_cast<ArrayVector*>(srcRow->ChildAt(1).get())->SetValue(1, r1.get());
    }

    // ConstVector (null & non-null) child inside RowVector.
    auto constNull = std::make_shared<ConstVector<int32_t>>(0, OMNI_INT, 2);
    constNull->SetNull(0);
    auto constVal = std::make_shared<ConstVector<int32_t>>(123, OMNI_INT, 2);
    std::vector<std::shared_ptr<BaseVector>> constChildren{constNull, constVal};
    RowVector constSrcRow(2, constChildren, nullptr);
    std::vector<DataTypePtr> twoInts{IntType(), IntType()};
    auto twoIntsType = std::make_shared<RowType>(twoInts);
    std::unique_ptr<BaseVector> constDstOwner(VectorHelper::CreateComplexVector(nullptr, twoIntsType.get(), 2));

    srcPool.releaseUnusedReservation();
    const int64_t billedBefore = listener.billed;
    listener.armed = true;

    // 1. Reuse destination ArrayVector: row 0 = [NULL], then reuse dst row 0 = [7, NULL] from slicedArr[0].
    std::unique_ptr<BaseVector> dstArrOwner(VectorHelper::CreateComplexVector(nullptr, arrType.get(), 1));
    auto* dstArr = static_cast<ArrayVector*>(dstArrOwner.get());
    VectorHelper::CopyValue(srcArr, 0, dstArr, 0);
    ASSERT_TRUE(dstArr->GetElementVector()->IsNull(0));
    dstArr->SetNulls(0, false, 1);
    VectorHelper::CopyValue(slicedArr.get(), 0, dstArr, 0);
    EXPECT_FALSE(dstArr->IsNull(0));
    EXPECT_EQ(dstArr->GetSize(0), 2);
    auto* dstArrElems = static_cast<Vector<int32_t>*>(dstArr->GetElementVector().get());
    EXPECT_FALSE(dstArrElems->IsNull(0));
    EXPECT_EQ(dstArrElems->GetValue(0), 7);
    EXPECT_TRUE(dstArrElems->IsNull(1));
    // Overwrite dst row 0 again with slicedArr[1] = [99]
    dstArr->SetNulls(0, false, 1);
    VectorHelper::CopyValue(slicedArr.get(), 1, dstArr, 0);
    EXPECT_EQ(dstArr->GetSize(0), 1);
    EXPECT_FALSE(dstArrElems->IsNull(0));
    EXPECT_EQ(dstArrElems->GetValue(0), 99);

    // 2. Reuse destination MapVector: {"k": NULL} -> {"k": 42}
    std::unique_ptr<BaseVector> dstMapOwner(VectorHelper::CreateComplexVector(nullptr, mapType.get(), 1));
    auto* dstMap = static_cast<MapVector*>(dstMapOwner.get());
    VectorHelper::CopyValue(srcMap, 0, dstMap, 0);
    ASSERT_TRUE(dstMap->GetValueVector()->IsNull(0));
    dstMap->SetNulls(0, false, 1);
    VectorHelper::CopyValue(srcMap, 1, dstMap, 0);
    auto* dstMapV = static_cast<Vector<int32_t>*>(dstMap->GetValueVector().get());
    EXPECT_FALSE(dstMapV->IsNull(0));
    EXPECT_EQ(dstMapV->GetValue(0), 42);

    // 3. Reuse destination RowVector: {NULL, [NULL]} -> {55, [88]}
    std::unique_ptr<BaseVector> dstRowOwner(VectorHelper::CreateComplexVector(nullptr, rowType.get(), 1));
    auto* dstRow = static_cast<RowVector*>(dstRowOwner.get());
    VectorHelper::CopyValue(srcRow, 0, dstRow, 0);
    ASSERT_TRUE(dstRow->ChildAt(0)->IsNull(0));
    ASSERT_TRUE(static_cast<ArrayVector*>(dstRow->ChildAt(1).get())->GetElementVector()->IsNull(0));
    dstRow->SetNulls(0, false, 1);
    VectorHelper::CopyValue(srcRow, 1, dstRow, 0);
    EXPECT_FALSE(dstRow->ChildAt(0)->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t>*>(dstRow->ChildAt(0).get())->GetValue(0), 55);
    auto* dstRowArrElems =
        static_cast<Vector<int32_t>*>(static_cast<ArrayVector*>(dstRow->ChildAt(1).get())->GetElementVector().get());
    EXPECT_FALSE(dstRowArrElems->IsNull(0));
    EXPECT_EQ(dstRowArrElems->GetValue(0), 88);

    // 4. ConstVector children (null and non-null)
    VectorHelper::CopyValue(&constSrcRow, 1, constDstOwner.get(), 0);
    auto* constDst = static_cast<RowVector*>(constDstOwner.get());
    EXPECT_TRUE(constDst->ChildAt(0)->IsNull(0));
    EXPECT_FALSE(constDst->ChildAt(1)->IsNull(0));
    EXPECT_EQ(static_cast<Vector<int32_t>*>(constDst->ChildAt(1).get())->GetValue(0), 123);

    EXPECT_EQ(listener.denials, 0);
    EXPECT_EQ(listener.billed, billedBefore);
    listener.armed = false;
    slicedArr.reset();
    srcArrOwner.reset();
    srcMapOwner.reset();
    srcRowOwner.reset();
    EXPECT_EQ(srcPool.currentBytes(), 0);
}

TEST(VectorHelper, copyPositionsVectorToPoolNormalizesSingleSlotConstPositions)
{
    using namespace omniruntime::type;
    const int positions[] = {0, 1, 63, 64, -1, 127};
    constexpr int kLen = 6;

    // 1. Two-arg single-slot non-null int32 ConstVector.
    ConstVector<int32_t> constInt(42, OMNI_INT);
    std::unique_ptr<BaseVector> intCopy(
        VectorHelper::CopyPositionsVectorToPool(&constInt, positions, 0, kLen, nullptr));
    auto* flatInt = static_cast<Vector<int32_t>*>(intCopy.get());
    for (int i = 0; i < kLen; ++i) {
        if (positions[i] == -1) {
            EXPECT_TRUE(flatInt->IsNull(i));
        } else {
            EXPECT_FALSE(flatInt->IsNull(i));
            EXPECT_EQ(flatInt->GetValue(i), 42);
        }
    }

    // 2. Two-arg single-slot NULL int32 ConstVector (pos=1 must not read false non-null, pos>=64 must not OOB).
    ConstVector<int32_t> constNullInt(0, OMNI_INT);
    constNullInt.SetNull(0);
    std::unique_ptr<BaseVector> nullIntCopy(
        VectorHelper::CopyPositionsVectorToPool(&constNullInt, positions, 0, kLen, nullptr));
    for (int i = 0; i < kLen; ++i) {
        EXPECT_TRUE(nullIntCopy->IsNull(i));
    }

    // 3. Two-arg single-slot VARCHAR ConstVector (non-null and NULL) with stringCapacity=0 sizing loop.
    ConstVector<std::string_view> constStr("hello_const", OMNI_VARCHAR);
    std::unique_ptr<BaseVector> strCopy(
        VectorHelper::CopyPositionsVectorToPool(&constStr, positions, 0, kLen, nullptr, 0));
    auto* flatStr = static_cast<Vector<LargeStringContainer<std::string_view>>*>(strCopy.get());
    for (int i = 0; i < kLen; ++i) {
        if (positions[i] == -1) {
            EXPECT_TRUE(flatStr->IsNull(i));
        } else {
            EXPECT_FALSE(flatStr->IsNull(i));
            EXPECT_EQ(flatStr->GetValue(i), "hello_const");
        }
    }

    ConstVector<std::string_view> constNullStr("ignored", OMNI_VARCHAR);
    constNullStr.SetNull(0);
    std::unique_ptr<BaseVector> nullStrCopy(
        VectorHelper::CopyPositionsVectorToPool(&constNullStr, positions, 0, kLen, nullptr, 0));
    for (int i = 0; i < kLen; ++i) {
        EXPECT_TRUE(nullStrCopy->IsNull(i));
    }

    // 4. Sized ConstVector with bit-0 NULL semantics must remain NULL across all non-sentinel rows.
    ConstVector<int32_t> sizedNullConst(99, OMNI_INT, 128);
    sizedNullConst.SetNull(0);
    std::unique_ptr<BaseVector> sizedNullCopy(
        VectorHelper::CopyPositionsVectorToPool(&sizedNullConst, positions, 0, kLen, nullptr));
    for (int i = 0; i < kLen; ++i) {
        EXPECT_TRUE(sizedNullCopy->IsNull(i));
    }
}

TEST(VectorHelper, estimateLocalVectorBatchesBytesHandlesConstSharedDictAndOverlappingSlices)
{
    using namespace omniruntime::type;
    DenyPositiveGrowthListener listener;
    omniruntime::mem::OmniTaskMemoryPool pool(&listener);

    // 1. Two-arg single-slot constants initialize size=1 and never amplify inline values by row count.
    {
        auto batch = std::make_unique<VectorBatch>(1000);
        auto* cInt = new ConstVector<int64_t>(42, OMNI_LONG);
        auto* cStr = new ConstVector<std::string_view>("constant_payload", OMNI_VARCHAR);
        auto* cNull = new ConstVector<int64_t>(0, OMNI_LONG);
        cNull->SetNull(0);
        EXPECT_EQ(cInt->GetSize(), 1);
        EXPECT_EQ(cStr->GetSize(), 1);
        EXPECT_EQ(cNull->GetSize(), 1);
        batch->Append(cInt);
        batch->Append(cStr);
        batch->Append(cNull);
        EXPECT_EQ(EstimateLocalVectorBatchesBytes({batch.get()}),
                  static_cast<uint64_t>(3 * NullsBuffer::CalculateNbytes(1)));
    }

    // 2. Sized large constants report only their physical bitmap (never size * sizeof(T)).
    {
        constexpr int32_t kLarge = 100000;
        const uint64_t expectedBitmap = static_cast<uint64_t>(NullsBuffer::CalculateNbytes(kLarge));
        auto unpooledBatch = std::make_unique<VectorBatch>(kLarge);
        unpooledBatch->Append(new ConstVector<int64_t>(7, OMNI_LONG, kLarge));
        EXPECT_EQ(EstimateLocalVectorBatchesBytes({unpooledBatch.get()}), expectedBitmap);
        EXPECT_LT(expectedBitmap, static_cast<uint64_t>(kLarge) * sizeof(int64_t) / 4);

        auto pooledBatch = std::make_unique<VectorBatch>(kLarge);
        pooledBatch->Append(new ConstVector<int64_t>(7, OMNI_LONG, kLarge, &pool));
        EXPECT_EQ(EstimateLocalVectorBatchesBytes({pooledBatch.get()}), expectedBitmap);
        pooledBatch.reset();
        EXPECT_EQ(pool.currentBytes(), 0);
    }

    // 3. Dictionary string uses real backing capacity (not rows * 200) and deduplicates shared dictionary.
    {
        constexpr int32_t kRows = 10000;
        auto dictBase = std::make_unique<Vector<LargeStringContainer<std::string_view>>>(2, &pool, 64);
        dictBase->SetValue(0, "a");
        dictBase->SetValue(1, "bb");
        std::vector<int32_t> ids(kRows, 0);
        auto* d0 = VectorHelper::CreateStringDictionary(ids.data(), kRows, dictBase.get(), false, &pool);
        auto* d1 = VectorHelper::CreateStringDictionary(ids.data(), kRows, dictBase.get(), false, &pool);
        dictBase.reset();
        auto b0 = std::make_unique<VectorBatch>(kRows);
        auto b1 = std::make_unique<VectorBatch>(kRows);
        b0->Append(d0);
        b1->Append(d1);
        const uint64_t singleEst = EstimateLocalVectorBatchesBytes({b0.get()});
        const uint64_t expectedSingle =
            static_cast<uint64_t>(NullsBuffer::CalculateNbytes(kRows)) + 3 * sizeof(int32_t) + 64;
        EXPECT_EQ(singleEst, expectedSingle);
        // Second batch shares the same string dictionary storage & offsets; only its own nulls add.
        const uint64_t pairEst = EstimateLocalVectorBatchesBytes({b0.get(), b1.get()});
        EXPECT_EQ(pairEst, expectedSingle + static_cast<uint64_t>(NullsBuffer::CalculateNbytes(kRows)));
        b0.reset();
        b1.reset();
        EXPECT_EQ(pool.currentBytes(), 0);
    }

    // 4. Overlapping slices of one flat allocation never double-count beyond underlying span.
    {
        auto src = std::make_unique<Vector<int64_t>>(1000, &pool);
        for (int32_t i = 0; i < 1000; ++i)
            src->SetValue(i, i);
        auto b0 = std::make_unique<VectorBatch>(800);
        auto b1 = std::make_unique<VectorBatch>(800);
        b0->Append(src->Slice(0, 800));
        b1->Append(src->Slice(200, 800));
        src.reset();
        const uint64_t est = EstimateLocalVectorBatchesBytes({b0.get(), b1.get()});
        const uint64_t maxExpected =
            1000 * sizeof(int64_t) + static_cast<uint64_t>(2 * NullsBuffer::CalculateNbytes(800));
        EXPECT_LE(est, maxExpected);
        EXPECT_GE(est, 1000 * sizeof(int64_t));
        b0.reset();
        b1.reset();
        EXPECT_EQ(pool.currentBytes(), 0);
    }

    // 5. Shared child column in a wide RowVector is counted once.
    {
        auto sharedChild = std::make_shared<Vector<int64_t>>(128, &pool);
        auto* row = new RowVector(128, std::vector<std::shared_ptr<BaseVector>>{sharedChild, sharedChild}, &pool);
        auto batch = std::make_unique<VectorBatch>(128);
        batch->Append(row);
        const uint64_t est = EstimateLocalVectorBatchesBytes({batch.get()});
        const uint64_t expected = static_cast<uint64_t>(2 * NullsBuffer::CalculateNbytes(128)) + 128 * sizeof(int64_t);
        EXPECT_EQ(est, expected);
        batch.reset();
        sharedChild.reset();
        EXPECT_EQ(pool.currentBytes(), 0);
    }
}
} // namespace VectorHelperTest
