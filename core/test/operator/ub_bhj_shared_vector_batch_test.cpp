/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#include <gtest/gtest.h>
#include <sys/mman.h>
#include <unistd.h>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include "memory/pool_listener.h"
#include "memory/remote_memory/ordinary_remote_allocator.h"
#include "memory/remote_memory/remote_spill_memory.h"
#include "memory/remote_memory/shared_memory.h"
#include "memory/remote_memory/ub_block_provider.h"
#include "operator/spill/shared_vector_batch.h"
#include "type/data_type_serializer.h"
#include "vector/vector_helper.h"

namespace omniruntime::vec {
namespace {
using Strings = Vector<LargeStringContainer<std::string_view>>;
constexpr size_t Budget = 6ULL << 30;
constexpr size_t MappedBytes = 128ULL << 20;
constexpr int32_t Rows = 4;

// An independent format-2 fixture also exercises the reader in SDK-enabled
// builds without making a real shared-memory allocation.
struct WireHeader {
    uint64_t magic, payloadBytes, rows;
    uint32_t schemaBytes, columns, version, reserved;
};
struct WireColumn {
    uint64_t nulls, offsets, values, bytes;
};

class UbBhjSharedBatchTest : public ::testing::Test {
protected:
    const std::string name = "ub-bhj-reader";
    const std::vector<int> types{type::OMNI_LONG, type::OMNI_VARCHAR};
    uint8_t* address = nullptr;
    size_t table = 0;
    int initCalls = 0;
    int unmaps = 0;
    int deletes = 0;
    bool rejectSeal = false;
    bool rejectDelete = false;
    VectorBatchShMemSerde serde;

    void SetUp() override
    {
        mem::ResetSharedMemoryForTest();
        mem::ResetRemoteLeasePoolForTest();
        mem::RemoteLeaseTestHooks sdk;
        sdk.initFn = [this] {
            ++initCalls;
            return 0;
        };
        sdk.finalizeFn = [] {
            return 0;
        };
        mem::SetRemoteLeaseTestHooksForTest(std::move(sdk));
        auto* region = mmap(nullptr, MappedBytes, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        ASSERT_NE(region, MAP_FAILED);
        address = static_cast<uint8_t*>(region);
        mem::SharedMemoryTestHooks hooks;
        // Keep both SDK-enabled and SDK-disabled tests on the anonymous mapping.
        hooks.allocateFn = [](const char*, size_t bytes, bool) {
            return bytes == MappedBytes ? 0 : -1;
        };
        hooks.mapFn = [this](const char*, size_t bytes, int, void** mapped) {
            if (bytes != MappedBytes)
                return -1;
            *mapped = address;
            return 0;
        };
        hooks.setOwnershipFn = [this](const char*, void*, size_t, int mode) {
            return rejectSeal && mode == PROT_READ ? -1 : 0;
        };
        hooks.unmapFn = [this](void*, size_t) {
            ++unmaps;
            return 0;
        };
        hooks.deallocateFn = [this](const char*) {
            ++deletes;
            return rejectDelete ? -1 : 0;
        };
        mem::SetSharedMemoryTestHooksForTest(std::move(hooks));
    }

    void TearDown() override
    {
        mem::ResetSharedMemoryForTest();
        mem::ResetRemoteLeasePoolForTest();
        if (address)
            EXPECT_EQ(munmap(address, MappedBytes), 0);
    }

    void EnablePublisher()
    {
        mem::SetUbBlockBackendModeForTest(mem::UbBlockBackendMode::DynamicShmem);
        mem::SetUbBlockProviderForTest(mem::CreateDynamicShmemBlockProvider({}));
        mem::ConfigureTaskUbPool(Budget);
    }

    void RegisterFixture()
    {
        const auto schema = type::Serialize({type::LongType(), type::VarcharType()});
        table = sizeof(WireHeader) + schema.size();
        const size_t prefix = (table + 2 * sizeof(WireColumn) + 63) / 64 * 64;
        const WireHeader header{0x5542535645433031ULL, 264, Rows, static_cast<uint32_t>(schema.size()), 2, 2, 0};
        const WireColumn columns[] = {{prefix, 0, prefix + 64, 32}, {prefix + 128, prefix + 192, prefix + 256, 8}};
        const int64_t keys[] = {11, 22, 33, 44};
        const int32_t offsets[] = {0, 5, 5, 5, 8};
        memcpy(address, &header, sizeof(header));
        memcpy(address + sizeof(header), schema.data(), schema.size());
        memcpy(address + table, columns, sizeof(columns));
        memcpy(address + columns[0].values, keys, sizeof(keys));
        address[columns[1].nulls] = 1U << 1;
        memcpy(address + columns[1].offsets, offsets, sizeof(offsets));
        memcpy(address + columns[1].values, "alphax\0y", 8);
        auto mapping = std::make_shared<mem::SharedMemoryMapping>();
        mapping->bytes = MappedBytes;
        mapping->address = address;
        mem::RegisterSharedMemoryForTest(name, std::move(mapping), true);
    }
};

TEST_F(UbBhjSharedBatchTest, MappedAndComputedColumnsSurviveTaskAndIndependentReader)
{
    RegisterFixture();
    mem::OmniTaskMemoryPool cache(nullptr);
    std::unique_ptr<VectorBatch> cached;
    auto otherReader = serde.Deserialize(name, Rows, types, MappedBytes);
    {
        mem::OmniTaskMemoryPool task(nullptr);
        auto input = serde.Deserialize(name, Rows, types, MappedBytes);
        auto* key = static_cast<Vector<int64_t>*>(input->Get(0));
        auto* text = static_cast<Strings*>(input->Get(1));
        EXPECT_EQ(key->GetValuesBuffer(), static_cast<Vector<int64_t>*>(otherReader->Get(0))->GetValuesBuffer());
        auto* expr = new Vector<int64_t>(Rows, &task);
        for (int i = 0; i < Rows; ++i)
            expr->SetValue(i, key->GetValue(i) + 7);
        input->Append(expr);
        input->Append(new ConstVector<int64_t>(123, type::OMNI_LONG, 1, &task));
        input->Append(nullptr);

        cached = CopyOrPinBroadcastBatch(input.get(), &cache);
        auto* cachedKey = static_cast<Vector<int64_t>*>(cached->Get(0));
        auto* cachedText = static_cast<Strings*>(cached->Get(1));
        EXPECT_NE(cachedKey, key);
        EXPECT_EQ(cachedKey->GetValuesBuffer(), key->GetValuesBuffer());
        EXPECT_EQ(cachedKey->GetNullsBuffer()->GetNulls(), key->GetNullsBuffer()->GetNulls());
        EXPECT_EQ(unsafe::UnsafeStringVector::GetValues(cachedText), unsafe::UnsafeStringVector::GetValues(text));
        EXPECT_EQ(unsafe::UnsafeStringVector::GetOffsets(cachedText), unsafe::UnsafeStringVector::GetOffsets(text));
        EXPECT_NE(static_cast<Vector<int64_t>*>(cached->Get(2))->GetValuesBuffer(), expr->GetValuesBuffer());
        EXPECT_EQ(cached->Get(4), nullptr);
        for (int col = 0; col < 4; ++col)
            EXPECT_EQ(cached->Get(col)->GetPool(), &cache);
        expr->SetValue(0, -1);
        input.reset();
        EXPECT_EQ(task.currentBytes(), 0);
    }

    EXPECT_FALSE(mem::UnmapSharedMemory(name));
    otherReader.reset();
    EXPECT_FALSE(mem::ReleaseSharedMemory(name));
    EXPECT_FALSE(mem::SetSharedMemoryAccess(name, PROT_READ | PROT_WRITE));
    EXPECT_EQ(static_cast<Vector<int64_t>*>(cached->Get(0))->GetValue(2), 33);
    auto* text = static_cast<Strings*>(cached->Get(1));
    EXPECT_EQ(text->GetValue(0), "alpha");
    EXPECT_TRUE(text->IsNull(1));
    EXPECT_FALSE(text->IsNull(2));
    EXPECT_TRUE(text->GetValue(2).empty());
    EXPECT_EQ(text->GetValue(3), std::string_view("x\0y", 3));
    EXPECT_EQ(static_cast<Vector<int64_t>*>(cached->Get(2))->GetValue(0), 18);
    EXPECT_EQ(static_cast<Vector<int64_t>*>(cached->Get(3))->GetValue(3), 123);
    EXPECT_GT(cache.currentBytes(), 0);
    cached.reset();
    EXPECT_EQ(cache.currentBytes(), 0);
    EXPECT_TRUE(mem::ReleaseSharedMemory(name));
    EXPECT_EQ(unmaps, 1);
    EXPECT_EQ(deletes, 1);
}

TEST_F(UbBhjSharedBatchTest, UnalignedSliceKeepsPayloadAndRehomesOnlyLocalNulls)
{
    RegisterFixture();
    mem::OmniTaskMemoryPool cache(nullptr);
    auto input = serde.Deserialize(name, Rows, types, MappedBytes);
    auto sliced = std::make_unique<VectorBatch>(3);
    for (int i = 0; i < 2; ++i)
        sliced->Append(input->Get(i)->Slice(1, 3));
    auto cached = CopyOrPinBroadcastBatch(sliced.get(), &cache);
    EXPECT_NE(cached->Get(1)->GetNullsBuffer()->GetNulls(), sliced->Get(1)->GetNullsBuffer()->GetNulls());
    EXPECT_EQ(unsafe::UnsafeStringVector::GetOffsets(static_cast<Strings*>(cached->Get(1))),
              unsafe::UnsafeStringVector::GetOffsets(static_cast<Strings*>(input->Get(1))) + 1);
    EXPECT_EQ(static_cast<Vector<int64_t>*>(cached->Get(0))->GetValuesBuffer(),
              static_cast<Vector<int64_t>*>(input->Get(0))->GetValuesBuffer());
    input.reset();
    sliced.reset();
    EXPECT_FALSE(mem::UnmapSharedMemory(name));
    EXPECT_EQ(static_cast<Vector<int64_t>*>(cached->Get(0))->GetValue(0), 22);
    EXPECT_TRUE(cached->Get(1)->IsNull(0));
    EXPECT_FALSE(cached->Get(1)->IsNull(1));
    EXPECT_THROW(cached->Get(0)->SetNull(0), std::logic_error);
    EXPECT_THROW(cached->Get(1)->SetNotNull(0), std::logic_error);
    EXPECT_THROW(cached->Get(1)->SetNullFlag(false), std::logic_error);
    EXPECT_TRUE(cached->Get(1)->IsNull(0));
    EXPECT_TRUE(cached->Get(1)->HasNull());
    EXPECT_EQ(static_cast<Strings*>(cached->Get(1))->GetValue(2), std::string_view("x\0y", 3));
    cached.reset();
    EXPECT_EQ(cache.currentBytes(), 0);
    EXPECT_TRUE(mem::ReleaseSharedMemory(name));
}

TEST_F(UbBhjSharedBatchTest, SnapshotAndPoollessLocalSliceNeverPinTaskStorage)
{
    RegisterFixture();
    auto snapshot = serde.DeserializeSnapshot(name, Rows, types, MappedBytes);
    ASSERT_TRUE(mem::ReleaseSharedMemory(name));
    mem::OmniTaskMemoryPool cache(nullptr);
    VectorBatch local(2);
    local.Append(snapshot->Get(0)->Slice(1, 2));
    local.Append(snapshot->Get(1)->Slice(1, 2));
    auto copy = CopyOrPinBroadcastBatch(&local, &cache);
    EXPECT_NE(static_cast<Vector<int64_t>*>(copy->Get(0))->GetValuesBuffer(),
              static_cast<Vector<int64_t>*>(local.Get(0))->GetValuesBuffer());
    EXPECT_NE(unsafe::UnsafeStringVector::GetValues(static_cast<Strings*>(copy->Get(1))),
              unsafe::UnsafeStringVector::GetValues(static_cast<Strings*>(local.Get(1))));
    snapshot.reset();
    local.FreeAllVectors();
    EXPECT_EQ(static_cast<Vector<int64_t>*>(copy->Get(0))->GetValue(0), 22);
    EXPECT_TRUE(copy->Get(1)->IsNull(0));
    copy.reset();
    EXPECT_EQ(cache.currentBytes(), 0);
}

TEST_F(UbBhjSharedBatchTest, DictionaryOverSharedStorageUsesIndependentPoolCopy)
{
    RegisterFixture();
    mem::OmniTaskMemoryPool cache(nullptr);
    std::unique_ptr<VectorBatch> copy;
    {
        mem::OmniTaskMemoryPool task(nullptr);
        auto input = serde.Deserialize(name, Rows, types, MappedBytes);
        const int32_t ids[] = {3, 1, 0};
        VectorBatch projected(3);
        projected.Append(
            VectorHelper::CreateStringDictionary(ids, 3, static_cast<Strings*>(input->Get(1)), false, &task));
        ASSERT_EQ(projected.Get(0)->GetEncoding(), OMNI_DICTIONARY);
        copy = CopyOrPinBroadcastBatch(&projected, &cache);
        EXPECT_EQ(copy->Get(0)->GetEncoding(), OMNI_FLAT);
        EXPECT_EQ(copy->Get(0)->GetPool(), &cache);
        projected.FreeAllVectors();
        EXPECT_EQ(task.currentBytes(), 0);
    }
    ASSERT_TRUE(mem::ReleaseSharedMemory(name));
    auto* strings = static_cast<Strings*>(copy->Get(0));
    EXPECT_EQ(strings->GetValue(0), std::string_view("x\0y", 3));
    EXPECT_TRUE(strings->IsNull(1));
    EXPECT_EQ(strings->GetValue(2), "alpha");
    copy.reset();
    EXPECT_EQ(cache.currentBytes(), 0);
}

TEST_F(UbBhjSharedBatchTest, FailedColumnAndDeniedCacheAdmissionDropOnlyTheirOwnPins)
{
    RegisterFixture();
    auto reader = serde.Deserialize(name, Rows, types, MappedBytes);
    EXPECT_THROW(serde.Deserialize(name, Rows, {type::OMNI_LONG, type::OMNI_INT}, MappedBytes), std::invalid_argument);
    EXPECT_THROW(serde.Deserialize(name, Rows, types, MappedBytes - 1), std::invalid_argument);
    struct RejectSecondCharge : mem::PoolListener {
        int charges = 0;
        int64_t balance = 0;
        void allocationChanged(int64_t diff) override
        {
            if (diff > 0 && ++charges == 2)
                throw mem::ReservationDenied("BHJ cache test denial");
            balance += diff;
        }
    } listener;
    mem::OmniTaskMemoryPool cache(&listener);
    EXPECT_THROW(CopyOrPinBroadcastBatch(reader.get(), &cache), mem::ReservationDenied);
    EXPECT_EQ(listener.balance, 0);
    EXPECT_EQ(cache.currentBytes(), 0);
    EXPECT_EQ(static_cast<Strings*>(reader->Get(1))->GetValue(0), "alpha");
    EXPECT_FALSE(mem::UnmapSharedMemory(name));
    reader.reset();
    EXPECT_TRUE(mem::ReleaseSharedMemory(name));
    EXPECT_EQ(deletes, 1);
}

TEST_F(UbBhjSharedBatchTest, InvalidSecondColumnDoesNotLeakFirstPin)
{
    RegisterFixture();
    WireColumn column{};
    memcpy(&column, address + table + sizeof(column), sizeof(column));
    reinterpret_cast<int32_t*>(address + column.offsets)[2] = -1;
    EXPECT_THROW(serde.Deserialize(name, Rows, types, MappedBytes), std::invalid_argument);
    column.values = MappedBytes;
    memcpy(address + table + sizeof(column), &column, sizeof(column));
    EXPECT_THROW(serde.Deserialize(name, Rows, types, MappedBytes), std::invalid_argument);
    EXPECT_EQ(deletes, 0);
    EXPECT_TRUE(mem::ReleaseSharedMemory(name));
}

TEST_F(UbBhjSharedBatchTest, SixGiBBudgetIncludesNullsAndAlignmentBeforeSdkEntry)
{
    EXPECT_EQ(mem::SharedMemoryAllocationSize(Budget - 1), Budget);
    EXPECT_EQ(mem::SharedMemoryAllocationSize(Budget + 1), Budget + MappedBytes);
    // The constant represents 6 GiB of values without allocating the body.
    VectorBatch input(Budget / sizeof(int64_t));
    input.Append(new ConstVector<int64_t>(1, type::OMNI_LONG, 1));
    std::string sharedName = "clear-on-failure";
    EXPECT_THROW(serde.Serialize({&input}, {type::OMNI_LONG}, {OMNI_ENCODING_CONST}, Budget, &sharedName),
                 mem::SharedMemoryCapacityExceeded);
    EXPECT_TRUE(sharedName.empty());
    EXPECT_EQ(serde.Serialize({}, types, {OMNI_FLAT, OMNI_FLAT}, Budget), "");
    EXPECT_EQ(initCalls, 0);
}

TEST_F(UbBhjSharedBatchTest, EmptyBatchesClearNameWithoutPublishing)
{
    VectorBatch empty(0);
    std::string published = "stale";
    EXPECT_TRUE(serde.Serialize({}, types, {OMNI_FLAT, OMNI_FLAT}, Budget, &published).empty());
    EXPECT_TRUE(published.empty());
    published = "stale";
    EXPECT_TRUE(
        serde.SerializeWithMode({&empty, &empty}, types, {OMNI_FLAT, OMNI_FLAT}, Budget, &published, true).empty());
    EXPECT_TRUE(published.empty());
    EXPECT_EQ(initCalls, 0);
    EXPECT_FALSE(mem::HasSharedMemoryObjects());
    EXPECT_EQ(mem::PendingSharedMemoryCleanupBytes(), 0u);
    EXPECT_EQ(deletes, 0);
}

TEST_F(UbBhjSharedBatchTest, FirstNonemptyBatchDeclaresEncodingAndLaterBatchesFlattenIndependently)
{
    EnablePublisher();
    mem::OmniTaskMemoryPool task(nullptr);
    VectorBatch empty(0), first(2), second(2);
    auto* keys = new Vector<int64_t>(2, &task);
    first.Append(keys);
    keys->SetValue(0, 11);
    keys->SetValue(1, 22);
    auto* strings = new Strings(2, &task);
    first.Append(strings);
    strings->SetValue(0, "first");
    strings->SetNull(1);
    std::vector<int32_t> ids{1, 0};
    auto dictionary = std::make_shared<DictionaryContainer<int64_t>>(ids, 2, unsafe::UnsafeVector::GetValues(keys), 2);
    second.Append(new Vector<DictionaryContainer<int64_t>>(2, dictionary, nullptr, &task, type::OMNI_LONG));
    second.Append(new ConstVector<std::string_view>("later", type::OMNI_VARCHAR, 1, &task));

    std::string published;
    auto descriptor =
        serde.Serialize({&empty, &first, &empty, &second}, types, {OMNI_FLAT, OMNI_FLAT}, Budget, &published);
    ASSERT_FALSE(descriptor.empty());
    ASSERT_FALSE(published.empty());
    auto view = serde.Deserialize(published, Rows, types, MappedBytes);
    EXPECT_EQ(view->Get(0)->GetEncoding(), OMNI_FLAT);
    EXPECT_EQ(view->Get(1)->GetEncoding(), OMNI_FLAT);
    auto* outputKeys = static_cast<Vector<int64_t>*>(view->Get(0));
    auto* outputStrings = static_cast<Strings*>(view->Get(1));
    EXPECT_EQ(outputKeys->GetValue(0), 11);
    EXPECT_EQ(outputKeys->GetValue(1), 22);
    EXPECT_EQ(outputKeys->GetValue(2), 22);
    EXPECT_EQ(outputKeys->GetValue(3), 11);
    EXPECT_EQ(outputStrings->GetValue(0), "first");
    EXPECT_TRUE(outputStrings->IsNull(1));
    EXPECT_EQ(outputStrings->GetValue(2), "later");
    EXPECT_EQ(outputStrings->GetValue(3), "later");
    view.reset();
    EXPECT_TRUE(mem::ReleaseSharedMemory(published));
    EXPECT_EQ(unmaps, 1);
    EXPECT_EQ(deletes, 1);
    EXPECT_FALSE(mem::HasSharedMemoryObjects());
}

TEST_F(UbBhjSharedBatchTest, RejectsBadDeclarationOrLaterColumnBeforeAllocation)
{
    mem::OmniTaskMemoryPool task(nullptr);
    VectorBatch empty(0), first(1), wrongType(1), wrongEncoding(1);
    first.Append(new ConstVector<int64_t>(7, type::OMNI_LONG, 1, &task));
    wrongType.Append(new ConstVector<int32_t>(7, type::OMNI_INT, 1, &task));
    wrongEncoding.Append(new BaseVector(1, OMNI_ENCODING_CONTAINER, type::OMNI_LONG));
    const std::vector<int> schema{type::OMNI_LONG};
    EXPECT_THROW(serde.Serialize({&empty, &first}, schema, {OMNI_FLAT}), std::invalid_argument);
    EXPECT_THROW(serde.Serialize({&first, &wrongType}, schema, {OMNI_ENCODING_CONST}), std::invalid_argument);
    EXPECT_THROW(serde.Serialize({&first, &wrongEncoding}, schema, {OMNI_ENCODING_CONST}), std::invalid_argument);
    EXPECT_THROW(serde.Serialize({&empty}, schema, {OMNI_ENCODING_INVALID}), std::invalid_argument);
    EXPECT_THROW(serde.Serialize({}, {type::OMNI_ROW}, {OMNI_FLAT}), std::invalid_argument);
    EXPECT_EQ(initCalls, 0);
    EXPECT_FALSE(mem::HasSharedMemoryObjects());
    EXPECT_EQ(mem::PendingSharedMemoryCleanupBytes(), 0u);
}

TEST_F(UbBhjSharedBatchTest, FormatTwoRoundTripAndFailedPublicationDebt)
{
    EnablePublisher();
    mem::OmniTaskMemoryPool task(nullptr);
    VectorBatch input(2);
    input.Append(new ConstVector<int64_t>(42, type::OMNI_LONG, 1, &task));
    auto* strings = new Strings(2, &task);
    input.Append(strings);
    strings->SetValue(0, "payload");
    strings->SetNull(1);
    const std::vector<int> encodings{OMNI_ENCODING_CONST, OMNI_FLAT};
    std::string published;
    auto json = nlohmann::json::parse(serde.Serialize({&input, &input}, types, encodings, Budget, &published));
    ASSERT_EQ(json.at("shareMemoryName").get<std::string>(), published);
    EXPECT_EQ(json.at("formatVersion").get<int>(), 2);
    EXPECT_EQ(json.at("vecBatchSize").get<size_t>(), MappedBytes);
    auto view = serde.Deserialize(published, Rows, types, MappedBytes);
    EXPECT_EQ(static_cast<Vector<int64_t>*>(view->Get(0))->GetValue(3), 42);
    EXPECT_EQ(static_cast<Strings*>(view->Get(1))->GetValue(2), "payload");
    EXPECT_TRUE(view->Get(1)->IsNull(3));
    view.reset();
    ASSERT_TRUE(mem::ReleaseSharedMemory(published));

    rejectSeal = true;
    rejectDelete = true;
    EXPECT_THROW(serde.Serialize({&input}, types, encodings, Budget, &published), mem::SharedMemoryCleanupError);
    EXPECT_TRUE(published.empty());
    EXPECT_EQ(mem::PendingSharedMemoryCleanupBytes(), MappedBytes);
    rejectDelete = false;
    EXPECT_TRUE(mem::RetryPendingSharedMemoryCleanup());
    EXPECT_EQ(mem::PendingSharedMemoryCleanupBytes(), 0);
}

TEST_F(UbBhjSharedBatchTest, TerminalShutdownKeepsLastReaderAndRejectsPoolReconfiguration)
{
    // Shutdown is process-wide and permanent. Exercise it only in a child,
    // before this fixture has initialized any SDK session or worker.
    ASSERT_EXIT(
        {
            alarm(20);
            RegisterFixture();
            auto input = serde.Deserialize(name, Rows, types, MappedBytes);
            auto retained = CopyOrPinBroadcastBatch(input.get(), nullptr);
            input.reset();
            EXPECT_TRUE(mem::NeedsRemoteMemoryShutdownOnExit());
            EXPECT_FALSE(mem::ShutdownRemoteMemoryForExit());
            EXPECT_FALSE(mem::IsRemoteMemoryAcceptingAllocations());
            EXPECT_THROW(mem::ConfigureTaskUbPool(Budget), std::logic_error);
            EXPECT_FALSE(mem::ReleaseSharedMemory(name));
            EXPECT_EQ(unmaps, 0);
            EXPECT_EQ(static_cast<Strings*>(retained->Get(1))->GetValue(0), "alpha");
            retained.reset();
            EXPECT_TRUE(mem::ReleaseSharedMemory(name));
            EXPECT_EQ(unmaps, 1);
            EXPECT_EQ(deletes, 1);
            EXPECT_FALSE(mem::HasSharedMemoryObjects());
            EXPECT_TRUE(mem::ShutdownRemoteMemoryForExit());
            EXPECT_THROW(mem::ConfigureTaskUbPool(Budget), std::logic_error);
            _exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "");
}
} // namespace
} // namespace omniruntime::vec
