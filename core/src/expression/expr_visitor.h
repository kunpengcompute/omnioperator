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
 * Description: visitor class for expressions
 */

#ifndef __OMNI_RUNTIME_EXPRESSION_VISITOR_H__
#define __OMNI_RUNTIME_EXPRESSION_VISITOR_H__

#include "expressions.h"

class ExprVisitor {
public:
    virtual ~ExprVisitor() = default;
    virtual void Visit(const omniruntime::expressions::LiteralExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::FieldExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::UnaryExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::BinaryExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::InExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::BetweenExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::IfExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::CoalesceExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::IsNullExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::FuncExpr &e) = 0;
    virtual void Visit(const omniruntime::expressions::SwitchExpr &e) = 0;
};

#endif
