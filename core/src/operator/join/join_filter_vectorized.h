/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: native batch (ExprEval-based) residual-filter evaluator, used as a
 * drop-in replacement for SimpleFilter::Evaluate() when the filter expression references
 * OMNI_STRING_VIEW (SimpleFilterCodeGen's row-codegen is not StringView-safe; see
 * SimpleFilter::UsesVectorizedStringViewFilter()). Kept independent of lookup_join.h/.cpp so it
 * can be reused by other SimpleFilter consumers (e.g. sort_merge_join_v3.cpp) without depending
 * on any LookupJoinOperator internals.
 */
#ifndef OMNI_RUNTIME_JOIN_FILTER_VECTORIZED_H
#define OMNI_RUNTIME_JOIN_FILTER_VECTORIZED_H

#include <memory>
#include <vector>
#include "expression/expressions.h"
#include "operator/execution_context.h"
#include "vector/vector_batch.h"
#include "vectorization/ExprEval.h"

namespace omniruntime {
namespace op {
/* *
 * Evaluates gathered candidate batches through BeginBatch/SetBatchColumnRow/EvaluateBatch.
 * A legacy single-row API remains for other consumers. Columns are assembled from possibly
 * scattered source vectors/row indices -- e.g. one probe row's columns plus one build candidate
 * row's columns from a join hash-chain walk. Column addressing mirrors SimpleFilter::Evaluate's
 * existing scheme: colSlot indices must match the FieldExpr::colVal values already used by
 * SimpleFilter's values[]/nulls[]/lengths[] scratch arrays for the same filter expression.
 *
 * Not StringView-broken by design: evaluation always goes through the vectorized ExprEval
 * interpreter, never LLVM codegen -- consistent with the project's established rule that
 * StringView never goes through JIT codegen.
 */
class VectorizedRowFilter {
public:
    VectorizedRowFilter(const expressions::Expr* filterExpr, int32_t totalColSlots);

    ~VectorizedRowFilter();

    /* *
     * Installs a zero-copy 1-row view of source[rowIdx] into the given column slot, replacing
     * (and freeing) whatever this slot held from a previous candidate row.
     */
    void SetColumnRow(int32_t colSlot, vec::BaseVector* source, int32_t rowIdx);

    /* *
     * Evaluates the filter expression against the row currently assembled via SetColumnRow
     * calls. A null filter result is treated as false, matching SimpleFilter::Evaluate.
     */
    bool Evaluate(ExecutionContext* context);

    // Assemble only real join candidates. Each slot owns a flat vector in its original physical
    // type, including StringView; no VARCHAR intermediate and no borrowed payload survives CopyValue.
    void BeginBatch(int32_t rows);
    void SetBatchColumnRow(int32_t slot, int32_t targetRow, vec::BaseVector* source, int32_t sourceRow);
    std::vector<uint8_t> EvaluateBatch(ExecutionContext* context);
    uint64_t EvaluationCalls() const
    {
        return evaluationCalls_;
    }
    uint64_t EvaluationRows() const
    {
        return evaluationRows_;
    }
    int32_t MaxEvaluationRows() const
    {
        return maxEvaluationRows_;
    }

private:
    const expressions::Expr* filterExpr_;
    vec::VectorBatch scratchBatch_;
    vec::BaseVector* placeholder_;
    std::vector<bool> ownsSlot_;
    vectorization::ExprEval exprEval_;
    std::unique_ptr<vec::VectorBatch> candidateBatch_;
    std::vector<bool> candidateSlots_;
    uint64_t evaluationCalls_{0};
    uint64_t evaluationRows_{0};
    int32_t maxEvaluationRows_{0};
};

/* *
 * Side-local evaluator for join residual filters whose AND/OR skeleton only has leaves that each
 * reference a single join side (e.g. TPC-DS q15: `substr(ca_zip) IN (...) OR ca_state IN (...)
 * OR cs_sales_price > 500`). Every side-local leaf is evaluated once per probe batch / once per
 * build batch through the vectorized ExprEval interpreter (never codegen, StringView stays
 * physical), and each join candidate only combines the cached leaf results.
 *
 * The skeleton only contains AND/OR (NOT is allowed inside a leaf, never above one). For such a
 * monotone formula, Kleene evaluation (vectorization AndFunction/OrFunction) followed by "null
 * final result is false" (SimpleFilter::Evaluate / ComputeBooleanSelectMask) is TRUE exactly when
 * the two-valued evaluation with every null leaf taken as false is TRUE, so each leaf is cached as
 * a plain boolean.
 *
 * Leaves are restricted to deterministic, non-throwing expressions (see IsSideLocalSafe): unlike
 * per-candidate evaluation they also run on probe/build rows that never become candidates.
 */
class SideLocalJoinFilter {
public:
    /* *
     * Returns nullptr when the expression cannot be decomposed (a leaf mixes both sides or uses a
     * node outside the safe whitelist); the caller then keeps per-candidate evaluation.
     * Column slots [0, probeColCount) belong to the probe side, [probeColCount, totalColSlots) to
     * the build side, matching FieldExpr::colVal in the join filter expression.
     */
    static std::unique_ptr<SideLocalJoinFilter> TryCreate(const expressions::Expr* filterExpr, int32_t probeColCount,
                                                          int32_t totalColSlots);

    ~SideLocalJoinFilter();

    /* * A new probe batch is bound: probe leaf results are recomputed lazily on the next SetProbeRow. */
    void BindProbeColumns(const std::vector<int32_t>& probeSlots, vec::BaseVector** probeColumns);

    void SetProbeRow(int32_t probePosition, ExecutionContext* context);

    /* *
     * Evaluates the filter for the current probe row and build row
     * buildColumns[j][buildBatchIdx][buildRowIdx]. Build leaf results are cached per
     * (partition, buildBatchIdx) and revalidated against the first build vector pointer.
     */
    bool Evaluate(uint32_t partition, uint32_t buildBatchIdx, uint32_t buildRowIdx,
                  const std::vector<int32_t>& buildSlots, const std::vector<vec::BaseVector**>& buildColumns,
                  ExecutionContext* context);

    int32_t GetLeafCount() const
    {
        return static_cast<int32_t>(leaves_.size());
    }

private:
    enum class Side : int8_t {
        PROBE,
        BUILD
    };
    enum class NodeKind : int8_t {
        AND,
        OR,
        LEAF
    };
    struct Node {
        NodeKind kind;
        int32_t left;  // node index (AND/OR) or leaf index (LEAF)
        int32_t right; // node index, unused for LEAF
    };
    struct Leaf {
        const expressions::Expr* expr;
        Side side;
        int32_t sideLeafIdx; // index within the probe or build leaf list
    };
    struct BuildBatchCache {
        const vec::BaseVector* key = nullptr;
        int32_t rowCount = 0;
        std::vector<uint8_t> values; // buildLeafCount x rowCount, row-major by leaf; 1 = leaf TRUE
    };

    SideLocalJoinFilter(int32_t probeColCount, int32_t totalColSlots);

    int32_t Decompose(const expressions::Expr* expr, bool& ok);

    void EvaluateLeaves(const std::vector<const expressions::Expr*>& exprs, const std::vector<int32_t>& slots,
                        vec::BaseVector* const* columns, int32_t rowCount, ExecutionContext* context,
                        std::vector<uint8_t>& out);

    int32_t probeColCount_;
    int32_t totalColSlots_;
    std::vector<Node> nodes_; // post-order: children precede parents, root is last
    std::vector<Leaf> leaves_;
    std::vector<const expressions::Expr*> probeLeafExprs_;
    std::vector<const expressions::Expr*> buildLeafExprs_;
    vec::BaseVector* placeholder_;
    vectorization::ExprEval exprEval_;

    std::vector<int32_t> probeSlots_;
    vec::BaseVector** probeColumns_ = nullptr;
    bool probeDirty_ = true;
    int32_t probeRowCount_ = 0;
    int32_t probePosition_ = 0;
    std::vector<uint8_t> probeValues_; // probeLeafCount x probeRowCount_

    std::vector<std::vector<BuildBatchCache>> buildCache_; // [partition][buildBatchIdx]
    std::vector<vec::BaseVector*> buildBatchColumns_;
    std::vector<uint8_t> nodeValues_;
};
} // namespace op
} // namespace omniruntime

#endif // OMNI_RUNTIME_JOIN_FILTER_VECTORIZED_H
