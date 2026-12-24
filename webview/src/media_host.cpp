// SPDX-License-Identifier: GPL-3.0-or-later
#include "media_host.hpp"

#include "mse_source.hpp"

#include <cmath>

#include "wnk/log.hpp"
#include "wnk/media/adaptive_source.hpp"
#include "wnk/media/ffmpeg_source.hpp"
#include "wnk/media/pacing_backend.hpp"
#include "wnk/platform/system.hpp"

#if LWV_SOFT_VIDEO
#include "soft_backend.hpp"
#else
#include <GLES2/gl2.h>

#include "wnk/media/auto_backend.hpp"
#include "wnk/media/ndl_backend.hpp"
#include "wnk/media/starfish_backend.hpp"
#endif

namespace lwv::webview {

using namespace wnk::media;

namespace {

constexpr const char *kCat = "media";

uint64_t now_ms() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

#if !LWV_SOFT_VIDEO
std::unique_ptr<MediaBackend> tv_backend() {
    std::string why_sf, why_ndl;
    const bool starfish = StarfishBackend::available(&why_sf);
    const bool ndl = NdlBackend::available(&why_ndl);
    if (starfish && ndl) return std::make_unique<AutoBackend>(std::make_unique<StarfishBackend>(), std::make_unique<NdlBackend>());
    if (starfish) return std::make_unique<StarfishBackend>();
    if (ndl) return std::make_unique<NdlBackend>();
    WNK_LOGW(kCat, "no media backend (Starfish: %s; NDL: %s): no picture", why_sf.c_str(), why_ndl.c_str());
    return std::make_unique<PacingBackend>();
}
#endif

MediaState::Phase phase_of(PlayState s) {
    switch (s) {
        case PlayState::Idle:
        case PlayState::Stopped: return MediaState::Phase::Idle;
        case PlayState::Opening: return MediaState::Phase::Opening;
        case PlayState::Ready: return MediaState::Phase::Ready;
        case PlayState::Playing: return MediaState::Phase::Playing;
        case PlayState::Paused: return MediaState::Phase::Paused;
        case PlayState::Seeking: return MediaState::Phase::Seeking;
        case PlayState::Ended: return MediaState::Phase::Ended;
        case PlayState::Error: return MediaState::Phase::Error;
    }
    return MediaState::Phase::Idle;
}

}  // namespace

KitMediaHost::~KitMediaHost() { stop_all(); }

void KitMediaHost::post(std::function<void()> fn) { ctx_.dispatcher().post(std::move(fn)); }

void KitMediaHost::load(int id, bool video, const std::string &url, const std::vector<std::pair<std::string, std::string>> &headers,
                        bool autoplay) {
    post([this, id, video, url, headers, autoplay] {
        std::unique_ptr<MediaSource> source;
        if (AdaptiveSource::handles(url)) {
            AdaptiveSourceOptions o;
            o.http = ctx_.http();
            o.headers = headers;
            o.max_height = 1080;
            source = std::make_unique<AdaptiveSource>(o);
        } else {
            FfmpegSourceOptions o;
            o.http = ctx_.http();
            o.http_stream.headers = headers;
            source = std::make_unique<FfmpegSource>(std::move(o));
        }
        // The URL without its query: tokens and signatures stay out of the log.
        const std::string shown = url.substr(0, std::min(url.find_first_of("?#"), static_cast<size_t>(160)));
        start(id, video, autoplay, std::move(source), nullptr, url, shown);
        players_[id].adaptive = AdaptiveSource::handles(url);
    });
}

void KitMediaHost::start(int id, bool video, bool autoplay, std::unique_ptr<MediaSource> source, MseSource *mse,
                         const std::string &url, const std::string &shown) {
    players_.erase(id);  // the old player stops in its destructor
    Player &p = players_[id];
    p.video = video;
    p.want_play = autoplay;
    p.mse = mse;
    std::unique_ptr<MediaBackend> backend;
#if LWV_SOFT_VIDEO
    auto soft = std::make_unique<SoftBackend>();
    p.soft = soft.get();
    backend = std::move(soft);
#else
    backend = tv_backend();
#endif
    PlaybackOptions po;
    po.autoplay = autoplay;
    if (!video) po.video_track = -1;
    // Room for a whole segment of one stream ahead of the other. HLS with separate audio playlists
    // (PeerTube) delivers a segment of video before its audio; with the default 4 s, the reader stops
    // with a full video lane while buffering waits for 2 s of audio, and playback never starts.
    // The 64 MB byte limit still applies.
    po.max_queue_us = 30000000;
    p.controller = std::make_unique<PlaybackController>(std::move(source), std::move(backend), ctx_.dispatcher(), po);
    p.controller->set_state_callback([this, id](PlayState from, PlayState to, const PlaybackSnapshot &snap) {
        WNK_LOGI(kCat, "media %d: %s -> %s%s%s", id, play_state_name(from), play_state_name(to), snap.error.empty() ? "" : ": ",
                 snap.error.c_str());
        // The snapshot handed to the callback holds the position of the last state change; the
        // controller's own snapshot() asks the backend where it is now.
        auto it = players_.find(id);
        if (it == players_.end() || !it->second.controller) return;
        PlaybackSnapshot now = it->second.controller->snapshot();
        now.state = to;
        now.error = snap.error;
        if (to == PlayState::Ended) it->second.want_play = false;
        // The controller plays on for a moment after a seek from the end: the page has a paused video.
        if (to == PlayState::Playing && !it->second.want_play) now.state = PlayState::Paused;
        const bool shown = to != PlayState::Idle && to != PlayState::Opening && to != PlayState::Error && to != PlayState::Stopped;
        if (shown != it->second.shown) {
            it->second.shown = shown;
            ctx_.dispatcher().post([] {});  // drawn again
        }
        if (to == PlayState::Ended && now.duration_us != kNoTime && now.duration_us > 0) now.position_us = now.duration_us;
        report(id, now);
    });
    WNK_LOGI(kCat, "media %d: open %s (%s, %s)", id, shown.c_str(), video ? "video" : "audio", p.controller->backend_name());
    p.controller->open(url);
}

// --- MediaSource: the page appends; MseSource plays what it appended -----------------------------------

bool KitMediaHost::mse_supported(const std::string &mime) const { return MseSource::supported(mime); }

void KitMediaHost::mse_open(int id, bool video, bool autoplay) {
    post([this, id, video, autoplay] {
        auto source = std::make_unique<MseSource>();
        MseSource *mse = source.get();
        start(id, video, autoplay, std::move(source), mse, "mse:", "MediaSource");
    });
}

void KitMediaHost::with_mse(int id, std::function<void(MseSource &)> fn) {
    post([this, id, fn = std::move(fn)] {
        auto it = players_.find(id);
        if (it != players_.end() && it->second.mse != nullptr) fn(*it->second.mse);
    });
}

void KitMediaHost::mse_add_buffer(int id, int buffer, const std::string &mime) {
    WNK_LOGI(kCat, "media %d: SourceBuffer %d %s", id, buffer, mime.c_str());
    with_mse(id, [buffer, mime](MseSource &m) { m.add_buffer(buffer, mime); });
}

void KitMediaHost::mse_append(int id, int buffer, std::shared_ptr<const MseSegment> segment) {
    with_mse(id, [buffer, segment = std::move(segment)](MseSource &m) { m.append(buffer, segment); });
}

void KitMediaHost::mse_remove(int id, int buffer, double start, double end) {
    with_mse(id, [buffer, start, end](MseSource &m) { m.remove(buffer, start, end); });
}

void KitMediaHost::mse_duration(int id, double seconds) {
    with_mse(id, [seconds](MseSource &m) { m.set_duration(seconds); });
}

void KitMediaHost::mse_end(int id, bool ended) {
    with_mse(id, [ended](MseSource &m) { m.set_ended(ended); });
}

void KitMediaHost::play(int id) {
    post([this, id] {
        auto it = players_.find(id);
        if (it == players_.end() || !it->second.controller) return;
        it->second.want_play = true;
        it->second.controller->play();
    });
}

void KitMediaHost::pause(int id) {
    post([this, id] {
        auto it = players_.find(id);
        if (it == players_.end() || !it->second.controller) return;
        it->second.want_play = false;
        it->second.controller->pause();
    });
}

void KitMediaHost::seek(int id, double seconds) {
    post([this, id, seconds] {
        auto it = players_.find(id);
        if (it == players_.end() || !it->second.controller || !std::isfinite(seconds)) return;
        // At the end a video is paused, and stays so when it is sent elsewhere.
        const bool at_end = it->second.controller->snapshot().state == PlayState::Ended;
        it->second.controller->seek(static_cast<int64_t>(seconds * 1e6));
        if (at_end && !it->second.want_play) it->second.controller->pause();
    });
}

void KitMediaHost::set_volume(int id, double volume, bool muted) {
    post([this, id, volume, muted] {
        auto it = players_.find(id);
        if (it == players_.end()) return;
#if LWV_SOFT_VIDEO
        if (it->second.soft != nullptr) it->second.soft->set_volume(volume, muted);
#else
        (void)volume;
        (void)muted;  // the TV's own volume; the decoders have no per-stream volume
#endif
    });
}

void KitMediaHost::unload(int id) {
    post([this, id] {
        auto it = players_.find(id);
        if (it == players_.end()) return;
        if (it->second.texture != wnk::render::kNoTexture) ctx_.renderer().destroy_texture(it->second.texture);
        if (it->second.controller) it->second.controller->stop();
        players_.erase(it);
    });
}

bool KitMediaHost::it_adaptive(int id) const {
    auto it = players_.find(id);
    return it != players_.end() && it->second.adaptive;
}

void KitMediaHost::report(int id, const PlaybackSnapshot &snap) {
    if (browser_ == nullptr) return;
    MediaState st;
    st.phase = phase_of(snap.state);
    if (snap.position_us != kNoTime) st.position = snap.position_us / 1e6;
    if (snap.duration_us != kNoTime && snap.duration_us > 0) {
        st.duration = snap.duration_us / 1e6;
    } else if (snap.state != PlayState::Opening && snap.state != PlayState::Idle && it_adaptive(id)) {
        st.duration = INFINITY;  // a live playlist: no end
    }
    if (snap.video_track >= 0) {
        if (const TrackInfo *t = snap.info.track(snap.video_track)) {
            st.video_width = t->width;
            st.video_height = t->height;
        }
    }
    st.buffering = snap.buffering;
    st.error = snap.error;
    browser_->media_state(id, st);
    auto it = players_.find(id);
    if (it != players_.end()) it->second.last_report_ms = now_ms();
}

void KitMediaHost::tick() {
    const uint64_t now = now_ms();
    for (auto &[id, p] : players_) {
        if (!p.controller) continue;
        if (p.controller->state() == PlayState::Playing && now - p.last_report_ms >= 250) report(id, p.controller->snapshot());
    }
}

bool KitMediaHost::any_playing() const {
    for (const auto &[id, p] : players_) {
        (void)id;
        if (p.controller && p.controller->state() == PlayState::Playing) return true;
    }
    return false;
}

bool KitMediaHost::new_picture() const {
#if LWV_SOFT_VIDEO
    for (const auto &[id, p] : players_) {
        (void)id;
        if (p.soft == nullptr) continue;
        auto pic = p.soft->current();
        if (pic && pic->width > 0 && static_cast<uint64_t>(pic->pts_us + 1) != p.frame_serial) return true;
    }
#endif
    return false;
}

void KitMediaHost::present(int id, const wnk::Rect &logical, wnk::render::Renderer &r) {
    auto it = players_.find(id);
    // Until there is a picture the page shows what is behind the element, as browsers do.
    if (it == players_.end() || !it->second.video) return;
    Player &p = it->second;
    // Letterbox the picture inside the element's box, as object-fit: contain does.
    const auto &map = r.mapping();
    const wnk::Point a = map.to_pixels({logical.x, logical.y});
    const wnk::Point b = map.to_pixels({logical.right(), logical.bottom()});
    const wnk::Rect px{std::round(a.x), std::round(a.y), std::round(b.x - a.x), std::round(b.y - a.y)};
    if (px.x != p.area.x || px.y != p.area.y || px.w != p.area.w || px.h != p.area.h) {
        p.area = px;
        if (p.controller) p.controller->set_video_area(px);
    }
#if LWV_SOFT_VIDEO
    if (p.soft == nullptr) return;
    auto pic = p.soft->current();
    if (!pic || pic->width <= 0) return;
    if (pic->pts_us + 1 != static_cast<int64_t>(p.frame_serial) || p.texture == wnk::render::kNoTexture) {
        if (p.texture == wnk::render::kNoTexture || p.tex_w != pic->width || p.tex_h != pic->height ||
            !r.update_texture(p.texture, pic->width, pic->height, pic->rgba.data())) {
            if (p.texture != wnk::render::kNoTexture) r.destroy_texture(p.texture);
            p.texture = r.create_texture(pic->width, pic->height, pic->rgba.data());
            p.tex_w = pic->width;
            p.tex_h = pic->height;
        }
        p.frame_serial = static_cast<uint64_t>(pic->pts_us + 1);
    }
    const float s = std::min(logical.w / pic->width, logical.h / pic->height);
    const float w = pic->width * s, h = pic->height * s;
    r.draw_image(p.texture, {logical.x + (logical.w - w) / 2, logical.y + (logical.h - h) / 2, w, h});
#else
    if (!p.shown) return;
    // The hardware plane is under the UI: leave a transparent hole where the element is.
    r.draw_custom(logical, 1, [](const wnk::render::CustomTarget &) {
        glClearColor(0, 0, 0, 0);
        glClear(GL_COLOR_BUFFER_BIT);
    });
#endif
}

void KitMediaHost::stop_all() {
    for (auto &[id, p] : players_) {
        (void)id;
        if (p.controller) p.controller->stop();
    }
    players_.clear();
}

}  // namespace lwv::webview
