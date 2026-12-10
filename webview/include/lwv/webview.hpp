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
// Fonts: Atkinson Hyperlegible from the app's fonts/ directory unless the config names others; the
// lwv_webview_add_fonts() CMake function copies the kit's fonts there.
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
    int viewport_width = 1280;       // CSS pixels across the view; the height follows the view's shape
    std::string regular_font;        // empty: <app dir>/fonts/AtkinsonHyperlegible-Regular.ttf
    std::string bold_font;           // empty: <app dir>/fonts/AtkinsonHyperlegible-Bold.ttf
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
};

class WebView : public wnk::ui::View {
 public:
    WebView(wnk::app::Context &ctx, WebViewConfig config);
    ~WebView() override;
    WebView(const WebView &) = delete;
    WebView &operator=(const WebView &) = delete;

    void load(const std::string &url);
    // Goes back in the page's history; `done` (UI thread, may be empty) gets whether it could.
    void go_back(std::function<void(bool)> done = {});
    // Runs a script in the page; `done` (UI thread, may be empty) gets its value as JSON, or an error
    // starting with "Error:".
    void evaluate(const std::string &script, std::function<void(const std::string &)> done = {});
    void scroll_by(float dx, float dy);  // CSS pixels
    // Stops the engine and the page's media; the view draws nothing afterwards.
    void stop();

    const WebViewConfig &config() const { return config_; }

 protected:
    void layout_content(wnk::ui::Ui &ui, const wnk::Rect &content) override;
    void draw(wnk::ui::Ui &ui) override;
    void update(wnk::ui::Ui &ui, float dt) override;
    bool on_action(wnk::ui::Ui &ui, const wnk::input::ActionEvent &e) override;
    bool on_wheel(wnk::ui::Ui &ui, float notches) override;

 private:
    struct Impl;
    WebViewConfig config_;
    std::unique_ptr<Impl> impl_;
};

}  // namespace lwv
