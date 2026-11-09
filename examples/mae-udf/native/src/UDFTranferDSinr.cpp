#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int TranferDSinr(Int value)
{
    if (!value || *value < 0 || *value > 127) {
        return std::nullopt;
    }
    const int32_t result = (*value - 46) / 2;
    return result < -15 || result > 35 ? std::nullopt : Int{result};
}
} // namespace mae::udf
