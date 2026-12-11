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
 * Description: JNI Operator Operations Source File
 */

#ifndef JNI_HELPER_H
#define JNI_HELPER_H
#ifdef __cplusplus

#include <jni.h>
#include "jni_common_def.h"

extern "C" {
#endif

/*
 * Class:     nova_hetu_omniruntime_utils_ShuffleHashHelper
 * Method:    ComputePartitionIds
 * Signature: ([JII)J
 */
JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_utils_ShuffleHashHelper_computePartitionIds(
    JNIEnv *env, jclass jClass, jlongArray vecAddrArray, jint partitionNum, jint rowCount);

#ifdef __cplusplus
}
#endif
#endif
