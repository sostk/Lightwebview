// SPDX-License-Identifier: MIT
// lwv-host: one headless page driven over stdin and stdout, for a host in another process (an
// android.webkit.WebView stand-in). One message a line, fields separated by spaces; text is base64 ("-":
// empty). Logs go to stderr.
//   in:  load URL HEADERS | html BASE MARKUP | eval ID JS | user START | ans ID allow|block|serve STATUS MIME BODY
//        cookie URL SETCOOKIE | cookies ID URL | stop | reload | quit
//   out: req ID KIND METHOD URL FRAME HEADERS (waits for ans) | nav ID URL (waits for ans) | start URL
//        dns ID HOST (waits for ans ID ADDRESSES|system|none)
//        finish URL ERROR COOKIES | title TEXT | msg TEXT | eval ID JSON | cookies ID TEXT | console LEVEL TEXT
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#ifdef __GLIBC__
#include <malloc.h>
#endif
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>

#include "lightwebview.hpp"

namespace {
const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string enc(const std::string &s) {
    if (s.empty()) return "-";
    std::string o;
    o.reserve(s.size() * 4 / 3 + 4);
    for (size_t i = 0; i < s.size(); i += 3) {
        unsigned v = static_cast<unsigned char>(s[i]) << 16;
        if (i + 1 < s.size()) v |= static_cast<unsigned char>(s[i + 1]) << 8;
        if (i + 2 < s.size()) v |= static_cast<unsigned char>(s[i + 2]);
        o += kB64[v >> 18 & 63];
        o += kB64[v >> 12 & 63];
        o += i + 1 < s.size() ? kB64[v >> 6 & 63] : '=';
        o += i + 2 < s.size() ? kB64[v & 63] : '=';
    }
    return o;
}

std::string dec(const std::string &s) {
    static const std::array<int, 256> t = [] {
        std::array<int, 256> a{};
        a.fill(-1);
        for (int i = 0; i < 64; ++i) a[static_cast<unsigned char>(kB64[i])] = i;
        return a;
    }();
    std::string o;
    unsigned v = 0;
    int bits = 0;
    for (unsigned char c : s) {
        if (t[c] < 0) break;  // "=" or "-"
        v = v << 6 | static_cast<unsigned>(t[c]);
        if ((bits += 6) >= 8) o += static_cast<char>(v >> (bits -= 8) & 255);
    }
    return o;
}

std::mutex out_mutex;
void out(const std::string &line) {
    std::lock_guard<std::mutex> lock(out_mutex);
    std::fputs((line + "\n").c_str(), stdout);
    std::fflush(stdout);
}

using Headers = std::vector<std::pair<std::string, std::string>>;
Headers headers_of(const std::string &text) {  // name \n value \n ...
    Headers h;
    std::istringstream in(text);
    for (std::string k, v; std::getline(in, k) && std::getline(in, v);) h.emplace_back(k, v);
    return h;
}

struct Answer {
    std::string how;
    long status = 200;
    std::string mime, body;
};
std::mutex answers_mutex;
std::condition_variable answers_cv;
std::map<int, Answer> answers;
bool closed = false;
std::atomic<int> next_id{1};

Answer wait_answer(int id) {
    std::unique_lock<std::mutex> lock(answers_mutex);
    answers_cv.wait_for(lock, std::chrono::seconds(30), [&] { return closed || answers.count(id) != 0; });
    const auto it = answers.find(id);
    if (it == answers.end()) return {closed ? "block" : "allow", 200, {}, {}};
    Answer a = std::move(it->second);
    answers.erase(it);
    return a;
}
}  // namespace

int main(int argc, char **argv) {
#ifdef __GLIBC__
    // One pool of memory for each of the threads that fetch would keep what a past answer took.
    mallopt(M_ARENA_MAX, 2);
#endif
    lwv::Options opt;
    opt.load_images = false;
    opt.timeout_ms = 25000;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string k = argv[i];
        if (k == "--ua") opt.user_agent = argv[i + 1];
        else if (k == "--data") opt.data_dir = argv[i + 1];
        else if (k == "--cache") opt.cache_dir = argv[i + 1];
    }
    Answer last;
    opt.on_request = [&](const lwv::RequestInfo &r) {
        if (r.kind == lwv::RequestKind::Socket) return true;  // Android's WebView does not ask about these
        const int id = next_id++;
        std::string h;
        for (const auto &[k, v] : r.headers) h += k + "\n" + v + "\n";
        out("req " + std::to_string(id) + " " + lwv::kind_name(r.kind) + " " + r.method + " " + enc(r.url) + " " + enc(r.frame_url) + " " + enc(h));
        last = wait_answer(id);
        return last.how != "block";
    };
    opt.on_intercept = [&](const lwv::RequestInfo &, lwv::ServedResponse &o) {
        if (last.how != "serve") return false;
        o.status = last.status;
        o.mime = last.mime;
        o.body = std::move(last.body);
        return true;
    };
    opt.on_navigation = [&](const std::string &url) {
        const int id = next_id++;
        out("nav " + std::to_string(id) + " " + enc(url));
        return wait_answer(id).how != "block";
    };
    opt.on_console = [](const std::string &level, const std::string &text) { out("console " + enc(level) + " " + enc(text.substr(0, 2000))); };
    std::mutex names_mutex;
    std::map<std::string, std::string> names;
    opt.resolve_host = [&](const std::string &host) {
        {
            std::lock_guard<std::mutex> lock(names_mutex);
            const auto it = names.find(host);
            if (it != names.end()) return it->second;
        }
        const int id = next_id++;
        out("dns " + std::to_string(id) + " " + enc(host));
        const std::string found = wait_answer(id).how;  // addresses, "system" or "none"
        const std::string value = found == "system" ? "" : found == "none" || found == "allow" || found == "block" ? "!" : found;
        std::lock_guard<std::mutex> lock(names_mutex);
        return names[host] = value;
    };
    lwv::Browser *self = nullptr;
    opt.on_load_started = [](const std::string &url) { out("start " + enc(url)); };
    opt.on_load_finished = [&](const std::string &url, const std::string &error) {
        out("title " + enc(self->title()));
        out("finish " + enc(url) + " " + enc(error) + " " + enc(self->cookies(url)));
    };
    opt.on_host_message = [](const std::string &text) { out("msg " + enc(text)); };
    lwv::Browser browser(opt);
    self = &browser;
    bool quit = false;  // engine thread

    std::thread reader([&] {
        for (std::string line; std::getline(std::cin, line);) {
            std::istringstream in(line);
            std::string op, a, b, c, d, e;
            in >> op >> a >> b >> c >> d >> e;
            if (op == "ans") {
                std::lock_guard<std::mutex> lock(answers_mutex);
                answers[std::atoi(a.c_str())] = {b, c.empty() ? 200 : std::atol(c.c_str()), dec(d), dec(e)};
                answers_cv.notify_all();
            } else if (op == "cookie") {
                browser.set_cookie(dec(a), dec(b));
            } else if (op == "cookies") {
                out("cookies " + a + " " + enc(browser.cookies(dec(b))));
            } else if (op == "load") {
                browser.post([&browser, u = dec(a), h = headers_of(dec(b))] { browser.open(u, h); });
            } else if (op == "html") {
                browser.post([&browser, u = dec(a), m = dec(b)] { browser.open_html(m, u); });
            } else if (op == "user") {
                browser.post([&browser, s = dec(a)] { browser.set_user_scripts(s, {}); });
            } else if (op == "eval") {
                browser.post([&browser, id = a, s = dec(b)] { out("eval " + id + " " + enc(browser.evaluate(s))); });
            } else if (op == "reload") {
                browser.post([&browser] { browser.reload(); });
            } else if (op == "stop") {
                browser.stop();
            } else if (op == "quit") {
                break;
            }
        }
        {
            std::lock_guard<std::mutex> lock(answers_mutex);
            closed = true;
            answers_cv.notify_all();
        }
        browser.stop();
        browser.post([&quit] { quit = true; });
        // A page that never ends its script must not outlive its host.
        std::this_thread::sleep_for(std::chrono::seconds(5));
        std::_Exit(0);
    });
    reader.detach();
    while (!quit) browser.run_for(500);
    std::_Exit(0);
}
