// SPDX-License-Identifier: MIT
// Time zones, from the system's tz database (/usr/share/zoneinfo).
#pragma once

#include <cstdint>
#include <string>

namespace lwv {

struct ZoneTime {
    int offset = 0;     // seconds east of UTC
    std::string name;   // "AEDT", "+0530"
    bool summer = false;
};

// What the clocks of a zone ("Australia/Sydney") show at a Unix time; false when there is no such zone.
bool zone_time(const std::string &zone, int64_t time, ZoneTime *out);
// This device's own zone; empty when it is not known by name.
std::string local_zone();
// Whether the system has the database at all.
bool zones_known();

// The rule for the years after a file's last change ("AEST-10AEDT,M10.1.0,M4.1.0/3"), for tests.
bool zone_rule(const std::string &rule, int64_t time, ZoneTime *out);

}  // namespace lwv
