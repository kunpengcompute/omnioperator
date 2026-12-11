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
 * Description:
 */

#ifndef __FUNC_SIGNATURE_H__
#define __FUNC_SIGNATURE_H__
#include <vector>
#include <map>
#include <set>
#include <string>
#include <type/data_type.h>
#include "operator/config/operator_config.h"

namespace omniruntime::codegen {
class FunctionSignature {
public:
    FunctionSignature();
    FunctionSignature(const std::string &name, std::vector<omniruntime::type::DataTypeId> params,
                      const omniruntime::type::DataTypeId &returnType, void *address = nullptr);
    FunctionSignature(const FunctionSignature &fs);
    FunctionSignature &operator=(FunctionSignature other);
    bool operator==(const FunctionSignature &other) const;
    ~FunctionSignature();
    std::string GetName() const;
    const std::vector<omniruntime::type::DataTypeId> &GetParams() const;
    omniruntime::type::DataTypeId GetReturnType() const;
    void *GetFunctionAddress() const;
    size_t HashCode() const;
    std::string ToString() const;
    std::string ToString(omniruntime::op::OverflowConfig *overflowConfig) const;

private:
    std::string funcName;
    std::vector<omniruntime::type::DataTypeId> paramTypes{};
    omniruntime::type::DataTypeId retType;
    void *funcAddress = nullptr;
};
} // namespace omniruntime::codegen

#endif
