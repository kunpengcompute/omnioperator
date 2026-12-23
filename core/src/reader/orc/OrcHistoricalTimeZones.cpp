/*
 * Licensed to the Apache Software Foundation (ASF) under one or more
 * contributor license agreements.  See the NOTICE file distributed with
 * this work for additional information regarding copyright ownership.
 * The ASF licenses this file to You under the Apache License, Version 2.0
 * (the "License"). You may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "OrcHistoricalTimeZones.h"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <unordered_map>

namespace omniruntime::reader {
namespace {

struct TimeZoneRegistry {
    std::string readerName;
    std::unordered_map<std::string, std::shared_ptr<const OrcHistoricalTimeZone>> zones;
};

std::shared_ptr<const TimeZoneRegistry> registry;

}

int64_t OrcHistoricalTimeZone::OffsetAt(int64_t utcSeconds) const
{
    auto next = std::upper_bound(transitions.begin(), transitions.end(), utcSeconds,
        [](int64_t time, const auto &transition) { return time < transition.first; });
    return next == transitions.begin() ? initialOffset : (next - 1)->second;
}

void SetOrcHistoricalTimeZones(const std::string &json)
{
    std::shared_ptr<const TimeZoneRegistry> next;
    if (!json.empty()) {
        const auto input = nlohmann::json::parse(json);
        auto parsed = std::make_shared<TimeZoneRegistry>();
        parsed->readerName = input.at("reader").get<std::string>();
        for (const auto &entry : input.at("zones").items()) {
            const auto &values = entry.value();
            if (!values.is_array() || values.size() < 2 || values.size() % 2 != 0) {
                throw std::invalid_argument("Invalid ORC historical timezone table: " + entry.key());
            }
            auto zone = std::make_shared<OrcHistoricalTimeZone>();
            zone->epochSeconds = values.at(0).get<int64_t>();
            zone->initialOffset = values.at(1).get<int64_t>();
            for (size_t i = 2; i < values.size(); i += 2) {
                const auto time = values.at(i).get<int64_t>();
                if (!zone->transitions.empty() && zone->transitions.back().first >= time) {
                    throw std::invalid_argument("Unordered ORC historical timezone table: " + entry.key());
                }
                zone->transitions.emplace_back(time, values.at(i + 1).get<int64_t>());
            }
            parsed->zones.emplace(entry.key(), std::move(zone));
        }
        if (parsed->zones.find(parsed->readerName) == parsed->zones.end()) {
            throw std::invalid_argument("Missing ORC historical reader timezone: " + parsed->readerName);
        }
        next = std::move(parsed);
    }
    std::atomic_store(&registry, std::move(next));
}

OrcHistoricalTimeZonePair GetOrcHistoricalTimeZones(const std::string &writerName)
{
    auto current = std::atomic_load(&registry);
    if (current == nullptr) {
        return {};
    }
    auto writer = current->zones.find(writerName);
    if (writer == current->zones.end()) {
        return {};
    }
    return {writer->second, current->zones.at(current->readerName)};
}

}
