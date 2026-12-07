/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: Flink-compatible string case conversion (UPPER/LOWER) backed by the JVM.
 */

#include "flink_string_case.h"

#include <jni.h>

#include <mutex>
#include <string>

#include "udf/cplusplus/jni_util.h"

namespace omniruntime::vectorization {
namespace {
struct StringCaseJniState {
    bool initialized = false;
    jclass stringCls = nullptr;
    jclass charsetsCls = nullptr;
    jmethodID stringCtorBytesCharset = nullptr;
    jmethodID toUpperCase = nullptr;
    jmethodID toLowerCase = nullptr;
    jmethodID getBytesCharset = nullptr;
    jfieldID utf8Field = nullptr;
};

StringCaseJniState g_stringCaseState;
std::mutex g_stringCaseInitMutex;

bool HasAndClearException(JNIEnv *env)
{
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return true;
    }
    return false;
}

bool EnsureInitialized(JNIEnv *env)
{
    std::lock_guard<std::mutex> lock(g_stringCaseInitMutex);
    if (g_stringCaseState.initialized) {
        return true;
    }

    jclass localStringCls = env->FindClass("java/lang/String");
    const bool stringClsHasExc = HasAndClearException(env);
    if (localStringCls == nullptr || stringClsHasExc) {
        if (localStringCls != nullptr) {
            env->DeleteLocalRef(localStringCls);
        }
        return false;
    }
    jclass localCharsetsCls = env->FindClass("java/nio/charset/StandardCharsets");
    const bool charsetsClsHasExc = HasAndClearException(env);
    if (localCharsetsCls == nullptr || charsetsClsHasExc) {
        env->DeleteLocalRef(localStringCls);
        if (localCharsetsCls != nullptr) {
            env->DeleteLocalRef(localCharsetsCls);
        }
        return false;
    }

    jmethodID ctor = env->GetMethodID(localStringCls, "<init>", "([BLjava/nio/charset/Charset;)V");
    jmethodID upper = env->GetMethodID(localStringCls, "toUpperCase", "()Ljava/lang/String;");
    jmethodID lower = env->GetMethodID(localStringCls, "toLowerCase", "()Ljava/lang/String;");
    jmethodID getBytes = env->GetMethodID(localStringCls, "getBytes", "(Ljava/nio/charset/Charset;)[B");
    jfieldID utf8 = env->GetStaticFieldID(localCharsetsCls, "UTF_8", "Ljava/nio/charset/Charset;");
    const bool membersHaveExc = HasAndClearException(env);
    if (ctor == nullptr || upper == nullptr || lower == nullptr || getBytes == nullptr || utf8 == nullptr ||
        membersHaveExc) {
        env->DeleteLocalRef(localStringCls);
        env->DeleteLocalRef(localCharsetsCls);
        return false;
    }

    auto globalStringCls = static_cast<jclass>(env->NewGlobalRef(localStringCls));
    auto globalCharsetsCls = static_cast<jclass>(env->NewGlobalRef(localCharsetsCls));
    env->DeleteLocalRef(localStringCls);
    env->DeleteLocalRef(localCharsetsCls);
    const bool globalRefsHasExc = HasAndClearException(env);
    if (globalStringCls == nullptr || globalCharsetsCls == nullptr || globalRefsHasExc) {
        if (globalStringCls != nullptr) {
            env->DeleteGlobalRef(globalStringCls);
        }
        if (globalCharsetsCls != nullptr) {
            env->DeleteGlobalRef(globalCharsetsCls);
        }
        return false;
    }

    g_stringCaseState.stringCls = globalStringCls;
    g_stringCaseState.charsetsCls = globalCharsetsCls;
    g_stringCaseState.stringCtorBytesCharset = ctor;
    g_stringCaseState.toUpperCase = upper;
    g_stringCaseState.toLowerCase = lower;
    g_stringCaseState.getBytesCharset = getBytes;
    g_stringCaseState.utf8Field = utf8;
    g_stringCaseState.initialized = true;
    return true;
}

bool ConvertViaJvm(JNIEnv *env, const char *data, int32_t len, jmethodID caseMethod, std::string &out)
{
    jbyteArray inputArr = env->NewByteArray(len);
    const bool inputArrHasExc = HasAndClearException(env);
    if (inputArr == nullptr || inputArrHasExc) {
        if (inputArr != nullptr) {
            env->DeleteLocalRef(inputArr);
        }
        return false;
    }
    if (len > 0) {
        env->SetByteArrayRegion(inputArr, 0, len, reinterpret_cast<const jbyte *>(data));
        if (HasAndClearException(env)) {
            env->DeleteLocalRef(inputArr);
            return false;
        }
    }

    jobject inputCharset = env->GetStaticObjectField(g_stringCaseState.charsetsCls, g_stringCaseState.utf8Field);
    const bool inputCharsetHasExc = HasAndClearException(env);
    if (inputCharset == nullptr || inputCharsetHasExc) {
        env->DeleteLocalRef(inputArr);
        if (inputCharset != nullptr) {
            env->DeleteLocalRef(inputCharset);
        }
        return false;
    }

    auto inputStr = static_cast<jstring>(
        env->NewObject(g_stringCaseState.stringCls, g_stringCaseState.stringCtorBytesCharset, inputArr, inputCharset));
    env->DeleteLocalRef(inputArr);
    env->DeleteLocalRef(inputCharset);
    const bool inputStrHasExc = HasAndClearException(env);
    if (inputStr == nullptr || inputStrHasExc) {
        if (inputStr != nullptr) {
            env->DeleteLocalRef(inputStr);
        }
        return false;
    }

    auto outputStr = static_cast<jstring>(env->CallObjectMethod(inputStr, caseMethod));
    env->DeleteLocalRef(inputStr);
    const bool outputStrHasExc = HasAndClearException(env);
    if (outputStr == nullptr || outputStrHasExc) {
        if (outputStr != nullptr) {
            env->DeleteLocalRef(outputStr);
        }
        return false;
    }

    jobject outputCharset = env->GetStaticObjectField(g_stringCaseState.charsetsCls, g_stringCaseState.utf8Field);
    const bool outputCharsetHasExc = HasAndClearException(env);
    if (outputCharset == nullptr || outputCharsetHasExc) {
        env->DeleteLocalRef(outputStr);
        if (outputCharset != nullptr) {
            env->DeleteLocalRef(outputCharset);
        }
        return false;
    }

    auto outputArr = static_cast<jbyteArray>(
        env->CallObjectMethod(outputStr, g_stringCaseState.getBytesCharset, outputCharset));
    env->DeleteLocalRef(outputStr);
    env->DeleteLocalRef(outputCharset);
    const bool outputArrHasExc = HasAndClearException(env);
    if (outputArr == nullptr || outputArrHasExc) {
        if (outputArr != nullptr) {
            env->DeleteLocalRef(outputArr);
        }
        return false;
    }

    jsize outputSize = env->GetArrayLength(outputArr);
    if (HasAndClearException(env)) {
        env->DeleteLocalRef(outputArr);
        return false;
    }
    out.resize(static_cast<size_t>(outputSize));
    if (outputSize > 0) {
        env->GetByteArrayRegion(outputArr, 0, outputSize, reinterpret_cast<jbyte *>(&out[0]));
    }
    env->DeleteLocalRef(outputArr);
    return !HasAndClearException(env);
}
} // namespace

bool FlinkUnicodeCaseConvert(const char *data, int32_t len, bool toUpper, std::string &out)
{
    if (len < 0 || (data == nullptr && len > 0)) {
        return false;
    }

    bool asciiOnly = true;
    for (int32_t i = 0; i < len; ++i) {
        if ((static_cast<unsigned char>(data[i]) & 0x80) != 0) {
            asciiOnly = false;
            break;
        }
    }
    if (asciiOnly) {
        out.resize(static_cast<size_t>(len));
        for (int32_t i = 0; i < len; ++i) {
            char c = data[i];
            if (toUpper) {
                if (c >= 'a' && c <= 'z') {
                    c = static_cast<char>(c - ('a' - 'A'));
                }
            } else {
                if (c >= 'A' && c <= 'Z') {
                    c = static_cast<char>(c + ('a' - 'A'));
                }
            }
            out[static_cast<size_t>(i)] = c;
        }
        return true;
    }

    JNIEnv *env = JniUtil::GetJNIEnv();
    if (env == nullptr) {
        return false;
    }
    if (!EnsureInitialized(env)) {
        return false;
    }
    if (env->PushLocalFrame(16) != 0) {
        env->ExceptionClear();
        return false;
    }
    bool ok = ConvertViaJvm(env, data, len, toUpper ? g_stringCaseState.toUpperCase : g_stringCaseState.toLowerCase, out);
    env->PopLocalFrame(nullptr);
    return ok;
}
} // namespace omniruntime::vectorization
