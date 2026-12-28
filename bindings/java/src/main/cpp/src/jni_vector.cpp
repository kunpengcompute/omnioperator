/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * Description: JNI Vector Operations Source File
 */
#include "jni_vector.h"
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <vector>
#include "jni_common_def.h"
#include "memory/global_mem_tracker.h" // process-global accounting
#include "memory/memory_pool.h"
#include "memory/omni_task_memory_pool.h"
#include "operator/aggregation/container_vector.h"
#include "type/data_type_serializer.h"
#include "util/data_type_util.h"
#include "util/telemetry.h"
#include "vector/array_vector.h"
#include "vector/unsafe_vector.h"
#include "vector/vector.h"
#include "vector/vector_batch.h"
#include "vector/vector_helper.h"

using namespace omniruntime::vec;
using namespace omniruntime::mem;

static ALWAYS_INLINE BaseVector* TransformVector(long vectorAddr)
{
    return reinterpret_cast<BaseVector*>(vectorAddr);
}

// The trailing jlong nmmHandle is the per-task OmniTaskMemoryPool* address,
// obtained Java-side via OmniNativeMemoryManagerJniWrapper.getPoolAddress().
// The same convention is used for ComputePartitionIds in jni_helper.cpp.
// nmmHandle == 0 -> taskPool == nullptr (test/mock path; the primary Vector
// ctor's nullBridgePrimaryCtor handles it — vector.h:360).
JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_Vec_newVectorNative(JNIEnv* env, jclass jcls,
                                                                              jint jValueCount, jint jVectorEncodingId,
                                                                              jint jVectorTypeId, jint jCapacityInBytes,
                                                                              jlong nmmHandle)
{
    BaseVector* vector = nullptr;
    JNI_METHOD_START
    auto* taskPool = reinterpret_cast<omniruntime::mem::OmniTaskMemoryPool*>(nmmHandle);
    vector = VectorHelper::CreateVector(taskPool, jVectorEncodingId, jVectorTypeId, jValueCount, jCapacityInBytes);
    if (UNLIKELY(vector == nullptr)) {
        throw omniruntime::exception::OmniException("CREATE_FLAT_VECTOR_FAILED",
                                                    "return a null pointer when creating flat vector");
    }
    JNI_METHOD_END(0)
    return reinterpret_cast<uintptr_t>(reinterpret_cast<void*>(vector));
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_Vec_newDictionaryVectorNative(JNIEnv* env, jclass jcls,
                                                                                        jlong jDictionaryNativeVector,
                                                                                        jintArray jIds, jint size,
                                                                                        jint dataTypeId)
{
    BaseVector* dictionaryVector = TransformVector(jDictionaryNativeVector);
    jint idsArray[size];
    env->GetIntArrayRegion(jIds, 0, size, idsArray);
    jint* ids = idsArray;
    BaseVector* vector = nullptr;
    JNI_METHOD_START
    // Recover the per-task pool from the source dictionary vector (leaf Vector<T>
    // overrides GetPool()) so the dictionary wrapper's validity buffer is pool-accounted.
    vector = VectorHelper::CreateDictionaryVector(ids, size, dictionaryVector, dataTypeId, false,
                                                  dictionaryVector->GetPool());
    if (UNLIKELY(vector == nullptr)) {
        throw omniruntime::exception::OmniException("CREATE_DICTIONARY_VECTOR_FAILED",
                                                    "return a null pointer when creating dictionary vector");
    }
    JNI_METHOD_END(0)
    return reinterpret_cast<uintptr_t>(reinterpret_cast<void*>(vector));
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_Vec_sliceVectorNative(JNIEnv* env, jclass jcls,
                                                                                jlong jNativeVector, jint jStartIndex,
                                                                                jint jLength)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    BaseVector* sliceVector = nullptr;
    JNI_METHOD_START
    sliceVector = VectorHelper::SliceVector(nativeVector, jStartIndex, jLength);
    JNI_METHOD_END(0)
    return reinterpret_cast<uintptr_t>(reinterpret_cast<void*>(sliceVector));
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_Vec_copyPositionsNative(JNIEnv* env, jclass jcls,
                                                                                  jlong jNativeVector,
                                                                                  jintArray jPositions, jint jOffset,
                                                                                  jint jLength)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    jint positionArray[jLength];
    env->GetIntArrayRegion(jPositions, jOffset, jLength, positionArray);
    jint* positions = positionArray;
    BaseVector* copyVector = nullptr;
    JNI_METHOD_START
    copyVector = VectorHelper::CopyPositionsVector(nativeVector, reinterpret_cast<int*>(positions), 0, jLength);
    JNI_METHOD_END(0)
    return reinterpret_cast<uintptr_t>(reinterpret_cast<void*>(copyVector));
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_Vec_freeVectorNative(JNIEnv* env, jclass jcls,
                                                                              jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    if (nativeVector == nullptr) {
        std::cerr << "free vector native vector is null:" << jNativeVector << std::endl;
    }
    if (!omniruntime::telemetry::IsOperatorVerboseEnabled()) {
        delete nativeVector;
        return;
    }
    static std::atomic<uint64_t> freeCount{0};
    const uint64_t id = freeCount.fetch_add(1, std::memory_order_relaxed) + 1;
    auto* pool = nativeVector == nullptr ? nullptr : nativeVector->GetPool();
    const int64_t before = pool == nullptr ? 0 : pool->currentBytes();
    const int32_t typeId = nativeVector == nullptr ? -1 : nativeVector->GetTypeId();
    delete nativeVector;
    if (id <= 16 || id % 256 == 0) {
        std::fprintf(stderr, "[OMNI-VECTOR-FREE] id=%lu vector=%p type=%d pool=%p used_before=%ld used_after=%ld\n",
                     static_cast<unsigned long>(id), reinterpret_cast<void*>(jNativeVector), typeId,
                     static_cast<void*>(pool), static_cast<long>(before),
                     static_cast<long>(pool == nullptr ? 0 : pool->currentBytes()));
    }
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_StringViewVec_setNative(JNIEnv* env, jclass jcls,
                                                                                 jlong jNativeVector, jint index,
                                                                                 jbyteArray value)
{
    JNI_METHOD_START
    auto* nativeVector = reinterpret_cast<Vector<StringView>*>(TransformVector(jNativeVector));
    jsize length = env->GetArrayLength(value);
    if (length == 0) {
        nativeVector->SetValue(index, StringView("", 0));
    } else {
        jbyte* bytes = env->GetByteArrayElements(value, nullptr);
        // SetValue deep-copies the bytes into the vector's own LargeStringBuffer, so it is
        // safe to release the JNI-pinned array immediately after.
        nativeVector->SetValue(index, StringView(reinterpret_cast<const char*>(bytes), static_cast<int32_t>(length)));
        env->ReleaseByteArrayElements(value, bytes, JNI_ABORT);
    }
    JNI_METHOD_END()
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_StringViewVec_setBatchNative(JNIEnv* env, jclass jcls,
                                                                                      jlong jNativeVector,
                                                                                      jbyteArray jOffsets,
                                                                                      jbyteArray jValues)
{
    JNI_METHOD_START
    auto* nativeVector = reinterpret_cast<Vector<StringView>*>(TransformVector(jNativeVector));
    int32_t rowCount = nativeVector->GetSize();
    jsize offsetsSize = env->GetArrayLength(jOffsets);
    jsize valuesSize = env->GetArrayLength(jValues);
    if (static_cast<int64_t>(offsetsSize) !=
        (static_cast<int64_t>(rowCount) + 1) * static_cast<int64_t>(sizeof(uint32_t))) {
        throw std::invalid_argument("Invalid StringView offsets length");
    }

    // Offsets are small ((rows + 1) * 4 bytes); copy them so validation and sizing run outside
    // any JNI critical region.
    std::vector<jbyte> offsets(static_cast<size_t>(offsetsSize));
    env->GetByteArrayRegion(jOffsets, 0, offsetsSize, offsets.data());
    if (env->ExceptionCheck()) {
        return;
    }

    const auto* offsetBytes = reinterpret_cast<const uint8_t*>(offsets.data());
    auto offsetAt = [offsetBytes](int32_t index) -> uint32_t {
        const auto* p = offsetBytes + static_cast<size_t>(index) * sizeof(uint32_t);
        return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
               (static_cast<uint32_t>(p[3]) << 24);
    };
    // Validate the whole batch and size the non-inline payload before writing any value.
    uint64_t nonInlineBytes = 0;
    for (int32_t i = 0; i < rowCount; ++i) {
        uint32_t start = offsetAt(i);
        uint32_t end = offsetAt(i + 1);
        if (start > end || end > static_cast<uint32_t>(valuesSize)) {
            throw std::invalid_argument("Invalid StringView value offsets");
        }
        // Short values need no arena storage.  Avoid a null-bitmap lookup for
        // every short broadcast key while sizing the non-inline allocation.
        if (end - start > StringView::kInlineSize && !nativeVector->IsNull(i)) {
            nonInlineBytes += end - start;
        }
    }

    // One arena allocation for the whole vector (grows the string buffer at most once), instead
    // of a per-row SetValue append that re-checks capacity and relocates every descriptor on
    // each growth. Allocate before entering the critical region: no allocation or JNI call may
    // happen while the Java array is pinned.
    char* dest = nonInlineBytes > 0 ? nativeVector->AllocateStringBytes(nonInlineBytes) : nullptr;
    auto* descriptors = nativeVector->GetValuesBuffer();
    if (valuesSize == 0) {
        for (int32_t i = 0; i < rowCount; ++i) {
            descriptors[i] = StringView("", 0);
        }
        nativeVector->MarkVerifiedOwnedPayload();
        return;
    }

    // Read the Java payload in place (no intermediate std::vector copy). Everything below until
    // the release is plain memory work that cannot throw: offsets were validated above and the
    // destination range was reserved for exactly nonInlineBytes.
    auto* src = static_cast<const char*>(env->GetPrimitiveArrayCritical(jValues, nullptr));
    if (src == nullptr) {
        return; // OutOfMemoryError is pending in the JVM.
    }
    for (int32_t i = 0; i < rowCount; ++i) {
        if (nativeVector->IsNull(i)) {
            descriptors[i] = StringView("", 0);
            continue;
        }
        uint32_t start = offsetAt(i);
        uint32_t length = offsetAt(i + 1) - start;
        if (length <= StringView::kInlineSize) {
            // Inline values are copied into the 16-byte descriptor itself.
            descriptors[i] = StringView(length == 0 ? "" : src + start, static_cast<int32_t>(length));
            continue;
        }
        std::memcpy(dest, src + start, length);
        descriptors[i] = StringView(dest, static_cast<int32_t>(length));
        dest += length;
    }
    env->ReleasePrimitiveArrayCritical(jValues, const_cast<char*>(src), JNI_ABORT);
    nativeVector->MarkVerifiedOwnedPayload();
    JNI_METHOD_END()
}

JNIEXPORT jbyteArray JNICALL Java_nova_hetu_omniruntime_vector_StringViewVec_getBatchNative(JNIEnv* env, jclass jcls,
                                                                                            jlong jNativeVector)
{
    JNI_METHOD_START
    auto* nativeVector = reinterpret_cast<Vector<StringView>*>(TransformVector(jNativeVector));
    const int32_t rowCount = nativeVector->GetSize();
    const bool hasNull = nativeVector->HasNull();
    // Portable layout read back by setBatchNative: (rows + 1) little-endian uint32 offsets, then
    // the concatenated payload. NULL rows contribute no bytes.
    const uint64_t offsetsBytes = (static_cast<uint64_t>(rowCount) + 1) * sizeof(uint32_t);
    uint64_t valuesBytes = 0;
    for (int32_t i = 0; i < rowCount; ++i) {
        if (!(hasNull && nativeVector->IsNull(i))) {
            valuesBytes += nativeVector->GetValueRef(i).size();
        }
    }
    if (offsetsBytes + valuesBytes > static_cast<uint64_t>(std::numeric_limits<jsize>::max())) {
        throw std::invalid_argument("StringView batch exceeds the Java array size limit");
    }

    jbyteArray result = env->NewByteArray(static_cast<jsize>(offsetsBytes + valuesBytes));
    if (result == nullptr) {
        return nullptr; // OutOfMemoryError is pending in the JVM.
    }
    // Everything until the release is plain memory work that cannot throw: the sizes were
    // computed above and no allocation or JNI call happens while the array is pinned.
    auto* out = static_cast<uint8_t*>(env->GetPrimitiveArrayCritical(result, nullptr));
    if (out == nullptr) {
        return nullptr;
    }
    auto putOffset = [out](int32_t index, uint32_t value) {
        uint8_t* p = out + static_cast<size_t>(index) * sizeof(uint32_t);
        p[0] = static_cast<uint8_t>(value);
        p[1] = static_cast<uint8_t>(value >> 8);
        p[2] = static_cast<uint8_t>(value >> 16);
        p[3] = static_cast<uint8_t>(value >> 24);
    };
    uint8_t* values = out + offsetsBytes;
    uint32_t offset = 0;
    for (int32_t i = 0; i < rowCount; ++i) {
        putOffset(i, offset);
        if (hasNull && nativeVector->IsNull(i)) {
            continue;
        }
        const StringView& value = nativeVector->GetValueRef(i);
        const auto length = static_cast<uint32_t>(value.size());
        if (length != 0) {
            std::memcpy(values + offset, value.data(), length);
            offset += length;
        }
    }
    putOffset(rowCount, offset);
    env->ReleasePrimitiveArrayCritical(result, out, 0);
    return result;
    JNI_METHOD_END(nullptr)
}

JNIEXPORT jint JNICALL Java_nova_hetu_omniruntime_vector_Vec_getCapacityInBytesNative(JNIEnv* env, jclass jcls,
                                                                                      jlong jNativeVector)
{
    JNI_METHOD_START
    BaseVector* nativeVector = TransformVector(jNativeVector);
    DataTypeId typeId = nativeVector->GetTypeId();
    if (typeId != omniruntime::type::OMNI_VARCHAR && typeId != omniruntime::type::OMNI_CHAR &&
        typeId != omniruntime::type::OMNI_VARBINARY) {
        throw omniruntime::exception::OmniException("vector type is no supported",
                                                    "the interface only supports varchar/char/varbinary vector.");
    }
    auto* varCharVector = reinterpret_cast<Vector<LargeStringContainer<std::string_view>>*>(nativeVector);
    return omniruntime::vec::unsafe::UnsafeStringVector::GetContainer(varCharVector)->GetCapacityInBytes();
    JNI_METHOD_END(0)
}

JNIEXPORT jint JNICALL Java_nova_hetu_omniruntime_vector_Vec_getSizeNative(JNIEnv* env, jclass jcls,
                                                                           jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    return nativeVector->GetSize();
}

JNIEXPORT jint JNICALL Java_nova_hetu_omniruntime_vector_Vec_setSizeNative(JNIEnv* env, jclass jcls,
                                                                           jlong jNativeVector, jint jSize)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    if (jSize < 0 || jSize > nativeVector->GetSize()) {
        std::cerr << "size is error, the range is[0," << nativeVector->GetSize() << "]" << std::endl;
        return jSize;
    }
    omniruntime::vec::unsafe::UnsafeBaseVector::SetSize(nativeVector, jSize);
    return jSize;
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_Vec_getValuesNative(JNIEnv* env, jclass jlcls,
                                                                              jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    return reinterpret_cast<uintptr_t>(VectorHelper::UnsafeGetValues(nativeVector));
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_Vec_getValueNullsNative(JNIEnv* env, jclass jcls,
                                                                                  jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    return reinterpret_cast<uintptr_t>(omniruntime::vec::unsafe::UnsafeBaseVector::GetNulls(nativeVector));
}

JNIEXPORT jint JNICALL Java_nova_hetu_omniruntime_vector_ContainerVec_getPositionNative(JNIEnv* env, jclass jcls,
                                                                                        jlong jNativeVector)
{
    ContainerVector* containerVec = reinterpret_cast<ContainerVector*>(jNativeVector);
    return containerVec->GetSize();
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_ContainerVec_setDataTypesNative(JNIEnv* env, jclass jcls,
                                                                                         jlong jNativeVector,
                                                                                         jstring dataTypes)
{
    ContainerVector* containerVec = reinterpret_cast<ContainerVector*>(jNativeVector);
    auto dataTypeString = env->GetStringUTFChars(dataTypes, JNI_FALSE);
    containerVec->SetDataTypes(omniruntime::type::Deserialize(dataTypeString).Get());
    env->ReleaseStringUTFChars(dataTypes, dataTypeString);
}

JNIEXPORT jstring JNICALL Java_nova_hetu_omniruntime_vector_ContainerVec_getDataTypesNative(JNIEnv* env, jclass jcls,
                                                                                            jlong jNativeVector)
{
    ContainerVector* containerVec = reinterpret_cast<ContainerVector*>(jNativeVector);
    auto& DataTypes = containerVec->GetDataTypes();
    return env->NewStringUTF(Serialize(DataTypes).data());
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_Vec_appendVectorNative(JNIEnv* env, jclass jcls,
                                                                                jlong jNativeVectorDest, jint jOffSet,
                                                                                jlong jNativeVectorSrc, jint jLength)
{
    BaseVector* nativeVectorSrc = TransformVector(jNativeVectorSrc);
    BaseVector* nativeVectorDest = TransformVector(jNativeVectorDest);
    JNI_METHOD_START
    VectorHelper::AppendVector(nativeVectorDest, (int32_t)jOffSet, nativeVectorSrc, (int32_t)jLength);
    JNI_METHOD_END()
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_VariableWidthVec_getValueOffsetsNative(JNIEnv* env,
                                                                                                 jclass jcls,
                                                                                                 jlong jNativeVector)
{
    JNI_METHOD_START
    BaseVector* nativeVector = TransformVector(jNativeVector);
    auto offsetsAddr = VectorHelper::UnsafeGetOffsetsAddr(nativeVector);
    if (UNLIKELY(offsetsAddr == nullptr)) {
        throw omniruntime::exception::OmniException("GET_OFFSETS_FAILED",
                                                    "return a null pointer when getting offsets address");
    }
    return reinterpret_cast<uintptr_t>(offsetsAddr);
    JNI_METHOD_END(0)
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_ArrayVec_getValueOffsetsNative(JNIEnv* env, jclass jcls,
                                                                                         jlong jNativeVector)
{
    JNI_METHOD_START
    ArrayVector* nativeVector = reinterpret_cast<ArrayVector*>(jNativeVector);
    auto offsetsAddr = nativeVector->GetOffsets();
    if (UNLIKELY(offsetsAddr == nullptr)) {
        throw omniruntime::exception::OmniException("GET_OFFSETS_FAILED",
                                                    "return a null pointer when getting offsets address");
    }
    return reinterpret_cast<uintptr_t>(offsetsAddr);
    JNI_METHOD_END(0)
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_MapVec_getValueOffsetsNative(JNIEnv* env, jclass jcls,
                                                                                       jlong jNativeVector)
{
    MapVector* nativeVector = reinterpret_cast<MapVector*>(jNativeVector);
    auto offsetsAddr = nativeVector->GetOffsets();
    if (UNLIKELY(offsetsAddr == nullptr)) {
        throw omniruntime::exception::OmniException("GET_OFFSETS_FAILED",
                                                    "return a null pointer when getting offsets address");
    }
    return reinterpret_cast<uintptr_t>(offsetsAddr);
}

// The legacy global-singleton MemoryManager and thread-as-pool are deleted.
// The Java-side `nova.hetu.omniruntime.memory.MemoryManager` API is now for
// standalone-Omni only, which is out of scope for the current release. The JNI
// exports below remain to preserve the symbol surface for the Java test harness
// (which still references them) but are no-ops; accounting now lives in the
// per-task OmniTaskMemoryPool that Spark/Gluten owns via `OmniMemoryManager` +
// `nmmHandle`. A future COMPAT triage pass may delete these Java-side classes.
JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_memory_MemoryManager_setGlobalMemoryLimitNative(JNIEnv* env,
                                                                                                  jclass jcls,
                                                                                                  jlong jLimit)
{
    (void)env;
    (void)jcls;
    // Gluten passes Spark's offHeapSize here at backend init
    // (OmniNativeBackendInitializer / SparkMemoryUtils); store it as the process-global limit
    // so SparkSpillConfig can compute the self-spill threshold (limit * pct). This sets the
    // spill DECISION threshold only — NOT a per-task allocation cap (Spark still owns that).
    omniruntime::mem::SetGlobalMemoryLimit(static_cast<int64_t>(jLimit));
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_memory_MemoryManager_getAllocatedMemoryNative(JNIEnv* env,
                                                                                                 jclass jcls)
{
    (void)env;
    (void)jcls;
    // Returns the observe-only process-global accounted bytes
    // (running sum of live per-task OmniTaskMemoryPool usedBytes_). Restores Java-side
    // visibility of omni's global usage; the C++ self-spill trigger reads the same counter.
    return static_cast<jlong>(omniruntime::mem::GetGlobalAccountedMemory());
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_memory_MemoryManager_memoryClearNative(JNIEnv* env, jclass jcls)
{
    (void)env;
    (void)jcls;
    // No-op: per-task pool lifecycle is owned by Spark's TaskResources (Gluten side).
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_memory_MemoryManager_memoryReclamationNative(JNIEnv* env, jclass jcls)
{
    (void)env;
    (void)jcls;
    // No-op: the legacy TLS ThreadMemoryTrace leak detector was deleted. Per-task
    // OmniTaskMemoryPool accounting + the OMNI_MEM_DEBUG mem_probe facility replace it.
    // The JNI symbol is retained because the Java-side MemoryManager harness references it.
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_VecBatch_newVectorBatchNative(JNIEnv* env, jclass jcls,
                                                                                        jlongArray jVectorAddresses,
                                                                                        jint rRowCount)
{
    // VecBatch is a non-owning shell. In particular, an OwnedSharedBatch
    // constructor failure leaves every mapping pin with the Java wrappers.
    jsize vecCount = env->GetArrayLength(jVectorAddresses);
    JNI_METHOD_START
    auto vecBatch = std::make_unique<VectorBatch>(rRowCount);
    if (vecCount == 0) {
        return reinterpret_cast<jlong>(vecBatch.release());
    }
    vecBatch->ResizeVectorCount(vecCount);
    jlong* vecAddresses = env->GetLongArrayElements(jVectorAddresses, nullptr);
    if (vecAddresses == nullptr) {
        vecBatch->ClearVectors();
        return 0;
    }
    for (int i = 0; i < vecCount; ++i) {
        vecBatch->SetVector(i, reinterpret_cast<BaseVector*>(vecAddresses[i]));
    }
    env->ReleaseLongArrayElements(jVectorAddresses, vecAddresses, JNI_ABORT);
    return reinterpret_cast<jlong>(vecBatch.release());
    JNI_METHOD_END(0)
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_VecBatch_freeVectorBatchNative(JNIEnv* env, jclass jcls,
                                                                                        jlong jVecBatchAddress)
{
    VectorBatch* vecBatch = reinterpret_cast<VectorBatch*>(jVecBatchAddress);
    vecBatch->ClearVectors();
    delete vecBatch;
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_DictionaryVec_getDictionaryNative(JNIEnv* env, jclass jcls,
                                                                                            jlong jNativeVector,
                                                                                            jint jDataTypeId)
{
    void* dictionaryAddr = nullptr;
    // Previously missing JNI_METHOD_START/END on this function meant any exception thrown below
    // (including from the callee's own null-pointer guards) unwound as a raw C++ exception across
    // the JNI boundary -- undefined behavior that reliably crashes the JVM with a native SIGSEGV
    // indistinguishable from a genuine wild-pointer read, instead of surfacing as a catchable Java
    // exception. This is a strong suspect for the StringView-dictionary shuffle-read crash tracked
    // in gluten's e55b3288/1f988970e: whatever native-side bug leaves the dictionary in a bad
    // state (e.g. under AQE shuffle-exchange reuse) would previously take the whole process down
    // with zero diagnostic info instead of throwing something debuggable.
    JNI_METHOD_START
    BaseVector* nativeVector = TransformVector(jNativeVector);
    // jDataTypeId was accepted by the Java declaration (DictionaryVec.java's
    // `getDictionaryNative(long, int)`) but silently dropped here -- this function's native and
    // Java signatures have never matched (Java (JI)J vs. this (J)J), which is itself undefined
    // behavior when the JVM invokes a native method through a function-pointer type built from
    // the Java-declared signature. Now that the arities match, use the parameter for a real
    // consistency check: if the caller's believed type disagrees with the vector's own type, that
    // is exactly the class of bug (stale/mismatched Vec wrapper for a native pointer) this crash
    // has been suspected of, and it's far better to say so than to let UnsafeGetDictionary
    // static_cast the vector to the wrong DictionaryContainer<T> specialization.
    auto actualTypeId = nativeVector->GetTypeId();
    auto javaTypeId = static_cast<omniruntime::type::DataTypeId>(jDataTypeId);
    // DictionaryVector historically stores a logical VARCHAR dictionary using the CHAR
    // physical container.  Java keeps the logical VARCHAR id on its Vec wrapper, so accept
    // only this well-defined storage alias.  In particular, StringView (26) must still match
    // exactly: allowing a broad "string family" conversion here would mask a stale native
    // pointer and could select the wrong DictionaryContainer specialization.
    bool varcharCharStorageAlias =
        (javaTypeId == omniruntime::type::OMNI_VARCHAR && actualTypeId == omniruntime::type::OMNI_CHAR) ||
        (javaTypeId == omniruntime::type::OMNI_CHAR && actualTypeId == omniruntime::type::OMNI_VARCHAR);
    if (UNLIKELY(actualTypeId != javaTypeId && !varcharCharStorageAlias)) {
        throw omniruntime::exception::OmniException(
            "GET_DICTIONARY_NATIVE_FAILED",
            "type mismatch getting dictionary address: Java believes dataTypeId=" + std::to_string(jDataTypeId) +
                " but native vector's actual typeId=" + std::to_string(static_cast<int32_t>(actualTypeId)));
    }
    dictionaryAddr = VectorHelper::UnsafeGetDictionary(nativeVector);
    if (UNLIKELY(dictionaryAddr == nullptr)) {
        throw omniruntime::exception::OmniException("GET_DICTIONARY_NATIVE_FAILED",
                                                    "return a null pointer when getting dictionary address");
    }
    JNI_METHOD_END(0)
    return reinterpret_cast<uintptr_t>(dictionaryAddr);
}

JNIEXPORT jint JNICALL Java_nova_hetu_omniruntime_vector_Vec_getVecEncodingNative(JNIEnv* env, jclass jcls,
                                                                                  jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    return nativeVector->GetEncoding();
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_VarcharVec_expandDataCapacity(JNIEnv* env, jclass jcls,
                                                                                        jlong jNativeVector,
                                                                                        jint jToCapacityInBytes)
{
    // The buffer growth reserves task-pool memory, and a denied reservation
    // must reach Java as an exception instead of terminating the executor.
    JNI_METHOD_START
    auto nativeVector = reinterpret_cast<Vector<LargeStringContainer<std::string_view>>*>(jNativeVector);
    char* newBuffAddress =
        omniruntime::vec::unsafe::UnsafeStringVector::ExpandStringBuffer(nativeVector, jToCapacityInBytes);
    return reinterpret_cast<uintptr_t>(reinterpret_cast<void*>(newBuffAddress));
    JNI_METHOD_END(0)
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_Vec_setNullFlagNative(JNIEnv* env, jclass jcls,
                                                                               jlong jNativeVector, jboolean jHasNull)
{
    JNI_METHOD_START
    BaseVector* nativeVector = TransformVector(jNativeVector);
    nativeVector->SetNullFlag(jHasNull);
    JNI_METHOD_END()
}

JNIEXPORT jboolean JNICALL Java_nova_hetu_omniruntime_vector_Vec_hasNullNative(JNIEnv* env, jclass jcls,
                                                                               jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    return nativeVector->HasNull();
}

JNIEXPORT jint JNICALL Java_nova_hetu_omniruntime_vector_ComplexVec_getComplexCapacityNative(JNIEnv* env, jclass jcls,
                                                                                             jlong jNativeVector,
                                                                                             jint jVecEncoding)
{
    return 0;
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_ComplexVec_newComplexVectorNative(
    JNIEnv* env, jclass jcls, jint jSize, jint jVectorEncodingId, jobjectArray jDataTypes, jlong nmmHandle)
{
    BaseVector* vector = nullptr;
    DataType* dataType = nullptr;
    JNI_METHOD_START
    jsize len = env->GetArrayLength(jDataTypes);
    if (len == 0) {
        throw omniruntime::exception::OmniException("INVALID_ARGUMENT", "DataType array is empty");
    }

    std::vector<std::shared_ptr<DataType>> children = DataTypeUtil::ConvertJavaDataTypesToCpp(env, jDataTypes);
    if (jVectorEncodingId == OMNI_ENCODING_MAP) {
        dataType = new MapType(children[0], children[1]);
    } else if (jVectorEncodingId == OMNI_ENCODING_ARRAY) {
        dataType = new ArrayType(children[0]);
    } else if (jVectorEncodingId == OMNI_ENCODING_STRUCT) {
        dataType = new RowType(children);
    } else {
        std::string omniExceptionInfo =
            "In function CreateVector, no such encoding type " + std::to_string(jVectorEncodingId);
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR", omniExceptionInfo);
    }

    vector = VectorHelper::CreateComplexVector(reinterpret_cast<omniruntime::mem::OmniTaskMemoryPool*>(nmmHandle),
                                               dataType, jSize);
    if (UNLIKELY(vector == nullptr)) {
        throw omniruntime::exception::OmniException("CREATE_COMPLEX_VECTOR_FAILED",
                                                    "return a null pointer when creating complex vector");
    }
    delete dataType;
    JNI_METHOD_END_WITH_COMPLEX_VECTOR(0, dataType, vector)
    return reinterpret_cast<uintptr_t>(reinterpret_cast<void*>(vector));
}

extern "C" JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_MapVec_getValuesAddrNative(JNIEnv* env,
                                                                                                jclass jlcls,
                                                                                                jlong jNativeVector)
{
    MapVector* nativeVector = reinterpret_cast<MapVector*>(jNativeVector);
    return reinterpret_cast<uintptr_t>(nativeVector->GetValueVector().get());
}

extern "C" JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_MapVec_getKeysAddrNative(JNIEnv* env, jclass jlcls,
                                                                                              jlong jNativeVector)
{
    MapVector* nativeVector = reinterpret_cast<MapVector*>(jNativeVector);
    return reinterpret_cast<uintptr_t>(nativeVector->GetKeyVector().get());
}

extern "C" JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_MapVec_getOffsetNative(JNIEnv* env, jclass jlcls,
                                                                                            jlong jNativeVector,
                                                                                            jlong rowId)
{
    MapVector* nativeVector = reinterpret_cast<MapVector*>(jNativeVector);

    return nativeVector->GetOffset(rowId);
}

extern "C" JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_MapVec_getSizeNative(JNIEnv* env, jclass jlcls,
                                                                                          jlong jNativeVector,
                                                                                          jlong rowId)
{
    MapVector* nativeVector = reinterpret_cast<MapVector*>(jNativeVector);
    return nativeVector->GetSize(rowId);
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_StructVec_setChildNative(JNIEnv* env, jclass jcls,
                                                                                  jlong rowVecAddr, jint index,
                                                                                  jlong vecAddr)
{
    auto rowVec = reinterpret_cast<RowVector*>(rowVecAddr);
    auto vec = reinterpret_cast<BaseVector*>(vecAddr);
    rowVec->Set(index, vec);
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_MapVec_AddKeysNative(JNIEnv* env, jclass jcls,
                                                                              jlong mapVecAddr, jlong keysAddr)
{
    auto mapVec = reinterpret_cast<MapVector*>(mapVecAddr);
    auto keys = reinterpret_cast<BaseVector*>(keysAddr);
    mapVec->AddKeys(keys);
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_MapVec_AddValuesNative(JNIEnv* env, jclass jcls,
                                                                                jlong mapVecAddr, jlong valuesAddr)
{
    auto mapVec = reinterpret_cast<MapVector*>(mapVecAddr);
    auto values = reinterpret_cast<BaseVector*>(valuesAddr);
    mapVec->AddValues(values);
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_MapVec_AddOffsetsNative(JNIEnv* env, jclass jcls,
                                                                                 jlong mapVecAddr,
                                                                                 jintArray offsetsAddr)
{
    auto mapVec = reinterpret_cast<MapVector*>(mapVecAddr);
    jsize length = env->GetArrayLength(offsetsAddr);
    jint* elements = env->GetIntArrayElements(offsetsAddr, nullptr);
    for (jsize i = 0; i < length; i++) {
        mapVec->SetOffset(i, elements[i]);
    }
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_ComplexVec_newEmptyComplexVectorNative(
    JNIEnv* env, jclass jcls, jint jSize, jint jVectorEncodingId, jobjectArray jDataTypes, jlong nmmHandle)
{
    BaseVector* vector = nullptr;
    DataType* dataType = nullptr;
    JNI_METHOD_START
    jsize len = env->GetArrayLength(jDataTypes);
    if (len == 0) {
        throw omniruntime::exception::OmniException("INVALID_ARGUMENT", "DataType array is empty");
    }

    std::vector<std::shared_ptr<DataType>> children = DataTypeUtil::ConvertJavaDataTypesToCpp(env, jDataTypes);
    if (jVectorEncodingId == OMNI_ENCODING_MAP) {
        dataType = new MapType(children[0], children[1]);
    } else if (jVectorEncodingId == OMNI_ENCODING_ARRAY) {
        dataType = new ArrayType(children[0]);
    } else if (jVectorEncodingId == OMNI_ENCODING_STRUCT) {
        dataType = new RowType(children);
    } else {
        std::string omniExceptionInfo =
            "In function CreateVector, no such encoding type " + std::to_string(jVectorEncodingId);
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR", omniExceptionInfo);
    }

    vector = VectorHelper::CreateEmptyComplexVector(reinterpret_cast<omniruntime::mem::OmniTaskMemoryPool*>(nmmHandle),
                                                    dataType, jSize);
    if (UNLIKELY(vector == nullptr)) {
        throw omniruntime::exception::OmniException("CREATE_COMPLEX_VECTOR_FAILED",
                                                    "return a null pointer when creating complex vector");
    }
    delete dataType;
    JNI_METHOD_END_WITH_COMPLEX_VECTOR(0, dataType, vector)
    return reinterpret_cast<uintptr_t>(reinterpret_cast<void*>(vector));
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_StructVec_getChildAddrNative(JNIEnv* env, jclass jcls,
                                                                                       jlong jNativeVector, jint index)
{
    RowVector* nativeVector = reinterpret_cast<RowVector*>(jNativeVector);
    return reinterpret_cast<uintptr_t>(nativeVector->ChildAt(index).get());
}

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_StructVec_addChildNative(JNIEnv* env, jclass jcls,
                                                                                  jlong jNativeVector,
                                                                                  jlong addedVecAddr)
{
    auto rowVec = reinterpret_cast<RowVector*>(jNativeVector);
    auto addedVec = reinterpret_cast<BaseVector*>(addedVecAddr);
    rowVec->AddChild(addedVec);
}

static void LoadDataTypeCls(JNIEnv* env)
{
    if (dataTypeCls == nullptr) {
        dataTypeCls = CreateGlobalClassRef(env, "nova/hetu/omniruntime/type/DataType");
        createMethodId = env->GetStaticMethodID(dataTypeCls, "create", "(I)Lnova/hetu/omniruntime/type/DataType;");

        structDataTypeCls = CreateGlobalClassRef(env, "nova/hetu/omniruntime/type/StructDataType");
        structDataTypeInitMethodId =
            env->GetMethodID(structDataTypeCls, "<init>", "([Lnova/hetu/omniruntime/type/DataType;)V");

        mapDataTypeCls = CreateGlobalClassRef(env, "nova/hetu/omniruntime/type/MapDataType");
        mapDataTypeInitMethodId = env->GetMethodID(
            mapDataTypeCls, "<init>", "(Lnova/hetu/omniruntime/type/DataType;Lnova/hetu/omniruntime/type/DataType;)V");

        arrayDataTypeCls = CreateGlobalClassRef(env, "nova/hetu/omniruntime/type/ArrayDataType");
        arrayDataTypeInitMethodId =
            env->GetMethodID(arrayDataTypeCls, "<init>", "(Lnova/hetu/omniruntime/type/DataType;)V");

        decimal64DataTypeCls = CreateGlobalClassRef(env, "nova/hetu/omniruntime/type/Decimal64DataType");
        decimal64DataTypeInitMethodId = env->GetMethodID(decimal64DataTypeCls, "<init>", "(II)V");

        decimal128DataTypeCls = CreateGlobalClassRef(env, "nova/hetu/omniruntime/type/Decimal128DataType");
        decimal128DataTypeInitMethodId = env->GetMethodID(decimal128DataTypeCls, "<init>", "(II)V");
    }
}

static jobject GetDataType(JNIEnv* env, BaseVector* vec)
{
    if (UNLIKELY(vec == nullptr)) {
        throw omniruntime::exception::OmniException("GET_DATA_TYPE_FAILED", "GetDataType received null vector");
    }
    auto id = vec->GetTypeId();
    switch (id) {
        case OMNI_ROW: {
            auto row = static_cast<RowVector*>(vec);
            const jint n = static_cast<jint>(row->ChildSize());
            jobjectArray children = env->NewObjectArray(n, dataTypeCls, nullptr);

            for (jint i = 0; i < n; ++i) {
                BaseVector* child = row->ChildAt(i).get();
                jobject childType = GetDataType(env, child);
                env->SetObjectArrayElement(children, i, childType);
                env->DeleteLocalRef(childType);
            }

            jobject rowType = env->NewObject(structDataTypeCls, structDataTypeInitMethodId, children);
            env->DeleteLocalRef(children);
            return rowType;
        }
        case OMNI_MAP: {
            auto mapVec = reinterpret_cast<MapVector*>(vec);
            jobject keyType = GetDataType(env, mapVec->GetKeyVector().get());
            jobject valueType = GetDataType(env, mapVec->GetValueVector().get());
            jobject mapType = env->NewObject(mapDataTypeCls, mapDataTypeInitMethodId, keyType, valueType);
            env->DeleteLocalRef(keyType);
            env->DeleteLocalRef(valueType);
            return mapType;
        }
        case OMNI_ARRAY: {
            auto arrayVec = reinterpret_cast<ArrayVector*>(vec);
            BaseVector* elementVec = arrayVec->GetElementVector().get();
            jobject elementType = GetDataType(env, elementVec);

            jobject arrayType = env->NewObject(arrayDataTypeCls, arrayDataTypeInitMethodId, elementType);
            env->DeleteLocalRef(elementType);
            return arrayType;
        }
        case OMNI_DECIMAL128: {
            auto dt = vec->GetDataType();
            if (dt != nullptr) {
                auto* decType = static_cast<omniruntime::type::Decimal128DataType*>(dt.get());
                return env->NewObject(decimal128DataTypeCls, decimal128DataTypeInitMethodId,
                                      (jint)decType->GetPrecision(), (jint)decType->GetScale());
            }
            return env->CallStaticObjectMethod(dataTypeCls, createMethodId, (jint)id);
        }
        case OMNI_DECIMAL64: {
            auto dt = vec->GetDataType();
            if (dt != nullptr) {
                auto* decType = static_cast<omniruntime::type::Decimal64DataType*>(dt.get());
                return env->NewObject(decimal64DataTypeCls, decimal64DataTypeInitMethodId,
                                      (jint)decType->GetPrecision(), (jint)decType->GetScale());
            }
            return env->CallStaticObjectMethod(dataTypeCls, createMethodId, (jint)id);
        }
        default: {
            jobject flatType = env->CallStaticObjectMethod(dataTypeCls, createMethodId, (jint)id);
            return flatType;
        }
    }
}

JNIEXPORT jobject JNICALL Java_nova_hetu_omniruntime_vector_ComplexVec_getComplexDataTypeNative(JNIEnv* env,
                                                                                                jclass jcls,
                                                                                                jlong jNativeVector)
{
    // create java DataType
    std::call_once(loadDataTypeClsFlag, LoadDataTypeCls, env);

    auto vec = reinterpret_cast<BaseVector*>(jNativeVector);
    jobject dataType = GetDataType(env, vec);
    return dataType;
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_MapVec_setSizeByIndexNative(JNIEnv* env, jclass jcls,
                                                                                      jlong jNativeVector, jint index,
                                                                                      jint size)
{
    MapVector* nativeVector = reinterpret_cast<MapVector*>(jNativeVector);
    nativeVector->SetSize(index, size);
    return 0;
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_ArrayVec_setSizeByIndexNative(JNIEnv* env, jclass jcls,
                                                                                        jlong jNativeVector, jint index,
                                                                                        jint size)
{
    ArrayVector* nativeVector = reinterpret_cast<ArrayVector*>(jNativeVector);
    nativeVector->SetSize(index, size);
    return 0;
}

extern "C" JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_ArrayVec_getElementsAddrNative(JNIEnv* env,
                                                                                                    jclass jcls,
                                                                                                    jlong jNativeVector)
{
    ArrayVector* nativeVector = reinterpret_cast<ArrayVector*>(jNativeVector);
    return reinterpret_cast<uintptr_t>(nativeVector->GetElementVector().get());
}

extern "C" JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_ArrayVec_getOffsetNative(JNIEnv* env, jclass jcls,
                                                                                              jlong jNativeVector,
                                                                                              jlong rowId)
{
    ArrayVector* nativeVector = reinterpret_cast<ArrayVector*>(jNativeVector);
    return nativeVector->GetOffset(rowId);
}

extern "C" JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_ArrayVec_getSizeNative(JNIEnv* env, jclass jcls,
                                                                                            jlong jNativeVector,
                                                                                            jlong rowId)
{
    ArrayVector* nativeVector = reinterpret_cast<ArrayVector*>(jNativeVector);
    return nativeVector->GetSize(rowId);
}

extern "C" JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_ArrayVec_addElementsNative(JNIEnv* env, jclass jcls,
                                                                                               jlong arrayVecAddr,
                                                                                               jlong elementsAddr)
{
    auto arrayVec = reinterpret_cast<ArrayVector*>(arrayVecAddr);
    auto elements = reinterpret_cast<BaseVector*>(elementsAddr);
    arrayVec->SetElementVectorFromRaw(elements);
}

extern "C" JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_vector_ArrayVec_addOffsetsNative(JNIEnv* env, jclass jcls,
                                                                                              jlong arrayVecAddr,
                                                                                              jintArray offsetsAddr)
{
    auto arrayVec = reinterpret_cast<ArrayVector*>(arrayVecAddr);
    jsize length = env->GetArrayLength(offsetsAddr);
    jint* elements = env->GetIntArrayElements(offsetsAddr, nullptr);
    for (jsize i = 0; i < length; i++) {
        arrayVec->SetOffset(i, elements[i]);
    }
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_vector_ConstVec_getConstValueAsLongNative(JNIEnv* env, jclass jcls,
                                                                                             jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    switch (nativeVector->GetTypeId()) {
        case omniruntime::type::OMNI_BYTE:
            return static_cast<jlong>(reinterpret_cast<ConstVector<int8_t>*>(nativeVector)->GetConstValue());
        case omniruntime::type::OMNI_SHORT:
            return static_cast<jlong>(reinterpret_cast<ConstVector<int16_t>*>(nativeVector)->GetConstValue());
        case omniruntime::type::OMNI_INT:
        case omniruntime::type::OMNI_DATE32:
            return static_cast<jlong>(reinterpret_cast<ConstVector<int32_t>*>(nativeVector)->GetConstValue());
        case omniruntime::type::OMNI_LONG:
        case omniruntime::type::OMNI_TIMESTAMP:
        case omniruntime::type::OMNI_DATE64:
        case omniruntime::type::OMNI_DECIMAL64:
            return static_cast<jlong>(reinterpret_cast<ConstVector<int64_t>*>(nativeVector)->GetConstValue());
        case omniruntime::type::OMNI_BOOLEAN:
            return static_cast<jlong>(reinterpret_cast<ConstVector<bool>*>(nativeVector)->GetConstValue() ? 1 : 0);
        case omniruntime::type::OMNI_FLOAT: {
            float val = reinterpret_cast<ConstVector<float>*>(nativeVector)->GetConstValue();
            int32_t bits;
            memcpy(&bits, &val, sizeof(bits));
            return static_cast<jlong>(bits);
        }
        case omniruntime::type::OMNI_DOUBLE: {
            double val = reinterpret_cast<ConstVector<double>*>(nativeVector)->GetConstValue();
            int64_t bits;
            memcpy(&bits, &val, sizeof(bits));
            return static_cast<jlong>(bits);
        }
        default:
            return 0;
    }
}

JNIEXPORT jbyteArray JNICALL Java_nova_hetu_omniruntime_vector_ConstVec_getConstValueAsBytesNative(JNIEnv* env,
                                                                                                   jclass jcls,
                                                                                                   jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    // ConstVector for VARCHAR/CHAR is instantiated as ConstVector<std::string_view>,
    // NOT ConstVector<std::string>. They have different memory layouts!
    auto sv = reinterpret_cast<ConstVector<std::string_view>*>(nativeVector)->GetConstValue();
    jbyteArray result = env->NewByteArray(static_cast<jsize>(sv.size()));
    env->SetByteArrayRegion(result, 0, static_cast<jsize>(sv.size()), reinterpret_cast<const jbyte*>(sv.data()));
    return result;
}

JNIEXPORT jbyteArray JNICALL
Java_nova_hetu_omniruntime_vector_ConstVec_getConstDecimal128BytesNative(JNIEnv* env, jclass jcls, jlong jNativeVector)
{
    BaseVector* nativeVector = TransformVector(jNativeVector);
    auto val = reinterpret_cast<ConstVector<Decimal128>*>(nativeVector)->GetConstValue();
    jbyteArray result = env->NewByteArray(16);
    env->SetByteArrayRegion(result, 0, 16, reinterpret_cast<const jbyte*>(&val));
    return result;
}
