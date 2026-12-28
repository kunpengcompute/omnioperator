#ifndef OMNI_RUNTIME_SHARED_VECTOR_BATCH_H
#define OMNI_RUNTIME_SHARED_VECTOR_BATCH_H
#include <limits>
#include <memory>
#include <string>
#include <vector>
#include "vector/vector_batch.h"

namespace omniruntime::vec {
// The caller owns source throughout. Only mapped, read-only buffers may
// outlive the task without copying. All new vector shells use the cache pool.
std::unique_ptr<VectorBatch> CopyOrPinBroadcastBatch(VectorBatch* source, mem::OmniTaskMemoryPool* cachePool);

// Format 2 always publishes flat columns. DeserializeSnapshot explicitly
// materializes a writable local copy, Deserialize returns read-only views.
class VectorBatchShMemSerde {
public:
    std::string Serialize(const std::vector<VectorBatch*>& batches, const std::vector<int>& types,
                          const std::vector<int>& encodings, size_t maxMappedBytes = std::numeric_limits<size_t>::max(),
                          std::string* sharedName = nullptr);
    std::string SerializeWithMode(const std::vector<VectorBatch*>& batches, const std::vector<int>& types,
                                  const std::vector<int>& encodings, size_t maxMappedBytes, std::string* sharedName,
                                  bool nonCache);
    std::unique_ptr<VectorBatch> DeserializeSnapshot(const std::string& name, uint64_t rows,
                                                     const std::vector<int>& types, size_t mappedBytes);
    std::unique_ptr<VectorBatch> Deserialize(const std::string& name, uint64_t rows, const std::vector<int>& types,
                                             size_t mappedBytes);
};
} // namespace omniruntime::vec
#endif
