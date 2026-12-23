/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 */

#include "RegistrationHelpers.h"
#include "vectorization/functions/GetStructField.h"

namespace omniruntime::vectorization {

void RegisterStructFunctions(const std::string &prefix)
{
    const std::vector<DataTypeId> outputTypes = {
        OMNI_BOOLEAN, OMNI_BYTE, OMNI_SHORT, OMNI_INT, OMNI_LONG, OMNI_FLOAT, OMNI_DOUBLE,
        OMNI_VARCHAR, OMNI_VARBINARY, OMNI_DATE32, OMNI_TIMESTAMP, OMNI_DECIMAL64, OMNI_DECIMAL128,
        OMNI_ARRAY, OMNI_MAP, OMNI_ROW};
    for (const auto outputType : outputTypes) {
        VectorFunction::RegisterVectorFunction(
            prefix + "get_struct_field", {OMNI_ROW, OMNI_INT}, outputType,
            std::make_shared<GetStructFieldFunction>());
    }
}
}
