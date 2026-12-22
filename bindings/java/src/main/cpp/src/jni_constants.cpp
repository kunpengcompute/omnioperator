/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2021-2024. All rights reserved.
 * Description: JNI Constants
 */

#include "jni_constants.h"

#ifndef OMNI_PRODUCT_VERSION
#error "OMNI_PRODUCT_VERSION must be provided by CMake from build.ini"
#endif
#ifndef OMNI_RUNTIME_VERSION
#error "OMNI_RUNTIME_VERSION must be provided by CMake from build.ini"
#endif

JNIEXPORT jstring JNICALL Java_nova_hetu_omniruntime_OmniLibs_getVersion(JNIEnv *env, jclass ignore)
{
    return (*env).NewStringUTF(
        "Product Name: Kunpeng BoostKit\nProduct Version: " OMNI_PRODUCT_VERSION
        "\nComponent Name: BoostKit-omniop\nComponent Version: " OMNI_RUNTIME_VERSION);
}