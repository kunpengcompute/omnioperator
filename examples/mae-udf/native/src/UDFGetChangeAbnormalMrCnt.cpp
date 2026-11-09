#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int GetChangeAbnormalMrCnt(Int cause, Int result)
{
    return static_cast<int32_t>(IsAbnormal(cause) && IsAbnormal(result));
}
} // namespace mae::udf
