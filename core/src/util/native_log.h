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
 * Description: JNI Native Log Header
 */

#ifndef OMNI_RUNTIME_NATIVE_LOG_H
#define OMNI_RUNTIME_NATIVE_LOG_H

#include "jni.h"

#ifdef __cplusplus
extern "C" {
#endif

extern jmethodID logWarnId;
extern jmethodID logErrorId;
extern jmethodID logInfoId;
extern jmethodID logDebugId;
extern JavaVM *localJVM;
extern jobject oplogObj;
extern int g_logLevel;
extern bool g_isDebugEnable;

JNIEXPORT void JNICALL Java_nova_hetu_omniruntime_utils_NativeLog_initLog(JNIEnv *env, jclass jclz);

#ifdef __cplusplus
}
#endif
#endif // OMNI_RUNTIME_NATIVE_LOG_H
