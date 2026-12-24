// SPDX-License-Identifier: MIT
// MediaSource bookkeeping: what pages append to a SourceBuffer, split into whole segments (fragmented
// MP4 or WebM) with the presentation times they cover. The engine keeps a list of them per buffer for
// SourceBuffer.buffered; the host gets the bytes (MediaHost::mse_append) and plays them.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "lightwebview.hpp"

namespace lwv {

// Splits a byte stream into segments. Appends may cut boxes or elements anywhere: the rest waits for
// the next feed.
class MseParser {
 public:
    explicit MseParser(bool webm) : webm_(webm) {}
    // False (with error) on data that is not MP4 or WebM as MSE expects it.
    bool feed(const std::string &bytes, std::vector<std::shared_ptr<MseSegment>> *out, std::string *error);
    void reset();  // SourceBuffer.abort(): a partial segment is dropped
    // SourceBuffer.timestampOffset (seconds): added to the times of the media segments parsed from now on.
    // MP4: written into each fragment's tfdt, so whoever plays the bytes sees the same times.
    void set_offset(double seconds) { offset_ = seconds; }
    bool has_init() const { return init_serial_ > 0; }

 private:
    bool feed_mp4(std::vector<std::shared_ptr<MseSegment>> *out, std::string *error);
    bool feed_webm(std::vector<std::shared_ptr<MseSegment>> *out, std::string *error);
    void parse_moov(const std::string &box);
    bool parse_moof(const std::string &box, MseSegment *seg);
    std::string shift_moof(const std::string &box) const;  // timestampOffset applied to its tfdt boxes
    bool parse_cluster(const std::string &body, double *start, double *end);

    bool webm_;
    double offset_ = 0;
    std::string pending_;  // bytes not yet part of a whole box or element
    int init_serial_ = 0;
    // MP4
    std::string init_;    // ftyp so far
    std::string media_;   // [styp] [emsg] moof so far
    bool have_moof_ = false;
    MseSegment moof_;  // its times
    struct Mp4Track {
        uint32_t id = 0;
        uint32_t timescale = 1000;
        uint32_t default_duration = 0, default_flags = 0;
        double next = 0;  // where the next fragment starts without a tfdt (seconds)
    };
    std::vector<Mp4Track> tracks_;
    // WebM
    bool in_init_ = false;  // between the EBML header and the end of Tracks
    std::string winit_;
    uint64_t timecode_scale_ = 1000000;  // ns per tick
    double default_duration_ = 0;        // seconds, the shortest track's DefaultDuration
};

// The segments of one SourceBuffer, as the engine keeps them: time ranges and byte counts.
struct MseBufferInfo {
    struct Span {
        double start, end;
        size_t bytes;
    };
    std::vector<Span> spans;
    size_t bytes = 0;
    // A media segment replaces the ones it overlaps (their middle falls inside it).
    void add(double start, double end, size_t size);
    // SourceBuffer.remove(): drops the segments within [start, end).
    void remove(double start, double end);
    // Merged ranges (gaps under 0.1 s closed), for SourceBuffer.buffered.
    std::vector<std::pair<double, double>> ranges() const;
};

}  // namespace lwv
