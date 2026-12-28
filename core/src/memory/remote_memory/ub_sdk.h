#ifndef OMNI_RUNTIME_UB_SDK_H
#define OMNI_RUNTIME_UB_SDK_H

// The SDK is optional even for a UB-capable binary running a local-only query.
// Resolve only on the first real UB call and keep the handle through atexit.
#include <dlfcn.h>
#include <cerrno>
#include <utility>
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wextern-c-compat"
#endif
#include "ubs_mem.h"
#include "ubs_mem_def.h"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

namespace omniruntime::mem::detail {
template <class Signature>
class UbFunction {
public:
    UbFunction(void* lib, const char* name) : fn_(lib ? reinterpret_cast<Signature>(dlsym(lib, name)) : nullptr) {}
    explicit operator bool() const noexcept
    {
        return fn_ != nullptr;
    }
    template <typename... Args>
    int operator()(Args&&... args) const
    {
        return fn_ ? fn_(std::forward<Args>(args)...) : ENOTSUP;
    }

private:
    Signature fn_;
};

struct UbSdkApi {
    void* lib = dlopen("libubsm_sdk.so", RTLD_NOW | RTLD_LOCAL);
#define OMNI_UB_FUNCTION(name)                  \
    UbFunction<decltype(&::ubsmem_##name)> name \
    {                                           \
        lib, "ubsmem_" #name                    \
    }
    OMNI_UB_FUNCTION(set_extern_logger);
    OMNI_UB_FUNCTION(init_attributes);
    OMNI_UB_FUNCTION(initialize);
    OMNI_UB_FUNCTION(finalize);
    OMNI_UB_FUNCTION(lookup_regions);
    OMNI_UB_FUNCTION(lookup_cluster_statistic);
    OMNI_UB_FUNCTION(local_nid_query);
    OMNI_UB_FUNCTION(shmem_lookup);
    OMNI_UB_FUNCTION(shmem_allocate);
    OMNI_UB_FUNCTION(shmem_deallocate);
    OMNI_UB_FUNCTION(shmem_map);
    OMNI_UB_FUNCTION(shmem_unmap);
    OMNI_UB_FUNCTION(shmem_set_ownership);
    OMNI_UB_FUNCTION(shmem_allocate_with_provider);
    OMNI_UB_FUNCTION(shmem_list_lookup);
#undef OMNI_UB_FUNCTION
};

inline const UbSdkApi& UbSdk()
{
    static const UbSdkApi api;
    return api;
}
} // namespace omniruntime::mem::detail
#endif
