/*
 * Copyright (c) 2021-2024 Huawei Technologies Co., Ltd. All rights reserved.
 * OmniOperator is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan
 * PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *         http://license.coscl.org.cn/MulanPSL2
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY
 * KIND, EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO
 * NON-INFRINGEMENT, MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 *
 * Description: JNI common functions
 */

#ifndef JNI_COMMON_DEF_H
#define JNI_COMMON_DEF_H

#include <jni.h>
#include "util/omni_exception.h"

#define JNI_METHOD_START try {
// macro end

#define JNI_METHOD_END(fallBackExpr)                                                                                   \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }                                                                                                                  \
    // macro end

#define JNI_METHOD_END_WITH_EXPRS_RELEASE(fallBackExpr, toDeleteExprs)                                                 \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        Expr::DeleteExprs(toDeleteExprs);                                                                              \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }                                                                                                                  \
    // macro end

#define JNI_METHOD_END_WITH_MULTI_EXPRS(fallBackExpr, toDeleteExprs1, toDeleteExprs2)                                  \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        Expr::DeleteExprs(toDeleteExprs1);                                                                             \
        Expr::DeleteExprs(toDeleteExprs2);                                                                             \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }                                                                                                                  \
    // macro end

#define JNI_METHOD_END_WITH_THREE_EXPRS(fallBackExpr, toDeleteExprs1, toDeleteExprs2, toDeleteExprs3)                  \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        Expr::DeleteExprs(toDeleteExprs1);                                                                             \
        Expr::DeleteExprs(toDeleteExprs2);                                                                             \
        Expr::DeleteExprs(toDeleteExprs3);                                                                             \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }                                                                                                                  \
    // macro end

#define JNI_METHOD_END_WITH_COMPLEX_VECTOR(fallBackExpr, toDeleteType, toVector)                                       \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        delete (toDeleteType);                                                                                         \
        delete (toVector);                                                                                             \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }                                                                                                                  \
    // macro end

#define JNI_METHOD_END_WITH_OVERFLOW(fallBackExpr, overflowConfig)                                                     \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        delete (overflowConfig);                                                                                       \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }

#define JNI_METHOD_END_WITH_EXPRS_OVERFLOW(fallBackExpr, toDeleteExprs, overflowConfig)                                \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        Expr::DeleteExprs(toDeleteExprs);                                                                              \
        delete (overflowConfig);                                                                                       \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }

#define JNI_METHOD_END_WITH_MULTI_EXPRS_OVERFLOW(fallBackExpr, toDeleteExprs1, toDeleteExprs2, overflowConfig)         \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        Expr::DeleteExprs(toDeleteExprs1);                                                                             \
        Expr::DeleteExprs(toDeleteExprs2);                                                                             \
        delete (overflowConfig);                                                                                       \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }

#define JNI_METHOD_END_WITH_VECBATCH(fallBackExpr, toDeleteVecBatch)                                                   \
    }                                                                                                                  \
    catch (const std::exception &e)                                                                                    \
    {                                                                                                                  \
        VectorHelper::FreeVecBatch(toDeleteVecBatch);                                                                  \
        env->ThrowNew(omniRuntimeExceptionClass, e.what());                                                            \
        return fallBackExpr;                                                                                           \
    }

#ifdef __cplusplus
extern "C" {
#endif

extern jclass bufCls;
extern jclass traceUtilCls;
extern jclass omniRuntimeExceptionClass;
extern jmethodID traceUtilStackMethodId;

jclass CreateGlobalClassRef(JNIEnv *env, const char *className);

#ifdef __cplusplus
}
#endif
#endif
