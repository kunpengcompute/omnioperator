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
 * Description: batch projection expression codegen
 */

#ifndef OMNI_RUNTIME_BATCH_PROJECTION_CODEGEN_H
#define OMNI_RUNTIME_BATCH_PROJECTION_CODEGEN_H

#include <utility>

#include "batch_expression_codegen.h"

namespace omniruntime {
namespace codegen {
class BatchProjectionCodeGen : public BatchExpressionCodeGen {
public:
    BatchProjectionCodeGen(std::string name, const omniruntime::expressions::Expr &expr, bool filter,
                           omniruntime::op::OverflowConfig *overflowConfig)
        : BatchExpressionCodeGen(std::move(name), expr, overflowConfig), filter(filter)
    {
    }

    ~BatchProjectionCodeGen() override = default;

    intptr_t GetFunction() override;

private:
    intptr_t CreateBatchWrapper(llvm::Function &projFunc);

    bool filter;
};
} // namespace codegen
} // namespace omniruntime
#endif // OMNI_RUNTIME_BATCH_PROJECTION_CODEGEN_H
