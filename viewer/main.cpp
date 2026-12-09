// SPDX-License-Identifier: GPL-3.0-or-later
// lwv-view: a web page on the TV (or a host window), drawn with the webOS native app kit.
//
//   engine thread: lwv::Browser (scripts, DOM, network) and lwv::render::Page (layout → display list)
//   UI thread:     the kit's app shell; PageView draws the latest display list and the media pictures,
//                  input goes to the engine thread as posted tasks
//
// The page to open: launch parameters {"url": "..."} (on the TV: ares-launch org.lwv.view '{"url":...}'),
// or the same JSON as the first argument on the host.
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "lightwebview.hpp"
#include "lightwebview_render.hpp"
#include "media_host.hpp"
#include "wnk/app/app.hpp"
#include "wnk/image/image.hpp"
#include "wnk/log.hpp"
#include "wnk/render/font.hpp"

namespace lwv::viewer {

namespace {

constexpr const char *kCat = "view";
constexpr float kCanvasW = 1920, kCanvasH = 1080;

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

}  // namespace

// --- the page on screen ---------------------------------------------------------------------------

class Engine;

class PageView : public wnk::ui::View {
 public:
    PageView(Engine &engine, KitFonts &fonts, KitMediaHost &media) : engine_(engine), fonts_(fonts), media_(media) {
        set_width(wnk::ui::Dim::fill());
        set_height(wnk::ui::Dim::fill());
    }
    ~PageView() override;

 protected:
    void draw(wnk::ui::Ui &ui) override;

 private:
    wnk::render::TextureId texture_for(wnk::render::Renderer &r, const std::shared_ptr<const render::Image> &img);

    Engine &engine_;
    KitFonts &fonts_;
    KitMediaHost &media_;
    struct Tex {
        std::weak_ptr<const render::Image> image;
        wnk::render::TextureId id;
    };
    std::unordered_map<const render::Image *, Tex> textures_;
    wnk::render::Renderer *renderer_ = nullptr;
    bool dump_ = std::getenv("LWV_DUMP") != nullptr;
    uint64_t dumped_ = ~0ull;
};

// The engine thread: owns the Browser and the Page; everything else reaches them through post().
class Engine {
 public:
    Engine(wnk::app::Context &ctx, KitFonts &fonts, std::shared_ptr<KitMediaHost> media, Options opt)
        : ctx_(ctx), fonts_(fonts), media_(std::move(media)), opt_(std::move(opt)) {}
    ~Engine() { stop(); }

    // LWV_PROF: frames the UI drew and the time it took, since the last report.
    std::atomic<int> draws{0};
    std::atomic<int64_t> draw_us{0};

    void start(const std::string &url) {
        std::promise<void> ready;
        auto started = ready.get_future();
        thread_ = std::thread([this, url, &ready] {
            browser_ = std::make_unique<Browser>(opt_);
            page_ = std::make_unique<render::Page>(*browser_, fonts_, decoder_);
            media_->set_browser(browser_.get());
            ready.set_value();
            WNK_LOGI(kCat, "open %s", url.c_str());
            browser_->open(url);
            auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
            std::chrono::milliseconds gap(30);
            const bool prof = std::getenv("LWV_PROF") != nullptr;  // LWV_PROF=1: where the engine's time goes
            auto prof_at = std::chrono::steady_clock::now();
            double script_ms = 0, update_ms = 0;
            render::Page::Stats seen;
            // LWV_EVAL="MS:script": runs script MS ms after opening and logs its value (debugging pages).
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
                    if (page_->update()) ctx_.dispatcher().post([] {});  // wakes the UI to draw it
                    const auto spent = std::chrono::steady_clock::now() - now;
                    update_ms += std::chrono::duration<double, std::milli>(spent).count();
                    // Pages that change their DOM all the time (players' time displays, animations) would
                    // otherwise have the engine rebuild nonstop: wait three times what the last update
                    // took, so updating uses at most about a quarter of a core.
                    gap = std::clamp(std::chrono::duration_cast<std::chrono::milliseconds>(spent * 3),
                                     std::chrono::milliseconds(30), std::chrono::milliseconds(1000));
                }
                if (prof && now - prof_at >= std::chrono::seconds(1)) {
                    const render::Page::Stats st = page_->stats();
                    WNK_LOGI(kCat, "prof: loop+scripts %.0f ms, update %.0f ms (%llu lists, %llu builds %.0f ms, %llu partial %.0f ms, %llu layouts %.0f ms, record %.0f ms), ui draws %d %.0f ms",
                             script_ms, update_ms, static_cast<unsigned long long>(st.updates - seen.updates),
                             static_cast<unsigned long long>(st.builds - seen.builds), st.build_ms - seen.build_ms,
                             static_cast<unsigned long long>(st.updates_partial - seen.updates_partial), st.partial_ms - seen.partial_ms,
                             static_cast<unsigned long long>(st.layouts - seen.layouts), st.layout_ms - seen.layout_ms,
                             st.record_ms - seen.record_ms, draws.exchange(0), draw_us.exchange(0) / 1000.0);
                    if (st.builds != seen.builds) {
                        WNK_LOGI(kCat, "prof: whole builds for styles %llu, size %llu, :has %llu, siblings %llu, untracked %llu, other %llu",
                                 static_cast<unsigned long long>(st.full_for_styles - seen.full_for_styles),
                                 static_cast<unsigned long long>(st.full_for_size - seen.full_for_size),
                                 static_cast<unsigned long long>(st.full_for_has - seen.full_for_has),
                                 static_cast<unsigned long long>(st.full_for_siblings - seen.full_for_siblings),
                                 static_cast<unsigned long long>(st.full_for_all - seen.full_for_all),
                                 static_cast<unsigned long long>(st.full_for_other - seen.full_for_other));
                        if (st.full_for_size != seen.full_for_size) WNK_LOGI(kCat, "prof: too big: %s", st.last_size.c_str());
                    }
                    seen = st;
                    script_ms = update_ms = 0;
                    prof_at = now;
                }
            }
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

    // Any thread.
    std::shared_ptr<const render::DisplayList> display_list() const { return page_ ? page_->display_list() : nullptr; }
    float scroll_x() const { return page_->scroll_x(); }
    float scroll_y() const { return page_->scroll_y(); }
    void scroll_by(float dx, float dy) { page_->scroll_by(dx, dy); }
    void click(float x, float y) {
        browser_->post([this, x, y] { page_->click(x, y); });
    }
    void back(std::function<void(bool)> done) {
        browser_->post([this, done] {
            const bool went = browser_->back();
            done(went);
        });
    }
    void evaluate(const std::string &js) {
        browser_->post([this, js] { browser_->evaluate(js); });
    }
    const Options &options() const { return opt_; }

 private:
    wnk::app::Context &ctx_;
    KitFonts &fonts_;
    KitDecoder decoder_;
    std::shared_ptr<KitMediaHost> media_;
    Options opt_;
    std::thread thread_;
    std::atomic<bool> quit_{false};
    std::unique_ptr<Browser> browser_;
    std::unique_ptr<render::Page> page_;
};

PageView::~PageView() {
    if (renderer_ == nullptr) return;
    for (auto &[k, t] : textures_) {
        (void)k;
        renderer_->destroy_texture(t.id);
    }
}

wnk::render::TextureId PageView::texture_for(wnk::render::Renderer &r, const std::shared_ptr<const render::Image> &img) {
    auto it = textures_.find(img.get());
    if (it != textures_.end() && !it->second.image.expired()) return it->second.id;
    if (it != textures_.end()) {
        r.destroy_texture(it->second.id);
        textures_.erase(it);
    }
    const auto id = r.create_texture(img->width, img->height, img->rgba.data());
    textures_[img.get()] = Tex{img, id};
    return id;
}

void PageView::draw(wnk::ui::Ui &ui) {
    const auto t0 = std::chrono::steady_clock::now();
    struct Timed {
        Engine &e;
        std::chrono::steady_clock::time_point t0;
        ~Timed() {
            ++e.draws;
            e.draw_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count();
        }
    } timed{engine_, t0};
    wnk::render::Renderer &r = ui.renderer();
    renderer_ = &r;
    auto dl = engine_.display_list();
    const float zoom = kCanvasW / static_cast<float>(engine_.options().viewport_width);
    if (!dl || dl->ops.empty()) {
        r.fill_rect({0, 0, kCanvasW, kCanvasH}, wnk::render::kWhite);
        return;
    }
    if (dump_ && dl->version != dumped_) {  // LWV_DUMP=1: video boxes and what is drawn over them
        dumped_ = dl->version;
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
    const float sx = engine_.scroll_x(), sy = engine_.scroll_y();
    const float vh = kCanvasH / zoom;
    r.fill_rect({0, 0, kCanvasW, kCanvasH}, kit_color(dl->background));
    auto to_screen = [&](const render::Box &b) {
        return wnk::Rect{(b.x - sx) * zoom, (b.y - sy) * zoom, b.w * zoom, b.h * zoom};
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
                if (!fonts_.style(op.font, &id, &px)) break;
                wnk::render::TextStyle st;
                st.font = id;
                st.size = px * zoom;
                st.color = kit_color(op.color);
                r.draw_text(st, {(op.box.x - sx) * zoom, (op.box.y - sy) * zoom}, op.text);
                break;
            }
            case render::Op::Kind::Image:
                if (op.image && op.image->width > 0) r.draw_image(texture_for(r, op.image), to_screen(op.box), kit_color(op.color));
                break;
            case render::Op::Kind::Video: media_.present(op.media, to_screen(op.box), r); break;
        }
        if (op.clipped) r.pop_clip();
    }
    // Textures of images no longer in any display list.
    for (auto it = textures_.begin(); it != textures_.end();) {
        if (it->second.image.expired()) {
            r.destroy_texture(it->second.id);
            it = textures_.erase(it);
        } else {
            ++it;
        }
    }
}

// --- the app ----------------------------------------------------------------------------------------

class Viewer : public wnk::app::Delegate {
 public:
    void on_start(wnk::app::Context &ctx) override {
        const std::string dir = ctx.launch().app_dir;
        if (!fonts_.load(ctx.renderer(), dir + "/fonts/AtkinsonHyperlegible-Regular.ttf", dir + "/fonts/AtkinsonHyperlegible-Bold.ttf")) {
            ctx.quit("no fonts");
            return;
        }
        std::string url = param(ctx.launch().params_json, "url");
        if (url.empty()) url = "https://example.com/";
        media_ = std::make_shared<KitMediaHost>(ctx);
        Options opt;
        opt.media = media_;
        opt.viewport_width = 1280;
        opt.viewport_height = 720;
        // Pages pick their player by browser: a current desktop Chrome plays HLS natively (Chrome 142
        // and later), which is what the kit gives a page with no MediaSource.
        opt.user_agent = param(ctx.launch().params_json, "ua");
        // "prof": "1" does what LWV_PROF=1 does, for a TV, whose launcher passes no environment.
        if (param(ctx.launch().params_json, "prof") == "1") setenv("LWV_PROF", "1", 1);
        if (opt.user_agent.empty())
            opt.user_agent = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/143.0.0.0 Safari/537.36";
        opt.on_console = [](const std::string &level, const std::string &text) {
            WNK_LOGI("console", "%s: %.2000s", level.c_str(), text.c_str());
        };
        engine_ = std::make_unique<Engine>(ctx, fonts_, media_, opt);
        engine_->start(url);
        view_ = &ctx.ui().root().add<PageView>(*engine_, fonts_, *media_);
#if !LWV_SOFT_VIDEO
        ctx.ui().set_clear_color(wnk::render::kTransparent);  // the video plane shows through the page's holes
#endif
    }

    bool on_pointer(wnk::app::Context &ctx, const wnk::input::PointerEvent &e) override {
        if (!engine_) return false;
        const wnk::Point l = ctx.renderer().mapping().to_logical({e.x, e.y});
        const float zoom = kCanvasW / static_cast<float>(engine_->options().viewport_width);
        const float x = l.x / zoom, y = l.y / zoom;
        using T = wnk::input::PointerEvent::Type;
        switch (e.type) {
            case T::Move: pointer_ = {x, y}; pointer_shown_ = true; break;
            case T::Press:
                if (e.button == 1) press_ = {x, y};
                break;
            case T::Release:
                if (e.button == 1 && std::fabs(x - press_.x) < 12 && std::fabs(y - press_.y) < 12) engine_->click(x, y);
                break;
            case T::Wheel: engine_->scroll_by(0, -e.wheel * 120); break;
            case T::Hidden:
            case T::Left: pointer_shown_ = false; break;
            default: break;
        }
        return true;
    }

    bool on_action(wnk::app::Context &ctx, const wnk::input::ActionEvent &e) override {
        if (!engine_ || e.phase == wnk::input::Phase::Release) return false;
        const float page = static_cast<float>(engine_->options().viewport_height);
        using A = wnk::input::Action;
        switch (e.action) {
            case A::Up: engine_->scroll_by(0, -page * 0.15f); return true;
            case A::Down: engine_->scroll_by(0, page * 0.15f); return true;
            case A::Left: engine_->scroll_by(-page * 0.15f, 0); return true;
            case A::Right: engine_->scroll_by(page * 0.15f, 0); return true;
            case A::ChannelUp: engine_->scroll_by(0, -page * 0.9f); return true;
            case A::ChannelDown: engine_->scroll_by(0, page * 0.9f); return true;
            case A::Confirm:
                if (pointer_shown_) engine_->click(pointer_.x, pointer_.y);
                return true;
            case A::PlayPause:
            case A::Play:
            case A::Pause:
                engine_->evaluate(
                    "(function(){var m=document.querySelector('video,audio');if(m){if(m.paused)m.play();else m.pause();}})()");
                return true;
            case A::Back: {
                if (e.phase != wnk::input::Phase::Press) return true;
                wnk::app::Context *c = &ctx;
                engine_->back([c](bool went) {
                    if (!went) c->dispatcher().post([c] { c->quit("back at the first page"); });
                });
                return true;
            }
            default: return false;
        }
    }

    void on_frame(wnk::app::Context &ctx, float) override {
        if (!media_) return;
        media_->tick();
        if (media_->any_playing()) {
            if (!awake_) wake_ = ctx.keep_screen_on("video");
            awake_ = true;
            // Draw again only for a new software picture: with the hardware plane, nothing the UI draws
            // changes while a video plays, and drawing every refresh kept a TV core busy.
            if (media_->new_picture()) ctx.dispatcher().post([] {});
        } else if (awake_) {
            wake_.release();
            awake_ = false;
        }
    }

    void on_stop(wnk::app::Context &) override {
        if (engine_) engine_->stop();
        if (media_) media_->stop_all();
    }

 private:
    KitFonts fonts_;
    std::shared_ptr<KitMediaHost> media_;
    std::unique_ptr<Engine> engine_;
    PageView *view_ = nullptr;
    wnk::Point pointer_{}, press_{};
    bool pointer_shown_ = false;
    wnk::app::WakeLock wake_;
    bool awake_ = false;
};

}  // namespace lwv::viewer

int main(int argc, char **argv) {
    wnk::app::AppConfig config;
    config.fallback_app_id = "org.lwv.view";
    config.title = "Lightwebview";
    config.http = true;  // the media sources' transport
    config.images = false;
    config.double_back_exit = false;
    return wnk::app::run(argc, argv, config, [] { return std::make_unique<lwv::viewer::Viewer>(); });
}
