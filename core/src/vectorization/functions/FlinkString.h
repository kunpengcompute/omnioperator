/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: Flink-semantics string functions that differ from Spark/Velox.
 */

#ifndef OMNI_RUNTIME_VECTORIZATION_FLINK_STRING_H
#define OMNI_RUNTIME_VECTORIZATION_FLINK_STRING_H

#include <string>
#include <string_view>

#include "util/compiler_util.h"
#include "util/omni_exception.h"
#include "vectorization/functions/flink_string_case.h"

namespace omniruntime::vectorization {
/// Flink upper(string) -> string
/// Mirrors Flink's BinaryStringData.toUpperCase(): ASCII fast path and, for non-ASCII content,
/// the JDK String.toUpperCase() (full Unicode case mapping and special casing such as U+00DF -> "SS").
template <typename T>
struct FlinkUpperFunction {
    ALWAYS_INLINE bool call(std::string &result, const std::string_view &input)
    {
        if (!FlinkUnicodeCaseConvert(input.data(), static_cast<int32_t>(input.size()), true, result)) {
            OMNI_THROW("RUNTIME_ERROR:", "flink_upper failed: JVM unavailable or a Java exception occurred");
        }
        return true;
    }

    ALWAYS_INLINE bool callNullable(std::string &result, const std::string_view *input)
    {
        if (input == nullptr) {
            return false;
        }
        return call(result, *input);
    }
};

/// Flink lower(string) -> string
/// Mirrors Flink's BinaryStringData.toLowerCase(): ASCII fast path and, for non-ASCII content,
/// the JDK String.toLowerCase() (full Unicode case mapping and special casing).
template <typename T>
struct FlinkLowerFunction {
    ALWAYS_INLINE bool call(std::string &result, const std::string_view &input)
    {
        if (!FlinkUnicodeCaseConvert(input.data(), static_cast<int32_t>(input.size()), false, result)) {
            OMNI_THROW("RUNTIME_ERROR:", "flink_lower failed: JVM unavailable or a Java exception occurred");
        }
        return true;
    }

    ALWAYS_INLINE bool callNullable(std::string &result, const std::string_view *input)
    {
        if (input == nullptr) {
            return false;
        }
        return call(result, *input);
    }
};
} // namespace omniruntime::vectorization

#endif // OMNI_RUNTIME_VECTORIZATION_FLINK_STRING_H
