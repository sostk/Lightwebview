// SPDX-License-Identifier: MIT
// Answers to GET requests kept in files between pages and runs, as HTTP allows a private cache (RFC 9111).
// Several processes can use one folder at once. Any thread.
#pragma once

#include <atomic>
#include <cstdint>
#include <string>

#include "net.hpp"

namespace lwv {

class HttpCache {
 public:
    // dir: made when first written to; max_bytes: the oldest used go when the files take more.
    HttpCache(std::string dir, int64_t max_bytes);

    struct Entry {
        HttpResponse response;
        bool fresh = false;  // false: to be asked about again (its ETag or Last-Modified)
        int64_t stored = 0;  // Unix time
        std::string vary;    // the request headers the answer depends on, as they were
    };
    // Whether a request can be answered from the cache, or its answer kept, at all.
    static bool usable(const HttpRequest &request);
    bool find(const HttpRequest &request, Entry *out) const;
    // Keeps the answer if its headers allow it; one that does not takes the place of what was kept.
    void store(const HttpRequest &request, const HttpResponse &response);
    void clear();

    // False: the server said to keep nothing of it.
    static bool keepable(const HttpResponse &response);
    // Something of the engine's own under a key (not a URL), such as a script's compiled form.
    bool load(const std::string &key, std::string *out) const;
    void save(const std::string &key, const std::string &data);

 private:
    std::string path_for(const std::string &url) const;
    // The file's text after its magic line and checksum; false: none, or damaged.
    static bool read_checked(const std::string &path, std::string *out);
    void write_checked(const std::string &path, const std::string &text);
    void trim() { trim(max_bytes_, max_bytes_ * 3 / 4); }
    void trim(int64_t most, int64_t to);  // more than most: down to `to`
    std::string dir_;
    int64_t max_bytes_;
    std::atomic<int64_t> added_;  // since the last trim()
};

}  // namespace lwv
