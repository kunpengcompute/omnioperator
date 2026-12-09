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

#ifndef OMNI_RUNTIME_TRACE_UTIL_H
#define OMNI_RUNTIME_TRACE_UTIL_H

#include <string>
#include <sstream>
#include <execinfo.h>

#define ARRAY_LEN 16

class TraceUtil {
public:
    static std::string GetStack()
    {
        void *array[ARRAY_LEN];
        int stackNum = backtrace(array, ARRAY_LEN);
        if (stackNum < 1) {
            return "";
        }
        std::stringstream ss;
        char **stacktrace = backtrace_symbols(array, stackNum);
        for (int i = 1; i < stackNum - 1; ++i) {
            ss << stacktrace[i] << std::endl << "\t";
        }
        ss << stacktrace[stackNum - 1];
        free(stacktrace);
        return ss.str();
    }
};

#endif // OMNI_RUNTIME_TRACE_UTIL_H
