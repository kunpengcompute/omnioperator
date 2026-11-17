/* Copyright (c) Huawei Technologies Co., Ltd. 2026-2026. All rights reserved. */
#pragma once

#include "complex_aggregator_util.h"
#include "vector/vector_copy.h"
#include <type_traits>
#include <unordered_map>

namespace omniruntime::op {
// Owns complete complex rows, independent of the input batches. Handles are plain
// data because aggregation states are transferred with memcpy, without destructors.
class ComplexValueStore {
    struct Page {
        std::unique_ptr<vec::BaseVector> values;
        int32_t rows = 0;
        int32_t references = 0;
    };

public:
    // Aggregate state offsets are byte packed by the operator.
#pragma pack(push, 1)
    struct Range {
        Page *page = nullptr;
        int32_t offset = 0;
        int32_t count = 0;
    };
#pragma pack(pop)
    static_assert(std::is_trivially_copyable<Range>::value, "Aggregate ranges must support memcpy transfer");
    static constexpr int32_t kPageRows = 128;

    explicit ComplexValueStore(type::DataTypePtr type) : type_(std::move(type)) {}

    static vec::BaseVector *Values(const Range &range) { return range.page->values.get(); }

    Range Share(const Range &range, int32_t offset, int32_t count)
    {
        ++range.page->references;
        return {range.page, range.offset + offset, count};
    }

    void Release(Range &range)
    {
        auto *page = range.page;
        range = {};
        if (page != nullptr && --page->references == 0) {
            if (appendPage_ == page) appendPage_ = nullptr;
            pages_.erase(page);
        }
    }

    // Each returned handle owns one reference. Callers splitting a copied batch
    // Share its subranges and then Release the original batch handle.
    Range CopyRows(vec::BaseVector *source, const std::vector<vec::copy::RowReference> &rows)
    {
        if (rows.empty()) return {};
        auto page = NewPage();
        // Preserve complex offsets and nested NULLs while retaining bulk copies
        // for the common contiguous ranges produced by ListAppender.
        page->values->Expand(static_cast<int32_t>(rows.size()));
        size_t row = 0;
        int32_t targetOffset = 0;
        while (row < rows.size()) {
            size_t end = row + 1;
            while (end < rows.size() && rows[end].source == rows[row].source &&
                rows[end].position == rows[end - 1].position + 1) {
                ++end;
            }
            if (rows[row].source == vec::copy::NULL_SOURCE) {
                for (size_t i = row; i < end; ++i) {
                    page->values->SetNull(targetOffset++);
                }
            } else if (rows[row].source == 0) {
                const auto length = static_cast<int32_t>(end - row);
                std::unique_ptr<vec::BaseVector> sourceRange(
                    source->Slice(rows[row].position, length, false));
                vec::VectorHelper::AppendVector(page->values.get(), targetOffset, sourceRange.get(), length);
                targetOffset += length;
            } else {
                for (size_t i = row; i < end; ++i) {
                    CopyOne(source, rows[i].position, page->values.get(), targetOffset++);
                }
            }
            row = end;
        }
        page->rows = static_cast<int32_t>(rows.size());
        return Save(std::move(page));
    }

    Range CopyRow(vec::BaseVector *source, int32_t row, bool sharePage = false)
    {
        Page *page = sharePage ? appendPage_ : nullptr;
        std::unique_ptr<Page> fresh;
        if (page == nullptr || page->rows == kPageRows) {
            fresh = NewPage();
            page = fresh.get();
        }
        const int32_t offset = page->rows;
        if (!copier_.TryAppend(source, row, 1, page->values.get(), offset)) {
            page->values->Expand(offset + 1);
            CopyOne(source, row, page->values.get(), offset);
        }
        if (fresh) pages_.emplace(page, std::move(fresh));
        ++page->rows;
        ++page->references;
        if (sharePage) appendPage_ = page;
        return {page, offset, 1};
    }

    void AppendTo(const Range &range, vec::BaseVector *target, int32_t offset) const
    {
        auto *source = Values(range);
        const auto typeId = type_->GetId();
        if (typeId == type::OMNI_ARRAY || typeId == type::OMNI_MAP || typeId == type::OMNI_ROW) {
            std::unique_ptr<vec::BaseVector> sourceRange(
                source->Slice(range.offset, range.count, false));
            target->Expand(offset + range.count);
            vec::VectorHelper::AppendVector(target, offset, sourceRange.get(), range.count);
            return;
        }
        if (!vec::copy::TryAppendRange(source, range.offset, range.count, target, offset)) {
            target->Expand(offset + range.count);
            for (int32_t row = 0; row < range.count; ++row) {
                ComplexSliceHolder slice(GetComplexColSlice(source, type_->GetId(), range.offset + row));
                SetComplexColValue(target, type_->GetId(), offset + row, slice.get());
            }
        }
    }

private:
    std::unique_ptr<Page> NewPage() const
    {
        auto page = std::make_unique<Page>();
        page->values.reset(vec::VectorHelper::CreateComplexVector(type_.get(), 0));
        return page;
    }

    Range Save(std::unique_ptr<Page> page)
    {
        auto *saved = page.get();
        saved->references = 1;
        const int32_t count = saved->rows;
        pages_.emplace(saved, std::move(page));
        return {saved, 0, count};
    }

    void CopyOne(vec::BaseVector *source, int32_t row, vec::BaseVector *target, int32_t offset) const
    {
        ComplexSliceHolder slice(CopyComplexRowAt(source, row, type_->GetId(), type_.get()));
        SetComplexColValue(target, type_->GetId(), offset, slice.get());
    }

    type::DataTypePtr type_;
    std::unordered_map<Page *, std::unique_ptr<Page>> pages_;
    Page *appendPage_ = nullptr;
    vec::copy::RangeCopier copier_;
};
} // namespace omniruntime::op
