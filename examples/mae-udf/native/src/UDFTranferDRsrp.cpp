#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int TranferDRsrp(Int value)
{
    return !value || *value < 0 || *value > 127 ? std::nullopt : Int{*value - 156};
}
} // namespace mae::udf
