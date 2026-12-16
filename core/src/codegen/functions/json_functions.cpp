/*
* Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: String Function Registry
 */
#include "json_functions.h"

namespace omniruntime::codegen::function {
extern "C" DLLEXPORT const char *GetJsonObject(int64_t contextPtr, const char *jsonStr, int32_t jsonLen,
    bool jsonIsNull, const char *pathStr, int32_t pathLen, bool pathIsNull, bool* retIsNull, int32_t *outLen)
{
    *retIsNull = true;
    *outLen = 0;
    if (jsonIsNull || pathIsNull || jsonStr == nullptr || pathStr == nullptr || jsonLen <= 0 || pathLen <= 0) {
        return nullptr;
    }
    std::string_view json_sv(jsonStr, jsonLen);
    std::string_view path_sv(pathStr, pathLen);
    JsonPathTokenizer tok;
    if (!tok.reset(path_sv)) {
        return nullptr;
    }

    std::optional<std::string> resultOpt;
    try {
        resultOpt = traverse_and_extract(json_sv, tok);
        if (!resultOpt.has_value()) {
            return nullptr;
        }
    } catch (const rapidjson::ParseErrorCode& e) {
        // WARN: Here return null if parsing failed, as the Spark does.
        // std::ostringstream errorMessage;
        // errorMessage << "ERROR ! nlohmann json exception id : " << e.id << " for " << e.what();
        // SetError(contextPtr, errorMessage.str());
        return nullptr;
    }

    const std::string& result = resultOpt.value();
    *retIsNull = false;
    *outLen = static_cast<int32_t>(result.size());

    auto ret = ArenaAllocatorMalloc(contextPtr, *outLen + 1);
    memcpy(ret, result.c_str(), result.size());
    static_cast<char*>(ret)[*outLen] = '\0';
    return ret;
}
}
