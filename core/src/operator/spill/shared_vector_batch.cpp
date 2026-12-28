#include "shared_vector_batch.h"
#include <sys/mman.h>
#include <cstring>
#include <limits>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include "memory/remote_memory/shared_memory.h"
#include "type/data_type_serializer.h"
#include "vector/vector_helper.h"

namespace omniruntime::vec {
namespace {
constexpr uint64_t Magic = 0x5542535645433031ULL;
struct Header {
    uint64_t magic;
    uint64_t payloadBytes;
    uint64_t rows;
    uint32_t schemaBytes;
    uint32_t columns;
    uint32_t version;
    uint32_t reserved;
};

template <typename Ex = std::invalid_argument>
void Require(bool cond, const char* msg)
{
    if (UNLIKELY(!cond))
        throw Ex(msg);
}

size_t AddSize(size_t left, size_t right)
{
    Require<std::overflow_error>(right <= std::numeric_limits<size_t>::max() - left, "Shared batch size overflow");
    return left + right;
}

bool IsSharedType(int id)
{
    switch (id) {
        case type::OMNI_BYTE:
        case type::OMNI_BOOLEAN:
        case type::OMNI_SHORT:
        case type::OMNI_INT:
        case type::OMNI_LONG:
        case type::OMNI_FLOAT:
        case type::OMNI_DOUBLE:
        case type::OMNI_DATE32:
        case type::OMNI_DATE64:
        case type::OMNI_TIMESTAMP:
        case type::OMNI_DECIMAL64:
        case type::OMNI_DECIMAL128:
        case type::OMNI_VARCHAR:
        case type::OMNI_CHAR:
        case type::OMNI_VARBINARY:
            return true;
        default:
            return false;
    }
}

void CheckTypes(const std::vector<int>& types)
{
    Require(!types.empty() && types.size() <= INT32_MAX, "Invalid shared schema width");
    for (int id : types) {
        if (!IsSharedType(id)) {
            throw std::invalid_argument("Unsupported shared VectorBatch type " + std::to_string(id));
        }
    }
}

void CheckSharedEncoding(int encoding)
{
    Require(encoding == OMNI_FLAT || encoding == OMNI_DICTIONARY || encoding == OMNI_ENCODING_CONST,
            "Shared input requires flat, dictionary or constant encoding");
}

void CheckAccess(const std::string& name, int protection)
{
    Require<mem::SharedMemoryUnavailable>(mem::SetSharedMemoryAccess(name, protection),
                                          "Shared-memory ownership change failed");
}

type::DataTypePtr ReadColumnType(const nlohmann::json& schema, int expected)
{
    Require(schema.at(type::ID).get<int>() == expected, "Shared schema type mismatch");
    // The general parser assumes required keys exist. Verify them before
    // passing a published schema to its unchecked const JSON accesses.
    switch (expected) {
        case type::OMNI_DECIMAL64:
        case type::OMNI_DECIMAL128:
            (void)schema.at(type::PRECISION);
            (void)schema.at(type::SCALE);
            break;
        case type::OMNI_DATE32:
        case type::OMNI_DATE64:
            (void)schema.at(type::DATE_UNIT);
            break;
        case type::OMNI_VARCHAR:
        case type::OMNI_CHAR:
        case type::OMNI_VARBINARY:
            (void)schema.at(type::WIDTH);
            break;
        default:
            break;
    }
    return type::DataTypeJsonParser(schema);
}

struct SharedColumn {
    uint64_t nulls;
    uint64_t offsets;
    uint64_t values;
    uint64_t bytes;
};
static_assert(sizeof(Header) == 40 && sizeof(SharedColumn) == 32, "Shared BHJ format 2 layout changed");

// Each column factory creates an independent shell, even when columns alias
// the same mapping. Unwind without allocating a duplicate-pointer set on OOM.
template <typename CreateColumn>
std::unique_ptr<VectorBatch> MakeOwnedBatch(int32_t rows, size_t columns, CreateColumn create)
{
    auto result = std::make_unique<VectorBatch>(rows);
    result->ResizeVectorCount(columns);
    try {
        for (size_t col = 0; col < columns; ++col) {
            result->SetVector(col, create(col));
        }
    } catch (...) {
        for (size_t col = 0; col < columns; ++col) {
            delete result->Get(col);
        }
        result->ClearVectors();
        throw;
    }
    return result;
}

size_t AlignShared(size_t bytes)
{
    return AddSize(bytes, 63) / 64 * 64;
}

// Sources stay owned and immutable by the caller for both sizing and writing passes.
// Visit encoded values directly: do not materialize N copied batches plus one merged batch.
bool SharedIsNull(BaseVector* vector, int row)
{
    return vector->IsNull(vector->GetEncoding() == OMNI_ENCODING_CONST ? 0 : row);
}

template <type::DataTypeId Id>
SharedColumn SizeSharedColumn(const std::vector<VectorBatch*>& batches, size_t col, size_t rows, size_t& cursor)
{
    using T = typename type::NativeType<Id>::type;
    SharedColumn column{};
    column.nulls = cursor = AlignShared(cursor);
    cursor = AddSize(cursor, NullsBuffer::CalculateNbytes(rows));
    if constexpr (std::is_same_v<T, std::string_view>) {
        column.offsets = cursor = AlignShared(cursor);
        cursor = AddSize(cursor, (rows + 1) * sizeof(int32_t));
        for (auto* batch : batches) {
            auto* vector = batch->Get(col);
            for (int row = 0; row < batch->GetRowCount(); ++row) {
                if (!SharedIsNull(vector, row)) {
                    column.bytes = AddSize(column.bytes, VectorHelper::GetFlatValue<Id>(vector, row).size());
                }
            }
        }
        Require<mem::SharedMemoryCapacityExceeded>(column.bytes <= INT32_MAX,
                                                   "Shared string column exceeds int32 offsets");
    } else {
        column.bytes = rows * sizeof(T);
    }
    column.values = cursor = AlignShared(cursor);
    cursor = AddSize(cursor, column.bytes);
    return column;
}

template <type::DataTypeId Id>
void WriteSharedColumn(const std::vector<VectorBatch*>& batches, size_t col, size_t rows, const SharedColumn& column,
                       uint8_t* address)
{
    using T = typename type::NativeType<Id>::type;
    memset(address + column.nulls, 0, NullsBuffer::CalculateNbytes(rows));
    size_t outputRow = 0;
    size_t stringBytes = 0;
    if constexpr (std::is_same_v<T, std::string_view>) {
        reinterpret_cast<int32_t*>(address + column.offsets)[0] = 0;
    }
    for (auto* batch : batches) {
        auto* vector = batch->Get(col);
        for (int row = 0; row < batch->GetRowCount(); ++row, ++outputRow) {
            Require(outputRow < rows, "Shared row count changed during serialization");
            const bool isNull = SharedIsNull(vector, row);
            if (isNull)
                address[column.nulls + outputRow / 8] |= uint8_t(1U << (outputRow % 8));
            T value{};
            if (!isNull)
                value = VectorHelper::GetFlatValue<Id>(vector, row);
            if constexpr (std::is_same_v<T, std::string_view>) {
                Require(value.size() <= column.bytes - stringBytes, "Shared source changed during serialization");
                if (!value.empty())
                    memcpy(address + column.values + stringBytes, value.data(), value.size());
                stringBytes += value.size();
                reinterpret_cast<int32_t*>(address + column.offsets)[outputRow + 1] = stringBytes;
            } else {
                memcpy(address + column.values + outputRow * sizeof(T), &value, sizeof(T));
            }
        }
    }
    if constexpr (std::is_same_v<T, std::string_view>) {
        Require(stringBytes == column.bytes, "Shared source changed during serialization");
    }
    Require(outputRow == rows, "Shared row count changed during serialization");
}

void CheckSharedRange(uint64_t offset, uint64_t bytes, size_t prefix, size_t total)
{
    Require(offset % 64 == 0 && offset >= prefix && offset <= total && bytes <= total - offset,
            "Shared column range outside payload or misaligned");
}

template <type::DataTypeId Id>
BaseVector* ReadSharedColumn(const SharedColumn& column, int rows, size_t prefix, size_t total,
                             const std::shared_ptr<mem::SharedMemoryMapping>& mapping,
                             const std::shared_ptr<void>& owner)
{
    using T = typename type::NativeType<Id>::type;
    CheckSharedRange(column.nulls, NullsBuffer::CalculateNbytes(rows), prefix, total);
    CheckSharedRange(column.values, column.bytes, prefix, total);
    auto nullStorage =
        mem::AlignedBuffer<uint8_t>::Borrow(mapping->address + column.nulls, NullsBuffer::CalculateNbytes(rows), owner);
    NullsBuffer nulls(rows, nullStorage);
    std::unique_ptr<BaseVector> result;
    if constexpr (std::is_same_v<T, StringView>) {
        // The dispatch macro instantiates this case even though CheckTypes rejects it.
        throw std::invalid_argument("Shared StringView columns are not supported");
    } else if constexpr (std::is_same_v<T, std::string_view>) {
        CheckSharedRange(column.offsets, (uint64_t(rows) + 1) * sizeof(int32_t), prefix, total);
        auto* offsets = reinterpret_cast<const int32_t*>(mapping->address + column.offsets);
        Require(column.bytes <= INT32_MAX && offsets[0] == 0 && offsets[rows] == static_cast<int32_t>(column.bytes),
                "Invalid shared string offsets");
        for (int row = 0; row < rows; ++row) {
            Require(offsets[row] >= 0 && offsets[row] <= offsets[row + 1], "Nonmonotonic shared offsets");
        }
        auto container = LargeStringContainer<std::string_view>::Borrow(
            rows, offsets, reinterpret_cast<const char*>(mapping->address + column.values), column.bytes, owner);
        result = std::make_unique<Vector<LargeStringContainer<std::string_view>>>(rows, container, &nulls, nullptr, Id);
    } else {
        Require(column.bytes == uint64_t(rows) * sizeof(T) && column.offsets == 0, "Invalid shared fixed-width column");
        auto values =
            mem::AlignedBuffer<T>::Borrow(reinterpret_cast<T*>(mapping->address + column.values), rows, owner);
        result = std::make_unique<Vector<T>>(rows, OMNI_FLAT, &nulls, values, nullptr, Id);
    }
    result->SetSliced(true); // constructors above account metadata only, matching the slice destructor
    return result.release();
}

// A non-byte-aligned Slice materializes a bitmap. Never keep that local
// allocation (or its source allocator) in an executor cache.
NullsBuffer CacheNulls(BaseVector* source, mem::OmniTaskMemoryPool* pool)
{
    auto* nulls = source->GetNullsBuffer();
    const int32_t size = source->GetSize();
    if (nulls->IsBorrowed())
        return NullsBuffer(size, nulls);
    NullsBuffer copy(size, nullptr, 0, pool ? pool->getBoundAllocator() : nullptr);
    copy.SetNulls(0, nulls, size);
    return copy;
}

template <type::DataTypeId Id>
BaseVector* TryPinColumn(BaseVector* source, mem::OmniTaskMemoryPool* pool)
{
    using T = typename type::NativeType<Id>::type;
    std::unique_ptr<BaseVector> result;
    if constexpr (std::is_same_v<T, StringView>) {
        return nullptr;
    } else if constexpr (std::is_same_v<T, std::string_view>) {
        using Strings = Vector<LargeStringContainer<std::string_view>>;
        auto* strings = dynamic_cast<Strings*>(source);
        auto container = strings ? unsafe::UnsafeStringVector::GetContainer(strings) : nullptr;
        if (!container || !container->IsBorrowed())
            return nullptr;
        auto nulls = CacheNulls(source, pool);
        result = std::make_unique<Strings>(source->GetSize(), container, &nulls, pool, Id);
    } else {
        auto* fixed = dynamic_cast<Vector<T>*>(source);
        auto values = fixed ? unsafe::UnsafeVector::GetValues(fixed) : nullptr;
        if (!values || !values->IsBorrowed())
            return nullptr;
        auto nulls = CacheNulls(source, pool);
        result = std::make_unique<Vector<T>>(source->GetSize(), OMNI_FLAT, &nulls, values, pool, Id);
    }
    result->SetSliced(true);
    result->SetOffset(source->GetOffset());
    result->SetDataType(source->GetDataType());
    return result.release();
}

BaseVector* CopyLocalColumn(BaseVector* column, int32_t rows, mem::OmniTaskMemoryPool* pool)
{
    if (column->GetEncoding() != OMNI_ENCODING_CONST)
        return VectorHelper::CopyVectorToPool(column, pool);
    // A constant may only carry one physical null bit and one value.
    std::unique_ptr<BaseVector> copy(VectorHelper::CreateFlatVector(pool, column->GetTypeId(), rows));
    copy->SetDataType(column->GetDataType());
    const bool isNull = column->IsNull(0);
    for (int32_t row = 0; row < rows; ++row) {
        if (isNull)
            VectorHelper::SetNull(copy.get(), row);
        else
            VectorHelper::CopyValue(column, 0, copy.get(), row);
    }
    return copy.release();
}
} // namespace

std::unique_ptr<VectorBatch> CopyOrPinBroadcastBatch(VectorBatch* source, mem::OmniTaskMemoryPool* cachePool)
{
    Require(source && source->GetRowCount() >= 0, "Invalid broadcast input batch");
    const auto rows = source->GetRowCount();
    return MakeOwnedBatch(rows, source->GetVectorCount(), [&](size_t col) -> BaseVector* {
        auto* column = source->Get(col);
        if (!column)
            return nullptr;
        Require(column->GetEncoding() == OMNI_ENCODING_CONST || column->GetSize() >= rows,
                "Broadcast input vector shorter than batch");
        // Neither a null task pool nor a sliced vector proves shared ownership.
        if (column->GetEncoding() == OMNI_FLAT && IsSharedType(column->GetTypeId())) {
            if (auto* view = DYNAMIC_TYPE_DISPATCH(TryPinColumn, column->GetTypeId(), column, cachePool))
                return view;
        }
        return CopyLocalColumn(column, rows, cachePool);
    });
}

std::string VectorBatchShMemSerde::Serialize(const std::vector<VectorBatch*>& batches, const std::vector<int>& types,
                                             const std::vector<int>& encodings, size_t maxMappedBytes,
                                             std::string* sharedName)
{
    return SerializeWithMode(batches, types, encodings, maxMappedBytes, sharedName, false);
}

std::string VectorBatchShMemSerde::SerializeWithMode(const std::vector<VectorBatch*>& batches,
                                                     const std::vector<int>& types, const std::vector<int>& encodings,
                                                     size_t maxMappedBytes, std::string* sharedName, bool nonCache)
{
    if (sharedName != nullptr)
        sharedName->clear();
    CheckTypes(types);
    Require(types.size() == encodings.size(), "Shared encoding width mismatch");
    for (int encoding : encodings)
        CheckSharedEncoding(encoding);
    std::string encoded;
    std::vector<VectorBatch*> sources;
    uint64_t rows = 0;
    for (auto* batch : batches) {
        Require(batch && batch->GetRowCount() >= 0, "Invalid shared input batch");
        if (!batch->GetRowCount())
            continue;
        Require(static_cast<size_t>(batch->GetVectorCount()) == types.size(), "Shared input column count mismatch");
        // The declaration describes the first nonempty batch. Format 2
        // flattens each subsequent batch using its own physical encodings.
        const bool first = sources.empty();
        std::vector<type::DataTypePtr> current;
        current.reserve(types.size());
        for (size_t col = 0; col < types.size(); ++col) {
            auto* vector = batch->Get(col);
            Require(vector && static_cast<int>(vector->GetTypeId()) == types[col] &&
                        (!first || static_cast<int>(vector->GetEncoding()) == encodings[col]),
                    "Shared input schema mismatch");
            const auto encoding = vector->GetEncoding();
            CheckSharedEncoding(encoding);
            Require(encoding == OMNI_ENCODING_CONST || vector->GetSize() >= batch->GetRowCount(),
                    "Shared input vector shorter than batch");
            auto dataType = vector->GetDataType();
            Require(!dataType || dataType->GetId() == vector->GetTypeId(), "Inconsistent shared input type metadata");
            current.push_back(dataType ? dataType : VectorHelper::GetDataType(vector));
        }
        auto currentEncoded = type::Serialize(current);
        if (encoded.empty())
            encoded = std::move(currentEncoded);
        else
            Require(encoded == currentEncoded, "Shared schemas differ");
        rows += batch->GetRowCount();
        Require(rows <= INT32_MAX - 64, "Shared row limit exceeded");
        sources.push_back(batch);
    }
    if (!rows)
        return "";
    Require(encoded.size() <= UINT32_MAX, "Shared schema too large");
    const size_t table = AddSize(sizeof(Header), encoded.size());
    const size_t prefix = AlignShared(AddSize(table, types.size() * sizeof(SharedColumn)));
    size_t total = prefix;
    std::vector<SharedColumn> columns;
    columns.reserve(types.size());
    for (size_t col = 0; col < types.size(); ++col) {
        columns.push_back(DYNAMIC_TYPE_DISPATCH(SizeSharedColumn, types[col], sources, col, rows, total));
    }
    Require<mem::SharedMemoryCapacityExceeded>(mem::SharedMemoryAllocationSize(total) <= maxMappedBytes,
                                               "Shared broadcast exceeds remaining mapped-byte budget");
    const auto name = nonCache ? mem::AllocateNonCacheSharedMemory(total) : mem::AllocateSharedMemory(total);
    std::shared_ptr<mem::SharedMemoryMapping> mapping;
    try {
        mapping = mem::MapSharedMemory(name);
        Require<std::runtime_error>(
            mapping && mapping->address && mapping->bytes == mem::SharedMemoryAllocationSize(total),
            "Invalid shared writer mapping");
        std::lock_guard<std::mutex> access(mapping->access);
        CheckAccess(name, PROT_READ | PROT_WRITE);
        Header header{
            Magic, total - prefix, rows, static_cast<uint32_t>(encoded.size()), static_cast<uint32_t>(types.size()), 2,
            0};
        memcpy(mapping->address, &header, sizeof(header));
        memcpy(mapping->address + sizeof(header), encoded.data(), encoded.size());
        // Use the checked layout from the sizing pass. Each write is bounded by
        // its own column, even if the source changes before publication.
        for (size_t col = 0; col < types.size(); ++col) {
            DYNAMIC_TYPE_DISPATCH(WriteSharedColumn, types[col], sources, col, rows, columns[col], mapping->address);
        }
        memcpy(mapping->address + table, columns.data(), columns.size() * sizeof(SharedColumn));
        if (nonCache)
            mem::SealNonCacheSharedMemory(name);
        else
            CheckAccess(name, PROT_READ);
        auto descriptor = nlohmann::json{
            {"shareMemoryName", name},
            {"vecBatchSize", mapping->bytes},
            {"rowCount", rows},
            {"vecCount", types.size()},
            {"formatVersion",
             2}}.dump();
        // Export identity without parsing JSON. Assignment failure is still covered by cleanup.
        if (sharedName != nullptr)
            *sharedName = name;
        return descriptor;
    } catch (...) {
        mapping.reset();
        mem::CleanupUnpublishedSharedMemory(name);
        throw;
    }
}

std::unique_ptr<VectorBatch> VectorBatchShMemSerde::Deserialize(const std::string& name, uint64_t rows,
                                                                const std::vector<int>& types, size_t mappedBytes)
{
    CheckTypes(types);
    Require(rows && rows <= INT32_MAX - 64 && mappedBytes >= sizeof(Header), "Invalid shared dimensions");
    auto mapping = mem::MapPublishedSharedMemory(name, mappedBytes);
    Require<std::runtime_error>(mapping && mapping->address && mapping->bytes == mappedBytes,
                                "Invalid published shared mapping");
    auto owner = mem::PinSharedMemoryForRead(name, mapping);
    Header header{};
    memcpy(&header, mapping->address, sizeof(header));
    const size_t table = AddSize(sizeof(header), header.schemaBytes);
    const size_t prefix = AlignShared(AddSize(table, types.size() * sizeof(SharedColumn)));
    Require(header.magic == Magic && header.version == 2 && header.rows == rows && header.columns == types.size() &&
                prefix <= mappedBytes && header.payloadBytes <= mappedBytes - prefix,
            "Invalid direct shared header");
    const auto* begin = mapping->address + sizeof(header);
    const auto schema = nlohmann::json::parse(begin, begin + header.schemaBytes);
    Require(schema.is_array() && schema.size() == types.size(), "Shared schema width mismatch");
    return MakeOwnedBatch(rows, types.size(), [&](size_t col) {
        auto dataType = ReadColumnType(schema.at(col), types[col]);
        SharedColumn column{};
        memcpy(&column, mapping->address + table + col * sizeof(column), sizeof(column));
        auto* view = DYNAMIC_TYPE_DISPATCH(ReadSharedColumn, types[col], column, static_cast<int>(rows), prefix,
                                           prefix + header.payloadBytes, mapping, owner);
        view->SetDataType(std::move(dataType));
        return view;
    });
}

std::unique_ptr<VectorBatch> VectorBatchShMemSerde::DeserializeSnapshot(const std::string& name, uint64_t rows,
                                                                        const std::vector<int>& types,
                                                                        size_t mappedBytes)
{
    auto view = Deserialize(name, rows, types, mappedBytes);
    return VectorHelper::CopyVectorBatchToPool(view.get(), nullptr);
}

} // namespace omniruntime::vec
