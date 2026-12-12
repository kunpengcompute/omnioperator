/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Registration for Flink-specific mathematical functions
 */

#include "../functions/FlinkMathFunctions.h"
#include "../functions/FlinkRandomFunctions.h"
#include "RegistrationHelpers.h"

namespace omniruntime::vectorization {

void RegisterFlinkMathFunctions(const std::string &prefix)
{
    RegisterFunction<FlinkAtan2Function, double, double, double>(
        prefix + "flink_atan2", {OMNI_DOUBLE, OMNI_DOUBLE}, OMNI_DOUBLE);
    RegisterFunction<FlinkSignFunction, double, double>(prefix + "flink_sign", {OMNI_DOUBLE}, OMNI_DOUBLE);
    RegisterFunction<FlinkDegreesFunction, double, double>(prefix + "flink_degrees", {OMNI_DOUBLE}, OMNI_DOUBLE);
    RegisterFunction<FlinkDecimalToDoubleFunction, double, int64_t, int32_t>(
        prefix + "flink_decimal_to_double", {OMNI_DECIMAL64, OMNI_INT}, OMNI_DOUBLE);
    RegisterFunction<FlinkDecimalToDoubleFunction, double, type::Decimal128, int32_t>(
        prefix + "flink_decimal_to_double", {OMNI_DECIMAL128, OMNI_INT}, OMNI_DOUBLE);
    RegisterFunction<FlinkLogFunction, double, double, double>(
        prefix + "flink_log", {OMNI_DOUBLE, OMNI_DOUBLE}, OMNI_DOUBLE);
    RegisterFunction<FlinkLog2Function, double, double>(prefix + "flink_log2", {OMNI_DOUBLE}, OMNI_DOUBLE);
    RegisterFunction<FlinkLog10Function, double, double>(prefix + "flink_log10", {OMNI_DOUBLE}, OMNI_DOUBLE);
    RegisterFunction<FlinkRoundDoubleFunction, double, double>(
        prefix + "flink_round_double", {OMNI_DOUBLE}, OMNI_DOUBLE);
    RegisterFunction<FlinkRoundDoubleFunction, double, double, int32_t>(
        prefix + "flink_round_double", {OMNI_DOUBLE, OMNI_INT}, OMNI_DOUBLE);
    // flink_rand() / flink_rand(seed) -> DOUBLE in [0,1), Flink RAND() / RAND(seed) semantics.
    // The dedicated name coexists with Velox/Spark "rand" in RegisterMath.cpp.
    // Seeded overload replicates java.util.Random for value-by-value parity with native Flink.
    RegisterFunction<FlinkRandFunction, double>(prefix + "flink_rand", {}, OMNI_DOUBLE);
    RegisterFunction<FlinkRandSeedFunction, double, int32_t>(prefix + "flink_rand", {OMNI_INT}, OMNI_DOUBLE);
    // rand_integer(bound) / rand_integer(seed, bound) -> INT in [0, bound), Flink semantics.
    // Seeded overload replicates java.util.Random for value-by-value parity with native Flink.
    RegisterFunction<FlinkRandIntegerFunction, int32_t, int32_t>(prefix + "rand_integer", {OMNI_INT}, OMNI_INT);
    RegisterFunction<FlinkRandIntegerSeedFunction, int32_t, int32_t, int32_t>(
        prefix + "rand_integer", {OMNI_INT, OMNI_INT}, OMNI_INT);
}

} // namespace omniruntime::vectorization
