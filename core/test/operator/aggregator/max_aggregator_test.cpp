/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2020-2026. All rights reserved.
 * Description: Unit tests for Max aggregation. Covers INT, LONG, OMNI_BYTE, OMNI_VARBINARY.
 */

#include <cmath>
#include <limits>
#include <memory>
#include <vector>
#include <gtest/gtest.h>
#include "operator/aggregation/aggregator/aggregator_factory.h"
#include "operator/aggregation/aggregator/aggregator_util.h"
#include "operator/aggregation/aggregator/aggregator.h"
#include "vector/vector_helper.h"
#include "vector/vector.h"
#include "type/data_type.h"
#include "util/type_util.h"
#include "util/test_util.h"
#include "operator/execution_context.h"

namespace omniruntime {
using namespace omniruntime::vec;
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace TestUtil;

static std::unique_ptr<AggregateState[]> NewAndInitState(Aggregator *agg, int32_t off = 0)
{
    auto state = std::make_unique<AggregateState[]>(agg->GetStateSize());
    agg->SetStateOffset(off);
    agg->InitState(state.get());
    return state;
}

// ---- Max: Int ----
template <typename T>
static void CheckMaxFloatingExtrema(DataTypePtr type)
{
    MaxAggregatorFactory factory;
    std::vector<int32_t> ch = {0};
    auto types = AggregatorUtil::WrapWithDataTypes(type);
    ExecutionContext ctx;
    auto agg = factory.CreateAggregator(*types, *types, ch, true, false, false);
    ASSERT_NE(agg, nullptr);
    agg->SetExecutionContext(&ctx);
    const T nan = std::numeric_limits<T>::quiet_NaN();
    const T inf = std::numeric_limits<T>::infinity();
    auto check = [&](AggregateState *state, T expected) {
        Vector<T> out(1);
        std::vector<BaseVector *> vectors{&out};
        agg->ExtractValues(state, vectors, 0);
        EXPECT_FALSE(out.IsNull(0));
        if (std::isnan(expected)) {
            EXPECT_TRUE(std::isnan(out.GetValue(0)));
        } else {
            EXPECT_EQ(out.GetValue(0), expected);
        }
    };
    auto first = NewAndInitState(agg.get());
    auto second = NewAndInitState(agg.get());
    auto *input = new Vector<T>(5);
    input->SetValue(0, nan);
    input->SetValue(1, -inf);
    input->SetValue(2, T(3));
    input->SetValue(3, nan);
    input->SetNull(4);
    auto *batch = new VectorBatch(5);
    batch->Append(input);
    std::vector<AggregateState *> groups{first.get(), second.get(), first.get(), first.get(), second.get()};
    agg->ProcessGroup(groups, batch, 0);
    check(first.get(), nan);
    check(second.get(), -inf);
    auto spill = NewAndInitState(agg.get());
    std::vector<UnspillRowInfo> rows{{spill.get(), batch, 0}, {spill.get(), batch, 2}};
    int32_t index = 0;
    agg->ProcessGroupUnspill(rows, 2, index);
    check(spill.get(), nan);
    int32_t ids[] = {2, 0, 3};
    auto *dict = new VectorBatch(3);
    dict->Append(VectorHelper::CreateDictionary(ids, 3, input));
    auto single = NewAndInitState(agg.get());
    agg->ProcessGroup(single.get(), dict, 1, 2);
    check(single.get(), nan);
    agg->ProcessGroup(single.get(), dict, 0, 1);
    check(single.get(), nan);
    VectorHelper::FreeVecBatch(dict);
    VectorHelper::FreeVecBatch(batch);
    auto *constant = new VectorBatch(2);
    constant->Append(new ConstVector<T>(nan, type->GetId(), 2));
    single = NewAndInitState(agg.get());
    agg->ProcessGroup(single.get(), constant, 0, 2);
    check(single.get(), nan);
    VectorHelper::FreeVecBatch(constant);
}

TEST(MaxAggregatorTest, FloatingExtrema)
{
    CheckMaxFloatingExtrema<float>(FloatType());
    CheckMaxFloatingExtrema<double>(DoubleType());
}

TEST(MaxAggregatorTest, Int_Basic)
{
    MaxAggregatorFactory factory;
    std::vector<int32_t> ch = {0};
    auto inTypes = AggregatorUtil::WrapWithDataTypes(IntType());
    auto outTypes = AggregatorUtil::WrapWithDataTypes(IntType());
    auto agg = factory.CreateAggregator(*inTypes, *outTypes, ch, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto ctx = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(ctx.get());

    auto *input = new Vector<int32_t>(5);
    input->SetValue(0, 10);
    input->SetValue(1, 3);
    input->SetValue(2, 7);
    input->SetValue(3, -5);
    input->SetValue(4, 2);
    auto *batch = new VectorBatch(1);
    batch->Append(input);

    auto *resVal = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVecs = {resVal};

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), batch, 0, 5);
    agg->ExtractValues(state.get(), extractVecs, 0);

    EXPECT_FALSE(resVal->IsNull(0));
    EXPECT_EQ(10, resVal->GetValue(0));

    VectorHelper::FreeVecBatch(batch);
    delete resVal;
}

// ---- Max: Long ----
TEST(MaxAggregatorTest, Long_Basic)
{
    MaxAggregatorFactory factory;
    std::vector<int32_t> ch = {0};
    auto inTypes = AggregatorUtil::WrapWithDataTypes(LongType());
    auto outTypes = AggregatorUtil::WrapWithDataTypes(LongType());
    auto agg = factory.CreateAggregator(*inTypes, *outTypes, ch, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto ctx = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(ctx.get());

    auto *input = new Vector<int64_t>(4);
    input->SetValue(0, 100);
    input->SetValue(1, 50);
    input->SetValue(2, 200);
    input->SetValue(3, 25);
    auto *batch = new VectorBatch(1);
    batch->Append(input);

    auto *resVal = new Vector<int64_t>(1);
    std::vector<BaseVector *> extractVecs = {resVal};

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), batch, 0, 4);
    agg->ExtractValues(state.get(), extractVecs, 0);

    EXPECT_FALSE(resVal->IsNull(0));
    EXPECT_EQ(200, resVal->GetValue(0));

    VectorHelper::FreeVecBatch(batch);
    delete resVal;
}

// ---- Max: Byte (OMNI_BYTE) ----
TEST(MaxAggregatorTest, Byte_Basic)
{
    MaxAggregatorFactory factory;
    std::vector<int32_t> ch = {0};
    auto inTypes = AggregatorUtil::WrapWithDataTypes(ByteType());
    auto outTypes = AggregatorUtil::WrapWithDataTypes(ByteType());
    auto agg = factory.CreateAggregator(*inTypes, *outTypes, ch, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto ctx = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(ctx.get());

    auto *input = new Vector<int8_t>(5);
    input->SetValue(0, 10);
    input->SetValue(1, 3);
    input->SetValue(2, 7);
    input->SetValue(3, -5);
    input->SetValue(4, 2);
    auto *batch = new VectorBatch(1);
    batch->Append(input);

    auto *resVal = new Vector<int8_t>(1);
    std::vector<BaseVector *> extractVecs = {resVal};

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), batch, 0, 5);
    agg->ExtractValues(state.get(), extractVecs, 0);

    EXPECT_FALSE(resVal->IsNull(0));
    EXPECT_EQ(10, resVal->GetValue(0));

    VectorHelper::FreeVecBatch(batch);
    delete resVal;
}

// ---- Max: Varbinary (OMNI_VARBINARY), byte-order ----
TEST(MaxAggregatorTest, Varbinary_Basic)
{
    MaxAggregatorFactory factory;
    std::vector<int32_t> ch = {0};
    auto inTypes = AggregatorUtil::WrapWithDataTypes(VarBinaryType());
    auto outTypes = AggregatorUtil::WrapWithDataTypes(VarBinaryType());
    auto agg = factory.CreateAggregator(*inTypes, *outTypes, ch, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto ctx = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(ctx.get());

    std::string vals[] = {"xyz", "abc", "mno"};
    auto *input = new Vector<LargeStringContainer<std::string_view>>(3);
    for (int i = 0; i < 3; i++) {
        std::string_view sv(vals[i].data(), vals[i].size());
        input->SetValue(i, sv);
    }
    auto *batch = new VectorBatch(1);
    batch->Append(input);

    auto *resVal = new Vector<LargeStringContainer<std::string_view>>(1);
    std::vector<BaseVector *> extractVecs = {resVal};

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), batch, 0, 3);
    agg->ExtractValues(state.get(), extractVecs, 0);

    EXPECT_FALSE(resVal->IsNull(0));
    auto res = resVal->GetValue(0);
    EXPECT_EQ(3u, res.size());
    EXPECT_EQ(0, std::memcmp(res.data(), "xyz", 3));

    VectorHelper::FreeVecBatch(batch);
    delete resVal;
}

// ---- Max: Null input ----
TEST(MaxAggregatorTest, Int_AllNull)
{
    MaxAggregatorFactory factory;
    std::vector<int32_t> ch = {0};
    auto inTypes = AggregatorUtil::WrapWithDataTypes(IntType());
    auto outTypes = AggregatorUtil::WrapWithDataTypes(IntType());
    auto agg = factory.CreateAggregator(*inTypes, *outTypes, ch, true, false, false);
    ASSERT_NE(agg, nullptr);

    auto ctx = std::make_unique<ExecutionContext>();
    agg->SetExecutionContext(ctx.get());

    auto *input = new Vector<int32_t>(3);
    input->SetNull(0);
    input->SetNull(1);
    input->SetNull(2);
    auto *batch = new VectorBatch(1);
    batch->Append(input);

    auto *resVal = new Vector<int32_t>(1);
    std::vector<BaseVector *> extractVecs = {resVal};

    auto state = NewAndInitState(agg.get());
    agg->ProcessGroup(state.get(), batch, 0, 3);
    agg->ExtractValues(state.get(), extractVecs, 0);

    EXPECT_TRUE(resVal->IsNull(0));

    VectorHelper::FreeVecBatch(batch);
    delete resVal;
}

}  // namespace omniruntime
