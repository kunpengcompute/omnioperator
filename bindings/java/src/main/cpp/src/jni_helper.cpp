/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 * Description: JNI Operator Operations Source File
 */
#include <stdexcept>
#include <vector>
#include "jni_helper.h"
#include "operator/hash_util.h"
#include "vector/mixed_vector.h"

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_utils_ShuffleHashHelper_computePartitionIds(JNIEnv *env,
    jclass jClass, jlongArray vecAddrArray, jint partitionNum, jint rowCount)
{
    JNI_METHOD_START
    if (partitionNum <= 0 || rowCount < 0 || vecAddrArray == nullptr) {
        throw std::invalid_argument("Invalid partition count, row count or vector list");
    }
    const auto length = env->GetArrayLength(vecAddrArray);
    std::vector<jlong> addrs(length);
    if (length != 0) {
        env->GetLongArrayRegion(vecAddrArray, 0, length, addrs.data());
        if (env->ExceptionCheck()) {
            return 0;
        }
    }
    std::vector<omniruntime::vec::BaseVector *> vecs;
    vecs.reserve(length);
    for (auto addr : addrs) {
        auto *vec = reinterpret_cast<omniruntime::vec::BaseVector *>(addr);
        if (vec == nullptr || rowCount > vec->GetSize()) {
            throw std::invalid_argument("Partition hash row count exceeds input vector size");
        }
        vecs.push_back(vec);
    }
    auto result = omniruntime::op::HashUtil::ComputePartitionIds(vecs, partitionNum, rowCount);
    return reinterpret_cast<jlong>(result.release());
    JNI_METHOD_END(0)
}

JNIEXPORT jlong JNICALL Java_nova_hetu_omniruntime_utils_ShuffleHashHelper_computeMixedPartitionIds(JNIEnv *env,
    jclass jClass, jlong jVecBatchAddress, jint partitionNum, jint rowCount)
{
    if (partitionNum == 0) {
        env->ThrowNew(omniRuntimeExceptionClass, "PartitionNum should not be 0");
        return 0;
    }
    auto mixedVectorBatch = reinterpret_cast<omniruntime::vec::MixedVectorBatch *>(jVecBatchAddress);
    auto ret = omniruntime::op::HashUtil::ComputePartitionIdsMixed(*mixedVectorBatch, partitionNum, rowCount);
    return (jlong)ret.release();
}