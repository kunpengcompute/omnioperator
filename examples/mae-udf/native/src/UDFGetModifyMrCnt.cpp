#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int GetModifyMrCnt(Int cause, Long node, Int cell, Int pci, Int frequency)
{
    return static_cast<int32_t>(IsAbnormal(cause) && TargetEffective(node, cell, pci, frequency));
}

bool IsScalaNrTargetEffective(Long node, Int cell, Int pci, Int frequency)
{
    return node && cell && pci && frequency && *node >= 0 && *node <= 4294967295LL &&
        *cell >= 0 && *cell <= 16383 && *pci >= 0 && *pci <= 1007 &&
        *frequency >= 0 && *frequency <= 3279165;
}

Int ScalaGetModifyMrCnt(Int cause, bool targetEffective)
{
    if (!cause) {
        return std::nullopt;
    }
    return static_cast<int32_t>(targetEffective && IsX2CauseAbnormal(*cause));
}
} // namespace mae::udf
