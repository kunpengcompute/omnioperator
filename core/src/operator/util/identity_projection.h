/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 */

#ifndef OMNI_OPERATOR_UTIL_IDENTITY_PROJECTION_H
#define OMNI_OPERATOR_UTIL_IDENTITY_PROJECTION_H

#include "codegen/expr_evaluator.h"
#include "expression/expressions.h"
#include "operator/operator.h"

#include <cstdint>
#include <memory>
#include <optional>

namespace omniruntime::op {

// Integer domains a dynamic filter can represent (kBigintValues / kBigintRange); 0 means "not one of them".
inline int IntegerDomainWidth(type::DataTypeId id)
{
    switch (id) {
        case type::OMNI_BOOLEAN:
        case type::OMNI_BYTE:
            return 1;
        case type::OMNI_SHORT:
            return 2;
        case type::OMNI_INT:
        case type::OMNI_DATE32:
            return 4;
        case type::OMNI_LONG:
        case type::OMNI_DATE64:
            return 8;
        default:
            return 0;
    }
}

// Velox only accepts a bare FieldAccess here. alias never changes values, and a widening
// integer cast is injective, so the build-side value set can still be replayed on the source
// column. Narrowing / decimal / string casts are not injective: replaying the value set there
// would drop source rows that the join would have matched.
inline std::optional<uint32_t> IdentityInputFromExpr(const expressions::Expr *expr)
{
    while (expr != nullptr && expr->GetType() == expressions::ExprType::FUNC_E) {
        const auto *func = static_cast<const expressions::FuncExpr *>(expr);
        if (func->arguments.size() != 1) {
            return std::nullopt;
        }
        const auto &name = func->funcName;
        if (name == "CAST" || name == "cast" || name == "CAST_null") {
            const int outWidth = IntegerDomainWidth(func->GetReturnTypeId());
            const int inWidth = IntegerDomainWidth(func->arguments[0]->GetReturnTypeId());
            if (outWidth == 0 || inWidth == 0 || outWidth < inWidth) {
                return std::nullopt;
            }
        } else if (name != "alias" && name != "ALIAS") {
            return std::nullopt;
        }
        expr = func->arguments[0];
    }
    if (expr != nullptr && expr->GetType() == expressions::ExprType::FIELD_E) {
        const auto *field = static_cast<const expressions::FieldExpr *>(expr);
        // A nested field reads a child of a row vector, not a flat column of the input batch.
        if (field->input != nullptr) {
            return std::nullopt;
        }
        return static_cast<uint32_t>(field->colVal);
    }
    return std::nullopt;
}

inline void AppendIdentityFromCodegenProjection(
    std::vector<IdentityProjection> &out, const codegen::Projection *proj, uint32_t outputChannel)
{
    if (proj == nullptr) {
        return;
    }
    if (proj->IsColumnProjection()) {
        out.emplace_back(static_cast<uint32_t>(proj->GetColumnProjectionIndex()), outputChannel);
        return;
    }
    const auto in = IdentityInputFromExpr(proj->GetExpr());
    if (in.has_value()) {
        out.emplace_back(*in, outputChannel);
    }
}

// Codegen projections are filled only when useCodegen is true. Vectorized projects still
// evaluate projExprs, so an empty codegen list must be read from those expressions. The
// acceptance rules stay in IdentityInputFromExpr.
inline void FillProjectIdentity(std::vector<IdentityProjection> &out,
    const std::vector<std::unique_ptr<codegen::Projection>> &projections,
    const std::vector<expressions::Expr *> &exprs)
{
    if (!projections.empty()) {
        for (uint32_t outChannel = 0; outChannel < static_cast<uint32_t>(projections.size()); ++outChannel) {
            AppendIdentityFromCodegenProjection(out, projections[outChannel].get(), outChannel);
        }
        return;
    }
    for (uint32_t outChannel = 0; outChannel < static_cast<uint32_t>(exprs.size()); ++outChannel) {
        const auto in = IdentityInputFromExpr(exprs[outChannel]);
        if (in.has_value()) {
            out.emplace_back(*in, outChannel);
        }
    }
}

inline void FillIdentityFromGroupingKeys(
    std::vector<IdentityProjection> &out, const std::vector<expressions::Expr *> &groupByKeys, uint32_t groupByNum)
{
    out.clear();
    const uint32_t n = groupByNum < static_cast<uint32_t>(groupByKeys.size())
        ? groupByNum
        : static_cast<uint32_t>(groupByKeys.size());
    out.reserve(n);
    for (uint32_t i = 0; i < n; ++i) {
        const auto in = IdentityInputFromExpr(groupByKeys[i]);
        if (in.has_value()) {
            out.emplace_back(*in, i);
        }
    }
}

} // namespace omniruntime::op

#endif
