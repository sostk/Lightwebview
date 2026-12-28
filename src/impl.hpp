// SPDX-License-Identifier: MIT
// Internal types: the browser (runtime, event loop, network log) and its frames (one document and one
// JavaScript context each).
#pragma once

#include <lexbor/html/html.h>
#include <quickjs.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>

#include "lightwebview.hpp"
#include "cache.hpp"
#include "crypto.hpp"
#include "mse.hpp"
#include "net.hpp"
#include "canvas_js.hpp"
#include "wasm_js.hpp"
#include "websocket.hpp"

#include <vector>

struct lxb_css_parser;
struct lxb_selectors;

namespace lwv {

struct Frame;

// A script value kept by native code.
struct Held {
    JSRuntime *rt;
    JSValue v;
    Held(JSContext *ctx, JSValueConst value) : rt(JS_GetRuntime(ctx)), v(JS_DupValue(ctx, value)) {}
    ~Held() { JS_FreeValueRT(rt, v); }
    Held(const Held &) = delete;
    Held &operator=(const Held &) = delete;
};

// A promise rejected with no handler so far.
struct Rejection {
    Frame *frame;
    std::shared_ptr<Held> promise, reason;
};

struct Timer {
    Frame *frame;
    uint64_t generation;
    JSValue fn;    // function, or a string to evaluate
    JSValue args;  // array
    int64_t due_ms;
    int interval_ms;  // < 0: one-shot
    int depth = 0;    // how many timers, each set by the one before, led to it
};

struct Task {
    Frame *frame;  // null: not tied to a document
    uint64_t generation;
    std::function<void()> run;
};

// A script file on its way. Those a document names are asked for together and run in their order.
struct ScriptLoad {
    std::string url;
    std::mutex mutex;
    std::condition_variable arrived;
    bool done = false;
    HttpResponse response;
};

// The modules a document has asked for, and the names found at the top of those that came, which are asked for in
// turn: a tree of them comes level by level, not one by one.
struct Held;
struct ModuleLoads {
    // By address; the engine's thread: those asked for, those not here yet, and what each imports.
    std::map<std::string, std::shared_ptr<ScriptLoad>> loads;
    std::set<std::string> known, missing;
    std::set<std::string> looked;  // the module scripts whose imports were asked for
    std::map<std::string, std::vector<std::string>> imports;
    // import()s that wait for their modules
    struct Waiting {
        std::string base, name, url;
        std::shared_ptr<Held> token;
    };
    std::vector<Waiting> waiting;
    std::mutex mutex;
    std::condition_variable came;  // a module, or what one names
    std::vector<std::pair<std::string, std::vector<std::string>>> found;  // (the module's address, what it imports)
};
// The names in the import and export ... from statements a module's text begins with.
std::vector<std::string> imports_of(const std::string &text);

std::string url_origin(const std::string &url);  // scheme://host[:port], or "null"

struct Frame {
    Browser::Impl *browser = nullptr;
    Frame *parent = nullptr;
    lxb_dom_node_t *element = nullptr;  // the <iframe> in the parent, null for the main frame
    uint64_t generation = 0;            // bumped on navigation; stale tasks and timers are dropped
    std::string url;                    // the document's URL
    // The URL its requests name as Referer (and document.referrer below it): its own, or for a
    // srcdoc or about:blank frame, which has none on the web, the nearest ancestor's; "" if none.
    const std::string &referrer() const {
        static const std::string none;
        for (const Frame *f = this; f != nullptr; f = f->parent)
            if (f->url.rfind("http", 0) == 0) return f->url;
        return none;
    }
    std::string base_url;               // <base href> or url
    lxb_html_document_t *doc = nullptr;
    JSContext *ctx = nullptr;
    std::shared_ptr<ModuleLoads> modules = std::make_shared<ModuleLoads>();
    std::shared_ptr<WasmPage> wasm;     // what its scripts made with WebAssembly
    std::map<lxb_dom_node_t *, std::shared_ptr<canvas::Canvas>> canvases;  // <canvas> with a 2D context -> what it shows
    std::map<int, std::shared_ptr<WebSocket>> sockets;  // its WebSockets, by the number the prelude knows
    // What <img>s show whose picture is chosen from several: its address, and its pixels for one of CSS.
    std::unordered_map<lxb_dom_node_t *, std::pair<std::string, double>> chosen_images;
    std::set<lxb_dom_node_t *> slot_hosts;  // see slots_changed()
    // Requests whose answers its scripts get as they come (fetch(), XMLHttpRequest, EventSource), likewise.
    struct Stream {
        std::mutex mutex;
        std::shared_ptr<HttpResponse> head;  // not given to the script yet
        std::string data, error;
        bool ended = false, queued = false;  // queued: a task that gives it what there is, is on its way
        std::atomic<bool> cancel{false};
        int64_t since = 0;
        bool counted = true;  // among pending_requests
    };
    struct StreamEnd {
        std::shared_ptr<Stream> stream;
        std::shared_ptr<Held> callback;  // the engine's thread alone may hold it
    };
    std::map<int, StreamEnd> streams;
    void end_streams() {
        for (auto &[id, s] : streams) s.stream->cancel = true;
        streams.clear();
    }
    JSValue hooks = JS_UNDEFINED;       // what the prelude returns: fire, error, proto, ...
    bool parsing = false;               // the initial, in-order script run
    bool writing = false;               // document.write: what it adds during that run is part of it
    lxb_dom_node_t *current_script = nullptr;
    std::unordered_map<lxb_dom_node_t *, JSValue> wrappers;
    // Taken out of an element that was emptied, and still reached by a script then: freed once none does.
    std::set<lxb_dom_node_t *> kept;
    size_t keep_most = 64;  // before looking which are not needed any more
    void free_kept();
    std::set<lxb_dom_node_t *> started_scripts;
    std::unordered_map<lxb_dom_node_t *, std::shared_ptr<ScriptLoad>> script_loads;
    std::vector<lxb_dom_node_t *> async_scripts;    // run as they arrive
    std::deque<lxb_dom_node_t *> ordered_scripts;   // a script's, with async = false: run in the order they came
    bool reloading = false;                         // its next document is asked for again, whatever the cache has
    std::unordered_map<lxb_dom_node_t *, std::string> links;  // <link>s that load something: what it is (load or error is fired once for each)
    std::set<lxb_dom_node_t *> not_async;           // of the markup, or async was set to false: no async of their own
    int load_waits = 0;                             // scripts its load event waits for
    std::function<void()> on_complete;              // set while it waits
    uint64_t navigation = 0;                        // an answer to an older one is dropped
    std::set<std::pair<lxb_dom_node_t *, std::string>> media_seen;
    std::map<lxb_dom_node_t *, Frame *> children;  // iframe element -> its frame
    bool observed = false;      // a MutationObserver watches: changes are told to the prelude
    bool pending = false;       // its element's content is about to load; until then it is an empty about:blank
    bool no_scripts = false;    // sandboxed without allow-scripts
    bool own_origin = false;    // an origin equal to no other: a data: document, sandboxed without allow-same-origin
    bool sandbox_origin = false;  // the latter, which the frames below it inherit
    int id = 0;                 // its place in Impl::frames
    // What this frame's scripts hold as another frame's window (parent, contentWindow, event.source): an
    // object that stands for whatever document that frame shows (the prelude's windowProxy).
    std::map<Frame *, JSValue> views;
    JSValue window_properties = JS_UNDEFINED;
    // Web Workers: a worker is a frame of its own (a context, an empty document, no element) that its
    // creator holds by id; on the engine's thread, its messages are tasks, as everything else is.
    bool worker = false;
    int worker_id = 0;                    // in the parent's workers
    int next_worker = 0;
    std::map<int, Frame *> workers;
    lxb_dom_interface_destroy_f lexbor_destroy = nullptr;
    lxb_css_parser *css = nullptr;
    lxb_selectors *selectors = nullptr;
    std::unordered_map<std::string, JSValue> protos;  // prototype per node kind, from the prelude
    std::map<lxb_dom_node_t *, int> media_ids;        // <video>/<audio> -> MediaHost id
    uint64_t dom_version = 0;                         // bumped by every change the page's look depends on
    // What changed since the renderer last took them (Page): nodes whose subtree changed (text set,
    // innerHTML), nodes that gained or lost children (the others are as they were), and elements whose
    // attributes changed (by name). changes_all: a change it cannot follow node by node (a new document,
    // document.write, style sheets adopted) or too many to list.
    struct NodeChange {
        bool subtree = false;
        bool children = false;
        std::vector<std::string> attrs;
    };
    std::unordered_map<lxb_dom_node_t *, NodeChange> changes;
    bool changes_all = false;
    // Shadow DOM: host element -> its shadow root (a document fragment the page cannot reach by parentNode),
    // and the CSS text of adoptedStyleSheets per document or shadow root (":host" already rewritten).
    std::unordered_map<lxb_dom_node_t *, lxb_dom_node_t *> shadow_roots;
    std::unordered_map<lxb_dom_node_t *, std::string> adopted_css;
    // Form controls: the current value of those whose value was set (typed, or .value =), as the
    // renderer draws it; the focused element (document.activeElement), if any.
    std::unordered_map<lxb_dom_node_t *, std::string> values;
    std::unordered_map<lxb_dom_node_t *, std::pair<uint32_t, uint32_t>> carets;  // in text fields: the selection, in UTF-16 units
    lxb_dom_node_t *focused = nullptr;
    // What the pointer is over, and what it pressed and has not let go of (:hover, :active).
    lxb_dom_node_t *hovered = nullptr, *pressed = nullptr;
    // What is open above the page, the last on top: a dialog's showModal(), a popover.
    struct Layer {
        lxb_dom_node_t *node;
        bool modal;
    };
    std::vector<Layer> layers;
    // element.animate(): the prelude keeps their time, whoever draws the page shows them (motion.hpp).
    struct Scripted {
        lxb_dom_node_t *node;
        int id;
        std::string keyframes;            // as in an @keyframes rule
        std::vector<std::string> timing;  // as animation-duration, -delay, -timing-function (of all of it), ...
        double began = 0;                 // ms
        bool paused = false;
        double paused_at = 0;
    };
    std::vector<Scripted> scripted;
    uint64_t scripted_version = 0;
    // <script type="importmap">: what import specifiers stand for ("" : nothing, the import fails), longest first.
    // For the modules of a scope (a URL, or all below it) before those for all.
    using Specifiers = std::vector<std::pair<std::string, std::string>>;
    Specifiers imports;
    std::vector<std::pair<std::string, Specifiers>> scopes;

    std::string resolve(const std::string &relative) const;  // against base_url; empty if invalid
};

// A <video> shows its poster until it has a picture to show: not loaded yet, failed, or loaded and not
// played (as browsers show it until the first frame plays).
inline bool shows_poster(const MediaState &s) {
    using P = MediaState::Phase;
    return s.phase == P::Idle || s.phase == P::Opening || s.phase == P::Error || (s.phase == P::Ready && s.position <= 0);
}

struct Browser::Impl {
    explicit Impl(Options o);
    ~Impl();

    Options opt;
    std::string usual_user_agent;  // while opt.user_agent_for gives others
    JSRuntime *rt = nullptr;
    std::shared_ptr<void> parser;  // lxb_html_parser_t: one for every frame's document, its buffers are 1 MB
    JSClassID node_class = 0;
    JSClassID window_class = 0;  // the object behind window[0] and window.<id>
    CookieJar jar;
    std::vector<std::unique_ptr<Frame>> frames;
    Frame *main = nullptr;
    std::deque<Task> tasks;
    std::map<int, Timer> timers;
    int next_timer = 1;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    int64_t deadline_ms = 0;
    int64_t last_activity_ms = 0;
    double frame_ms = 1000.0 / 60;  // between two rounds of requestAnimationFrame
    int timer_depth = 0;            // of the timer that runs
    int64_t turn_ms = 0;  // when the loop took up what it is at
    bool stop_requested = false;
    LoadResult *result = nullptr;
    Frame *active = nullptr;  // the frame whose code runs now (postMessage's sender)
    std::unique_ptr<std::regex> block;
    bool interactive = false;   // open(): deadlines are per script, the page stays loaded
    uint64_t epoch = 0;         // bumped by load()/open(): callbacks of an older page are dropped
    LoadResult log;             // open(): the requests and errors of the live page (capped)
    // Back entries of the main document: its URL then, and the document (Frame::generation) it was in;
    // an entry of the document still shown is traversed within it (popstate), others load it again.
    // html: the document's markup when the app gave it (Browser::open_html), opened again from it.
    struct HistoryEntry {
        std::string url;
        uint64_t generation = 0;
        std::shared_ptr<const std::string> html;
    };
    std::vector<HistoryEntry> history, forward;  // behind the page shown, and ahead of it (the nearest last)
    void leave_for_new();  // the page shown goes behind, and nothing is ahead any more
    bool traverse(std::vector<HistoryEntry> &from, std::vector<HistoryEntry> &to, int by);
    std::shared_ptr<const std::string> main_html;  // the main document's markup, when the app gave it
    // The app's scripts for each main document (Browser::set_user_scripts): at its start, at its load.
    std::string user_start, user_end;
    void run_user_script(Frame *frame, const std::string &script, const char *name);
    void url_changed(Frame *frame);  // on_url_changed for the main document
    void set_viewport(int width, int height);  // Page::set_viewport
    // localStorage (kept in opt.data_dir) and sessionStorage, by origin.
    struct StorageArea {
        std::map<std::string, std::string> items;
        size_t bytes = 0;
        bool dirty = false;
    };
    std::unique_ptr<HttpCache> cache;  // null: nothing is kept
    std::map<std::string, StorageArea> local_storage, session_storage;
    StorageArea &storage_area(Frame *frame, bool local);
    void flush();
    bool go_back();
    bool go_forward();
    uint64_t tree_version = 0;  // a node came or went, or an attribute live lists go by changed, in any document or out of one
    uint64_t dom_version = 0;   // any frame's DOM changed, or a frame came or went
    uint64_t focus_version = 0;  // the focus moved: styles may follow, the content is the same

    // Media elements, when opt.media is set.
    struct MediaElement {
        Frame *frame;
        uint64_t generation;
        lxb_dom_node_t *node;
        MediaState state;
    };
    std::map<int, MediaElement> media;
    // MediaSource attached to media element id: its SourceBuffers.
    struct MseBuffer {
        MseParser parser;
        MseBufferInfo info;
        size_t quota;
        MseBuffer(bool webm, size_t q) : parser(webm), quota(q) {}
    };
    std::map<int, std::vector<MseBuffer>> mse;
    int next_media = 1;
    int media_id(Frame *frame, lxb_dom_node_t *node);  // creates one
    void media_load(Frame *frame, lxb_dom_node_t *node, bool autoplay_attr);
    void media_report(int id, const MediaState &state);

    // Threads: network workers, and an inbox that other threads hand work to the engine thread through.
    std::mutex inbox_mutex;
    std::condition_variable inbox_cv;
    std::deque<std::function<void()>> inbox;
    std::mutex jobs_mutex;
    std::condition_variable jobs_cv;
    std::deque<std::function<void()>> jobs, urgent_jobs;  // urgent: what the page waits for, not its pictures
    std::vector<std::thread> workers;
    int idle_workers = 0;  // (jobs_mutex)
    std::vector<std::shared_ptr<WebSocket>> ended_sockets;  // stopped; their threads end soon
    int next_socket = 0;
    std::atomic<bool> quitting{false};
    int pending_requests = 0;
    void enqueue(std::function<void()> fn);  // any thread
    void wait_inbox(int64_t ms);
    // Makes a request on a worker. arrived runs there, done on the engine thread (if the page is still the same).
    void start_request(Frame *frame, RequestKind kind, HttpRequest request, std::function<void(std::shared_ptr<HttpResponse>)> arrived,
                       std::function<void(HttpResponse &)> done);
    // Makes the request on a worker; done runs on the engine thread, unless the frame has gone.
    void fetch_async(Frame *frame, RequestKind kind, HttpRequest request, std::function<void(HttpResponse &)> done);
    void work(std::function<void()> fn);  // runs fn on a worker thread
    void ensure_workers();
    void add_worker();
    void enough_workers();
    int start_stream(Frame *frame, RequestKind kind, HttpRequest request, std::shared_ptr<Held> callback);
    void give_stream(Frame *frame, int id);  // what has come of it, to its callback
    int next_stream = 0;
    void log_status(LoadResult *log, size_t index, const std::string &url, long status);
    void dom_changed(Frame *frame);  // anything may have changed
    void node_changed(Frame *frame, lxb_dom_node_t *node);  // its subtree (text, markup)
    void slots_changed(Frame *frame, lxb_dom_node_t *node);
    void children_changed(Frame *frame, lxb_dom_node_t *node);  // a child came or went
    void attr_changed(Frame *frame, lxb_dom_node_t *node, const std::string &name);
    // Set by the layout (lwv::render::Page) when the page is drawn; without one, scripts see fixed boxes.
    struct LayoutBox {
        double x = 0, y = 0, w = 0, h = 0;                      // the border box, in the viewport; 0: no box
        double left = 0, top = 0, right = 0, bottom = 0;        // its borders' widths
        double scroll_w = 0, scroll_h = 0;                      // of what is in it, at least the padding box
        bool positioned = false, fixed = false;                 // position is not static; is fixed
        double shaped[4] = {0, 0, 0, 0};                        // the border box as transforms turn and scale it: what bounds it
    };
    std::function<LayoutBox(Frame *, lxb_dom_node_t *)> layout_box;
    std::function<std::vector<std::string>(Frame *)> font_faces;  // how many fonts are on their way; then of each @font-face: family, weight, style, status
    std::function<std::vector<double>(Frame *, lxb_dom_node_t *)> line_boxes;  // of text over several lines: x, y, w, h of each, from its layout_box's corner
    // What an element's styles come to: names and values. Empty when it is not in the laid out document.
    std::function<const std::vector<std::pair<std::string, std::string>> &(Frame *, lxb_dom_node_t *, int)> computed_style;  // (0; 1: ::before, 2: ::after)
    std::function<bool(const std::string &, const std::string &)> takes_style;  // (property, value): whether a style sheet's would count
    std::function<std::string(Frame *, lxb_dom_node_t *, const std::string &)> custom_property;
    std::function<void(Frame *, double, double)> scroll_to;
    std::function<void(Frame *, lxb_dom_node_t *)> node_gone;  // about to be freed
    // An element's own scrolling: where it is scrolled to (false: it does not scroll), and to scroll it.
    std::function<bool(Frame *, lxb_dom_node_t *, double &left, double &top)> element_scroll;
    std::function<void(Frame *, lxb_dom_node_t *, double left, double top)> scroll_element;
    // How far the elements between a node and one it is in (that one too) are scrolled, together.
    std::function<std::pair<double, double>(Frame *, lxb_dom_node_t *, lxb_dom_node_t *)> scrolled_within;
    enum class Align { Start, Center, End, Nearest };
    std::function<void(Frame *, lxb_dom_node_t *, Align block, Align line)> scroll_into_view;
    // What shows of a node's box, in the viewport, past the elements that cut it (up to `root`, not that one).
    std::function<bool(Frame *, lxb_dom_node_t *, lxb_dom_node_t *root, double out[4])> visible_box;
    std::atomic<bool> wheel_listened{false};  // a script asked for wheel events
    // A frame's viewport: its size, and the part of it that is on screen (in its own coordinates).
    struct FrameView {
        double w = 0, h = 0, x = 0, y = 0, seen_w = 0, seen_h = 0;
    };
    std::function<FrameView(Frame *)> frame_view;
    // The page was laid out anew or scrolled: its documents are told (resize, scroll, the observers).
    std::function<void()> laid_out;
    std::function<void(Frame *)> new_document;     // parsed; none of its scripts ran
    // A style sheet for a <link>: true when it is there or could not be had (*ok), else sheet_came(url) follows.
    std::function<bool(Frame *, const std::string &url, bool *ok)> want_sheet;
    std::function<std::string(const std::string &url, const std::string *write)> sheet_text;  // to read, or to change
    void sheet_came(const std::string &url, bool ok);
    void link_changed(Frame *f, lxb_dom_node_t *n);
    void link_done(Frame *f, lxb_dom_node_t *n, const std::string &what, bool ok);
    std::function<void(Frame *)> wait_for_styles;  // before a script of its markup runs
    // In a text field: the place (UTF-16 units) nearest to a point of the frame's viewport; -1: none.
    std::function<int(Frame *, lxb_dom_node_t *, double x, double y)> caret_at;
    std::function<lxb_dom_node_t *(Frame *, double x, double y)> element_at;  // on top at a point of the frame's viewport
    std::function<void(Frame *, lxb_dom_node_t *, const std::string &)> show_message;  // beside a control, for a while
    // <canvas>: text in the page's fonts, colours only the layout knows, an image that has loaded.
    std::function<canvas::TextSize(Frame *, const canvas::Font &, const std::string &, float, std::vector<canvas::Glyph> *)> canvas_text;
    std::function<bool(const std::string &, canvas::Rgba *)> css_color;
    std::function<std::shared_ptr<const canvas::Bitmap>(const std::string &)> canvas_image;
    // A <select>'s list opens (a click or the remote's OK on it): its options and group labels in order.
    // The prelude's hook choose(index) answers: the option chosen, or -1 when the list closes.
    struct ListRow {
        std::string label;
        int index = -1;  // of the option; -1: the label of a group
        bool disabled = false, selected = false, grouped = false;
    };
    std::function<void(Frame *, lxb_dom_node_t *, bool multiple, std::vector<ListRow>)> open_select;
    std::function<std::pair<double, double>(Frame *)> scroll_position;
    void reset();  // drops every frame, task and timer (before a new page)

    int64_t now_ms() const;
    bool out_of_time() const { return stop_requested || now_ms() >= deadline_ms; }

    // Network: every request goes through here (logged, filtered, then made).
    bool allow(Frame *frame, RequestKind kind, const std::string &method, const std::string &url, const HttpRequest *request = nullptr);
    std::shared_ptr<HttpResponse> served;  // by allow(): the app's own answer to that request
    HttpResponse fetch(Frame *frame, RequestKind kind, HttpRequest request);
    void record_media(Frame *frame, lxb_dom_node_t *node, const std::string &url, RequestKind kind);

    // Image bytes, downloaded once for both <img> load events and drawing, and kept (most recent first, up
    // to kImageCacheBytes) for later users. done runs as a task of frame; bytes are null if the load failed.
    using ImageDone = std::function<void(std::shared_ptr<const std::string>)>;
    void image_bytes(Frame *frame, const std::string &url, ImageDone done);
    void count_image(const std::string &url, size_t size);
    void keep_image(const std::string &url, std::string bytes, const std::string &origin);  // a blob: URL's
    struct ImageLoad {
        Frame *frame = nullptr;
        uint64_t generation = 0;
        bool done = false;
        std::string origin, shared_with;  // whose it is (after redirects), and its Access-Control-Allow-Origin
        std::shared_ptr<const std::string> bytes;
        std::vector<ImageDone> waiters;
    };
    std::map<std::string, ImageLoad> image_loads;
    std::deque<std::string> image_order;  // loaded, oldest first
    size_t image_cache_bytes = 0;

    // Frames.
    Frame *new_frame(Frame *parent, lxb_dom_node_t *element);
    // A form submitted with POST: its encoded fields and their Content-Type.
    struct FormPost {
        std::string body, type;
    };
    // given: the response, when it was asked for before.
    void load_frame(Frame *frame, const std::string &url, const std::string *srcdoc,
                    const std::vector<std::pair<std::string, std::string>> &headers, const FormPost *form = nullptr,
                    HttpResponse *given = nullptr);
    HttpRequest document_request(Frame *frame, const std::string &url, const std::vector<std::pair<std::string, std::string>> &headers, const FormPost *form);
    JSValue window_of(Frame *viewer, Frame *target);  // target's window as viewer's scripts see it
    Frame *seen_window(JSValueConst value);  // the frame whose window, or a view of it, value is; or null
    void forget_views(Frame *gone);          // a frame that will not load again
    Frame *child_frame(Frame *frame, lxb_dom_node_t *element);  // an iframe's frame, made empty if need be; or null
    size_t live_frames() const;
    void load_element(Frame *frame, lxb_dom_node_t *element, Frame *child);
    // The iframes at or under a node that leaves the document (inside: only under it) unload.
    void leaving(Frame *frame, lxb_dom_node_t *node, bool inside = false);
    void unload(Frame *frame, lxb_dom_node_t *element);
    // MessagePorts, by number: a pair each made by a MessageChannel. A port belongs to the document that
    // holds its JavaScript object; while it is on its way to another (owner null) its messages wait.
    struct Port {
        int peer = 0;
        Frame *owner = nullptr;
        bool started = false;
        std::deque<std::shared_ptr<std::vector<uint8_t>>> queue;
    };
    std::map<int, Port> ports;
    int next_port = 1;
    void pump_port(int id);
    void deliver_port(int id);
    // Iframes with nothing to load that joined the document: their "load" fires once the change is made.
    std::vector<std::pair<Frame *, JSValue>> blank_loads;
    void fire_blank_loads();
    void teardown(Frame *frame);  // frees the document and context; the Frame object stays
    void reload(Frame *frame);  // location.reload(): the same document again, no history entry
    void navigate(Frame *frame, const std::string &url, std::shared_ptr<const FormPost> post = nullptr,
                  std::shared_ptr<const std::string> html = nullptr, const std::string &by = {});  // by: the origin that asks
    void setup_context(Frame *frame);
    void start_worker(Frame *worker, const std::string &url, const std::string &code);
    void end_worker(Frame *parent, int id);
    void run_parser_scripts(Frame *frame);
    bool script_ready(Frame *f, lxb_dom_node_t *script);
    void run_script(Frame *frame, lxb_dom_node_t *script);
    std::shared_ptr<ScriptLoad> want_module(Frame *f, const std::string &url);
    void want_imports(Frame *f, const std::string &base, const std::vector<std::string> &names);
    void follow_modules(Frame *f);  // asks for what those that came name
    void finish_imports(Frame *f);  // the import()s whose modules are all here
    std::shared_ptr<ScriptLoad> load_script(Frame *frame, lxb_dom_node_t *script);  // starts it, or the one started
    void start_script(Frame *frame, lxb_dom_node_t *script, bool now);  // one that a script put into the document
    void script_done(Frame *frame);  // one the load event waited for
    // Scripts with their code in them that joined the document: they run once the change is made, before the
    // script that added them goes on.
    std::vector<std::pair<Frame *, JSValue>> inline_scripts;
    bool nested = false;  // called from a script: promises' jobs wait until it has ended
    void run_arrived(Frame *frame);  // the async and ordered scripts that can run now
    void wait_script(Frame *frame, ScriptLoad &load);
    // A subtree joined the document: start what browsers start (scripts, iframes, media requests).
    void connected(Frame *frame, lxb_dom_node_t *root, bool scripts_allowed);
    void attribute_changed(Frame *frame, lxb_dom_node_t *node, const std::string &name);

    // JavaScript.
    bool eval(Frame *frame, const std::string &code, const std::string &filename, JSValue *out = nullptr);
    bool eval_kept(Frame *frame, const std::string &code, const std::string &filename);
    JSValue compile_kept(JSContext *ctx, const std::string &code, const std::string &filename, int type);
    void run_jobs();
    // promise: the one it rejected, when that is what went wrong
    void report_exception(Frame *f, const char *prefix = "", JSValueConst promise = JS_UNDEFINED);
    void report_rejections();
    std::vector<Rejection> rejections;
    int open_socket(Frame *f, WebSocket::Request request, const std::shared_ptr<Held> &callback);
    void fire(Frame *frame, JSValue target, const char *type);
    void call_hook(Frame *frame, const char *name, JSValue arg);  // the prelude's hooks.<name>(arg)
    JSValue wrap(Frame *frame, lxb_dom_node_t *node);
    void post(Frame *frame, std::function<void()> fn);

    enum class Step { None, Work, Interval };
    Step step();  // runs one ready unit of work
    int64_t next_due();  // ms until the next timer, -1 if none
    void loop();
};

// dom.cpp
void install_dom(Browser::Impl *b, Frame *frame, JSValue native);
lxb_dom_node_t *node_of(Browser::Impl *b, JSValueConst value);
Frame *frame_of_node(lxb_dom_node_t *node);  // the frame whose document's memory it lives in, or null
// In a document, counting a shadow tree as part of its host's tree.
bool is_connected(lxb_dom_node_t *node);
// The host of a shadow root, or null.
lxb_dom_node_t *shadow_host(lxb_dom_node_t *fragment);
void forget_shadow_roots(Frame *frame);
// A <template>'s contents (its children are not in the tree), or null.
lxb_dom_node_t *template_content(lxb_dom_node_t *node);
std::string tag_name(lxb_dom_node_t *node);  // lowercase local name, empty for non-elements
std::string attr(lxb_dom_node_t *node, const char *name);
bool has_attr(lxb_dom_node_t *node, const char *name);
std::string text_content(lxb_dom_node_t *node);
// The payload of a data: URL (base64 or percent-encoded); empty if url is not one.
std::string data_url_bytes(const std::string &url);
// Width and height of an image from its first bytes (PNG, GIF, JPEG, WebP, BMP, AVIF, SVG); false if unknown.
bool image_dimensions(const std::string &bytes, int *width, int *height);
std::string serialize(lxb_dom_node_t *node, bool outer);
void wrapper_destroyed(Frame *frame, lxb_dom_node_t *node);

Frame *frame_of_ctx(JSContext *ctx);

}  // namespace lwv
