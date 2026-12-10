// SPDX-License-Identifier: GPL-3.0-or-later
#include "soft_backend.hpp"

#include <SDL.h>

#include <algorithm>
#include <cstring>

#include "softdec/softdec.h"
#include "wnk/log.hpp"

namespace lwv::webview {

using wnk::media::BackendEvent;
using wnk::media::CodecId;
using wnk::media::kNoTime;

namespace {
constexpr size_t kMaxFrames = 6;               // decoded pictures waiting
constexpr int64_t kMaxAudioQueueUs = 1000000;  // PCM queued in SDL
// SDL's audio subsystem is not safe to start, or to open and close devices on, from several threads
// at once; every player's backend runs on its own playback thread.
std::mutex &sdl_audio_mutex() {
    static std::mutex m;
    return m;
}
}  // namespace

SoftBackend::SoftBackend() = default;

SoftBackend::~SoftBackend() { unload(); }

wnk::media::BackendCaps SoftBackend::caps() const {
    wnk::media::BackendCaps c;
    c.video_codecs = {CodecId::H264, CodecId::Hevc, CodecId::Vp9};
    c.audio_codecs = {CodecId::PcmS16};
    c.pcm_rates = {48000};
    c.pause = true;
    c.position = true;
    c.adaptive_resolution = true;
    return c;
}

void SoftBackend::set_event_callback(EventFn fn) {
    std::lock_guard<std::mutex> lock(mutex_);
    events_ = std::move(fn);
}

void SoftBackend::emit(BackendEvent e, const std::string &detail) {
    EventFn fn;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        fn = events_;
    }
    if (fn) fn(e, detail);
}

bool SoftBackend::load(const wnk::media::StreamFormat &format, std::string *error) {
    unload();
    std::lock_guard<std::mutex> lock(mutex_);
    if (format.video) {
        const int codec = format.video->codec == CodecId::H264   ? LWV_SOFTDEC_H264
                          : format.video->codec == CodecId::Hevc ? LWV_SOFTDEC_HEVC
                          : format.video->codec == CodecId::Vp9  ? LWV_SOFTDEC_VP9
                                                                 : 0;
        decoder_ = codec != 0 ? lwv_softdec_open(codec) : nullptr;
        if (decoder_ == nullptr) {
            if (error != nullptr) *error = std::string("no software decoder for ") + wnk::media::codec_name(format.video->codec);
            return false;
        }
        has_video_ = true;
    }
    if (format.audio && format.audio->codec == CodecId::PcmS16) {
        std::lock_guard<std::mutex> audio_lock(sdl_audio_mutex());
        if (!SDL_WasInit(SDL_INIT_AUDIO)) SDL_InitSubSystem(SDL_INIT_AUDIO);
        SDL_AudioSpec want{}, got{};
        want.freq = format.audio->sample_rate > 0 ? format.audio->sample_rate : 48000;
        want.channels = static_cast<Uint8>(format.audio->channels > 0 ? format.audio->channels : 2);
        want.format = AUDIO_S16SYS;
        want.samples = 1024;
        audio_ = SDL_OpenAudioDevice(nullptr, 0, &want, &got, 0);
        if (audio_ != 0) {
            audio_rate_ = got.freq;
            audio_channels_ = got.channels;
            has_audio_ = true;
            SDL_PauseAudioDevice(audio_, paused_ ? 1 : 0);
        }
        if (audio_ == 0) WNK_LOGW("media.soft", "no audio output (%s): the wall clock paces playback", SDL_GetError());
        else WNK_LOGI("media.soft", "audio out %d Hz x%d via %s", audio_rate_, audio_channels_, SDL_GetCurrentAudioDriver());
    }
    return true;
}

void SoftBackend::unload() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoder_ != nullptr) lwv_softdec_close(decoder_);
    decoder_ = nullptr;
    if (audio_ != 0) {
        std::lock_guard<std::mutex> audio_lock(sdl_audio_mutex());
        SDL_CloseAudioDevice(audio_);
    }
    audio_ = 0;
    frames_.clear();
    has_audio_ = has_video_ = false;
    audio_end_us_ = kNoTime;
    clock_pts_ = kNoTime;
    eos_ = eos_sent_ = playing_sent_ = false;
}

int64_t SoftBackend::queued_audio_us() const {
    if (audio_ == 0) return 0;
    const int64_t bytes = SDL_GetQueuedAudioSize(audio_);
    return bytes * 1000000 / (static_cast<int64_t>(audio_rate_) * audio_channels_ * 2);
}

wnk::media::MediaBackend::Feed SoftBackend::feed(const wnk::media::Packet &p) {
    bool first_audio = false;
    if (p.type == wnk::media::TrackType::Audio) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_audio_) return Feed::Accepted;
        if (queued_audio_us() > kMaxAudioQueueUs) return Feed::Full;
        std::vector<int16_t> pcm(p.data.size() / 2);
        std::memcpy(pcm.data(), p.data.data(), pcm.size() * 2);
        const float v = volume_.load();
        if (v < 0.999f) {
            for (int16_t &s : pcm) s = static_cast<int16_t>(s * v);
        }
        SDL_QueueAudio(audio_, pcm.data(), static_cast<Uint32>(pcm.size() * 2));
        const int64_t dur = static_cast<int64_t>(pcm.size()) * 1000000 / (static_cast<int64_t>(audio_rate_) * audio_channels_);
        if (p.pts_us != kNoTime) audio_end_us_ = p.pts_us + dur;
        else audio_end_us_ = (audio_end_us_ != kNoTime ? audio_end_us_ : 0) + dur;  // untimed stream: count samples
        if (!has_video_ && !playing_sent_) playing_sent_ = first_audio = true;
    }
    if (first_audio) {
        emit(BackendEvent::Playing);
        return Feed::Accepted;
    }
    if (p.type != wnk::media::TrackType::Video) return Feed::Accepted;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (decoder_ == nullptr) return Feed::Accepted;
        if (frames_.size() >= kMaxFrames) return Feed::Full;
        const int rc = lwv_softdec_send(decoder_, p.data.data(), p.data.size(), p.pts_us);
        if (rc < 0) return Feed::Accepted;  // skip a bad unit
    }
    drain_decoder();
    return Feed::Accepted;
}

void SoftBackend::drain_decoder() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoder_ == nullptr) return;
    for (;;) {
        const uint8_t *rgba = nullptr;
        int w = 0, h = 0;
        int64_t pts = 0;
        if (lwv_softdec_receive(decoder_, 1920, 1080, &rgba, &w, &h, &pts) != 1) break;
        auto pic = std::make_shared<Picture>();
        pic->width = w;
        pic->height = h;
        pic->pts_us = pts;
        pic->rgba.assign(rgba, rgba + static_cast<size_t>(w) * h * 4);
        frames_.push_back(std::move(pic));
    }
}

bool SoftBackend::flush(std::string *) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (decoder_ != nullptr) lwv_softdec_flush(decoder_);
    if (audio_ != 0) SDL_ClearQueuedAudio(audio_);
    frames_.clear();
    audio_end_us_ = kNoTime;
    clock_pts_ = kNoTime;
    eos_ = eos_sent_ = false;
    return true;
}

void SoftBackend::end_of_stream() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (decoder_ != nullptr) lwv_softdec_send(decoder_, nullptr, 0, 0);
        eos_ = true;
    }
    drain_decoder();
}

int64_t SoftBackend::position_us() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (has_audio_ && audio_end_us_ != kNoTime) return audio_end_us_ - queued_audio_us();
    if (clock_pts_ == kNoTime) return kNoTime;
    if (paused_at_ != kNoTime) return paused_at_;
    return clock_pts_ + std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - clock_start_).count();
}

bool SoftBackend::pause(bool on) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (on == paused_) return true;
    paused_ = on;
    if (audio_ != 0) SDL_PauseAudioDevice(audio_, on ? 1 : 0);
    if (clock_pts_ != kNoTime) {
        if (on) {
            paused_at_ = clock_pts_ + std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - clock_start_).count();
        } else if (paused_at_ != kNoTime) {
            clock_pts_ = paused_at_;
            clock_start_ = std::chrono::steady_clock::now();
            paused_at_ = kNoTime;
        }
    }
    return true;
}

std::shared_ptr<const Picture> SoftBackend::current() {
    bool first = false, ended = false;
    std::shared_ptr<const Picture> out;
    {
        const int64_t pos = position_us();
        std::lock_guard<std::mutex> lock(mutex_);
        if (!frames_.empty() && clock_pts_ == kNoTime && !(has_audio_ && audio_end_us_ != kNoTime)) {
            clock_pts_ = frames_.front()->pts_us;  // video only: the clock starts with the first picture
            clock_start_ = std::chrono::steady_clock::now();
        }
        if (pos != kNoTime) {
            while (frames_.size() > 1 && frames_[1]->pts_us <= pos) frames_.pop_front();
        }
        if (!frames_.empty() && (pos == kNoTime || frames_.front()->pts_us <= pos + 20000 || !shown_)) {
            shown_ = frames_.front();
            if (frames_.size() > 1 || eos_) frames_.pop_front();
        }
        if (shown_ && !playing_sent_) {
            playing_sent_ = true;
            first = true;
        }
        if (eos_ && !eos_sent_ && frames_.empty() && queued_audio_us() == 0) {
            eos_sent_ = true;
            ended = true;
        }
        out = shown_;
    }
    if (first) emit(BackendEvent::Playing);
    if (ended) emit(BackendEvent::EndOfStream);
    return out;
}

}  // namespace lwv::webview
