// SPDX-License-Identifier: GPL-3.0-or-later
#include "mse_source.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>

#include "wnk/log.hpp"
#include "wnk/net/byte_reader.hpp"

namespace lwv::webview {

using namespace wnk::media;

namespace {

constexpr const char *kCat = "mse";
constexpr int kTrackStride = 16;  // MediaInfo track index = buffer * kTrackStride + the demuxer's index

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The value of parameter name in a MIME type ("video/mp4; codecs=\"avc1, mp4a\""), unquoted.
std::string mime_param(const std::string &mime, const std::string &name) {
    size_t at = 0;
    while ((at = mime.find(';', at)) != std::string::npos) {
        at++;
        while (at < mime.size() && std::isspace(static_cast<unsigned char>(mime[at]))) at++;
        if (mime.compare(at, name.size(), name) != 0) continue;
        size_t v = at + name.size();
        while (v < mime.size() && std::isspace(static_cast<unsigned char>(mime[v]))) v++;
        if (v >= mime.size() || mime[v] != '=') continue;
        v++;
        while (v < mime.size() && std::isspace(static_cast<unsigned char>(mime[v]))) v++;
        if (v < mime.size() && mime[v] == '"') {
            const size_t close = mime.find('"', v + 1);
            return mime.substr(v + 1, close == std::string::npos ? std::string::npos : close - v - 1);
        }
        const size_t end = mime.find(';', v);
        std::string out = mime.substr(v, end == std::string::npos ? std::string::npos : end - v);
        while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
        return out;
    }
    return {};
}

}  // namespace

// The bytes of one buffer for its demuxer: the initialisation segment, then media segments in time order.
class MseSource::Reader final : public wnk::net::ByteReader {
 public:
    Reader(MseSource *owner, int buffer, double at, bool exact) : owner_(owner), buffer_(buffer), at_(at), exact_(exact) {}

    int64_t read(void *dst, size_t n) override {
        while (pos_ >= chunk_.size()) {
            if (finished_) return 0;
            std::string bytes;
            const Next next = owner_->next_segment(buffer_, !started_, at_, exact_, &serial_, &cursor_, &bytes, &stop_);
            if (next == Next::Interrupted) {
                error_ = wnk::net::NetError::Cancelled;
                return -1;
            }
            if (next != Next::Segment) {
                switched_ = next == Next::Switch;
                finished_ = true;
                return 0;
            }
            started_ = true;
            chunk_ = std::move(bytes);
            pos_ = 0;
        }
        const size_t k = std::min(n, chunk_.size() - pos_);
        std::memcpy(dst, chunk_.data() + pos_, k);
        pos_ += k;
        total_ += static_cast<int64_t>(k);
        return static_cast<int64_t>(k);
    }
    int64_t position() const override { return total_; }
    void interrupt() override {
        stop_ = true;
        owner_->cv_.notify_all();
    }
    void reset_interrupt() override {
        stop_ = false;
        error_ = wnk::net::NetError::None;
    }
    wnk::net::NetError error() const override { return error_; }
    long http_status() const override { return 0; }
    std::string error_detail() const override { return error_ == wnk::net::NetError::None ? "" : "interrupted"; }

    bool switched() const { return switched_; }
    double cursor() const { return cursor_; }

 private:
    MseSource *owner_;
    int buffer_;
    double at_;
    bool exact_;  // at_ is where a segment starts in decoding order
    int serial_ = 0;
    double cursor_ = 0;
    bool started_ = false, finished_ = false, switched_ = false;
    std::string chunk_;
    size_t pos_ = 0;
    int64_t total_ = 0;
    std::atomic<bool> stop_{false};
    wnk::net::NetError error_ = wnk::net::NetError::None;
};

MseSource::~MseSource() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        interrupted_ = true;
    }
    cv_.notify_all();
    lanes_.clear();  // the demuxers, before the stores their readers wait on
}

bool MseSource::supported(const std::string &mime_in) {
    const std::string mime = lower(mime_in);
    const std::string type = mime.substr(0, mime.find(';'));
    auto trim = [](std::string s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(0, 1);
        return s;
    };
    const std::string t = trim(type);
    const bool mp4 = t == "video/mp4" || t == "audio/mp4";
    const bool webm = t == "video/webm" || t == "audio/webm";
    if (!mp4 && !webm) return false;
    // Up to 1080p60 SDR: what the TV's decoders and the PC's software decoder keep up with.
    const std::string width = mime_param(mime, "width"), height = mime_param(mime, "height"), rate = mime_param(mime, "framerate");
    if (!width.empty() && std::atof(width.c_str()) > 1920) return false;
    if (!height.empty() && std::atof(height.c_str()) > 1080) return false;
    if (!rate.empty() && std::atof(rate.c_str()) > 60) return false;
    const std::string eotf = mime_param(mime, "eotf");
    if (!eotf.empty() && eotf != "bt709") return false;
    const std::string codecs = mime_param(mime, "codecs");
    if (codecs.empty()) return true;
    size_t at = 0;
    while (at <= codecs.size()) {
        const size_t comma = codecs.find(',', at);
        const std::string c = trim(codecs.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
        at = comma == std::string::npos ? codecs.size() + 1 : comma + 1;
        if (c.empty()) continue;
        bool ok = false;
        if (mp4) {
            ok = c.rfind("avc1", 0) == 0 || c.rfind("avc3", 0) == 0 || c.rfind("hev1", 0) == 0 || c.rfind("hvc1", 0) == 0 ||
                 c == "mp4a" || c.rfind("mp4a.40", 0) == 0;
            if (t == "audio/mp4" && c.rfind("mp4a", 0) != 0) ok = false;
        } else {
            // VP9 profile 0 (8-bit 4:2:0) and Opus.
            ok = c == "vp9" || c == "vp9.0" || c.rfind("vp09.00.", 0) == 0 || c == "opus";
            if (t == "audio/webm" && c != "opus") ok = false;
        }
        if (!ok) return false;
    }
    return true;
}

void MseSource::add_buffer(int buffer, const std::string &mime) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer < 0 || buffer > 8) return;
    if (static_cast<size_t>(buffer) >= stores_.size()) stores_.resize(static_cast<size_t>(buffer) + 1);
    stores_[static_cast<size_t>(buffer)].mime = mime;
    stores_[static_cast<size_t>(buffer)].webm = lower(mime).find("webm") != std::string::npos;
}

void MseSource::append(int buffer, std::shared_ptr<const MseSegment> seg) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (buffer < 0 || static_cast<size_t>(buffer) >= stores_.size()) return;
        Store &s = stores_[static_cast<size_t>(buffer)];
        if (seg->init) {
            // Some streams send the same one again before each segment: it changes nothing.
            const int serial = seg->init_serial;
            for (const auto &[n, had] : s.inits) {
                if (had->bytes == seg->bytes) {
                    seg = had;
                    break;
                }
            }
            s.inits[serial] = std::move(seg);
        } else {
            // As the engine does (MseBufferInfo::add): it replaces what it overlaps.
            s.media.erase(std::remove_if(s.media.begin(), s.media.end(),
                                         [&](const std::shared_ptr<const MseSegment> &o) {
                                             const double mid = (o->start + o->end) / 2;
                                             return mid >= seg->start && mid < seg->end;
                                         }),
                          s.media.end());
            auto pos = std::lower_bound(s.media.begin(), s.media.end(), seg->decode,
                                        [](const std::shared_ptr<const MseSegment> &o, double v) { return o->decode < v; });
            s.media.insert(pos, std::move(seg));
        }
    }
    cv_.notify_all();
}

void MseSource::remove(int buffer, double start, double end) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer < 0 || static_cast<size_t>(buffer) >= stores_.size()) return;
    auto &media = stores_[static_cast<size_t>(buffer)].media;
    media.erase(std::remove_if(media.begin(), media.end(),
                               [&](const std::shared_ptr<const MseSegment> &o) {
                                   return o->start >= start - 0.001 && o->end <= end + 0.001;
                               }),
                media.end());
}

void MseSource::set_duration(double seconds) {
    std::lock_guard<std::mutex> lock(mutex_);
    duration_ = seconds;
}

void MseSource::set_ended(bool ended) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ended_ = ended;
    }
    cv_.notify_all();
}

MseSource::Next MseSource::next_segment(int buffer, bool first, double at, bool exact, int *serial, double *cursor, std::string *bytes,
                                        const std::atomic<bool> *stop) {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;) {
        if (interrupted_ || stop->load()) return Next::Interrupted;
        const Store &s = stores_[static_cast<size_t>(buffer)];
        const auto &media = s.media;
        size_t pick = media.size();
        if (first && exact) {
            // Carrying on in a new demuxer at the segment that needed it.
            for (pick = 0; pick < media.size() && media[pick]->decode < at - 0.0005;) pick++;
        } else if (first) {
            // The segment holding `at` (the latest that starts by it), else one starting just after.
            for (size_t i = 0; i < media.size(); i++) {
                if (media[i]->start <= at + 0.001 && media[i]->end > at) pick = i;
            }
            for (size_t i = 0; i < media.size() && pick == media.size(); i++) {
                if (media[i]->start >= at && media[i]->start < at + 1.0) pick = i;
            }
            // Segments can be of a frame each: from the key frame its own needs, if it is still there.
            for (size_t i = pick; i < media.size(); i--) {
                if (media[i]->key) {
                    pick = i;
                    break;
                }
                if (i == 0 || media[i - 1]->decode_end < media[i]->decode - 0.1) break;
            }
        } else {
            // The next to decode; one that starts well before the cursor replaced what was played.
            for (pick = 0; pick < media.size(); pick++) {
                if (media[pick]->decode_end > *cursor + 0.001 && media[pick]->decode >= *cursor - 0.25) break;
            }
        }
        if (pick < media.size()) {
            const MseSegment &m = *media[pick];
            const auto init = s.inits.find(m.init_serial), last = s.inits.find(*serial);
            const bool same = !first && init != s.inits.end() && last != s.inits.end() && init->second == last->second;
            if (!first && !same) {
                *cursor = m.decode;
                return Next::Switch;
            }
            if (init != s.inits.end()) {
                *serial = m.init_serial;
                *bytes = first ? init->second->bytes + m.bytes : m.bytes;
                *cursor = m.decode_end;
                return Next::Segment;
            }
        }
        if (ended_) return Next::End;
        cv_.wait(lock);
    }
}

bool MseSource::open_lane(Lane &lane, double at, std::string *error, bool exact) {
    lane.source.reset();
    lane.has_packet = false;
    lane.done = false;
    auto source = std::make_unique<FfmpegSource>();
    source->set_time_origin(0);  // the segments' own times
    auto reader = std::make_unique<Reader>(this, lane.buffer, at, exact);
    lane.reader = reader.get();
    bool webm = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        webm = stores_[static_cast<size_t>(lane.buffer)].webm;
    }
    if (!source->open_reader(std::move(reader), webm ? "mse.webm" : "mse.mp4", error)) return false;
    lane.source = std::move(source);
    if (lane.used()) {
        for (const auto &[local, type] : {std::pair{lane.video, TrackType::Video}, std::pair{lane.audio, TrackType::Audio}}) {
            if (local < 0) continue;
            const TrackInfo *t = lane.source->info().track(local);
            if (t == nullptr || t->type != type) {
                *error = "the stream changed its tracks";
                return false;
            }
        }
        StreamFormat f;
        if (!lane.source->select(lane.video, lane.audio, caps_, &f, error)) return false;
    }
    return true;
}

bool MseSource::open(const std::string &, std::string *error) {
    // Every buffer the page added needs its initialisation segment and a first media segment.
    {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [&] {
            if (interrupted_) return true;
            if (stores_.empty()) return false;
            for (const Store &s : stores_) {
                if (s.inits.empty() || s.media.empty()) return false;
            }
            return true;
        });
        if (interrupted_) {
            *error = "interrupted";
            return false;
        }
    }
    info_ = MediaInfo{};
    info_.uri = "mse:";
    info_.container = "mse";
    info_.seekable = true;
    lanes_.clear();
    for (size_t i = 0; i < stores_.size(); i++) {
        double first = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            first = stores_[i].media.front()->start;
        }
        Lane lane;
        lane.buffer = static_cast<int>(i);
        if (!open_lane(lane, first, error)) return false;
        for (TrackInfo t : lane.source->info().tracks) {
            if (t.type != TrackType::Video && t.type != TrackType::Audio) continue;
            t.index += static_cast<int>(i) * kTrackStride;
            info_.tracks.push_back(t);
        }
        WNK_LOGI(kCat, "buffer %zu (%s): %s", i, stores_[i].mime.c_str(), lane.source->info().container.c_str());
        lanes_.push_back(std::move(lane));
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        info_.duration_us = duration_ > 0 && std::isfinite(duration_) ? static_cast<int64_t>(duration_ * 1e6) : kNoTime;
    }
    return true;
}

bool MseSource::select(int video_track, int audio_track, const BackendCaps &caps, StreamFormat *out, std::string *error) {
    caps_ = caps;
    *out = StreamFormat{};
    for (Lane &lane : lanes_) {
        // Both at once: a buffer may have sound and picture together.
        const auto local = [&](int want) { return want >= 0 && want / kTrackStride == lane.buffer && lane.source ? want % kTrackStride : -1; };
        lane.video = local(video_track);
        lane.audio = local(audio_track);
        if (!lane.used()) continue;
        StreamFormat f;
        if (!lane.source->select(lane.video, lane.audio, caps, &f, error)) return false;
        if (f.video) out->video = f.video;
        if (f.audio) out->audio = f.audio;
    }
    return true;
}

MediaSource::Read MseSource::read(Packet *out, std::string *error) {
    for (;;) {
        Lane *best = nullptr;
        bool any = false;
        for (Lane &lane : lanes_) {
            if (!lane.used() || lane.done) continue;
            any = true;
            while (!lane.has_packet && !lane.done) {
                const Read r = lane.source->read(&lane.packet, error);
                if (r == Read::Packet) {
                    if (lane.packet.type == TrackType::Subtitle) continue;
                    lane.has_packet = true;
                } else if (r == Read::EndOfStream) {
                    if (lane.reader->switched()) {
                        const double at = lane.reader->cursor();
                        WNK_LOGI(kCat, "buffer %d: new initialisation segment at %.3f s", lane.buffer, at);
                        if (!open_lane(lane, at, error, true)) return interrupted_ ? Read::Interrupted : Read::Error;
                    } else {
                        lane.done = true;
                    }
                } else {
                    std::lock_guard<std::mutex> lock(mutex_);
                    return interrupted_ ? Read::Interrupted : r;
                }
            }
            if (!lane.has_packet) continue;
            auto when = [](const Packet &p) { return p.dts_us != kNoTime ? p.dts_us : p.pts_us; };
            if (best == nullptr || when(lane.packet) < when(best->packet)) best = &lane;
        }
        if (best != nullptr) {
            *out = std::move(best->packet);
            best->packet = Packet{};
            best->has_packet = false;
            return Read::Packet;
        }
        if (!any) return Read::EndOfStream;
        bool all_done = true;
        for (const Lane &lane : lanes_) {
            if (lane.used() && !lane.done) all_done = false;
        }
        if (all_done) return Read::EndOfStream;
    }
}

bool MseSource::seek(int64_t pts_us, std::string *error) {
    const double at = pts_us / 1e6;
    for (Lane &lane : lanes_) {
        if (!lane.used()) continue;
        if (!open_lane(lane, at, error)) return false;
    }
    return true;
}

void MseSource::interrupt() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        interrupted_ = true;
    }
    cv_.notify_all();
}

void MseSource::reset_interrupt() {
    std::lock_guard<std::mutex> lock(mutex_);
    interrupted_ = false;
}

}  // namespace lwv::webview
