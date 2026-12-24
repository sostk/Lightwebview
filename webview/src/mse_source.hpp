// SPDX-License-Identifier: GPL-3.0-or-later
// A page's MediaSource as a kit MediaSource: what it appends to each SourceBuffer (whole segments, split
// by the engine: lwv::MseSegment) is kept here, and each buffer is played by an FfmpegSource reading its
// initialisation segment and then its media segments in time order, as AdaptiveSource plays a DASH
// rendition. Packets of the buffers are merged by time.
//
//   seek     each buffer's demuxer is opened again at the segment holding the target (waiting for the
//            page to append it, as players do once they see `seeking`)
//   switch   a media segment that follows another initialisation segment (a quality change) ends the
//            demuxer, which is opened again on the new one at the same time
//   end      endOfStream(): a demuxer that has read everything ends
//
// Not done: timestampOffset and appendWindow (segments play at the times they carry), sequence mode.
//
// Threads: add_buffer/append/remove/set_duration/set_ended from any thread; the MediaSource methods on
// the controller's thread (interrupt from any).
#pragma once

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "lightwebview.hpp"
#include "wnk/media/ffmpeg_source.hpp"

namespace lwv::webview {

class MseSource : public wnk::media::MediaSource {
 public:
    MseSource() = default;
    ~MseSource() override;

    // Whether a SourceBuffer of this type can play here (MediaSource.isTypeSupported).
    static bool supported(const std::string &mime);

    void add_buffer(int buffer, const std::string &mime);
    void append(int buffer, std::shared_ptr<const MseSegment> segment);
    void remove(int buffer, double start, double end);
    void set_duration(double seconds);
    void set_ended(bool ended);

    bool open(const std::string &uri, std::string *error) override;
    const wnk::media::MediaInfo &info() const override { return info_; }
    bool select(int video_track, int audio_track, const wnk::media::BackendCaps &caps, wnk::media::StreamFormat *out,
                std::string *error) override;
    Read read(wnk::media::Packet *out, std::string *error) override;
    bool seek(int64_t pts_us, std::string *error) override;
    void interrupt() override;
    void reset_interrupt() override;

 private:
    class Reader;
    friend class Reader;
    struct Store {
        std::string mime;
        bool webm = false;
        std::map<int, std::shared_ptr<const MseSegment>> inits;
        std::vector<std::shared_ptr<const MseSegment>> media;  // in decoding order
    };
    enum class Next { Segment, Switch, End, Interrupted };
    // The reader's next bytes: from the segment holding `at` (first; exact: the one decoded from then) or
    // the one after `cursor`.
    Next next_segment(int buffer, bool first, double at, bool exact, int *serial, double *cursor, std::string *bytes,
                      const std::atomic<bool> *stop);

    struct Lane {
        int buffer = 0;
        std::unique_ptr<wnk::media::FfmpegSource> source;
        Reader *reader = nullptr;  // owned by source
        int video = -1, audio = -1;  // the selected tracks in source, -1: not played
        bool used() const { return video >= 0 || audio >= 0; }
        bool has_packet = false, done = false;
        wnk::media::Packet packet;
    };
    bool open_lane(Lane &lane, double at, std::string *error, bool exact = false);

    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<Store> stores_;
    double duration_ = -1;
    bool ended_ = false;
    bool interrupted_ = false;

    std::vector<Lane> lanes_;  // controller thread
    wnk::media::MediaInfo info_;
    wnk::media::BackendCaps caps_;
};

}  // namespace lwv::webview
