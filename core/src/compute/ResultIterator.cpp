/*
 * Copyright (c) Huawei Technologies Co., Ltd. 2025-2025. All rights reserved.
 */

#include "ResultIterator.h"
#include "vector/vector_helper.h"

namespace omniruntime {

ResultIterator::~ResultIterator()
{
    vec::VectorHelper::FreeVecBatch(next_);
}

ResultIterator &ResultIterator::operator=(ResultIterator &&in) noexcept
{
    if (this == &in) {
        return *this;
    }

    vec::VectorHelper::FreeVecBatch(next_);
    iter_ = std::move(in.iter_);
    next_ = in.next_;
    exportNanos_ = in.exportNanos_;
    in.next_ = nullptr;
    return *this;
}

} // namespace gluten
