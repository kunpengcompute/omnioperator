#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int GetModifyAbnormalMrCnt(Int cause, Int result, Long node, Int cell, Int pci, Int frequency)
{
    return static_cast<int32_t>(IsAbnormal(cause) && IsAbnormal(result) && TargetEffective(node, cell, pci, frequency));
}

Int ScalaGetModifyAbnormalMrCnt(Int cause, Int result, bool targetEffective)
{
    if (!cause || !result) {
        return std::nullopt;
    }
    return static_cast<int32_t>(
        targetEffective && IsX2CauseAbnormal(*cause) && (*result == 1 || *result == 3 || *result == 4));
}
} // namespace mae::udf
