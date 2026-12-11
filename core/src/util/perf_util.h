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
 * Description: Inner supported aggregators source file
 */

#ifndef OMNI_RUNTIME_PERF_UTIL_H
#define OMNI_RUNTIME_PERF_UTIL_H

class PerfUtil {
public:
    void Init();

    void Start() const;

    void Stop() const;

    void Reset() const;

    long long GetData() const;

    ~PerfUtil();

private:
    int fd;
    bool initialized;
};

#endif // OMNI_RUNTIME_PERF_UTIL_H
