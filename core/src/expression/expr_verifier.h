/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * OmniOperator is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

/*
 * Description: Expression Verifier
 */

#ifndef OMNI_RUNTIME_EXPR_VERIFIER_H
#define OMNI_RUNTIME_EXPR_VERIFIER_H

#include "expression/expr_visitor.h"

namespace omniruntime::expressions {
class ExprVerifier : public ExprVisitor {
public:
    void Visit(const omniruntime::expressions::LiteralExpr &literalExpr) override;
    void Visit(const omniruntime::expressions::FieldExpr &fieldExpr) override;
    void Visit(const omniruntime::expressions::UnaryExpr &unaryExpr) override;
    void Visit(const omniruntime::expressions::BinaryExpr &binaryExpr) override;
    void Visit(const omniruntime::expressions::InExpr &inExpr) override;
    void Visit(const omniruntime::expressions::BetweenExpr &betweenExpr) override;
    void Visit(const omniruntime::expressions::IfExpr &ifExpr) override;
    void Visit(const omniruntime::expressions::CoalesceExpr &coalesceExpr) override;
    void Visit(const omniruntime::expressions::IsNullExpr &isNullExpr) override;
    void Visit(const omniruntime::expressions::FuncExpr &funcExpr) override;
    void Visit(const omniruntime::expressions::SwitchExpr &switchExpr) override;
    bool VisitExpr(const omniruntime::expressions::Expr &e);
    bool VisitExpr(const std::shared_ptr<const Expr> &e);
    std::string &GetUnSupportedReason() { return unSupportedReason; }

private:
    bool supportedFlag = false;
    std::string unSupportedReason = "";
    static bool AreInvalidDataTypes(omniruntime::type::DataTypeId type1, omniruntime::type::DataTypeId type2);
};
} // namespace omniruntime::expressions

#endif // OMNI_RUNTIME_EXPR_VERIFIER_H
