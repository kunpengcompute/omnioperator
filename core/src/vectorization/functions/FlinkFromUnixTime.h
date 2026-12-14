/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved.
 * Description: Flink FROM_UNIXTIME vector function registration.
 */

#pragma once

#include <string>

namespace omniruntime::vectorization {
void RegisterFlinkFromUnixTimeFunction(const std::string &name);
}
