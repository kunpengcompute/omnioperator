#ifndef OMNIOPERATORJIT_ORCREADER_H
#define OMNIOPERATORJIT_ORCREADER_H

#include <stdint-gcc.h>
#include <type/data_type.h>
#include <vector>
#include <unordered_map>
#include "reader/BufferInput.h"
#include "codegen/Options.h"
#include "reader/Reader.h"
#include "reader/ReaderFactory.h"
#include "reader/filesystem/filesystem.h"
#include "orc/RowReader/Reader.hh"
#include "codegen/Options.h"
#include "reader/common/PredicateUtil.h"
#include "orc/StripeStream.hh"

using ::orc::InputStream;
using ::orc::FileContents;
using ::orc::DataBuffer;
using omniruntime::type::RowType;

namespace omniruntime::reader {

class OrcRowReader : public omniruntime::reader::RowReader, public ::orc::RowReaderImpl {
public:
    OrcRowReader() = default;

    ~OrcRowReader() override = default;

    OrcRowReader(std::shared_ptr<FileContents> contents, const std::shared_ptr<ReaderOptions> &options,
        const std::unordered_map<std::string, std::string> &columnNames = {},
        const std::vector<std::string> &predicateColumns = {});


    /**
          * direct read VectorBatch in next
          * @param batch the batch to push
          * @param omniTypeId the omniTypeId to push
          * @param batchLen the max row count of batch
          * @return the row size read
     */
    uint64_t Next(uint64_t size, vec::VectorPtr &result) override {};

    uint64_t NextDirect(std::vector<BaseVector *> *batch, int *omniTypeId, uint64_t batchLen) override;

    uint64_t Next(std::vector<BaseVector *> **batch, int *omniTypeId, uint64_t batchLen) override;

    uint64_t LastReadRowPosition() const override
    {
        return previousRow;
    }

    void StartNextStripe();

private:
    void PrefetchSelectedStreams();

    void ProjectColumns(std::vector<BaseVector *> &columns, uint64_t rowCount);

    // ORC emits selected columns in file order; callers expect query order.
    std::vector<int> fileTypeIds_;
    std::vector<int32_t> outputColumnIndices_;
    std::vector<BaseVector *> projectedColumns_;
    bool needsColumnProjection_ = false;
    std::shared_ptr <FileContents> contents_;
    std::vector<BaseVector *> *batch;
    int *omniTypeId;
};

class OrcReader : public omniruntime::reader::Reader, public ::orc::ReaderImpl {
public:
    OrcReader() = default;

    ~OrcReader() override = default;

    OrcReader(std::shared_ptr<::orc::FileContents> contents, const std::shared_ptr<ReaderOptions>& options,
        uint64_t fileLength, uint64_t postscriptLength)
        : ::orc::ReaderImpl(contents, options->GetOrcReaderOptions(), fileLength, postscriptLength)
    {
        options_ = options;
        contents_ = contents;
    }

    std::unique_ptr<RowReader> CreateRowReader() override
    {
        auto rowReader = std::make_unique<OrcRowReader>(contents_, options_, columnNames_, predicateColumns_);
        return std::move(rowReader);
    }

    void LogDiagnostics(const std::string& path);

    void SetColumnNames(std::unordered_map<std::string, std::string> names,
        std::vector<std::string> predicateColumns)
    {
        columnNames_ = std::move(names);
        predicateColumns_ = std::move(predicateColumns);
    }

private:
    std::unordered_map<std::string, std::string> columnNames_;
    std::vector<std::string> predicateColumns_;
    std::shared_ptr<FileContents> contents_;
};

}
#endif
