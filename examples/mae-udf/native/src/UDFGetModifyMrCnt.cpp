#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int GetModifyMrCnt(Int cause, Long node, Int cell, Int pci, Int frequency)
{
    return static_cast<int32_t>(IsAbnormal(cause) && TargetEffective(node, cell, pci, frequency));
}
} // namespace mae::udf
