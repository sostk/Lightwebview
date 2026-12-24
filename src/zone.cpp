// SPDX-License-Identifier: MIT
#include "zone.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace lwv {
namespace {

const std::string kDir = "/usr/share/zoneinfo/";

int64_t days_from_civil(int64_t y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 719468;
}

int64_t year_of(int64_t time) {
    int64_t z = (time >= 0 ? time : time - 86399) / 86400 + 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    return yoe + era * 400 + ((5 * doy + 2) / 153 >= 10);
}

// POSIX TZ: std offset [dst [offset] , start [/time] , end [/time]]
struct Rule {
    struct Day {
        char kind = 'M';  // M: month, week, day of the week; J: day of the year, no 29 February; n: from 0, with it
        int month = 0, week = 0, day = 0, at = 7200;
        int64_t when(int64_t year) const {  // on the clock before the change
            int64_t d;
            if (kind == 'M') {
                const int64_t first = days_from_civil(year, month, 1);
                const int on = static_cast<int>(((first + 4) % 7 + 7) % 7);
                d = first + (day - on + 7) % 7 + (week - 1) * 7;
                const int64_t next = month == 12 ? days_from_civil(year + 1, 1, 1) : days_from_civil(year, month + 1, 1);
                while (d >= next) d -= 7;
            } else {
                const bool leap = (year % 4 == 0 && year % 100 != 0) || year % 400 == 0;
                d = days_from_civil(year, 1, 1) + (kind == 'J' ? day - 1 + (leap && day >= 60) : day);
            }
            return d * 86400 + at;
        }
    };
    std::string standard, summer;
    int standard_offset = 0, summer_offset = 0;
    Day start, end;
    bool ok = false;

    explicit Rule(const std::string &text) {
        const char *p = text.c_str();
        const auto name = [&p](std::string *out) {
            const char *from = p;
            if (*p == '<') {
                while (*p && *p != '>') ++p;
                if (!*p) return false;
                out->assign(from + 1, p++);
            } else {
                while (std::isalpha(static_cast<unsigned char>(*p))) ++p;
                out->assign(from, p);
            }
            return !out->empty();
        };
        const auto clock = [&p](int *out) {
            int sign = 1, part = 0;
            if (*p == '+' || *p == '-') sign = *p++ == '-' ? -1 : 1;
            if (!std::isdigit(static_cast<unsigned char>(*p))) return false;
            *out = 0;
            for (int unit = 3600; unit > 0; unit /= 60) {
                for (part = 0; std::isdigit(static_cast<unsigned char>(*p)) && part < 1000;) part = part * 10 + *p++ - '0';
                *out += part * unit;
                if (*p != ':') break;
                ++p;
            }
            *out *= sign;
            return true;
        };
        const auto day = [&](Day *out) {
            if (*p++ != ',') return false;
            const auto number = [&p] {
                int v = 0;
                while (std::isdigit(static_cast<unsigned char>(*p)) && v < 1000) v = v * 10 + *p++ - '0';
                return v;
            };
            out->kind = *p == 'M' || *p == 'J' ? *p++ : 'n';
            if (out->kind == 'M') {
                out->month = number();
                if (*p++ != '.') return false;
                out->week = number();
                if (*p++ != '.') return false;
                if (out->month < 1 || out->month > 12 || out->week < 1 || out->week > 5) return false;
            }
            out->day = number();
            if (*p == '/') return ++p, clock(&out->at);
            return true;
        };
        if (!name(&standard) || !clock(&standard_offset)) return;
        standard_offset = -standard_offset;
        summer_offset = standard_offset + 3600;
        if (*p && name(&summer)) {
            if (*p && *p != ',') {
                if (!clock(&summer_offset)) return;
                summer_offset = -summer_offset;
            }
            if (!day(&start) || !day(&end)) return;
        }
        ok = *p == '\0';
    }
    ZoneTime at(int64_t time) const {
        if (summer.empty()) return {standard_offset, standard, false};
        const int64_t year = year_of(time + standard_offset);
        const int64_t from = start.when(year) - standard_offset, to = end.when(year) - summer_offset;
        const bool on = from < to ? time >= from && time < to : time >= from || time < to;
        return on ? ZoneTime{summer_offset, summer, true} : ZoneTime{standard_offset, standard, false};
    }
};

struct Zone {
    std::vector<int64_t> changes;
    std::vector<uint8_t> to;  // the kind of time after each
    std::vector<ZoneTime> kinds;
    std::unique_ptr<Rule> rule;
};

// RFC 8536.
bool parse(const std::string &d, Zone *z) {
    size_t at = 0;
    const auto number = [&d](size_t p, size_t n) {
        int64_t v = static_cast<int8_t>(d[p]);
        for (size_t i = 1; i < n; ++i) v = v * 256 + static_cast<uint8_t>(d[p + i]);
        return v;
    };
    for (int part = 0; part < 2; ++part) {
        if (d.size() < at + 44 || d.compare(at, 4, "TZif") != 0) return false;
        const bool more = d[at + 4] >= '2', wide = part == 1;
        size_t n[6];  // UT flags, standard flags, leaps, changes, kinds, characters
        for (size_t i = 0; i < 6; ++i) {
            n[i] = static_cast<size_t>(number(at + 20 + i * 4, 4));
            if (n[i] > 100000) return false;
        }
        at += 44;
        const size_t width = wide ? 8 : 4, times = at, which = times + n[3] * width, kinds = which + n[3], letters = kinds + n[4] * 6;
        const size_t end = letters + n[5] + n[2] * (width + 4) + n[1] + n[0];
        if (d.size() < end || n[4] == 0) return false;
        if (part == 0 && more) {  // the second part has the same in 64 bits
            at = end;
            continue;
        }
        for (size_t i = 0; i < n[4]; ++i) {
            const size_t k = kinds + i * 6, name = letters + static_cast<uint8_t>(d[k + 5]);
            if (name >= letters + n[5]) return false;
            z->kinds.push_back({static_cast<int>(number(k, 4)), std::string(d.c_str() + name), d[k + 4] != 0});
        }
        for (size_t i = 0; i < n[3]; ++i) {
            z->changes.push_back(number(times + i * width, width));
            z->to.push_back(static_cast<uint8_t>(d[which + i]));
            if (z->to.back() >= z->kinds.size()) return false;
        }
        if (wide && end < d.size() && d[end] == '\n') {
            const size_t nl = d.find('\n', end + 1);
            if (nl != std::string::npos && nl > end + 1) {
                auto rule = std::make_unique<Rule>(d.substr(end + 1, nl - end - 1));
                if (rule->ok) z->rule = std::move(rule);
            }
        }
        return true;
    }
    return false;
}

const Zone *zone_named(const std::string &name) {
    static std::mutex mutex;
    static std::map<std::string, std::unique_ptr<Zone>> *all = new std::map<std::string, std::unique_ptr<Zone>>;
    if (name.empty() || name.size() > 64 || name[0] == '/' || name.find("..") != std::string::npos ||
        !std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '/' || c == '_' || c == '-' || c == '+'; })) return nullptr;
    std::lock_guard<std::mutex> lock(mutex);
    if (const auto it = all->find(name); it != all->end()) return it->second.get();
    std::unique_ptr<Zone> z;
    if (FILE *f = std::fopen((kDir + name).c_str(), "rb")) {
        std::string d(1 << 17, '\0');
        d.resize(std::fread(d.data(), 1, d.size(), f));
        std::fclose(f);
        z = std::make_unique<Zone>();
        if (!parse(d, z.get())) z.reset();
    }
    if (all->size() > 600) return nullptr;
    return ((*all)[name] = std::move(z)).get();
}

}  // namespace

bool zone_rule(const std::string &text, int64_t time, ZoneTime *out) {
    const Rule rule(text);
    if (rule.ok) *out = rule.at(time);
    return rule.ok;
}

bool zone_time(const std::string &name, int64_t time, ZoneTime *out) {
    const Zone *z = zone_named(name);
    if (z == nullptr) return false;
    const auto after = std::upper_bound(z->changes.begin(), z->changes.end(), time);
    if (after == z->changes.end() && z->rule) *out = z->rule->at(time);
    else if (after == z->changes.begin()) *out = z->kinds[0];
    else *out = z->kinds[z->to[static_cast<size_t>(after - z->changes.begin()) - 1]];
    return true;
}

bool zones_known() {
    static const bool known = ::access((kDir + "Europe/London").c_str(), R_OK) == 0;
    return known;
}

std::string local_zone() {
    ZoneTime t;
    if (const char *tz = std::getenv("TZ"); tz != nullptr && *tz) {
        const std::string name = tz[0] == ':' ? tz + 1 : tz;
        if (zone_time(name, 0, &t)) return name;
    }
    char to[256];
    std::string path = "/etc/localtime";
    for (int i = 0; i < 4; ++i) {  // a link, perhaps to another
        const ssize_t n = ::readlink(path.c_str(), to, sizeof to);
        if (n <= 0 || n >= static_cast<ssize_t>(sizeof to)) break;
        path.assign(to, static_cast<size_t>(n));
        if (const size_t at = path.find("zoneinfo/"); at != std::string::npos) {
            const std::string name = path.substr(at + 9);
            if (zone_time(name, 0, &t)) return name;
        }
    }
    if (FILE *f = std::fopen("/etc/timezone", "r")) {
        const size_t n = std::fread(to, 1, 100, f);
        std::fclose(f);
        std::string name(to, n);
        name.erase(std::find_if(name.begin(), name.end(), [](unsigned char c) { return std::isspace(c); }), name.end());
        if (zone_time(name, 0, &t)) return name;
    }
    return {};
}

}  // namespace lwv
