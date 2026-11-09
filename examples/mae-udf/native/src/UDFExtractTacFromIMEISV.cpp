#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int ExtractTacFromIMEISV(Binary input, Int method, Int start, Int end)
{
    if (!input || input->size() != 8 || !method || !start || !end) {
        return -1;
    }
    // Only the logical SQL BINARY payload is accessible. Valid Java slice ranges
    // are preserved; ranges outside that payload must fail rather than read memory.
    if (*start < 0 || *end < *start || *start > 8 || *end > 8) {
        throw std::out_of_range("UDFExtractTacFromIMEISV: slice outside the 8-byte IMEISV");
    }
    const bool hex = ((*method & 2) >> 1) != 1;
    const bool notReversed = (*method & 1) != 1;
    uint32_t result = 0;
    for (int32_t i = *start; i < *end; ++i) {
        const uint32_t b = static_cast<uint8_t>((*input)[i]);
        uint32_t value;
        if (!hex) {
            value = notReversed ? (b >> 4) * 10 + (b & 15) : (b & 15) * 10 + (b >> 4);
        } else {
            value = notReversed ? b : (b % 10) * 10 + b / 10;
        }
        result = result * 100U + value;
    }
    return Signed32(result);
}
} // namespace mae::udf
