// SPDX-License-Identifier: GPL-3.0-or-later
// lwv::WebView (webview.hpp).
//
//   engine thread: lwv::Browser (scripts, DOM, network) and lwv::render::Page (layout → display list)
//   UI thread:     the view draws the latest display list and the media pictures; input goes to the
//                  engine thread as posted tasks, results and page events come back through the kit's
//                  main dispatcher
#include "lwv/webview.hpp"

#include <malloc.h>

#include <algorithm>
#include <atomic>
#include <deque>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include <SDL.h>
#include <sys/stat.h>

#include "blend.hpp"
#include "lightwebview_render.hpp"
#include "media_host.hpp"
#include "wnk/app/app.hpp"
#include "wnk/image/image.hpp"
#include "wnk/log.hpp"
#include "wnk/platform/process.hpp"
#include "wnk/render/font.hpp"
#include "wnk/storage/kv.hpp"
#include "wnk/ui/ui.hpp"

namespace lwv {

namespace {

constexpr const char *kCat = "view";
// LG's keyboard covers the lower half of the screen. LWV_KEYBOARD=1: as if there was one (tests).
const bool kScreenKeyboard = wnk::platform::kIsWebOS || std::getenv("LWV_KEYBOARD") != nullptr;

// --- fonts ------------------------------------------------------------------------------------------

// CSS sizes are em sizes; the kit's fonts are sized by pixel height (ascent - descent, stb_truetype's
// ScaleForPixelHeight). The ratio comes from the font's head and hhea tables. read(at, n): bytes of the file.
struct EmSize {
    float ratio = 1.2f;
    float up = 0.77f;  // of an em, what is above the baseline (its typographic ascent and descent, in OS/2)
};
template <class Read>
EmSize em_ratio(Read read) {
    auto u16 = [](const std::vector<uint8_t> &d, size_t o) { return static_cast<unsigned>((d[o] << 8) | d[o + 1]); };
    const unsigned tables = std::min(u16(read(0, 12), 4), 64u);
    unsigned upem = 0;
    int asc = 0, desc = 0;
    EmSize out;
    const auto dir = read(12, tables * 16);
    for (unsigned i = 0; i < tables; ++i) {
        const std::string tag(reinterpret_cast<const char *>(&dir[i * 16]), 4);
        const size_t off = (static_cast<size_t>(u16(dir, i * 16 + 8)) << 16) | u16(dir, i * 16 + 10);
        if (tag == "head") upem = u16(read(off, 20), 18);
        if (tag == "hhea") {
            const auto h = read(off, 8);
            asc = static_cast<int16_t>(u16(h, 4));
            desc = static_cast<int16_t>(u16(h, 6));
        }
        if (tag == "OS/2") {
            const auto h = read(off, 72);
            const int up = static_cast<int16_t>(u16(h, 68)), down = static_cast<int16_t>(u16(h, 70));
            if (up > 0 && down <= 0) out.up = static_cast<float>(up) / static_cast<float>(up - down);
        }
    }
    if (upem > 0 && asc - desc > 0) out.ratio = static_cast<float>(asc - desc) / upem;
    return out;
}
EmSize file_em_ratio(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return em_ratio([&](size_t at, size_t n) {
        std::vector<uint8_t> d(n);
        in.seekg(static_cast<std::streamoff>(at));
        in.read(reinterpret_cast<char *>(d.data()), static_cast<std::streamsize>(n));
        if (!in) d.assign(n, 0);
        return d;
    });
}

class KitFonts : public render::Fonts {
 public:
    // The bundled families: sans-serif, serif and monospace, each regular, bold, italic and bold italic.
    // regular and bold: the app's own for sans-serif, or empty. Those missing are drawn with what there is.
    bool load(wnk::render::Renderer &r, const std::string &dir, const std::string &regular, const std::string &bold) {
        static const char *const kFiles[kFaces] = {
            "LiberationSans-Regular",  "LiberationSans-Bold",  "LiberationSans-Italic",  "LiberationSans-BoldItalic",
            "LiberationSerif-Regular", "LiberationSerif-Bold", "LiberationSerif-Italic", "LiberationSerif-BoldItalic",
            "LiberationMono-Regular",  "LiberationMono-Bold",  "LiberationMono-Italic",  "LiberationMono-BoldItalic"};
        for (int i = 0; i < kFaces; ++i) {
            const bool own = i < 4 && !regular.empty();
            const std::string &app = (i & 1) != 0 && !bold.empty() ? bold : regular;
            const std::string path = own ? app : dir + "/" + kFiles[i] + ".ttf";
            std::string err;
            faces_[i].face = wnk::render::FontFace::from_file(path, &err);
            if (faces_[i].face) faces_[i].id = r.load_font_file(path, &err);
            faces_[i].em = file_em_ratio(path);
            if (faces_[i].face && faces_[i].id != wnk::render::kNoFont) continue;
            WNK_LOGE(kCat, "font %s: %s", path.c_str(), err.c_str());
            if (i == 0) return false;
            faces_[i].face.reset();
        }
        return true;
    }

    // Engine thread.
    int open(const std::string &families, float size, int weight, bool italic, render::FontInfo *info) override {
        int family = kSerif;  // what browsers use when nothing in the list is there
        for (const std::string &n : render::family_names(families)) {
            const int known = family_of(n);
            if (known < 0) continue;
            family = known;
            break;
        }
        int face = family + (weight >= 600 ? 1 : 0) + (italic ? 2 : 0);
        for (int other : {face, family, face % 4, 0}) {
            face = other;
            if (faces_[face].face) break;
        }
        return opened(face, size, info);
    }
    bool has(const std::string &family) override { return family_of(family) >= 0; }
    int add(std::shared_ptr<const std::vector<uint8_t>> ttf) override {
        Face f;
        std::string err;
        f.face = wnk::render::FontFace::from_bytes(*ttf, &err);
        if (!f.face) return 0;
        f.em = em_ratio([&](size_t at, size_t n) {
            std::vector<uint8_t> d(n);
            for (size_t i = 0; i < n && at + i < ttf->size(); ++i) d[i] = (*ttf)[at + i];
            return d;
        });
        f.bytes = std::move(ttf);
        std::lock_guard<std::mutex> lock(mutex_);
        faces_.push_back(std::move(f));
        return static_cast<int>(faces_.size() - 1);
    }
    int open_added(int face, float size, render::FontInfo *info) override {
        return face >= kFaces && face < static_cast<int>(faces_.size()) ? opened(face, size, info) : 0;
    }
    bool covers(int font, char32_t c) override {
        std::lock_guard<std::mutex> lock(mutex_);
        return font > 0 && font <= static_cast<int>(handles_.size()) && faces_[handles_[font - 1].face].face->covers(c);
    }

 private:
    // sans-serif, serif or monospace for the names that stand for them; -1 for others.
    static int family_of(const std::string &n) {
        if (n == "sans-serif" || n == "arial" || n == "helvetica" || n == "liberation sans" || n == "system-ui" || n == "ui-sans-serif" ||
            n == "-apple-system" || n == "blinkmacsystemfont" || n == "ui-rounded" || n == "cursive" || n == "fantasy")
            return kSans;
        if (n == "monospace" || n == "courier" || n == "courier new" || n == "liberation mono" || n == "ui-monospace") return kMono;
        return n == "serif" || n == "times" || n == "times new roman" || n == "liberation serif" || n == "ui-serif" ? kSerif : -1;
    }
    int opened(int face, float size, render::FontInfo *info) {
        const float px = size * faces_[face].em.ratio;
        const auto m = faces_[face].face->metrics(px);
        if (info != nullptr) {  // whole pixels, as browsers have them: lines come out the same height
            info->ascent = std::round(m.ascent);
            info->descent = std::round(m.descent);
            info->height = info->ascent + info->descent + std::round(m.line_gap);
            const auto x = faces_[face].face->rasterize(faces_[face].face->glyph_index('x'), 100 * faces_[face].em.ratio);
            info->em_ascent = size * faces_[face].em.up;
            info->x_height = size * static_cast<float>(-x.y_offset) / 100;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        handles_.push_back({face, px, size});
        return static_cast<int>(handles_.size());
    }

 public:
    float width(int font, std::string_view utf8) override {
        Handle h;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (font <= 0 || font > static_cast<int>(handles_.size())) return 0;
            h = handles_[font - 1];
        }
        return walk(*faces_[h.face].face, h, utf8, [](std::string_view, float) {});
    }

    // Engine thread. A character's picture is kept: canvases are drawn again and again.
    void letters(int font, std::string_view utf8, float scale, const Letter &fn) override {
        Handle h;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (font <= 0 || font > static_cast<int>(handles_.size())) return;
            h = handles_[font - 1];
        }
        const wnk::render::FontFace &face = *faces_[h.face].face;
        const float px = h.px * scale;
        walk(face, h, utf8, [&](std::string_view one, float pen) {
            const auto cps = wnk::render::decode_utf8(one);
            const int g = face.glyph_index(cps.empty() ? 0xFFFD : cps[0]);
            Cut &c = cuts_[{h.face, g, static_cast<int>(std::lround(px * 16))}];
            if (!c.alpha) {
                auto b = face.rasterize(g, px);
                c = {b.width, b.height, b.x_offset, b.y_offset, std::make_shared<const std::vector<uint8_t>>(std::move(b.alpha))};
            }
            fn(pen, c.w, c.h, c.left, c.top, c.alpha);
        });
        if (cuts_.size() > 2000) cuts_.clear();
    }

    // UI thread: each character of a text and how far along it goes, as width() has it. The kit draws at whole
    // pixel sizes, a little wider or narrower: a text drawn at once would not fit where it was laid out.
    template <class Fn>
    void place(int font, std::string_view utf8, Fn fn) {
        const wnk::render::FontFace *face = nullptr;
        Handle h;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (font <= 0 || font > static_cast<int>(handles_.size())) return;
            h = handles_[font - 1];
            face = faces_[h.face].face.get();
        }
        walk(*face, h, utf8, fn);
    }

    // UI thread: the kit font and the size to draw a handle at (in CSS pixels).
    bool style(wnk::render::Renderer &r, int font, wnk::render::FontId *id, float *px) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (font <= 0 || font > static_cast<int>(handles_.size())) return false;
        Face &face = faces_[handles_[font - 1].face];
        if (face.bytes) {  // the renderer loads fonts on this thread only
            face.id = r.load_font(*face.bytes, nullptr);
            face.bytes.reset();
        }
        *id = face.id;
        *px = handles_[font - 1].px;
        return true;
    }

 private:
    static constexpr int kSans = 0, kSerif = 4, kMono = 8, kFaces = 12;
    struct Face {
        std::unique_ptr<wnk::render::FontFace> face;
        wnk::render::FontId id = wnk::render::kNoFont;
        EmSize em;
        std::shared_ptr<const std::vector<uint8_t>> bytes;  // a page's, until the renderer has it
    };
    struct Handle {
        int face = 0;
        float px = 16, size = 16;
    };
    // fn(character, its place) for each; the width of them all.
    template <class Fn>
    static float walk(const wnk::render::FontFace &face, const Handle &h, std::string_view utf8, Fn fn) {
        float pen = 0;
        int prev = 0;
        for (size_t at = 0; at < utf8.size();) {
            size_t to = at + 1;
            while (to < utf8.size() && (static_cast<unsigned char>(utf8[to]) & 0xC0) == 0x80) ++to;
            const std::string_view one = utf8.substr(at, to - at);
            at = to;
            const auto cps = wnk::render::decode_utf8(one);
            const char32_t c = cps.empty() ? 0xFFFD : cps[0];
            const int g = face.glyph_index(c);
            if (prev != 0) pen += face.kerning(prev, g, h.px);
            fn(one, pen);
            // What none of ours has comes from the system's fonts (the kit's fallback): East Asian characters and
            // emoji are an em wide there, whatever our font's empty box is.
            const bool wide = (c >= 0x2E80 && c < 0xD7A4) || (c >= 0xF900 && c < 0xFB00) || (c >= 0xFF01 && c < 0xFF61) || (c >= 0x1F300 && c < 0x1FB00) || c >= 0x20000;
            pen += g == 0 && wide ? h.size : face.advance(g, h.px);
            prev = g;
        }
        return pen;
    }
    struct Cut {
        int w = 0, h = 0, left = 0, top = 0;
        std::shared_ptr<const std::vector<uint8_t>> alpha;
    };
    std::map<std::tuple<int, int, int>, Cut> cuts_;  // (face, glyph, size in sixteenths); engine thread
    std::deque<Face> faces_{kFaces};  // the bundled ones, then the pages'
    std::mutex mutex_;
    std::vector<Handle> handles_;
};

class KitDecoder : public render::ImageDecoder {
 public:
    std::shared_ptr<const render::Image> decode(const std::string &bytes, int max_width, int max_height) override {
        wnk::image::DecodeLimits limits;
        limits.animate = false;
        auto r = wnk::image::decode_image(bytes, max_width, max_height, limits);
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
        // What the user or the app asks for shows at once, however long the last update took.
        browser_->post([this, fn = std::move(fn)] {
            fn();
            hurry_ = true;
        });
    }

    Browser &browser() { return *browser_; }  // engine thread
    render::Page *page() { return page_.get(); }
    std::shared_ptr<const render::DisplayList> display_list() const { return page_ ? page_->display_list() : nullptr; }
    const Options &options() const { return opt_; }  // UI thread
    void set_viewport(int width, int height) {        // UI thread
        opt_.viewport_width = width;
        opt_.viewport_height = height;
        post([this, width, height] { page_->set_viewport(width, height); });
    }
    // Engine thread, after the page drew again: the title it now has (called only when it changes).
    std::function<void(const std::string &)> on_title;

 private:
    void loop() {
        auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        auto drawn = last;
        std::chrono::milliseconds gap(15);
        const bool prof = std::getenv("LWV_PROF") != nullptr;  // LWV_PROF=1: where the engine's time goes
        auto prof_at = std::chrono::steady_clock::now();
        double script_ms = 0, update_ms = 0;
        render::Page::Stats seen;
        // LWV_START=script: runs in each document before its own scripts (debugging).
        if (const char *e = std::getenv("LWV_START")) browser_->set_user_scripts(e, "");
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
        auto flushed = std::chrono::steady_clock::now();
        while (!quit_) {
            // Cookies and localStorage that changed reach the disk every few seconds (the system may
            // end a TV app without warning).
            if (std::chrono::steady_clock::now() - flushed >= std::chrono::seconds(5)) {
                flushed = std::chrono::steady_clock::now();
                browser_->flush();
            }
            if (std::chrono::steady_clock::now() >= eval_at) {
                eval_at = std::chrono::steady_clock::time_point::max();
                WNK_LOGI(kCat, "eval: %.4000s", browser_->evaluate(eval_script).c_str());
            }
            const auto t0 = std::chrono::steady_clock::now();
            browser_->run_for(8);
            const auto now = std::chrono::steady_clock::now();
            script_ms += std::chrono::duration<double, std::milli>(now - t0).count();
            if (now - drawn >= std::chrono::milliseconds(15)) {  // canvases: no layout, so as often as the screen
                drawn = now;
                if (page_->update_canvases()) ctx_.dispatcher().post([] {});
            }
            if (now - last >= gap || hurry_.exchange(false) || page_->nears_edge()) {
                last = now;
                if (page_->update()) {
                    ctx_.dispatcher().post([] {});  // wakes the UI to draw it
                    std::string t = browser_->title();
                    if (t != title_) {
                        title_ = std::move(t);
                        if (on_title) on_title(title_);
                    }
                }
                if (page_->update_focus_list()) ctx_.dispatcher().post([] {});  // the focus ring may move
                const auto spent = std::chrono::steady_clock::now() - now;
                update_ms += std::chrono::duration<double, std::milli>(spent).count();
                // Pages that change their DOM all the time (players' time displays, animations) would
                // otherwise have the engine rebuild nonstop: wait three times what the last update
                // took, so updating uses at most about a quarter of a core.
                gap = std::clamp(std::chrono::duration_cast<std::chrono::milliseconds>(spent * 3), std::chrono::milliseconds(15),
                                 std::chrono::milliseconds(1000));
                browser_->set_frame_ms(static_cast<double>(gap.count()));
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
            if (st.full_for_size != seen.full_for_size || st.full_for_other != seen.full_for_other)
                WNK_LOGI(kCat, "prof: last: %s", st.last_size.c_str());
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
    std::atomic<bool> hurry_{false};  // update without the usual gap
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
    Blender blender;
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

    // A <canvas>: one texture, given its new pixels as it is drawn on.
    struct LiveTex {
        std::weak_ptr<const render::LiveImage> image;
        wnk::render::TextureId id = wnk::render::kNoTexture;
        uint64_t version = 0;
        int width = 0, height = 0;
    };
    std::unordered_map<const render::LiveImage *, LiveTex> live_textures;
    wnk::render::TextureId texture_for(wnk::render::Renderer &r, const std::shared_ptr<const render::LiveImage> &live) {
        LiveTex &t = live_textures[live.get()];
        uint64_t version = 0;
        const auto img = live->get(&version);
        if (t.image.expired()) t.version = 0;
        t.image = live;
        if (!img) return wnk::render::kNoTexture;
        if (t.id != wnk::render::kNoTexture && t.version == version) return t.id;
        if (t.id == wnk::render::kNoTexture || t.width != img->width || t.height != img->height || !r.update_texture(t.id, img->width, img->height, img->rgba.data())) {
            if (t.id != wnk::render::kNoTexture) r.destroy_texture(t.id);
            t.id = r.create_texture(img->width, img->height, img->rgba.data());
        }
        t.version = version;
        t.width = img->width;
        t.height = img->height;
        return t.id;
    }

    // CSS pixels of the page per logical unit of the canvas.
    // Remote focus within the page: the focused FocusList item (0: none). The page may move it too (a
    // click, focus()): then the list's focused element wins.
    uintptr_t focus_id = 0;
    uint64_t page_moves = 0;
    bool editing = false;  // the kit's text input is ours
    bool choosing = false;  // the remote is in a field's list of suggestions, which the page draws
    bool ok_held = false;  // OK pressed and not yet released
    // The pointer, as the page was last told: where (page pixels), and whether its button is down.
    float pointer_x = -1, pointer_y = -1;
    bool pointer_pressed = false;
    std::shared_ptr<std::atomic<bool>> move_waiting = std::make_shared<std::atomic<bool>>(false);
    void follow_pointer(wnk::ui::Ui &ui, const wnk::Rect &frame, bool over);
    void sync_focus(const render::FocusList &dl) {
        if (dl.page_moves != page_moves) {
            page_moves = dl.page_moves;
            focus_id = dl.focused;
        }
    }
    const render::FocusList::Item *focused_in(const render::FocusList &dl) const {
        for (const auto &f : dl.items) {
            if (f.id == focus_id && focus_id != 0) return &f;
        }
        return nullptr;
    }

    float zoom(const wnk::Rect &frame) const {
        const int vw = engine && engine->started() ? engine->options().viewport_width : 1280;
        return vw > 0 && frame.w > 0 ? frame.w / static_cast<float>(vw) : 1.0f;
    }
};

// Pictures come and go: their memory is to go back to the system, not to stay with the allocator (which by itself
// raises this limit each time a large block is freed).
static void return_large_blocks() {
#ifdef __GLIBC__
    static std::once_flag once;
    std::call_once(once, [] { mallopt(M_MMAP_THRESHOLD, 1 << 20); });
#endif
}

WebView::WebView(wnk::app::Context &ctx, WebViewConfig config) : config_(std::move(config)), impl_(std::make_unique<Impl>(ctx)) {
    set_width(wnk::ui::Dim::fill());
    set_height(wnk::ui::Dim::fill());
    set_focusable(true);
    set_focus_ring(false);
    const std::string dir = ctx.launch().app_dir;
    impl_->fonts_ok = impl_->fonts.load(ctx.renderer(), dir + "/fonts", config_.regular_font, config_.bold_font);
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
        for (auto &[k, t] : impl_->live_textures) {
            (void)k;
            if (t.id != wnk::render::kNoTexture) impl_->renderer->destroy_texture(t.id);
        }
    }
    if (impl_->renderer != nullptr) impl_->blender.clear();
    impl_->textures.clear();
    impl_->live_textures.clear();
}

void WebView::load(const std::string &url) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    impl_->engine->post([e, url] {
        WNK_LOGI(kCat, "open %s", url.c_str());
        e->browser().open(url);
    });
}

void WebView::set_cookie(const std::string &url, const std::string &set_cookie, std::function<void()> done) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    e->post([e, impl, url, set_cookie, done] {
        e->browser().set_cookie(url, set_cookie);
        if (done) impl->to_ui(done);
    });
}

void WebView::get_cookies(const std::string &url, std::function<void(const std::string &)> done) {
    if (impl_->stopped || !done) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    e->post([e, impl, url, done] {
        std::string c = e->browser().cookies(url);
        impl->to_ui([done, c] { done(c); });
    });
}

void WebView::clear_cookies(std::function<void()> done) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    e->post([e, impl, done] {
        e->browser().clear_cookies();
        e->browser().flush();
        if (done) impl->to_ui(done);
    });
}

void WebView::clear_storage(std::function<void()> done) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    e->post([e, impl, done] {
        e->browser().clear_storage();
        if (done) impl->to_ui(done);
    });
}

void WebView::clear_cache(std::function<void()> done) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    e->post([e, impl, done] {
        e->browser().clear_cache();
        if (done) impl->to_ui(done);
    });
}

void WebView::set_accept_cookies(bool accept) {
    config_.accept_cookies = accept;
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    e->post([e, accept] { e->browser().set_accept_cookies(accept); });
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

void WebView::go_forward(std::function<void(bool)> done) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    impl_->engine->post([e, impl, done = std::move(done)] {
        const bool went = e->browser().forward();
        if (done) impl->to_ui([done, went] { done(went); });
    });
}

void WebView::go_to(const std::string &url) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    impl_->engine->post([e, url] { e->browser().go_to(url); });
}

void WebView::get_history(std::function<void(const PageHistory &)> done) {
    if (impl_->stopped || !done) return;
    Engine *e = impl_->engine.get();
    Impl *impl = impl_.get();
    impl_->engine->post([e, impl, done = std::move(done)] { impl->to_ui([done, h = e->browser().history()] { done(h); }); });
}

void WebView::open_history(const PageHistory &history) {
    if (impl_->stopped) return;
    Engine *e = impl_->engine.get();
    impl_->engine->post([e, history] { e->browser().open_history(history); });
}

void WebView::set_page_keys(bool on) { page_keys_ = on; }

void WebView::set_viewport_width(int width) {
    width = std::max(1, width);
    if (config_.viewport_width == width) return;
    config_.viewport_width = width;
    if (impl_->stopped || !impl_->engine->started()) return;
    const wnk::Rect f = frame();
    impl_->engine->set_viewport(width, std::max(1, static_cast<int>(std::lround(f.h * static_cast<float>(width) / f.w))));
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
    opt.user_agent_for = config_.user_agent_for;
    opt.load_images = config_.load_images;
    opt.block_regex = config_.block_regex;
    opt.on_request = config_.on_request;
    opt.on_navigation = config_.on_navigation;
    opt.accept_cookies = config_.accept_cookies;
    opt.dom_storage = config_.dom_storage;
    if (config_.data_dir == "-") {
        opt.data_dir.clear();
    } else if (!config_.data_dir.empty()) {
        opt.data_dir = config_.data_dir;
    } else {
        // The package's writable directory (tools/mkipk.py makes it), if this is a package.
        const std::string app = wnk::storage::installed_app_dir();
        struct stat st {};
        if (!app.empty() && stat((app + "/.wnk-state").c_str(), &st) == 0 && S_ISDIR(st.st_mode)) opt.data_dir = app + "/.wnk-state/lwv";
    }
    if (!opt.data_dir.empty() && config_.cache_bytes > 0) {
        opt.cache_dir = opt.data_dir + "/cache";
        opt.cache_bytes = config_.cache_bytes;
    }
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

// A focusable's box in the document as it is scrolled now (a fixed one's is in the viewport).
static render::Box in_document(const render::FocusList::Item &i, const render::Box &screen, const std::vector<render::Shift> &shifts) {
    render::Box b = i.box;
    const render::Shift s = i.fixed ? render::Shift{screen.x, screen.y} : i.stick >= 0 ? shifts[i.stick] : render::Shift{};
    b.x += s.x;
    b.y += s.y;
    return b;
}

// The same for what shows of an element that scrolls.
static render::Box in_document(const render::FocusList::Scroller &i, const render::Box &screen, const std::vector<render::Shift> &shifts) {
    render::FocusList::Item at;
    at.box = i.box;
    at.fixed = i.fixed;
    at.stick = i.stick;
    return in_document(at, screen, shifts);
}
// What of `b` is inside `in`; false when nothing is.
static bool cut(render::Box &b, const render::Box &in) {
    const float x0 = std::max(b.x, in.x), y0 = std::max(b.y, in.y);
    const float x1 = std::min(b.x + b.w, in.x + in.w), y1 = std::min(b.y + b.h, in.y + in.h);
    b = {x0, y0, x1 - x0, y1 - y0};
    return b.w > 0 && b.h > 0;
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
    const std::vector<render::Shift> shifts = render::sticky_shifts(dl->sticks, {sx, sy, frame.w / zoom, vh});
    for (const render::Op &op : dl->ops) {
        // where the screen's corner is for it
        const render::Shift s = op.stick >= 0 ? shifts[op.stick] : render::Shift{};
        const float ox = op.fixed ? 0 : sx - s.x, oy = op.fixed ? 0 : sy - s.y;
        auto to_screen = [&](const render::Box &b) {
            return wnk::Rect{frame.x + (b.x - ox) * zoom, frame.y + (b.y - oy) * zoom, b.w * zoom, b.h * zoom};
        };
        // Skip what is off screen (text boxes hold the baseline in y).
        const float top = op.kind == render::Op::Kind::Text ? op.box.y - op.box.h : op.box.y;
        if (top > oy + vh || top + op.box.h * 2 < oy) continue;
        if (op.clipped) {
            if (op.clip.y > oy + vh || op.clip.y + op.clip.h < oy) continue;
            r.push_clip(to_screen(op.clip));
        }
        if (op.blend != render::Blend::Normal && (op.kind == render::Op::Kind::Fill || op.kind == render::Op::Kind::Image)) {
            uint64_t version = 0;
            const auto image = op.live ? op.live->get(&version) : op.image;
            if (op.kind == render::Op::Kind::Fill || (image && image->width > 0)) impl_->blender.draw(r, op, image, to_screen(op.box));
            if (op.clipped) r.pop_clip();
            continue;
        }
        switch (op.kind) {
            case render::Op::Kind::Fill: r.fill_rect(to_screen(op.box), kit_color(op.color), op.radius * zoom); break;
            case render::Op::Kind::Border:
                r.stroke_rect(to_screen(op.box), kit_color(op.color), std::max(1.0f, op.width * zoom), op.radius * zoom);
                break;
            case render::Op::Kind::Text: {
                wnk::render::FontId id;
                float px;
                if (!impl_->fonts.style(r, op.font, &id, &px)) break;
                wnk::render::TextStyle st;
                st.font = id;
                st.size = px * zoom * op.scale;
                st.color = kit_color(op.color);
                const float x = frame.x + (op.box.x - ox) * zoom, y = frame.y + (op.box.y - oy) * zoom;
                int nth = 0;
                impl_->fonts.place(op.font, op.text, [&](std::string_view c, float at) {
                    at += op.spacing * static_cast<float>(nth++);
                    if (c != " ") r.draw_text(st, {x + at * zoom * op.scale, y}, c);
                });
                break;
            }
            case render::Op::Kind::Image:
                if (op.live) {
                    if (const auto id = impl_->texture_for(r, op.live); id != wnk::render::kNoTexture) r.draw_image(id, to_screen(op.box), kit_color(op.color));
                    break;
                }
                if (op.image && op.image->width > 0) r.draw_image(impl_->texture_for(r, op.image), to_screen(op.box), kit_color(op.color), wnk::Rect{op.uv.x, op.uv.y, op.uv.w, op.uv.h});
                break;
            case render::Op::Kind::Backdrop: impl_->blender.backdrop(r, op, to_screen(op.box), op.radius * zoom, zoom * r.mapping().scale); break;
            case render::Op::Kind::Video: impl_->media->present(op.media, to_screen(op.box), r); break;
        }
        if (op.clipped) r.pop_clip();
    }
    // The remote's focus ring, while this view has the kit's focus and the remote (not a pointer) is used.
    if (ui.focused() == this && !ui.pointer_active() && !page->list_open() && !page_keys_) {
        auto fl = page->focus_list();
        impl_->sync_focus(*fl);
        if (const auto *f = impl_->focused_in(*fl)) {
            const render::Box screen{sx, sy, frame.w / zoom, vh};
            const auto now = render::sticky_shifts(fl->sticks, screen);
            render::Box at = in_document(*f, screen, now);
            bool shows = true;  // of it, past the edges of what scrolls it
            for (int i = f->scroller; i >= 0 && shows; i = fl->scrollers[i].parent) shows = cut(at, in_document(fl->scrollers[i], screen, now));
            // How far what it is in is scrolled: a thin bar along that one's edge.
            for (int i = f->scroller; i >= 0; i = fl->scrollers[i].parent) {
                const auto &sc = fl->scrollers[i];
                const render::Box in = in_document(sc, screen, now);
                const wnk::render::Color ink{0.5f, 0.5f, 0.5f, 0.7f};
                auto bar = [&](float x, float y, float w, float h) {
                    r.fill_rect({frame.x + (x - sx) * zoom, frame.y + (y - sy) * zoom, w * zoom, h * zoom}, ink, 2 * zoom);
                };
                if (sc.max_top > 0) {
                    const float len = std::max(20.0f, in.h * in.h / (in.h + sc.max_top));
                    bar(in.x + in.w - 6, in.y + (in.h - len) * sc.top / sc.max_top, 4, len);
                }
                if (sc.max_left > sc.min_left) {
                    const float range = sc.max_left - sc.min_left, len = std::max(20.0f, in.w * in.w / (in.w + range));
                    bar(in.x + (in.w - len) * (sc.left - sc.min_left) / range, in.y + in.h - 6, len, 4);
                }
            }
            const wnk::Rect b{frame.x + (at.x - sx) * zoom, frame.y + (at.y - sy) * zoom, at.w * zoom, at.h * zoom};
            const float pad = 3;
            if (shows) r.stroke_rect(wnk::Rect{b.x - pad, b.y - pad, b.w + 2 * pad, b.h + 2 * pad}, ui.theme().accent, 3, 4);
        }
    }
    // Textures of images no longer in any display list.
    impl_->blender.sweep();
    for (auto it = impl_->textures.begin(); it != impl_->textures.end();) {
        if (it->second.image.expired()) {
            r.destroy_texture(it->second.id);
            it = impl_->textures.erase(it);
        } else {
            ++it;
        }
    }
    std::erase_if(impl_->live_textures, [&r](const auto &entry) {
        const auto &t = entry.second;
        if (!t.image.expired()) return false;
        if (t.id != wnk::render::kNoTexture) r.destroy_texture(t.id);
        return true;
    });
}

// Moves as they are, one at a time; and the button going down when it does: the kit tells of a click once
// it is over (on_action), and pages follow a pointer that drags.
void WebView::Impl::follow_pointer(wnk::ui::Ui &ui, const wnk::Rect &frame, bool over) {
    render::Page *page = engine->page();
    if (page == nullptr || !ui.pointer_active()) return;
    const wnk::Point p = ui.pointer_position();
    const float z = zoom(frame), x = (p.x - frame.x) / z, y = (p.y - frame.y) / z;
    const bool inside = over && p.x >= frame.x && p.y >= frame.y && p.x < frame.x + frame.w && p.y < frame.y + frame.h;
    const bool button = (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK) != 0;
    if (pointer_pressed && !button) {  // released where the kit sees no click: elsewhere
        pointer_pressed = false;
        engine->post([page, x, y] { page->pointer_up(x, y); });
    }
    if ((x != pointer_x || y != pointer_y) && (inside || pointer_pressed) && !move_waiting->exchange(true)) {
        pointer_x = x;
        pointer_y = y;
        engine->post([page, x, y, waiting = move_waiting] {
            waiting->store(false);
            page->pointer_move(x, y);
        });
    }
    if (button && !pointer_pressed && inside) {
        pointer_pressed = true;
        engine->post([page, x, y] { page->pointer_down(x, y); });
    }
}

void WebView::update(wnk::ui::Ui &ui, float dt) {
    View::update(ui, dt);
    if (impl_->stopped) return;
    impl_->follow_pointer(ui, screen_rect(), ui.focused() == this);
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
    if (e.action == A::Confirm) {
        // After LG's keyboard closes, the first OK comes as a repeat (the keyboard kept the release of
        // the OK that typed): a repeat with no press before it is a press.
        const bool held = impl_->ok_held;
        impl_->ok_held = e.phase != P::Release;
        if (e.phase == P::Repeat && !held) {
            wnk::input::ActionEvent press = e;
            press.phase = P::Press;
            return on_action(ui, press);
        }
    }
    if (page->list_open() && (e.action != A::Confirm || !ui.pointer_active())) {  // a <select>'s list has the remote
        int rows = 0;
        switch (e.action) {
            case A::Up: rows = -1; break;
            case A::Down: rows = 1; break;
            case A::ChannelUp: rows = -8; break;
            case A::ChannelDown: rows = 8; break;
            case A::Confirm:
                if (e.phase == P::Press) impl_->engine->post([page] { page->list_choose(); });
                return true;
            case A::Back:
                if (e.phase == P::Press) impl_->engine->post([page] { page->list_close(); });
                return true;
            case A::Left:
            case A::Right: return true;
            default: break;
        }
        if (rows != 0) {
            if (e.phase != P::Release) impl_->engine->post([page, rows] { page->list_move(rows); });
            return true;
        }
    }
    if (page_keys_ && !impl_->editing) {
        const char *key = nullptr;
        switch (e.action) {
            case A::Up: key = "ArrowUp"; break;
            case A::Down: key = "ArrowDown"; break;
            case A::Left: key = "ArrowLeft"; break;
            case A::Right: key = "ArrowRight"; break;
            case A::Confirm: key = ui.pointer_active() ? nullptr : "Enter"; break;
            case A::Back: key = "GoBack"; break;
            default: break;
        }
        if (key != nullptr) {
            using Press = render::Page::Press;
            const Press press = e.phase == P::Release ? Press::Up : e.phase == P::Repeat ? Press::Held : Press::Down;
            impl_->engine->post([page, k = std::string(key), press] { page->press_key(k, press); });
            return true;
        }
    }
    const float step = static_cast<float>(impl_->engine->options().viewport_height);
    // Scrolls; false when the page is already at that edge (the kit then moves focus on).
    auto scroll = [&](float dx, float dy) {
        if (e.phase == P::Release) return true;
        const float x = page->scroll_x(), y = page->scroll_y();
        page->scroll_by(dx, dy);
        return page->scroll_x() != x || page->scroll_y() != y;
    };
    // A search field with its suggestions open: the arrows go through them, OK takes one, Back closes them.
    const bool suggests = page->focus_list()->suggests;
    if (!suggests) impl_->choosing = false;
    if (suggests && (e.action == A::Up || e.action == A::Down || e.action == A::Back || (e.action == A::Confirm && impl_->choosing && !ui.pointer_active()))) {
        if (e.phase == P::Release || (e.phase == P::Repeat && e.action != A::Up && e.action != A::Down)) return true;
        Impl *impl = impl_.get();
        WebView *self = this;
        const A action = e.action;
        if (action == A::Confirm) {
            impl_->choosing = false;
            impl_->engine->post([page] { page->edit_key("Enter"); });
            end_editing(ui);
            return true;
        }
        impl_->engine->post([impl, self, page, action, step = static_cast<float>(impl_->engine->options().viewport_height) * 0.15f] {
            const bool took = page->suggestion_key(action == A::Up ? "ArrowUp" : action == A::Down ? "ArrowDown" : "Escape");
            impl->to_ui([impl, self, page, action, took, step] {
                if (action == A::Back) {
                    impl->choosing = false;
                    if (!took) self->go_back();
                    return;
                }
                impl->choosing = took;
                if (took) return;
                self->end_editing(impl->ctx.ui());
                const int dy = action == A::Up ? -1 : 1;
                if (!self->move_focus(0, dy, step)) page->scroll_by(0, static_cast<float>(dy) * step);
            });
        });
        return true;
    }
    if (impl_->editing && e.phase == P::Press && e.action != A::Confirm) {
        ui.end_text_input(this);  // the remote moved on: the keyboard closes
        impl_->editing = false;
    }
    switch (e.action) {
        case A::Up: return e.phase == P::Release || move_focus(0, -1, step * 0.15f) || scroll(0, -step * 0.15f);
        case A::Down: return e.phase == P::Release || move_focus(0, 1, step * 0.15f) || scroll(0, step * 0.15f);
        case A::Left: return e.phase == P::Release || move_focus(-1, 0, step * 0.15f) || scroll(-step * 0.15f, 0);
        case A::Right: return e.phase == P::Release || move_focus(1, 0, step * 0.15f) || scroll(step * 0.15f, 0);
        case A::ChannelUp: scroll(0, -step * 0.9f); return true;
        case A::ChannelDown: scroll(0, step * 0.9f); return true;
        case A::Confirm: {
            if (e.phase != P::Press) return true;
            Impl *impl = impl_.get();
            WebView *self = this;
            // A text control focused by it opens the keyboard.
            auto then = [impl, self, page] {
                if (!page->focused_is_text()) return;
                if (kScreenKeyboard) page->make_room_for_keyboard();
                impl->to_ui([impl, self] {
                    impl->ctx.ui().begin_text_input(self);
                    impl->editing = true;
                });
            };
            if (ui.pointer_active()) {
                // A click (the kit turns a pointer click into OK on the view under it) at the pointer.
                const wnk::Rect frame = screen_rect();
                const wnk::Point p = ui.pointer_position();
                const float zoom = impl_->zoom(frame);
                const float x = (p.x - frame.x) / zoom, y = (p.y - frame.y) / zoom;
                const bool down = std::exchange(impl_->pointer_pressed, false);  // told already
                impl_->engine->post([page, x, y, then, down] {
                    if (!down) page->pointer_down(x, y);
                    page->pointer_up(x, y);
                    then();
                });
            } else if (impl_->focus_id != 0) {
                // The focused element, as a click at its centre would (text controls: the keyboard).
                const uintptr_t id = impl_->focus_id;
                impl_->engine->post([page, id, then] {
                    page->focus(id);
                    page->activate();
                    then();
                });
            }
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

// The arrow keys move the remote focus to the nearest focusable element that way, if it is on screen or
// within `reach` of it; false (scroll instead) when there is none.
bool WebView::move_focus(int dx, int dy, float reach) {
    render::Page *page = impl_->engine->page();
    if (page == nullptr) return false;
    auto dl = page->focus_list();
    if (dl->items.empty()) return false;
    impl_->sync_focus(*dl);
    const float vw = static_cast<float>(impl_->engine->options().viewport_width);
    const float vh = static_cast<float>(impl_->engine->options().viewport_height);
    const float sx = page->scroll_x(), sy = page->scroll_y();
    // From the focused element if it is on screen, else from the screen's edge behind the move.
    render::Box cur{sx, sy, vw, vh};
    const auto *f = impl_->focused_in(*dl);
    const render::Box screen{sx, sy, vw, vh};
    const auto shifts = render::sticky_shifts(dl->sticks, screen);
    const render::Box at = f != nullptr ? in_document(*f, screen, shifts) : render::Box{};
    const bool on_screen = f != nullptr && at.y + at.h > sy && at.y < sy + vh && at.x + at.w > sx && at.x < sx + vw;
    if (on_screen) {
        cur = at;
    } else if (dy > 0) {
        cur = {sx, sy - 1, vw, 0};
    } else if (dy < 0) {
        cur = {sx, sy + vh + 1, vw, 0};
    } else if (dx > 0) {
        cur = {sx - 1, sy, 0, vh};
    } else {
        cur = {sx + vw + 1, sy, 0, vh};
    }
    const float ccx = cur.x + cur.w / 2, ccy = cur.y + cur.h / 2;
    const auto &scrollers = dl->scrollers;
    auto within = [&](const render::FocusList::Item &c, int scroller) {
        for (int i = c.scroller; i >= 0; i = scrollers[i].parent)
            if (i == scroller) return true;
        return false;
    };
    // The nearest that way: of what is in `scroller`, shown or scrolled out of sight; of the whole page (-1)
    // what shows in whatever scrolls it.
    auto nearest = [&](int scroller) {
        const render::FocusList::Item *best = nullptr;
        float best_d = 0;
        for (const auto &c : dl->items) {
            if (on_screen && c.id == f->id) continue;
            render::Box b = in_document(c, screen, shifts);
            if (scroller >= 0) {
                if (!within(c, scroller) || (c.scrolls && c.scroller == scroller)) continue;
            } else {
                bool shows = true;
                for (int i = c.scroller; i >= 0 && shows; i = scrollers[i].parent) shows = cut(b, in_document(scrollers[i], screen, shifts));
                if (!shows) continue;
            }
            // Fixed and off the screen (a menu that slides in): scrolling does not bring it
            if (c.fixed && (b.x >= sx + vw || b.x + b.w <= sx || b.y >= sy + vh || b.y + b.h <= sy)) continue;
            const float cx = b.x + b.w / 2, cy = b.y + b.h / 2;
            float primary, ortho;
            if (dy != 0) {
                // Below (above): starts past the current one's top (bottom) and its centre is further.
                if (dy > 0 ? (b.y < cur.y + 1 || cy <= ccy) : (b.y + b.h > cur.y + cur.h - 1 || cy >= ccy)) continue;
                primary = dy > 0 ? b.y - (cur.y + cur.h) : cur.y - (b.y + b.h);
                ortho = std::max({0.0f, b.x - (cur.x + cur.w), cur.x - (b.x + b.w)});
            } else {
                if (dx > 0 ? (b.x < cur.x + 1 || cx <= ccx) : (b.x + b.w > cur.x + cur.w - 1 || cx >= ccx)) continue;
                primary = dx > 0 ? b.x - (cur.x + cur.w) : cur.x - (b.x + b.w);
                ortho = std::max({0.0f, b.y - (cur.y + cur.h), cur.y - (b.y + b.h)});
            }
            const float d = std::max(0.0f, primary) + 2 * ortho;
            if (best == nullptr || d < best_d) {
                best = &c;
                best_d = d;
            }
        }
        return best;
    };
    auto take = [&](const render::FocusList::Item *item) {
        const uintptr_t id = impl_->focus_id = item->id;
        impl_->engine->post([page, id] {
            page->focus(id);
            page->reveal(id, 40);
        });
        impl_->ctx.dispatcher().post([] {});
        return true;
    };
    // In something that scrolls: first what is in it, then it scrolls to its end, then what is around it.
    for (int i = on_screen ? f->scroller : -1; i >= 0; i = scrollers[i].parent) {
        const auto &sc = scrollers[i];
        const render::Box in = in_document(sc, screen, shifts);
        const auto *to = nearest(i);
        const float left = dy != 0 ? 0 : dx > 0 ? sc.max_left - sc.left : sc.left - sc.min_left;
        const float down = dx != 0 ? 0 : dy > 0 ? sc.max_top - sc.top : sc.top;
        const bool more = left > 0.5f || down > 0.5f;
        if (to != nullptr) {
            const render::Box b = in_document(*to, screen, shifts);
            const float rx = in.w * 0.3f, ry = in.h * 0.3f;
            const bool near = b.y <= in.y + in.h + ry && b.y + b.h >= in.y - ry && b.x <= in.x + in.w + rx && b.x + b.w >= in.x - rx;
            if (near || !more) return take(to);
        }
        if (more) {
            const uintptr_t id = sc.id;
            const float by_x = dx * in.w * 0.3f, by_y = dy * in.h * 0.3f;
            impl_->engine->post([page, id, by_x, by_y] { page->scroll_element(id, by_x, by_y); });
            return true;
        }
    }
    const render::FocusList::Item *best = nearest(-1);
    if (best == nullptr) return false;
    // Too far: scroll towards it first.
    const render::Box b = in_document(*best, screen, shifts);
    if (b.y > sy + vh + reach || b.y + b.h < sy - reach || b.x > sx + vw + reach || b.x + b.w < sx - reach) return false;
    if (best->scroller >= 0 && !best->scrolls) return take(best);
    impl_->focus_id = best->id;
    const uintptr_t id = best->id;
    impl_->engine->post([page, id] { page->focus(id); });
    // Into view, with a margin.
    const float m = 40;
    float nx = sx, ny = sy;
    if (!best->fixed) {  // (a fixed one always is)
        if (b.y < sy + m) ny = b.y - m;
        else if (b.y + b.h > sy + vh - m) ny = std::min(b.y - m, b.y + b.h - vh + m);
        if (b.x < sx) nx = b.x - m;
        else if (b.x + b.w > sx + vw) nx = std::min(b.x - m, b.x + b.w - vw + m);
    }
    if (nx != sx || ny != sy) page->scroll_to(nx, ny);
    impl_->ctx.dispatcher().post([] {});  // draw the ring there
    return true;
}

bool WebView::on_text(wnk::ui::Ui &, const std::string &utf8) {
    if (impl_->stopped || impl_->engine->page() == nullptr) return false;
    render::Page *page = impl_->engine->page();
    impl_->choosing = false;
    impl_->engine->post([page, utf8] { page->type_text(utf8); });
    return true;
}

bool WebView::on_edit_key(wnk::ui::Ui &, wnk::input::EditKey key) {
    if (impl_->stopped || impl_->engine->page() == nullptr) return false;
    using K = wnk::input::EditKey;
    const char *name = nullptr;
    switch (key) {
        case K::Backspace: name = "Backspace"; break;
        case K::Delete: name = "Delete"; break;
        case K::Left: name = "ArrowLeft"; break;
        case K::Right: name = "ArrowRight"; break;
        case K::Home: name = "Home"; break;
        case K::End: name = "End"; break;
        case K::Enter: name = "Enter"; break;
        case K::Clear: name = "Clear"; break;
    }
    render::Page *page = impl_->engine->page();
    const std::string k = name;
    impl_->engine->post([page, k] { page->edit_key(k); });
    if (key == K::Enter) {  // done: a search submits, the keyboard closes; but a textarea takes a line
        Impl *impl = impl_.get();
        WebView *self = this;
        impl_->engine->post([impl, self, page] {
            if (!page->focused_takes_lines()) impl->to_ui([impl, self] { self->end_editing(impl->ctx.ui()); });
        });
    }
    return true;
}

void WebView::end_editing(wnk::ui::Ui &ui) {
    if (!impl_->editing) return;
    ui.end_text_input(this);
    impl_->editing = false;
}

void WebView::on_text_input_closed(wnk::ui::Ui &) { impl_->editing = false; }

void WebView::on_focus_changed(wnk::ui::Ui &ui, bool focused) {
    View::on_focus_changed(ui, focused);
    if (!focused && impl_->editing) {
        ui.end_text_input(this);
        impl_->editing = false;
    }
    impl_->ctx.dispatcher().post([] {});  // the ring shows or goes
}

bool WebView::on_wheel(wnk::ui::Ui &ui, float notches) {
    if (impl_->stopped) return false;
    if (render::Page *page = impl_->engine->page(); page != nullptr && page->list_open()) {
        const int rows = notches > 0 ? -1 : 1;
        impl_->engine->post([page, rows] { page->list_move(rows); });
        return true;
    }
    if (render::Page *page = impl_->engine->page(); page != nullptr && page->wheel_is_ours() && ui.pointer_active()) {
        const wnk::Rect frame = screen_rect();
        const wnk::Point p = ui.pointer_position();
        const float zoom = impl_->zoom(frame), x = (p.x - frame.x) / zoom, y = (p.y - frame.y) / zoom;
        impl_->engine->post([page, x, y, notches] { page->wheel(x, y, 0, -notches * 120); });
        return true;
    }
    scroll_by(0, -notches * 120);
    return true;
}

}  // namespace lwv
