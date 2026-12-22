/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Out-of-line StringView vector buffer helpers — single implementation linked from
 * libboostkit-omniop-vector so Gluten/plugin TUs cannot stale-inline vector.h bodies.
 */

#include "util/omni_exception.h"
#include "vector/vector.h"

#include <cstring>

namespace omniruntime::vec {

const char* Vector<StringView>::AppendToStringBuffer(const char* data, size_t len)
{
    if (UNLIKELY(data == nullptr && len != 0)) {
        // A non-inline StringView without backing bytes is a malformed descriptor, not an
        // empty string.  Preserve it as a controlled error with enough local context for
        // production diagnosis; callers must initialize the slot or mark it NULL.
        throw OmniException("INVALID_STRING_VIEW_DESCRIPTOR",
                            "Vector<StringView>::AppendToStringBuffer received a non-inline descriptor with null data "
                            "(encoding=" +
                                std::to_string(static_cast<int32_t>(GetEncoding())) + ", vector_size=" +
                                std::to_string(GetSize()) + ", value_size=" + std::to_string(len) + ")");
    }

    uint64_t usedSize = stringBuffer->Size();
    const char* oldData = stringBuffer->Data();
    const uint64_t oldUsedSize = usedSize;

    // SetValue() is also used to materialize a StringView that already points into this
    // vector's arena (HashAgg extract and shuffle are common callers).  Preserve its offset
    // before growing the arena: GrowStringBuffer fixes descriptors stored in values[], but it
    // cannot fix this by-value source pointer.
    const uintptr_t sourceAddress = reinterpret_cast<uintptr_t>(data);
    const uintptr_t oldBegin = reinterpret_cast<uintptr_t>(oldData);
    const uintptr_t oldEnd = oldBegin + oldUsedSize;
    bool sourceInCurrentArena = sourceAddress >= oldBegin && sourceAddress < oldEnd;
    uint64_t sourceOffset = 0;
    if (sourceInCurrentArena) {
        sourceOffset = sourceAddress - oldBegin;
        if (UNLIKELY(len > oldUsedSize - sourceOffset)) {
            throw OmniException("ERROR: Vector<StringView> string buffer append source exceeds arena", "0");
        }
    }

    if (usedSize + len > stringBuffer->Capacity()) {
        GrowStringBuffer(usedSize + len);
        usedSize = stringBuffer->Size();
        if (sourceInCurrentArena) {
            data = stringBuffer->Data() + sourceOffset;
        }
    }
    char* dest = stringBuffer->Data() + usedSize;
    // The platform securec memmove_s rejects same-arena ranges (Reason 150), despite
    // memmove semantics being exactly what the append contract needs.  std::memmove is defined
    // for overlap and the capacity check above proves the destination range is valid.
    if (len != 0) {
        std::memmove(dest, data, len);
    }
    stringBuffer->SetSize(usedSize + len);
    return dest;
}

char* Vector<StringView>::AllocateStringBytes(uint64_t len)
{
    uint64_t usedSize = stringBuffer->Size();
    if (usedSize + len > stringBuffer->Capacity()) {
        GrowStringBuffer(usedSize + len);
        usedSize = stringBuffer->Size();
    }
    char* dest = stringBuffer->Data() + usedSize;
    stringBuffer->SetSize(usedSize + len);
    return dest;
}

} // namespace omniruntime::vec
