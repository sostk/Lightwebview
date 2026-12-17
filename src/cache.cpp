// SPDX-License-Identifier: MIT
#include "cache.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

#include "crypto.hpp"

namespace lwv {

namespace {

const char kMagic[] = "lwv-cache 1\n";

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The items of a comma-separated header, lowercased, without spaces around them.
std::vector<std::string> items(const std::string &value) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= value.size()) {
        const size_t comma = std::min(value.find(',', pos), value.size());
        std::string s = value.substr(pos, comma - pos);
        pos = comma + 1;
        const size_t b = s.find_first_not_of(" \t"), e = s.find_last_not_of(" \t");
        if (b != std::string::npos) out.push_back(lower(s.substr(b, e - b + 1)));
    }
    return out;
}

// Every header of that name, joined as HTTP allows.
std::string joined(const std::vector<std::pair<std::string, std::string>> &headers, const std::string &name) {
    std::string out;
    for (const auto &[k, v] : headers) {
        if (lower(k) != name) continue;
        if (!out.empty()) out += ", ";
        out += v;
    }
    return out;
}

int64_t date_of(const std::string &value) {  // 0: not a date
    struct tm tm {};
    return strptime(value.c_str(), "%a, %d %b %Y %H:%M:%S", &tm) == nullptr ? 0 : static_cast<int64_t>(timegm(&tm));
}

struct Rules {
    bool store = true, always_ask = false;
    int64_t lifetime = 0;  // seconds from when it was received
};

Rules rules_of(const HttpResponse &r) {
    Rules rules;
    int64_t max_age = -1;
    for (const std::string &d : items(joined(r.headers, "cache-control"))) {
        if (d == "no-store") rules.store = false;
        else if (d.rfind("no-cache", 0) == 0) rules.always_ask = true;
        else if (d.rfind("max-age=", 0) == 0) max_age = std::strtoll(d.c_str() + (d.compare(8, 1, "\"") == 0 ? 9 : 8), nullptr, 10);
    }
    if (max_age < 0) {
        const int64_t expires = date_of(r.header("expires")), date = date_of(r.header("date"));
        max_age = expires == 0 ? 0 : expires - (date != 0 ? date : static_cast<int64_t>(time(nullptr)));
    }
    rules.lifetime = std::max<int64_t>(0, max_age - std::max<int64_t>(0, std::strtoll(r.header("age").c_str(), nullptr, 10)));
    if (rules.always_ask) rules.lifetime = 0;
    return rules;
}

// The request's values of the headers the response varies on, hashed (they can hold cookies). False: it varies on
// what cannot be compared.
bool vary_key(const HttpRequest &request, const std::string &vary, std::string *out) {
    std::vector<std::string> names = items(vary);
    std::sort(names.begin(), names.end());
    std::string text;
    for (const std::string &n : names) {
        if (n == "*") return false;
        if (n == "accept-encoding") continue;  // the same for every request
        text += n + ":" + joined(request.headers, n) + "\n";
    }
    out->clear();
    if (!text.empty()) {
        for (const unsigned char c : crypto::digest(crypto::Hash::Sha256, text)) {
            char hex[3];
            std::snprintf(hex, sizeof hex, "%02x", c);
            *out += hex;
        }
    }
    return true;
}

// A file cut short or damaged (the power went) must not become a page's script.
uint64_t checksum(const char *p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull ^ n;
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t w;
        std::memcpy(&w, p, 8);
        h = (h ^ w) * 0x9e3779b97f4a7c15ull;
        h ^= h >> 29;
    }
    for (; n > 0; ++p, --n) h = (h ^ static_cast<unsigned char>(*p)) * 0x100000001b3ull;
    return h;
}

bool read_all(const std::string &path, std::string *out) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct stat st {};
    bool ok = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    if (ok) {
        out->resize(static_cast<size_t>(st.st_size));
        size_t at = 0;
        while (at < out->size()) {
            const ssize_t n = ::read(fd, out->data() + at, out->size() - at);
            if (n <= 0) break;
            at += static_cast<size_t>(n);
        }
        ok = at == out->size();
        // Used: the last to go. Not written down more than once an hour.
        if (ok && time(nullptr) - st.st_mtime > 3600) ::futimens(fd, nullptr);
    }
    ::close(fd);
    return ok;
}

bool make_dirs(const std::string &path) {
    for (size_t at = path.find('/', 1);; at = path.find('/', at + 1)) {
        ::mkdir(path.substr(0, at).c_str(), 0700);
        if (at == std::string::npos) break;
    }
    struct stat st {};
    return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool clean(const std::string &s) { return s.find_first_of("\r\n") == std::string::npos; }

}  // namespace

HttpCache::HttpCache(std::string dir, int64_t max_bytes) : dir_(std::move(dir)), max_bytes_(max_bytes), added_(max_bytes) {}

std::string HttpCache::path_for(const std::string &url) const {
    std::string name;
    for (const unsigned char c : crypto::digest(crypto::Hash::Sha256, url).substr(0, 20)) {
        char hex[3];
        std::snprintf(hex, sizeof hex, "%02x", c);
        name += hex;
    }
    return dir_ + "/" + name;
}

bool HttpCache::usable(const HttpRequest &request) {
    if (request.method != "GET" || request.cache == CacheMode::NoStore) return false;
    for (const auto &[k, v] : request.headers) {
        const std::string name = lower(k);
        // The page asks the server about its own copy, for a part, or as somebody.
        if (name == "range" || name == "authorization" || name.rfind("if-", 0) == 0) return false;
    }
    return true;
}

bool HttpCache::read_checked(const std::string &path, std::string *out) {
    if (!read_all(path, out)) return false;
    const size_t magic = sizeof(kMagic) - 1, nl = out->find('\n', magic);
    if (out->compare(0, magic, kMagic) != 0 || nl == std::string::npos) return false;
    if (out->substr(magic, nl - magic) != std::to_string(checksum(out->data() + nl + 1, out->size() - nl - 1))) return false;
    out->erase(0, nl + 1);
    return true;
}

// The file: the magic line; the checksum and size of what follows; URL; time stored; vary key; status; number
// of headers and the headers, name and value a line each; the body.
bool HttpCache::find(const HttpRequest &request, Entry *out) const {
    std::string data;
    if (!read_checked(path_for(request.url), &data)) return false;
    size_t pos = 0;
    auto line = [&](std::string *s) {
        const size_t nl = data.find('\n', pos);
        if (nl == std::string::npos) return false;
        *s = data.substr(pos, nl - pos);
        pos = nl + 1;
        return true;
    };
    std::string url, stored, status, count;
    if (!line(&url) || url != request.url || !line(&stored) || !line(&out->vary) || !line(&status) || !line(&count)) return false;
    HttpResponse &r = out->response;
    r = HttpResponse{};
    r.url = url;
    r.status = std::strtol(status.c_str(), nullptr, 10);
    for (long n = std::strtol(count.c_str(), nullptr, 10); n > 0; --n) {
        std::string k, v;
        if (!line(&k) || !line(&v)) return false;
        r.headers.emplace_back(std::move(k), std::move(v));
    }
    std::string key;
    if (!vary_key(request, joined(r.headers, "vary"), &key) || key != out->vary) return false;
    data.erase(0, pos);
    r.body = std::move(data);
    out->stored = std::strtoll(stored.c_str(), nullptr, 10);
    const int64_t age = static_cast<int64_t>(time(nullptr)) - out->stored;  // below 0: the clock was set back
    out->fresh = age >= 0 && age < rules_of(r).lifetime;
    return true;
}

void HttpCache::store(const HttpRequest &request, const HttpResponse &response) {
    if (response.status != 200 || !clean(request.url)) return;
    const std::string path = path_for(request.url);
    const Rules rules = rules_of(response);
    std::string key;
    const bool validator = !response.header("etag").empty() || !response.header("last-modified").empty();
    // One that sets a cookie is not kept: the next page's jar may be another process's, without that cookie.
    if (!rules.store || !response.header("set-cookie").empty() || (rules.lifetime == 0 && !validator) || !vary_key(request, joined(response.headers, "vary"), &key) ||
        static_cast<int64_t>(response.body.size()) > max_bytes_ / 8) {
        ::unlink(path.c_str());
        return;
    }
    std::string head = request.url + "\n" + std::to_string(time(nullptr)) + "\n" + key + "\n" + std::to_string(response.status) + "\n", list;
    int count = 0;
    for (const auto &[k, v] : response.headers) {
        if (!clean(k) || !clean(v)) continue;
        list += k + "\n" + v + "\n";
        ++count;
    }
    write_checked(path, head + std::to_string(count) + "\n" + list + response.body);
}

bool HttpCache::keepable(const HttpResponse &response) {
    for (const std::string &d : items(response.header("cache-control"))) {
        if (d == "no-store") return false;
    }
    return true;
}

// A key cannot be a URL: it has a space in front.
bool HttpCache::load(const std::string &key, std::string *out) const {
    if (!read_checked(path_for(" " + key), out) || out->compare(0, key.size() + 1, key + "\n") != 0) return false;
    out->erase(0, key.size() + 1);
    return true;
}

void HttpCache::save(const std::string &key, const std::string &data) {
    if (clean(key) && static_cast<int64_t>(data.size()) <= max_bytes_ / 8) write_checked(path_for(" " + key), key + "\n" + data);
}

void HttpCache::write_checked(const std::string &path, const std::string &text) {
    const std::string all = kMagic + std::to_string(checksum(text.data(), text.size())) + "\n" + text;
    if (!make_dirs(dir_)) return;
    // Written aside and renamed: another process sees the whole of it or nothing.
    std::string temp = dir_ + "/new-XXXXXX";
    const int fd = ::mkostemp(temp.data(), O_CLOEXEC);
    if (fd < 0) return;
    size_t at = 0;
    while (at < all.size()) {
        const ssize_t n = ::write(fd, all.data() + at, all.size() - at);
        if (n <= 0) break;
        at += static_cast<size_t>(n);
    }
    ::close(fd);
    if (at != all.size() || ::rename(temp.c_str(), path.c_str()) != 0) {
        ::unlink(temp.c_str());
        return;
    }
    if (added_.fetch_add(static_cast<int64_t>(all.size())) + static_cast<int64_t>(all.size()) > max_bytes_ / 8) trim();
}

void HttpCache::clear() { trim(-1, -1); }

void HttpCache::trim(int64_t most, int64_t to) {
    added_ = 0;
    struct File {
        std::string path;
        int64_t size, used;
    };
    std::vector<File> files;
    int64_t total = 0;
    DIR *d = ::opendir(dir_.c_str());
    if (d == nullptr) return;
    const int64_t now = static_cast<int64_t>(time(nullptr));
    while (const dirent *e = ::readdir(d)) {
        File f{dir_ + "/" + e->d_name, 0, 0};
        struct stat st {};
        if (::lstat(f.path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (std::strncmp(e->d_name, "new-", 4) == 0) {
            if (now - st.st_mtime > 600) ::unlink(f.path.c_str());  // its writer ended half-way
            continue;
        }
        f.size = (static_cast<int64_t>(st.st_size) + 4095) / 4096 * 4096;
        f.used = st.st_mtime;
        total += f.size;
        files.push_back(std::move(f));
    }
    ::closedir(d);
    if (total <= most) return;
    std::sort(files.begin(), files.end(), [](const File &a, const File &b) { return a.used < b.used; });
    for (const File &f : files) {
        if (total <= to) break;
        if (::unlink(f.path.c_str()) == 0) total -= f.size;
    }
}

}  // namespace lwv
