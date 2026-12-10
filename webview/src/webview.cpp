// SPDX-License-Identifier: GPL-3.0-or-later
// lwv::WebView (webview.hpp).
//
//   engine thread: lwv::Browser (scripts, DOM, network) and lwv::render::Page (layout → display list)
//   UI thread:     the view draws the latest display list and the media pictures; input goes to the
//                  engine thread as posted tasks, results and page events come back through the kit's
//                  main dispatcher
#include "lwv/webview.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "lightwebview_render.hpp"
#include "media_host.hpp"
#include "wnk/app/app.hpp"
#include "wnk/image/image.hpp"
#include "wnk/log.hpp"
#include "wnk/render/font.hpp"
#include "wnk/ui/ui.hpp"

namespace lwv {

namespace {

constexpr const char *kCat = "view";

// --- fonts ------------------------------------------------------------------------------------------

// CSS sizes are em sizes; the kit's fonts are sized by pixel height (ascent - descent, stb_truetype's
// ScaleForPixelHeight). The ratio comes from the font file's head and hhea tables.
float em_ratio(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto u16 = [&](size_t o) { return o + 2 <= d.size() ? static_cast<unsigned>((d[o] << 8) | d[o + 1]) : 0u; };
    auto u32 = [&](size_t o) { return o + 4 <= d.size() ? (u16(o) << 16) | u16(o + 2) : 0u; };
    unsigned upem = 0;
    int asc = 0, desc = 0;
    const unsigned tables = u16(4);
    for (unsigned i = 0; i < tables; ++i) {
        const size_t rec = 12 + i * 16;
        if (rec + 16 > d.size()) break;
        const std::string tag(reinterpret_cast<const char *>(&d[rec]), 4);
        const size_t off = u32(rec + 8);
        if (tag == "head") upem = u16(off + 18);
        if (tag == "hhea") {
            asc = static_cast<int16_t>(u16(off + 4));
            desc = static_cast<int16_t>(u16(off + 6));
        }
    }
    return upem > 0 && asc - desc > 0 ? static_cast<float>(asc - desc) / upem : 1.2f;
}

class KitFonts : public render::Fonts {
 public:
    bool load(wnk::render::Renderer &r, const std::string &regular, const std::string &bold) {
        const std::string paths[2] = {regular, bold};
        for (int i = 0; i < 2; ++i) {
            std::string err;
            faces_[i] = wnk::render::FontFace::from_file(paths[i], &err);
            ids_[i] = r.load_font_file(paths[i], &err);
            ratio_[i] = em_ratio(paths[i]);
            if (!faces_[i] || ids_[i] == wnk::render::kNoFont) {
                WNK_LOGE(kCat, "font %s: %s", paths[i].c_str(), err.c_str());
                return false;
            }
        }
        return true;
    }

    // Engine thread.
    int open(const std::string &, float size, int weight, bool, render::FontInfo *info) override {
        const int face = weight >= 600 ? 1 : 0;
        const float px = size * ratio_[face];
        const auto m = faces_[face]->metrics(px);
        if (info != nullptr) {
            info->ascent = m.ascent;
            info->descent = m.descent;
            info->height = m.ascent + m.descent + m.line_gap;
            info->x_height = size * 0.53f;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        handles_.push_back({face, px});
        return static_cast<int>(handles_.size());
    }
    float width(int font, std::string_view utf8) override {
        Handle h;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (font <= 0 || font > static_cast<int>(handles_.size())) return 0;
            h = handles_[font - 1];
        }
        return faces_[h.face]->measure(utf8, h.px);
    }

    // UI thread: the kit font and the size to draw a handle at (in CSS pixels).
    bool style(int font, wnk::render::FontId *id, float *px) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (font <= 0 || font > static_cast<int>(handles_.size())) return false;
        *id = ids_[handles_[font - 1].face];
        *px = handles_[font - 1].px;
        return true;
    }

 private:
    struct Handle {
        int face = 0;
        float px = 16;
    };
    std::unique_ptr<wnk::render::FontFace> faces_[2];
    wnk::render::FontId ids_[2] = {};
    float ratio_[2] = {1.2f, 1.2f};
    std::mutex mutex_;
    std::vector<Handle> handles_;
};

class KitDecoder : public render::ImageDecoder {
 public:
    std::shared_ptr<const render::Image> decode(const std::string &bytes) override {
        wnk::image::DecodeLimits limits;
        limits.animate = false;
        auto r = wnk::image::decode_image(bytes, 0, 0, limits);
        if (r.error != wnk::image::ImageError::None || !r.image) return nullptr;
        auto img = std::make_shared<render::Image>();
        img->width = r.image->width;
        img->height = r.image->height;
        img->rgba = std::move(r.image->pixels);
        return img;
    }
};

wnk::render::Color kit_color(const render::Color &c) { return {c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f}; }

constexpr const char *kDefaultUserAgent =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36";

}  // namespace

// --- the engine thread ------------------------------------------------------------------------------

// Owns the Browser and the Page; the UI thread reaches them through post(). Tasks posted before the
// thread starts (the view has no size yet) run as soon as it does.
class Engine {
 public:
    Engine(wnk::app::Context &ctx, KitFonts &fonts, std::shared_ptr<webview::KitMediaHost> media)
        : ctx_(ctx), fonts_(fonts), media_(std::move(media)) {}
    ~Engine() { stop(); }

    // LWV_PROF: frames the UI drew and the time it took, since the last report.
    std::atomic<int> draws{0};
    std::atomic<int64_t> draw_us{0};

    bool started() const { return thread_.joinable(); }

    void start(Options opt) {
        opt_ = std::move(opt);
        std::promise<void> ready;
        auto started = ready.get_future();
        thread_ = std::thread([this, &ready] {
            browser_ = std::make_unique<Browser>(opt_);
            page_ = std::make_unique<render::Page>(*browser_, fonts_, decoder_);
            media_->set_browser(browser_.get());
            {
                std::lock_guard<std::mutex> lock(early_mutex_);
                for (auto &fn : early_) browser_->post(std::move(fn));
                early_.clear();
                running_ = true;
            }
            ready.set_value();
            loop();
        });
        started.wait();
    }

    void stop() {
        if (!thread_.joinable()) return;
        quit_ = true;
        browser_->post([] {});
        thread_.join();
        // After the thread: the UI thread may still read the display list until now.
        media_->set_browser(nullptr);
        page_.reset();
        browser_.reset();
    }

    // Any thread: runs fn on the engine thread (with the Browser and Page made).
    void post(std::function<void()> fn) {
        {
            std::lock_guard<std::mutex> lock(early_mutex_);
            if (!running_) {
                early_.push_back(std::move(fn));
                return;
            }
        }
        browser_->post(std::move(fn));
    }

    Browser &browser() { return *browser_; }  // engine thread
    render::Page *page() { return page_.get(); }
    std::shared_ptr<const render::DisplayList> display_list() const { return page_ ? page_->display_list() : nullptr; }
    const Options &options() const { return opt_; }
    // Engine thread, after the page drew again: the title it now has (called only when it changes).
    std::function<void(const std::string &)> on_title;

 private:
    void loop() {
        auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        std::chrono::milliseconds gap(30);
        const bool prof = std::getenv("LWV_PROF") != nullptr;  // LWV_PROF=1: where the engine's time goes
        auto prof_at = std::chrono::steady_clock::now();
        double script_ms = 0, update_ms = 0;
        render::Page::Stats seen;
        // LWV_EVAL="MS:script": runs script MS ms after the engine starts and logs its value (debugging).
        std::string eval_script;
        auto eval_at = std::chrono::steady_clock::time_point::max();
        if (const char *e = std::getenv("LWV_EVAL")) {
            const std::string v = e;
            const size_t colon = v.find(':');
            if (colon != std::string::npos) {
                eval_script = v.substr(colon + 1);
                eval_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::atoi(v.substr(0, colon).c_str()));
            }
        }
        while (!quit_) {
            if (std::chrono::steady_clock::now() >= eval_at) {
                eval_at = std::chrono::steady_clock::time_point::max();
                WNK_LOGI(kCat, "eval: %.4000s", browser_->evaluate(eval_script).c_str());
            }
            const auto t0 = std::chrono::steady_clock::now();
            browser_->run_for(8);
            const auto now = std::chrono::steady_clock::now();
            script_ms += std::chrono::duration<double, std::milli>(now - t0).count();
            if (now - last >= gap) {
                last = now;
                if (page_->update()) {
                    ctx_.dispatcher().post([] {});  // wakes the UI to draw it
                    std::string t = browser_->title();
                    if (t != title_) {
                        title_ = std::move(t);
                        if (on_title) on_title(title_);
                    }
                }
                const auto spent = std::chrono::steady_clock::now() - now;
                update_ms += std::chrono::duration<double, std::milli>(spent).count();
                // Pages that change their DOM all the time (players' time displays, animations) would
                // otherwise have the engine rebuild nonstop: wait three times what the last update
                // took, so updating uses at most about a quarter of a core.
                gap = std::clamp(std::chrono::duration_cast<std::chrono::milliseconds>(spent * 3), std::chrono::milliseconds(30),
                                 std::chrono::milliseconds(1000));
            }
            if (prof && now - prof_at >= std::chrono::seconds(1)) {
                report(seen, script_ms, update_ms);
                script_ms = update_ms = 0;
                prof_at = now;
            }
        }
    }

    void report(render::Page::Stats &seen, double script_ms, double update_ms) {
        const render::Page::Stats st = page_->stats();
        using ull = unsigned long long;
        WNK_LOGI(kCat,
                 "prof: loop+scripts %.0f ms, update %.0f ms (%llu lists, %llu builds %.0f ms, %llu partial %.0f ms, %llu layouts "
                 "%.0f ms, record %.0f ms), ui draws %d %.0f ms",
                 script_ms, update_ms, static_cast<ull>(st.updates - seen.updates), static_cast<ull>(st.builds - seen.builds),
                 st.build_ms - seen.build_ms, static_cast<ull>(st.updates_partial - seen.updates_partial),
                 st.partial_ms - seen.partial_ms, static_cast<ull>(st.layouts - seen.layouts), st.layout_ms - seen.layout_ms,
                 st.record_ms - seen.record_ms, draws.exchange(0), draw_us.exchange(0) / 1000.0);
        if (st.builds != seen.builds) {
            WNK_LOGI(kCat, "prof: whole builds for styles %llu, size %llu, :has %llu, siblings %llu, untracked %llu, other %llu",
                     static_cast<ull>(st.full_for_styles - seen.full_for_styles), static_cast<ull>(st.full_for_size - seen.full_for_size),
                     static_cast<ull>(st.full_for_has - seen.full_for_has),
                     static_cast<ull>(st.full_for_siblings - seen.full_for_siblings),
                     static_cast<ull>(st.full_for_all - seen.full_for_all), static_cast<ull>(st.full_for_other - seen.full_for_other));
            if (st.full_for_size != seen.full_for_size) WNK_LOGI(kCat, "prof: too big: %s", st.last_size.c_str());
        }
        seen = st;
    }

    wnk::app::Context &ctx_;
    KitFonts &fonts_;
    KitDecoder decoder_;
    std::shared_ptr<webview::KitMediaHost> media_;
    Options opt_;
    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::unique_ptr<Browser> browser_;
    std::unique_ptr<render::Page> page_;
    std::string title_;
    std::mutex early_mutex_;
    std::vector<std::function<void()>> early_;
    bool running_ = false;
};

// --- the view ---------------------------------------------------------------------------------------

struct WebView::Impl {
    explicit Impl(wnk::app::Context &c) : ctx(c) {}

    wnk::app::Context &ctx;
    KitFonts fonts;
    bool fonts_ok = false;
    std::shared_ptr<webview::KitMediaHost> media;
    std::unique_ptr<Engine> engine;
    // Callbacks posted to the UI thread check this, so they do nothing once the view is gone.
    std::shared_ptr<bool> alive = std::make_shared<bool>(true);
    bool stopped = false;

    struct Tex {
        std::weak_ptr<const render::Image> image;
        wnk::render::TextureId id;
    };
    std::unordered_map<const render::Image *, Tex> textures;
    wnk::render::Renderer *renderer = nullptr;
    bool dump = std::getenv("LWV_DUMP") != nullptr;
    uint64_t dumped = ~0ull;
    wnk::app::WakeLock wake;
    bool awake = false;

    // Runs fn on the UI thread unless the view is gone by then.
    void to_ui(std::function<void()> fn) {
        std::weak_ptr<bool> weak = alive;
        ctx.dispatcher().post([weak, fn = std::move(fn)] {
            if (!weak.expired()) fn();
        });
    }

    wnk::render::TextureId texture_for(wnk::render::Renderer &r, const std::shared_ptr<const render::Image> &img) {
        auto it = textures.find(img.get());
        if (it != textures.end() && !it->second.image.expired()) return it->second.id;
        if (it != textures.end()) {
            r.destroy_texture(it->second.id);
            textures.erase(it);
        }
        const auto id = r.create_texture(img->width, img->height, img->rgba.data());
        textures[img.get()] = Tex{img, id};
        return id;
    }

    // CSS pixels of the page per logical unit of the canvas.
    float zoom(const wnk::Rect &frame) const {
        const int vw = engine && engine->started() ? engine->options().viewport_width : 1280;
        return vw > 0 && frame.w > 0 ? frame.w / static_cast<float>(vw) : 1.0f;
    }
};

WebView::WebView(wnk::app::Context &ctx, WebViewConfig config) : config_(std::move(config)), impl_(std::make_unique<Impl>(ctx)) {
    set_width(wnk::ui::Dim::fill());
    set_height(wnk::ui::Dim::fill());
    set_focusable(true);
    set_focus_ring(false);
    const std::string dir = ctx.launch().app_dir;
    const std::string regular = config_.regular_font.empty() ? dir + "/fonts/AtkinsonHyperlegible-Regular.ttf" : config_.regular_font;
    const std::string bold = config_.bold_font.empty() ? dir + "/fonts/AtkinsonHyperlegible-Bold.ttf" : config_.bold_font;
    impl_->fonts_ok = impl_->fonts.load(ctx.renderer(), regular, bold);
    impl_->media = std::make_shared<webview::KitMediaHost>(ctx);
    impl_->engine = std::make_unique<Engine>(ctx, impl_->fonts, impl_->media);
#if !LWV_SOFT_VIDEO
    if (config_.video_plane) ctx.ui().set_clear_color(wnk::render::kTransparent);  // the video plane shows through
#endif
    if (!config_.url.empty()) load(config_.url);
}

WebView::~WebView() { stop(); }

void WebView::stop() {
    if (impl_->stopped) return;
    impl_->stopped = true;
    impl_->engine->stop();
    impl_->media->stop_all();
    impl_->wake.release();
    if (impl_->renderer != nullptr) {
        for (auto &[k, t] : impl_->textures) {
            (void)k;
            impl_->renderer->destroy_texture(t.id);
        }
    }
    impl_->textures.clear();
}

void WebView::load(const std::string &url) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    impl_->engine->post([e, url] {
        WNK_LOGI(kCat, "open %s", url.c_str());
        e->browser().open(url);
    });
}

void WebView::reload() {
    if (!url_.empty()) load(url_);
}

void WebView::post_message(const std::string &text) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    impl_->engine->post([e, text] { e->browser().post_message(text); });
}

void WebView::go_back(std::function<void(bool)> done) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    impl_->engine->post([e, impl, done = std::move(done)] {
        const bool went = e->browser().back();
        if (done) impl->to_ui([done, went] { done(went); });
    });
}

void WebView::evaluate(const std::string &script, std::function<void(const std::string &)> done) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    impl_->engine->post([e, impl, script, done = std::move(done)] {
        std::string value = e->browser().evaluate(script);
        if (done) impl->to_ui([done, value = std::move(value)] { done(value); });
    });
}

void WebView::scroll_by(float dx, float dy) {
    if (render::Page *p = impl_->engine->page()) p->scroll_by(dx, dy);
}

void WebView::layout_content(wnk::ui::Ui &ui, const wnk::Rect &content) {
    View::layout_content(ui, content);
    if (impl_->stopped || impl_->engine->started() || content.w < 1 || content.h < 1 || !impl_->fonts_ok) return;
    // The engine starts once the view has a size: the viewport's height follows the view's shape.
    Options opt;
    opt.media = impl_->media;
    opt.viewport_width = std::max(1, config_.viewport_width);
    opt.viewport_height = std::max(1, static_cast<int>(std::lround(content.h * opt.viewport_width / content.w)));
    // Pages pick their player by browser: a current desktop Chrome plays HLS natively (Chrome 142 and
    // later), which is what the kit gives a page with no MediaSource.
    opt.user_agent = config_.user_agent.empty() ? kDefaultUserAgent : config_.user_agent;
    opt.load_images = config_.load_images;
    opt.block_regex = config_.block_regex;
    opt.on_request = config_.on_request;
    opt.on_navigation = config_.on_navigation;
    // Page events reach the app on the UI thread; url() and title() follow them.
    {
        Impl *impl = impl_.get();
        WebView *self = this;
        opt.on_load_started = [impl, self](const std::string &url) {
            impl->to_ui([self, url] {
                self->url_ = url;
                if (self->config_.on_load_started) self->config_.on_load_started(url);
            });
        };
        opt.on_load_finished = [impl, self](const std::string &url, const std::string &error) {
            impl->to_ui([self, url, error] {
                if (error.empty()) self->url_ = url;
                if (self->config_.on_load_finished) self->config_.on_load_finished(url, error);
            });
        };
        opt.on_url_changed = [impl, self](const std::string &url) {
            impl->to_ui([self, url] {
                self->url_ = url;
                if (self->config_.on_url_changed) self->config_.on_url_changed(url);
            });
        };
        opt.on_host_message = [impl, self](const std::string &text) {
            impl->to_ui([self, text] {
                if (self->config_.on_message) self->config_.on_message(text);
            });
        };
        impl_->engine->on_title = [impl, self](const std::string &title) {
            impl->to_ui([self, title] {
                self->title_ = title;
                if (self->config_.on_title_changed) self->config_.on_title_changed(title);
            });
        };
    }
    if (config_.on_console) {
        Impl *impl = impl_.get();
        auto cb = config_.on_console;
        opt.on_console = [impl, cb](const std::string &level, const std::string &text) {
            impl->to_ui([cb, level, text] { cb(level, text); });
        };
    } else {
        opt.on_console = [](const std::string &level, const std::string &text) {
            WNK_LOGI("console", "%s: %.2000s", level.c_str(), text.c_str());
        };
    }
    impl_->engine->start(std::move(opt));
}

void WebView::draw(wnk::ui::Ui &ui) {
    if (impl_->stopped) return;
    Engine &engine = *impl_->engine;
    const auto t0 = std::chrono::steady_clock::now();
    struct Timed {
        Engine &e;
        std::chrono::steady_clock::time_point t0;
        ~Timed() {
            ++e.draws;
            e.draw_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        }
    } timed{engine, t0};
    wnk::render::Renderer &r = ui.renderer();
    impl_->renderer = &r;
    const wnk::Rect frame = screen_rect();
    r.push_clip(frame);
    struct Unclip {
        wnk::render::Renderer &r;
        ~Unclip() { r.pop_clip(); }
    } unclip{r};
    auto dl = engine.display_list();
    if (!dl || dl->ops.empty()) {
        r.fill_rect(frame, wnk::render::kWhite);
        return;
    }
    if (impl_->dump && dl->version != impl_->dumped) {  // LWV_DUMP=1: video boxes and what is drawn over them
        impl_->dumped = dl->version;
        size_t i = 0, video = SIZE_MAX;
        for (const render::Op &op : dl->ops) {
            if (op.kind == render::Op::Kind::Video) {
                video = i;
                WNK_LOGI(kCat, "dump v%llu: video %d at %.0f,%.0f %.0fx%.0f (op %zu of %zu)", static_cast<unsigned long long>(dl->version),
                         op.media, op.box.x, op.box.y, op.box.w, op.box.h, i, dl->ops.size());
            } else if (video != SIZE_MAX && op.kind == render::Op::Kind::Fill && op.color.a > 200 && op.box.w * op.box.h > 10000) {
                WNK_LOGI(kCat, "dump   then fill #%02x%02x%02x a%d at %.0f,%.0f %.0fx%.0f", op.color.r, op.color.g, op.color.b, op.color.a,
                         op.box.x, op.box.y, op.box.w, op.box.h);
            }
            ++i;
        }
    }
    render::Page *page = engine.page();
    const float zoom = impl_->zoom(frame);
    const float sx = page->scroll_x(), sy = page->scroll_y();
    const float vh = frame.h / zoom;
    r.fill_rect(frame, kit_color(dl->background));
    auto to_screen = [&](const render::Box &b) {
        return wnk::Rect{frame.x + (b.x - sx) * zoom, frame.y + (b.y - sy) * zoom, b.w * zoom, b.h * zoom};
    };
    for (const render::Op &op : dl->ops) {
        // Skip what is off screen (text boxes hold the baseline in y).
        const float top = op.kind == render::Op::Kind::Text ? op.box.y - op.box.h : op.box.y;
        if (top > sy + vh || top + op.box.h * 2 < sy) continue;
        if (op.clipped) {
            if (op.clip.y > sy + vh || op.clip.y + op.clip.h < sy) continue;
            r.push_clip(to_screen(op.clip));
        }
        switch (op.kind) {
            case render::Op::Kind::Fill: r.fill_rect(to_screen(op.box), kit_color(op.color), op.radius * zoom); break;
            case render::Op::Kind::Border:
                r.stroke_rect(to_screen(op.box), kit_color(op.color), std::max(1.0f, op.width * zoom), op.radius * zoom);
                break;
            case render::Op::Kind::Text: {
                wnk::render::FontId id;
                float px;
                if (!impl_->fonts.style(op.font, &id, &px)) break;
                wnk::render::TextStyle st;
                st.font = id;
                st.size = px * zoom;
                st.color = kit_color(op.color);
                r.draw_text(st, {frame.x + (op.box.x - sx) * zoom, frame.y + (op.box.y - sy) * zoom}, op.text);
                break;
            }
            case render::Op::Kind::Image:
                if (op.image && op.image->width > 0) r.draw_image(impl_->texture_for(r, op.image), to_screen(op.box), kit_color(op.color));
                break;
            case render::Op::Kind::Video: impl_->media->present(op.media, to_screen(op.box), r); break;
        }
        if (op.clipped) r.pop_clip();
    }
    // Textures of images no longer in any display list.
    for (auto it = impl_->textures.begin(); it != impl_->textures.end();) {
        if (it->second.image.expired()) {
            r.destroy_texture(it->second.id);
            it = impl_->textures.erase(it);
        } else {
            ++it;
        }
    }
}

void WebView::update(wnk::ui::Ui &ui, float dt) {
    View::update(ui, dt);
    if (impl_->stopped) return;
    auto &media = *impl_->media;
    media.tick();
    if (media.any_playing()) {
        if (!impl_->awake) impl_->wake = impl_->ctx.keep_screen_on("video");
        impl_->awake = true;
        // Draw again only for a new software picture: with the hardware plane, nothing the UI draws
        // changes while a video plays, and drawing every refresh kept a TV core busy.
        if (media.new_picture()) impl_->ctx.dispatcher().post([] {});
    } else if (impl_->awake) {
        impl_->wake.release();
        impl_->awake = false;
    }
}

bool WebView::on_action(wnk::ui::Ui &ui, const wnk::input::ActionEvent &e) {
    render::Page *page = impl_->engine->page();
    if (impl_->stopped || page == nullptr) return View::on_action(ui, e);
    using A = wnk::input::Action;
    using P = wnk::input::Phase;
    const float step = static_cast<float>(impl_->engine->options().viewport_height);
    // Scrolls; false when the page is already at that edge (the kit then moves focus on).
    auto scroll = [&](float dx, float dy) {
        if (e.phase == P::Release) return true;
        const float x = page->scroll_x(), y = page->scroll_y();
        page->scroll_by(dx, dy);
        return page->scroll_x() != x || page->scroll_y() != y;
    };
    switch (e.action) {
        case A::Up: return scroll(0, -step * 0.15f);
        case A::Down: return scroll(0, step * 0.15f);
        case A::Left: return scroll(-step * 0.15f, 0);
        case A::Right: return scroll(step * 0.15f, 0);
        case A::ChannelUp: scroll(0, -step * 0.9f); return true;
        case A::ChannelDown: scroll(0, step * 0.9f); return true;
        case A::Confirm: {
            // A click (the kit turns a pointer click into OK on the view under it) at the pointer.
            if (e.phase != P::Press || !ui.pointer_active()) return true;
            const wnk::Rect frame = screen_rect();
            const wnk::Point p = ui.pointer_position();
            const float zoom = impl_->zoom(frame);
            const float x = (p.x - frame.x) / zoom, y = (p.y - frame.y) / zoom;
            impl_->engine->post([page, x, y] { page->click(x, y); });
            return true;
        }
        case A::PlayPause:
        case A::Play:
        case A::Pause:
            if (e.phase == P::Press) {
                evaluate("(function(){var m=document.querySelector('video,audio');if(m){if(m.paused)m.play();else m.pause();}})()");
            }
            return true;
        case A::Back:
            if (e.phase == P::Press) {
                auto at_start = config_.on_back_at_start;
                go_back([at_start](bool went) {
                    if (!went && at_start) at_start();
                });
            }
            return true;
        default: return View::on_action(ui, e);
    }
}

bool WebView::on_wheel(wnk::ui::Ui &, float notches) {
    if (impl_->stopped) return false;
    scroll_by(0, -notches * 120);
    return true;
}

}  // namespace lwv
