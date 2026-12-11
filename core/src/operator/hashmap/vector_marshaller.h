/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2022-2023. All rights reserved.
 */

#ifndef OMNI_RUNTIME_VECTOR_MARSHALLER_H
#define OMNI_RUNTIME_VECTOR_MARSHALLER_H

#include <cstddef>
#include "vector/vector_batch.h"
#include "vector/dictionary_container.h"
#include "memory/simple_arena_allocator.h"
#include "type/string_ref.h"
#include "type/data_type.h"

namespace omniruntime {
using namespace type;
using namespace vec;
namespace op {
/**
 * deserialize not null value
 */
using VectorDeSerializer = const char *(*)(BaseVector *baseVector, int32_t rowIdx, const char *&begin);

using VectorSerializerIgnoreNull = bool (*)(BaseVector *baseVector, int32_t rowIdx,
    mem::SimpleArenaAllocator &arenaAllocator, type::StringRef &result);

using VectorSerializer = void (*)(BaseVector *baseVector, int32_t rowIdx, mem::SimpleArenaAllocator &arenaAllocator,
    type::StringRef &result);

using FixedKeyVectorSerializerIgnoreNull = bool (*)(BaseVector *baseVector, int32_t rowIdx, StringRef &result,
    size_t &pos);

using FixedKeyVectorSerializerIgnoreNullSimd = bool (*)(BaseVector *baseVector, int32_t rowIdx,
    std::vector<StringRef> &result, size_t &pos, int32_t joinRownum);

using SerializerFunc = void (*)(BaseVector *baseVector, int32_t rowIdx, mem::SimpleArenaAllocator &arenaAllocator,
                                type::StringRef &result);
using DeSerializerFunc = const char *(*)(BaseVector *baseVector, int32_t rowIdx, const char *&begin);

using VectorComparator = const bool (*)(BaseVector &baseVector, int32_t rowIdx, uint8_t *&begin);

template <type::DataTypeId id> char *DeserializeFromPointer(BaseVector *baseVector, int32_t rowIdx, const char *&begin);

VectorSerializer GetSparkPartitionKeySerializer(DataTypeId typeId);

extern std::vector<VectorSerializer> vectorSerializerCenter;
extern std::vector<VectorSerializer> dicVectorSerializerCenter;
extern std::vector<VectorComparator> dicVectorComparatorCenter;
extern std::vector<VectorSerializer> constVectorSerializerCenter;
extern std::vector<VectorComparator> constVectorComparatorCenter;
extern std::vector<VectorDeSerializer> vectorDeSerializerCenter;
extern std::vector<VectorComparator> vectorComparatorCenter;

extern std::unordered_map<DataTypeId, SerializerFunc> complexVectorSerializerCenter;
extern std::unordered_map<DataTypeId, DeSerializerFunc> complexVectorDeSerializerCenter;

extern std::vector<VectorSerializerIgnoreNull> vectorSerializerIgnoreNullCenter;
extern std::vector<VectorSerializerIgnoreNull> dicVectorSerializerIgnoreNullCenter;
extern std::vector<VectorSerializerIgnoreNull> constVectorSerializerIgnoreNullCenter;

extern std::vector<FixedKeyVectorSerializerIgnoreNull> vectorSerializerFixedKeysIgnoreNullCenter;
extern std::vector<FixedKeyVectorSerializerIgnoreNull> dicVectorSerializerFixedKeysIgnoreNullCenter;
extern std::vector<FixedKeyVectorSerializerIgnoreNull> constVectorSerializerFixedKeysIgnoreNullCenter;

extern std::vector<FixedKeyVectorSerializerIgnoreNullSimd> vectorSerializerFixedKeysIgnoreNullCenterSimd;
extern std::vector<FixedKeyVectorSerializerIgnoreNullSimd> dicVectorSerializerFixedKeysIgnoreNullCenterSimd;
extern std::vector<FixedKeyVectorSerializerIgnoreNullSimd> constVectorSerializerFixedKeysIgnoreNullCenterSimd;
}
}
#endif // OMNI_RUNTIME_VECTOR_MARSHALLER_H
