/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved. */
#include "max_complex_aggregator.h"

namespace omniruntime::op {
std::unique_ptr<Aggregator> MaxComplexAggregator::Create(const DataTypes &inputTypes, const DataTypes &outputTypes,
    std::vector<int32_t> &channels, bool rawIn, bool partialOut, bool isOverflowAsNull, type::DataTypeId colTypeId)
{
    if (inputTypes.GetType(0)->GetId() != outputTypes.GetType(0)->GetId()) {
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR", "Max complex: output col type not match input");
    }
    if (colTypeId != type::OMNI_ARRAY && colTypeId != type::OMNI_ROW) {
        throw omniruntime::exception::OmniException("UNSUPPORTED_ERROR",
            "Max complex: only ARRAY and ROW supported, got " + std::to_string(static_cast<int>(colTypeId)));
    }
    return std::unique_ptr<Aggregator>(new MaxComplexAggregator(inputTypes, outputTypes, channels,
        rawIn, partialOut, isOverflowAsNull, colTypeId, outputTypes.GetType(0)));
}

} // namespace omniruntime::op
