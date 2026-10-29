/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved. */
#include "min_complex_aggregator.h"

namespace omniruntime::op {
std::unique_ptr<Aggregator> MinComplexAggregator::Create(const DataTypes &inputTypes, const DataTypes &outputTypes,
    std::vector<int32_t> &channels, bool rawIn, bool partialOut, bool isOverflowAsNull, type::DataTypeId colTypeId)
{
    if (inputTypes.GetType(0)->GetId() != outputTypes.GetType(0)->GetId()) {
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR", "Min complex: output col type not match input");
    }
    if (colTypeId != type::OMNI_ARRAY && colTypeId != type::OMNI_ROW) {
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR",
            "Min complex: only ARRAY and ROW supported, got " + std::to_string(static_cast<int>(colTypeId)));
    }
    return std::unique_ptr<Aggregator>(new MinComplexAggregator(inputTypes, outputTypes, channels,
        rawIn, partialOut, isOverflowAsNull, colTypeId, outputTypes.GetType(0)));
}

} // namespace omniruntime::op
