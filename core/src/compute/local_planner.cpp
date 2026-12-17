/*
* You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#include "local_planner.h"

#include <algorithm>
#include <limits>
#include <optional>

#include <operator/aggregation/group_aggregation_expr.h>
#include <operator/aggregation/sort_aggregation_expr.h>

#include "operator/join/hash_builder_expr.h"
#include "operator/join/lookup_join_expr.h"
#include "operator/join/lookup_join_wrapper.h"
#include "operator/join/nest_loop_join_builder.h"
#include "operator/join/nest_loop_join_lookup_wrapper.h"
#include "operator/join/cascading_lookup_join.h"
#include "operator/limit/limit.h"
#include "operator/sort/sort_expr.h"
#include "operator/topn/topn_expr.h"
#include "operator/topnsort/topn_sort_expr.h"
#include "operator/union/union.h"
#include "operator/window/window_expr.h"
#include "operator/window/window_group_limit_expr.h"
#include "operator/join/sortmergejoin/sort_merge_join_expr_v2.h"
#include <operator/aggregation/non_group_aggregation_expr.h>
#include "operator/expand/expand.h"
#include "operator/grouping/grouping.h"
#include "operator/unnest/unnest.h"
#include "operator/tablescan/TableScan.h"
#include "compute/task.h"

namespace omniruntime::compute {

namespace {
constexpr int32_t UNBOUNDED_ROW_NUMBER = std::numeric_limits<int32_t>::max();

std::optional<int32_t> InferRowNumberLimit(const expressions::Expr *expression, int32_t rankColumn,
    type::DataTypeId rankType)
{
    using expressions::Operator;
    const auto *binary = dynamic_cast<const expressions::BinaryExpr *>(expression);
    if (binary == nullptr) {
        // Simple field NULL checks cannot throw and impose no bound of their own.
        const auto *unary = dynamic_cast<const expressions::UnaryExpr *>(expression);
        const auto *check = dynamic_cast<const expressions::IsNullExpr *>(
            unary != nullptr && unary->op == Operator::NOT ? unary->exp : expression);
        const auto *field = check == nullptr ? nullptr : dynamic_cast<const expressions::FieldExpr *>(check->value);
        return field != nullptr && field->input == nullptr ? std::optional{UNBOUNDED_ROW_NUMBER} : std::nullopt;
    }
    if (binary->op == Operator::AND || binary->op == Operator::OR) {
        const auto left = InferRowNumberLimit(binary->left, rankColumn, rankType);
        const auto right = InferRowNumberLimit(binary->right, rankColumn, rankType);
        if (!left || !right) {
            return std::nullopt;
        }
        return binary->op == Operator::AND ? std::min(*left, *right) : std::max(*left, *right);
    }

    const auto *field = dynamic_cast<const expressions::FieldExpr *>(binary->left);
    const auto *literal = dynamic_cast<const expressions::LiteralExpr *>(binary->right);
    const bool literalFirst = field == nullptr;
    if (literalFirst) {
        field = dynamic_cast<const expressions::FieldExpr *>(binary->right);
        literal = dynamic_cast<const expressions::LiteralExpr *>(binary->left);
    }
    if (field == nullptr || field->input != nullptr || field->colVal != rankColumn || literal == nullptr ||
        literal->isNull || literal->GetReturnTypeId() != rankType) {
        return std::nullopt;
    }
    const bool exclusive = binary->op == (literalFirst ? Operator::GT : Operator::LT);
    const bool inclusive = binary->op == Operator::EQ || binary->op == (literalFirst ? Operator::GTE : Operator::LTE);
    if (!exclusive && !inclusive) {
        return std::nullopt;
    }
    const int64_t value = rankType == type::OMNI_INT ? literal->intVal : literal->longVal;
    if (value <= 0 || value > UNBOUNDED_ROW_NUMBER) {
        return std::nullopt;
    }
    return static_cast<int32_t>(value) - (exclusive ? 1 : 0);
}

int32_t GetWindowOutputLimit(const WindowNode &window, const FilterNode *filter)
{
    const auto &functions = window.GetWindowFunctionTypes();
    if (filter == nullptr || functions.size() != 1 || functions.front() != OMNI_WINDOW_TYPE_ROW_NUMBER) {
        return 0;
    }
    const auto rankColumn = static_cast<int32_t>(window.GetOutputCols().size());
    const auto rankType = window.OutputType()->GetType(rankColumn)->GetId();
    if (rankType != type::OMNI_INT && rankType != type::OMNI_LONG) {
        return 0;
    }
    const auto bound = InferRowNumberLimit(filter->GetFilterExpr(), rankColumn, rankType);
    return bound && *bound < UNBOUNDED_ROW_NUMBER ? *bound : 0;
}
} // namespace

// Returns ture if source nodes must run in a separate pipeline
bool MustStartNewPipeline(int sourceId) { return sourceId != 0; }

std::shared_ptr<omniruntime::op::Operator> createOperator(
    OperatorFactory* factory, const std::shared_ptr<const PlanNode>& planNode)
{
    std::shared_ptr<omniruntime::op::Operator> operatorPtr(factory->CreateOperator());
    operatorPtr->setNoMoreInput(false);
    operatorPtr->SetPlanNodeId(planNode->Id());
    if (operatorPtr->operatorType().empty()) {
        operatorPtr->SetOperatorType(string(planNode->Name()));
    }
    return std::move(operatorPtr);
}

std::shared_ptr<omniruntime::op::Operator> createUnionBuildOperator(
    std::shared_ptr<omniruntime::op::Operator> unionOperator,
    const std::shared_ptr<const PlanNode>& planNode)
{
    std::shared_ptr<omniruntime::op::Operator> unionBuildOperator = std::make_shared<UnionBuildOperator>(unionOperator);
    unionBuildOperator->setNoMoreInput(false);
    unionBuildOperator->SetPlanNodeId(planNode->Id());
    if (unionBuildOperator->operatorType().empty()) {
        unionBuildOperator->SetOperatorType(string(planNode->Name()));
    }
    return std::move(unionBuildOperator);
}

OperatorFactory* createOperatorFactory(
    const std::shared_ptr<const PlanNode>& planNode,
    const config::QueryConfig& queryConfig,
    const LocalPlanner::ScanSplitStores &scanSplitStores,
    const FilterNode *parentFilter)
{
    if (auto orderByNode = std::dynamic_pointer_cast<const OrderByNode>(planNode)) {
        return SortWithExprOperatorFactory::CreateSortWithExprOperatorFactory(orderByNode, queryConfig);
    } else if (auto projectNode = std::dynamic_pointer_cast<const ProjectNode>(planNode)) {
        return CreateProjectOperatorFactory(projectNode, queryConfig);
    } else if (auto filterNode = std::dynamic_pointer_cast<const FilterNode>(planNode)) {
        return CreateFilterOperatorFactory(filterNode, queryConfig);
    } else if (auto windowNode = std::dynamic_pointer_cast<const WindowNode>(planNode)) {
        return WindowWithExprOperatorFactory::CreateWindowWithExprOperatorFactory(
            windowNode, queryConfig, GetWindowOutputLimit(*windowNode, parentFilter));
    } else if (auto windowGroupLimitNode = std::dynamic_pointer_cast<const WindowGroupLimitNode>(planNode)) {
        return WindowGroupLimitWithExprOperatorFactory::CreateWindowGroupLimitWithExprOperatorFactory(windowGroupLimitNode, queryConfig);
    } else if (auto topNNode = std::dynamic_pointer_cast<const TopNNode>(planNode)) {
        return TopNWithExprOperatorFactory::CreateTopNWithExprOperatorFactory(topNNode, queryConfig);
    } else if (auto topNSortNode = std::dynamic_pointer_cast<const TopNSortNode>(planNode)) {
        return TopNSortWithExprOperatorFactory::CreateTopNSortWithExprOperatorFactory(
            topNSortNode, queryConfig);
    } else if (auto limitNode = std::dynamic_pointer_cast<const LimitNode>(planNode)) {
        return LimitOperatorFactory::CreateLimitOperatorFactory(limitNode);
    } else if (auto unionNode = std::dynamic_pointer_cast<const UnionNode>(planNode)) {
        return UnionOperatorFactory::CreateUnionOperatorFactory(unionNode);
    } else if (auto valueStreamNode = std::dynamic_pointer_cast<const ValueStreamNode>(planNode)) {
        return ValueStreamFactory::CreateValueStreamFactory(valueStreamNode);
    } else if (auto aggregationNode = std::dynamic_pointer_cast<const AggregationNode>(planNode)) {
        if (aggregationNode->GetGroupByKeys().empty()) {
            return AggregationWithExprOperatorFactory::CreateAggregationWithExprOperatorFactory(
                aggregationNode, queryConfig);
        }
        if (aggregationNode->IsSorted()) {
            return SortAggregationWithExprOperatorFactory::CreateSortAggregationWithExprOperatorFactory(
                aggregationNode, queryConfig);
        }
        return HashAggregationWithExprOperatorFactory::CreateAggregationWithExprOperatorFactory(
            aggregationNode, queryConfig);
    } else if (auto expandNode = std::dynamic_pointer_cast<const ExpandNode>(planNode)) {
        return CreateExpandOperatorFactory(expandNode, queryConfig);
    } else if (auto groupingNode = std::dynamic_pointer_cast<const GroupingNode>(planNode)) {
        return GroupingOperatorFactory::CreateGroupingOperatorFactory(groupingNode, queryConfig);
    } else if (auto unnestNode = std::dynamic_pointer_cast<const UnnestNode>(planNode)) {
        return UnnestOperatorFactory::CreateUnnestOperatorFactory(unnestNode);
    } else if (auto tableScanNode = std::dynamic_pointer_cast<const TableScanNode>(planNode)) {
        // Each scan consumes its own queue. A scan without assigned splits is empty.
        const auto splits = scanSplitStores.find(tableScanNode->Id());
        return TableScanOperatorFactory::CreateTableScanOperatorFactory(
            tableScanNode, queryConfig, splits == scanSplitStores.end() ? nullptr : splits->second);
    } else {
        throw omniruntime::exception::OmniException(
            "PLANNODE_NOT_SUPPORT", "The plannode is not supported yet." + planNode->Id());
    }
}

std::pair<OperatorFactory*, HashBuilderOperatorFactory*> createHashBuilderOperatorPairFactory(
    const std::shared_ptr<const HashJoinNode>& joinNode,
    const config::QueryConfig& queryConfig)
{
    auto buildKeysSize = joinNode->RightKeys().size();
    bool isWithExpr = false;
    for (size_t index = 0; index < buildKeysSize; index++) {
        auto expr = joinNode->RightKeys()[index];
        if (expr->GetType() != omniruntime::expressions::ExprType::FIELD_E) {
            isWithExpr = true;
            break;
        }
    }
    if (isWithExpr) {
        auto hashBuilderWithExprOperatorFactory =
            HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(joinNode, queryConfig);
        auto hashBuilderOperatorFactory = hashBuilderWithExprOperatorFactory->GetHashBuilderOperatorFactory();
        return std::make_pair(hashBuilderWithExprOperatorFactory, hashBuilderOperatorFactory);
    } else {
        auto hashBuilderOperatorFactory =
            HashBuilderOperatorFactory::CreateHashBuilderOperatorFactory(
                joinNode, queryConfig.SveJoinEnabled(), queryConfig.TaperEnabled());
        return std::make_pair(hashBuilderOperatorFactory, hashBuilderOperatorFactory);
    }
}

void planDetail(
    const std::shared_ptr<const PlanNode>& planNode,
    std::vector<std::shared_ptr<omniruntime::op::Operator>>* currentOperators,
    std::vector<std::shared_ptr<OmniDriver>>* drivers,
    std::vector<OperatorFactory*>* factories,
    const config::QueryConfig& queryConfig,
    const LocalPlanner::ScanSplitStores &scanSplitStores,
    const FilterNode *parentFilter = nullptr)
{
    OperatorFactory* factory = nullptr;
    if (!currentOperators) {
        drivers->emplace_back(std::make_unique<OmniDriver>());
        currentOperators = drivers->back()->operators();
        factories = drivers->back()->operatorFactories();
    }

    const auto &sources = planNode->Sources();
    std::vector<std::vector<std::shared_ptr<OmniDriver>>> builderDrivers(sources.size());
    if (sources.empty()) {
        drivers->back()->inputDriver = true;
    } else {
        const auto *filter = dynamic_cast<const FilterNode *>(planNode.get());
        for (int32_t i = 0; i < sources.size(); ++i) {
            bool newPipeline = MustStartNewPipeline(i);
            planDetail(sources[i], newPipeline ? nullptr : currentOperators,
                newPipeline ? &builderDrivers[i] : drivers, newPipeline ? nullptr : factories, queryConfig, scanSplitStores,
                filter);
        }
    }

    if (auto cascadingNode = std::dynamic_pointer_cast<const CascadingJoinNode>(planNode)) {
        const auto& buildNodes = cascadingNode->BuildNodes();
        const auto& buildKeysList = cascadingNode->BuildKeysList();

        OMNI_CHECK(buildNodes.size() == buildKeysList.size(),
            "Cascading build nodes size must equal build keys size");
        OMNI_CHECK(builderDrivers.size() == buildNodes.size() + 1,
            "Cascading sources size must equal probe plus build nodes size");

        std::vector<HashBuilderWithExprOperatorFactory*> hashBuilderFactories;

        for (size_t i = 0; i < buildNodes.size(); ++i) {
            const auto& buildKeys = buildKeysList[i];

            OMNI_CHECK(!builderDrivers[i + 1].empty(),
                "Cascading build driver cannot be empty");
            auto builderDriver = builderDrivers[i + 1][0];

            auto overflowConfig = queryConfig.IsOverFlowASNull()
                ? new OverflowConfig(OVERFLOW_CONFIG_NULL)
                : new OverflowConfig(OVERFLOW_CONFIG_EXCEPTION);

            auto hashBuilderOperatorFactory =
                new HashBuilderWithExprOperatorFactory(
                    OMNI_JOIN_TYPE_INNER,
                    *(buildNodes[i]->OutputType()),
                    buildKeys,
                    1,
                    overflowConfig,
                    false,
                    queryConfig.TaperEnabled());

            delete overflowConfig;
            overflowConfig = nullptr;

            builderDriver->operators()->emplace_back(
                createOperator(hashBuilderOperatorFactory, buildNodes[i]));
            factories->emplace_back(hashBuilderOperatorFactory);

            hashBuilderFactories.push_back(hashBuilderOperatorFactory);
        }

        auto cascadingFactory = CascadingLookupJoinOperatorFactory::CreateCascadingLookupJoinOperatorFactory(
            cascadingNode, hashBuilderFactories, queryConfig);

        factories->emplace_back(cascadingFactory);

        auto cascadingOperator = createOperator(cascadingFactory, cascadingNode);
        cascadingOperator->setInputOperatorCnt(1);
        currentOperators->emplace_back(cascadingOperator);

        for (auto builderDriver : builderDrivers) {
            drivers->insert(drivers->end(), builderDriver.begin(), builderDriver.end());
        }
        return;
    }

    if (auto joinNode = std::dynamic_pointer_cast<const HashJoinNode>(planNode)) {
        auto res = createHashBuilderOperatorPairFactory(joinNode, queryConfig);
        auto builderDriver = builderDrivers[1][0];
        builderDriver->operators()->emplace_back(createOperator(res.first, joinNode));
        factories->emplace_back(res.first);

        auto joinType = joinNode->GetJoinType();
        if (joinNode->IsFullJoin() || (joinNode->IsLeftJoin() && joinNode->IsBuildLeft()) || (joinNode->IsRightJoin() && joinNode->IsBuildRight())) {
            factory =
                LookupJoinWrapperOperatorFactory::CreateLookupJoinWrapperOperatorFactory(joinNode, res.second, queryConfig);
        } else {
            factory =
                LookupJoinWithExprOperatorFactory::CreateLookupJoinWithExprOperatorFactory(joinNode, res.second, queryConfig);
        }
    } else if (auto sortMergejoinNode = std::dynamic_pointer_cast<const MergeJoinNode>(planNode)) {
        auto streamedTableWithExprOperatorFactoryV2 =
            StreamedTableWithExprOperatorFactoryV2::CreateStreamedTableWithExprOperatorFactoryV2(
                sortMergejoinNode, queryConfig);
        auto bufferedTableWithExprOperatorFactoryV2 =
            BufferedTableWithExprOperatorFactoryV2::CreateBufferedTableWithExprOperatorFactoryV2(
                sortMergejoinNode, reinterpret_cast<int64_t>(streamedTableWithExprOperatorFactoryV2), queryConfig);
        auto builderDriver = builderDrivers[1][0];
        builderDriver->operators()->emplace_back(createOperator(bufferedTableWithExprOperatorFactoryV2, sortMergejoinNode));
        factories->emplace_back(bufferedTableWithExprOperatorFactoryV2);
        factory = streamedTableWithExprOperatorFactoryV2;
    } else if (auto nestedLoopJoinNode = std::dynamic_pointer_cast<const NestedLoopJoinNode>(planNode)) {
        auto nestedLoopJoinBuilderOperatorFactory =
            NestedLoopJoinBuildOperatorFactory::CreateNestedLoopJoinBuildOperatorFactory(nestedLoopJoinNode);
        auto nestedLoopJoinLookupWrapperOperatorFactory =
            NestLoopJoinLookupWrapperOperatorFactory::CreateNestLoopJoinLookupWrapperOperatorFactory(nestedLoopJoinNode, nestedLoopJoinBuilderOperatorFactory, queryConfig);
        auto builderDriver = builderDrivers[1][0];
        builderDriver->operators()->emplace_back(createOperator(nestedLoopJoinBuilderOperatorFactory, nestedLoopJoinNode));
        factories->emplace_back(nestedLoopJoinBuilderOperatorFactory);
        factory = nestedLoopJoinLookupWrapperOperatorFactory;
    } else {
        factory = createOperatorFactory(planNode, queryConfig, scanSplitStores, parentFilter);
    }

    auto currentOperator = createOperator(factory, planNode);
    currentOperator->setInputOperatorCnt(sources.size());
    currentOperators->emplace_back(currentOperator);
    factories->emplace_back(factory);

    if (auto unionNode = std::dynamic_pointer_cast<const UnionNode>(planNode)) {
        for (auto i = 1; i < sources.size(); i++) {
            auto builderDriver = builderDrivers[i][0];
            builderDriver->operators()->emplace_back(createUnionBuildOperator(currentOperator, planNode));
        }
    }

    for (auto builderDriver : builderDrivers) {
        drivers->insert(drivers->end(), builderDriver.begin(), builderDriver.end());
    }
}

void LocalPlanner::buildOperatorStats(std::vector<std::shared_ptr<OmniDriver>>* drivers)
{
    if (drivers->empty()) {
        LogError("drivers is empty");
        return;
    }

    for (auto index = 0; index <drivers->size(); ++index) {
        const auto operators = (*drivers)[index]->operators();
        if (operators->empty()) {
            LogError("operators is empty");
            return;
        }
        for (auto i = 0; i < operators->size(); ++i) {
            (*operators)[i]->SetOperatorId(i);
            (*operators)[i]->stats_ = OperatorStats(
                i,
                index,
                (*operators)[i]->planNodeId(),
                (*operators)[i]->operatorType());
        }
    }
}

void LocalPlanner::plan(
    const PlanFragment& fragment,
    std::vector<std::shared_ptr<OmniDriver>>* drivers,
    const config::QueryConfig& queryConfig,
    const ScanSplitStores &scanSplitStores)
{
    planDetail(fragment.planNode,
        nullptr,
        drivers,
        nullptr,
        queryConfig,
        scanSplitStores);
    (*drivers)[0]->outputDriver = true;
    for (const auto &driver : *drivers) {
        driver->PrepareIndexedSortInputs();
    }
    buildOperatorStats(drivers);
}
} // namespace omniruntime::compute
