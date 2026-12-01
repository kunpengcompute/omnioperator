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

#ifndef OMNI_ORC_HISTORICAL_TIME_ZONES_H
#define OMNI_ORC_HISTORICAL_TIME_ZONES_H

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace omniruntime::reader {

struct OrcHistoricalTimeZone {
    int64_t epochSeconds;
    int64_t initialOffset;
    std::vector<std::pair<int64_t, int64_t>> transitions;

    int64_t OffsetAt(int64_t utcSeconds) const;
};

struct OrcHistoricalTimeZonePair {
    std::shared_ptr<const OrcHistoricalTimeZone> writer;
    std::shared_ptr<const OrcHistoricalTimeZone> reader;
};

void SetOrcHistoricalTimeZones(const std::string &json);
OrcHistoricalTimeZonePair GetOrcHistoricalTimeZones(const std::string &writerName);

}

#endif
