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
 * @Description: md5 function implementations
 */

#ifndef OMNI_RUNTIME_MD5_H
#define OMNI_RUNTIME_MD5_H

#include <iostream>
#include <cstring>
#include <libboundscheck/include/securec.h>

namespace omniruntime::codegen::function {
class Md5Function {
public:
    static constexpr int MD5_HASH_LENGTH_BINARY = 16;

    Md5Function(const char *data, uint64_t len) { MD5Update(data, len); }

    //! Write the 16-byte (binary) digest to the specified location
    void Finish(unsigned char *outDigest);

    // Write the 32-character digest (in hexadecimal format) to the specified location
    void FinishHex(char *outDigest);

private:
    void MD5Update(const char *data, uint64_t len);

    static void DigestToBase16(const unsigned char *digest, char *zBuf);

    unsigned int buf[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
    unsigned int bits[2] = {0, 0};
    unsigned char in[64] = {0};
};
} // namespace omniruntime::codegen::function
#endif // OMNI_RUNTIME_MD5_H
