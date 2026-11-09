#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
String GenCGIStr(Long input)
{
    if (!input) {
        return std::nullopt;
    }
    const uint64_t cgi = static_cast<uint64_t>(*input);
    if ((cgi & (uint64_t{1} << 63)) == 0) {
        return std::to_string(*input);
    }
    // These masks and shifts intentionally match the supplied Java exactly.
    const auto mcc = (cgi & UINT64_C(0x001FFC0000000000)) >> 53;
    const auto mnc = (cgi & UINT64_C(0x000003FE00000000)) >> 45;
    const auto cellIdLen = (cgi & UINT64_C(0x00000001FC000000)) >> 38;
    const auto nodeCell = cgi & UINT64_C(0x000000003FFFFFFF);
    const auto shift = cellIdLen & 63;
    const auto node = nodeCell >> shift;
    const auto cell = Signed32(static_cast<uint32_t>(nodeCell & ((uint64_t{1} << shift) - 1)));
    const std::string mncString = (mnc < 100 ? "0" : "") + std::to_string(mnc);
    return std::to_string(mcc) + "-" + mncString + "-" + std::to_string(node) + "-" + std::to_string(cell);
}
} // namespace mae::udf
