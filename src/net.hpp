// SPDX-License-Identifier: MIT
// HTTP through libcurl, loaded at run time (the TV's own libcurl.so.4, as the webOS native app kit
// does), and a small cookie jar shared by every frame of a browser.
#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace lwv {

// What a request may take from the cache and leave there: fetch()'s cache option.
enum class CacheMode { Default, NoStore, Reload, NoCache, ForceCache, OnlyIfCached };

struct HttpRequest {
    std::string method = "GET";
    std::string url;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    long timeout_ms = 20000;  // of the whole transfer; 0: as long as it takes
    CacheMode cache = CacheMode::Default;
    const std::atomic<bool> *cancel = nullptr;  // set to true: the transfer ends as soon as it can
    // Told of the answer as it comes, on the thread of perform(): its status and headers, then its body in pieces.
    // Neither is called for a redirect, nor for an answer without a body or from the cache: that is what perform()
    // returns.
    std::function<void(const struct HttpResponse &)> on_head;
    std::function<void(const char *, size_t)> on_data;
};

struct HttpResponse {
    long status = 0;  // 0: no response (see error)
    std::string url;  // after redirects
    std::vector<std::pair<std::string, std::string>> headers;  // names lowercased, last response only
    std::string body;
    std::string error;
    bool told = false;  // on_head was called, and on_data with all of the body
    bool whole = true;  // body has all of it (one told of is kept for the cache, if it is not large)
    std::string header(const std::string &lower_name) const;
};

class CookieJar {
 public:
    // A Set-Cookie header received for url.
    void set_from_header(const std::string &url, const std::string &value);
    // document.cookie = "..." for a page at url (HttpOnly cannot be set from script).
    void set_from_script(const std::string &url, const std::string &value);
    // The Cookie header for url; for_script leaves out HttpOnly cookies.
    std::string header_for(const std::string &url, bool for_script = false) const;

    // Off: cookies are neither stored nor sent (those already stored stay).
    void set_accept(bool accept);
    // Removes every cookie, or only session ones (no Expires or Max-Age).
    void clear(bool session_only = false);
    // Persistent cookies as text (one per line, tab-separated), and back; changed() is true after a
    // change to persistent cookies since the last save().
    std::string save();
    void load(const std::string &text);
    bool changed() const;

 private:
    struct Cookie {
        std::string name, value, domain, path;
        bool host_only = true, secure = false, http_only = false;
        int64_t expires = 0;  // Unix time; 0: a session cookie
    };
    bool accept_ = true, changed_ = false;
    void set(const std::string &url, const std::string &value, bool from_script);
    mutable std::mutex mutex_;
    std::vector<Cookie> cookies_;
};

class HttpCache;

class Http {
 public:
    // Loads libcurl.so.4; false (with why) when it cannot be loaded.
    static bool available(std::string *why = nullptr);
    // Looks host names up in place of the system (any thread; before the first request): comma-separated
    // addresses, "" for the system's own lookup, "!" when the name does not exist.
    static void set_resolver(std::function<std::string(const std::string &host)> resolver);
    // Blocking request; cookies from jar are sent and stored when jar is not null, answers are taken from cache
    // and kept there when it is not null.
    static HttpResponse perform(const HttpRequest &request, CookieJar *jar, const std::string &user_agent, HttpCache *cache = nullptr);
};

// A connection (TLS for https:) that carries a protocol of the caller's, used by one thread.
class Connection {
 public:
    Connection() = default;
    ~Connection();
    Connection(const Connection &) = delete;
    Connection &operator=(const Connection &) = delete;
    bool open(const std::string &url, const std::atomic<bool> *cancel);
    // Bytes sent or received; 0: wait for the socket; -1: it has ended.
    long send(const char *data, size_t size);
    long receive(char *data, size_t size);
    int socket() const { return socket_; }

 private:
    void *handle_ = nullptr, *resolved_ = nullptr;
    int socket_ = -1;
};

// URL parts (scheme, host, path) from an absolute URL; empty strings when it is not one.
struct UrlParts {
    std::string scheme, host, path;
};
UrlParts split_url(const std::string &url);

}  // namespace lwv
