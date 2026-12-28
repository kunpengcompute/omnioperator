#ifndef OMNI_RUNTIME_SHARED_MEMORY_H
#define OMNI_RUNTIME_SHARED_MEMORY_H
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace omniruntime::mem {
// Distinguish a clean resource miss from malformed input, setup and cleanup failures.
class SharedMemoryUnavailable : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class SharedMemoryCapacityExceeded : public std::invalid_argument {
public:
    using std::invalid_argument::invalid_argument;
};

class SharedMemoryCleanupError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

class SharedMemoryMapping {
public:
    uint8_t* address = nullptr;
    size_t bytes = 0;
    bool usable = true;
    size_t directViews = 0; // guarded by the named-object registry mutex
    std::mutex access;
};

// Enter without the pool mutex. Named objects have their own registry. The
// pool can check HasSharedMemoryObjects() without entering that registry.
size_t SharedMemoryAllocationSize(size_t bytes);
std::string AllocateSharedMemory(size_t bytes);
// BHJ-only. The unpublished producer writes once, then retains a read-only mapping.
std::string AllocateNonCacheSharedMemory(size_t bytes);
void SealNonCacheSharedMemory(const std::string& name);
std::shared_ptr<SharedMemoryMapping> MapSharedMemory(const std::string& name, size_t expectedBytes = 0);
// A published v2 descriptor carries the full SDK mapping length.
std::shared_ptr<SharedMemoryMapping> MapPublishedSharedMemory(const std::string& name, size_t mappedBytes);
size_t GetSharedMemorySize(const std::string& name);
std::shared_ptr<void> PinSharedMemoryView(const std::shared_ptr<SharedMemoryMapping>& mapping);
std::shared_ptr<void> PinSharedMemoryForRead(const std::string& name,
                                             const std::shared_ptr<SharedMemoryMapping>& mapping);
bool SetSharedMemoryAccess(const std::string& name, int protection);
bool UnmapSharedMemory(const std::string& name);
bool UnmapAllSharedMemory();
bool ReleaseSharedMemory(const std::string& name);
// Only for creator objects whose descriptor has NOT been published to consumers.
// Mark before deletion so even an exceptional cleanup retains a retryable record.
bool ReleaseUnpublishedSharedMemory(const std::string& name);
void CleanupUnpublishedSharedMemory(const std::string& name);
size_t PendingSharedMemoryCleanupBytes();
bool RetryPendingSharedMemoryCleanup();
std::vector<std::string> RemoteMemoryTopology();

struct SharedMemoryTestHooks {
    std::function<int(const char*, size_t*)> lookupFn;
    std::function<int(const char*, size_t, int, void**)> mapFn;
    std::function<int(const char*, void*, size_t, int)> setOwnershipFn;
    std::function<int(void*, size_t)> unmapFn;
    std::function<int(const char*)> deallocateFn;
    // Mock the physical allocation in either build, including optional PMD fallback.
    std::function<int(const char*, size_t, bool)> allocateFn;
    bool tryPmd = false;
};

void SetSharedMemoryTestHooksForTest(SharedMemoryTestHooks hooks);
void RegisterSharedMemoryForTest(const std::string& name, std::shared_ptr<SharedMemoryMapping> mapping, bool creator,
                                 bool nonCache = false);
void ResetSharedMemoryForTest();
} // namespace omniruntime::mem
#endif
