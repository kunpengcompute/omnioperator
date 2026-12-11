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
 * Description: batch codegen context
 */

#ifndef OMNI_RUNTIME_BATCH_CODEGEN_CONTEXT_H
#define OMNI_RUNTIME_BATCH_CODEGEN_CONTEXT_H

#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Value.h"

namespace omniruntime::codegen {
class BatchCodegenContext {
public:
    explicit BatchCodegenContext()
        : data(nullptr), nullBitmap(nullptr), offsets(nullptr), rowCnt(nullptr), rowIdxArray(nullptr),
          executionContext(nullptr), dictionaryVectors(nullptr)
    {
    }

    explicit BatchCodegenContext(llvm::Value *data, llvm::Value *nullBitmap, llvm::Value *offsets, llvm::Value *rowIdx,
                                 llvm::Value *rowIdxArray, llvm::Value *executionContext,
                                 llvm::Value *dictionaryVectors)
        : data(data), nullBitmap(nullBitmap), offsets(offsets), rowCnt(rowIdx), rowIdxArray(rowIdxArray),
          executionContext(executionContext), dictionaryVectors(dictionaryVectors)
    {
    }

    ~BatchCodegenContext() = default;

    friend class BatchExpressionCodeGen;

    friend class CodegenBase;

private:
    llvm::Value *data;
    llvm::Value *nullBitmap;
    llvm::Value *offsets;
    llvm::Value *rowCnt;
    llvm::Value *rowIdxArray;
    llvm::Value *executionContext;
    llvm::Value *dictionaryVectors;
};
} // namespace omniruntime::codegen
#endif // OMNI_RUNTIME_BATCH_CODEGEN_CONTEXT_H
