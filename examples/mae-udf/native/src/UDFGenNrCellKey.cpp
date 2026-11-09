#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Long GenNrCellKey(Long node, Long cell)
{
    if (!node || !cell) {
        return std::nullopt;
    }
    return Signed64((static_cast<uint64_t>(*node) << 16) | (static_cast<uint64_t>(*cell) & UINT64_C(0xffff)));
}
} // namespace mae::udf
