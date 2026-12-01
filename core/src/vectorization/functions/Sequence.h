/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 */
#pragma once

#include "vectorization/VectorFunction.h"

namespace omniruntime::vectorization {
std::shared_ptr<VectorFunction> MakeSequenceFunction(type::DataTypeId endpointType, size_t arity,
    type::DataTypeId step = type::OMNI_NONE);
}
