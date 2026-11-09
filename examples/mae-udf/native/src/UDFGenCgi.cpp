#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Long GenCgi(Long plmnId, Long neId, Int cellId)
{
    if (!plmnId || !neId || !cellId) {
        return std::nullopt;
    }
    const int32_t plmn = Signed32(static_cast<uint32_t>(*plmnId));
    const int64_t mcc = plmn / 1000;
    const int64_t mnc = plmn % 1000;
    return Signed64((uint64_t{1} << 63) | (static_cast<uint64_t>(mcc) << 53) |
        (static_cast<uint64_t>(mnc) << 45) | (uint64_t{36} << 38) |
        (static_cast<uint64_t>(*neId) << 36) | static_cast<uint64_t>(static_cast<int64_t>(*cellId)));
}
} // namespace mae::udf
