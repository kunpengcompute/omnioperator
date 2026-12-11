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
 * Description: Base codegen generator
 */

#ifndef OMNI_RUNTIME_CODEGEN_BASE_H
#define OMNI_RUNTIME_CODEGEN_BASE_H

#include <llvm/IR/LegacyPassManager.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Transforms/Scalar.h>
#include <llvm/Transforms/IPO.h>
#include <llvm/Transforms/Utils.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>

#include "codegen/llvm_engine.h"
#include "codegen_context.h"
#include "batch_codegen_context.h"
#include "type/decimal128_utils.h"
#include "util/type_util.h"

namespace omniruntime::codegen {
using CodeGenValuePtr = std::shared_ptr<CodeGenValue>;

// The base class for the code generator
class CodegenBase : public LLVMEngine {
public:
    CodegenBase(std::string name, const omniruntime::expressions::Expr &cpExpr,
                omniruntime::op::OverflowConfig *overflowConfig);

    Value *GetPtrTypeFromInt(omniruntime::type::DataTypeId dataTypeId, Value *elementAddr);

protected:
    void PrintValues(std::string format, const std::vector<Value *> &values);

    std::string DumpCode();

    llvm::Constant *CreateConstantString(std::string s);

    static CodeGenValuePtr CreateInvalidCodeGenValue()
    {
        return std::make_shared<CodeGenValue>(nullptr, nullptr, nullptr);
    }

    std::string funcName;
    const omniruntime::expressions::Expr *expr;
    llvm::Function *func = nullptr;

    int numGlobalValues = 0;
    std::unique_ptr<CodegenContext> codegenContext;
    std::unique_ptr<BatchCodegenContext> batchCodegenContext;
    CodeGenValuePtr value = nullptr;
    omniruntime::op::OverflowConfig *overflowConfig;
};
} // namespace omniruntime::codegen

#endif
