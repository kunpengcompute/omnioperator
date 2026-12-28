#ifndef OMNI_RUNTIME_UB_POLICY_H
#define OMNI_RUNTIME_UB_POLICY_H

#include <cstdint>
#include <string>

namespace omniruntime::mem {
class OmniTaskMemoryPool;

enum class UbOperator : uint8_t {
    HashJoin,
    HashAgg
};
struct UbPolicy {
    bool borrow = false;
};

// Neither a pool size nor a compiled-in SDK is permission to use UB.
void ValidateUbPolicyConfig(const std::string& borrow, const std::string& spill);
UbPolicy ResolveUbPolicy(UbOperator op, const std::string& borrow, const std::string& spill,
                         const std::string& poolSize);
bool UbBorrowAllowed(const OmniTaskMemoryPool* pool) noexcept;
bool UbBackendCompiled() noexcept;
} // namespace omniruntime::mem
#endif
