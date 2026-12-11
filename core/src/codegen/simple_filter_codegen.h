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
 * Description: simple filter code generator
 */

#ifndef OMNI_RUNTIME_SIMPLE_FILTER_CODEGEN_H
#define OMNI_RUNTIME_SIMPLE_FILTER_CODEGEN_H

#include <utility>

#include "expression_codegen.h"
#include "util/type_util.h"

namespace omniruntime {
namespace codegen {
class SimpleFilterCodeGen : public ExpressionCodeGen {
public:
    /* *
     * Method to initialize a SimpleFilterCodeGen instance
     * @param name Name for SimpleFilterCodeGen module
     * @param expression the expression
     * @param overflowConfig
     */
    SimpleFilterCodeGen(std::string name, const omniruntime::expressions::Expr &expression,
                        omniruntime::op::OverflowConfig *overflowConfig)
        : ExpressionCodeGen(std::move(name), expression, overflowConfig)
    {
        this->ExtractVectorIndexes();
    }

    ~SimpleFilterCodeGen() override = default;

    intptr_t GetFunction();

    llvm::Function *CreateFunction();

    void Visit(const omniruntime::expressions::FieldExpr &e) override;

private:
    bool InitCodegenContext(llvm::iterator_range<llvm::Function::arg_iterator> args);
};
} // namespace codegen
} // namespace omniruntime

#endif
