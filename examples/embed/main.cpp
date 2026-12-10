// SPDX-License-Identifier: GPL-3.0-or-later
// lwv-embed: an lwv::WebView as one part of a kit app's screen. A header of kit buttons and a label
// sits above the page; the page lays out in what is left, away from the screen's edges.
//
//   Back / Home        the page's history; the start page
//   Title              asks the page for document.title (WebView::evaluate) and shows it
//   the label          the page's title, or its last console message
//
// Page events are logged under "embed"; a message the page sends with lwvHost.postMessage(text) is
// answered with "pong: " + text (WebView::post_message).
//
// Launch parameters: {"url": "..."} as for lwv-view; "block": navigations the page asks for whose URL
// contains this text are cancelled (WebViewConfig::on_navigation); "data": where cookies and
// localStorage are kept ("-": nowhere; default: the package's .wnk-state/lwv).
//
// The page may ask the app (lwvHost.postMessage) for "cookies" (the answer: "cookies: " + the Cookie
// header of the page's URL) or to "clear" cookies and storage (the answer: "cleared").
#include <string>

#include "lwv/webview.hpp"
#include "wnk/app/app.hpp"
#include "wnk/log.hpp"
#include "wnk/ui/ui.hpp"
#include "wnk/ui/widgets.hpp"

namespace {

std::string param(const std::string &params_json, const char *name) {
    const size_t k = params_json.find("\"" + std::string(name) + "\"");
    if (k == std::string::npos) return {};
    const size_t q = params_json.find('"', params_json.find(':', k) + 1);
    const size_t e = q == std::string::npos ? q : params_json.find('"', q + 1);
    return e == std::string::npos ? std::string() : params_json.substr(q + 1, e - q - 1);
}

class Embed : public wnk::app::Delegate {
 public:
    void on_start(wnk::app::Context &ctx) override {
        home_ = param(ctx.launch().params_json, "url");
        const std::string block = param(ctx.launch().params_json, "block");
        if (home_.empty()) home_ = "https://example.com/";

        auto &screen = ctx.ui().root().add<wnk::ui::Column>(24);
        screen.set_width(wnk::ui::Dim::fill()).set_height(wnk::ui::Dim::fill());
        screen.set_padding(wnk::ui::Insets::all(48));
        screen.set_background(wnk::render::Color{0.12f, 0.14f, 0.18f, 1});

        auto &bar = screen.add<wnk::ui::Row>(16);
        bar.set_width(wnk::ui::Dim::fill());
        bar.add<wnk::ui::Button>("Back", [this](wnk::ui::Ui &) { web_->go_back(); });
        bar.add<wnk::ui::Button>("Home", [this](wnk::ui::Ui &) { web_->load(home_); });
        bar.add<wnk::ui::Button>("Title", [this](wnk::ui::Ui &) {
            web_->evaluate("document.title", [this](const std::string &title) {
                WNK_LOGI("embed", "title: %s", title.c_str());
                status_->set_text("Title: " + title);
            });
        });
        status_ = &bar.add<wnk::ui::Label>("Loading…");
        status_->set_width(wnk::ui::Dim::fill());

        lwv::WebViewConfig config;
        config.data_dir = param(ctx.launch().params_json, "data");
        config.url = home_;
        config.on_console = [this](const std::string &level, const std::string &text) {
            WNK_LOGI("console", "%s: %.2000s", level.c_str(), text.c_str());
            status_->set_text(text);
        };
        config.on_load_started = [](const std::string &url) { WNK_LOGI("embed", "load started %s", url.c_str()); };
        config.on_load_finished = [](const std::string &url, const std::string &error) {
            WNK_LOGI("embed", "load finished %s%s%s", url.c_str(), error.empty() ? "" : ": ", error.c_str());
        };
        config.on_url_changed = [](const std::string &url) { WNK_LOGI("embed", "url %s", url.c_str()); };
        config.on_title_changed = [this](const std::string &title) {
            WNK_LOGI("embed", "title changed: %s", title.c_str());
            status_->set_text(title);
        };
        config.on_message = [this](const std::string &text) {
            WNK_LOGI("embed", "message: %s", text.c_str());
            if (text == "cookies") {  // not logged here: cookies may be secrets
                web_->get_cookies(web_->url(), [this](const std::string &c) { web_->post_message("cookies: " + c); });
            } else if (text == "clear") {
                web_->clear_cookies([this] { web_->clear_storage([this] { web_->post_message("cleared"); }); });
            } else {
                web_->post_message("pong: " + text);
            }
        };
        if (!block.empty()) {
            config.on_navigation = [block](const std::string &url) {  // engine thread
                const bool allow = url.find(block) == std::string::npos;
                WNK_LOGI("embed", "navigation to %s %s", url.c_str(), allow ? "allowed" : "cancelled");
                return allow;
            };
        }
        wnk::app::Context *c = &ctx;
        config.on_back_at_start = [c] { c->quit("back at the first page"); };
        web_ = &screen.add<lwv::WebView>(ctx, config);
        ctx.ui().focus(web_);
    }

    void on_stop(wnk::app::Context &) override {
        if (web_ != nullptr) web_->stop();
    }

 private:
    std::string home_;
    lwv::WebView *web_ = nullptr;
    wnk::ui::Label *status_ = nullptr;
};

}  // namespace

int main(int argc, char **argv) {
    wnk::app::AppConfig config;
    config.fallback_app_id = "org.lwv.embed";
    config.title = "Lightwebview embedded";
    config.http = true;  // the media sources' transport
    config.images = false;
    config.double_back_exit = false;
    return wnk::app::run(argc, argv, config, [] { return std::make_unique<Embed>(); });
}
