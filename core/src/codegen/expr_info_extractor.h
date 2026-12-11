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
 * Description: Extract essential information from the expression tree
 */

#ifndef __OMNI_RUNTIME_EXPR_INFO_EXTRACTOR__
#define __OMNI_RUNTIME_EXPR_INFO_EXTRACTOR__

#include "expression/expr_visitor.h"
#include "func_registry_string.h"
#include "func_registry_dictionary.h"
#include "func_registry_decimal.h"
#include "func_registry_context.h"
#include "function.h"

namespace omniruntime::codegen {
class ExprInfoExtractor : public ExprVisitor {
public:
    void Visit(const omniruntime::expressions::LiteralExpr &e) override;

    void Visit(const omniruntime::expressions::FieldExpr &e) override;

    void Visit(const omniruntime::expressions::UnaryExpr &e) override;

    void Visit(const omniruntime::expressions::BinaryExpr &e) override;

    void Visit(const omniruntime::expressions::InExpr &e) override;

    void Visit(const omniruntime::expressions::BetweenExpr &e) override;

    void Visit(const omniruntime::expressions::IfExpr &e) override;

    void Visit(const omniruntime::expressions::CoalesceExpr &e) override;

    void Visit(const omniruntime::expressions::IsNullExpr &e) override;

    void Visit(const omniruntime::expressions::FuncExpr &e) override;

    void Visit(const omniruntime::expressions::SwitchExpr &e) override;

    std::set<int32_t> GetVectorIndexes();

private:
    std::set<int32_t> vectorIndexes;
};
} // namespace omniruntime::codegen
#endif
