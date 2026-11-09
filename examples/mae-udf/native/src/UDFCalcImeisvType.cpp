#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
Int CalcImeisvType(Binary input)
{
    if (!input || input->size() != 8) {
        return std::numeric_limits<int32_t>::max();
    }
    auto byte = [&](size_t i) { return static_cast<uint8_t>((*input)[i]); };
    auto hex = [](uint8_t c) {
        // Java Character.isDigit on an unsigned byte only accepts ASCII digits.
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    };
    const auto first = byte(0);
    if (first == 99) {
        return 0;
    }
    return (static_cast<int32_t>(hex(byte(5)) && hex(byte(6))) << 1) |
        static_cast<int32_t>(first != 86 && first != 35 && first != 1);
}
} // namespace mae::udf
