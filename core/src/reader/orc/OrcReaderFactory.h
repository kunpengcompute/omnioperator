#ifndef ORCREADERFACTORY_H
#define ORCREADERFACTORY_H
#include "reader/ReaderFactory.h"
#include "OrcReader.h"
#include "OrcFileOverride.hh"
#include <regex>
#include <unordered_map>
#include <algorithm>
#include <cctype>
#include <iterator>
#include <sstream>

#include "reader/filesystem/hdfs_file.h"
#include "util/debug.h"


namespace omniruntime::reader {

std::unique_ptr<OrcReader> Create(
    std::shared_ptr<FileContents> &contents,
    std::unique_ptr<ORCBufferInput> &&orcBufferInput,
    const std::shared_ptr<ReaderOptions> &options);

class OrcReaderFactory : public ReaderFactory {
public:
    OrcReaderFactory() : ReaderFactory() {}

    ~OrcReaderFactory() = default;

    std::unique_ptr<Reader> CreateReader(std::shared_ptr<ReaderOptions>& options) override
    {
        auto uri = options->GetUri();
        common::ReadMode readMode = options->GetReadMode();
        std::unique_ptr<::orc::InputStream> inputStream = readFileOverride(*uri, readMode);
        std::unique_ptr<ORCBufferInput> stream = std::make_unique<ORCBufferInput>(std::move(inputStream));
        auto* orcStream = dynamic_cast<ORCBufferInput*>(stream.get());
        if (!orcStream) {
            throw std::invalid_argument(
                "OrcReaderFactory: Invalid input types. Expected ORCBufferInput."
            );
        }

        std::unique_ptr<ORCBufferInput> derivedStream(orcStream);
        stream.release();

        std::shared_ptr<FileContents> emptyFileContents;
        auto orcReader = Create(emptyFileContents, std::move(derivedStream), options);
        orcReader->LogDiagnostics(uri->Path());
        std::vector<std::string> orcColumnNames = orcReader->getAllFiedsName();

        // Check if all ORC field names match _col\d+ pattern
        std::regex missingMetadataPattern("_col\\d+");
        bool isMissMetadata = true;
        for (const auto& fieldName : orcColumnNames) {
            if (!std::regex_match(fieldName, missingMetadataPattern)) {
                isMissMetadata = false;
                break;
            }
        }

        // Get Spark field names (assuming this is available from options or elsewhere)
        auto sparkAllColumnsList = options->GetAllColumnsList();
        auto originIncludedColumnsList = options->GetIncludedColumnsList();
        std::vector<std::string> sparkColumnNames(sparkAllColumnsList.begin(), sparkAllColumnsList.end());

        // Create mappings
        std::unordered_map<std::string, std::string> sparkOrcColumnsMapping;
        std::unordered_map<std::string, std::string> sparkColumnLowerMapping;
        for (const auto &name : sparkColumnNames) {
            auto normalized = name;
            std::transform(normalized.begin(), normalized.end(), normalized.begin(),
                [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            sparkColumnLowerMapping[normalized] = name;
        }

        if (isMissMetadata) {
            // Mapping by field index
            size_t minSize = std::min(sparkColumnNames.size(), orcColumnNames.size());
            for (size_t i = 0; i < minSize; i++) {
                sparkOrcColumnsMapping[sparkColumnNames[i]] = orcColumnNames[i];
            }
        } else {
            // Mapping by lower case
            std::unordered_map<std::string, std::string> orcColumnLowerMapping;
            for (const auto& orcColumnName : orcColumnNames) {
                std::string lowerOrcColumn = orcColumnName;
                std::transform(lowerOrcColumn.begin(), lowerOrcColumn.end(), lowerOrcColumn.begin(), ::tolower);
                orcColumnLowerMapping[lowerOrcColumn] = orcColumnName;
            }

            for (const auto& entry : sparkColumnLowerMapping) {
                auto it = orcColumnLowerMapping.find(entry.first);
                if (it != orcColumnLowerMapping.end()) {
                    sparkOrcColumnsMapping[entry.second] = it->second;
                }
            }
        }

        // Resolve both Java schema names and normalized Substrait scan names here.
        // Insert aliases after exact names, so exact matches retain priority.
        for (const auto &entry : sparkColumnLowerMapping) {
            const auto resolved = sparkOrcColumnsMapping.find(entry.second);
            if (resolved == sparkOrcColumnsMapping.end()) continue;
            sparkOrcColumnsMapping.emplace(entry.first, resolved->second);
        }

        // Use the mappings to update included columns list
        std::list<std::string> updateIncludedColumnsList;
        // Predicate indices refer to the original Spark list, including absent columns.
        // Resolve names without dropping slots; resolve batch indices after ORC selection.
        std::vector<std::string> predicateColumns;
        for (const auto& col : originIncludedColumnsList) {
            // ORC allows a top-level field name to contain '.', for example
            // `logHead.neId`. Resolve the complete field name first.
            auto mapIt = sparkOrcColumnsMapping.find(col);
            if (mapIt != sparkOrcColumnsMapping.end()) {
                updateIncludedColumnsList.push_back(mapIt->second);
                predicateColumns.push_back(mapIt->second);
                continue;
            }

            // If the complete name is absent, treat the name as a nested path.
            size_t dotPos = col.find('.');
            if (dotPos == std::string::npos) {
                predicateColumns.push_back(col);
                continue;
            }
            const std::string parentName = col.substr(0, dotPos);
            auto parentIt = sparkOrcColumnsMapping.find(parentName);
            if (parentIt != sparkOrcColumnsMapping.end()) {
                updateIncludedColumnsList.push_back(parentIt->second + col.substr(dotPos));
                predicateColumns.push_back(parentIt->second + col.substr(dotPos));
            } else {
                predicateColumns.push_back(col);
            }
        }

        if (::fs::ShouldLogHdfsFileRead(uri->Path())) {
            std::ostringstream originIncluded;
            for (const auto& col : originIncludedColumnsList) {
                if (originIncluded.tellp() > 0) {
                    originIncluded << ',';
                }
                originIncluded << col;
            }
            std::ostringstream mappedIncluded;
            for (const auto& col : updateIncludedColumnsList) {
                if (mappedIncluded.tellp() > 0) {
                    mappedIncluded << ',';
                }
                mappedIncluded << col;
            }
            std::ostringstream orcColumns;
            for (const auto& col : orcColumnNames) {
                if (orcColumns.tellp() > 0) {
                    orcColumns << ',';
                }
                orcColumns << col;
            }
            std::ostringstream sparkColumns;
            for (const auto& col : sparkColumnNames) {
                if (sparkColumns.tellp() > 0) {
                    sparkColumns << ',';
                }
                sparkColumns << col;
            }
            std::ostringstream sparkOrcMap;
            for (const auto& entry : sparkOrcColumnsMapping) {
                if (sparkOrcMap.tellp() > 0) {
                    sparkOrcMap << ',';
                }
                sparkOrcMap << entry.first << "->" << entry.second;
            }
            std::string diagMsg = "GLUTEN_ORC_READ_DIAG event=NATIVE_ORC_INCLUDE_COLUMNS "
                "reader_impl=current-omnioperator reader_side=native path=" + uri->Path() +
                " isMissMetadata=" + (isMissMetadata ? "true" : "false") +
                " spark_columns=[" + sparkColumns.str() + "]"
                " orc_columns=[" + orcColumns.str() + "]"
                " origin_included=[" + originIncluded.str() + "]"
                " mapped_included=[" + mappedIncluded.str() + "]"
                " spark_orc_mapping=[" + sparkOrcMap.str() + "]";
            LogWarn("%s", diagMsg.c_str());
        }

        orcReader->SetColumnNames(std::move(sparkOrcColumnsMapping), std::move(predicateColumns));
        options->SetIncludedColumnsList(updateIncludedColumnsList);
        // Stripe pruning and time rebasing must be ready before creating the row reader.
        options->ParseOrcMetadata();

        return std::move(orcReader);
    }
};
}

#endif //ORCREADERFACTORY_H
