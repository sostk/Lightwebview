// SPDX-License-Identifier: MIT
// Internal types: the browser (runtime, event loop, network log) and its frames (one document and one
// JavaScript context each).
#pragma once

#include <lexbor/html/html.h>
#include <quickjs.h>

#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <unordered_map>

#include "lightwebview.hpp"
#include "net.hpp"

struct lxb_css_parser;
struct lxb_selectors;

namespace lwv {

struct Frame;

struct Timer {
    Frame *frame;
    uint64_t generation;
    JSValue fn;    // function, or a string to evaluate
    JSValue args;  // array
    int64_t due_ms;
    int interval_ms;  // < 0: one-shot
};

struct Task {
    Frame *frame;  // null: not tied to a document
    uint64_t generation;
    std::function<void()> run;
};

struct Frame {
    Browser::Impl *browser = nullptr;
    Frame *parent = nullptr;
    lxb_dom_node_t *element = nullptr;  // the <iframe> in the parent, null for the main frame
    uint64_t generation = 0;            // bumped on navigation; stale tasks and timers are dropped
    std::string url;                    // the document's URL
    std::string base_url;               // <base href> or url
    lxb_html_document_t *doc = nullptr;
    JSContext *ctx = nullptr;
    JSValue hooks = JS_UNDEFINED;       // what the prelude returns: fire, error, proto, ...
    bool parsing = false;               // the initial, in-order script run
    lxb_dom_node_t *current_script = nullptr;
    std::unordered_map<lxb_dom_node_t *, JSValue> wrappers;
    std::set<lxb_dom_node_t *> started_scripts;
    std::set<std::pair<lxb_dom_node_t *, std::string>> media_seen;
    std::map<lxb_dom_node_t *, Frame *> children;  // iframe element -> its frame
    lxb_dom_interface_destroy_f lexbor_destroy = nullptr;
    lxb_css_parser *css = nullptr;
    lxb_selectors *selectors = nullptr;
    std::unordered_map<std::string, JSValue> protos;  // prototype per node kind, from the prelude

    std::string resolve(const std::string &relative) const;  // against base_url; empty if invalid
};

struct Browser::Impl {
    explicit Impl(Options o);
    ~Impl();

    Options opt;
    JSRuntime *rt = nullptr;
    JSClassID node_class = 0;
    CookieJar jar;
    std::vector<std::unique_ptr<Frame>> frames;
    Frame *main = nullptr;
    std::deque<Task> tasks;
    std::map<int, Timer> timers;
    int next_timer = 1;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    int64_t deadline_ms = 0;
    int64_t last_activity_ms = 0;
    bool stop_requested = false;
    LoadResult *result = nullptr;
    Frame *active = nullptr;  // the frame whose code runs now (postMessage's sender)
    std::unique_ptr<std::regex> block;

    int64_t now_ms() const;
    bool out_of_time() const { return stop_requested || now_ms() >= deadline_ms; }

    // Network: every request goes through here (logged, filtered, then made).
    bool allow(Frame *frame, RequestKind kind, const std::string &method, const std::string &url);
    HttpResponse fetch(Frame *frame, RequestKind kind, HttpRequest request);
    void record_media(Frame *frame, lxb_dom_node_t *node, const std::string &url, RequestKind kind);

    // Frames.
    Frame *new_frame(Frame *parent, lxb_dom_node_t *element);
    void load_frame(Frame *frame, const std::string &url, const std::string *srcdoc,
                    const std::vector<std::pair<std::string, std::string>> &headers);
    void teardown(Frame *frame);  // frees the document and context; the Frame object stays
    void navigate(Frame *frame, const std::string &url);
    void setup_context(Frame *frame);
    void run_parser_scripts(Frame *frame);
    void run_script(Frame *frame, lxb_dom_node_t *script, bool dynamic);
    // A subtree joined the document: start what browsers start (scripts, iframes, media requests).
    void connected(Frame *frame, lxb_dom_node_t *root, bool scripts_allowed);
    void attribute_changed(Frame *frame, lxb_dom_node_t *node, const std::string &name);

    // JavaScript.
    bool eval(Frame *frame, const std::string &code, const std::string &filename, JSValue *out = nullptr);
    void run_jobs();
    void report_exception(Frame *frame);
    void fire(Frame *frame, JSValue target, const char *type);
    JSValue wrap(Frame *frame, lxb_dom_node_t *node);
    void post(Frame *frame, std::function<void()> fn);

    void loop();
};

// dom.cpp
void install_dom(Browser::Impl *b, Frame *frame, JSValue native);
lxb_dom_node_t *node_of(Browser::Impl *b, JSValueConst value);
bool is_connected(lxb_dom_node_t *node);
std::string tag_name(lxb_dom_node_t *node);  // lowercase local name, empty for non-elements
std::string attr(lxb_dom_node_t *node, const char *name);
bool has_attr(lxb_dom_node_t *node, const char *name);
std::string text_content(lxb_dom_node_t *node);
std::string serialize(lxb_dom_node_t *node, bool outer);
void wrapper_destroyed(Frame *frame, lxb_dom_node_t *node);

Frame *frame_of_ctx(JSContext *ctx);

}  // namespace lwv
