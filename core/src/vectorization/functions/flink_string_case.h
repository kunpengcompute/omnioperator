/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: Flink-compatible string case conversion (UPPER/LOWER) backed by the JVM.
 *
 * Flink implements UPPER/LOWER through BinaryStringData.toUpperCase()/toLowerCase():
 * a pure-ASCII fast path and, for any multi-byte content, a fallback that delegates to
 * java.lang.String#toUpperCase()/toLowerCase() (same JDK, same default Locale). To keep the
 * native operator byte-for-byte identical to Flink, the non-ASCII branch of this bridge calls
 * the very same JVM method through JNI. The ASCII branch is handled natively and is provably
 * equivalent for bytes < 0x80.
 */

#ifndef OMNI_RUNTIME_VECTORIZATION_FLINK_STRING_CASE_H
#define OMNI_RUNTIME_VECTORIZATION_FLINK_STRING_CASE_H

#include <cstdint>
#include <string>

namespace omniruntime::vectorization {
// Converts a UTF-8 byte range to upper/lower case using Flink (JDK String.toUpperCase/toLowerCase)
// semantics. Returns true and fills `out` on success. Returns false when no JVM is available or a
// Java exception occurred; `out` is left unchanged in that case.
bool FlinkUnicodeCaseConvert(const char *data, int32_t len, bool toUpper, std::string &out);
} // namespace omniruntime::vectorization

#endif // OMNI_RUNTIME_VECTORIZATION_FLINK_STRING_CASE_H
