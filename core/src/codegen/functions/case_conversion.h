/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Scalar and batch codegen share the same arena and Unicode conversion semantics.
 */
#pragma once
#include <cstring>
#include <limits>
#include <stdexcept>
#include "codegen/context_helper.h"
#include "util/compiler_util.h"
#include <string_view>

namespace omniruntime::codegen::function {
template <typename Converter>
NO_INLINE char *ConvertUnicodeCase(int64_t context, const char *input, int32_t size, int32_t *outLen, char *output)
{
    std::string converted;
    Converter().call(converted, std::string_view(input, size));
    if (converted.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
        throw std::length_error("Case conversion output exceeds string size limit");
    }
    *outLen = static_cast<int32_t>(converted.size());
    if (*outLen > size) {
        output = ArenaAllocatorMalloc(context, *outLen);
    }
    std::memcpy(output, converted.data(), converted.size());
    return output;
}

template <typename Converter, char From, char To>
inline char *ConvertCase(int64_t context, const char *input, int32_t size, int32_t *outLen)
{
    char *__restrict output = ArenaAllocatorMalloc(context, size);
    unsigned char mask = 0;
    for (int32_t i = 0; i < size; ++i) {
        auto c = static_cast<unsigned char>(input[i]);
        mask |= c;
        output[i] = static_cast<char>(c >= From && c <= From + 25 ? c + (To - From) : c);
    }
    *outLen = size;
    if ((mask & 0x80) == 0) {
        return output;
    }

    return ConvertUnicodeCase<Converter>(context, input, size, outLen, output);
}
} // namespace omniruntime::codegen::function
