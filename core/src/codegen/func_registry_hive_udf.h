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
 * Description: registry hive udf.
 */

#ifndef OMNI_RUNTIME_FUNC_REGISTRY_HIVE_UDF_H
#define OMNI_RUNTIME_FUNC_REGISTRY_HIVE_UDF_H

#include "function.h"
#include "func_registry_base.h"

namespace omniruntime::codegen {
class HiveUdfRegistry : public BaseFunctionRegistry {
public:
    std::vector<Function> GetFunctions() override;

    static void GenerateHiveUdfMap(std::unordered_map<std::string, std::string> &hiveUdfMap);
};
} // namespace omniruntime::codegen
#endif // OMNI_RUNTIME_FUNC_REGISTRY_HIVE_UDF_H
