#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int GetModifyAbnormalMrCnt(Int cause, Int result, Long node, Int cell, Int pci, Int frequency)
{
    return static_cast<int32_t>(IsAbnormal(cause) && IsAbnormal(result) && TargetEffective(node, cell, pci, frequency));
}
} // namespace mae::udf
