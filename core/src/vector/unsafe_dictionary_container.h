/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2022-2022. All rights reserved.
 */

#ifndef OMNI_RUNTIME_UNSAFE_DICTIONARY_CONTAINER_H
#define OMNI_RUNTIME_UNSAFE_DICTIONARY_CONTAINER_H

#include "dictionary_container.h"
#include "unsafe_string_container.h"
#include "util/omni_exception.h"

namespace omniruntime::vec::unsafe {
/**
 * get raw pointer of member in DictionaryContainer.
 * it is unrecommended to call this class due to high risk of manipulating raw pointer.
 */
class UnsafeDictionaryContainer {
public:
    template <typename DATA_TYPE>
    static ALWAYS_INLINE DATA_TYPE* GetDictionary(DictionaryContainer<DATA_TYPE>* container)
    {
        // container->dictionary is a required constructor param with no null-permitting default,
        // but nothing enforces that every caller passes a non-empty shared_ptr (e.g. a
        // dictionary-encoded column reconstructed/reused across an AQE shuffle-exchange stage
        // boundary whose underlying dictionary vector didn't survive the reuse). Dereferencing a
        // null shared_ptr here crashes with a native SIGSEGV that's indistinguishable from
        // reading a wild pointer; failing loudly instead gives callers (in particular the JNI
        // getDictionaryNative binding) a catchable, diagnosable exception instead of taking down
        // the whole JVM process.
        if (UNLIKELY(container->dictionary == nullptr)) {
            throw omniruntime::exception::OmniException(
                "OPERATOR_RUNTIME_ERROR", "DictionaryContainer::dictionary is null; cannot get dictionary buffer");
        }
        return container->dictionary->GetBuffer() + container->dictOffset;
    }

    static ALWAYS_INLINE char* GetVarCharDictionary(
        DictionaryContainer<std::string_view, LargeStringContainer>* container)
    {
        if (UNLIKELY(container->dictionary == nullptr)) {
            throw omniruntime::exception::OmniException(
                "OPERATOR_RUNTIME_ERROR",
                "DictionaryContainer::dictionary is null; cannot get varchar dictionary buffer");
        }
        return unsafe::UnsafeStringContainer::GetValues(container->dictionary.get());
    }

    static ALWAYS_INLINE int32_t* GetDictionaryOffsets(
        DictionaryContainer<std::string_view, LargeStringContainer>* container)
    {
        return unsafe::UnsafeStringContainer::GetOffsets(container->dictionary.get()) + container->dictOffset;
    }

    template <typename T>
    static const auto& Storage(const DictionaryContainer<T>& container)
    {
        return container.dictionary;
    }

    template <typename DATA_TYPE>
    static ALWAYS_INLINE int* GetIds(DictionaryContainer<DATA_TYPE>* container)
    {
        return container->values.data();
    }

    static ALWAYS_INLINE std::shared_ptr<omniruntime::vec::LargeStringContainer<std::string_view>>
    GetStringDictionaryOriginal(DictionaryContainer<std::string_view, LargeStringContainer>* container)
    {
        return container->dictionary;
    }

    template <typename DATA_TYPE>
    static ALWAYS_INLINE int32_t GetDictSize(DictionaryContainer<DATA_TYPE>* container)
    {
        return container->dictSize;
    }

    template <typename DATA_TYPE>
    static ALWAYS_INLINE int32_t GetDictOffset(DictionaryContainer<DATA_TYPE>* container)
    {
        return container->dictOffset;
    }
};
} // namespace omniruntime::vec::unsafe

#endif // OMNI_RUNTIME_UNSAFE_DICTIONARY_CONTAINER_H
