#include "ub_policy.h"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <limits>
#include <stdexcept>
#include <string_view>
#include "remote_memory/remote_spill_memory.h"

namespace omniruntime::mem {
namespace {
std::string Normalize(std::string_view value)
{
    const auto start = value.find_first_not_of(" \t\r\n");
    if (start == std::string_view::npos)
        return {};
    std::string lower(value.substr(start, value.find_last_not_of(" \t\r\n") - start + 1));
    for (auto& c : lower)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return lower;
}

uint8_t ParseBorrowMask(std::string_view csv)
{
    if (Normalize(csv).empty())
        return 0;
    uint8_t mask = 0;
    size_t comma = 0;
    do {
        comma = csv.find(',');
        const auto name = Normalize(csv.substr(0, comma));
        if (name == "hashjoin")
            mask |= static_cast<uint8_t>(1U << static_cast<uint8_t>(UbOperator::HashJoin));
        else if (name == "hashagg")
            mask |= static_cast<uint8_t>(1U << static_cast<uint8_t>(UbOperator::HashAgg));
        else
            throw std::invalid_argument("Unsupported UB borrow operator: " + name + " (expected hashjoin or hashagg)");
        if (comma != std::string_view::npos)
            csv.remove_prefix(comma + 1);
    } while (comma != std::string_view::npos);
    return mask;
}

void RejectLegacyUbSpill(const std::string& spill)
{
    if (!Normalize(spill).empty()) {
        throw std::invalid_argument("spark.omni.ub.spill.operators is no longer supported: " + spill);
    }
}

uint64_t PoolBytes(const std::string& raw)
{
    const auto size = Normalize(raw);
    uint64_t bytes = 0;
    auto last = size.data() + size.size();
    const auto parsed = std::from_chars(size.data(), last, bytes);
    const std::string_view suffix(parsed.ptr, static_cast<size_t>(last - parsed.ptr));
    unsigned shift = 0;
    if (suffix == "k" || suffix == "kb" || suffix == "kib")
        shift = 10;
    else if (suffix == "m" || suffix == "mb" || suffix == "mib")
        shift = 20;
    else if (suffix == "g" || suffix == "gb" || suffix == "gib")
        shift = 30;
    else if (suffix == "t" || suffix == "tb" || suffix == "tib")
        shift = 40;
    else if (suffix == "p" || suffix == "pb" || suffix == "pib")
        shift = 50;
    else if (!suffix.empty() && suffix != "b")
        throw std::invalid_argument("Invalid UB pool size suffix");
    if (parsed.ec != std::errc{} || !bytes || bytes > (uint64_t(INT64_MAX) >> shift)) {
        throw std::invalid_argument("Invalid spark.omni.ub.pool.size");
    }
    return bytes << shift;
}
} // namespace

bool UbBackendCompiled() noexcept
{
#ifdef ENABLE_REMOTE_MEMORY
    return true;
#else
    return false;
#endif
}

void ValidateUbPolicyConfig(const std::string& borrow, const std::string& spill)
{
    RejectLegacyUbSpill(spill);
    (void)ParseBorrowMask(borrow);
}

UbPolicy ResolveUbPolicy(UbOperator op, const std::string& borrow, const std::string& spill,
                         const std::string& poolSize)
{
    ValidateUbPolicyConfig(borrow, spill);
    const uint8_t mask = ParseBorrowMask(borrow);
    UbPolicy policy{(mask & static_cast<uint8_t>(1U << static_cast<uint8_t>(op))) != 0};
    if (policy.borrow) {
        ConfigureTaskUbPool(PoolBytes(poolSize));
    }
    return policy;
}
} // namespace omniruntime::mem
