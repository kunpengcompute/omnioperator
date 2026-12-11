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
 * Description: Test Native Class
 */

#pragma once

#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace omniruntime {
template <typename T> void ToStringVector(std::vector<std::string> &vec, T &&arg)
{
    std::ostringstream oss;
    oss << (std::forward<T>(arg));
    vec.push_back(oss.str());
}

template <typename T, typename... Args> void ToStringVector(std::vector<std::string> &vec, T &&arg, Args &&...args)
{
    ToStringVector(vec, std::forward<T>(arg));
    ToStringVector(vec, std::forward<Args>(args)...);
}

template <typename... Args> std::string Format(const std::string &fmt, Args &&...args)
{
    if constexpr (sizeof...(Args) == 0) {
        return fmt;
    } else {
        std::vector<std::string> argVec;
        ToStringVector(argVec, std::forward<Args>(args)...);

        std::ostringstream oss;
        std::size_t argIndex = 0;
        for (std::size_t i = 0; i < fmt.size(); ++i) {
            if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '}') {
                if (argIndex < argVec.size()) {
                    oss << argVec[argIndex++];
                    ++i;
                } else {
                    throw std::runtime_error("Not enough arguments for format string");
                }
            } else {
                oss << fmt[i];
            }
        }
        return oss.str();
    }
}
} // namespace omniruntime
