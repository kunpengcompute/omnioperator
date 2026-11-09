#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int GetChangeMrCnt(Int cause)
{
    return static_cast<int32_t>(IsAbnormal(cause));
}
} // namespace mae::udf
