// SPDX-License-Identifier: MIT
// Lightwebview: a small headless web engine for apps that need a WebView only to load a page, run its
// scripts and see what it requests (e.g. the stream a player page loads). HTML and the DOM are lexbor,
// JavaScript is QuickJS-ng, HTTP is the system libcurl. Nothing is drawn; the DOM is kept so a renderer
// can be added later.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lwv {

// What caused a request, as a WebView's request interception would see it.
enum class RequestKind { Document, Frame, Script, Fetch, Xhr, Media, Image, Other };
const char *kind_name(RequestKind kind);

struct RequestInfo {
    RequestKind kind = RequestKind::Other;
    std::string method;
    std::string url;
    std::string frame_url;  // the document that made it
    long status = 0;        // 0 for media and images (recorded, not fetched)
};

struct Options {
    std::string user_agent =
        "Mozilla/5.0 (Linux; Android 13; TV) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/138.0.0.0 Safari/537.36";
    std::vector<std::pair<std::string, std::string>> headers;  // extra headers for the first document
    int timeout_ms = 20000;         // whole load, scripts and timers included
    int max_frames = 8;             // iframes loaded, nested included
    size_t memory_limit = 256u << 20;
    std::string block_regex;        // requests whose URL matches are not made (ads, analytics)
    // Called for every request, before it is made; return false to block it.
    std::function<bool(const RequestInfo &)> on_request;
    std::function<void(const std::string &level, const std::string &text)> on_console;
};

struct LoadResult {
    bool ok = false;              // the first document loaded
    std::string error;
    std::string final_url;
    std::vector<RequestInfo> requests;
    std::vector<std::string> script_errors;
    std::string html;             // the main document after scripts ran
    bool stopped_early = false;   // stop() was called (e.g. from on_request)
};

class Browser {
 public:
    explicit Browser(Options options = {});
    ~Browser();
    Browser(const Browser &) = delete;
    Browser &operator=(const Browser &) = delete;

    // Loads url, runs its scripts, timers and network until nothing is left to do, timeout_ms passes,
    // or stop() is called.
    LoadResult load(const std::string &url);
    // Runs script in the main document after load (WebView.evaluateJavascript); returns its value as
    // JSON, or an error starting with "Error:".
    std::string evaluate(const std::string &script);
    // Ends the current load as soon as the running script returns. Safe from on_request.
    void stop();

    struct Impl;

 private:
    std::unique_ptr<Impl> impl_;
};

}  // namespace lwv
