/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#include <algorithm>
#include <map>
#include <memory>
#include <set>
#include <unordered_map>
#include "gtest/gtest.h"
#include "operator/join/hash_builder_expr.h"
#include "operator/join/join_filter_vectorized.h"
#include "operator/join/lookup_join_expr.h"
#include "operator/join/nest_loop_join_lookup.h"
#include "operator/window/window.h"
#include "operator/window/window_group_limit.h"
#include "util/config_util.h"
#include "util/test_util.h"
#include "vector/string_view_audit.h"
#include "vectorization/functions/Cast.h"
#include "vectorization/functions/ConcatStringViewFunction.h"
#include "vectorization/registration/Register.h"

using namespace omniruntime;
using namespace omniruntime::vec;
using namespace omniruntime::type;
using namespace omniruntime::op;
using namespace omniruntime::expressions;
using namespace omniruntime::vectorization;
using namespace TestUtil;

namespace {
Vector<StringView>* SvValues(const std::vector<std::string>& values)
{
    auto out = std::make_unique<Vector<StringView>>(values.size());
    for (size_t i = 0; i < values.size(); ++i)
        out->SetValue(i, StringView(values[i]));
    return out.release();
}

void CheckWindowStringView(bool spill)
{
    const std::string longValue(96, 'z');
    DataTypes source(std::vector<DataTypePtr>{StringViewType()});
    DataTypes all(std::vector<DataTypePtr>{StringViewType(), LongType()});
    int32_t output[] = {0}, partition[] = {0}, order[] = {0}, ascending[] = {1}, nullFirst[] = {1};
    int32_t function[] = {OMNI_WINDOW_TYPE_ROW_NUMBER}, frame[] = {OMNI_FRAME_TYPE_RANGE};
    int32_t start[] = {OMNI_FRAME_BOUND_UNBOUNDED_PRECEDING}, end[] = {OMNI_FRAME_BOUND_CURRENT_ROW};
    int32_t channel[] = {-1}, unused[] = {0};
    SparkSpillConfig spillConfig(GenerateSpillPath(), 5L << 20, 1);
    OperatorConfig config;
    if (spill)
        config = OperatorConfig(spillConfig);
    auto* factory = WindowOperatorFactory::CreateWindowOperatorFactory(
        source, output, 1, function, 1, partition, 1, unused, 0, order, ascending, nullFirst, 1, 0, 10000, all, unused,
        0, frame, start, channel, end, channel, config);
    auto* op = CreateTestOperator(factory);
    auto* first = new VectorBatch(3);
    auto* flat = SvValues({"short", longValue, ""});
    flat->SetNull(2);
    first->Append(flat);
    op->AddInput(first);
    auto* second = new VectorBatch(3);
    auto dictionary = std::unique_ptr<Vector<StringView>>(SvValues({"short", longValue}));
    int32_t indices[] = {1, 0, 1};
    second->Append(VectorHelper::CreateDictionary(indices, 3, dictionary.get()));
    dictionary.reset(); // dictionary retains the long payload
    op->AddInput(second);
    for (bool null : {false, true}) {
        auto* batch = new VectorBatch(3);
        auto* constant = new ConstVector<StringView>(StringView(longValue), OMNI_STRING_VIEW, 3);
        if (null)
            constant->SetNull(0);
        batch->Append(constant);
        op->AddInput(batch);
    }
    std::vector<VectorBatch*> outputs;
    for (int attempts = 0; attempts < 100 && op->GetStatus() != OMNI_STATUS_FINISHED; ++attempts) {
        VectorBatch* batch = nullptr;
        op->GetOutput(&batch);
        if (batch)
            outputs.push_back(batch);
    }
    EXPECT_EQ(op->GetStatus(), OMNI_STATUS_FINISHED);
    omniruntime::op::Operator::DeleteOperator(op);
    delete factory; // validate output ownership after the producer and all source batches are gone
    std::map<std::string, std::vector<int64_t>> actual;
    for (auto* batch : outputs) {
        EXPECT_EQ(batch->Get(0)->GetTypeId(), OMNI_STRING_VIEW);
        for (int row = 0; row < batch->GetRowCount(); ++row) {
            const auto key = batch->Get(0)->IsNull(row) ?
                                 "<NULL>" :
                                 VectorHelper::GetFlatValue<OMNI_STRING_VIEW>(batch->Get(0), row).str();
            actual[key].push_back(VectorHelper::GetFlatValue<OMNI_LONG>(batch->Get(1), row));
        }
    }
    EXPECT_EQ(actual.size(), 3);
    for (const auto& [key, count] : std::map<std::string, int>{{"short", 2}, {longValue, 6}, {"<NULL>", 4}}) {
        auto& ranks = actual[key];
        std::sort(ranks.begin(), ranks.end());
        ASSERT_EQ(ranks.size(), count);
        for (int i = 0; i < count; ++i)
            EXPECT_EQ(ranks[i], i + 1);
    }
    VectorHelper::FreeVecBatches(outputs);
}
} // namespace

TEST(StringViewFullTest, WindowSingleColumnLongDictionaryConstAndNull)
{
    CheckWindowStringView(false);
}
TEST(StringViewFullTest, WindowSpillPreservesPartitionsAndPayload)
{
    CheckWindowStringView(true);
}

TEST(StringViewFullTest, WindowGroupLimitRanksStringPeersAcrossEncodings)
{
    for (const std::string function : {"rank", "row_number"}) {
        DataTypes types(std::vector<DataTypePtr>{StringViewType(), StringViewType(), LongType()});
        auto* factory = new WindowGroupLimitOperatorFactory(types, 2, function, {0}, {1}, {1}, {1});
        auto* op = CreateTestOperator(factory);
        for (int batchId = 0; batchId < 2; ++batchId) {
            auto* batch = new VectorBatch(3);
            const std::string group(80, 'p');
            if (batchId == 0)
                batch->Append(new ConstVector<StringView>(StringView(group), OMNI_STRING_VIEW, 3));
            else {
                auto values = std::unique_ptr<Vector<StringView>>(SvValues({group}));
                int32_t positions[] = {0, 0, 0};
                batch->Append(VectorHelper::CreateDictionary(positions, 3, values.get()));
            }
            batch->Append(SvValues({"a", "b", "c"}));
            auto* ids = new Vector<int64_t>(3);
            for (int row = 0; row < 3; ++row)
                ids->SetValue(row, batchId * 3 + row);
            batch->Append(ids);
            op->AddInput(batch);
        }
        VectorBatch* out = nullptr;
        op->GetOutput(&out);
        ASSERT_NE(out, nullptr);
        EXPECT_EQ(out->GetRowCount(), 2);
        omniruntime::op::Operator::DeleteOperator(op);
        delete factory;
        for (int row = 0; row < out->GetRowCount(); ++row) {
            EXPECT_EQ(out->Get(0)->GetTypeId(), OMNI_STRING_VIEW);
            EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_STRING_VIEW>(out->Get(0), row).str(), std::string(80, 'p'));
            EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_STRING_VIEW>(out->Get(1), row).str(), "a");
        }
        VectorHelper::FreeVecBatch(out);
    }
}

TEST(StringViewFullTest, VarcharPromotionOwnsFlatDictionaryAndConstantBytes)
{
    for (int encoding = 0; encoding < 4; ++encoding) {
        BaseVector* input = nullptr;
        const std::string longValue(128, 'x');
        if (encoding >= 2) {
            input = new ConstVector<std::string_view>(longValue, OMNI_VARCHAR, 3);
            if (encoding == 3)
                input->SetNull(0);
        } else {
            auto values = std::make_unique<Vector<LargeStringContainer<std::string_view>>>(3);
            values->SetValue(0, "a");
            values->SetValue(1, longValue);
            values->SetNull(2);
            int32_t positions[] = {1, 0, 2};
            input = encoding == 0 ? values.release() : VectorHelper::CreateStringDictionary(positions, 3, values.get());
        }
        ExecutionContext context(4096, nullptr);
        context.SetResultRowSize(3);
        CastFunction cast(VarcharType(256), StringViewType());
        std::stack<BaseVector*> args;
        args.push(input);
        BaseVector* raw = nullptr;
        cast.Apply(args, StringViewType(), raw, &context);
        std::unique_ptr<BaseVector> result(raw);
        ASSERT_EQ(result->GetTypeId(), OMNI_STRING_VIEW);
        for (int row = 0; row < 3; ++row) {
            const bool null = encoding == 3 || (encoding < 2 && row == 2);
            ASSERT_EQ(result->IsNull(row), null);
            if (!null) {
                const auto expected = encoding >= 2 || (encoding == 0 ? row == 1 : row == 0) ? longValue : "a";
                EXPECT_EQ(static_cast<Vector<StringView>*>(result.get())->GetValue(row).str(), expected);
            }
        }
    }
}

TEST(StringViewFullTest, ConcatDictionaryInlineLongAndNullOutputOwnership)
{
    const std::string longValue(128, 'y');
    auto values = std::unique_ptr<Vector<StringView>>(SvValues({"tiny", longValue, ""}));
    values->SetNull(2);
    int32_t positions[] = {1, 0, 2, 0};
    auto* dict = VectorHelper::CreateDictionary(positions, 4, values.get());
    values.reset();
    auto* suffix = new ConstVector<StringView>(StringView("!"), OMNI_STRING_VIEW, 4);
    std::stack<BaseVector*> args;
    args.push(dict);
    args.push(suffix);
    ExecutionContext context(4096, nullptr);
    context.SetResultRowSize(4);
    BaseVector* raw = nullptr;
    ConcatStringViewFunction().Apply(args, StringViewType(), raw, &context);
    std::unique_ptr<BaseVector> out(raw);
    EXPECT_EQ(static_cast<Vector<StringView>*>(out.get())->GetValue(0).str(), longValue + "!");
    EXPECT_EQ(static_cast<Vector<StringView>*>(out.get())->GetValue(1).str(), "tiny!");
    EXPECT_TRUE(out->IsNull(2));
    EXPECT_EQ(static_cast<Vector<StringView>*>(out.get())->GetValue(3).str(), "tiny!");
}

TEST(StringViewFullTest, CandidateBatchHandlesNullDictionaryConstAndResizing)
{
    RegisterFunctions::RegisterAllFunctions("");
    auto expr = std::make_unique<BinaryExpr>(omniruntime::expressions::Operator::EQ, new FieldExpr(0, StringViewType()),
                                             new FieldExpr(1, StringViewType()), BooleanType());
    VectorizedRowFilter filter(expr.get(), 3); // slot 2 is intentionally unused
    auto values = std::unique_ptr<Vector<StringView>>(SvValues({"short", std::string(128, 'x'), ""}));
    values->SetNull(2);
    int32_t indices[] = {1, 0, 2};
    std::unique_ptr<BaseVector> dict(VectorHelper::CreateDictionary(indices, 3, values.get()));
    const std::string longValue(128, 'x');
    ConstVector<StringView> constant(StringView(longValue), OMNI_STRING_VIEW, 1);
    ExecutionContext context(4096, nullptr);
    for (int size : {2049, 2, 0, 1024}) {
        filter.BeginBatch(size);
        for (int row = 0; row < size; ++row) {
            filter.SetBatchColumnRow(0, row, dict.get(), row % 3);
            filter.SetBatchColumnRow(1, row, &constant, 0);
        }
        const auto mask = filter.EvaluateBatch(&context);
        ASSERT_EQ(mask.size(), size);
        for (int row = 0; row < size; ++row)
            EXPECT_EQ(mask[row] != 0, row % 3 == 0);
    }
    EXPECT_EQ(filter.EvaluationCalls(), 3);
    EXPECT_EQ(filter.EvaluationRows(), 3075);
    EXPECT_EQ(filter.MaxEvaluationRows(), 2049);
}

TEST(StringViewFullTest, AuditRejectsVarcharContainerTaggedType26)
{
    StringViewAudit audit("strict");
    VectorBatch bad(1);
    bad.Append(new Vector<LargeStringContainer<std::string_view>>(1, 128, OMNI_STRING_VIEW));
    EXPECT_THROW(audit.Check("legacy/output", &bad), std::exception);
    audit.ObserveFilter("join/output", 2, 1500, 1024);
    const auto snapshot = audit.Snapshot();
    bool found = false;
    for (const auto& edge : snapshot["edges"]) {
        if (edge["edge"] == "join/output") {
            EXPECT_EQ(edge["join_filter"]["max_batch_rows"], 1024);
            EXPECT_EQ(edge["join_filter"]["candidate_rows"], 1500);
            found = true;
        }
    }
    EXPECT_TRUE(found);
}

TEST(StringViewFullTest, HashJoinCrossSideResidualUsesCandidateBatches)
{
    RegisterFunctions::RegisterAllFunctions("");
    constexpr int rows = 2050;
    for (auto kind : {OMNI_JOIN_TYPE_INNER, OMNI_JOIN_TYPE_LEFT, OMNI_JOIN_TYPE_LEFT_SEMI, OMNI_JOIN_TYPE_LEFT_ANTI,
                      OMNI_JOIN_TYPE_EXISTENCE}) {
        SCOPED_TRACE(static_cast<int>(kind));
        DataTypes types(std::vector<DataTypePtr>{LongType(), StringViewType()});
        std::vector<Expr*> buildKeys{new FieldExpr(0, LongType())};
        std::vector<Expr*> probeKeys{new FieldExpr(0, LongType())};
        auto makeInput = [](bool build) {
            auto* batch = new VectorBatch(rows);
            auto* keys = new Vector<int64_t>(rows);
            auto* values = new Vector<StringView>(rows);
            for (int row = 0; row < rows; ++row) {
                keys->SetValue(row, row);
                const auto text = (build ? (row % 2 == 0 ? "VALUE_" : "OTHER_") : "Value_") + std::to_string(row) +
                                  std::string(40, build ? 'X' : 'x');
                values->SetValue(row, StringView(text));
                if (!build && row % 7 == 0)
                    values->SetNull(row);
            }
            batch->Append(keys);
            batch->Append(values);
            return batch;
        };
        auto* buildFactory = HashBuilderWithExprOperatorFactory::CreateHashBuilderWithExprOperatorFactory(
            kind, types, buildKeys, 1, nullptr);
        auto* build = CreateTestOperator(buildFactory);
        build->AddInput(makeInput(true));
        VectorBatch* unused = nullptr;
        build->GetOutput(&unused);
        const bool buildOutput = kind == OMNI_JOIN_TYPE_INNER || kind == OMNI_JOIN_TYPE_LEFT;
        int32_t probeCols[] = {0, 1}, buildCols[] = {0, 1};
        DataTypes outputTypes(buildOutput ? std::vector<DataTypePtr>{LongType(), StringViewType()} :
                                            std::vector<DataTypePtr>{});
        auto filter =
            std::make_unique<BinaryExpr>(omniruntime::expressions::Operator::EQ,
                                         new FuncExpr("upper", {new FieldExpr(1, StringViewType())}, StringViewType()),
                                         new FieldExpr(3, StringViewType()), BooleanType());
        OverflowConfig overflow;
        auto* probeFactory = LookupJoinWithExprOperatorFactory::CreateLookupJoinWithExprOperatorFactory(
            types, probeCols, 2, probeKeys, 1, buildCols, buildOutput ? 2 : 0, outputTypes,
            reinterpret_cast<int64_t>(buildFactory->GetHashBuilderOperatorFactory()), filter.get(), false, &overflow);
        auto* probe = CreateTestOperator(probeFactory);
        probe->AddInput(makeInput(false));
        std::set<int64_t> actual;
        int outputRows = 0, matched = 0;
        for (int attempts = 0; attempts < rows && probe->GetStatus() != OMNI_STATUS_FINISHED; ++attempts) {
            VectorBatch* batch = nullptr;
            probe->GetOutput(&batch);
            if (!batch)
                continue;
            EXPECT_EQ(batch->Get(1)->GetTypeId(), OMNI_STRING_VIEW);
            for (int row = 0; row < batch->GetRowCount(); ++row) {
                const auto key = VectorHelper::GetFlatValue<OMNI_LONG>(batch->Get(0), row);
                const bool pass = key % 2 == 0 && key % 7 != 0;
                EXPECT_TRUE(actual.insert(key).second);
                if (kind == OMNI_JOIN_TYPE_INNER || kind == OMNI_JOIN_TYPE_LEFT_SEMI)
                    EXPECT_TRUE(pass);
                if (kind == OMNI_JOIN_TYPE_LEFT_ANTI)
                    EXPECT_FALSE(pass);
                if (kind == OMNI_JOIN_TYPE_LEFT)
                    EXPECT_EQ(batch->Get(2)->IsNull(row), !pass);
                if (kind == OMNI_JOIN_TYPE_EXISTENCE) {
                    EXPECT_EQ(batch->Get(2)->GetSize(), batch->GetRowCount());
                    EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_BOOLEAN>(batch->Get(2), row), pass);
                }
                matched += pass;
            }
            outputRows += batch->GetRowCount();
            VectorHelper::FreeVecBatch(batch);
        }
        EXPECT_EQ(probe->GetStatus(), OMNI_STATUS_FINISHED);
        int expectedPass = 0;
        for (int row = 0; row < rows; ++row)
            expectedPass += row % 2 == 0 && row % 7 != 0;
        const int expected =
            kind == OMNI_JOIN_TYPE_LEFT_ANTI ?
                rows - expectedPass :
                (kind == OMNI_JOIN_TYPE_INNER || kind == OMNI_JOIN_TYPE_LEFT_SEMI ? expectedPass : rows);
        EXPECT_EQ(outputRows, expected);
        EXPECT_EQ(matched, kind == OMNI_JOIN_TYPE_LEFT_ANTI ? 0 : expectedPass);
        auto stats = probe->StringViewFilterStats();
        EXPECT_GT(stats[0], 1);
        EXPECT_EQ(stats[1], rows);
        EXPECT_GT(stats[2], 1);
        EXPECT_LE(stats[2], 1024);
        omniruntime::op::Operator::DeleteOperator(probe);
        omniruntime::op::Operator::DeleteOperator(build);
        delete probeFactory;
        delete buildFactory;
        Expr::DeleteExprs(probeKeys);
        Expr::DeleteExprs(buildKeys);
    }
}

TEST(StringViewFullTest, ExistenceOutputColumnMatchesEachCapacitySlice)
{
    std::vector<int32_t> noCols;
    DataTypes noTypes(std::vector<DataTypePtr>{});
    LookupJoinOutputBuilder builder(noCols, nullptr, noCols, noTypes, 1024 * 1024);
    for (int row = 0; row < 2050; ++row) {
        if (row % 2 == 0)
            builder.AppendExistenceRow<true>(row);
        else
            builder.AppendExistenceRow<false>(row);
    }
    int position = 0, batches = 0;
    while (!builder.IsEmpty()) {
        VectorBatch* batch = nullptr;
        builder.BuildOutput(nullptr, OMNI_JOIN_TYPE_EXISTENCE, false, &batch, OMNI_BUILD_RIGHT);
        ASSERT_NE(batch, nullptr);
        EXPECT_EQ(batch->Get(0)->GetSize(), batch->GetRowCount());
        for (int row = 0; row < batch->GetRowCount(); ++row, ++position) {
            EXPECT_EQ(VectorHelper::GetFlatValue<OMNI_BOOLEAN>(batch->Get(0), row), position % 2 == 0);
        }
        ++batches;
        VectorHelper::FreeVecBatch(batch);
    }
    EXPECT_EQ(position, 2050);
    EXPECT_GT(batches, 1);
}

TEST(StringViewFullTest, NestedLoopStringViewForcesNativeBatchWithPreferenceDisabled)
{
    RegisterFunctions::RegisterAllFunctions("");
    DataTypes types(std::vector<DataTypePtr>{StringViewType()});
    int32_t output[] = {0};
    auto* buildFactory = new NestedLoopJoinBuildOperatorFactory(types, output, 1);
    auto* build = CreateTestOperator(buildFactory);
    auto* buildBatch = new VectorBatch(4);
    auto* buildValues = SvValues({"ALPHA", std::string(64, 'X'), "other", ""});
    buildValues->SetNull(3);
    buildBatch->Append(buildValues);
    build->AddInput(buildBatch);
    VectorBatch* unused = nullptr;
    build->GetOutput(&unused);
    auto filter =
        std::make_unique<BinaryExpr>(omniruntime::expressions::Operator::EQ,
                                     new FuncExpr("upper", {new FieldExpr(0, StringViewType())}, StringViewType()),
                                     new FieldExpr(1, StringViewType()), BooleanType());
    config::QueryConfig queryConfig(
        std::unordered_map<std::string, std::string>{{config::QueryConfig::KPreferVectorizationExpression, "false"}});
    auto kind = OMNI_JOIN_TYPE_INNER;
    auto* factory = NestLoopJoinLookupOperatorFactory::CreateNestLoopJoinLookupOperatorFactory(
        kind, types, output, 1, filter.get(), reinterpret_cast<int64_t>(buildFactory), nullptr, queryConfig);
    auto* probe = CreateTestOperator(factory);
    auto* probeBatch = new VectorBatch(3);
    auto* probeValues = SvValues({"alpha", std::string(64, 'x'), ""});
    probeValues->SetNull(2);
    probeBatch->Append(probeValues);
    probe->AddInput(probeBatch);
    int count = 0;
    for (int attempts = 0; attempts < 20 && probe->GetStatus() != OMNI_STATUS_FINISHED; ++attempts) {
        VectorBatch* batch = nullptr;
        probe->GetOutput(&batch);
        if (!batch)
            continue;
        for (int col = 0; col < 2; ++col)
            EXPECT_EQ(batch->Get(col)->GetTypeId(), OMNI_STRING_VIEW);
        count += batch->GetRowCount();
        VectorHelper::FreeVecBatch(batch);
    }
    EXPECT_EQ(count, 2);
    EXPECT_EQ(probe->GetStatus(), OMNI_STATUS_FINISHED);
    const auto stats = probe->StringViewFilterStats();
    EXPECT_EQ(stats[0], 3);
    EXPECT_EQ(stats[1], 12);
    EXPECT_EQ(stats[2], 4);
    omniruntime::op::Operator::DeleteOperator(probe);
    omniruntime::op::Operator::DeleteOperator(build);
    delete factory;
    delete buildFactory;
}
