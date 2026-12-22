/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: per-candidate vectorized (ExprEval-based) residual-filter evaluator
 */
#include "join_filter_vectorized.h"
#include <algorithm>
#include "codegen/expr_evaluator.h"
#include "vector/vector_helper.h"

namespace omniruntime {
namespace op {
using namespace omniruntime::vec;
using namespace omniruntime::expressions;
using namespace omniruntime::vectorization;

VectorizedRowFilter::VectorizedRowFilter(const Expr* filterExpr, int32_t totalColSlots)
    : filterExpr_(filterExpr),
      scratchBatch_(1),
      ownsSlot_(totalColSlots, false)
{
    scratchBatch_.ResizeVectorCount(totalColSlots);
    // Placeholder for slots the filter expression never references: ExprEval::Reset() walks
    // every slot in [0, GetVectorCount()) unconditionally to read each vector's type id, so no
    // slot may be left null. The actual type/value is never read for an unreferenced slot.
    placeholder_ = new Vector<int32_t>(1);
    for (int32_t i = 0; i < totalColSlots; ++i) {
        scratchBatch_.SetVector(i, placeholder_);
    }
}

VectorizedRowFilter::~VectorizedRowFilter()
{
    int32_t slotCount = scratchBatch_.GetVectorCount();
    for (int32_t i = 0; i < slotCount; ++i) {
        if (ownsSlot_[i]) {
            delete scratchBatch_.Get(i);
        }
    }
    // scratchBatch_'s own destructor (~VectorBatch -> FreeAllVectors) would otherwise try to
    // delete every slot it holds, including the shared placeholder_ and any slot already freed
    // above -- clear it first so that pass becomes a no-op and cleanup here is unambiguous.
    scratchBatch_.ClearVectors();
    delete placeholder_;
}

void VectorizedRowFilter::SetColumnRow(int32_t colSlot, BaseVector* source, int32_t rowIdx)
{
    // Slice before freeing the old slot: SliceVector/Slice can throw (unsupported type,
    // out-of-range), and if it does the old slot must stay intact -- otherwise ownsSlot_ would
    // still say "owned" for a pointer already deleted, and the destructor double-frees it.
    auto* sliced = VectorHelper::SliceVector(source, rowIdx, 1);
    if (ownsSlot_[colSlot]) {
        delete scratchBatch_.Get(colSlot);
    }
    scratchBatch_.SetVector(colSlot, sliced);
    ownsSlot_[colSlot] = true;
}

void VectorizedRowFilter::BeginBatch(int32_t rows)
{
    auto batch = std::make_unique<VectorBatch>(rows);
    for (int32_t slot = 0; slot < scratchBatch_.GetVectorCount(); ++slot) {
        // Each unused slot owns a cheap constant placeholder. ExprEval::Reset reads all slot types.
        batch->Append(new ConstVector<int32_t>(0, type::OMNI_INT, rows));
    }
    candidateSlots_.assign(scratchBatch_.GetVectorCount(), false);
    candidateBatch_ = std::move(batch);
}

void VectorizedRowFilter::SetBatchColumnRow(int32_t slot, int32_t targetRow, BaseVector* source, int32_t sourceRow)
{
    if (!candidateSlots_.at(slot)) {
        auto column = std::unique_ptr<BaseVector>(
            VectorHelper::CreateFlatVector(source->GetTypeId(), candidateBatch_->GetRowCount()));
        VectorHelper::SetVectorDataType(column.get(), VectorHelper::GetDataType(source).get());
        delete candidateBatch_->Get(slot);
        candidateBatch_->SetVector(slot, column.release());
        candidateSlots_[slot] = true;
    }
    auto* target = candidateBatch_->Get(slot);
    const int32_t index = source->GetEncoding() == OMNI_ENCODING_CONST ? 0 : sourceRow;
    if (source->IsNull(index)) {
        VectorHelper::SetNull(target, targetRow);
    } else {
        VectorHelper::CopyValue(source, index, target, targetRow);
    }
}

std::vector<uint8_t> VectorizedRowFilter::EvaluateBatch(ExecutionContext* context)
{
    auto* batch = candidateBatch_ ? candidateBatch_.get() : &scratchBatch_;
    const auto rows = batch->GetRowCount();
    std::vector<uint8_t> mask(rows, 0);
    if (rows == 0)
        return mask;
    context->hasFilter = false;
    context->SetResultRowSize(rows);
    exprEval_.Reset(batch, context);
    exprEval_.VisitExpr(*filterExpr_);
    std::unique_ptr<BaseVector> result(exprEval_.GetResult());
    codegen::ComputeBooleanSelectMask(result.get(), rows, reinterpret_cast<bool*>(mask.data()));
    ++evaluationCalls_;
    evaluationRows_ += rows;
    maxEvaluationRows_ = std::max(maxEvaluationRows_, rows);
    return mask;
}

bool VectorizedRowFilter::Evaluate(ExecutionContext* context)
{
    candidateBatch_.reset();
    return EvaluateBatch(context).at(0) != 0;
}

namespace {
// Whitelist of nodes that may be evaluated on rows that never become join candidates: all are
// deterministic and never throw on well-typed input. Anything else keeps per-candidate evaluation.
bool IsSideLocalSafe(const Expr* expr, int32_t probeColCount, bool& usesProbe, bool& usesBuild)
{
    if (expr == nullptr) {
        return false;
    }
    switch (expr->GetType()) {
        case ExprType::LITERAL_E:
            return true;
        case ExprType::FIELD_E: {
            auto* field = static_cast<const FieldExpr*>(expr);
            if (field->input != nullptr) {
                return false;
            }
            (field->colVal < probeColCount ? usesProbe : usesBuild) = true;
            return true;
        }
        case ExprType::BINARY_E: {
            auto* binary = static_cast<const BinaryExpr*>(expr);
            if (!IsComparisonOperator(binary->op) && binary->op != expressions::Operator::AND &&
                binary->op != expressions::Operator::OR) {
                return false;
            }
            return IsSideLocalSafe(binary->left, probeColCount, usesProbe, usesBuild) &&
                   IsSideLocalSafe(binary->right, probeColCount, usesProbe, usesBuild);
        }
        case ExprType::UNARY_E: {
            auto* unary = static_cast<const UnaryExpr*>(expr);
            return unary->op == expressions::Operator::NOT &&
                   IsSideLocalSafe(unary->exp, probeColCount, usesProbe, usesBuild);
        }
        case ExprType::IN_E: {
            auto* in = static_cast<const InExpr*>(expr);
            for (auto* arg : in->arguments) {
                if (!IsSideLocalSafe(arg, probeColCount, usesProbe, usesBuild)) {
                    return false;
                }
            }
            return !in->arguments.empty();
        }
        case ExprType::IS_NULL_E:
            return IsSideLocalSafe(static_cast<const IsNullExpr*>(expr)->value, probeColCount, usesProbe, usesBuild);
        case ExprType::FUNC_E: {
            auto* func = static_cast<const FuncExpr*>(expr);
            if (func->funcName != "substr") {
                return false;
            }
            for (auto* arg : func->arguments) {
                if (!IsSideLocalSafe(arg, probeColCount, usesProbe, usesBuild)) {
                    return false;
                }
            }
            return true;
        }
        default:
            return false;
    }
}

bool IsAndOr(const Expr* expr)
{
    if (expr->GetType() != ExprType::BINARY_E) {
        return false;
    }
    auto op = static_cast<const BinaryExpr*>(expr)->op;
    return op == expressions::Operator::AND || op == expressions::Operator::OR;
}

} // namespace

SideLocalJoinFilter::SideLocalJoinFilter(int32_t probeColCount, int32_t totalColSlots)
    : probeColCount_(probeColCount),
      totalColSlots_(totalColSlots),
      placeholder_(new Vector<int32_t>(1))
{
}

std::unique_ptr<SideLocalJoinFilter> SideLocalJoinFilter::TryCreate(const Expr* filterExpr, int32_t probeColCount,
                                                                    int32_t totalColSlots)
{
    // Do not require filterExpr->supportVectorized(): a FuncExpr's vectorFunction may only be
    // resolved lazily by ExprEval::Visit. The whitelist below only admits nodes ExprEval handles.
    if (filterExpr == nullptr) {
        return nullptr;
    }
    std::unique_ptr<SideLocalJoinFilter> filter(new SideLocalJoinFilter(probeColCount, totalColSlots));
    bool ok = true;
    filter->Decompose(filterExpr, ok);
    if (!ok || filter->leaves_.empty()) {
        return nullptr;
    }
    filter->nodeValues_.resize(filter->nodes_.size());
    return filter;
}

SideLocalJoinFilter::~SideLocalJoinFilter()
{
    delete placeholder_;
}

int32_t SideLocalJoinFilter::Decompose(const Expr* expr, bool& ok)
{
    if (!ok) {
        return -1;
    }
    bool usesProbe = false;
    bool usesBuild = false;
    bool safe = IsSideLocalSafe(expr, probeColCount_, usesProbe, usesBuild);
    if (safe && !(usesProbe && usesBuild)) {
        // Maximal single-side subtree: one leaf. A constant-only subtree is attached to the probe side.
        Leaf leaf{expr, usesBuild ? Side::BUILD : Side::PROBE, 0};
        auto& sideExprs = leaf.side == Side::BUILD ? buildLeafExprs_ : probeLeafExprs_;
        leaf.sideLeafIdx = static_cast<int32_t>(sideExprs.size());
        sideExprs.push_back(expr);
        leaves_.push_back(leaf);
        nodes_.push_back(Node{NodeKind::LEAF, static_cast<int32_t>(leaves_.size() - 1), -1});
        return static_cast<int32_t>(nodes_.size() - 1);
    }
    if (!IsAndOr(expr)) {
        ok = false;
        return -1;
    }
    auto* binary = static_cast<const BinaryExpr*>(expr);
    int32_t left = Decompose(binary->left, ok);
    int32_t right = Decompose(binary->right, ok);
    if (!ok) {
        return -1;
    }
    nodes_.push_back(Node{binary->op == expressions::Operator::AND ? NodeKind::AND : NodeKind::OR, left, right});
    return static_cast<int32_t>(nodes_.size() - 1);
}

void SideLocalJoinFilter::EvaluateLeaves(const std::vector<const Expr*>& exprs, const std::vector<int32_t>& slots,
                                         BaseVector* const* columns, int32_t rowCount, ExecutionContext* context,
                                         std::vector<uint8_t>& out)
{
    out.assign(exprs.size() * static_cast<size_t>(rowCount), 0);
    if (exprs.empty() || rowCount == 0) {
        return;
    }
    VectorBatch batch(rowCount);
    // The batch never owns the columns or the shared placeholder: detach them on every exit path,
    // including an exception thrown by ExprEval, before ~VectorBatch would free them.
    struct DetachGuard {
        VectorBatch& batch;
        ~DetachGuard()
        {
            batch.ClearVectors();
        }
    } detachGuard{batch};
    batch.ResizeVectorCount(totalColSlots_);
    for (int32_t i = 0; i < totalColSlots_; ++i) {
        batch.SetVector(i, placeholder_);
    }
    for (size_t j = 0; j < slots.size(); ++j) {
        batch.SetVector(slots[j], columns[j]);
    }
    for (size_t leaf = 0; leaf < exprs.size(); ++leaf) {
        context->hasFilter = false;
        context->SetResultRowSize(rowCount);
        exprEval_.Reset(&batch, context);
        exprEval_.VisitExpr(*exprs[leaf]);
        auto* result = exprEval_.GetResult();
        auto* dst = out.data() + leaf * static_cast<size_t>(rowCount);
        // Same null handling as ComputeBooleanSelectMask: a null leaf is false (see class comment).
        codegen::ComputeBooleanSelectMask(result, rowCount, reinterpret_cast<bool*>(dst));
        bool isInput = std::find(columns, columns + slots.size(), result) != columns + slots.size();
        if (!isInput) {
            delete result;
        }
    }
}

void SideLocalJoinFilter::BindProbeColumns(const std::vector<int32_t>& probeSlots, BaseVector** probeColumns)
{
    probeSlots_ = probeSlots;
    probeColumns_ = probeColumns;
    probeDirty_ = true;
}

void SideLocalJoinFilter::SetProbeRow(int32_t probePosition, ExecutionContext* context)
{
    if (probeDirty_) {
        probeRowCount_ = 0;
        if (!probeSlots_.empty()) {
            probeRowCount_ = probeColumns_[0]->GetSize();
        } else if (!probeLeafExprs_.empty()) {
            // Constant-only probe leaves: one row is enough, every probe position reads row 0.
            probeRowCount_ = 1;
        }
        EvaluateLeaves(probeLeafExprs_, probeSlots_, probeColumns_, probeRowCount_, context, probeValues_);
        probeDirty_ = false;
    }
    probePosition_ = probeSlots_.empty() ? 0 : probePosition;
}

bool SideLocalJoinFilter::Evaluate(uint32_t partition, uint32_t buildBatchIdx, uint32_t buildRowIdx,
                                   const std::vector<int32_t>& buildSlots,
                                   const std::vector<BaseVector**>& buildColumns, ExecutionContext* context)
{
    const uint8_t* buildValues = nullptr;
    int32_t buildRowCount = 0;
    if (!buildLeafExprs_.empty()) {
        if (buildCache_.size() <= partition) {
            buildCache_.resize(partition + 1);
        }
        auto& partitionCache = buildCache_[partition];
        if (partitionCache.size() <= buildBatchIdx) {
            partitionCache.resize(buildBatchIdx + 1);
        }
        auto& cache = partitionCache[buildBatchIdx];
        const BaseVector* key = buildColumns[0][buildBatchIdx];
        if (cache.key != key) {
            buildBatchColumns_.resize(buildColumns.size());
            for (size_t j = 0; j < buildColumns.size(); ++j) {
                buildBatchColumns_[j] = buildColumns[j][buildBatchIdx];
            }
            cache.rowCount = buildBatchColumns_[0]->GetSize();
            EvaluateLeaves(buildLeafExprs_, buildSlots, buildBatchColumns_.data(), cache.rowCount, context,
                           cache.values);
            cache.key = key;
        }
        buildValues = cache.values.data();
        buildRowCount = cache.rowCount;
    }

    for (size_t i = 0; i < nodes_.size(); ++i) {
        const auto& node = nodes_[i];
        switch (node.kind) {
            case NodeKind::LEAF: {
                const auto& leaf = leaves_[node.left];
                nodeValues_[i] =
                    leaf.side == Side::PROBE ?
                        probeValues_[static_cast<size_t>(leaf.sideLeafIdx) * probeRowCount_ + probePosition_] :
                        buildValues[static_cast<size_t>(leaf.sideLeafIdx) * buildRowCount + buildRowIdx];
                break;
            }
            case NodeKind::AND:
                nodeValues_[i] = nodeValues_[node.left] & nodeValues_[node.right];
                break;
            case NodeKind::OR:
                nodeValues_[i] = nodeValues_[node.left] | nodeValues_[node.right];
                break;
        }
    }
    return nodeValues_.back() != 0;
}
} // namespace op
} // namespace omniruntime
