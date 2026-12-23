/* Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved. */
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include "operator/aggregation/container_vector.h"
#include "type/data_type.h"
#include "type/data_types.h"
#include "vector/array_vector.h"
#include "vector/map_vector.h"
#include "vector/row_vector.h"
#include "vector/vector_batch.h"

namespace omniruntime::vec {
// Per-kernel evidence, never process-global: separate tasks/attempts must not share it.
// The same validator is used at native pipeline and JNI batch boundaries.
class StringViewAudit {
public:
    explicit StringViewAudit(std::string mode) : mode_(std::move(mode))
    {
        if (mode_ != "off" && mode_ != "report" && mode_ != "strict") {
            throw std::invalid_argument("Invalid StringView audit mode: " + mode_);
        }
    }
    bool Enabled() const
    {
        return mode_ != "off";
    }

    void Declare(const std::string& edge, const type::DataTypes& types)
    {
        if (!Enabled())
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        auto& record = records_[edge];
        auto schema = nlohmann::json::array();
        for (int32_t i = 0; i < types.GetSize(); ++i) {
            if (!types.GetType(i)) {
                Fail(edge + ": missing declared column type", record);
                schema.push_back(nullptr);
                continue;
            }
            CheckDeclaration(*types.GetType(i), edge + "/" + std::to_string(i), record);
            schema.push_back(TypeSchema(*types.GetType(i)));
        }
        record.expected = schema;
    }

    void Check(const std::string& edge, VectorBatch* batch)
    {
        if (!Enabled() || batch == nullptr)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        auto& record = records_[edge];
        auto actual = nlohmann::json::array();
        for (int32_t i = 0; i < batch->GetVectorCount(); ++i) {
            actual.push_back(CheckVector(batch->Get(i), edge + "/" + std::to_string(i), record));
        }
        if (!record.actual.is_null() && record.actual != actual) {
            Fail(edge + ": physical schema changed between batches", record);
        }
        if (!record.expected.is_null() && record.expected.size() != actual.size()) {
            Fail(edge + ": declared/actual column counts differ", record);
        }
        if (!record.expected.is_null()) {
            for (size_t i = 0; i < std::min(record.expected.size(), actual.size()); ++i) {
                Compare(record.expected[i], actual[i], edge + "/" + std::to_string(i), record);
            }
        }
        record.actual = std::move(actual);
        ++record.batches;
        record.rows += batch->GetRowCount();
    }

    void ObserveFilter(const std::string& edge, uint64_t calls, uint64_t rows, uint64_t maxRows, uintptr_t observer = 0)
    {
        if (!Enabled())
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        auto& record = records_[edge];
        auto& previous = record.observers[observer];
        // Multiple drivers report cumulative counters for the same plan node. Add only each
        // instance's new work; repeated observations and zero-counter wrappers cannot erase it.
        record.filterCalls += calls >= previous[0] ? calls - previous[0] : calls;
        record.filterRows += rows >= previous[1] ? rows - previous[1] : rows;
        record.filterMaxRows = std::max(record.filterMaxRows, maxRows);
        previous = {calls, rows};
        record.filter = {{"calls", record.filterCalls},
                         {"candidate_rows", record.filterRows},
                         {"max_batch_rows", record.filterMaxRows}};
    }

    nlohmann::json Snapshot() const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto edges = nlohmann::json::array();
        for (const auto& [edge, r] : records_) {
            edges.push_back({{"edge", edge},
                             {"expected", r.expected},
                             {"actual", r.actual},
                             {"batches", r.batches},
                             {"rows", r.rows},
                             {"errors", r.errors},
                             {"join_filter", r.filter},
                             {"encodings", r.encodings},
                             {"status", !r.errors.empty() ? "FAIL" : (r.rows == 0 ? "UNOBSERVED" : "PASS")}});
        }
        return {{"schema_version", 1}, {"mode", mode_}, {"edges", edges}};
    }

private:
    static nlohmann::json TypeSchema(const type::DataType& t)
    {
        nlohmann::json result = {{"id", t.GetId()}};
        if (auto a = dynamic_cast<const type::ArrayType*>(&t))
            result["elementType"] = TypeSchema(*a->ElementType());
        if (auto m = dynamic_cast<const type::MapType*>(&t)) {
            result["key"] = TypeSchema(*m->Key());
            result["value"] = TypeSchema(*m->Value());
        }
        if (auto row = dynamic_cast<const type::RowType*>(&t)) {
            result["children"] = nlohmann::json::array();
            for (size_t i = 0; i < row->size(); ++i)
                result["children"].push_back(TypeSchema(*row->childAt(i)));
        }
        if (auto container = dynamic_cast<const type::ContainerDataType*>(&t)) {
            result["children"] = nlohmann::json::array();
            for (int32_t i = 0; i < container->GetSize(); ++i)
                result["children"].push_back(TypeSchema(*container->GetFieldType(i)));
        }
        return result;
    }
    struct Record {
        nlohmann::json filter;
        std::map<uintptr_t, std::array<uint64_t, 2>> observers;
        std::map<std::string, std::map<std::string, uint64_t>> encodings;
        uint64_t filterCalls{0}, filterRows{0}, filterMaxRows{0};
        nlohmann::json expected;
        nlohmann::json actual;
        uint64_t batches{0};
        uint64_t rows{0};
        std::vector<std::string> errors;
    };
    void Fail(const std::string& message, Record& r)
    {
        if (std::find(r.errors.begin(), r.errors.end(), message) == r.errors.end())
            r.errors.push_back(message);
        if (mode_ == "strict")
            throw exception::OmniException("STRINGVIEW_PHYSICAL_AUDIT_FAILED", message);
    }
    void CheckDeclaration(const type::DataType& t, const std::string& path, Record& r)
    {
        using namespace type;
        if (t.GetId() == OMNI_VARCHAR || t.GetId() == OMNI_CHAR || t.GetId() >= OMNI_UNKNOWN ||
            t.GetId() == OMNI_NONE || t.GetId() == OMNI_MULTISET ||
            (t.GetId() > OMNI_STRING_VIEW && t.GetId() < OMNI_ARRAY)) {
            Fail(path + ": unsupported declared physical type " + std::to_string(t.GetId()), r);
        } else if (auto a = dynamic_cast<const ArrayType*>(&t)) {
            CheckDeclaration(*a->ElementType(), path + "/element", r);
        } else if (auto m = dynamic_cast<const MapType*>(&t)) {
            CheckDeclaration(*m->Key(), path + "/key", r);
            CheckDeclaration(*m->Value(), path + "/value", r);
        } else if (auto row = dynamic_cast<const RowType*>(&t)) {
            for (size_t i = 0; i < row->size(); ++i)
                CheckDeclaration(*row->childAt(i), path + "/" + std::to_string(i), r);
        } else if (auto container = dynamic_cast<const ContainerDataType*>(&t)) {
            for (int32_t i = 0; i < container->GetSize(); ++i)
                CheckDeclaration(*container->GetFieldType(i), path + "/" + std::to_string(i), r);
        }
    }
    nlohmann::json CheckVector(BaseVector* v, const std::string& path, Record& r)
    {
        using namespace type;
        if (v == nullptr) {
            Fail(path + ": missing vector", r);
            return nullptr;
        }
        ++r.encodings[path][std::to_string(static_cast<int>(v->GetEncoding()))];
        const auto id = v->GetTypeId();
        nlohmann::json result = {{"id", id}};
        if (id == OMNI_VARCHAR || id == OMNI_CHAR || id >= OMNI_UNKNOWN || id == OMNI_NONE || id == OMNI_MULTISET ||
            (id > OMNI_STRING_VIEW && id < OMNI_ARRAY)) {
            Fail(path + ": actual physical type " + std::to_string(id), r);
        } else if (id == OMNI_STRING_VIEW) {
            const bool valid =
                (v->GetEncoding() == OMNI_FLAT && dynamic_cast<Vector<StringView>*>(v)) ||
                (v->GetEncoding() == OMNI_ENCODING_CONST && dynamic_cast<ConstVector<StringView>*>(v)) ||
                (v->GetEncoding() == OMNI_DICTIONARY && dynamic_cast<Vector<DictionaryContainer<StringView>>*>(v));
            if (!valid)
                Fail(path + ": type26 label does not carry a native StringView vector", r);
        } else if (id == OMNI_ARRAY) {
            auto a = dynamic_cast<ArrayVector*>(v);
            if (!a)
                Fail(path + ": invalid array encoding", r);
            else
                result["elementType"] = CheckVector(a->GetElementVector().get(), path + "/element", r);
        } else if (id == OMNI_MAP) {
            auto m = dynamic_cast<MapVector*>(v);
            if (!m)
                Fail(path + ": invalid map encoding", r);
            else {
                result["key"] = CheckVector(m->GetKeyVector().get(), path + "/key", r);
                result["value"] = CheckVector(m->GetValueVector().get(), path + "/value", r);
            }
        } else if (id == OMNI_CONTAINER) {
            auto container = dynamic_cast<ContainerVector*>(v);
            result["children"] = nlohmann::json::array();
            if (!container)
                Fail(path + ": invalid container encoding", r);
            else
                for (int32_t i = 0; i < container->GetVectorCount(); ++i)
                    result["children"].push_back(CheckVector(reinterpret_cast<BaseVector*>(container->GetValue(i)),
                                                             path + "/" + std::to_string(i), r));
        } else if (id == OMNI_ROW) {
            auto row = dynamic_cast<RowVector*>(v);
            result["children"] = nlohmann::json::array();
            if (!row)
                Fail(path + ": invalid row encoding", r);
            else {
                auto raw = row->GetRawChildren();
                const size_t count = row->ChildSize() ? row->ChildSize() : raw.size();
                for (size_t i = 0; i < count; ++i) {
                    result["children"].push_back(CheckVector(row->ChildSize() ? row->ChildAt(i).get() : raw[i],
                                                             path + "/" + std::to_string(i), r));
                }
            }
        }
        return result;
    }
    void Compare(const nlohmann::json& expected, const nlohmann::json& actual, const std::string& path, Record& r)
    {
        if (!expected.is_object() || !actual.is_object() || !expected.contains("id") || !actual.contains("id")) {
            Fail(path + ": missing declared/actual type", r);
            return;
        }
        const int e = expected["id"], a = actual["id"];
        // DATE/DECIMAL vectors can use integer storage; StringView and complex
        // layouts must agree literally with the serialized declaration.
        if (e == type::OMNI_STRING_VIEW || a == type::OMNI_STRING_VIEW || e == type::OMNI_ARRAY ||
            e == type::OMNI_MAP || e == type::OMNI_ROW || e == type::OMNI_CONTAINER) {
            if (e != a) {
                Fail(path + ": declared/actual type mismatch", r);
                return;
            }
        }
        if (e == type::OMNI_ARRAY) {
            if (!expected.contains("elementType") || !actual.contains("elementType")) {
                Fail(path + ": missing array element schema", r);
                return;
            }
            Compare(expected.at("elementType"), actual.at("elementType"), path + "/element", r);
        }
        if (e == type::OMNI_MAP) {
            if (!expected.contains("key") || !expected.contains("value") || !actual.contains("key") ||
                !actual.contains("value")) {
                Fail(path + ": missing map schema", r);
                return;
            }
            Compare(expected.at("key"), actual.at("key"), path + "/key", r);
            Compare(expected.at("value"), actual.at("value"), path + "/value", r);
        }
        if (e == type::OMNI_ROW || e == type::OMNI_CONTAINER) {
            if (expected.at("children").size() != actual.at("children").size()) {
                Fail(path + ": row field count mismatch", r);
                return;
            }
            for (size_t i = 0; i < expected.at("children").size(); ++i)
                Compare(expected["children"][i], actual["children"][i], path + "/" + std::to_string(i), r);
        }
    }
    std::string mode_;
    mutable std::mutex mutex_;
    std::map<std::string, Record> records_;
};
} // namespace omniruntime::vec
