/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
 * Description: Filesystem interface used by join spill.
 */
#ifndef OMNI_RUNTIME_JOIN_SPILL_FILESYSTEM_H
#define OMNI_RUNTIME_JOIN_SPILL_FILESYSTEM_H

#if __has_include(<filesystem>)
#include <filesystem>
namespace omniruntime::op {
namespace spillfs = std::filesystem;
}
#else
#include <experimental/filesystem>
namespace omniruntime::op {
namespace spillfs = std::experimental::filesystem;
}
#endif

#endif // OMNI_RUNTIME_JOIN_SPILL_FILESYSTEM_H
