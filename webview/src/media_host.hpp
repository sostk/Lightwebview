// SPDX-License-Identifier: GPL-3.0-or-later
// The page's <video> and <audio> elements, played by the kit's PlaybackController: HLS and DASH through
// its AdaptiveSource, everything else through FfmpegSource. On the TV the picture goes to the hardware
// video plane (Starfish or NDL) under the UI, which the page leaves a hole in; on the host the software
// backend (soft_backend.hpp) decodes it and the page draws the frames.
//
// Threads: lwv::MediaHost calls arrive on the engine thread and are handed to the UI thread, where the
// players live. present() and tick() run on the UI thread.
#pragma once

#include <map>
#include <memory>
#include <string>

#include "lightwebview.hpp"
#include "wnk/app/app.hpp"
#include "wnk/media/controller.hpp"

namespace lwv::webview {

class SoftBackend;
class MseSource;

class KitMediaHost : public MediaHost {
 public:
    explicit KitMediaHost(wnk::app::Context &ctx) : ctx_(ctx) {}
    ~KitMediaHost() override;

    void set_browser(Browser *browser) { browser_ = browser; }  // where states are reported

    // MediaHost (engine thread)
    void load(int id, bool video, const std::string &url, const std::vector<std::pair<std::string, std::string>> &headers,
              bool autoplay) override;
    void play(int id) override;
    void pause(int id) override;
    void seek(int id, double seconds) override;
    void set_volume(int id, double volume, bool muted) override;
    void unload(int id) override;
    bool mse_supported(const std::string &mime) const override;
    void mse_open(int id, bool video, bool autoplay) override;
    void mse_add_buffer(int id, int buffer, const std::string &mime) override;
    void mse_append(int id, int buffer, std::shared_ptr<const MseSegment> segment) override;
    void mse_remove(int id, int buffer, double start, double end) override;
    void mse_duration(int id, double seconds) override;
    void mse_end(int id, bool ended) override;

    // UI thread: draws media element `id` into `logical` (the page's box for it), or leaves the hole the
    // hardware plane shows through.
    void present(int id, const wnk::Rect &logical, wnk::render::Renderer &r);
    // UI thread, every frame: positions for timeupdate, new frames.
    void tick();
    // UI thread: stops everything (shutdown).
    void stop_all();
    bool any_playing() const;
    // UI thread: a decoded picture is waiting to be drawn (software video only; the hardware plane
    // shows its pictures without the UI drawing again).
    bool new_picture() const;

 private:
    struct Player {
        std::unique_ptr<wnk::media::PlaybackController> controller;
        SoftBackend *soft = nullptr;  // owned by the controller; host builds only
        MseSource *mse = nullptr;     // owned by the controller: a page's MediaSource
        bool video = true;
        wnk::Rect area;               // drawable pixels last given to the backend
        uint64_t last_report_ms = 0;
        bool adaptive = false;
        bool want_play = false;
        bool shown = false;  // opened: it has a picture
        wnk::render::TextureId texture = wnk::render::kNoTexture;
        int tex_w = 0, tex_h = 0;
        uint64_t frame_serial = 0;
    };
    bool it_adaptive(int id) const;
    void report(int id, const wnk::media::PlaybackSnapshot &snap);
    void post(std::function<void()> fn);
    // UI thread: player id with this source (replacing any), opened at url.
    void start(int id, bool video, bool autoplay, std::unique_ptr<wnk::media::MediaSource> source, MseSource *mse,
               const std::string &url, const std::string &shown);
    void with_mse(int id, std::function<void(MseSource &)> fn);

    wnk::app::Context &ctx_;
    Browser *browser_ = nullptr;
    std::map<int, Player> players_;
};

}  // namespace lwv::webview
