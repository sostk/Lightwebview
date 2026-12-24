// SPDX-License-Identifier: MIT
#include "net.hpp"

#include "cache.hpp"

#include <curl/curl.h>
#include <dlfcn.h>
#include <link.h>
#include <pthread.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

namespace lwv {

namespace {

// OpenSSL before 1.1 is thread-safe only once the application installs locking callbacks, and
// libcurl does not install them. webOS 1 to 5 ship OpenSSL 1.0, so requests on several threads at
// once could corrupt its state there. Finds the libcrypto the TV's libcurl loaded and, if it has the
// 1.0 callback API (1.1 made those functions macros, so the symbols are absent), installs locks.
namespace openssl_locks {
std::vector<pthread_mutex_t> *g_locks = nullptr;
void locking(int mode, int n, const char *, int) {
    if (g_locks == nullptr || n < 0 || static_cast<size_t>(n) >= g_locks->size()) return;
    if (mode & 1 /* CRYPTO_LOCK */) pthread_mutex_lock(&(*g_locks)[static_cast<size_t>(n)]);
    else pthread_mutex_unlock(&(*g_locks)[static_cast<size_t>(n)]);
}
unsigned long thread_id() { return static_cast<unsigned long>(pthread_self()); }

void install() {
    std::string path;
    dl_iterate_phdr(
        [](dl_phdr_info *info, size_t, void *out) {
            if (info->dlpi_name == nullptr || std::strstr(info->dlpi_name, "libcrypto.so") == nullptr) return 0;
            *static_cast<std::string *>(out) = info->dlpi_name;
            return 1;
        },
        &path);
    if (path.empty()) return;
    void *h = dlopen(path.c_str(), RTLD_NOW | RTLD_NOLOAD);
    if (h == nullptr) return;
    auto num_locks = reinterpret_cast<int (*)()>(dlsym(h, "CRYPTO_num_locks"));
    auto set_locking = reinterpret_cast<void (*)(void (*)(int, int, const char *, int))>(dlsym(h, "CRYPTO_set_locking_callback"));
    auto get_locking = reinterpret_cast<void *(*)()>(dlsym(h, "CRYPTO_get_locking_callback"));
    auto set_id = reinterpret_cast<void (*)(unsigned long (*)())>(dlsym(h, "CRYPTO_set_id_callback"));
    if (num_locks == nullptr || set_locking == nullptr) return; // OpenSSL 1.1 or later
    if (get_locking != nullptr && get_locking() != nullptr) return; // the app installed its own
    g_locks = new std::vector<pthread_mutex_t>(static_cast<size_t>(num_locks()));
    for (auto &m : *g_locks) pthread_mutex_init(&m, nullptr);
    if (set_id != nullptr) set_id(&thread_id);
    set_locking(&locking);
}
} // namespace openssl_locks

// The certificate authorities, read once: libcurl reads and parses the system's whole list again for every new
// connection (12 ms and 0.7 MB each on a PC, several times the time on a TV), and a page with adverts makes dozens.
// The first connection's list, as libcurl set it up, is given to the later ones. Only with OpenSSL 1.0.2 or later;
// elsewhere each connection reads its own, as before.
namespace trust {
constexpr int kSetVerifyStore = 106;  // SSL_CTRL_SET_VERIFY_CERT_STORE
void *(*ctx_new)(const void *) = nullptr;
const void *(*client_method)() = nullptr;
void *(*get_store)(const void *) = nullptr;
long (*ctx_ctrl)(void *, int, long, void *) = nullptr;
bool usable = false;
std::atomic<void *> list{nullptr};  // an X509_STORE, never freed

void install(void *libcurl) {  // dlsym on libcurl's handle finds the OpenSSL that libcurl itself uses
    ctx_new = reinterpret_cast<decltype(ctx_new)>(dlsym(libcurl, "SSL_CTX_new"));
    client_method = reinterpret_cast<decltype(client_method)>(dlsym(libcurl, "TLS_client_method"));
    if (client_method == nullptr) client_method = reinterpret_cast<decltype(client_method)>(dlsym(libcurl, "SSLv23_client_method"));
    get_store = reinterpret_cast<decltype(get_store)>(dlsym(libcurl, "SSL_CTX_get_cert_store"));
    ctx_ctrl = reinterpret_cast<decltype(ctx_ctrl)>(dlsym(libcurl, "SSL_CTX_ctrl"));
    usable = ctx_new != nullptr && client_method != nullptr && get_store != nullptr && ctx_ctrl != nullptr;
}

// CURLOPT_SSL_CTX_FUNCTION: libcurl has set the connection's SSL_CTX up. Given the list, the connection was told not
// to read one: without it, it trusts nobody.
CURLcode on_context(CURL *, void *ctx, void *given) {
    if (given != nullptr) return ctx_ctrl(ctx, kSetVerifyStore, 1, given) == 1 ? CURLE_OK : CURLE_SSL_CACERT_BADFILE;
    static std::mutex mutex;  // several first connections can be under way
    std::lock_guard<std::mutex> lock(mutex);
    static void *keeper = nullptr;  // a context of ours that is never freed holds the list (the call takes a reference)
    if (keeper != nullptr) return CURLE_OK;
    keeper = ctx_new(client_method());
    void *store = get_store(ctx);
    if (keeper != nullptr && store != nullptr && ctx_ctrl(keeper, kSetVerifyStore, 1, store) == 1) list = store;
    return CURLE_OK;
}
}  // namespace trust

struct CurlApi {
    CURLcode (*global_init)(long);
    CURL *(*easy_init)();
    CURLcode (*easy_setopt)(CURL *, CURLoption, ...);
    CURLcode (*easy_perform)(CURL *);
    CURLcode (*easy_getinfo)(CURL *, CURLINFO, ...);
    void (*easy_cleanup)(CURL *);
    void (*easy_reset)(CURL *);
    const char *(*easy_strerror)(CURLcode);
    curl_slist *(*slist_append)(curl_slist *, const char *);
    void (*slist_free_all)(curl_slist *);
    CURLcode (*easy_send)(CURL *, const void *, size_t, size_t *);  // these two: null when missing
    CURLcode (*easy_recv)(CURL *, void *, size_t, size_t *);
    bool ok = false;
    std::string error;
};

const CurlApi &curl_api() {
    static const CurlApi api = [] {
        CurlApi a{};
        // webOS 3.5 and some others name it libcurl.so.5 (curl 7 all the same)
        void *h = nullptr;
        for (const char *name : {"libcurl.so.4", "libcurl.so.5", "libcurl-gnutls.so.4", "libcurl.so"})
            if ((h = dlopen(name, RTLD_NOW | RTLD_GLOBAL)) != nullptr) break;
        if (h == nullptr) {
            a.error = std::string("libcurl: ") + dlerror();
            return a;
        }
        auto sym = [&](const char *name) { return dlsym(h, name); };
        a.global_init = reinterpret_cast<decltype(a.global_init)>(sym("curl_global_init"));
        a.easy_init = reinterpret_cast<decltype(a.easy_init)>(sym("curl_easy_init"));
        a.easy_setopt = reinterpret_cast<decltype(a.easy_setopt)>(sym("curl_easy_setopt"));
        a.easy_perform = reinterpret_cast<decltype(a.easy_perform)>(sym("curl_easy_perform"));
        a.easy_getinfo = reinterpret_cast<decltype(a.easy_getinfo)>(sym("curl_easy_getinfo"));
        a.easy_cleanup = reinterpret_cast<decltype(a.easy_cleanup)>(sym("curl_easy_cleanup"));
        a.easy_reset = reinterpret_cast<decltype(a.easy_reset)>(sym("curl_easy_reset"));
        a.easy_strerror = reinterpret_cast<decltype(a.easy_strerror)>(sym("curl_easy_strerror"));
        a.slist_append = reinterpret_cast<decltype(a.slist_append)>(sym("curl_slist_append"));
        a.slist_free_all = reinterpret_cast<decltype(a.slist_free_all)>(sym("curl_slist_free_all"));
        a.easy_send = reinterpret_cast<decltype(a.easy_send)>(sym("curl_easy_send"));
        a.easy_recv = reinterpret_cast<decltype(a.easy_recv)>(sym("curl_easy_recv"));
        if (!a.global_init || !a.easy_init || !a.easy_setopt || !a.easy_perform || !a.easy_getinfo ||
            !a.easy_cleanup || !a.easy_reset || !a.easy_strerror || !a.slist_append || !a.slist_free_all) {
            a.error = "the TV's libcurl lacks a needed function";
            return a;
        }
        a.global_init(CURL_GLOBAL_DEFAULT);
        openssl_locks::install();
        trust::install(h);
        a.ok = true;
        return a;
    }();
    return api;
}

namespace trust {
void apply(const CurlApi &api, CURL *c, void *trusted) {
    if (!usable || api.easy_setopt(c, CURLOPT_SSL_CTX_FUNCTION, on_context) != CURLE_OK) return;
    api.easy_setopt(c, CURLOPT_SSL_CTX_DATA, trusted);
    if (trusted != nullptr) {
        api.easy_setopt(c, CURLOPT_CAINFO, nullptr);
        api.easy_setopt(c, CURLOPT_CAPATH, nullptr);
    }
}
}  // namespace trust

int on_progress(void *ud, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
    const auto *cancel = static_cast<const std::atomic<bool> *>(ud);
    return cancel->load() ? 1 : 0;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return std::tolower(c); });
    return s;
}

std::string trim(const std::string &s) {
    size_t b = s.find_first_not_of(" \t\r\n"), e = s.find_last_not_of(" \t\r\n");
    return b == std::string::npos ? std::string() : s.substr(b, e - b + 1);
}

struct HeaderSink {
    HttpResponse *response;
    CookieJar *jar;
    std::string url;  // the URL the response answers (its Set-Cookie is kept for it)
    const HttpRequest *request;
    long status = 0;
};

size_t on_body(char *p, size_t size, size_t n, void *ud) {
    constexpr size_t kMost = 8u << 20;
    auto *sink = static_cast<HeaderSink *>(ud);
    HttpResponse &r = *sink->response;
    if (r.told && sink->request->on_data) sink->request->on_data(p, size * n);
    if (r.told && r.whole && r.body.size() + size * n > kMost) r.whole = false, std::string().swap(r.body);
    if (r.whole) r.body.append(p, size * n);
    return size * n;
}

size_t on_header(char *p, size_t size, size_t n, void *ud) {
    auto *sink = static_cast<HeaderSink *>(ud);
    std::string line(p, size * n);
    if (line.rfind("HTTP/", 0) == 0) {
        sink->response->headers.clear();  // a new response (redirect or 100-continue)
        const size_t space = line.find(' ');
        sink->status = space == std::string::npos ? 0 : std::strtol(line.c_str() + space, nullptr, 10);
        return size * n;
    }
    if (line == "\r\n" || line == "\n") {  // the headers are all there
        HttpResponse &r = *sink->response;
        const bool moved = sink->status >= 300 && sink->status < 400;  // (or the same as the cache has)
        if (sink->request->on_head && sink->status >= 200 && !moved && !r.told) {
            r.status = sink->status;
            r.told = true;
            r.whole = r.header("content-type").rfind("text/event-stream", 0) != 0;
            sink->request->on_head(r);
        }
        return size * n;
    }
    const size_t colon = line.find(':');
    if (colon == std::string::npos) return size * n;
    std::string name = lower(trim(line.substr(0, colon))), value = trim(line.substr(colon + 1));
    if (name == "set-cookie" && sink->jar != nullptr) sink->jar->set_from_header(sink->url, value);
    sink->response->headers.emplace_back(std::move(name), std::move(value));
    return size * n;
}

bool domain_match(const std::string &host, const std::string &domain, bool host_only) {
    if (host_only) return host == domain;
    if (host == domain) return true;
    return host.size() > domain.size() && host.compare(host.size() - domain.size(), domain.size(), domain) == 0 &&
           host[host.size() - domain.size() - 1] == '.';
}

bool path_match(const std::string &req, const std::string &cookie) {
    if (req == cookie) return true;
    if (req.rfind(cookie, 0) != 0) return false;
    return cookie.back() == '/' || req[cookie.size()] == '/';
}

}  // namespace

UrlParts split_url(const std::string &url) {
    UrlParts u;
    const size_t s = url.find("://");
    if (s == std::string::npos) return u;
    u.scheme = lower(url.substr(0, s));
    size_t h = s + 3, end = url.find_first_of("/?#", h);
    std::string authority = url.substr(h, end == std::string::npos ? std::string::npos : end - h);
    if (const size_t at = authority.rfind('@'); at != std::string::npos) authority = authority.substr(at + 1);
    if (!authority.empty() && authority[0] == '[') {
        u.host = lower(authority.substr(0, authority.find(']') + 1));
    } else {
        u.host = lower(authority.substr(0, authority.find(':')));
    }
    if (end == std::string::npos || url[end] != '/') {
        u.path = "/";
    } else {
        const size_t q = url.find_first_of("?#", end);
        u.path = url.substr(end, q == std::string::npos ? std::string::npos : q - end);
    }
    return u;
}

std::string HttpResponse::header(const std::string &lower_name) const {
    for (const auto &[k, v] : headers) {
        if (k == lower_name) return v;
    }
    return {};
}

void CookieJar::set_from_header(const std::string &url, const std::string &value) { set(url, value, false); }
void CookieJar::set_from_script(const std::string &url, const std::string &value) { set(url, value, true); }

void CookieJar::set(const std::string &url, const std::string &value, bool from_script) {
    const UrlParts u = split_url(url);
    if (u.host.empty()) return;
    Cookie c;
    bool expired = false;
    const int64_t now = static_cast<int64_t>(time(nullptr));
    bool max_age = false;
    size_t pos = 0;
    bool first = true;
    while (pos <= value.size()) {
        size_t semi = value.find(';', pos);
        std::string part = trim(value.substr(pos, semi == std::string::npos ? std::string::npos : semi - pos));
        pos = semi == std::string::npos ? value.size() + 1 : semi + 1;
        const size_t eq = part.find('=');
        std::string k = trim(part.substr(0, eq)), v = eq == std::string::npos ? "" : trim(part.substr(eq + 1));
        if (first) {
            if (eq == std::string::npos || k.empty()) return;
            c.name = k;
            c.value = v;
            first = false;
            continue;
        }
        const std::string key = lower(k);
        if (key == "domain" && !v.empty()) {
            std::string d = lower(v[0] == '.' ? v.substr(1) : v);
            if (!domain_match(u.host, d, false)) return;  // not this site's domain
            c.domain = d;
            c.host_only = false;
        } else if (key == "path" && !v.empty() && v[0] == '/') {
            c.path = v;
        } else if (key == "secure") {
            c.secure = true;
        } else if (key == "httponly") {
            if (from_script) return;
            c.http_only = true;
        } else if (key == "max-age") {
            // Wins over Expires.
            char *end = nullptr;
            const long long age = std::strtoll(v.c_str(), &end, 10);
            if (!v.empty() && end != nullptr && *end == '\0') {
                max_age = true;
                if (age <= 0) expired = true;
                else c.expires = now + std::min<long long>(age, 400LL * 86400);
            }
        } else if (key == "expires" && !max_age) {
            struct tm tm {};
            const char *e = strptime(v.c_str(), "%a, %d %b %Y %H:%M:%S", &tm);
            if (e == nullptr) e = strptime(v.c_str(), "%a, %d-%b-%Y %H:%M:%S", &tm);
            if (e == nullptr) e = strptime(v.c_str(), "%a, %d-%b-%y %H:%M:%S", &tm);
            if (e != nullptr) {
                const int64_t t = static_cast<int64_t>(timegm(&tm));
                if (t <= now) expired = true;
                else c.expires = std::min<int64_t>(t, now + 400LL * 86400);  // at most 400 days, as browsers
            }
        }
    }
    if (c.domain.empty()) c.domain = u.host;
    if (c.path.empty()) {
        const size_t slash = u.path.rfind('/');
        c.path = slash == 0 || slash == std::string::npos ? "/" : u.path.substr(0, slash);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!accept_) return;
    const size_t before = cookies_.size();
    bool persistent = c.expires != 0;
    cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                  [&](const Cookie &o) {
                                      const bool same = o.name == c.name && o.domain == c.domain && o.path == c.path;
                                      if (same && o.expires != 0) persistent = true;
                                      return same;
                                  }),
                   cookies_.end());
    if (!expired) cookies_.push_back(std::move(c));
    if (persistent && (!expired || cookies_.size() != before)) changed_ = true;
}

void CookieJar::set_accept(bool accept) {
    std::lock_guard<std::mutex> lock(mutex_);
    accept_ = accept;
}

void CookieJar::clear(bool session_only) {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t before = cookies_.size();
    cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                  [&](const Cookie &c) { return !session_only || c.expires == 0; }),
                   cookies_.end());
    if (!session_only && before != 0) changed_ = true;
}

bool CookieJar::changed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return changed_;
}

// One line per persistent cookie: domain, host_only, path, secure, http_only, expires, name, value.
std::string CookieJar::save() {
    std::lock_guard<std::mutex> lock(mutex_);
    changed_ = false;
    const int64_t now = static_cast<int64_t>(time(nullptr));
    std::string out;
    for (const auto &c : cookies_) {
        if (c.expires <= now) continue;  // session or expired
        bool clean = true;
        for (const std::string *s : {&c.domain, &c.path, &c.name, &c.value}) {
            clean = clean && s->find_first_of("\t\r\n") == std::string::npos;
        }
        if (!clean) continue;
        out += c.domain + '\t' + (c.host_only ? "1" : "0") + '\t' + c.path + '\t' + (c.secure ? "1" : "0") + '\t' +
               (c.http_only ? "1" : "0") + '\t' + std::to_string(c.expires) + '\t' + c.name + '\t' + c.value + '\n';
    }
    return out;
}

void CookieJar::load(const std::string &text) {
    const int64_t now = static_cast<int64_t>(time(nullptr));
    std::lock_guard<std::mutex> lock(mutex_);
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string::npos) nl = text.size();
        const std::string line = text.substr(pos, nl - pos);
        pos = nl + 1;
        std::vector<std::string> f;
        size_t s = 0;
        for (int i = 0; i < 7; ++i) {
            const size_t t = line.find('\t', s);
            if (t == std::string::npos) break;
            f.push_back(line.substr(s, t - s));
            s = t + 1;
        }
        if (f.size() != 7) continue;
        f.push_back(line.substr(s));
        Cookie c;
        c.domain = f[0];
        c.host_only = f[1] == "1";
        c.path = f[2];
        c.secure = f[3] == "1";
        c.http_only = f[4] == "1";
        c.expires = std::strtoll(f[5].c_str(), nullptr, 10);
        c.name = f[6];
        c.value = f[7];
        if (c.domain.empty() || c.name.empty() || c.path.empty() || c.path[0] != '/' || c.expires <= now) continue;
        cookies_.erase(std::remove_if(cookies_.begin(), cookies_.end(),
                                      [&](const Cookie &o) { return o.name == c.name && o.domain == c.domain && o.path == c.path; }),
                       cookies_.end());
        cookies_.push_back(std::move(c));
    }
}

std::string CookieJar::header_for(const std::string &url, bool for_script) const {
    const UrlParts u = split_url(url);
    std::string out;
    const int64_t now = static_cast<int64_t>(time(nullptr));
    std::lock_guard<std::mutex> lock(mutex_);
    if (!accept_) return out;
    for (const auto &c : cookies_) {
        if (c.expires != 0 && c.expires <= now) continue;
        if (!domain_match(u.host, c.domain, c.host_only) || !path_match(u.path, c.path)) continue;
        if (c.secure && u.scheme != "https") continue;
        if (for_script && c.http_only) continue;
        if (!out.empty()) out += "; ";
        out += c.name + "=" + c.value;
    }
    return out;
}

bool Http::available(std::string *why) {
    const CurlApi &api = curl_api();
    if (!api.ok && why != nullptr) *why = api.error;
    return api.ok;
}

namespace {

// A redirect's Location against the URL it answered.
std::string resolve_location(const std::string &location, const std::string &base) {
    if (location.find("://") != std::string::npos) return location;
    const size_t s = base.find("://");
    if (s == std::string::npos) return location;
    if (location.rfind("//", 0) == 0) return base.substr(0, s) + ":" + location;
    const size_t path = base.find('/', s + 3);
    const std::string origin = path == std::string::npos ? base : base.substr(0, path);
    if (!location.empty() && location[0] == '/') return origin + location;
    std::string dir = path == std::string::npos ? "/" : base.substr(path, base.find_first_of("?#", path) - path);
    dir = dir.substr(0, dir.rfind('/') + 1);
    return origin + dir + location;
}

std::function<std::string(const std::string &)> &resolver() {
    static std::function<std::string(const std::string &)> r;
    return r;
}

// Gives the handle the addresses the resolver finds for the URL's host (*resolved: freed after the transfer);
// false when the name does not exist.
bool look_up(const CurlApi &api, CURL *c, const std::string &url, curl_slist **resolved) {
    if (!resolver()) return true;
    const size_t at_host = url.find("://") + 3;
    std::string host = url.substr(at_host, url.find_first_of("/?#", at_host) - at_host);
    std::string port = url.compare(0, 6, "https:") == 0 ? "443" : "80";
    if (const size_t at = host.rfind('@'); at != std::string::npos) host.erase(0, at + 1);
    if (const size_t colon = host.rfind(':'); colon != std::string::npos && host.find(']') == std::string::npos) {
        port = host.substr(colon + 1);
        host.resize(colon);
    }
    if (host.empty() || host[0] == '[' || host.find_first_not_of("0123456789.") == std::string::npos) return true;  // an address
    const std::string found = resolver()(host);
    if (found == "!") return false;
    if (!found.empty()) {
        *resolved = api.slist_append(*resolved, (host + ":" + port + ":" + found).c_str());
        api.easy_setopt(c, CURLOPT_RESOLVE, *resolved);
    }
    return true;
}

// Handles between transfers: each keeps the connections it made open, for the next request to that server
// (a new one costs several round trips, most of a small file's time). Any thread.
class Handles {
 public:
    // trusted: the list the handle's connections were made with (null: libcurl's own), part of what makes one
    // fit for reuse.
    CURL *take(const std::string &origin, void **trusted) {
        const CurlApi &api = curl_api();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto at = std::find_if(idle_.rbegin(), idle_.rend(), [&](const Idle &i) { return i.origin == origin; });
            if (at != idle_.rend()) {
                CURL *c = at->handle;
                *trusted = at->trusted;
                idle_.erase(std::next(at).base());
                api.easy_reset(c);  // its options, not its connections
                return c;
            }
        }
        *trusted = trust::list.load();
        return api.easy_init();
    }
    void give(CURL *c, const std::string &origin, void *trusted) {
        CURL *oldest = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            idle_.push_back({c, origin, trusted});
            if (idle_.size() > kMost) oldest = idle_.front().handle, idle_.erase(idle_.begin());
        }
        if (oldest != nullptr) curl_api().easy_cleanup(oldest);
    }

 private:
    static constexpr size_t kMost = 12;
    struct Idle {
        CURL *handle;
        std::string origin;
        void *trusted;
    };
    std::mutex mutex_;
    std::vector<Idle> idle_;  // most recently used last
};
Handles &handles() {
    static Handles *h = new Handles;  // never destroyed: a worker can still be ending a transfer at exit
    return *h;
}

// One request, redirects not followed: its status, headers (Set-Cookie kept in the jar for its URL) and
// body. request.headers are sent as they are (the Cookie header included).
HttpResponse transfer(const HttpRequest &request, CookieJar *jar, const std::string &user_agent) {
    HttpResponse r;
    r.url = request.url;
    const CurlApi &api = curl_api();
    if (!api.ok) {
        r.error = api.error;
        return r;
    }
    const UrlParts parts = split_url(request.url);
    const std::string origin = parts.scheme + "://" + request.url.substr(std::min(request.url.size(), parts.scheme.size() + 3),
                                                                         request.url.find_first_of("/?#", parts.scheme.size() + 3) - parts.scheme.size() - 3);
    void *trusted = nullptr;
    CURL *c = handles().take(origin, &trusted);
    if (c == nullptr) {
        r.error = "curl_easy_init failed";
        return r;
    }
    curl_slist *headers = nullptr;
    for (const auto &[k, v] : request.headers) headers = api.slist_append(headers, (k + ": " + v).c_str());
    HeaderSink sink{&r, jar, request.url, &request};
    api.easy_setopt(c, CURLOPT_URL, request.url.c_str());
    api.easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    api.easy_setopt(c, CURLOPT_MAXCONNECTS, 1L);
    api.easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    api.easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    api.easy_setopt(c, CURLOPT_TIMEOUT_MS, request.timeout_ms);
    api.easy_setopt(c, CURLOPT_USERAGENT, user_agent.c_str());
    api.easy_setopt(c, CURLOPT_HTTPHEADER, headers);
    api.easy_setopt(c, CURLOPT_WRITEFUNCTION, on_body);
    api.easy_setopt(c, CURLOPT_WRITEDATA, &sink);
    api.easy_setopt(c, CURLOPT_HEADERFUNCTION, on_header);
    api.easy_setopt(c, CURLOPT_HEADERDATA, &sink);
    trust::apply(api, c, trusted);
    if (request.cancel != nullptr) {
        api.easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        api.easy_setopt(c, CURLOPT_XFERINFOFUNCTION, on_progress);
        api.easy_setopt(c, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool> *>(request.cancel));
    }
    if (request.method == "HEAD") {
        api.easy_setopt(c, CURLOPT_NOBODY, 1L);
    } else if (request.method != "GET") {
        if (request.method != "POST") api.easy_setopt(c, CURLOPT_CUSTOMREQUEST, request.method.c_str());
        api.easy_setopt(c, CURLOPT_POSTFIELDS, request.body.data());
        api.easy_setopt(c, CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(request.body.size()));
    }
    curl_slist *resolved = nullptr;
    if (!look_up(api, c, request.url, &resolved)) {
        api.easy_cleanup(c);
        api.slist_free_all(headers);
        r.error = "Could not resolve host";
        return r;
    }
    const CURLcode rc = api.easy_perform(c);
    if (rc != CURLE_OK) r.error = api.easy_strerror(rc), r.status = 0;
    else api.easy_getinfo(c, CURLINFO_RESPONSE_CODE, &r.status);
    if (rc == CURLE_OK) {
        api.easy_reset(c);  // it must not keep what points into this call
        handles().give(c, origin, trusted);
    } else {
        api.easy_cleanup(c);
    }
    api.slist_free_all(headers);
    api.slist_free_all(resolved);
    return r;
}

// transfer() with the cache before it: a kept answer still fresh is given without asking the server, an older one
// with an ETag or a date when the server says it is the same.
HttpResponse cached_transfer(HttpRequest request, CookieJar *jar, const std::string &user_agent, HttpCache *cache) {
    if (cache == nullptr || !HttpCache::usable(request)) return transfer(request, jar, user_agent);
    CacheMode mode = request.cache;
    for (const auto &[k, v] : request.headers) {
        const std::string name = lower(k);
        if (mode == CacheMode::Default && (name == "cache-control" || name == "pragma")) {
            const std::string value = lower(v);
            if (value.find("no-cache") != std::string::npos || value.find("no-store") != std::string::npos) mode = CacheMode::Reload;
            else if (value.find("max-age=0") != std::string::npos) mode = CacheMode::NoCache;
        }
    }
    HttpRequest asked = request;  // as the answer is kept for
    asked.headers.emplace_back("User-Agent", user_agent);  // servers vary by it
    HttpCache::Entry kept;
    const bool found = mode != CacheMode::Reload && cache->find(asked, &kept);
    const bool any_age = mode == CacheMode::ForceCache || mode == CacheMode::OnlyIfCached;
    if (found && (any_age || (kept.fresh && mode != CacheMode::NoCache))) return std::move(kept.response);
    if (mode == CacheMode::OnlyIfCached) {
        HttpResponse r;
        r.url = request.url;
        r.error = "not in the cache";
        return r;
    }
    if (found) {
        const std::string tag = kept.response.header("etag"), date = kept.response.header("last-modified");
        if (!tag.empty()) request.headers.emplace_back("If-None-Match", tag);
        if (!date.empty()) request.headers.emplace_back("If-Modified-Since", date);
    }
    HttpResponse r = transfer(request, jar, user_agent);
    if (found && r.status == 304) {
        for (auto &[k, v] : r.headers) {
            if (k == "content-length" || k == "content-encoding" || k == "transfer-encoding") continue;
            auto &old = kept.response.headers;
            old.erase(std::remove_if(old.begin(), old.end(), [&, name = k](const auto &h) { return h.first == name; }), old.end());
        }
        for (auto &[k, v] : r.headers) {
            if (k != "content-length" && k != "content-encoding" && k != "transfer-encoding") kept.response.headers.emplace_back(k, v);
        }
        r = std::move(kept.response);
    }
    if (r.whole) cache->store(asked, r);
    return r;
}

}  // namespace

Connection::~Connection() {
    const CurlApi &api = curl_api();
    if (handle_ != nullptr) api.easy_cleanup(handle_);
    if (resolved_ != nullptr) api.slist_free_all(static_cast<curl_slist *>(resolved_));
}

bool Connection::open(const std::string &url, const std::atomic<bool> *cancel) {
    const CurlApi &api = curl_api();
    if (!api.ok || api.easy_send == nullptr || api.easy_recv == nullptr) return false;
    CURL *c = api.easy_init();
    if (c == nullptr) return false;
    handle_ = c;
    api.easy_setopt(c, CURLOPT_URL, url.c_str());
    api.easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    api.easy_setopt(c, CURLOPT_CONNECT_ONLY, 1L);
    api.easy_setopt(c, CURLOPT_HTTP_VERSION, static_cast<long>(CURL_HTTP_VERSION_1_1));  // no HTTP/2 agreed in TLS
    api.easy_setopt(c, CURLOPT_CONNECTTIMEOUT_MS, 10000L);
    if (cancel != nullptr) {
        api.easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        api.easy_setopt(c, CURLOPT_XFERINFOFUNCTION, on_progress);
        api.easy_setopt(c, CURLOPT_XFERINFODATA, const_cast<std::atomic<bool> *>(cancel));
    }
    curl_slist *resolved = nullptr;
    const bool found = look_up(api, c, url, &resolved);
    resolved_ = resolved;
    if (!found || api.easy_perform(c) != CURLE_OK) return false;
    curl_socket_t fd = -1;
    if (api.easy_getinfo(c, CURLINFO_ACTIVESOCKET, &fd) != CURLE_OK) {  // before libcurl 7.45: CURLINFO_LASTSOCKET
        long last = -1;
        api.easy_getinfo(c, static_cast<CURLINFO>(CURLINFO_LONG + 29), &last);
        fd = static_cast<curl_socket_t>(last);
    }
    socket_ = fd;
    return fd >= 0;
}

long Connection::send(const char *data, size_t size) {
    size_t n = 0;
    const CURLcode rc = curl_api().easy_send(handle_, data, size, &n);
    return rc == CURLE_OK ? static_cast<long>(n) : rc == CURLE_AGAIN ? 0 : -1;
}

long Connection::receive(char *data, size_t size) {
    size_t n = 0;
    const CURLcode rc = curl_api().easy_recv(handle_, data, size, &n);
    return rc == CURLE_AGAIN ? 0 : rc == CURLE_OK && n > 0 ? static_cast<long>(n) : -1;
}

void Http::set_resolver(std::function<std::string(const std::string &)> fn) {
    resolver() = std::move(fn);
}

// Redirects are followed here, one request per hop rather than by libcurl, so each hop gets the jar's
// cookies for its own URL and a cookie set by a redirect is sent on (a login that sets its session
// cookie on a 302 needs it). A 303, or a 301/302 after a POST, continues with GET, as browsers do.
HttpResponse Http::perform(const HttpRequest &request, CookieJar *jar, const std::string &user_agent, HttpCache *cache) {
    HttpResponse r;
    HttpRequest req = request;
    // a Cookie header the caller set itself: sent as it is, to the first URL only
    bool own_cookie = false;
    for (const auto &h : req.headers) own_cookie = own_cookie || lower(h.first) == "cookie";
    auto drop = [](std::vector<std::pair<std::string, std::string>> &headers, std::initializer_list<const char *> names) {
        std::vector<std::pair<std::string, std::string>> kept;
        for (auto &h : headers) {
            bool named = false;
            for (const char *n : names) named = named || lower(h.first) == n;
            if (!named) kept.push_back(std::move(h));
        }
        headers = std::move(kept);
    };
    for (int hop = 0; hop <= 10; ++hop) {
        const std::string scheme = split_url(req.url).scheme;
        if (scheme != "http" && scheme != "https") {
            r = HttpResponse{};
            r.url = req.url;
            r.error = "unsupported URL scheme";
            return r;
        }
        HttpRequest one = req;
        if (jar != nullptr && !own_cookie) {
            const std::string cookie = jar->header_for(one.url);
            if (!cookie.empty()) one.headers.emplace_back("Cookie", cookie);
        }
        r = cached_transfer(std::move(one), jar, user_agent, cache);
        const std::string location = r.header("location");
        if (r.status < 300 || r.status > 399 || r.status == 304 || location.empty()) return r;
        if (request.cancel != nullptr && request.cancel->load()) return r;
        req.url = resolve_location(location, req.url);
        if (r.status == 303 || ((r.status == 301 || r.status == 302) && req.method == "POST")) {
            req.method = "GET";
            req.body.clear();
            drop(req.headers, {"content-type", "content-length", "origin"});
        }
        if (own_cookie) {
            drop(req.headers, {"cookie"});
            own_cookie = false;
        }
    }
    r.status = 0;
    r.error = "too many redirects";
    return r;
}

}  // namespace lwv
