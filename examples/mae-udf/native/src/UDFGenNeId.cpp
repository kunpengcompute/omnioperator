#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Long GenNeId(Int input)
{
    return input ? Long{static_cast<int64_t>(static_cast<uint32_t>(*input))} : std::nullopt;
}
} // namespace mae::udf
