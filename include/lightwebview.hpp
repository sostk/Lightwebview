// SPDX-License-Identifier: MIT
// Lightwebview: a small web engine. HTML and the DOM are lexbor, JavaScript is QuickJS-ng, HTTP is the
// system libcurl. Used headless (load(): run a page and see what it requests, e.g. the stream a player
// page loads) or interactive (open() + run_for(): a page that stays alive, drawn by lwv::render::Page
// and playing media through a MediaHost the app provides).
#pragma once

#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lwv {

// What caused a request, as a WebView's request interception would see it.
enum class RequestKind { Document, Frame, Script, Fetch, Xhr, Media, Image, Other, Socket };
const char *kind_name(RequestKind kind);

struct RequestInfo {
    RequestKind kind = RequestKind::Other;
    std::string method;
    std::string url;
    std::string frame_url;  // the document that made it
    long status = 0;        // 0 for media and images (recorded, not fetched)
    std::vector<std::pair<std::string, std::string>> headers;  // on_request: the ones the engine adds itself left out
};

// An answer the app gives in the server's place (Options::on_intercept).
struct ServedResponse {
    long status = 200;
    std::string mime, body;
};

// What a media element's player reports (MediaHost implementations send it with Browser::media_state).
struct MediaState {
    enum class Phase { Idle, Opening, Ready, Playing, Paused, Seeking, Ended, Error };
    Phase phase = Phase::Idle;
    double position = 0;       // seconds
    double duration = NAN;     // seconds; NAN unknown, INFINITY live
    int video_width = 0, video_height = 0;
    bool buffering = false;
    std::string error;
};

// Plays the media of <video> and <audio> elements. Called on the engine thread (the thread that calls
// open() and run_for()); ids are unique for a Browser. Without one, media elements take URLs and
// report them as requests but never play.
// A whole segment of what a page appended to a SourceBuffer: an initialisation segment (MP4 ftyp+moov,
// WebM EBML header to Tracks) or a media segment (MP4 [styp] moof+mdat, a WebM Cluster) with the
// presentation times it covers.
struct MseSegment {
    bool init = false;
    int init_serial = 0;       // media segments: the init segment (counted from 1 per buffer) they follow
    double start = 0, end = 0;  // media segments: seconds
    // Its place in decoding order: a segment may hold one frame (live streams), and frames are not decoded
    // in the order they are shown. key: it starts with a frame that needs no other.
    double decode = 0, decode_end = 0;
    bool key = true;
    std::string bytes;
};

class MediaHost {
 public:
    virtual ~MediaHost() = default;
    // A media element got a source (or a new one). headers: Referer, User-Agent and Cookie as the
    // page's own requests would carry them. autoplay: start once it can.
    virtual void load(int id, bool video, const std::string &url,
                      const std::vector<std::pair<std::string, std::string>> &headers, bool autoplay) = 0;
    virtual void play(int id) = 0;
    virtual void pause(int id) = 0;
    virtual void seek(int id, double seconds) = 0;
    virtual void set_volume(int id, double volume, bool muted) = 0;
    // playbackRate (1 normal; the host may play other rates without sound, as TVs do)
    virtual void set_rate(int /*id*/, double /*rate*/) {}
    // The element's document went away (navigation, closed frame) or its source was removed.
    virtual void unload(int id) = 0;

    // MediaSource (Media Source Extensions). Pages get it when the host answers true for some type here:
    // their players (YouTube, dash.js, hls.js, Shaka) download segments themselves and append them. Any
    // thread (MediaSource.isTypeSupported); mime is "video/mp4; codecs=\"avc1.640028\"" and the like.
    virtual bool mse_supported(const std::string & /*mime*/) const { return false; }
    // Media element id plays a MediaSource from now on (instead of a URL).
    virtual void mse_open(int /*id*/, bool /*video*/, bool /*autoplay*/) {}
    // A SourceBuffer, numbered from 0 in the order the page added them.
    virtual void mse_add_buffer(int /*id*/, int /*buffer*/, const std::string & /*mime*/) {}
    // What the page appended, split by the engine into whole segments (MseSegment), in order.
    virtual void mse_append(int /*id*/, int /*buffer*/, std::shared_ptr<const MseSegment> /*segment*/) {}
    // SourceBuffer.remove(): media segments within [start, end) seconds may go.
    virtual void mse_remove(int /*id*/, int /*buffer*/, double /*start*/, double /*end*/) {}
    virtual void mse_duration(int /*id*/, double /*seconds*/) {}
    // MediaSource.endOfStream(): nothing more will be appended (until the next append, which reopens it).
    virtual void mse_end(int /*id*/, bool /*ended*/) {}
};

struct Options {
    std::string user_agent =
        "Mozilla/5.0 (Linux; Android 13; TV) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/138.0.0.0 Safari/537.36";
    // Another user agent for some main documents and all they load (a site's version for TVs, say), by the address
    // asked for; "" for the one above. Engine thread, as the load begins.
    std::function<std::string(const std::string &url)> user_agent_for;
    std::vector<std::pair<std::string, std::string>> headers;  // extra headers for the first document
    int timeout_ms = 20000;         // load(): whole load, scripts and timers included; open(): the first document
    int script_timeout_ms = 10000;  // open(): longest a single script, task or timer may run
    int max_frames = 8;             // iframes loaded, nested included
    size_t memory_limit = 0;        // of scripts, in bytes; 0: a sixth of the device's, from 256 MB to 1 GB
    std::string block_regex;        // requests whose URL matches are not made (ads, analytics)
    // Called for every request, before it is made; return false to block it.
    std::function<bool(const RequestInfo &)> on_request;
    // Looks host names up in place of the system (any thread; shared by every browser of the process):
    // comma-separated addresses, "" for the system's own lookup, "!" when the name does not exist.
    std::function<std::string(const std::string &host)> resolve_host;
    // Called after on_request allowed it; true: `out` is the answer and the request is not made.
    std::function<bool(const RequestInfo &, ServedResponse &out)> on_intercept;
    std::function<void(const std::string &level, const std::string &text)> on_console;
    // Interactive use: plays media; when set, MediaSource is not offered, so players fall back to giving
    // the element their HLS or DASH URL (which the host plays).
    std::shared_ptr<MediaHost> media;
    int viewport_width = 1280, viewport_height = 720;  // CSS pixels: innerWidth, layout width
    // <img> elements download their image, report its size and fire load or error, as in a browser. Off:
    // their requests are still reported (on_request) but not made, and they fire load at once, sizeless.
    bool load_images = true;

    // Where persistent cookies and localStorage are kept between runs (made if missing; the files are
    // the user's only). Empty: nothing is kept. accept_cookies off: no cookie is stored or sent.
    // dom_storage off: localStorage and sessionStorage are null.
    std::string data_dir;
    // Where answers servers allow to be kept are kept for later pages and runs (made if missing; the user's only;
    // several processes may share it), and how much it may hold. Empty: each page downloads everything again.
    std::string cache_dir;
    int64_t cache_bytes = 32 << 20;
    bool accept_cookies = true;
    bool dom_storage = true;

    // The main document, in interactive use (open()); engine thread. A load began (open(), a link, a
    // form, location, back()); it ended (error empty: the document loaded and its parser scripts ran);
    // its URL changed without a new document (a redirect, pushState, replaceState, a #fragment, back()
    // within the document).
    std::function<void(const std::string &url)> on_load_started;
    std::function<void(const std::string &url, const std::string &error)> on_load_finished;
    std::function<void(const std::string &url)> on_url_changed;
    // A navigation of the main document the page asked for (links, forms, location, history): false
    // cancels it (an app opening it elsewhere, say). Not asked for open() and back() from the host.
    std::function<bool(const std::string &url)> on_navigation;
    // The page called lwvHost.postMessage(text) (main document; text is a string, JSON if the page
    // wants structure). The host answers with Browser::post_message.
    std::function<void(const std::string &text)> on_host_message;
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

// Where a page's history is: the addresses, oldest first, and which of them is shown.
struct PageHistory {
    std::vector<std::string> urls;
    size_t at = 0;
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
    // Engine thread: scripts the app runs in each main document opened from now on (interactive use):
    // at_start once its scripting environment is ready, before the page's own scripts; at_end when it
    // has loaded (before on_load_finished). Empty: none.
    void set_user_scripts(const std::string &at_start, const std::string &at_end);
    // Ends the current load as soon as the running script returns. Safe from on_request.
    void stop();

    // Interactive use, all on one thread (the engine thread) except post() and media_state().
    // Loads url and runs its parser scripts; the page then lives until the next open().
    void open(const std::string &url);
    // The same with headers for this document's request (after Options::headers).
    void open(const std::string &url, const std::vector<std::pair<std::string, std::string>> &headers);
    // A document from markup instead of a request, as if base_url had served it (its scripts, links and
    // storage are base_url's); empty base_url: about:blank.
    void open_html(const std::string &html, const std::string &base_url);
    // Runs tasks, timers and finished requests for up to max_ms, sleeping while there is nothing to do
    // (post() wakes it). True if anything ran.
    bool run_for(int max_ms);
    // How often the page is drawn at best: what scripts do for each frame (requestAnimationFrame) runs no more often. 60 a
    // second unless told, and at most.
    void set_frame_ms(double ms);
    // Any thread: fn runs on the engine thread during run_for().
    void post(std::function<void()> fn);
    // Any thread: what a MediaHost player reports; the element's events fire from it.
    void media_state(int id, const MediaState &state);
    // The main document's URL and title; history back (false when there is none).
    std::string url() const;
    std::string title() const;
    bool back();
    bool can_go_back() const;
    bool forward();
    // To another address as a link would go: the page shown stays in the history (open() starts anew).
    void go_to(const std::string &url);
    // The history, to be opened again another time (a tab put aside): the page shown is loaded, the others when
    // gone to.
    PageHistory history() const;
    void open_history(const PageHistory &history);
    // The main document again, as location.reload() does: its URL fetched again, or the markup the app
    // gave (open_html) parsed again; no history entry.
    void reload();
    // A "message" event with data = text on the main document's lwvHost object.
    void post_message(const std::string &text);

    // Cookies, any thread: stores a Set-Cookie value as if url's response sent it; the Cookie header
    // url's requests get (HttpOnly ones included); removes all of them (or only session ones);
    // turns accepting them on or off.
    void set_cookie(const std::string &url, const std::string &set_cookie);
    std::string cookies(const std::string &url) const;
    void clear_cookies(bool session_only = false);
    void set_accept_cookies(bool accept);
    // Engine thread: removes every origin's localStorage and sessionStorage, kept files included.
    void clear_storage();
    // Removes what cache_dir keeps.
    void clear_cache();
    // Engine thread: writes cookies and localStorage that changed to data_dir (also done when the
    // Browser goes).
    void flush();

    struct Impl;
    Impl &impl() { return *impl_; }

 private:
    std::unique_ptr<Impl> impl_;
    void open_document(const std::string &url, const std::string *html,
                       const std::vector<std::pair<std::string, std::string>> &headers);
};

}  // namespace lwv
