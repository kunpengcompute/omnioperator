#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int GetChangeAbnormalMrCnt(Int cause, Int result)
{
    return static_cast<int32_t>(IsAbnormal(cause) && IsAbnormal(result));
}

Int ScalaGetChangeAbnormalMrCnt(Int cause, Int result)
{
    if (!cause || !result) {
        return std::nullopt;
    }
    return static_cast<int32_t>(IsX2CauseAbnormal(*cause) && (*result == 1 || *result == 2));
}
} // namespace mae::udf
