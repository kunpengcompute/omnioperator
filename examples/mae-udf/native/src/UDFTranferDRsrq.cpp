#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int TranferDRsrq(Int value)
{
    return !value || *value < 0 || *value > 127 ? std::nullopt : Int{(*value - 87) / 2};
}
} // namespace mae::udf
