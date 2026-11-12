#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int GetChangeMrCnt(Int cause)
{
    return static_cast<int32_t>(IsAbnormal(cause));
}

Int ScalaGetChangeMrCnt(Int cause)
{
    if (!cause) {
        return std::nullopt;
    }
    return static_cast<int32_t>(IsX2CauseAbnormal(*cause));
}
} // namespace mae::udf
