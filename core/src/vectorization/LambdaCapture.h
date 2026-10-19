/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. */
#pragma once

#include "operator/execution_context.h"
#include "expression/expressions.h"
#include "vector/array_vector.h"
#include "vector/row_vector.h"
#include <algorithm>
#include <memory>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace omniruntime::vectorization {

struct LambdaCapturePath {
    int32_t root = -1;
    std::vector<int32_t> children;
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
        const auto &first = it->second.front();
        const bool same = std::all_of(it->second.begin(), it->second.end(),
            [&first](const auto &path) { return path == first; });
        // More than one leaf path needs the complete root vector because one
        // captured slot cannot represent multiple child vectors.
        plan[index].children = same ? first : std::vector<int32_t>();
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

inline void BuildLambdaCapturedVectors(op::ExecutionContext *context, const vec::ArrayVector *array,
    int32_t elementCount, std::vector<std::unique_ptr<vec::BaseVector>> &owned,
    std::vector<vec::BaseVector *> &raw, const expressions::Expr *lambdaBody = nullptr,
    std::vector<std::vector<int32_t>> *capturedPaths = nullptr)
{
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
    if (capturedPaths != nullptr) {
        capturedPaths->resize(plan.size());
        for (size_t index = 0; index < plan.size(); ++index) {
            (*capturedPaths)[index] = plan[index].children;
        }
    }
    owned.reserve(inputs->size());
    raw.reserve(inputs->size());
    for (int32_t index = 0; index < static_cast<int32_t>(inputs->size()); ++index) {
        auto *input = (*inputs)[index];
        if (input == nullptr || positions.empty() || plan[index].root < 0) {
            owned.emplace_back();
            raw.push_back(nullptr);
            continue;
        }
        std::vector<vec::RowVector *> nullableParents;
        auto *source = ResolveLambdaCapturePath(input, plan[index].children, nullableParents);
        if (source == nullptr) {
            source = input;
            nullableParents.clear();
        }
        owned.emplace_back(ExpandCapture(source, positions));
        auto *captured = owned.back().get();
        if (!nullableParents.empty() && captured != nullptr) {
            for (size_t output = 0; output < positions.size(); ++output) {
                for (auto *parent : nullableParents) {
                    if (parent->IsNull(positions[output])) {
                        captured->SetNull(static_cast<int32_t>(output));
                        break;
                    }
                }
            }
        }
        raw.push_back(captured);
    }
}

} // namespace omniruntime::vectorization
