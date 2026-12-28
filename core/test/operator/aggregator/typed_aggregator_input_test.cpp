// Exercise the shared input path used by single-channel typed aggregations.
#include <gtest/gtest.h>
#include "operator/aggregation/aggregator/max_aggregator.h"
#include "operator/aggregation/aggregator/min_aggregator.h"
#include "util/test_pool_fixture.h"
#include "util/type_util.h"

namespace omniruntime {
namespace {
using namespace omniruntime::op;
using namespace omniruntime::type;
using namespace omniruntime::vec;
using omniruntime::test::TestPoolFixture;

template <typename Agg>
class InputProbe : public Agg {
public:
    InputProbe(const DataTypes& types, std::vector<int32_t>& channels) : Agg(types, types, channels, true, false, false)
    {
    }

    using Agg::GetVector;
};

TEST_F(TestPoolFixture, SingleChannelMinMaxUsesInputBitmapAtRowOffset)
{
    ExecutionContext context(4096, pool());
    const DataTypes types({IntType()});
    std::vector<int32_t> channels{1};
    InputProbe<MinAggregator<OMNI_INT, OMNI_INT>> minAgg(types, channels);
    InputProbe<MaxAggregator<OMNI_INT, OMNI_INT>> maxAgg(types, channels);
    minAgg.SetExecutionContext(&context);
    maxAgg.SetExecutionContext(&context);

    VectorBatch batch(5);
    batch.Append(new Vector<int32_t>(5, pool()));
    auto* values = new Vector<int32_t>(5, pool());
    batch.Append(values);
    const int32_t input[] = {-999, 7, 99, -3, 999};
    for (int i = 0; i < 5; ++i)
        values->SetValue(i, input[i]);

    std::shared_ptr<NullsHelper> nulls;
    const int calls = listener()->callCount;
    EXPECT_EQ(minAgg.GetVector(&batch, 1, 3, &nulls), values);
    EXPECT_EQ(nulls, nullptr);
    values->SetNull(2);
    EXPECT_EQ(maxAgg.GetVector(&batch, 1, 3, &nulls), values);
    ASSERT_NE(nulls, nullptr);
    EXPECT_FALSE((*nulls)[0]);
    EXPECT_TRUE((*nulls)[1]);
    EXPECT_FALSE((*nulls)[2]);
    EXPECT_EQ(listener()->callCount, calls);

    auto check = [&](TypedAggregator& agg, int32_t expected) {
        std::vector<AggregateState> state(agg.GetStateSize());
        agg.SetStateOffset(0);
        agg.InitState(state.data());
        agg.ProcessGroup(state.data(), &batch, 1, 3);
        Vector<int32_t> output(1, pool());
        std::vector<BaseVector*> columns{&output};
        agg.ExtractValues(state.data(), columns, 0);
        EXPECT_FALSE(output.IsNull(0));
        EXPECT_EQ(output.GetValue(0), expected);
    };
    check(minAgg, -3);
    check(maxAgg, 7);
}

TEST_F(TestPoolFixture, MultiChannelInputStillCombinesNullsUsingTaskPool)
{
    ExecutionContext context(4096, pool());
    const DataTypes types({IntType(), IntType()});
    std::vector<int32_t> channels{1, 0};
    InputProbe<MaxAggregator<OMNI_INT, OMNI_INT>> probe(types, channels);
    probe.SetExecutionContext(&context);
    VectorBatch batch(3);
    batch.Append(new Vector<int32_t>(3, pool()));
    batch.Append(new Vector<int32_t>(3, pool()));
    batch.Get(0)->SetNull(0);
    batch.Get(1)->SetNull(2);
    const auto before = pool()->currentBytes();
    std::shared_ptr<NullsHelper> nulls;
    EXPECT_EQ(probe.GetVector(&batch, 0, 3, &nulls), batch.Get(1));
    ASSERT_NE(nulls, nullptr);
    EXPECT_TRUE((*nulls)[0]);
    EXPECT_FALSE((*nulls)[1]);
    EXPECT_TRUE((*nulls)[2]);
    EXPECT_GT(pool()->currentBytes(), before);
    nulls.reset();
    EXPECT_EQ(pool()->currentBytes(), before);
}
} // namespace
} // namespace omniruntime
