#include "udf/MaeUdfFunctions.h"

namespace mae::udf {
String ShardByLonLat(Long longitude, Long latitude)
{
    if (!longitude || !latitude) {
        return std::nullopt;
    }
    return std::to_string(*longitude) + "-" + std::to_string(*latitude);
}
} // namespace mae::udf
