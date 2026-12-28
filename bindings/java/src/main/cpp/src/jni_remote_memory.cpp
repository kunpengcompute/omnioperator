#include <cstdio>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include "jni_common_def.h"
#include "memory/remote_memory/ordinary_remote_allocator.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/shared_memory.h"
#include "memory/ub_policy.h"
#include "operator/spill/shared_vector_batch.h"

namespace {
constexpr const char* kUnavailableEx =
    "nova/hetu/omniruntime/memory/RemoteMemoryManager$SharedMemoryUnavailableException";
constexpr const char* kCleanupEx = "nova/hetu/omniruntime/memory/RemoteMemoryManager$SharedMemoryCleanupException";
constexpr const char* kRuntimeEx = "nova/hetu/omniruntime/utils/OmniRuntimeException";

template <typename T>
class LocalRef {
public:
    LocalRef(JNIEnv* env, T ref) noexcept : env_(env), ref_(ref) {}
    ~LocalRef()
    {
        reset();
    }
    LocalRef(const LocalRef&) = delete;
    LocalRef& operator=(const LocalRef&) = delete;
    explicit operator bool() const noexcept
    {
        return ref_ != nullptr;
    }
    T get() const noexcept
    {
        return ref_;
    }
    void reset(T ref = nullptr) noexcept
    {
        if (ref_)
            env_->DeleteLocalRef(ref_);
        ref_ = ref;
    }
    T release() noexcept
    {
        return std::exchange(ref_, nullptr);
    }

private:
    JNIEnv* env_;
    T ref_;
};

struct UtfChars {
    JNIEnv* env;
    jstring str;
    const char* chars;
    UtfChars(JNIEnv* e, jstring s) : env(e), str(s), chars(e->GetStringUTFChars(s, nullptr)) {}
    ~UtfChars()
    {
        if (chars)
            env->ReleaseStringUTFChars(str, chars);
    }
    UtfChars(const UtfChars&) = delete;
    UtfChars& operator=(const UtfChars&) = delete;
};

std::string Name(JNIEnv* env, jstring value)
{
    if (!value)
        throw std::invalid_argument("Null shared-memory name");
    UtfChars utf(env, value);
    if (!utf.chars)
        throw std::runtime_error("Cannot read shared-memory name");
    std::string name(utf.chars);
    if (name.empty())
        throw std::invalid_argument("Empty shared-memory name");
    return name;
}

template <typename T, typename Array, typename Read>
std::vector<T> Values(JNIEnv* env, Array array, Read read)
{
    if (!array)
        throw std::invalid_argument("Null shared batch array");
    std::vector<T> result(static_cast<size_t>(env->GetArrayLength(array)));
    if (!result.empty())
        read(array, static_cast<jsize>(result.size()), result.data());
    if (env->ExceptionCheck())
        throw std::runtime_error("Cannot read shared batch array");
    return result;
}

std::vector<int> Types(JNIEnv* env, jintArray array)
{
    auto values =
        Values<jint>(env, array, [env](jintArray a, jsize n, jint* data) { env->GetIntArrayRegion(a, 0, n, data); });
    return {values.begin(), values.end()};
}

// Validate the entire schema before checking capacities so an invalid later column
// never turns a data error into a recoverable publication failure.
void CheckTypes(const std::vector<int>& types)
{
    using namespace omniruntime::type;
    if (types.empty() || types.size() > INT32_MAX)
        throw std::invalid_argument("Invalid shared schema width");
    for (int id : types) {
        switch (id) {
            case OMNI_BYTE:
            case OMNI_BOOLEAN:
            case OMNI_SHORT:
            case OMNI_INT:
            case OMNI_LONG:
            case OMNI_FLOAT:
            case OMNI_DOUBLE:
            case OMNI_DATE32:
            case OMNI_DATE64:
            case OMNI_TIMESTAMP:
            case OMNI_DECIMAL64:
            case OMNI_DECIMAL128:
            case OMNI_VARCHAR:
            case OMNI_CHAR:
            case OMNI_VARBINARY:
                break;
            default:
                throw std::invalid_argument("Unsupported shared VectorBatch type " + std::to_string(id));
        }
    }
}

template <omniruntime::type::DataTypeId Id>
bool FitsJavaBuffer(uint64_t rows)
{
    using T = typename omniruntime::type::NativeType<Id>::type;
    if constexpr (std::is_same_v<T, std::string_view>)
        return rows < INT32_MAX / sizeof(int32_t);
    return rows <= INT32_MAX / sizeof(T);
}

void CheckJavaBuffers(const std::vector<int>& types, uint64_t rows)
{
    using namespace omniruntime::type;
    if (rows > INT32_MAX - 64)
        throw omniruntime::mem::SharedMemoryCapacityExceeded("Shared row limit exceeded");
    for (int id : types) {
        if (!DYNAMIC_TYPE_DISPATCH(FitsJavaBuffer, id, rows)) {
            throw omniruntime::mem::SharedMemoryCapacityExceeded("Shared column exceeds Java buffer capacity");
        }
    }
}

void DeleteOwnedView(omniruntime::vec::VectorBatch* batch)
{
    if (!batch)
        return;
    for (int col = 0; col < batch->GetVectorCount(); ++col)
        delete batch->Get(col);
    batch->ClearVectors();
    delete batch;
}

jlong CheckedJlong(uint64_t value, const char* metric)
{
    if (value > static_cast<uint64_t>(std::numeric_limits<jlong>::max())) {
        throw std::overflow_error(std::string(metric) + " exceeds Java long");
    }
    return static_cast<jlong>(value);
}

uint64_t RequirePositive(jlong value, const char* message)
{
    if (value <= 0)
        throw std::invalid_argument(message);
    return static_cast<uint64_t>(value);
}

void ThrowRuntimeException(JNIEnv* env, const char* message)
{
    LocalRef<jclass> local(env, omniRuntimeExceptionClass ? nullptr : env->FindClass(kRuntimeEx));
    jclass type = omniRuntimeExceptionClass ? omniRuntimeExceptionClass : local.get();
    if (type)
        env->ThrowNew(type, message);
    else if (!env->ExceptionCheck())
        std::fprintf(stderr, "JNI could not resolve OmniRuntimeException: %s\n", message);
}

void ThrowByClass(JNIEnv* env, const char* className, const char* message)
{
    LocalRef<jclass> type(env, env->FindClass(className));
    if (type)
        env->ThrowNew(type.get(), message);
    else if (!env->ExceptionCheck())
        ThrowRuntimeException(env, message);
}

void Fail(JNIEnv* env, const std::exception& failure)
{
    using namespace omniruntime::mem;
    if (dynamic_cast<const SharedMemoryCleanupError*>(&failure) == nullptr) {
        if (env->ExceptionCheck())
            return;
        if (dynamic_cast<const SharedMemoryUnavailable*>(&failure) != nullptr ||
            dynamic_cast<const SharedMemoryCapacityExceeded*>(&failure) != nullptr) {
            ThrowByClass(env, kUnavailableEx, failure.what());
        } else {
            ThrowRuntimeException(env, failure.what());
        }
        return;
    }

    // Temporarily clear any JVM exception so cleanup failure class lookup/creation can run.
    LocalRef<jthrowable> original(env, env->ExceptionOccurred());
    if (original)
        env->ExceptionClear();
    if (!original) {
        ThrowByClass(env, kCleanupEx, failure.what());
        return;
    }
    LocalRef<jclass> type(env, env->FindClass(kCleanupEx));
    auto ctor = type ? env->GetMethodID(type.get(), "<init>", "(Ljava/lang/String;Ljava/lang/Throwable;)V") : nullptr;
    if (ctor) {
        LocalRef<jstring> msg(env, env->NewStringUTF(failure.what()));
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
            msg.reset(); // Java constructor supplies a constant fallback message.
        }
        jvalue args[2]{};
        args[0].l = msg.get();
        args[1].l = original.get();
        LocalRef<jthrowable> combined(env, static_cast<jthrowable>(env->NewObjectA(type.get(), ctor, args)));
        if (combined && !env->ExceptionCheck() && env->Throw(combined.get()) == JNI_OK)
            return;
    }
    // Keep the original throwable and retryable native cleanup record when wrapper creation fails.
    std::fprintf(stderr, "JNI could not report shared-memory cleanup failure: %s\n", failure.what());
    if (env->ExceptionCheck())
        env->ExceptionClear();
    env->Throw(original.get());
}

template <typename R = void, typename Fn>
auto JniTry(JNIEnv* env, Fn&& fn)
{
    using Ret = std::conditional_t<std::is_void_v<R>, decltype(fn()), R>;
    try {
        if constexpr (std::is_void_v<Ret>)
            fn();
        else
            return static_cast<Ret>(fn());
    } catch (const std::exception& failure) {
        Fail(env, failure);
        if constexpr (!std::is_void_v<Ret>)
            return Ret{};
    }
}

template <typename Fn>
jboolean JniBool(JNIEnv* env, Fn&& fn)
{
    return JniTry<jboolean>(env, std::forward<Fn>(fn));
}

template <typename Getter>
jlong JniMetric(JNIEnv* env, Getter&& getter, const char* metric)
{
    return JniTry(env, [&] { return CheckedJlong(static_cast<uint64_t>(getter()), metric); });
}

jboolean JniNamedBool(JNIEnv* env, jstring name, bool (*fn)(const std::string&))
{
    return JniBool(env, [&] { return fn(Name(env, name)); });
}

// Retain producer name in native scope until all JVM allocations succeed.
jobjectArray SerializeNamedForJava(JNIEnv* env, jlongArray batches, jintArray types, jintArray encodings,
                                   jlong maxMappedBytes, bool nonCache)
{
    using namespace omniruntime;
    std::string name;
    try {
        const size_t limit =
            static_cast<size_t>(RequirePositive(maxMappedBytes, "Shared mapped-byte budget must be positive"));
        const auto typeIds = Types(env, types);
        CheckTypes(typeIds);
        const auto encodingIds = Types(env, encodings);
        if (encodingIds.size() != typeIds.size())
            throw std::invalid_argument("Shared encoding width mismatch");
        for (int code : encodingIds) {
            if (code != vec::OMNI_FLAT && code != vec::OMNI_DICTIONARY && code != vec::OMNI_ENCODING_CONST) {
                throw std::invalid_argument("Invalid shared input encoding");
            }
        }
        auto addresses = Values<jlong>(
            env, batches, [env](jlongArray a, jsize n, jlong* data) { env->GetLongArrayRegion(a, 0, n, data); });
        std::vector<vec::VectorBatch*> inputs;
        inputs.reserve(addresses.size());
        uint64_t rows = 0;
        for (auto address : addresses) {
            if (address == 0)
                throw std::invalid_argument("Null native input batch");
            auto* input = reinterpret_cast<vec::VectorBatch*>(address);
            if (input->GetRowCount() < 0)
                throw std::invalid_argument("Negative shared input rows");
            rows += input->GetRowCount();
            inputs.push_back(input);
        }
        CheckJavaBuffers(typeIds, rows);
        auto descriptor =
            vec::VectorBatchShMemSerde().SerializeWithMode(inputs, typeIds, encodingIds, limit, &name, nonCache);
        // Zero-row input publishes nothing; preserve empty ["", ""] without cleanup debt.
        if (name.empty() && (rows != 0 || !descriptor.empty())) {
            throw mem::SharedMemoryCleanupError("Missing shared-memory producer name");
        }
        LocalRef<jstring> json(env, env->NewStringUTF(descriptor.c_str()));
        if (!json || env->ExceptionCheck())
            throw std::runtime_error("Cannot return shared descriptor");
        LocalRef<jclass> stringClass(env, env->FindClass("java/lang/String"));
        if (!stringClass)
            throw std::runtime_error("Cannot resolve shared descriptor array class");
        LocalRef<jobjectArray> result(env, env->NewObjectArray(2, stringClass.get(), nullptr));
        if (!result || env->ExceptionCheck())
            throw std::runtime_error("Cannot allocate named shared descriptor");
        LocalRef<jstring> javaName(env, env->NewStringUTF(name.c_str()));
        if (!javaName || env->ExceptionCheck())
            throw std::runtime_error("Cannot return shared-memory name");
        env->SetObjectArrayElement(result.get(), 0, javaName.get());
        if (!env->ExceptionCheck())
            env->SetObjectArrayElement(result.get(), 1, json.get());
        if (env->ExceptionCheck())
            throw std::runtime_error("Cannot populate named shared descriptor");
        return result.release();
    } catch (const std::exception& failure) {
        if (!name.empty()) {
            try {
                mem::CleanupUnpublishedSharedMemory(name);
            } catch (const std::exception& cleanup) {
                Fail(env, cleanup);
                return nullptr;
            }
        }
        Fail(env, failure);
        return nullptr;
    }
}
} // namespace

#define RMM_JNI(ret, fn) JNIEXPORT ret JNICALL Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_##fn
#define SERDE_JNI(ret, fn) JNIEXPORT ret JNICALL Java_nova_hetu_omniruntime_utils_VectorBatchSerDeUtil_##fn

using namespace omniruntime;
extern "C" {
// Capability, shutdown & pending cleanup
RMM_JNI(jboolean, isRemoteMemorySupported)(JNIEnv*, jclass)
{
    return mem::UbBackendCompiled() ? JNI_TRUE : JNI_FALSE;
}
RMM_JNI(jboolean, needsShutdownOnExitNative)(JNIEnv*, jclass)
{
    return mem::NeedsRemoteMemoryShutdownOnExit() ? JNI_TRUE : JNI_FALSE;
}
RMM_JNI(jlong, getPendingSharedMemoryCleanupBytes)(JNIEnv* env, jclass)
{
    return JniMetric(env, mem::PendingSharedMemoryCleanupBytes, "Pending shared-memory cleanup");
}
RMM_JNI(jboolean, retryPendingSharedMemoryCleanup)(JNIEnv* env, jclass)
{
    return JniBool(env, mem::RetryPendingSharedMemoryCleanup);
}
RMM_JNI(jboolean, releaseUnpublishedSharedMemory)(JNIEnv* env, jclass, jstring name)
{
    return JniNamedBool(env, name, mem::ReleaseUnpublishedSharedMemory);
}

// Pool configuration & telemetry
RMM_JNI(void, configureTaskUbPool)(JNIEnv* env, jclass, jlong bytes)
{
    JniTry(env, [&] { mem::ConfigureTaskUbPool(RequirePositive(bytes, "Task UB pool size must be positive")); });
}
RMM_JNI(jstring, getRemoteMemoryStatsSummary)(JNIEnv* env, jclass)
{
    return JniTry(env, [&] { return env->NewStringUTF(mem::FormatRemoteLeaseStatsSummary().c_str()); });
}
RMM_JNI(jlong, getBorrowedMemory)(JNIEnv* env, jclass)
{
    return JniMetric(env, mem::GetRemoteSpillBorrowed, "Borrowed UB memory");
}
RMM_JNI(jlong, getOrdinaryBorrowedMemory)(JNIEnv* env, jclass)
{
    return JniMetric(env, mem::GetOrdinaryLeaseBorrowed, "Ordinary borrowed UB memory");
}
RMM_JNI(jlong, getOrdinaryLiveMemory)(JNIEnv* env, jclass)
{
    return JniMetric(env, mem::GetOrdinaryRemoteLiveBytes, "Ordinary live UB memory");
}

// Named shared-memory object lifecycle
RMM_JNI(jstring, allocateSharedMemory)(JNIEnv* env, jclass, jlong bytes)
{
    return JniTry(env, [&]() -> jstring {
        const auto name = mem::AllocateSharedMemory(
            static_cast<size_t>(RequirePositive(bytes, "Shared allocation must be positive")));
        auto result = env->NewStringUTF(name.c_str());
        if (!result || env->ExceptionCheck()) {
            mem::CleanupUnpublishedSharedMemory(name);
            return nullptr;
        }
        return result;
    });
}
RMM_JNI(jboolean, unmapSharedMemory)(JNIEnv* env, jclass, jstring name)
{
    return JniNamedBool(env, name, mem::UnmapSharedMemory);
}
RMM_JNI(jboolean, releaseSharedMemory)(JNIEnv* env, jclass, jstring name)
{
    return JniNamedBool(env, name, mem::ReleaseSharedMemory);
}
RMM_JNI(jboolean, shutdownUbsMemForExit)(JNIEnv* env, jclass)
{
    return JniBool(env, mem::ShutdownRemoteMemoryForExit);
}

// Shared VectorBatch serialization & views
SERDE_JNI(jobjectArray, serializeNamedNative)
(JNIEnv* env, jclass, jlongArray batches, jintArray types, jintArray encodings, jlong maxBytes)
{
    return SerializeNamedForJava(env, batches, types, encodings, maxBytes, false);
}
SERDE_JNI(jobjectArray, serializeNamedNonCacheNative)
(JNIEnv* env, jclass, jlongArray batches, jintArray types, jintArray encodings, jlong maxBytes)
{
    return SerializeNamedForJava(env, batches, types, encodings, maxBytes, true);
}

SERDE_JNI(jlong, createNativeViewNative)(JNIEnv* env, jclass, jlong address)
{
    return JniTry(env, [&] {
        if (address == 0)
            throw std::invalid_argument("Null shared batch");
        auto result = vec::CopyOrPinBroadcastBatch(reinterpret_cast<vec::VectorBatch*>(address), nullptr);
        return reinterpret_cast<jlong>(result.release());
    });
}

SERDE_JNI(void, freeNativeViewNative)(JNIEnv* env, jclass, jlong address)
{
    JniTry(env, [&] { DeleteOwnedView(reinterpret_cast<vec::VectorBatch*>(address)); });
}

SERDE_JNI(jlongArray, deserializeNative)
(JNIEnv* env, jclass, jstring name, jlong rows, jintArray types, jlong bytes, jboolean direct)
{
    return JniTry(env, [&]() -> jlongArray {
        if (rows <= 0 || rows > INT32_MAX || bytes <= 0)
            throw std::invalid_argument("Invalid shared batch dimensions");
        const auto typeIds = Types(env, types);
        CheckTypes(typeIds);
        CheckJavaBuffers(typeIds, rows);
        vec::VectorBatchShMemSerde serde;
        auto view = direct ? serde.Deserialize(Name(env, name), rows, typeIds, bytes) :
                             serde.DeserializeSnapshot(Name(env, name), rows, typeIds, bytes);
        std::unique_ptr<vec::VectorBatch, decltype(&DeleteOwnedView)> batch(view.release(), DeleteOwnedView);
        std::vector<jlong> addresses;
        addresses.reserve(batch->GetVectorCount());
        for (int col = 0; col < batch->GetVectorCount(); ++col) {
            addresses.push_back(reinterpret_cast<jlong>(batch->Get(col)));
        }
        LocalRef<jlongArray> result(env, env->NewLongArray(static_cast<jsize>(addresses.size())));
        if (!result)
            throw std::runtime_error("Cannot allocate shared vector addresses");
        env->SetLongArrayRegion(result.get(), 0, static_cast<jsize>(addresses.size()), addresses.data());
        if (env->ExceptionCheck())
            throw std::runtime_error("Cannot return shared vector addresses");
        batch->ClearVectors(); // Ownership passes to the Java wrappers.
        return result.release();
    });
}

SERDE_JNI(void, freeVectorsNative)(JNIEnv* env, jclass, jlongArray vectors, jint start)
{
    // Save and clear any pending JVM exception before calling JNI array functions.
    LocalRef<jthrowable> first(env, env->ExceptionOccurred());
    if (first)
        env->ExceptionClear();
    try {
        if (!vectors)
            throw std::invalid_argument("Null vector array");
        const jsize count = env->GetArrayLength(vectors);
        if (start < 0 || start > count)
            throw std::invalid_argument("Invalid vector range");
        // Cleanup after wrapper allocation failure must not allocate another C++ array.
        for (jsize col = start; col < count; ++col) {
            jlong address = 0;
            env->GetLongArrayRegion(vectors, col, 1, &address);
            if (env->ExceptionCheck()) {
                LocalRef<jthrowable> failure(env, env->ExceptionOccurred());
                env->ExceptionClear();
                if (!first)
                    first.reset(failure.release());
                // One bounded retry for this slot, then continue cleanup of remaining slots.
                env->GetLongArrayRegion(vectors, col, 1, &address);
                if (env->ExceptionCheck()) {
                    env->ExceptionClear();
                    continue;
                }
            }
            delete reinterpret_cast<vec::BaseVector*>(address);
        }
        if (first)
            env->Throw(first.get());
    } catch (const std::exception& failure) {
        if (first) {
            if (env->ExceptionCheck())
                env->ExceptionClear();
            env->Throw(first.get());
            return;
        }
        Fail(env, failure);
    }
}

JNIEXPORT jobjectArray JNICALL Java_nova_hetu_omniruntime_utils_TopologyUtil_hostsNative(JNIEnv* env, jclass)
{
    return JniTry(env, [&]() -> jobjectArray {
        const auto hosts = mem::RemoteMemoryTopology();
        LocalRef<jclass> stringClass(env, env->FindClass("java/lang/String"));
        if (!stringClass)
            return nullptr;
        LocalRef<jobjectArray> result(
            env, env->NewObjectArray(static_cast<jsize>(hosts.size()), stringClass.get(), nullptr));
        if (!result)
            return nullptr;
        for (size_t i = 0; i < hosts.size(); ++i) {
            LocalRef<jstring> value(env, env->NewStringUTF(hosts[i].c_str()));
            if (!value)
                return nullptr;
            env->SetObjectArrayElement(result.get(), static_cast<jsize>(i), value.get());
            if (env->ExceptionCheck())
                return nullptr;
        }
        return result.release();
    });
}

JNIEXPORT jlong JNICALL OmniRemoteMemoryCheckedJlongForTest(JNIEnv* env, uint64_t value, const char* metric)
{
    return JniMetric(env, [&] { return value; }, metric);
}
}

#undef RMM_JNI
#undef SERDE_JNI
