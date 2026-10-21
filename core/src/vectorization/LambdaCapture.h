/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. */
#pragma once

#include "operator/execution_context.h"
#include "expression/expressions.h"
#include "vector/array_vector.h"
#include "vector/row_vector.h"
#include "util/debug.h"
#include <algorithm>
#include <cstdlib>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace omniruntime::vectorization {

struct LambdaCapturePath {
    int32_t root = -1;
    // Distinct non-empty subfield paths referenced from this root (including references
    // inside nested lambda bodies). An empty list means the root must be captured as a
    // full column: a bare reference exists, or pruning fell back to the whole column.
    std::vector<std::vector<int32_t>> paths;
};

inline bool GetLambdaFieldPath(const expressions::FieldExpr *field, int32_t &rootIndex,
    std::vector<int32_t> &children)
{
    if (field == nullptr) return false;
    const auto *root = field;
    while (root->input != nullptr) {
        auto *parent = dynamic_cast<const expressions::FieldExpr *>(root->input);
        if (parent == nullptr) return false;
        children.push_back(root->ordinal >= 0 ? root->ordinal : root->colVal);
        root = parent;
    }
    std::reverse(children.begin(), children.end());
    rootIndex = root->colVal;
    return rootIndex >= 0;
}

inline void CollectLambdaCapturePaths(const expressions::Expr *expr,
    std::unordered_map<int32_t, std::vector<std::vector<int32_t>>> &paths)
{
    if (expr == nullptr) return;
    using namespace expressions;
    switch (expr->GetType()) {
        case ExprType::FIELD_E: {
            auto *field = dynamic_cast<const FieldExpr *>(expr);
            if (field == nullptr) return;
            int32_t rootIndex = -1;
            std::vector<int32_t> children;
            if (GetLambdaFieldPath(field, rootIndex, children)) {
                paths[rootIndex].push_back(std::move(children));
            }
            return;
        }
        case ExprType::UNARY_E:
            CollectLambdaCapturePaths(static_cast<const UnaryExpr *>(expr)->exp, paths); return;
        case ExprType::BINARY_E: {
            auto *binary = static_cast<const BinaryExpr *>(expr);
            CollectLambdaCapturePaths(binary->left, paths);
            CollectLambdaCapturePaths(binary->right, paths); return;
        }
        case ExprType::IN_E:
            for (auto *child : static_cast<const InExpr *>(expr)->arguments)
                CollectLambdaCapturePaths(child, paths);
            return;
        case ExprType::BETWEEN_E: {
            auto *between = static_cast<const BetweenExpr *>(expr);
            CollectLambdaCapturePaths(between->value, paths);
            CollectLambdaCapturePaths(between->lowerBound, paths);
            CollectLambdaCapturePaths(between->upperBound, paths); return;
        }
        case ExprType::IF_E:
            for (auto *child : static_cast<const IfExpr *>(expr)->arguments)
                CollectLambdaCapturePaths(child, paths);
            return;
        case ExprType::SWITCH_E: {
            auto *sw = static_cast<const SwitchExpr *>(expr);
            for (const auto &clause : sw->whenClause) {
                CollectLambdaCapturePaths(clause.first, paths);
                CollectLambdaCapturePaths(clause.second, paths);
            }
            CollectLambdaCapturePaths(sw->falseExpr, paths); return;
        }
        case ExprType::COALESCE_E: {
            auto *coalesce = static_cast<const CoalesceExpr *>(expr);
            CollectLambdaCapturePaths(coalesce->value1, paths);
            CollectLambdaCapturePaths(coalesce->value2, paths); return;
        }
        case ExprType::IS_NULL_E:
            CollectLambdaCapturePaths(static_cast<const IsNullExpr *>(expr)->value, paths); return;
        case ExprType::FUNC_E:
            for (auto *child : static_cast<const FuncExpr *>(expr)->arguments)
                CollectLambdaCapturePaths(child, paths);
            return;
        case ExprType::LAMBDA_E:
            CollectLambdaCapturePaths(static_cast<const LambdaExpr *>(expr)->body_, paths); return;
        default: return;
    }
}

inline std::vector<LambdaCapturePath> BuildLambdaCapturePlan(const expressions::Expr *body, int32_t inputCount)
{
    std::unordered_map<int32_t, std::vector<std::vector<int32_t>>> paths;
    CollectLambdaCapturePaths(body, paths);
    std::vector<LambdaCapturePath> plan(inputCount);
    for (int32_t index = 0; index < inputCount; ++index) {
        plan[index].root = index;
        auto it = paths.find(index);
        if (it == paths.end() || it->second.empty()) {
            plan[index].root = -1;
            continue;
        }
        bool hasBareReference = false;
        for (const auto &path : it->second) {
            if (path.empty()) {
                hasBareReference = true;
                break;
            }
        }
        if (hasBareReference) {
            // A bare reference consumes the whole column value, so the full column must be
            // captured and subfield pruning is disabled for this root.
            continue;
        }
        // Deduplicate preserving first-occurrence order: several references through the same
        // subfield path share one capture, while distinct paths each get their own.
        for (const auto &path : it->second) {
            if (std::find(plan[index].paths.begin(), plan[index].paths.end(), path) ==
                plan[index].paths.end()) {
                plan[index].paths.push_back(path);
            }
        }
    }
    return plan;
}

inline vec::BaseVector *ResolveLambdaCapturePath(vec::BaseVector *root,
    const std::vector<int32_t> &children, std::vector<vec::RowVector *> &nullableParents)
{
    auto *current = root;
    for (auto childIndex : children) {
        auto *row = dynamic_cast<vec::RowVector *>(current);
        if (row == nullptr || childIndex < 0 || childIndex >= row->ChildSize()) return nullptr;
        if (row->HasNull()) nullableParents.push_back(row);
        current = row->ChildAt(childIndex).get();
        if (current == nullptr) return nullptr;
    }
    return current;
}

template <typename T>
inline vec::BaseVector *ExpandFlatCapture(vec::BaseVector *source, const std::vector<int32_t> &positions)
{
    auto *src = reinterpret_cast<vec::Vector<T> *>(source);
    auto *result = new vec::Vector<T>(static_cast<int32_t>(positions.size()));
    auto *values = result->GetValuesBuffer();
    size_t output = 0;
    while (output < positions.size()) {
        const int32_t sourceRow = positions[output];
        size_t end = output + 1;
        while (end < positions.size() && positions[end] == sourceRow) ++end;
        if (sourceRow < 0 || src->IsNull(sourceRow)) {
            for (size_t i = output; i < end; ++i) result->SetNull(static_cast<int32_t>(i));
        } else {
            std::fill_n(values + output, end - output, src->GetValue(sourceRow));
        }
        output = end;
    }
    return result;
}

template <typename T>
inline vec::BaseVector *ExpandConstCapture(vec::BaseVector *source, int32_t elementCount)
{
    auto *src = reinterpret_cast<vec::ConstVector<T> *>(source);
    auto *result = new vec::ConstVector<T>(src->GetConstValue(), source->GetTypeId(), elementCount);
    if (src->HasNull() && src->IsNull(0)) result->SetNulls(0, true, elementCount);
    return result;
}

inline vec::BaseVector *ExpandCapture(vec::BaseVector *source, const std::vector<int32_t> &positions)
{
    if (source == nullptr || positions.empty()) return nullptr;
    const auto type = source->GetTypeId();
    if (source->GetEncoding() == vec::OMNI_ENCODING_CONST) {
        switch (type) {
            case type::OMNI_BOOLEAN: return ExpandConstCapture<bool>(source, positions.size());
            case type::OMNI_BYTE: return ExpandConstCapture<int8_t>(source, positions.size());
            case type::OMNI_SHORT: return ExpandConstCapture<int16_t>(source, positions.size());
            case type::OMNI_INT:
            case type::OMNI_DATE32: return ExpandConstCapture<int32_t>(source, positions.size());
            case type::OMNI_LONG:
            case type::OMNI_TIMESTAMP:
            case type::OMNI_DECIMAL64: return ExpandConstCapture<int64_t>(source, positions.size());
            case type::OMNI_FLOAT: return ExpandConstCapture<float>(source, positions.size());
            case type::OMNI_DOUBLE: return ExpandConstCapture<double>(source, positions.size());
            case type::OMNI_DECIMAL128: return ExpandConstCapture<type::Decimal128>(source, positions.size());
            case type::OMNI_VARCHAR:
            case type::OMNI_CHAR:
            case type::OMNI_VARBINARY:
                return ExpandConstCapture<std::string_view>(source, positions.size());
            default: break;
        }
    }
    if (source->GetEncoding() == vec::OMNI_FLAT) {
        switch (type) {
            case type::OMNI_BOOLEAN: return ExpandFlatCapture<bool>(source, positions);
            case type::OMNI_BYTE: return ExpandFlatCapture<int8_t>(source, positions);
            case type::OMNI_SHORT: return ExpandFlatCapture<int16_t>(source, positions);
            case type::OMNI_INT:
            case type::OMNI_DATE32: return ExpandFlatCapture<int32_t>(source, positions);
            case type::OMNI_LONG:
            case type::OMNI_TIMESTAMP:
            case type::OMNI_DECIMAL64: return ExpandFlatCapture<int64_t>(source, positions);
            case type::OMNI_FLOAT: return ExpandFlatCapture<float>(source, positions);
            case type::OMNI_DOUBLE: return ExpandFlatCapture<double>(source, positions);
            case type::OMNI_DECIMAL128: return ExpandFlatCapture<type::Decimal128>(source, positions);
            default: break;
        }
    }
    return source->CopyPositions(positions.data(), 0, static_cast<int32_t>(positions.size()));
}

inline vec::BaseVector *LookupLambdaCaptureTable(
    const std::vector<std::vector<std::vector<int32_t>>> *tablePaths,
    const std::vector<std::vector<vec::BaseVector *>> *tableVectors,
    int32_t root, const std::vector<int32_t> &path)
{
    if (tablePaths == nullptr || tableVectors == nullptr ||
        root < 0 || root >= static_cast<int32_t>(tablePaths->size())) {
        return nullptr;
    }
    const auto &rootPaths = (*tablePaths)[root];
    for (size_t slot = 0; slot < rootPaths.size(); ++slot) {
        if (rootPaths[slot] == path && slot < (*tableVectors)[root].size() &&
            (*tableVectors)[root][slot] != nullptr) {
            return (*tableVectors)[root][slot];
        }
    }
    return nullptr;
}

inline void BuildLambdaCapturedVectors(op::ExecutionContext *context, const vec::ArrayVector *array,
    int32_t elementCount, std::vector<std::unique_ptr<vec::BaseVector>> &owned,
    std::vector<vec::BaseVector *> &raw, const expressions::Expr *lambdaBody = nullptr,
    std::vector<std::vector<std::vector<int32_t>>> *capturedRootPaths = nullptr,
    std::vector<std::vector<vec::BaseVector *>> *capturedRootVectors = nullptr)
{
    static const bool kCaptureStatsEnabled = std::getenv("OMNI_LAMBDA_CAPTURE_STATS") != nullptr;
    const auto *inputs = context->GetLambdaCaptureInputs();
    if (inputs == nullptr) inputs = context->GetInputVectors();
    if (inputs == nullptr || inputs->empty()) return;

    const int32_t inputSize = (*inputs)[0] == nullptr ? 0 : (*inputs)[0]->GetSize();
    const auto &selectedRows = context->GetLambdaCaptureSelectedRows(inputSize);
    auto &positions = context->GetLambdaCapturePositionsCache(array, elementCount);
    if (positions.empty() && elementCount > 0) {
        positions.reserve(elementCount);
        for (int32_t row = 0; row < array->GetSize(); ++row) {
            const int32_t sourceRow = context->hasFilter ? selectedRows[row] : row;
            const auto begin = array->GetOffset(row);
            const auto end = array->GetOffset(row + 1);
            positions.insert(positions.end(), static_cast<size_t>(end - begin), sourceRow);
        }
    }

    const auto plan = BuildLambdaCapturePlan(lambdaBody, static_cast<int32_t>(inputs->size()));
    if (capturedRootPaths != nullptr) {
        capturedRootPaths->assign(plan.size(), {});
    }
    if (capturedRootVectors != nullptr) {
        capturedRootVectors->assign(plan.size(), {});
    }
    // An enclosing lambda may already hold pruned per-path captures for these roots; a hit
    // reuses that vector as the expansion source directly, because parent nulls were
    // already applied when the enclosing capture was built.
    const auto *enclosingPaths = context->GetLambdaCaptureInputPaths();
    const auto *enclosingVectors = context->GetLambdaCaptureInputPathVectors();
    owned.reserve(inputs->size());
    raw.reserve(inputs->size());
    for (int32_t index = 0; index < static_cast<int32_t>(inputs->size()); ++index) {
        auto *input = (*inputs)[index];
        if (positions.empty() || plan[index].root < 0) {
            owned.emplace_back();
            raw.push_back(nullptr);
            continue;
        }
        const auto &paths = plan[index].paths;
        if (paths.empty()) {
            // Full-column mode: a bare reference consumes the whole column, and pruning
            // fallbacks land here as well.
            if (input == nullptr) {
                owned.emplace_back();
                raw.push_back(nullptr);
                continue;
            }
            owned.emplace_back(ExpandCapture(input, positions));
            raw.push_back(owned.back().get());
            if (kCaptureStatsEnabled) {
                LogWarn("OMNI_LAMBDA_CAPTURE_STATS root=%d mode=full paths=0 elements=%zu",
                    index, positions.size());
            }
            continue;
        }
        // Pruned mode: resolve every distinct path first so that a failure reverts the whole
        // root to a full-column capture instead of leaving a half-pruned path table.
        std::vector<vec::BaseVector *> sources(paths.size(), nullptr);
        std::vector<std::vector<vec::RowVector *>> nullableParents(paths.size());
        bool allResolved = true;
        for (size_t slot = 0; slot < paths.size(); ++slot) {
            vec::BaseVector *source = LookupLambdaCaptureTable(
                enclosingPaths, enclosingVectors, index, paths[slot]);
            if (source == nullptr && input != nullptr) {
                source = ResolveLambdaCapturePath(input, paths[slot], nullableParents[slot]);
            }
            if (source == nullptr) {
                allResolved = false;
                break;
            }
            sources[slot] = source;
        }
        if (!allResolved) {
            if (input == nullptr) {
                owned.emplace_back();
                raw.push_back(nullptr);
                continue;
            }
            owned.emplace_back(ExpandCapture(input, positions));
            raw.push_back(owned.back().get());
            if (kCaptureStatsEnabled) {
                LogWarn("OMNI_LAMBDA_CAPTURE_STATS root=%d mode=full-fallback paths=%zu elements=%zu",
                    index, paths.size(), positions.size());
            }
            continue;
        }
        std::vector<vec::BaseVector *> slotVectors(paths.size(), nullptr);
        for (size_t slot = 0; slot < paths.size(); ++slot) {
            owned.emplace_back(ExpandCapture(sources[slot], positions));
            auto *captured = owned.back().get();
            if (captured == nullptr) {
                continue;
            }
            const auto &parents = nullableParents[slot];
            for (size_t output = 0; output < positions.size(); ++output) {
                for (auto *parent : parents) {
                    if (parent->IsNull(positions[output])) {
                        captured->SetNull(static_cast<int32_t>(output));
                        break;
                    }
                }
            }
            slotVectors[slot] = captured;
        }
        // Single-path roots keep the pruned vector in the primary slot so availableVectors
        // semantics stay unchanged; multi-path roots have no single walkable root, so the
        // primary slot stays null and field references go through the per-path table.
        raw.push_back(paths.size() == 1 ? slotVectors[0] : nullptr);
        if (capturedRootPaths != nullptr && capturedRootVectors != nullptr) {
            (*capturedRootPaths)[index] = paths;
            (*capturedRootVectors)[index] = slotVectors;
        }
        if (kCaptureStatsEnabled) {
            LogWarn("OMNI_LAMBDA_CAPTURE_STATS root=%d mode=%s paths=%zu elements=%zu",
                index, paths.size() == 1 ? "single" : "multi", paths.size(), positions.size());
        }
    }
}

} // namespace omniruntime::vectorization
