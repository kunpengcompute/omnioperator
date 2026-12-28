/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Standalone GTest. Link with the matching Java binding, Omni operator/vector
 * libraries and gtest_main. Only the JVM callbacks and SDK are simulated.
 */
#include <gtest/gtest.h>
#include <jni.h>
#include <sys/mman.h>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include "memory/remote_memory/ordinary_remote_allocator.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/shared_memory.h"
#include "memory/remote_memory/ub_block_provider.h"
#include "memory/ub_policy.h"
#include "vector/vector_batch.h"

extern "C" {
JNIEXPORT jboolean JNICALL Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_isRemoteMemorySupported(JNIEnv*,
                                                                                                         jclass);
JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_getBorrowedMemory(JNIEnv*, jclass);
JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_getOrdinaryBorrowedMemory(JNIEnv*,
                                                                                                        jclass);
JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_getOrdinaryLiveMemory(JNIEnv*, jclass);
JNIEXPORT jstring JNICALL Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_allocateSharedMemory(JNIEnv*, jclass,
                                                                                                     jlong);
JNIEXPORT jobjectArray JNICALL Java_nova_hetu_omniruntime_utils_VectorBatchSerDeUtil_serializeNamedNative(
    JNIEnv*, jclass, jlongArray, jintArray, jintArray, jlong);
JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_utils_VectorBatchSerDeUtil_freeVectorsNative(JNIEnv*, jclass,
                                                                                               jlongArray, jint);
JNIEXPORT jlong JNICALL OmniRemoteMemoryCheckedJlongForTest(JNIEnv*, uint64_t, const char*);
}

namespace {
using namespace omniruntime;
constexpr size_t Block = 128ULL << 20;
constexpr size_t Budget = 6ULL << 30;

class TestProvider final : public mem::UbBlockProvider {
public:
    const char* Name() const noexcept override
    {
        return "jni-test";
    }
    uint64_t UnitBytes() const noexcept override
    {
        return Block;
    }
    mem::UbBlockAcquireResult AcquireBlock(size_t, bool, bool) override
    {
        return {};
    }
    int ReleaseBlock(mem::UbBlockHandle&&) override
    {
        return 0;
    }
    bool IsLocalMemoryPressured() override
    {
        return false;
    }
    bool Shutdown() override
    {
        return true;
    }
    void ForceCleanupOnProcessExit() noexcept override {}
    mem::UbBlockProviderStats GetStats() const override
    {
        return {};
    }
    void SetHugePageEnabled(bool) override {}
};

struct TestEnv : JNIEnv {
    JNINativeInterface_ table{};
    _jthrowable original, cleanup, unavailable, runtimeError, secondary;
    _jclass cleanupClass, unavailableClass, runtimeClass;
    _jstring message;
    _jintArray types, encodings;
    _jlongArray addresses;
    jthrowable pending = nullptr;
    jthrowable cause = nullptr;
    std::string lastThrowMessage;
    vec::VectorBatch* input = nullptr;
    int stringCalls = 0;
    int arrayLengthCalls = 0;
    bool failMessage = false;
    bool failWrapper = false;
    bool failFindClass = false;

    TestEnv()
    {
        functions = &table;
        table.ExceptionCheck = [](JNIEnv* e) -> jboolean {
            return static_cast<TestEnv*>(e)->pending != nullptr;
        };
        table.ExceptionOccurred = [](JNIEnv* e) {
            return static_cast<TestEnv*>(e)->pending;
        };
        table.ExceptionClear = [](JNIEnv* e) {
            static_cast<TestEnv*>(e)->pending = nullptr;
        };
        table.Throw = [](JNIEnv* e, jthrowable error) -> jint {
            EXPECT_FALSE(e->ExceptionCheck());
            static_cast<TestEnv*>(e)->pending = error;
            return JNI_OK;
        };
        table.FindClass = [](JNIEnv* e, const char* name) -> jclass {
            auto& env = *static_cast<TestEnv*>(e);
            EXPECT_EQ(env.pending, nullptr);
            if (env.failFindClass) {
                env.pending = &env.secondary;
                return nullptr;
            }
            if (std::strcmp(name, "nova/hetu/omniruntime/memory/RemoteMemoryManager$SharedMemoryCleanupException") ==
                0) {
                return &env.cleanupClass;
            }
            if (std::strcmp(name, "nova/hetu/omniruntime/utils/OmniRuntimeException") == 0) {
                return &env.runtimeClass;
            }
            EXPECT_STREQ(name, "nova/hetu/omniruntime/memory/RemoteMemoryManager$SharedMemoryUnavailableException");
            return &env.unavailableClass;
        };
        table.ThrowNew = [](JNIEnv* e, jclass type, const char* msg) -> jint {
            auto& env = *static_cast<TestEnv*>(e);
            EXPECT_EQ(env.pending, nullptr);
            EXPECT_NE(type, nullptr);
            env.lastThrowMessage = msg != nullptr ? msg : "";
            if (type == &env.runtimeClass) {
                env.pending = &env.runtimeError;
            } else {
                EXPECT_EQ(type, &env.unavailableClass);
                env.pending = &env.unavailable;
            }
            return JNI_OK;
        };
        table.GetMethodID = [](JNIEnv* e, jclass type, const char* name, const char* signature) {
            EXPECT_FALSE(e->ExceptionCheck());
            EXPECT_EQ(type, &static_cast<TestEnv*>(e)->cleanupClass);
            EXPECT_STREQ(name, "<init>");
            EXPECT_STREQ(signature, "(Ljava/lang/String;Ljava/lang/Throwable;)V");
            return reinterpret_cast<jmethodID>(type);
        };
        table.NewStringUTF = [](JNIEnv* e, const char*) -> jstring {
            auto& env = *static_cast<TestEnv*>(e);
            EXPECT_EQ(env.pending, nullptr);
            if (++env.stringCalls == 1 || env.failMessage) {
                env.pending = env.stringCalls == 1 ? &env.original : &env.secondary;
                return nullptr;
            }
            return &env.message;
        };
        table.NewObjectA = [](JNIEnv* e, jclass type, jmethodID, const jvalue* args) -> jobject {
            auto& env = *static_cast<TestEnv*>(e);
            EXPECT_EQ(env.pending, nullptr);
            EXPECT_EQ(type, &env.cleanupClass);
            EXPECT_EQ(args[0].l, env.failMessage ? nullptr : &env.message);
            if (env.failWrapper) {
                env.pending = &env.secondary;
                return nullptr;
            }
            env.cause = static_cast<jthrowable>(args[1].l);
            return &env.cleanup;
        };
        table.DeleteLocalRef = [](JNIEnv*, jobject) {
        };
        table.GetArrayLength = [](JNIEnv* e, jarray) -> jsize {
            auto& env = *static_cast<TestEnv*>(e);
            EXPECT_EQ(env.pending, nullptr);
            ++env.arrayLengthCalls;
            return 1;
        };
        table.GetLongArrayRegion = [](JNIEnv* e, jlongArray, jsize, jsize, jlong* out) {
            *out = reinterpret_cast<jlong>(static_cast<TestEnv*>(e)->input);
        };
        table.GetIntArrayRegion = [](JNIEnv* e, jintArray a, jsize, jsize, jint* out) {
            *out = a == &static_cast<TestEnv*>(e)->types ? static_cast<jint>(type::OMNI_LONG) :
                                                           static_cast<jint>(vec::OMNI_ENCODING_CONST);
        };
    }
};

class UbBhjJniTest : public ::testing::Test {
protected:
    TestEnv env;
    bool rejectAllocation = false;
    bool rejectDelete = false;
    int deletes = 0;

    void SetUp() override
    {
        mem::ResetSharedMemoryForTest();
        mem::ResetRemoteLeasePoolForTest();
        mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
        mem::SetUbBlockProviderForTest(std::make_shared<TestProvider>());
        mem::RemoteLeaseTestHooks sdk;
        sdk.initFn = [] {
            return 0;
        };
        sdk.finalizeFn = [] {
            return 0;
        };
        mem::SetRemoteLeaseTestHooksForTest(std::move(sdk));
        mem::SharedMemoryTestHooks hooks;
        hooks.allocateFn = [this](const char*, size_t, bool) {
            return rejectAllocation ? -1 : 0;
        };
        hooks.mapFn = [](const char*, size_t bytes, int, void** address) {
            *address = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            return *address == MAP_FAILED ? -1 : 0;
        };
        hooks.setOwnershipFn = [](const char*, void*, size_t, int) {
            return 0;
        };
        hooks.unmapFn = [](void* address, size_t bytes) {
            return munmap(address, bytes);
        };
        hooks.deallocateFn = [this](const char*) {
            ++deletes;
            return rejectDelete ? -1 : 0;
        };
        mem::SetSharedMemoryTestHooksForTest(std::move(hooks));
    }

    void TearDown() override
    {
        EXPECT_EQ(mem::PendingSharedMemoryCleanupBytes(), rejectDelete ? Block : 0u);
        EXPECT_EQ(mem::GetRemoteLeaseStats().broadcastHeldBytes, rejectDelete ? Block : 0u);
        if (rejectDelete) {
            EXPECT_EQ(deletes, 1);
            rejectDelete = false;
            EXPECT_TRUE(mem::RetryPendingSharedMemoryCleanup());
            EXPECT_EQ(deletes, 2);
        }
        EXPECT_FALSE(mem::HasSharedMemoryObjects());
        EXPECT_EQ(mem::PendingSharedMemoryCleanupBytes(), 0u);
        EXPECT_EQ(mem::GetRemoteLeaseStats().broadcastHeldBytes, 0u);
        mem::ResetSharedMemoryForTest();
        mem::ResetRemoteLeasePoolForTest();
    }

    void Allocate()
    {
        mem::ConfigureTaskUbPool(Budget);
        EXPECT_EQ(Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_allocateSharedMemory(&env, nullptr, 1),
                  nullptr);
    }
};

TEST_F(UbBhjJniTest, MockProviderCannotChangeCompiledCapability)
{
    EXPECT_EQ(Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_isRemoteMemorySupported(&env, nullptr),
              mem::UbBackendCompiled() ? JNI_TRUE : JNI_FALSE);
    EXPECT_FALSE(mem::NeedsRemoteMemoryShutdownOnExit());
}

TEST_F(UbBhjJniTest, RejectedAllocationIsTypedWithoutParsingSdkText)
{
    rejectAllocation = true;
    Allocate();
    EXPECT_EQ(env.pending, &env.unavailable);
    EXPECT_EQ(deletes, 0);
}

TEST_F(UbBhjJniTest, SuccessfulRollbackPreservesJvmFailure)
{
    Allocate();
    EXPECT_EQ(env.pending, &env.original);
    EXPECT_EQ(deletes, 1);
}

TEST_F(UbBhjJniTest, FailedRollbackKeepsJvmCauseEvenIfMessageAllocationFails)
{
    rejectDelete = true;
    env.failMessage = true;
    Allocate();
    EXPECT_EQ(env.pending, &env.cleanup);
    EXPECT_EQ(env.cause, &env.original);
}

TEST_F(UbBhjJniTest, DescriptorAndRollbackFailuresRetainCauseAndDebt)
{
    mem::ConfigureTaskUbPool(Budget);
    rejectDelete = true;
    vec::VectorBatch batch(1);
    batch.Append(new vec::ConstVector<int64_t>(17, type::OMNI_LONG, 1));
    env.input = &batch;
    EXPECT_EQ(Java_nova_hetu_omniruntime_utils_VectorBatchSerDeUtil_serializeNamedNative(
                  &env, nullptr, &env.addresses, &env.types, &env.encodings, Budget),
              nullptr);
    EXPECT_EQ(env.pending, &env.cleanup);
    EXPECT_EQ(env.cause, &env.original);
}

TEST_F(UbBhjJniTest, WrapperAllocationFailureRestoresOriginalAndLeavesRetryableDebt)
{
    rejectDelete = true;
    env.failWrapper = true;
    Allocate();
    EXPECT_EQ(env.pending, &env.original);
}

TEST_F(UbBhjJniTest, FreeVectorsNativeClearsAndRestoresPendingExceptionOnInvalidArgs)
{
    env.pending = &env.original;
    Java_nova_hetu_omniruntime_utils_VectorBatchSerDeUtil_freeVectorsNative(&env, nullptr, nullptr, 0);
    EXPECT_EQ(env.pending, &env.original);
    EXPECT_EQ(env.arrayLengthCalls, 0);

    Java_nova_hetu_omniruntime_utils_VectorBatchSerDeUtil_freeVectorsNative(&env, nullptr, &env.addresses, -1);
    EXPECT_EQ(env.pending, &env.original);
    EXPECT_EQ(env.arrayLengthCalls, 1);
}

TEST_F(UbBhjJniTest, FailResolvesOmniRuntimeExceptionWhenGlobalClassIsNull)
{
    EXPECT_EQ(Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_allocateSharedMemory(&env, nullptr, 0), nullptr);
    EXPECT_EQ(env.pending, &env.runtimeError);
}

TEST_F(UbBhjJniTest, FailedRollbackPreservesOriginalWhenCleanupClassLookupFails)
{
    rejectDelete = true;
    env.failFindClass = true;
    Allocate();
    EXPECT_EQ(env.pending, &env.original);
}

TEST_F(UbBhjJniTest, BorrowGettersReturnZeroWhenIdle)
{
    EXPECT_EQ(Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_getBorrowedMemory(&env, nullptr), 0);
    EXPECT_EQ(Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_getOrdinaryBorrowedMemory(&env, nullptr), 0);
    EXPECT_EQ(Java_nova_hetu_omniruntime_memory_RemoteMemoryManager_getOrdinaryLiveMemory(&env, nullptr), 0);
    EXPECT_EQ(env.pending, nullptr);
}

TEST_F(UbBhjJniTest, CheckedJlongAcceptsLongMaxAndRejectsOverflow)
{
    const uint64_t jlongMax = static_cast<uint64_t>(std::numeric_limits<jlong>::max());
    EXPECT_EQ(OmniRemoteMemoryCheckedJlongForTest(&env, 0, "Borrowed UB memory"), 0);
    EXPECT_EQ(env.pending, nullptr);
    EXPECT_EQ(OmniRemoteMemoryCheckedJlongForTest(&env, jlongMax, "Borrowed UB memory"),
              std::numeric_limits<jlong>::max());
    EXPECT_EQ(env.pending, nullptr);

    EXPECT_EQ(OmniRemoteMemoryCheckedJlongForTest(&env, jlongMax + 1ULL, "Borrowed UB memory"), 0);
    EXPECT_EQ(env.pending, &env.runtimeError);
    EXPECT_NE(env.lastThrowMessage.find("exceeds Java long"), std::string::npos);

    env.pending = nullptr;
    env.lastThrowMessage.clear();
    EXPECT_EQ(
        OmniRemoteMemoryCheckedJlongForTest(&env, std::numeric_limits<uint64_t>::max(), "Ordinary live UB memory"), 0);
    EXPECT_EQ(env.pending, &env.runtimeError);
    EXPECT_NE(env.lastThrowMessage.find("Ordinary live UB memory"), std::string::npos);
}
} // namespace
