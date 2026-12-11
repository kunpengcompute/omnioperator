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

#ifndef OMNI_RUNTIME_DATA_TYPE_SERIALIZER_H
#define OMNI_RUNTIME_DATA_TYPE_SERIALIZER_H

#include "data_type.h"
#include "data_types.h"

namespace omniruntime {
namespace type {
std::string Serialize(const std::vector<DataTypePtr> &types);

std::string SerializeSingle(const DataTypePtr &type);

DataTypes Deserialize(const std::string &dataTypes);

DataTypePtr DeserializeSingle(const std::string &dataType);

DataTypePtr DataTypeJsonParser(const nlohmann::json &dataTypeJson);
} // namespace type
} // namespace omniruntime

#endif // OMNI_RUNTIME_DATA_TYPE_SERIALIZER_H
