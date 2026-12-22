/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *          http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

#ifndef OMNI_RUNTIME_PARTITION_VECTOR_UTIL_H
#define OMNI_RUNTIME_PARTITION_VECTOR_UTIL_H

#include <string>
#include "util/omni_exception.h"
#include "vector/string_view.h"
#include "vector/vector.h"

namespace omniruntime::connector::hive {
/**
 * Builds the vector for a STRING partition column that the plan reads as StringView.
 *
 * The result is a flat Vector<StringView>, the same encoding the ORC reader emits, rather than
 * a ConstVector: the Java ConstVec and several operator const-encoding branches only handle
 * VARCHAR constants. A non-inline value is copied once into the vector's own string buffer and
 * every row points at that copy, so the vector does not depend on the split outliving it.
 *
 * @param rowCount rows in the batch
 * @param val partition value; nullptr means SQL NULL (the empty string is a non-NULL value)
 */
inline vec::BaseVector* CreateStringViewPartitionVector(int32_t rowCount, const std::string* val)
{
    if (val == nullptr) {
        auto* result = new vec::Vector<vec::StringView>(rowCount, 0);
        result->SetNulls(0, true, rowCount);
        result->MarkVerifiedOwnedPayload();
        return result;
    }

    auto len = static_cast<int32_t>(val->size());
    bool isInline = val->size() <= vec::StringView::kInlineSize;
    auto* result = new vec::Vector<vec::StringView>(rowCount, isInline ? 0 : len);
    vec::StringView value(val->data(), len);
    if (!isInline) {
        char* dest = result->AllocateStringBytes(static_cast<uint64_t>(len));
        error_t res = memcpy_s(dest, static_cast<size_t>(len), val->data(), static_cast<size_t>(len));
        if (UNLIKELY(res != EOK)) {
            delete result;
            throw omniruntime::exception::OmniException("ERROR: StringView partition vector memcpy_s failed",
                                                        std::to_string(res));
        }
        value = vec::StringView(dest, len);
    }
    for (int32_t i = 0; i < rowCount; ++i) {
        result->SetNoCopy(i, value);
    }
    result->MarkVerifiedOwnedPayload();
    return result;
}
} // namespace omniruntime::connector::hive

#endif // OMNI_RUNTIME_PARTITION_VECTOR_UTIL_H
