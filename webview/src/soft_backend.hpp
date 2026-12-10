// SPDX-License-Identifier: GPL-3.0-or-later
// A MediaBackend for host builds: video decoded in software (liblwv-softdec), audio taken as the PCM the
// kit's source decodes and played through SDL. The audio clock is the presentation clock; without audio,
// the wall clock from the first picture. The UI thread takes the picture due now with current().
#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "wnk/media/media.hpp"

struct lwv_softdec;

namespace lwv::webview {

struct Picture {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    int64_t pts_us = 0;
};

class SoftBackend : public wnk::media::MediaBackend {
 public:
    SoftBackend();
    ~SoftBackend() override;

    const char *name() const override { return "software (host)"; }
    wnk::media::BackendCaps caps() const override;
    void set_event_callback(EventFn fn) override;
    bool load(const wnk::media::StreamFormat &format, std::string *error) override;
    Feed feed(const wnk::media::Packet &p) override;
    bool flush(std::string *error) override;
    void unload() override;
    void set_area(const wnk::Rect &) override {}
    int64_t position_us() const override;
    bool pause(bool on) override;
    void end_of_stream() override;

    // UI thread: the picture to show now (null before the first one).
    std::shared_ptr<const Picture> current();
    void set_volume(double volume, bool muted) {
        volume_ = muted ? 0.0f : static_cast<float>(volume);
    }

 private:
    int64_t queued_audio_us() const;
    void drain_decoder();
    void emit(wnk::media::BackendEvent e, const std::string &detail = {});

    mutable std::mutex mutex_;
    EventFn events_;
    lwv_softdec *decoder_ = nullptr;
    uint32_t audio_ = 0;  // SDL_AudioDeviceID
    int audio_rate_ = 48000, audio_channels_ = 2;
    std::atomic<float> volume_{1.0f};
    std::deque<std::shared_ptr<Picture>> frames_;
    std::shared_ptr<const Picture> shown_;
    int64_t audio_end_us_ = wnk::media::kNoTime;  // pts just after the last audio fed
    bool has_audio_ = false, has_video_ = false;
    bool paused_ = false, eos_ = false, eos_sent_ = false, playing_sent_ = false;
    // Wall clock (no audio): content time clock_pts_ at clock_start_, frozen while paused.
    int64_t clock_pts_ = wnk::media::kNoTime;
    std::chrono::steady_clock::time_point clock_start_;
    int64_t paused_at_ = wnk::media::kNoTime;
};

}  // namespace lwv::webview
