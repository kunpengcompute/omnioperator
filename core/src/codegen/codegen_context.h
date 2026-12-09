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
 * Description: Expression code generator
 */

#ifndef OMNI_RUNTIME_CODEGEN_CONTEXT_H
#define OMNI_RUNTIME_CODEGEN_CONTEXT_H

#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Value.h"

namespace omniruntime::codegen {
class CodegenContext {
public:
    explicit CodegenContext()
        : data(nullptr), nullBitmap(nullptr), offsets(nullptr), rowIdx(nullptr), executionContext(nullptr),
          dictionaryVectors(nullptr), print(nullptr)
    {
    }

    explicit CodegenContext(llvm::Value *data, llvm::Value *nullBitmap, llvm::Value *offsets, llvm::Value *rowIdx,
                            llvm::Value *executionContext, llvm::Value *dictionaryVectors)
        : data(data), nullBitmap(nullBitmap), offsets(offsets), rowIdx(rowIdx), executionContext(executionContext),
          dictionaryVectors(dictionaryVectors), print(nullptr)
    {
    }

    ~CodegenContext() = default;

    friend class ExpressionCodeGen;

    friend class SimpleFilterCodeGen;

    friend class CodegenBase;

private:
    llvm::Value *data;
    llvm::Value *nullBitmap;
    llvm::Value *offsets;
    llvm::Value *rowIdx;
    llvm::Value *executionContext;
    llvm::Value *dictionaryVectors;
    llvm::FunctionCallee print;
};
} // namespace omniruntime::codegen

#endif // OMNI_RUNTIME_CODEGEN_CONTEXT_H
