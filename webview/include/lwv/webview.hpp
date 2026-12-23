// SPDX-License-Identifier: GPL-3.0-or-later
// lwv::WebView: a web page as a widget of a webOS native app kit app.
//
// Add it to the app's view tree like any other kit view; it lays out where the tree puts it and draws
// the page into that box (scaled so that `viewport_width` CSS pixels fill its width). Each WebView runs
// its own engine (lwv::Browser and lwv::render::Page) on a thread of its own, and plays the page's
// <video> and <audio> (MediaSource included) through the kit's media stack: on the TV on the hardware
// video plane under the UI, on the host decoded in software and drawn by the view.
//
//   auto &web = ctx.ui().root().add<lwv::WebView>(ctx, config);
//   web.load("https://example.com/");
//
// Input comes the kit's way: the view is focusable; while focused, arrows and channel up/down scroll
// the page (an arrow the page cannot scroll any further is left to the kit, which moves focus on), and
// play/pause toggles the page's first video. A Magic Remote or mouse click is a click on the page; the
// wheel scrolls it. Back goes back in the page's history, or calls on_back_at_start.
//
// Threads: everything here is called on the UI (main) thread, and the callbacks in WebViewConfig come
// on the UI thread too, except on_request (engine thread, see below). Call stop() from the app's
// Delegate::on_stop (the destructor does it as well).
//
// Fonts: Liberation Sans, Serif and Mono (the widths of Arial, Times and Courier) from the app's fonts/
// directory; the lwv_webview_add_fonts() CMake function copies them there.
//
// Licence: this links the native app kit, so it is GPL-3.0-or-later (the engine libraries it uses are
// MIT; see the README).
#pragma once

#include <functional>
#include <memory>
#include <string>

#include "lightwebview.hpp"
#include "wnk/ui/view.hpp"

namespace wnk::app {
class Context;
}

namespace lwv {

struct WebViewConfig {
    std::string url;                 // opened as soon as the view has a size; empty: nothing until load()
    std::string user_agent;          // empty: a current desktop Chrome on Linux
    // Another user agent for some pages (engine thread, by the address, as a load begins): "" for user_agent.
    std::function<std::string(const std::string &url)> user_agent_for;
    int viewport_width = 1280;       // CSS pixels across the view; the height follows the view's shape
    std::string regular_font;        // for sans-serif text; empty: Liberation Sans
    std::string bold_font;           // its bold; empty: regular_font
    bool load_images = true;
    std::string block_regex;         // requests whose URL matches are not made
    // TV: the UI is cleared to transparent so the hardware video plane under it shows through the
    // page's video boxes (the app's other views then need backgrounds of their own). Off: the app
    // keeps its clear colour and page video is not visible on the TV.
    bool video_plane = true;

    // The page's console (UI thread). Default: logged under the "console" category.
    std::function<void(const std::string &level, const std::string &text)> on_console;
    // Engine thread, before each request: false blocks it. Must not call into the WebView.
    std::function<bool(const RequestInfo &)> on_request;
    // Back with no page to go back to (UI thread). Unset: nothing happens.
    std::function<void()> on_back_at_start;

    // Cookies and storage. data_dir holds persistent cookies and localStorage between runs; empty: the
    // app's <app dir>/.wnk-state/lwv when the package has one (the directory a jailed app may write),
    // else nothing is kept. "-": nothing is kept. accept_cookies off: none are stored or sent.
    // dom_storage off: the page's localStorage and sessionStorage are null.
    std::string data_dir;
    bool accept_cookies = true;
    bool dom_storage = true;
    // What pages load, and their scripts compiled, is kept in data_dir/cache up to this size, so that the next
    // page of a site neither loads nor compiles it again. 0, or no data_dir: nothing is.
    int64_t cache_bytes = 32 << 20;

    // The main document (UI thread): a load began; it ended (error empty: loaded); its URL changed
    // without a load (a redirect, pushState, a #fragment, back within the page); its title changed.
    std::function<void(const std::string &url)> on_load_started;
    std::function<void(const std::string &url, const std::string &error)> on_load_finished;
    std::function<void(const std::string &url)> on_url_changed;
    std::function<void(const std::string &title)> on_title_changed;
    // Engine thread: a navigation the page asked for (a link, a form, location, history.back()); false
    // cancels it. Must not call into the WebView; to act on the URL, post to the UI thread.
    std::function<bool(const std::string &url)> on_navigation;
    // The page called lwvHost.postMessage(text) (UI thread). Answer with WebView::post_message.
    std::function<void(const std::string &text)> on_message;
};

class WebView : public wnk::ui::View {
 public:
    WebView(wnk::app::Context &ctx, WebViewConfig config);
    ~WebView() override;
    WebView(const WebView &) = delete;
    WebView &operator=(const WebView &) = delete;

    void load(const std::string &url);
    void reload();
    // Goes back in the page's history; `done` (UI thread, may be empty) gets whether it could.
    void go_back(std::function<void(bool)> done = {});
    void go_forward(std::function<void(bool)> done = {});
    // To another address from the page shown, as a link would (load() starts a new history).
    void go_to(const std::string &url);
    // The page's history (UI thread), and one opened again: for a tab put aside.
    void get_history(std::function<void(const PageHistory &)> done);
    void open_history(const PageHistory &history);
    // CSS pixels across the view: fewer make everything on the page larger. The page is laid out again.
    void set_viewport_width(int width);
    // For a page made for TVs, which moves its own focus: the arrows, OK and Back go to it as keys (Back as
    // webOS gives it, "GoBack", 461), and no focus ring is drawn. A pointer works as ever.
    void set_page_keys(bool on);
    bool page_keys() const { return page_keys_; }
    // Runs a script in the page; `done` (UI thread, may be empty) gets its value as JSON, or an error
    // starting with "Error:".
    void evaluate(const std::string &script, std::function<void(const std::string &)> done = {});
    // A "message" event (data: text) on the page's lwvHost object.
    void post_message(const std::string &text);

    // Cookies and storage, done in turn with the page's work; done (UI thread) follows. set_cookie
    // stores a Set-Cookie value as if url's response sent it; get_cookies gives the Cookie header url's
    // requests get. clear_storage removes every origin's localStorage and sessionStorage. Persistent
    // cookies and localStorage are written to data_dir every few seconds and when the view goes.
    void set_cookie(const std::string &url, const std::string &set_cookie, std::function<void()> done = {});
    void get_cookies(const std::string &url, std::function<void(const std::string &)> done);
    void clear_cookies(std::function<void()> done = {});
    void clear_storage(std::function<void()> done = {});
    void clear_cache(std::function<void()> done = {});  // see WebViewConfig::cache_bytes
    void set_accept_cookies(bool accept);
    void scroll_by(float dx, float dy);  // CSS pixels
    // The main document's URL and title, as the last events reported them.
    const std::string &url() const { return url_; }
    const std::string &title() const { return title_; }
    // Stops the engine and the page's media; the view draws nothing afterwards.
    void stop();

    const WebViewConfig &config() const { return config_; }

 protected:
    void layout_content(wnk::ui::Ui &ui, const wnk::Rect &content) override;
    void draw(wnk::ui::Ui &ui) override;
    void update(wnk::ui::Ui &ui, float dt) override;
    bool on_action(wnk::ui::Ui &ui, const wnk::input::ActionEvent &e) override;
    bool on_wheel(wnk::ui::Ui &ui, float notches) override;
    bool on_text(wnk::ui::Ui &ui, const std::string &utf8) override;
    bool on_edit_key(wnk::ui::Ui &ui, wnk::input::EditKey key) override;
    void on_text_input_closed(wnk::ui::Ui &ui) override;
    void on_focus_changed(wnk::ui::Ui &ui, bool focused) override;

 private:
    bool move_focus(int dx, int dy, float reach);
    void end_editing(wnk::ui::Ui &ui);
    struct Impl;
    WebViewConfig config_;
    std::string url_, title_;
    bool page_keys_ = false;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lwv
