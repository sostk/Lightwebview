// SPDX-License-Identifier: MIT
#include "mse.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace lwv {

namespace {

uint32_t u32(const unsigned char *p) { return static_cast<uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint64_t u64(const unsigned char *p) { return static_cast<uint64_t>(u32(p)) << 32 | u32(p + 4); }
const unsigned char *bytes(const std::string &s) { return reinterpret_cast<const unsigned char *>(s.data()); }

// --- MP4 ---------------------------------------------------------------------------------------------

// The size of the box at p (n bytes there): 0 if its header is not all there yet, SIZE_MAX if invalid.
size_t box_size(const unsigned char *p, size_t n, size_t *header) {
    if (n < 8) return 0;
    uint64_t size = u32(p);
    *header = 8;
    if (size == 1) {
        if (n < 16) return 0;
        size = u64(p + 8);
        *header = 16;
    } else if (size == 0) {
        return SIZE_MAX;  // "to the end of the file": not in MSE segments
    }
    if (size < *header || size > (1ull << 32)) return SIZE_MAX;
    return static_cast<size_t>(size);
}

std::string box_type(const unsigned char *p) { return std::string(reinterpret_cast<const char *>(p + 4), 4); }

// Calls fn(type, body, body size) for each child box in [p, p + n).
template <class Fn>
void children(const unsigned char *p, size_t n, Fn fn) {
    size_t at = 0;
    while (at + 8 <= n) {
        size_t header = 0;
        const size_t size = box_size(p + at, n - at, &header);
        if (size == 0 || size == SIZE_MAX || at + size > n) return;
        fn(box_type(p + at), p + at + header, size - header);
        at += size;
    }
}

// --- WebM --------------------------------------------------------------------------------------------

constexpr uint32_t kEbml = 0x1A45DFA3, kSegment = 0x18538067, kCluster = 0x1F43B675, kInfo = 0x1549A966,
                   kTracks = 0x1654AE6B, kTimecodeScale = 0x2AD7B1, kTrackEntry = 0xAE, kDefaultDuration = 0x23E383,
                   kTimecode = 0xE7, kSimpleBlock = 0xA3, kBlockGroup = 0xA0, kBlock = 0xA1, kBlockDuration = 0x9B,
                   kSeekHead = 0x114D9B74, kCues = 0x1C53BB6B, kTags = 0x1254C367, kChapters = 0x1043A770,
                   kAttachments = 0x1941A469;
constexpr uint64_t kUnknown = ~0ull;

bool level1(uint32_t id) {
    return id == kCluster || id == kInfo || id == kTracks || id == kSeekHead || id == kCues || id == kTags ||
           id == kChapters || id == kAttachments || id == kEbml || id == kSegment;
}

// An element ID (marker bits kept): its length, 0 if incomplete, -1 if invalid.
int read_id(const unsigned char *p, size_t n, uint32_t *id) {
    if (n < 1) return 0;
    int len = 1;
    while (len <= 4 && !(p[0] & (0x80 >> (len - 1)))) len++;
    if (len > 4) return -1;
    if (n < static_cast<size_t>(len)) return 0;
    uint32_t v = 0;
    for (int i = 0; i < len; i++) v = v << 8 | p[i];
    *id = v;
    return len;
}

// A size (or track number) vint: its length, 0 if incomplete, -1 if invalid; kUnknown for all ones.
int read_vint(const unsigned char *p, size_t n, uint64_t *value) {
    if (n < 1) return 0;
    int len = 1;
    while (len <= 8 && !(p[0] & (0x80 >> (len - 1)))) len++;
    if (len > 8) return -1;
    if (n < static_cast<size_t>(len)) return 0;
    uint64_t v = p[0] & ((0xFF >> len));
    bool ones = v == static_cast<uint64_t>(0xFF >> len);
    for (int i = 1; i < len; i++) {
        v = v << 8 | p[i];
        ones = ones && p[i] == 0xFF;
    }
    *value = ones ? kUnknown : v;
    return len;
}

uint64_t read_uint(const unsigned char *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && i < 8; i++) v = v << 8 | p[i];
    return v;
}

// Calls fn(id, body, size) for each element in [p, p + n) with a known size that fits.
template <class Fn>
void elements(const unsigned char *p, size_t n, Fn fn) {
    size_t at = 0;
    while (at < n) {
        uint32_t id = 0;
        uint64_t size = 0;
        const int il = read_id(p + at, n - at, &id);
        if (il <= 0) return;
        const int sl = read_vint(p + at + il, n - at - il, &size);
        if (sl <= 0 || size == kUnknown) return;
        const size_t body = at + il + sl;
        if (size > n - body) return;
        fn(id, p + body, static_cast<size_t>(size));
        at = body + static_cast<size_t>(size);
    }
}

}  // namespace

void MseParser::reset() {
    pending_.clear();
    media_.clear();
    have_moof_ = false;
    if (!webm_) init_.clear();
    if (in_init_) {
        in_init_ = false;
        winit_.clear();
    }
}

bool MseParser::feed(const std::string &data, std::vector<std::shared_ptr<MseSegment>> *out, std::string *error) {
    pending_ += data;
    return webm_ ? feed_webm(out, error) : feed_mp4(out, error);
}

void MseParser::parse_moov(const std::string &box) {
    std::vector<Mp4Track> found;
    struct Defaults { uint32_t id, duration, flags; };
    std::vector<Defaults> trex;
    size_t header = 0;
    box_size(bytes(box), box.size(), &header);
    children(bytes(box) + header, box.size() - header, [&](const std::string &type, const unsigned char *b, size_t n) {
        if (type == "trak") {
            Mp4Track t;
            children(b, n, [&](const std::string &ty, const unsigned char *c, size_t m) {
                if (ty == "tkhd" && m >= 24) {
                    t.id = c[0] == 1 ? (m >= 24 ? u32(c + 20) : 0) : u32(c + 12);
                } else if (ty == "mdia") {
                    children(c, m, [&](const std::string &ty2, const unsigned char *d, size_t k) {
                        if (ty2 == "mdhd" && k >= 24) {
                            const uint32_t ts = d[0] == 1 ? u32(d + 20) : u32(d + 12);
                            if (ts > 0) t.timescale = ts;
                        }
                    });
                }
            });
            found.push_back(t);
        } else if (type == "mvex") {
            children(b, n, [&](const std::string &ty, const unsigned char *c, size_t m) {
                if (ty == "trex" && m >= 24) trex.push_back({u32(c + 4), u32(c + 12), u32(c + 20)});
            });
        }
    });
    for (Mp4Track &t : found) {
        for (const Defaults &d : trex) {
            if (d.id != t.id) continue;
            t.default_duration = d.duration;
            t.default_flags = d.flags;
        }
        // A new init segment of the same stream (another quality) continues its timeline.
        for (const Mp4Track &old : tracks_) {
            if (old.id == t.id) t.next = old.next;
        }
    }
    tracks_ = std::move(found);
}

namespace {
void put32(std::string &s, size_t at, uint32_t v) {
    for (int i = 0; i < 4; i++) s[at + i] = static_cast<char>(v >> (24 - 8 * i));
}
std::string be32(uint32_t v) { std::string s(4, '\0'); put32(s, 0, v); return s; }
}  // namespace

// Each traf's tfdt moved by offset_ (in its track's timescale; not below 0). A version 0 tfdt that the new
// time does not fit becomes version 1, 4 bytes longer: the traf and moof grow with it, and the trun data
// offsets (from the moof's start to its samples in the mdat after it) by the moof's growth. Fragments
// with 64-bit box sizes, absolute base data offsets or no tfdt are left as they are.
std::string MseParser::shift_moof(const std::string &box) const {
    if (offset_ == 0 || box.size() < 8 || u32(bytes(box)) != box.size()) return box;
    std::string out = box.substr(0, 8);
    std::vector<size_t> data_offsets;  // where in out the trun data offsets are
    for (size_t at = 8; at + 8 <= box.size();) {
        const uint32_t size = u32(bytes(box) + at);
        if (size < 8 || at + size > box.size()) return box;
        const std::string type = box.substr(at + 4, 4);
        if (type != "traf") {
            out += box.substr(at, size);
            at += size;
            continue;
        }
        const size_t traf_at = out.size();
        out += box.substr(at, 8);
        const Mp4Track *track = tracks_.empty() ? nullptr : &tracks_[0];
        for (size_t c = at + 8; c + 8 <= at + size;) {
            const unsigned char *p = bytes(box) + c;
            const uint32_t n = u32(p);
            if (n < 8 || c + n > at + size) return box;
            const std::string ty = box.substr(c + 4, 4);
            if (ty == "tfhd" && n >= 16) {
                if (u32(p + 8) & 0x1) return box;  // base-data-offset-present
                for (const Mp4Track &tr : tracks_)
                    if (tr.id == u32(p + 12)) track = &tr;
                out += box.substr(c, n);
            } else if (ty == "tfdt" && n >= 16 && track != nullptr) {
                const bool v1 = p[8] == 1 && n >= 20;
                const int64_t base = static_cast<int64_t>(v1 ? u64(p + 12) : u32(p + 12));
                const int64_t moved = std::max<int64_t>(0, base + std::llround(offset_ * track->timescale));
                const uint64_t t = static_cast<uint64_t>(moved);
                if (v1 || t > 0xFFFFFFFFu) {
                    out += be32(20) + "tfdt" + be32(0x01000000) + be32(static_cast<uint32_t>(t >> 32)) + be32(static_cast<uint32_t>(t));
                } else {
                    std::string b = box.substr(c, n);
                    put32(b, 12, static_cast<uint32_t>(t));
                    out += b;
                }
            } else if (ty == "trun" && n >= 16) {
                if (u32(p + 8) & 0x1) data_offsets.push_back(out.size() + 16);
                out += box.substr(c, n);
            } else {
                out += box.substr(c, n);
            }
            c += n;
        }
        put32(out, traf_at, static_cast<uint32_t>(out.size() - traf_at));
        at += size;
    }
    const uint32_t growth = static_cast<uint32_t>(out.size() - box.size());
    put32(out, 0, static_cast<uint32_t>(out.size()));
    if (growth != 0)
        for (size_t at : data_offsets) put32(out, at, u32(bytes(out) + at) + growth);
    return out;
}

bool MseParser::parse_moof(const std::string &box, MseSegment *seg) {
    constexpr uint32_t kNotSync = 0x10000;
    double lo = std::numeric_limits<double>::infinity(), hi = -lo, dlo = lo, dhi = -lo;
    bool key = true;
    size_t header = 0;
    box_size(bytes(box), box.size(), &header);
    children(bytes(box) + header, box.size() - header, [&](const std::string &type, const unsigned char *b, size_t n) {
        if (type != "traf") return;
        Mp4Track *track = tracks_.empty() ? nullptr : &tracks_[0];
        uint32_t default_duration = track != nullptr ? track->default_duration : 0;
        uint32_t default_flags = track != nullptr ? track->default_flags : 0;
        bool first_sample = true;
        bool have_base = false;
        uint64_t base = 0;
        int64_t t = 0, first = std::numeric_limits<int64_t>::max(), last = std::numeric_limits<int64_t>::min();
        children(b, n, [&](const std::string &ty, const unsigned char *c, size_t m) {
            if (ty == "tfhd" && m >= 8) {
                const uint32_t flags = u32(c) & 0xFFFFFF;
                const uint32_t id = u32(c + 4);
                for (Mp4Track &tr : tracks_) {
                    if (tr.id == id) track = &tr;
                }
                if (track != nullptr) {
                    default_duration = track->default_duration;
                    default_flags = track->default_flags;
                }
                size_t at = 8;
                if (flags & 0x1) at += 8;
                if (flags & 0x2) at += 4;
                if ((flags & 0x8) && at + 4 <= m) default_duration = u32(c + at);
                if (flags & 0x8) at += 4;
                if (flags & 0x10) at += 4;
                if ((flags & 0x20) && at + 4 <= m) default_flags = u32(c + at);
            } else if (ty == "tfdt" && m >= 8) {
                base = c[0] == 1 && m >= 12 ? u64(c + 4) : u32(c + 4);
                have_base = true;
                t = static_cast<int64_t>(base);
            } else if (ty == "trun" && m >= 8) {
                if (!have_base && track != nullptr) {
                    t = static_cast<int64_t>(std::llround(track->next * track->timescale));
                    have_base = true;
                }
                const uint8_t version = c[0];
                const uint32_t flags = u32(c) & 0xFFFFFF;
                const uint32_t count = u32(c + 4);
                size_t at = 8;
                if (flags & 0x1) at += 4;
                uint32_t first_flags = default_flags;
                if (flags & 0x4) {
                    if (at + 4 <= m) first_flags = u32(c + at);
                    at += 4;
                }
                const size_t each = ((flags & 0x100) ? 4 : 0) + ((flags & 0x200) ? 4 : 0) + ((flags & 0x400) ? 4 : 0) +
                                    ((flags & 0x800) ? 4 : 0);
                for (uint32_t i = 0; i < count && at + each <= m; i++) {
                    uint32_t dur = default_duration;
                    int64_t cto = 0;
                    if (flags & 0x100) { dur = u32(c + at); at += 4; }
                    if (flags & 0x200) at += 4;
                    if (flags & 0x400) {
                        if (i == 0 && !(flags & 0x4)) first_flags = u32(c + at);
                        at += 4;
                    }
                    if (first_sample) {
                        if (first_flags & kNotSync) key = false;
                        if (track != nullptr) dlo = std::min(dlo, static_cast<double>(t) / track->timescale);
                        first_sample = false;
                    }
                    if (flags & 0x800) {
                        const uint32_t v = u32(c + at);
                        cto = version == 1 ? static_cast<int32_t>(v) : static_cast<int64_t>(v);
                        at += 4;
                    }
                    first = std::min(first, t + cto);
                    last = std::max(last, t + cto + static_cast<int64_t>(dur));
                    t += dur;
                }
            }
        });
        if (track == nullptr || first > last) return;
        const double ts = track->timescale;
        lo = std::min(lo, first / ts);
        hi = std::max(hi, last / ts);
        dhi = std::max(dhi, t / ts);
        track->next = t / ts;
    });
    if (!(lo <= hi)) return false;
    seg->start = lo;
    seg->end = hi;
    seg->decode = dlo;
    seg->decode_end = dhi;
    seg->key = key;
    return true;
}

bool MseParser::feed_mp4(std::vector<std::shared_ptr<MseSegment>> *out, std::string *error) {
    size_t at = 0;
    while (at < pending_.size()) {
        size_t header = 0;
        const size_t size = box_size(bytes(pending_) + at, pending_.size() - at, &header);
        if (size == SIZE_MAX) {
            *error = "invalid MP4 box";
            return false;
        }
        if (size == 0 || at + size > pending_.size()) break;  // wait for the rest
        const std::string type = box_type(bytes(pending_) + at);
        std::string box = pending_.substr(at, size);
        at += size;
        if (type == "ftyp") {
            init_ = std::move(box);
        } else if (type == "moov") {
            parse_moov(box);
            auto seg = std::make_shared<MseSegment>();
            seg->init = true;
            seg->init_serial = ++init_serial_;
            seg->bytes = init_ + box;
            init_.clear();
            out->push_back(std::move(seg));
        } else if (type == "moof") {
            if (init_serial_ == 0) {
                *error = "media segment before an initialisation segment";
                return false;
            }
            const std::string moof = shift_moof(box);
            if (!parse_moof(moof, &moof_)) {
                *error = "moof without samples";
                return false;
            }
            media_ += moof;
            have_moof_ = true;
        } else if (type == "mdat") {
            if (!have_moof_) continue;  // no fragment to go with
            media_ += box;
            auto seg = std::make_shared<MseSegment>(moof_);
            seg->init_serial = init_serial_;
            seg->bytes = std::move(media_);
            media_.clear();
            have_moof_ = false;
            out->push_back(std::move(seg));
        } else if (type == "sidx" || type == "free" || type == "skip" || type == "mfra") {
            // an index the demuxer would try to seek by, padding, or the random access box: dropped
        } else if (type == "styp" || type == "emsg" || type == "prft") {
            if (!have_moof_) media_ += box;  // goes with the next fragment
        } else if (have_moof_) {
            media_ += box;
        }
    }
    pending_.erase(0, at);
    return true;
}

bool MseParser::parse_cluster(const std::string &body, double *start, double *end) {
    uint64_t cluster_tc = 0;
    std::vector<int64_t> times;
    int64_t latest_end = std::numeric_limits<int64_t>::min();
    auto block = [&](const unsigned char *p, size_t n, int64_t duration) {
        uint64_t track = 0;
        const int tl = read_vint(p, n, &track);
        if (tl <= 0 || n < static_cast<size_t>(tl) + 3) return;
        const int64_t rel = static_cast<int16_t>(p[tl] << 8 | p[tl + 1]);
        times.push_back(rel);
        if (duration > 0) latest_end = std::max(latest_end, rel + duration);
    };
    elements(bytes(body), body.size(), [&](uint32_t id, const unsigned char *p, size_t n) {
        if (id == kTimecode) {
            cluster_tc = read_uint(p, n);
        } else if (id == kSimpleBlock) {
            block(p, n, 0);
        } else if (id == kBlockGroup) {
            const unsigned char *b = nullptr;
            size_t bn = 0;
            int64_t dur = 0;
            elements(p, n, [&](uint32_t cid, const unsigned char *c, size_t m) {
                if (cid == kBlock) { b = c; bn = m; }
                if (cid == kBlockDuration) dur = static_cast<int64_t>(read_uint(c, m));
            });
            if (b != nullptr) block(b, bn, dur);
        }
    });
    if (times.empty()) return false;
    std::sort(times.begin(), times.end());
    const double tick = timecode_scale_ / 1e9;
    // The last frame's length: the stream's DefaultDuration, else the shortest gap between frames.
    double frame = default_duration_;
    if (frame <= 0) {
        int64_t gap = std::numeric_limits<int64_t>::max();
        for (size_t i = 1; i < times.size(); i++) {
            if (times[i] > times[i - 1]) gap = std::min(gap, times[i] - times[i - 1]);
        }
        frame = gap == std::numeric_limits<int64_t>::max() ? 0 : gap * tick;
    }
    *start = (static_cast<double>(cluster_tc) + times.front()) * tick;
    *end = std::max((static_cast<double>(cluster_tc) + times.back()) * tick + frame,
                    latest_end == std::numeric_limits<int64_t>::min() ? 0.0 : (static_cast<double>(cluster_tc) + latest_end) * tick);
    return true;
}

bool MseParser::feed_webm(std::vector<std::shared_ptr<MseSegment>> *out, std::string *error) {
    size_t at = 0;
    const unsigned char *p = bytes(pending_);
    const size_t n = pending_.size();
    while (at < n) {
        uint32_t id = 0;
        uint64_t size = 0;
        const int il = read_id(p + at, n - at, &id);
        if (il < 0) {
            *error = "invalid WebM element";
            return false;
        }
        if (il == 0) break;
        const int sl = read_vint(p + at + il, n - at - il, &size);
        if (sl < 0) {
            *error = "invalid WebM element size";
            return false;
        }
        if (sl == 0) break;
        const size_t body = at + il + sl;
        if (id == kSegment) {  // only its header: its children follow at this level
            if (in_init_) winit_.append(pending_, at, body - at);
            at = body;
            continue;
        }
        size_t end = 0;
        if (size == kUnknown) {
            if (id != kCluster) {
                *error = "WebM element of unknown size";
                return false;
            }
            // A cluster of unknown size ends where the next top-level element starts.
            size_t c = body;
            bool found = false;
            while (c < n) {
                uint32_t cid = 0;
                uint64_t csize = 0;
                const int cl = read_id(p + c, n - c, &cid);
                if (cl <= 0) break;
                if (level1(cid)) {
                    found = true;
                    break;
                }
                const int csl = read_vint(p + c + cl, n - c - cl, &csize);
                if (csl <= 0 || csize == kUnknown || csize > n - c - cl - csl) break;
                c += cl + csl + static_cast<size_t>(csize);
            }
            if (!found) break;  // wait for the next element
            end = c;
        } else {
            if (size > n - body) break;  // wait for the rest
            end = body + static_cast<size_t>(size);
        }
        const std::string element = pending_.substr(at, end - at);
        const std::string content = pending_.substr(body, end - body);
        at = end;
        if (id == kEbml) {
            in_init_ = true;
            winit_ = element;
        } else if (id == kCluster) {
            if (init_serial_ == 0) {
                *error = "media segment before an initialisation segment";
                return false;
            }
            auto seg = std::make_shared<MseSegment>();
            if (!parse_cluster(content, &seg->start, &seg->end)) continue;  // no frames
            seg->decode = seg->start;
            seg->decode_end = seg->end;
            seg->init_serial = init_serial_;
            seg->bytes = element;
            out->push_back(std::move(seg));
        } else if (in_init_) {
            winit_ += element;
            if (id == kInfo) {
                elements(bytes(content), content.size(), [&](uint32_t cid, const unsigned char *c, size_t m) {
                    if (cid == kTimecodeScale) {
                        const uint64_t v = read_uint(c, m);
                        if (v > 0) timecode_scale_ = v;
                    }
                });
            } else if (id == kTracks) {
                default_duration_ = 0;
                elements(bytes(content), content.size(), [&](uint32_t cid, const unsigned char *c, size_t m) {
                    if (cid != kTrackEntry) return;
                    elements(c, m, [&](uint32_t eid, const unsigned char *e, size_t k) {
                        if (eid != kDefaultDuration) return;
                        const double d = read_uint(e, k) / 1e9;
                        if (d > 0 && (default_duration_ <= 0 || d < default_duration_)) default_duration_ = d;
                    });
                });
                auto seg = std::make_shared<MseSegment>();
                seg->init = true;
                seg->init_serial = ++init_serial_;
                seg->bytes = std::move(winit_);
                winit_.clear();
                in_init_ = false;
                out->push_back(std::move(seg));
            }
        }
        // Anything else between clusters (Cues, Tags, Void) is not needed to play.
    }
    pending_.erase(0, at);
    return true;
}

void MseBufferInfo::add(double start, double end, size_t size) {
    for (auto it = spans.begin(); it != spans.end();) {
        const double mid = (it->start + it->end) / 2;
        if (mid >= start && mid < end) {
            bytes -= it->bytes;
            it = spans.erase(it);
        } else {
            ++it;
        }
    }
    auto pos = std::lower_bound(spans.begin(), spans.end(), start, [](const Span &s, double v) { return s.start < v; });
    spans.insert(pos, Span{start, end, size});
    bytes += size;
}

void MseBufferInfo::remove(double start, double end) {
    constexpr double eps = 0.001;
    for (auto it = spans.begin(); it != spans.end();) {
        if (it->start >= start - eps && it->end <= end + eps) {
            bytes -= it->bytes;
            it = spans.erase(it);
        } else {
            ++it;
        }
    }
}

std::vector<std::pair<double, double>> MseBufferInfo::ranges() const {
    std::vector<std::pair<double, double>> out;
    for (const Span &s : spans) {
        if (!out.empty() && s.start <= out.back().second + 0.1) {
            out.back().second = std::max(out.back().second, s.end);
        } else {
            out.emplace_back(s.start, s.end);
        }
    }
    return out;
}

}  // namespace lwv
