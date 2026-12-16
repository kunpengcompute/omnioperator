/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */

#include "gtest/gtest.h"
#include "operator/aggregation/group_aggregation_expr.h"
#include "operator/join/dynamic_filter_generation.h"
#include "operator/join/hash_builder_expr.h"
#include "operator/join/lookup_join_expr.h"
#include "operator/limit/limit.h"
#include "operator/projection/projection.h"
#include "operator/util/function_type.h"
#include "operator/util/identity_projection.h"
#include "connectors/hive/TableHandle.h"
#include "plannode/RowVectorStream.h"
#include "plannode/planNode.h"
#include "util/config/QueryConfig.h"
#include "test/util/test_util.h"

#include <memory>
#include <vector>

using omniruntime::op::DynamicFilterGenerationSkip;
using omniruntime::op::GetDynamicFilterGenerationSkipReason;
using omniruntime::op::HashAggregationWithExprOperatorFactory;
using omniruntime::op::HashBuilderWithExprOperatorFactory;
using omniruntime::op::IdentityInputFromExpr;
using omniruntime::op::LimitOperator;
using omniruntime::op::LookupJoinWithExprOperatorFactory;
using omniruntime::op::OperatorConfig;
using RuntimeOperator = omniruntime::op::Operator;
using omniruntime::op::ProbeOperatorsCanReceiveDynamicFilter;
using omniruntime::op::ShouldGenerateDynamicFilters;
using omniruntime::connector::hive::HiveColumnHandle;
using omniruntime::connector::hive::HiveTableHandle;
using namespace omniruntime;
using namespace omniruntime::op;
using namespace omniruntime::expressions;
using namespace TestUtil;

namespace {

// Plan nodes keep raw expression pointers and do not delete the join keys.
struct ExprOwner {
    std::vector<Expr *> exprs;

    ~ExprOwner()
    {
        for (auto *expr : exprs) {
            delete expr;
        }
    }
};

class FakeScanOperator : public RuntimeOperator {
public:
    int32_t AddInput(omniruntime::vec::VectorBatch * /*vecBatch*/) override
    {
        return 0;
    }

    int32_t GetOutput(omniruntime::vec::VectorBatch ** /*result*/) override
    {
        return 0;
    }

    bool canAddDynamicFilter() const override
    {
        return true;
    }
};

PlanNodePtr MakeScan(HiveColumnHandle::ColumnType keyType)
{
    std::vector<std::shared_ptr<omniruntime::type::DataType>> types{LongType(), LongType()};
    std::vector<std::string> names{"join_key", "payload"};
    auto keyHandle = std::make_shared<HiveColumnHandle>("join_key", keyType, LongType(), LongType());
    auto payloadHandle =
        std::make_shared<HiveColumnHandle>("payload", HiveColumnHandle::ColumnType::kRegular, LongType(), LongType());
    std::unordered_map<std::string, std::shared_ptr<omniruntime::connector::ColumnHandle>> assignments;
    assignments["join_key"] = keyHandle;
    assignments["payload"] = payloadHandle;
    auto table = std::make_shared<HiveTableHandle>("test", "t", true, "");
    return std::make_shared<TableScanNode>("scan", types, names, table, assignments);
}

std::shared_ptr<const HashJoinNode> MakeJoin(PlanNodePtr probe, bool isShuffle,
    JoinType joinType = OMNI_JOIN_TYPE_INNER, BuildSide buildSide = BuildSide::OMNI_BUILD_RIGHT,
    Expr *leftKeyOverride = nullptr)
{
    Expr *leftKey = leftKeyOverride != nullptr ? leftKeyOverride : new FieldExpr(0, LongType());
    auto *rightKey = new FieldExpr(0, LongType());
    std::vector<ExprPtr> leftKeys{leftKey};
    std::vector<ExprPtr> rightKeys{rightKey};
    std::vector<Expr *> partitionKeys;
    auto buildTypes = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType()});
    auto leftTypes = probe ? probe->OutputType() : buildTypes;
    auto *node = new HashJoinNode("join", joinType, buildSide, false, isShuffle, leftKeys, rightKeys, nullptr,
        std::move(probe), nullptr, leftTypes, buildTypes, partitionKeys);
    return std::shared_ptr<const HashJoinNode>(node, [leftKey, rightKey](const HashJoinNode *finished) {
        delete finished;
        delete leftKey;
        delete rightKey;
    });
}

std::vector<omniruntime::op::IdentityProjection> LookupJoinIdentity(JoinType joinType, BuildSide buildSide)
{
    std::unordered_map<std::string, std::string> values{
        {config::QueryConfig::kDynamicFilterPushdownEnabled, "true"}};
    config::QueryConfig cfg(values);
    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), false, joinType, buildSide);
    auto *buildFactory = HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(join, cfg);
    auto *probeFactory = LookupJoinWithExprOperatorFactory::CreateLookupJoinWithExprOperatorFactory(
        join, buildFactory->GetHashBuilderOperatorFactory(), cfg);
    std::unique_ptr<RuntimeOperator> probe(probeFactory->CreateOperator());
    auto identity = probe->identityProjections();
    probe.reset();
    delete probeFactory;
    delete buildFactory;
    return identity;
}

HashAggregationWithExprOperatorFactory *MakeGroupingAggFactory(std::vector<Expr *> &groupByKeys, ExprOwner &owned)
{
    DataTypes sourceTypes(std::vector<DataTypePtr>{LongType(), LongType()});
    owned.exprs.push_back(new FieldExpr(1, LongType()));
    std::vector<Expr *> aggKeys{owned.exprs.back()};
    std::vector<std::vector<Expr *>> aggsKeys{aggKeys};
    std::vector<DataTypes> aggOut{DataTypes(std::vector<DataTypePtr>{LongType()})};
    std::vector<uint32_t> func{OMNI_AGGREGATION_TYPE_SUM};
    std::vector<uint32_t> mask{static_cast<uint32_t>(-1)};
    std::vector<bool> raw{true};
    std::vector<bool> partial{false};
    std::vector<Expr *> filters;
    return new HashAggregationWithExprOperatorFactory(groupByKeys, static_cast<uint32_t>(groupByKeys.size()), aggsKeys,
        filters, sourceTypes, aggOut, func, mask, raw, partial, OperatorConfig());
}

} // namespace

TEST(DynamicFilterGenerationTest, ShuffleJoinSkips)
{
    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), true);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join), DynamicFilterGenerationSkip::kShuffledJoin);
    EXPECT_FALSE(ShouldGenerateDynamicFilters(*join));
}

TEST(DynamicFilterGenerationTest, PlanOnlyDoesNotBlacklistAggregation)
{
    auto scan = MakeScan(HiveColumnHandle::ColumnType::kRegular);
    auto sourceDataTypes = scan->OutputType();
    auto *groupKey = new FieldExpr(0, LongType());
    auto *aggKey = new FieldExpr(1, LongType());
    std::vector<ExprPtr> groupingExprs{groupKey};
    std::vector<std::vector<ExprPtr>> aggsKeys{{aggKey}};
    std::vector<DataTypes> aggOut{DataTypes(std::vector<DataTypePtr>{LongType()})};
    auto *aggNode = new AggregationNode("agg", groupingExprs, 1, aggsKeys, sourceDataTypes, aggOut,
        std::vector<uint32_t>{0}, std::vector<ExprPtr>{}, std::vector<uint32_t>{4294967295u}, std::vector<bool>{true},
        std::vector<bool>{false}, false, sourceDataTypes, scan, AggregationNode::Step::K_SINGLE);
    std::shared_ptr<AggregationNode> agg(aggNode, [groupKey, aggKey](AggregationNode *node) {
        delete node;
        delete groupKey;
        delete aggKey;
    });
    auto join = MakeJoin(agg, false);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join), DynamicFilterGenerationSkip::kNone);
}

TEST(DynamicFilterGenerationTest, ValueStreamOperatorsSkip)
{
    auto types = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType()});
    auto vsNode = std::make_shared<ValueStreamNode>("vs", types, nullptr);
    auto join = MakeJoin(vsNode, false);
    std::vector<std::shared_ptr<RuntimeOperator>> ops;
    ops.emplace_back(std::shared_ptr<RuntimeOperator>(new ValueStream(vsNode)));
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join, ops), DynamicFilterGenerationSkip::kProbeCannotReceive);
    EXPECT_FALSE(ProbeOperatorsCanReceiveDynamicFilter(ops, 0u));
}

TEST(DynamicFilterGenerationTest, AggregationGroupingKeyReachesScan)
{
    ExprOwner owned;
    owned.exprs.push_back(new FieldExpr(0, LongType()));
    std::vector<Expr *> groupByKeys{owned.exprs.back()};
    std::unique_ptr<HashAggregationWithExprOperatorFactory> factory(MakeGroupingAggFactory(groupByKeys, owned));
    std::shared_ptr<RuntimeOperator> agg(factory->CreateOperator());
    std::vector<std::shared_ptr<RuntimeOperator>> ops;
    ops.emplace_back(std::make_shared<FakeScanOperator>());
    ops.emplace_back(agg);

    ASSERT_EQ(agg->identityProjections().size(), 1u);
    EXPECT_EQ(agg->identityProjections()[0].inputChannel, 0u);
    EXPECT_EQ(agg->identityProjections()[0].outputChannel, 0u);

    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), false);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join, ops), DynamicFilterGenerationSkip::kNone);
    EXPECT_TRUE(ProbeOperatorsCanReceiveDynamicFilter(ops, 0u));
    agg->Close();
}

TEST(DynamicFilterGenerationTest, AggregationNonIdentityGroupKeyBlocked)
{
    ExprOwner owned;
    auto *modRight = new LiteralExpr(3, LongType());
    modRight->longVal = 3;
    owned.exprs.push_back(
        new BinaryExpr(omniruntime::expressions::Operator::MOD, new FieldExpr(0, LongType()), modRight, LongType()));
    std::vector<Expr *> groupByKeys{owned.exprs.back()};
    std::unique_ptr<HashAggregationWithExprOperatorFactory> factory(MakeGroupingAggFactory(groupByKeys, owned));
    std::shared_ptr<RuntimeOperator> agg(factory->CreateOperator());
    std::vector<std::shared_ptr<RuntimeOperator>> ops;
    ops.emplace_back(std::make_shared<FakeScanOperator>());
    ops.emplace_back(agg);

    EXPECT_TRUE(agg->identityProjections().empty());
    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), false);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join, ops), DynamicFilterGenerationSkip::kProbeCannotReceive);
    agg->Close();
}

TEST(DynamicFilterGenerationTest, CastIdentityOnlyWidensIntegers)
{
    std::unique_ptr<Expr> widening(new FuncExpr("CAST", {new FieldExpr(0, IntType())}, LongType()));
    auto widened = IdentityInputFromExpr(widening.get());
    ASSERT_TRUE(widened.has_value());
    EXPECT_EQ(*widened, 0u);

    std::unique_ptr<Expr> narrowing(new FuncExpr("CAST", {new FieldExpr(1, LongType())}, IntType()));
    EXPECT_FALSE(IdentityInputFromExpr(narrowing.get()).has_value());

    std::unique_ptr<Expr> fromString(new FuncExpr("CAST", {new FieldExpr(1, VarcharType(16))}, LongType()));
    EXPECT_FALSE(IdentityInputFromExpr(fromString.get()).has_value());

    std::unique_ptr<Expr> fromDecimal(new FuncExpr("CAST", {new FieldExpr(1, Decimal64Type(18, 2))}, LongType()));
    EXPECT_FALSE(IdentityInputFromExpr(fromDecimal.get()).has_value());

    std::unique_ptr<Expr> aliased(new FuncExpr("alias", {new FieldExpr(1, LongType())}, LongType()));
    auto aliasIn = IdentityInputFromExpr(aliased.get());
    ASSERT_TRUE(aliasIn.has_value());
    EXPECT_EQ(*aliasIn, 1u);

    std::unique_ptr<Expr> nested(new FieldExpr(1, LongType(), 0, new FieldExpr(0, LongType())));
    EXPECT_FALSE(IdentityInputFromExpr(nested.get()).has_value());
}

TEST(DynamicFilterGenerationTest, VectorizedProjectPublishesFieldIdentity)
{
    std::vector<Expr *> exprs{
        new FieldExpr(2, LongType()),
        new FuncExpr("CAST", {new FieldExpr(1, LongType())}, IntType()),
    };
    DataTypes inputTypes(std::vector<DataTypePtr>{LongType(), LongType(), LongType()});
    std::unordered_map<std::string, std::string> values{
        {config::QueryConfig::KPreferVectorizationExpression, "true"}};
    config::QueryConfig cfg(values);
    auto evaluator = std::make_shared<codegen::ExpressionEvaluator>(exprs, inputTypes, cfg);
    evaluator->ProjectFuncGeneration();
    ASSERT_TRUE(evaluator->GetProjections().empty());

    ProjectionOperatorFactory factory(std::move(evaluator));
    std::unique_ptr<RuntimeOperator> project(factory.CreateOperator());
    ASSERT_EQ(project->identityProjections().size(), 1u);
    EXPECT_EQ(project->identityProjections()[0].inputChannel, 2u);
    EXPECT_EQ(project->identityProjections()[0].outputChannel, 0u);

    std::vector<std::shared_ptr<RuntimeOperator>> ops;
    ops.emplace_back(std::make_shared<FakeScanOperator>());
    ops.emplace_back(std::shared_ptr<RuntimeOperator>(factory.CreateOperator()));
    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), false);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join, ops), DynamicFilterGenerationSkip::kNone);
    EXPECT_FALSE(ProbeOperatorsCanReceiveDynamicFilter(ops, 1u));
}

TEST(DynamicFilterGenerationTest, CodegenProjectStillPublishesFieldIdentity)
{
    std::vector<Expr *> exprs{new FieldExpr(2, LongType()), new FieldExpr(0, IntType())};
    DataTypes inputTypes(std::vector<DataTypePtr>{IntType(), IntType(), LongType()});
    ProjectionOperatorFactory factory(std::make_shared<codegen::ExpressionEvaluator>(
        exprs, inputTypes, config::QueryConfig()));
    std::unique_ptr<RuntimeOperator> project(factory.CreateOperator());
    ASSERT_EQ(project->identityProjections().size(), 2u);
    EXPECT_EQ(project->identityProjections()[0].inputChannel, 2u);
    EXPECT_EQ(project->identityProjections()[0].outputChannel, 0u);
    EXPECT_EQ(project->identityProjections()[1].inputChannel, 0u);
    EXPECT_EQ(project->identityProjections()[1].outputChannel, 1u);
}

TEST(DynamicFilterGenerationTest, OnlyGenerateWhenUnmatchedProbeRowsAreDropped)
{
    auto scanType = HiveColumnHandle::ColumnType::kRegular;
    auto generates = [&](JoinType joinType, BuildSide buildSide) {
        auto join = MakeJoin(MakeScan(scanType), false, joinType, buildSide);
        return GetDynamicFilterGenerationSkipReason(*join);
    };

    EXPECT_EQ(generates(OMNI_JOIN_TYPE_INNER, BuildSide::OMNI_BUILD_RIGHT), DynamicFilterGenerationSkip::kNone);
    EXPECT_EQ(generates(OMNI_JOIN_TYPE_LEFT_SEMI, BuildSide::OMNI_BUILD_RIGHT), DynamicFilterGenerationSkip::kNone);
    EXPECT_EQ(generates(OMNI_JOIN_TYPE_RIGHT, BuildSide::OMNI_BUILD_RIGHT), DynamicFilterGenerationSkip::kNone);

    // Build on the left keeps the probe side as the preserved side of a RIGHT join, so a filter
    // there would drop rows the join must still emit null-extended.
    EXPECT_EQ(generates(OMNI_JOIN_TYPE_RIGHT, BuildSide::OMNI_BUILD_LEFT),
        DynamicFilterGenerationSkip::kJoinKeepsUnmatchedProbeRows);
    EXPECT_EQ(generates(OMNI_JOIN_TYPE_LEFT, BuildSide::OMNI_BUILD_RIGHT),
        DynamicFilterGenerationSkip::kJoinKeepsUnmatchedProbeRows);
    EXPECT_EQ(generates(OMNI_JOIN_TYPE_LEFT_ANTI, BuildSide::OMNI_BUILD_RIGHT),
        DynamicFilterGenerationSkip::kJoinKeepsUnmatchedProbeRows);
    EXPECT_EQ(generates(OMNI_JOIN_TYPE_FULL, BuildSide::OMNI_BUILD_RIGHT),
        DynamicFilterGenerationSkip::kJoinKeepsUnmatchedProbeRows);
}

TEST(DynamicFilterGenerationTest, ExpressionProbeKeyCannotReceive)
{
    // The cast unwrap belongs to upstream projections; a cast on the key itself becomes a
    // column appended by LookupJoinWithExprOperator, which no upstream operator has.
    auto *castKey = new FuncExpr("CAST", {new FieldExpr(0, IntType())}, LongType());
    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), false, OMNI_JOIN_TYPE_INNER,
        BuildSide::OMNI_BUILD_RIGHT, castKey);
    std::vector<std::shared_ptr<RuntimeOperator>> ops;
    ops.emplace_back(std::make_shared<FakeScanOperator>());
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join, ops), DynamicFilterGenerationSkip::kProbeCannotReceive);
}

TEST(DynamicFilterGenerationTest, ProbeColumnsArePassthroughUnlessNullExtended)
{
    // Probe rows may be dropped whenever unmatched build rows are not emitted with null probe
    // columns, so LEFT over a build-right table still reaches the scan.
    EXPECT_EQ(LookupJoinIdentity(OMNI_JOIN_TYPE_INNER, BuildSide::OMNI_BUILD_RIGHT).size(), 2u);
    EXPECT_EQ(LookupJoinIdentity(OMNI_JOIN_TYPE_LEFT, BuildSide::OMNI_BUILD_RIGHT).size(), 2u);
    EXPECT_EQ(LookupJoinIdentity(OMNI_JOIN_TYPE_RIGHT, BuildSide::OMNI_BUILD_LEFT).size(), 2u);

    EXPECT_TRUE(LookupJoinIdentity(OMNI_JOIN_TYPE_FULL, BuildSide::OMNI_BUILD_RIGHT).empty());
    EXPECT_TRUE(LookupJoinIdentity(OMNI_JOIN_TYPE_LEFT, BuildSide::OMNI_BUILD_LEFT).empty());
    EXPECT_TRUE(LookupJoinIdentity(OMNI_JOIN_TYPE_RIGHT, BuildSide::OMNI_BUILD_RIGHT).empty());
}

TEST(DynamicFilterGenerationTest, LimitOverScanStillGenerates)
{
    std::vector<std::shared_ptr<RuntimeOperator>> ops;
    ops.emplace_back(std::make_shared<FakeScanOperator>());
    ops.emplace_back(std::shared_ptr<RuntimeOperator>(new LimitOperator(10, 0, 2)));
    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), false);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join, ops), DynamicFilterGenerationSkip::kNone);
}

TEST(DynamicFilterGenerationTest, PartitionColumnJoinKeyStillGenerates)
{
    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kPartitionKey), false);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join), DynamicFilterGenerationSkip::kNone);
}

TEST(DynamicFilterGenerationTest, RegularScanJoinKeyGenerates)
{
    auto join = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), false);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join), DynamicFilterGenerationSkip::kNone);
    EXPECT_TRUE(ShouldGenerateDynamicFilters(*join));
}

TEST(DynamicFilterGenerationTest, IdentityProjectOverScanStillGenerates)
{
    auto scan = MakeScan(HiveColumnHandle::ColumnType::kRegular);
    auto *column0 = new FieldExpr(0, LongType());
    auto *column1 = new FieldExpr(1, LongType());
    std::vector<Expr *> projections{column0, column1};
    auto *projectNode = new ProjectNode("p", std::move(projections), scan);
    std::shared_ptr<ProjectNode> project(projectNode, [column0, column1](ProjectNode *node) {
        delete node;
        delete column0;
        delete column1;
    });
    auto join = MakeJoin(project, false);
    EXPECT_EQ(GetDynamicFilterGenerationSkipReason(*join), DynamicFilterGenerationSkip::kNone);
}

TEST(DynamicFilterGenerationTest, ExprFactoryHonorsSkip)
{
    std::unordered_map<std::string, std::string> values{
        {config::QueryConfig::kDynamicFilterPushdownEnabled, "true"}};
    config::QueryConfig cfg(values);

    auto vsTypes = std::make_shared<DataTypes>(std::vector<DataTypePtr>{LongType(), LongType()});
    auto vsJoin = MakeJoin(std::make_shared<ValueStreamNode>("vs", vsTypes, nullptr), false);
    auto *vsFactory = HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(vsJoin, cfg);
    // Factory only knows SHJ; probe identity walk happens in the planner.
    EXPECT_TRUE(vsFactory->GetHashBuilderOperatorFactory()->IsDynamicFilterPushdownEnabled());
    delete vsFactory;

    auto shuffleJoin = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), true);
    auto *shuffleFactory = HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(shuffleJoin, cfg);
    EXPECT_FALSE(shuffleFactory->GetHashBuilderOperatorFactory()->IsDynamicFilterPushdownEnabled());
    delete shuffleFactory;

    auto scanJoin = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kRegular), false);
    auto *scanFactory = HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(scanJoin, cfg);
    EXPECT_TRUE(scanFactory->GetHashBuilderOperatorFactory()->IsDynamicFilterPushdownEnabled());
    delete scanFactory;

    auto partJoin = MakeJoin(MakeScan(HiveColumnHandle::ColumnType::kPartitionKey), false);
    auto *partFactory = HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(partJoin, cfg);
    EXPECT_TRUE(partFactory->GetHashBuilderOperatorFactory()->IsDynamicFilterPushdownEnabled());
    delete partFactory;
}

// The join's passthrough rewrite keys off this, and the reader decides whether to drop rows from
// the very same enhancementJson entry, so the two must be read from one source.
TEST(DynamicFilterGenerationTest, TableHandleReportsRowDroppingFromEnhanceJson)
{
    EXPECT_TRUE(HiveTableHandle("test", "t", true, R"({"filterWhileDecode":true})").dropsFilteredRows());
    EXPECT_FALSE(HiveTableHandle("test", "t", true, R"({"filterWhileDecode":false})").dropsFilteredRows());

    // Absent, malformed and empty json all mean "legacy reader", never "drops rows".
    EXPECT_FALSE(HiveTableHandle("test", "t", true, R"({"ugi":"u"})").dropsFilteredRows());
    EXPECT_FALSE(HiveTableHandle("test", "t", true, R"({"filterWhileDecode":"true"})").dropsFilteredRows());
    EXPECT_FALSE(HiveTableHandle("test", "t", true, "not json").dropsFilteredRows());
    EXPECT_FALSE(HiveTableHandle("test", "t", true, "").dropsFilteredRows());
}
