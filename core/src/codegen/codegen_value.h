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
 * Description: Value object contains reference to data, isNull and varchar length
 */

#ifndef OMNI_RUNTIME_CODEGEN_VALUE_H
#define OMNI_RUNTIME_CODEGEN_VALUE_H

#include <llvm/IR/Value.h>

namespace omniruntime::codegen {
class CodeGenValue {
public:
    explicit CodeGenValue(llvm::Value *data, llvm::Value *isNull, llvm::Value *length = nullptr)
        : data(data), isNull(isNull), length(length)
    {
    }

    virtual ~CodeGenValue() = default;

    bool IsValidValue() { return this->data != nullptr; }

    friend class ExpressionCodeGen;

    friend class SimpleFilterCodeGen;

    friend class BatchExpressionCodeGen;

    friend class CodegenBase;

private:
    llvm::Value *data;
    llvm::Value *isNull;
    llvm::Value *length;
};

class DecimalValue : public CodeGenValue {
public:
    explicit DecimalValue(llvm::Value *data, llvm::Value *isNull, llvm::Value *precision, llvm::Value *scale)
        : CodeGenValue(data, isNull), precision(precision), scale(scale)
    {
    }

    virtual ~DecimalValue() = default;

    llvm::Value *GetPrecision() const { return precision; }

    llvm::Value *GetScale() const { return scale; }

private:
    llvm::Value *precision;
    llvm::Value *scale;
};

class DecimalSplitValue : public DecimalValue {
public:
    explicit DecimalSplitValue(llvm::Value *high, llvm::Value *low, llvm::Value *isNull = nullptr,
                               llvm::Value *precision = nullptr, llvm::Value *scale = nullptr)
        : DecimalValue(nullptr, isNull, precision, scale), high(high), low(low)
    {
    }
    virtual ~DecimalSplitValue() = default;
    const llvm::Value *GetHigh() { return high; }
    const llvm::Value *GetLow() { return low; }

private:
    llvm::Value *high;
    llvm::Value *low;
};
} // namespace omniruntime::codegen
#endif // OMNI_RUNTIME_CODEGEN_VALUE_H
