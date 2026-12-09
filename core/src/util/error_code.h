/*
 * Copyright (c) 2026 Huawei Technologies Co., Ltd.
 * OmniOperator is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 */

/*
 * @Description: vector batch spiller implements
 */

#ifndef OMNI_RUNTIME_ERROR_CODE_H
#define OMNI_RUNTIME_ERROR_CODE_H

#include <string>

namespace omniruntime {
namespace op {
enum class ErrorCode {
    SUCCESS = 0,
    EMPTY_PATH,
    INVALID_PATH,
    PATH_EXIST,
    MKDIR_FAILED,
    DISK_STAT_FAILED,
    DISK_SPACE_NOT_ENOUGH,
    MKSTEMP_FAILED,
    UNLINK_FAILED,
    WRITE_FAILED,
    EXCEED_SPILL_THRESHOLD,
    READ_FAILED,
    LOAD_LAZY_VECTOR_FAILED,
    MEM_CAP_EXCEEDED,
    JVM_FAILED,
    UNSUPPORTED
};

std::string &GetErrorCode(const ErrorCode &errorCode);

std::string &GetErrorMessage(const ErrorCode &errorCode);
} // namespace op
} // namespace omniruntime
#endif // OMNI_RUNTIME_ERROR_CODE_H
