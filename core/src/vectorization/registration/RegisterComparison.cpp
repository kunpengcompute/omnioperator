/*
* Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: visitor class for expressions
 */

#include "vectorization/functions/Comparisons.h"
#include "vectorization/functions/In.h"
#include "vectorization/functions/LeastGreatest.h"

namespace omniruntime::vectorization {
namespace {
void RegisterStringViewVarcharComparison(const std::string &name,
    const VectorFunctionFactory &maker)
{
    config::QueryConfig cfg;
    const std::vector<std::pair<DataTypeId, DataTypeId>> mixedPairs = {
        { OMNI_STRING_VIEW, OMNI_VARCHAR },
        { OMNI_VARCHAR, OMNI_STRING_VIEW },
    };
    for (const auto &[left, right] : mixedPairs) {
        const std::vector<DataTypeId> args = { left, right };
        VectorFunction::RegisterVectorFunction(name, args, OMNI_BOOLEAN, maker(name, args, cfg));
    }
}
} // namespace

void RegisterCompareFunctions(const std::string &prefix)
{
    VectorFunction::RegisterVectorFunctionFactory(ComparisonSignatures("equal"), makeEqualTo);
    VectorFunction::RegisterVectorFunctionFactory(ComparisonSignatures("notEqual"), makeNotEqualTo);
    VectorFunction::RegisterVectorFunctionFactory(ComparisonSignatures("greaterThan"), makeGreaterThan);
    VectorFunction::RegisterVectorFunctionFactory(ComparisonSignatures("greaterThanEqual"), makeGreaterThanOrEqual);
    VectorFunction::RegisterVectorFunctionFactory(ComparisonSignatures("lessThan"), makeLessThan);
    VectorFunction::RegisterVectorFunctionFactory(ComparisonSignatures("lessThanEqual"), makeLessThanOrEqual);
    RegisterComplexEquality();
    RegisterStringViewVarcharComparison("equal", makeEqualTo);
    RegisterStringViewVarcharComparison("notEqual", makeNotEqualTo);
    RegisterStringViewVarcharComparison("lessThan", makeLessThan);
    RegisterStringViewVarcharComparison("lessThanEqual", makeLessThanOrEqual);
    RegisterStringViewVarcharComparison("greaterThan", makeGreaterThan);
    RegisterStringViewVarcharComparison("greaterThanEqual", makeGreaterThanOrEqual);
    registerEqualNullSafeFunction(prefix);
    // Register Greatest and Least functions for all supported types
    VectorFunction::RegisterVectorFunctionFactory(GreatestSignatures(), makeGreatest);
    VectorFunction::RegisterVectorFunctionFactory(LeastSignatures(), makeLeast);
    
    registerIn(prefix);
}
}
