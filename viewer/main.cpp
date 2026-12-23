// SPDX-License-Identifier: GPL-3.0-or-later
// lwv-view: a web page on the TV (or a host window): one lwv::WebView filling the screen.
//
// The page to open: launch parameters {"url": "..."} (on the TV: ares-launch org.lwv.view '{"url":...}'),
// or the same JSON as the first argument on the host. Also "ua" (a user agent) and "prof": "1" (what
// LWV_PROF=1 does, for a TV, whose launcher passes no environment).
#include <cstdlib>
#include <string>

#include "lwv/webview.hpp"
#include "wnk/app/app.hpp"
#include "wnk/ui/ui.hpp"

namespace {

std::string param(const std::string &params_json, const char *name) {
    // {"url": "...", "ua": "..."}: enough of JSON for flat string values.
    const size_t k = params_json.find("\"" + std::string(name) + "\"");
    if (k == std::string::npos) return {};
    const size_t q = params_json.find('"', params_json.find(':', k) + 1);
    if (q == std::string::npos) return {};
    std::string out;
    for (size_t i = q + 1; i < params_json.size() && params_json[i] != '"'; ++i) {
        if (params_json[i] == '\\' && i + 1 < params_json.size()) ++i;
        out += params_json[i];
    }
    return out;
}

class Viewer : public wnk::app::Delegate {
 public:
    void on_start(wnk::app::Context &ctx) override {
        const std::string &params = ctx.launch().params_json;
        if (param(params, "prof") == "1") setenv("LWV_PROF", "1", 1);
        lwv::WebViewConfig config;
        config.url = param(params, "url");
        if (config.url.empty()) config.url = "https://example.com/";
        config.user_agent = param(params, "ua");
        config.data_dir = param(params, "data");  // cookies, storage and the cache are kept there
        wnk::app::Context *c = &ctx;
        config.on_back_at_start = [c] { c->quit("back at the first page"); };
        web_ = &ctx.ui().root().add<lwv::WebView>(ctx, config);
        web_->set_page_keys(param(params, "keys") == "page");
        ctx.ui().focus(web_);
    }

    void on_stop(wnk::app::Context &) override {
        if (web_ != nullptr) web_->stop();
    }

 private:
    lwv::WebView *web_ = nullptr;
};

}  // namespace

int main(int argc, char **argv) {
    wnk::app::AppConfig config;
    config.fallback_app_id = "org.lwv.view";
    config.title = "Lightwebview";
    config.http = true;  // the media sources' transport
    config.images = false;
    config.double_back_exit = false;
    return wnk::app::run(argc, argv, config, [] { return std::make_unique<Viewer>(); });
}
