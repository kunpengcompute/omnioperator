/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Scalar JSON formatting shared by JIT and vector expressions.
 */

#pragma once

#include <string>
#include <rapidjson/document.h>
#include "codegen/functions/dtoa.h"

namespace omniruntime::util {

inline bool FormatJsonScalar(const rapidjson::Value &value, std::string &result)
{
    if (value.IsString()) {
        result.assign(value.GetString(), value.GetStringLength());
    } else if (value.IsBool()) {
        result = value.GetBool() ? "true" : "false";
    } else if (value.IsInt64()) {
        result = std::to_string(value.GetInt64());
    } else if (value.IsUint64()) {
        result = std::to_string(value.GetUint64());
    } else if (value.IsDouble()) {
        result = codegen::function::DoubleToString::DoubleToStringConverter(value.GetDouble());
    } else {
        return false;
    }
    return true;
}

} // namespace omniruntime::util
