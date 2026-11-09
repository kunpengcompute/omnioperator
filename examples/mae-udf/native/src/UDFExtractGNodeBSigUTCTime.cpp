#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Long ExtractGNodeBSigUTCTime(Long timestamp, Int offset, Int adjust)
{
    if (!timestamp || !offset || !adjust) {
        return std::nullopt;
    }
    // Java adds the two int arguments before widening to long. Both additions wrap.
    const auto minutes = Signed32(static_cast<uint32_t>(*offset) + static_cast<uint32_t>(*adjust));
    return Signed64(static_cast<uint64_t>(*timestamp) + static_cast<uint64_t>(static_cast<int64_t>(minutes)) * 60000U);
}
} // namespace mae::udf
