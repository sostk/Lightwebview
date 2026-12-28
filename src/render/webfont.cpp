// SPDX-License-Identifier: MIT
#include "render/webfont.hpp"

#include <woff2/decode.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <optional>
#include <set>
#include <unordered_map>
#include <stdexcept>
#include <utility>

namespace lwv::render {
namespace {

constexpr size_t kMaxFont = 24u << 20;  // unpacked
constexpr size_t kMaxPoints = 20000;    // of one glyph

struct Bad : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Bytes read with every access checked: past the end throws Bad.
struct Span {
    const uint8_t *p = nullptr;
    size_t n = 0;

    explicit operator bool() const { return n > 0; }
    uint8_t u8(size_t o) const {
        if (o >= n) throw Bad("cut short");
        return p[o];
    }
    uint16_t u16(size_t o) const {
        if (n < 2 || o > n - 2) throw Bad("cut short");
        return static_cast<uint16_t>(p[o] << 8 | p[o + 1]);
    }
    int16_t i16(size_t o) const { return static_cast<int16_t>(u16(o)); }
    uint32_t u32(size_t o) const { return static_cast<uint32_t>(u16(o)) << 16 | u16(o + 2); }
    float f2dot14(size_t o) const { return static_cast<float>(i16(o)) / 16384; }
    Span at(size_t o) const {
        if (o > n) throw Bad("an offset past the end");
        return {p + o, n - o};
    }
    Span at(size_t o, size_t len) const {
        if (o > n || len > n - o) throw Bad("a part past the end");
        return {p + o, len};
    }
};

// --- WOFF ------------------------------------------------------------------------------------------

// zlib (RFC 1950, 1951) into exactly `size` bytes.
class Inflate {
 public:
    explicit Inflate(Span in) : in_(in) {}
    std::vector<uint8_t> run(size_t size) {
        size_ = size;
        out_.reserve(size);
        const unsigned cmf = in_.u8(0), flg = in_.u8(1);
        if ((cmf & 15) != 8 || (cmf * 256 + flg) % 31 != 0 || (flg & 32) != 0) throw Bad("not zlib");
        at_ = 2;
        for (bool last = false; !last;) {
            last = bits(1) != 0;
            switch (bits(2)) {
                case 0: stored(); break;
                case 1: codes(fixed_literals(), fixed_distances()); break;
                case 2: dynamic(); break;
                default: throw Bad("bad deflate block");
            }
        }
        if (out_.size() != size) throw Bad("a table of another size");
        return std::move(out_);
    }

 private:
    struct Codes {
        std::array<uint16_t, 16> count{};
        std::vector<uint16_t> symbol;
        explicit Codes(const std::vector<uint8_t> &lengths) {
            for (uint8_t l : lengths) ++count[l];
            count[0] = 0;
            std::array<uint16_t, 16> at{};
            for (int i = 1; i < 15; ++i) at[i + 1] = static_cast<uint16_t>(at[i] + count[i]);
            symbol.resize(lengths.size());
            for (size_t s = 0; s < lengths.size(); ++s)
                if (lengths[s] != 0) symbol[at[lengths[s]]++] = static_cast<uint16_t>(s);
        }
    };
    static const Codes &fixed_literals() {
        static const Codes c = [] {
            std::vector<uint8_t> l(288, 8);
            std::fill(l.begin() + 144, l.begin() + 256, uint8_t{9});
            std::fill(l.begin() + 256, l.begin() + 280, uint8_t{7});
            return Codes(l);
        }();
        return c;
    }
    static const Codes &fixed_distances() {
        static const Codes c(std::vector<uint8_t>(30, 5));
        return c;
    }
    unsigned bits(int want) {
        while (held_ < want) {
            hold_ |= static_cast<uint32_t>(in_.u8(at_++)) << held_;
            held_ += 8;
        }
        const unsigned v = hold_ & ((1u << want) - 1);
        hold_ >>= want;
        held_ -= want;
        return v;
    }
    int decode(const Codes &c) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len < 16; ++len) {
            code |= static_cast<int>(bits(1));
            const int count = c.count[len];
            if (code - count < first) return c.symbol.at(static_cast<size_t>(index + code - first));
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        throw Bad("bad deflate code");
    }
    void put(uint8_t b) {
        if (out_.size() >= size_) throw Bad("a table of another size");
        out_.push_back(b);
    }
    void stored() {
        hold_ = 0;
        held_ = 0;
        const unsigned len = in_.u8(at_) | in_.u8(at_ + 1) << 8;
        at_ += 4;
        const Span s = in_.at(at_, len);
        for (size_t i = 0; i < len; ++i) put(s.p[i]);
        at_ += len;
    }
    void codes(const Codes &literals, const Codes &distances) {
        static constexpr uint16_t kLen[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static constexpr uint8_t kLenBits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static constexpr uint16_t kDist[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        static constexpr uint8_t kDistBits[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
        for (;;) {
            int s = decode(literals);
            if (s < 256) {
                put(static_cast<uint8_t>(s));
                continue;
            }
            if (s == 256) return;
            s -= 257;
            if (s >= 29) throw Bad("bad deflate length");
            const size_t len = kLen[s] + bits(kLenBits[s]);
            const int d = decode(distances);
            if (d >= 30) throw Bad("bad deflate distance");
            const size_t dist = kDist[d] + bits(kDistBits[d]);
            if (dist > out_.size()) throw Bad("bad deflate distance");
            for (size_t i = 0; i < len; ++i) put(out_[out_.size() - dist]);
        }
    }
    void dynamic() {
        static constexpr uint8_t kOrder[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        const size_t literals = bits(5) + 257, distances = bits(5) + 1, n = bits(4) + 4;
        std::vector<uint8_t> l(19);
        for (size_t i = 0; i < n; ++i) l[kOrder[i]] = static_cast<uint8_t>(bits(3));
        const Codes lengths(l);
        l.clear();
        while (l.size() < literals + distances) {
            const int s = decode(lengths);
            if (s < 16) {
                l.push_back(static_cast<uint8_t>(s));
                continue;
            }
            if (s == 16 && l.empty()) throw Bad("bad deflate lengths");
            const uint8_t v = s == 16 ? l.back() : uint8_t{0};
            const size_t times = s == 16 ? 3 + bits(2) : s == 17 ? 3 + bits(3) : 11 + bits(7);
            l.insert(l.end(), times, v);
        }
        if (l.size() != literals + distances) throw Bad("bad deflate lengths");
        const auto split = l.begin() + static_cast<std::ptrdiff_t>(literals);
        codes(Codes({l.begin(), split}), Codes({split, l.end()}));
    }

    Span in_;
    size_t at_ = 0, size_ = 0;
    uint32_t hold_ = 0;
    int held_ = 0;
    std::vector<uint8_t> out_;
};

void put16(std::vector<uint8_t> &out, unsigned v) {
    out.push_back(static_cast<uint8_t>(v >> 8));
    out.push_back(static_cast<uint8_t>(v));
}
void put32(std::vector<uint8_t> &out, uint32_t v) {
    put16(out, v >> 16);
    put16(out, v & 0xFFFF);
}
constexpr uint32_t tag(const char (&t)[5]) {
    return static_cast<uint32_t>(static_cast<uint8_t>(t[0])) << 24 | static_cast<uint32_t>(static_cast<uint8_t>(t[1])) << 16 |
           static_cast<uint32_t>(static_cast<uint8_t>(t[2])) << 8 | static_cast<uint8_t>(t[3]);
}

std::vector<uint8_t> write_sfnt(const std::map<uint32_t, std::vector<uint8_t>> &tables, uint32_t flavour) {
    std::vector<uint8_t> out;
    const auto n = static_cast<unsigned>(tables.size());
    unsigned range = 1, log = 0;
    while (range * 2 <= n) range *= 2, ++log;
    put32(out, flavour);
    put16(out, n);
    put16(out, range * 16);
    put16(out, log);
    put16(out, n * 16 - range * 16);
    size_t at = 12 + n * 16;
    for (const auto &[t, d] : tables) {
        put32(out, t);
        put32(out, 0);  // no checksums: nobody of ours reads them
        put32(out, static_cast<uint32_t>(at));
        put32(out, static_cast<uint32_t>(d.size()));
        at += (d.size() + 3) & ~size_t{3};
    }
    for (const auto &[t, d] : tables) {
        (void)t;
        out.insert(out.end(), d.begin(), d.end());
        out.resize((out.size() + 3) & ~size_t{3});
    }
    return out;
}

std::vector<uint8_t> unpack_woff(Span f) {
    const unsigned n = f.u16(12);
    std::map<uint32_t, std::vector<uint8_t>> tables;
    size_t total = 0;
    for (unsigned i = 0; i < n; ++i) {
        const size_t rec = 44 + i * 20;
        const uint32_t t = f.u32(rec), packed = f.u32(rec + 8), size = f.u32(rec + 12);
        const Span d = f.at(f.u32(rec + 4), packed);
        total += size;
        if (total > kMaxFont || packed > size) throw Bad("WOFF tables of wrong sizes");
        tables[t] = packed == size ? std::vector<uint8_t>(d.p, d.p + d.n) : Inflate(d).run(size);
    }
    return write_sfnt(tables, f.u32(4));
}

// --- glyphs ----------------------------------------------------------------------------------------

struct Point {
    float x = 0, y = 0;
    bool on = false;
};
struct Outline {
    std::vector<Point> points;
    std::vector<size_t> ends;  // past the last point of each contour
};

struct Table {
    std::map<uint32_t, Span> all;
    Span get(uint32_t t) const {
        auto it = all.find(t);
        return it != all.end() ? it->second : Span{};
    }
    Span need(uint32_t t) const {
        const Span s = get(t);
        if (!s) throw Bad("a table is missing");
        return s;
    }
};

// Where a weight and an optical size are on each axis of a variable font (the others at their defaults), from -1 to 1.
std::vector<float> axis_position(const Table &t, float weight, float size_shown, FontTraits *traits_found) {
    const Span fvar = t.get(tag("fvar"));
    if (!fvar) return {};
    const size_t axes = fvar.u16(4), n = fvar.u16(8), size = fvar.u16(10);
    if (n == 0 || n > 64 || size < 20) return {};
    std::vector<float> at(n);
    bool any = false;
    for (size_t i = 0; i < n; ++i) {
        const Span a = fvar.at(axes + i * size, 20);
        const bool sized = a.u32(0) == tag("opsz");
        if (a.u32(0) != tag("wght") && !sized) continue;
        auto fixed = [&](size_t o) { return static_cast<float>(static_cast<int32_t>(a.u32(o))) / 65536; };
        const float lo = fixed(4), mid = fixed(8), hi = fixed(12), v = std::clamp(!sized ? weight : size_shown > 0 ? size_shown : mid, std::min(lo, hi), std::max(lo, hi));
        at[i] = v < mid && mid > lo ? (v - mid) / (mid - lo) : v > mid && hi > mid ? (v - mid) / (hi - mid) : 0;
        any = true;
        if (traits_found != nullptr && !sized) traits_found->weight = true;
        if (traits_found != nullptr && sized && hi > lo) traits_found->size_low = std::max(1.0f, lo), traits_found->size_high = hi;
    }
    if (!any) return {};
    if (const Span avar = t.get(tag("avar")); avar && avar.u16(6) == n) {
        size_t o = 8;
        for (size_t i = 0; i < n; ++i) {
            const size_t pairs = avar.u16(o);
            o += 2;
            const float v = at[i];
            for (size_t k = 0; k + 1 < pairs; ++k) {
                const float f0 = avar.f2dot14(o + k * 4), t0 = avar.f2dot14(o + k * 4 + 2);
                const float f1 = avar.f2dot14(o + k * 4 + 4), t1 = avar.f2dot14(o + k * 4 + 6);
                if (v < f0 || v > f1 || f1 <= f0) continue;
                at[i] = t0 + (t1 - t0) * (v - f0) / (f1 - f0);
                break;
            }
            o += pairs * 4;
        }
    }
    return at;
}

// The moves of a glyph's points (its own, or a composite's parts, then four for its edges) at an axis position.
class Variations {
 public:
    Variations(Span gvar, std::vector<float> at) : gvar_(gvar), at_(std::move(at)) {
        if (!gvar_ || at_.empty() || std::all_of(at_.begin(), at_.end(), [](float v) { return v == 0; }) || gvar_.u16(4) != at_.size()) gvar_ = {};
    }
    explicit operator bool() const { return static_cast<bool>(gvar_); }

    // points: with the four; ends: of the contours, for the points in between those that are moved.
    std::vector<Point> moves(size_t glyph, const std::vector<Point> &points, const std::vector<size_t> &ends) const {
        std::vector<Point> sum(points.size());
        if (!gvar_ || glyph >= gvar_.u16(12)) return sum;
        const bool wide = (gvar_.u16(14) & 1) != 0;
        auto offset = [&](size_t i) { return wide ? size_t{gvar_.u32(20 + i * 4)} : size_t{gvar_.u16(20 + i * 2)} * 2; };
        const size_t from = offset(glyph), to = offset(glyph + 1);
        if (to <= from) return sum;
        const Span d = gvar_.at(gvar_.u32(16)).at(from, to - from), shared = gvar_.at(gvar_.u32(8));
        const size_t axes = at_.size(), count = d.u16(0) & 0x0FFF;
        size_t head = 4, data = d.u16(2);
        std::vector<size_t> common;
        if ((d.u16(0) & 0x8000) != 0) common = read_points(d, data, points.size());
        for (size_t k = 0; k < count; ++k) {
            const size_t size = d.u16(head), index = d.u16(head + 2);
            head += 4;
            Span peak;
            if ((index & 0x8000) != 0) {
                peak = d.at(head, axes * 2);
                head += axes * 2;
            } else {
                peak = shared.at((index & 0x0FFF) * axes * 2, axes * 2);
            }
            Span start, end;
            if ((index & 0x4000) != 0) {
                start = d.at(head, axes * 2);
                end = d.at(head + axes * 2, axes * 2);
                head += axes * 4;
            }
            float scale = 1;
            for (size_t a = 0; a < axes && scale != 0; ++a) {
                const float p = peak.f2dot14(a * 2), v = at_[a];
                if (p == 0) continue;
                const float lo = start ? start.f2dot14(a * 2) : std::min(p, 0.0f), hi = end ? end.f2dot14(a * 2) : std::max(p, 0.0f);
                if (v == p) continue;
                if (v <= lo || v >= hi) scale = 0;
                else scale *= v < p ? (v - lo) / (p - lo) : (hi - v) / (hi - p);
            }
            const size_t next = data + size;
            if (scale != 0) {
                size_t o = data;
                const std::vector<size_t> own = (index & 0x2000) != 0 ? read_points(d, o, points.size()) : common;
                add(sum, points, ends, own, d, o, scale);
            }
            data = next;
        }
        return sum;
    }

 private:
    // Empty: all of them.
    static std::vector<size_t> read_points(Span d, size_t &o, size_t most) {
        size_t n = d.u8(o++);
        if ((n & 0x80) != 0) n = (n & 0x7F) << 8 | d.u8(o++);
        std::vector<size_t> out;
        size_t at = 0;
        while (out.size() < n) {
            const unsigned c = d.u8(o++);
            for (unsigned i = 0; i <= (c & 0x7F) && out.size() < n; ++i) {
                at += (c & 0x80) != 0 ? d.u16(o) : d.u8(o);
                o += (c & 0x80) != 0 ? 2 : 1;
                if (at >= most) throw Bad("a variation of a point there is not");
                out.push_back(at);
            }
        }
        return out;
    }
    static std::vector<float> read_deltas(Span d, size_t &o, size_t n) {
        std::vector<float> out;
        out.reserve(n);
        while (out.size() < n) {
            const unsigned c = d.u8(o++);
            for (unsigned i = 0; i <= (c & 0x3F) && out.size() < n; ++i) {
                if ((c & 0x80) != 0) {
                    out.push_back(0);
                } else if ((c & 0x40) != 0) {
                    out.push_back(d.i16(o));
                    o += 2;
                } else {
                    out.push_back(static_cast<int8_t>(d.u8(o++)));
                }
            }
        }
        return out;
    }
    static void add(std::vector<Point> &sum, const std::vector<Point> &points, const std::vector<size_t> &ends, const std::vector<size_t> &which,
                    Span d, size_t o, float scale) {
        const size_t n = which.empty() ? points.size() : which.size();
        const auto dx = read_deltas(d, o, n), dy = read_deltas(d, o, n);
        if (which.empty()) {
            for (size_t i = 0; i < n; ++i) sum[i].x += dx[i] * scale, sum[i].y += dy[i] * scale;
            return;
        }
        std::vector<Point> move(points.size());  // on: named
        for (size_t i = 0; i < n; ++i) move[which[i]] = {dx[i], dy[i], true};
        // The others of a contour move with the named ones before and after them.
        size_t first = 0;
        for (size_t end : ends) {
            std::vector<size_t> named;
            for (size_t i = first; i < end; ++i)
                if (move[i].on) named.push_back(i);
            for (size_t k = 0; k < named.size(); ++k) {
                const size_t a = named[k], b = named[(k + 1) % named.size()];
                for (size_t i = a + 1 < end ? a + 1 : first; i != b; i = i + 1 < end ? i + 1 : first) {
                    if (i == a) break;
                    move[i].x = between(points[i].x, points[a].x, points[b].x, move[a].x, move[b].x);
                    move[i].y = between(points[i].y, points[a].y, points[b].y, move[a].y, move[b].y);
                }
            }
            first = end;
        }
        for (size_t i = 0; i < sum.size(); ++i) sum[i].x += move[i].x * scale, sum[i].y += move[i].y * scale;
    }
    static float between(float v, float a, float b, float da, float db) {
        if (a == b) return da == db ? da : 0;
        if (a > b) std::swap(a, b), std::swap(da, db);
        return v <= a ? da : v >= b ? db : da + (db - da) * (v - a) / (b - a);
    }

    Span gvar_;
    std::vector<float> at_;
};

class Glyphs {
 public:
    virtual ~Glyphs() = default;
    // The outline, and its width when that is not the font's hmtx one (variations).
    virtual Outline outline(size_t glyph, float *width) = 0;
};

class TrueTypeGlyphs : public Glyphs {
 public:
    TrueTypeGlyphs(const Table &t, size_t count, bool long_loca, std::vector<float> at, const std::vector<std::pair<float, float>> &metrics)
        : glyf_(t.get(tag("glyf"))), loca_(t.need(tag("loca"))), count_(count), long_(long_loca), vary_(t.get(tag("gvar")), std::move(at)), metrics_(metrics) {}

    Outline outline(size_t glyph, float *width) override {
        budget_ = 64;
        return read(glyph, width, 0);
    }

 private:
    Outline read(size_t glyph, float *width, int depth) {
        if (glyph >= count_ || depth > 6 || --budget_ < 0) return {};
        const size_t from = long_ ? loca_.u32(glyph * 4) : loca_.u16(glyph * 2) * size_t{2};
        const size_t to = long_ ? loca_.u32(glyph * 4 + 4) : loca_.u16(glyph * 2 + 2) * size_t{2};
        const auto [advance, bearing] = metrics_[glyph];
        Outline out;
        if (to <= from) {
            if (vary_ && width != nullptr) {
                const std::vector<Point> edges{{0, 0, true}, {advance, 0, true}, {0, 0, true}, {0, 0, true}};
                const auto m = vary_.moves(glyph, edges, {});
                *width = advance + m[1].x - m[0].x;
            }
            return out;
        }
        const Span g = glyf_.at(from, to - from);
        const int contours = g.i16(0);
        const float left = g.i16(2) - bearing;  // where the pen starts
        struct Part {
            size_t glyph;
            float a, b, c, d;
            bool matched;
            size_t p1, p2;
        };
        std::vector<Part> parts;
        if (contours >= 0) {
            size_t o = 10, last = 0;
            for (int i = 0; i < contours; ++i, o += 2) {
                const size_t end = size_t{g.u16(o)} + 1;
                if (end < last || end > kMaxPoints) throw Bad("bad contours");
                out.ends.push_back(last = end);
            }
            const size_t n = last;
            o += size_t{2} + g.u16(o);
            std::vector<uint8_t> flags;
            while (flags.size() < n) {
                const uint8_t f = g.u8(o++);
                size_t times = (f & 8) != 0 ? size_t{1} + g.u8(o++) : 1;
                for (; times > 0 && flags.size() < n; --times) flags.push_back(f);
            }
            out.points.resize(n);
            float v = 0;
            for (size_t i = 0; i < n; ++i) {
                if ((flags[i] & 2) != 0) v += static_cast<float>(g.u8(o++)) * ((flags[i] & 16) != 0 ? 1 : -1);
                else if ((flags[i] & 16) == 0) v += g.i16(o), o += 2;
                out.points[i].x = v;
                out.points[i].on = (flags[i] & 1) != 0;
            }
            v = 0;
            for (size_t i = 0; i < n; ++i) {
                if ((flags[i] & 4) != 0) v += static_cast<float>(g.u8(o++)) * ((flags[i] & 32) != 0 ? 1 : -1);
                else if ((flags[i] & 32) == 0) v += g.i16(o), o += 2;
                out.points[i].y = v;
            }
        } else {
            size_t o = 10;
            for (unsigned flags = 0x20; (flags & 0x20) != 0;) {
                if (parts.size() >= 64) throw Bad("a glyph of too many parts");
                flags = g.u16(o);
                Part p{g.u16(o + 2), 1, 0, 0, 1, (flags & 2) == 0, 0, 0};
                o += 4;
                Point at{0, 0, true};
                if ((flags & 1) != 0) {
                    if (p.matched) p.p1 = g.u16(o), p.p2 = g.u16(o + 2);
                    else at.x = g.i16(o), at.y = g.i16(o + 2);
                    o += 4;
                } else {
                    if (p.matched) p.p1 = g.u8(o), p.p2 = g.u8(o + 1);
                    else at.x = static_cast<int8_t>(g.u8(o)), at.y = static_cast<int8_t>(g.u8(o + 1));
                    o += 2;
                }
                if ((flags & 8) != 0) {
                    p.a = p.d = g.f2dot14(o);
                    o += 2;
                } else if ((flags & 0x40) != 0) {
                    p.a = g.f2dot14(o);
                    p.d = g.f2dot14(o + 2);
                    o += 4;
                } else if ((flags & 0x80) != 0) {
                    p.a = g.f2dot14(o);
                    p.b = g.f2dot14(o + 2);
                    p.c = g.f2dot14(o + 4);
                    p.d = g.f2dot14(o + 6);
                    o += 8;
                }
                if ((flags & 0x800) != 0) at.x *= std::hypot(p.a, p.b), at.y *= std::hypot(p.c, p.d);
                parts.push_back(p);
                out.points.push_back(at);  // for now: where each part goes
            }
        }
        float start = left, end = left + advance;
        if (vary_) {
            auto all = out.points;
            for (const Point &p : {Point{start, 0, true}, Point{end, 0, true}, Point{0, 0, true}, Point{0, 0, true}}) all.push_back(p);
            const auto m = vary_.moves(glyph, all, out.ends);
            for (size_t i = 0; i < out.points.size(); ++i) out.points[i].x += m[i].x, out.points[i].y += m[i].y;
            start += m[out.points.size()].x;
            end += m[out.points.size() + 1].x;
            if (width != nullptr) *width = end - start;
        }
        if (!parts.empty()) {
            Outline whole;
            for (size_t i = 0; i < parts.size(); ++i) {
                const Part &p = parts[i];
                Outline in = read(p.glyph, nullptr, depth + 1);
                for (Point &q : in.points) q = {q.x * p.a + q.y * p.c, q.x * p.b + q.y * p.d, q.on};
                Point at = out.points[i];
                if (p.matched) at = p.p1 < whole.points.size() && p.p2 < in.points.size() ? Point{whole.points[p.p1].x - in.points[p.p2].x, whole.points[p.p1].y - in.points[p.p2].y, true} : Point{};
                for (Point &q : in.points) q.x += at.x, q.y += at.y;
                if (whole.points.size() + in.points.size() > kMaxPoints) throw Bad("a glyph of too many points");
                for (size_t e : in.ends) whole.ends.push_back(whole.points.size() + e);
                whole.points.insert(whole.points.end(), in.points.begin(), in.points.end());
            }
            out = std::move(whole);
        }
        if (depth == 0 && start != 0)
            for (Point &q : out.points) q.x -= start;
        return out;
    }

    Span glyf_, loca_;
    size_t count_;
    bool long_;
    Variations vary_;
    const std::vector<std::pair<float, float>> &metrics_;
    int budget_ = 0;
};

// OpenType's CFF outlines (Type 2 charstrings): cubic curves, made into quadratic ones.
class CffGlyphs : public Glyphs {
 public:
    CffGlyphs(Span cff, float upem) : cff_(cff), tolerance_(upem / 2000) {
        size_t o = cff_.u8(2);
        index(o);  // names
        const auto tops = index(o);
        index(o);  // strings
        global_ = index(o);
        if (tops.empty()) throw Bad("CFF without a font");
        const auto top = dict(tops[0]);
        glyphs_ = index_at(number(top, 17));
        const size_t select = number(top, 1237), array = number(top, 1236);
        if (array != 0) {
            for (const Span &f : index_at(array)) locals_.push_back(subrs(dict(f)));
            select_.resize(glyphs_.size());
            if (select != 0 && cff_.u8(select) == 0) {
                for (size_t i = 0; i < select_.size(); ++i) select_[i] = cff_.u8(select + 1 + i);
            } else if (select != 0 && cff_.u8(select) == 3) {
                const size_t n = cff_.u16(select + 1);
                for (size_t i = 0; i < n; ++i) {
                    const size_t from = cff_.u16(select + 3 + i * 3), to = cff_.u16(select + 6 + i * 3);
                    for (size_t g = from; g < to && g < select_.size(); ++g) select_[g] = cff_.u8(select + 5 + i * 3);
                }
            }
        } else {
            locals_.push_back(subrs(top));
        }
    }
    Outline outline(size_t glyph, float *) override {
        if (glyph >= glyphs_.size()) return {};
        const size_t f = select_.empty() ? 0 : select_[glyph];
        Run r{*this, f < locals_.size() ? locals_[f] : none_, {}, {}, 0, 0, 0, false, false, 0};
        r.go(glyphs_[glyph], 0);
        r.close();
        return std::move(r.out);
    }

 private:
    using Dict = std::map<int, std::vector<double>>;

    std::vector<Span> index(size_t &o) const {
        const size_t n = cff_.u16(o);
        o += 2;
        std::vector<Span> out;
        if (n == 0) return out;
        const size_t size = cff_.u8(o);
        if (size < 1 || size > 4) throw Bad("bad CFF index");
        auto offset = [&](size_t i) {
            size_t v = 0;
            for (size_t k = 0; k < size; ++k) v = v << 8 | cff_.u8(o + 1 + i * size + k);
            return v;
        };
        const Span data = cff_.at(o + 1 + (n + 1) * size - 1);
        out.reserve(n);
        size_t from = offset(0);
        for (size_t i = 0; i < n; ++i) {
            const size_t to = offset(i + 1);
            if (to < from) throw Bad("bad CFF index");
            out.push_back(data.at(from, to - from));
            from = to;
        }
        o += 1 + (n + 1) * size - 1 + from;
        return out;
    }
    std::vector<Span> index_at(size_t o) const {
        size_t at = o;
        return at == 0 ? std::vector<Span>() : index(at);
    }
    static Dict dict(Span s) {
        Dict out;
        std::vector<double> stack;
        for (size_t o = 0; o < s.n;) {
            const int b = s.u8(o++);
            if (b <= 21) {
                const int op = b == 12 ? 1200 + s.u8(o++) : b;
                out[op] = std::exchange(stack, {});
            } else if (b == 28) {
                stack.push_back(s.i16(o));
                o += 2;
            } else if (b == 29) {
                stack.push_back(static_cast<int32_t>(s.u32(o)));
                o += 4;
            } else if (b == 30) {  // a real number: none of those read here is one
                while ((s.u8(o) & 15) != 15 && (s.u8(o) >> 4) != 15) ++o;
                ++o;
                stack.push_back(0);
            } else if (b >= 32 && b <= 246) {
                stack.push_back(b - 139);
            } else if (b >= 247 && b <= 250) {
                stack.push_back((b - 247) * 256 + s.u8(o++) + 108);
            } else if (b >= 251 && b <= 254) {
                stack.push_back(-(b - 251) * 256 - s.u8(o++) - 108);
            }
        }
        return out;
    }
    static size_t number(const Dict &d, int op, size_t i = 0) {
        auto it = d.find(op);
        return it != d.end() && i < it->second.size() && it->second[i] > 0 ? static_cast<size_t>(it->second[i]) : 0;
    }
    std::vector<Span> subrs(const Dict &d) const {
        const size_t size = number(d, 18, 0), at = number(d, 18, 1);
        if (size == 0) return {};
        const size_t own = number(dict(cff_.at(at, size)), 19);
        return own != 0 ? index_at(at + own) : std::vector<Span>();
    }

    struct Run {
        const CffGlyphs &font;
        const std::vector<Span> &local;
        Outline out;
        std::vector<float> s;
        float x, y;
        size_t hints;
        bool open, done;
        size_t steps;

        void point(bool on) {
            if (out.points.size() >= kMaxPoints) throw Bad("a glyph of too many points");
            out.points.push_back({x, y, on});
        }
        void close() {
            if (open) out.ends.push_back(out.points.size());
            open = false;
        }
        void move(float dx, float dy) {
            close();
            x += dx;
            y += dy;
            open = true;
            point(true);
        }
        void line(float dx, float dy) {
            x += dx;
            y += dy;
            point(true);
        }
        void curve(float ax, float ay, float bx, float by, float cx, float cy) {
            const float x0 = x, y0 = y, x1 = x0 + ax, y1 = y0 + ay, x2 = x1 + bx, y2 = y1 + by, x3 = x2 + cx, y3 = y2 + cy;
            const float off = std::hypot(x3 - 3 * x2 + 3 * x1 - x0, y3 - 3 * y2 + 3 * y1 - y0) * 0.0481f;  // sqrt(3)/36
            const int n = std::clamp(static_cast<int>(std::ceil(std::cbrt(off / font.tolerance_))), 1, 8);
            auto at = [&](float t, float a, float b, float c, float d) {
                const float u = 1 - t;
                return u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c + t * t * t * d;
            };
            auto slope = [&](float t, float a, float b, float c, float d) {
                const float u = 1 - t;
                return 3 * (u * u * (b - a) + 2 * u * t * (c - b) + t * t * (d - c));
            };
            for (int i = 0; i < n; ++i) {
                const float t0 = static_cast<float>(i) / n, t1 = static_cast<float>(i + 1) / n, h = (t1 - t0) / 4;
                const float ex = at(t1, x0, x1, x2, x3), ey = at(t1, y0, y1, y2, y3);
                // Its two cubic control points put together: half way between what each end asks for.
                const float mx = (at(t0, x0, x1, x2, x3) + ex) / 2 + h * (slope(t0, x0, x1, x2, x3) - slope(t1, x0, x1, x2, x3));
                const float my = (at(t0, y0, y1, y2, y3) + ey) / 2 + h * (slope(t0, y0, y1, y2, y3) - slope(t1, y0, y1, y2, y3));
                x = mx;
                y = my;
                point(false);
                x = ex;
                y = ey;
                point(true);
            }
            x = x3;
            y = y3;
        }
        float a(size_t i) const { return i < s.size() ? s[i] : 0; }
        void call(const std::vector<Span> &subrs, int depth) {
            if (s.empty()) return;
            const int bias = subrs.size() < 1240 ? 107 : subrs.size() < 33900 ? 1131 : 32768;
            const int i = static_cast<int>(s.back()) + bias;
            s.pop_back();
            if (i >= 0 && static_cast<size_t>(i) < subrs.size()) go(subrs[static_cast<size_t>(i)], depth + 1);
        }
        void go(Span c, int depth) {
            if (depth > 10) return;
            for (size_t o = 0; o < c.n && !done;) {
                if (++steps > 200000) throw Bad("a glyph without an end");
                const int b = c.u8(o++);
                if (b >= 32 || b == 28) {
                    float v;
                    if (b == 28) v = c.i16(o), o += 2;
                    else if (b <= 246) v = static_cast<float>(b - 139);
                    else if (b <= 250) v = static_cast<float>((b - 247) * 256 + c.u8(o++) + 108);
                    else if (b <= 254) v = static_cast<float>(-(b - 251) * 256 - c.u8(o++) - 108);
                    else v = static_cast<float>(static_cast<int32_t>(c.u32(o))) / 65536, o += 4;
                    if (s.size() < 513) s.push_back(v);
                    continue;
                }
                const size_t n = s.size();
                switch (b) {
                    case 1: case 3: case 18: case 23:  // stems: hints
                        hints += n / 2;
                        break;
                    case 19: case 20:  // hintmask, cntrmask
                        hints += n / 2;
                        o += (hints + 7) / 8;
                        break;
                    case 21: move(a(n - 2), a(n - 1)); break;  // the first may have a width before it
                    case 22: move(a(n - 1), 0); break;
                    case 4: move(0, a(n - 1)); break;
                    case 5:
                        for (size_t i = 0; i + 1 < n; i += 2) line(s[i], s[i + 1]);
                        break;
                    case 6: case 7:
                        for (size_t i = 0; i < n; ++i) ((b == 6) == (i % 2 == 0)) ? line(s[i], 0) : line(0, s[i]);
                        break;
                    case 8:
                        for (size_t i = 0; i + 5 < n; i += 6) curve(s[i], s[i + 1], s[i + 2], s[i + 3], s[i + 4], s[i + 5]);
                        break;
                    case 24: {
                        size_t i = 0;
                        for (; i + 7 < n; i += 6) curve(s[i], s[i + 1], s[i + 2], s[i + 3], s[i + 4], s[i + 5]);
                        line(a(i), a(i + 1));
                        break;
                    }
                    case 25: {
                        size_t i = 0;
                        for (; i + 7 < n; i += 2) line(s[i], s[i + 1]);
                        curve(a(i), a(i + 1), a(i + 2), a(i + 3), a(i + 4), a(i + 5));
                        break;
                    }
                    case 26: case 27: {  // vvcurveto, hhcurveto
                        size_t i = n % 4 != 0 ? 1 : 0;
                        float extra = i != 0 ? s[0] : 0;
                        for (; i + 3 < n; i += 4) {
                            if (b == 26) curve(extra, s[i], s[i + 1], s[i + 2], 0, s[i + 3]);
                            else curve(s[i], extra, s[i + 1], s[i + 2], s[i + 3], 0);
                            extra = 0;
                        }
                        break;
                    }
                    case 30: case 31: {  // vhcurveto, hvcurveto
                        bool across = b == 31;
                        for (size_t i = 0; i + 3 < n; i += 4, across = !across) {
                            const float last = n - i == 5 ? s[i + 4] : 0;
                            if (across) curve(s[i], 0, s[i + 1], s[i + 2], last, s[i + 3]);
                            else curve(0, s[i], s[i + 1], s[i + 2], s[i + 3], last);
                        }
                        break;
                    }
                    case 10: call(local, depth); continue;
                    case 29: call(font.global_, depth); continue;
                    case 11: return;
                    case 14: done = true; break;
                    case 12:
                        switch (c.u8(o++)) {
                            case 34:  // hflex
                                curve(a(0), 0, a(1), a(2), a(3), 0);
                                curve(a(4), 0, a(5), -a(2), a(6), 0);
                                break;
                            case 35:  // flex
                                curve(a(0), a(1), a(2), a(3), a(4), a(5));
                                curve(a(6), a(7), a(8), a(9), a(10), a(11));
                                break;
                            case 36:  // hflex1
                                curve(a(0), a(1), a(2), a(3), a(4), 0);
                                curve(a(5), 0, a(6), a(7), a(8), -(a(1) + a(3) + a(7)));
                                break;
                            case 37: {  // flex1
                                const float dx = a(0) + a(2) + a(4) + a(6) + a(8), dy = a(1) + a(3) + a(5) + a(7) + a(9);
                                curve(a(0), a(1), a(2), a(3), a(4), a(5));
                                if (std::abs(dx) > std::abs(dy)) curve(a(6), a(7), a(8), a(9), a(10), -dy);
                                else curve(a(6), a(7), a(8), a(9), -dx, a(10));
                                break;
                            }
                            default: break;  // arithmetic: no font uses it
                        }
                        break;
                    default: break;
                }
                s.clear();
            }
        }
    };

    Span cff_;
    float tolerance_;
    std::vector<Span> global_, glyphs_, none_;
    std::vector<std::vector<Span>> locals_;
    std::vector<uint8_t> select_;
};

// --- characters ------------------------------------------------------------------------------------

std::map<uint32_t, uint16_t> read_cmap(Span cmap, size_t glyphs) {
    Span best;
    int rank = -1;
    const size_t n = cmap.u16(2);
    bool symbol = false;
    for (size_t i = 0; i < n; ++i) {
        const unsigned platform = cmap.u16(4 + i * 8), encoding = cmap.u16(6 + i * 8);
        const Span t = cmap.at(cmap.u32(8 + i * 8));
        const unsigned format = t.u16(0);
        if (format != 0 && format != 4 && format != 6 && format != 12) continue;
        const int r = platform == 3 && encoding == 10 ? 5 : platform == 0 && format == 12 ? 4 : platform == 3 && encoding == 1 ? 3 : platform == 0 ? 2 : platform == 3 && encoding == 0 ? 1 : platform == 1 ? 0 : -1;
        if (r > rank) rank = r, best = t, symbol = r == 1;
    }
    std::map<uint32_t, uint16_t> out;
    if (rank < 0) return out;
    auto put = [&](uint32_t c, size_t g) {
        if (g == 0 || g >= glyphs || c > 0x10FFFF) return;
        out[c] = static_cast<uint16_t>(g);
        if (symbol && c >= 0xF000 && c <= 0xF0FF) out[c - 0xF000] = static_cast<uint16_t>(g);
    };
    switch (best.u16(0)) {
        case 0:
            for (uint32_t c = 0; c < 256; ++c) put(c, best.u8(6 + c));
            break;
        case 6: {
            const uint32_t first = best.u16(6), count = best.u16(8);
            for (uint32_t i = 0; i < count; ++i) put(first + i, best.u16(10 + i * 2));
            break;
        }
        case 4: {
            const size_t segments = best.u16(6) / 2, ends = 14, starts = ends + segments * 2 + 2, deltas = starts + segments * 2, ranges = deltas + segments * 2;
            for (size_t i = 0; i < segments; ++i) {
                const uint32_t from = best.u16(starts + i * 2), to = best.u16(ends + i * 2), delta = best.u16(deltas + i * 2), range = best.u16(ranges + i * 2);
                for (uint32_t c = from; c <= to && c != 0xFFFF; ++c) {
                    size_t g = c;
                    if (range != 0) {
                        const size_t at = ranges + i * 2 + range + (c - from) * 2;
                        if (at + 2 > best.n) break;
                        g = best.u16(at);
                        if (g == 0) continue;
                    }
                    put(c, (g + delta) & 0xFFFF);
                }
            }
            break;
        }
        case 12: {
            const size_t groups = best.u32(12);
            if (groups > best.n / 12) throw Bad("bad character map");
            for (size_t i = 0; i < groups; ++i) {
                const uint32_t from = best.u32(16 + i * 12), to = best.u32(20 + i * 12), g = best.u32(24 + i * 12);
                for (uint32_t c = from; c <= to && c - from < glyphs; ++c) put(c, size_t{g} + (c - from));
            }
            break;
        }
        default: break;
    }
    return out;
}

// --- layout tables ------------------------------------------------------------------------------------

// The lookups of some features of GPOS or GSUB, whatever the script.
std::vector<size_t> lookups(Span table, std::initializer_list<uint32_t> of) {
    std::set<size_t> all;
    const Span features = table.at(table.u16(6));
    for (size_t i = 0, n = features.u16(0); i < n; ++i) {
        if (std::find(of.begin(), of.end(), features.u32(2 + i * 6)) == of.end()) continue;
        const Span f = features.at(features.u16(6 + i * 6));
        for (size_t k = 0, m = f.u16(2); k < m; ++k) all.insert(f.u16(4 + k * 2));
    }
    return {all.begin(), all.end()};
}
// Each subtable of a lookup, with its type; extension: the type that stands for one somewhere else.
template <class Fn>
void subtables(Span table, size_t index, unsigned extension, Fn fn) {
    const Span list = table.at(table.u16(8));
    if (index >= list.u16(0)) return;
    const Span lookup = list.at(list.u16(2 + index * 2));
    for (size_t i = 0, n = std::min<size_t>(lookup.u16(4), 1000); i < n; ++i) {
        const Span s = lookup.at(lookup.u16(6 + i * 2));
        if (lookup.u16(0) == extension) fn(s.u16(2), s.at(s.u32(4)));
        else fn(lookup.u16(0), s);
    }
}
int covered(Span coverage, size_t glyph) {
    const size_t n = coverage.u16(2);
    const bool ranges = coverage.u16(0) == 2;
    size_t lo = 0, hi = n;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2, o = 4 + mid * (ranges ? 6 : 2), first = coverage.u16(o), last = ranges ? coverage.u16(o + 2) : first;
        if (glyph < first) hi = mid;
        else if (glyph > last) lo = mid + 1;
        else return static_cast<int>(ranges ? coverage.u16(o + 4) + (glyph - first) : mid);
    }
    return -1;
}

// Characters the font draws as one: their glyphs get a character of their own, unless they have one.
void read_ligatures(Span gsub, std::map<uint32_t, uint16_t> &chars, size_t glyphs, Ligatures &out) {
    std::unordered_map<uint16_t, uint32_t> letter;
    for (const auto &[c, g] : chars)
        if (!letter.emplace(g, c).second && c >= 'a' && c <= 'z') letter[g] = c;  // (fonts of icons draw A and a alike)
    size_t work = 0;
    for (size_t index : lookups(gsub, {tag("liga"), tag("rlig"), tag("clig")}))
        subtables(gsub, index, 7, [&](unsigned type, Span s) {
            if (type != 4 || s.u16(0) != 1) return;
            const Span coverage = s.at(s.u16(2));
            for (const auto &[first, c] : letter) {
                const int at = covered(coverage, first);
                if (at < 0 || at >= s.u16(4)) continue;
                const Span set = s.at(s.u16(6 + static_cast<size_t>(at) * 2));
                for (size_t k = 0, n = set.u16(0); k < n && ++work < 40000; ++k) {
                    const Span one = set.at(set.u16(2 + k * 2));
                    const uint16_t glyph = static_cast<uint16_t>(one.u16(0));
                    const size_t parts = one.u16(2);
                    if (glyph == 0 || glyph >= glyphs || parts < 2 || parts > 64) continue;
                    Ligature made;
                    for (size_t p = 1; p < parts; ++p) {
                        const auto next = letter.find(static_cast<uint16_t>(one.u16(2 + p * 2)));
                        if (next == letter.end()) break;
                        made.rest += static_cast<char32_t>(next->second);
                    }
                    if (made.rest.size() != parts - 1) continue;
                    const auto own = letter.find(glyph);
                    made.is = own != letter.end() ? own->second : 0x100000 + glyph;
                    if (own == letter.end()) chars[made.is] = glyph;
                    out[c].push_back(std::move(made));
                }
            }
        });
}

// --- kerning ------------------------------------------------------------------------------------------

// How far glyphs that follow each other are moved together or apart: pairs of the characters below, from GPOS's kern
// feature or an old kern table. (left, right) -> font units.
class Kerning {
 public:
    Kerning(const Table &t, const std::vector<float> &at, const std::map<uint32_t, uint16_t> &chars) : at_(at) {
        // Letters of one script with each other, and with digits and marks.
        for (const auto &[c, g] : chars) {
            const int script = c < 0x20 ? -1 : c < 0x41 || (c >= 0x2010 && c < 0x2070) || c == 0x20AC ? 0 : c < 0x250 || (c >= 0x1E00 && c < 0x1F00) ? 1 : c >= 0x370 && c < 0x400 ? 2 : c >= 0x400 && c < 0x500 ? 3 : -1;
            if (script >= 0 && place_.emplace(g, glyphs_.size()).second) glyphs_.push_back({g, script});
        }
        if (glyphs_.size() > 900) glyphs_.resize(900);
        for (auto it = place_.begin(); it != place_.end();) it = it->second >= glyphs_.size() ? place_.erase(it) : std::next(it);
        by_.assign(glyphs_.size() * glyphs_.size(), 0);
        try {
            if (const Span gpos = t.get(tag("GPOS")); gpos && has_kern(gpos)) {
                if (const Span gdef = t.get(tag("GDEF")); gdef && gdef.n >= 18 && gdef.u16(2) >= 3 && gdef.u32(14) != 0) store_ = gdef.at(gdef.u32(14));
                read_gpos(gpos);
            } else if (const Span kern = t.get(tag("kern"))) {
                read_kern(kern);
            }
        } catch (const Bad &) {  // what was read until then
        }
    }
    std::vector<uint8_t> table() const {
        std::vector<std::array<int, 3>> pairs;
        for (size_t l = 0; l < glyphs_.size(); ++l)
            for (size_t r = 0; r < glyphs_.size(); ++r)
                if (const long v = std::lround(by_[l * glyphs_.size() + r]); v != 0) pairs.push_back({glyphs_[l].first, glyphs_[r].first, static_cast<int>(std::clamp(v, -32768l, 32767l))});
        if (pairs.empty()) return {};
        if (pairs.size() > 65000) pairs.resize(65000);
        std::sort(pairs.begin(), pairs.end());
        std::vector<uint8_t> out;
        for (unsigned v : {0u, 1u, 0u, 0u, 1u, static_cast<unsigned>(pairs.size()), 0u, 0u, 0u}) put16(out, v);
        for (const auto &p : pairs)
            for (int v : p) put16(out, static_cast<uint16_t>(v));
        return out;
    }

 private:
    static bool has_kern(Span gpos) { return !lookups(gpos, {tag("kern")}).empty(); }
    void read_gpos(Span gpos) {
        for (size_t index : lookups(gpos, {tag("kern")})) {
            std::vector<uint8_t> done(by_.size());  // the first subtable that knows a pair has it
            subtables(gpos, index, 9, [&](unsigned type, Span s) {
                if (type == 2) pairs(s, done);
            });
        }
    }
    static size_t class_of(Span classes, size_t glyph) {
        if (classes.u16(0) == 1) {
            const size_t first = classes.u16(2);
            return glyph >= first && glyph - first < classes.u16(4) ? classes.u16(6 + (glyph - first) * 2) : 0;
        }
        size_t lo = 0, hi = classes.u16(2);
        while (lo < hi) {
            const size_t mid = (lo + hi) / 2, o = 4 + mid * 6;
            if (glyph < classes.u16(o)) hi = mid;
            else if (glyph > classes.u16(o + 2)) lo = mid + 1;
            else return classes.u16(o + 4);
        }
        return 0;
    }
    static size_t values(unsigned format) {  // in 16 bits
        size_t n = 0;
        for (; format != 0; format &= format - 1) ++n;
        return n;
    }
    // How much a value makes the first glyph wider; of: what the offsets in it are from.
    float advance(Span of, Span value, unsigned format) const {
        if ((format & 4) == 0) return 0;
        float v = value.i16(values(format & 3) * 2);
        if ((format & 0x40) != 0 && store_)
            if (const size_t device = value.u16(values(format & 0x3F) * 2); device != 0 && of.u16(device + 4) == 0x8000) v += varies(of.u16(device), of.u16(device + 2));
        return v;
    }
    // What the variation store adds at the axis position.
    float varies(size_t outer, size_t inner) const {
        if (at_.empty() || outer >= store_.u16(6)) return 0;
        const Span regions = store_.at(store_.u32(2)), data = store_.at(store_.u32(8 + outer * 4));
        const size_t axes = regions.u16(0), n = data.u16(4), words = data.u16(2) & 0x7FFF;
        const bool wide = (data.u16(2) & 0x8000) != 0;
        if (axes != at_.size() || inner >= data.u16(0) || words > n) return 0;
        const size_t row = (words * 2 + (n - words)) * (wide ? 2 : 1);
        size_t o = 6 + n * 2 + inner * row;
        float sum = 0;
        for (size_t i = 0; i < n; ++i) {
            const bool large = i < words;
            const float d = large ? (wide ? static_cast<float>(static_cast<int32_t>(data.u32(o))) : data.i16(o)) : wide ? data.i16(o) : static_cast<int8_t>(data.u8(o));
            o += (large ? 2u : 1u) * (wide ? 2 : 1);
            if (d == 0) continue;
            const size_t region = data.u16(6 + i * 2);
            if (region >= regions.u16(2)) continue;
            float scale = 1;
            for (size_t a = 0; a < axes && scale != 0; ++a) {
                const size_t r = 4 + (region * axes + a) * 6;
                const float lo = regions.f2dot14(r), p = regions.f2dot14(r + 2), hi = regions.f2dot14(r + 4), v = at_[a];
                if (p == 0 || v == p || lo > p || p > hi || (lo < 0 && hi > 0)) continue;
                if (v <= lo || v >= hi) scale = 0;
                else scale *= v < p ? (v - lo) / (p - lo) : (hi - v) / (hi - p);
            }
            sum += d * scale;
        }
        return sum;
    }
    bool together(size_t l, size_t r) const { return glyphs_[l].second == glyphs_[r].second || glyphs_[l].second == 0 || glyphs_[r].second == 0; }
    void set(size_t l, size_t r, std::vector<uint8_t> &done, float v) {
        const size_t at = l * glyphs_.size() + r;
        if (done[at] != 0 || !together(l, r)) return;
        done[at] = 1;
        by_[at] += v;
    }
    void pairs(Span s, std::vector<uint8_t> &done) {
        const Span coverage = s.at(s.u16(2));
        const unsigned f1 = s.u16(4), f2 = s.u16(6);
        const size_t size = (values(f1) + values(f2)) * 2, all = glyphs_.size();
        if (s.u16(0) == 1) {
            for (size_t l = 0; l < all; ++l) {
                const int c = covered(coverage, glyphs_[l].first);
                if (c < 0 || c >= s.u16(8)) continue;
                const Span set_of = s.at(s.u16(10 + static_cast<size_t>(c) * 2));
                for (size_t k = 0, n = set_of.u16(0); k < n; ++k) {
                    const size_t o = 2 + k * (2 + size);
                    if (const auto r = place_.find(static_cast<uint16_t>(set_of.u16(o))); r != place_.end()) set(l, r->second, done, advance(set_of, set_of.at(o + 2, size), f1));
                }
            }
        } else if (s.u16(0) == 2) {
            const Span first = s.at(s.u16(8)), second = s.at(s.u16(10));
            const size_t n1 = s.u16(12), n2 = s.u16(14);
            std::vector<size_t> rights(all);
            for (size_t r = 0; r < all; ++r) rights[r] = class_of(second, glyphs_[r].first);
            std::vector<float> row(n2);
            for (size_t l = 0; l < all; ++l) {
                if (covered(coverage, glyphs_[l].first) < 0) continue;
                const size_t c = class_of(first, glyphs_[l].first);
                if (c >= n1) continue;
                for (size_t k = 0; k < n2; ++k) row[k] = advance(s, s.at(16 + (c * n2 + k) * size, size), f1);
                for (size_t r = 0; r < all; ++r)
                    if (rights[r] < n2) set(l, r, done, row[rights[r]]);
            }
        }
    }
    void read_kern(Span kern) {
        if (kern.u16(0) != 0) return;
        size_t o = 4;
        for (size_t i = 0, n = kern.u16(2); i < n; ++i) {
            const size_t length = kern.u16(o + 2);
            if ((kern.u16(o + 4) & 0xFF07) == 1) {  // horizontal, in pairs
                std::vector<uint8_t> done(by_.size());
                for (size_t k = 0, m = kern.u16(o + 6); k < m; ++k) {
                    const size_t p = o + 14 + k * 6;
                    const auto l = place_.find(static_cast<uint16_t>(kern.u16(p))), r = place_.find(static_cast<uint16_t>(kern.u16(p + 2)));
                    if (l != place_.end() && r != place_.end()) set(l->second, r->second, done, kern.i16(p + 4));
                }
            }
            if (length < 6) break;
            o += length;
        }
    }

    std::vector<float> at_;
    Span store_;
    std::vector<std::pair<uint16_t, int>> glyphs_;  // and their script
    std::map<uint16_t, size_t> place_;
    std::vector<float> by_;  // rows of the left one
};

int16_t whole(float v) { return static_cast<int16_t>(std::clamp(std::lround(std::isfinite(v) ? v : 0.0f), -32768l, 32767l)); }

// A simple glyph, without hints.
void write_glyph(std::vector<uint8_t> &out, const Outline &o, int16_t *left) {
    *left = 0;
    if (o.points.empty() || o.ends.empty()) return;
    int16_t x0 = 32767, y0 = 32767, x1 = -32768, y1 = -32768;
    for (const Point &p : o.points) {
        x0 = std::min(x0, whole(p.x)), x1 = std::max(x1, whole(p.x));
        y0 = std::min(y0, whole(p.y)), y1 = std::max(y1, whole(p.y));
    }
    *left = x0;
    put16(out, static_cast<unsigned>(o.ends.size()));
    for (int16_t v : {x0, y0, x1, y1}) put16(out, static_cast<uint16_t>(v));
    for (size_t e : o.ends) put16(out, static_cast<unsigned>(e - 1));
    put16(out, 0);
    for (const Point &p : o.points) out.push_back(p.on ? 1 : 0);
    int last = 0;
    for (const Point &p : o.points) put16(out, static_cast<uint16_t>(whole(p.x) - last)), last = whole(p.x);
    last = 0;
    for (const Point &p : o.points) put16(out, static_cast<uint16_t>(whole(p.y) - last)), last = whole(p.y);
    if (out.size() % 2 != 0) out.push_back(0);
}

FontBytes build(Span f, float weight, float size, bool slant, FontTraits *traits) {
    Table t;
    const uint32_t kind = f.u32(0);
    if (kind != 0x00010000 && kind != tag("true") && kind != tag("OTTO")) throw Bad("not a font");
    const size_t tables = f.u16(4);
    for (size_t i = 0; i < tables; ++i) {
        const size_t rec = 12 + i * 16;
        t.all[f.u32(rec)] = f.at(f.u32(rec + 8), f.u32(rec + 12));
    }
    const Span head = t.need(tag("head")), hhea = t.need(tag("hhea")), hmtx = t.need(tag("hmtx")), os2 = t.get(tag("OS/2"));
    const size_t glyphs = t.need(tag("maxp")).u16(4), widths = hhea.u16(34);
    const unsigned upem = head.u16(18);
    if (glyphs == 0 || widths == 0 || widths > glyphs || upem < 16 || upem > 16384) throw Bad("bad font header");
    std::vector<std::pair<float, float>> metrics(glyphs);  // width, left bearing
    for (size_t i = 0; i < glyphs; ++i) {
        metrics[i].first = hmtx.u16(std::min(i, widths - 1) * 4);
        const size_t at = i < widths ? i * 4 + 2 : widths * 4 + (i - widths) * 2;
        metrics[i].second = at + 2 <= hmtx.n ? hmtx.i16(at) : 0;
    }
    FontTraits found;
    const auto at = axis_position(t, weight, size, &found);
    if (glyphs > 1500) found.size_low = found.size_high = 0;  // (one that large is not made again for every size)
    if (traits != nullptr) *traits = t.get(tag("gvar")) ? found : FontTraits{};
    std::unique_ptr<Glyphs> source;
    if (const Span cff = t.get(tag("CFF "))) source = std::make_unique<CffGlyphs>(cff, static_cast<float>(upem));
    else source = std::make_unique<TrueTypeGlyphs>(t, glyphs, head.i16(50) != 0, at, metrics);

    std::map<uint32_t, std::vector<uint8_t>> out;
    auto &glyf = out[tag("glyf")], &loca = out[tag("loca")], &hm = out[tag("hmtx")];
    size_t bad = 0, most_points = 0, most_contours = 0;
    for (size_t i = 0; i < glyphs; ++i) {
        put32(loca, static_cast<uint32_t>(glyf.size()));
        float width = metrics[i].first;
        int16_t left = 0;
        try {
            Outline o = source->outline(i, &width);
            if (slant)
                for (Point &p : o.points) p.x += p.y * 0.25f;
            write_glyph(glyf, o, &left);
            most_points = std::max(most_points, o.points.size());
            most_contours = std::max(most_contours, o.ends.size());
        } catch (const Bad &) {  // that one stays empty
            if (++bad > glyphs / 4 + 1) throw;
        }
        if (glyf.size() > kMaxFont) throw Bad("outlines too large");
        put16(hm, static_cast<unsigned>(std::clamp(std::lround(width), 0l, 65535l)));
        put16(hm, static_cast<uint16_t>(left));
    }
    put32(loca, static_cast<uint32_t>(glyf.size()));
    if (glyf.empty()) put32(glyf, 0);

    // The heights browsers take: OS/2's typographic ones if the font asks for them, else hhea's, else Windows'.
    int up = hhea.i16(4), down = hhea.i16(6), gap = hhea.i16(8);
    if (os2 && os2.n >= 78) {
        if ((os2.u16(62) & 0x80) != 0) up = os2.i16(68), down = os2.i16(70), gap = os2.i16(72);
        else if (up == 0 && down == 0) up = os2.u16(74), down = -static_cast<int>(os2.u16(76));
    }
    if (up - down <= 0) up = static_cast<int>(upem * 4 / 5), down = -static_cast<int>(upem / 5);

    auto &cm = out[tag("cmap")];
    auto chars = read_cmap(t.need(tag("cmap")), glyphs);
    auto kern = Kerning(t, at, chars).table();
    if (const Span gsub = t.get(tag("GSUB"))) {
        Ligatures joined;
        try {
            read_ligatures(gsub, chars, glyphs, joined);
        } catch (const Bad &) {  // what was read until then
        }
        if (traits != nullptr && !joined.empty()) traits->ligatures = std::make_shared<const Ligatures>(std::move(joined));
    }
    std::vector<std::array<uint32_t, 3>> groups;
    for (const auto &[c, g] : chars) {
        if (!groups.empty() && groups.back()[1] + 1 == c && groups.back()[2] + (c - groups.back()[0]) == g) groups.back()[1] = c;
        else groups.push_back({c, c, g});
    }
    put16(cm, 0);
    put16(cm, 1);
    put16(cm, 3);
    put16(cm, 10);
    put32(cm, 12);
    put16(cm, 12);
    put16(cm, 0);
    put32(cm, static_cast<uint32_t>(16 + groups.size() * 12));
    put32(cm, 0);
    put32(cm, static_cast<uint32_t>(groups.size()));
    for (const auto &g : groups)
        for (uint32_t v : g) put32(cm, v);

    if (!kern.empty()) out[tag("kern")] = std::move(kern);

    auto &hd = out[tag("head")];
    hd.resize(54);
    auto set16 = [](std::vector<uint8_t> &d, size_t o, unsigned v) { d[o] = static_cast<uint8_t>(v >> 8), d[o + 1] = static_cast<uint8_t>(v); };
    set16(hd, 0, 1);
    set16(hd, 12, 0x5F0F);
    set16(hd, 14, 0x3CF5);
    set16(hd, 18, upem);
    set16(hd, 50, 1);  // long offsets
    auto &hh = out[tag("hhea")];
    hh.resize(36);
    set16(hh, 0, 1);
    set16(hh, 4, static_cast<uint16_t>(whole(static_cast<float>(up))));
    set16(hh, 6, static_cast<uint16_t>(whole(static_cast<float>(down))));
    set16(hh, 8, static_cast<uint16_t>(whole(static_cast<float>(std::max(0, gap)))));
    set16(hh, 34, static_cast<unsigned>(glyphs));
    auto &mx = out[tag("maxp")];
    mx.resize(32);
    set16(mx, 0, 1);
    set16(mx, 4, static_cast<unsigned>(glyphs));
    set16(mx, 6, static_cast<unsigned>(most_points));
    set16(mx, 8, static_cast<unsigned>(most_contours));
    set16(mx, 14, 1);
    return std::make_shared<const std::vector<uint8_t>>(write_sfnt(out, 0x00010000));
}

}  // namespace

FontBytes unpack_font(std::string_view file, std::string *error) {
    try {
        const Span f{reinterpret_cast<const uint8_t *>(file.data()), file.size()};
        const uint32_t kind = f.u32(0);
        if (file.size() > kMaxFont) throw Bad("too large");
        if (kind == tag("wOF2")) {
            std::string out;
            woff2::WOFF2StringOut to(&out);
            to.SetMaxSize(kMaxFont);
            if (!woff2::ConvertWOFF2ToTTF(f.p, f.n, &to)) throw Bad("bad WOFF2");
            out.resize(std::min(out.size(), to.Size()));
            return std::make_shared<const std::vector<uint8_t>>(out.begin(), out.end());
        }
        if (kind == tag("wOFF")) return std::make_shared<const std::vector<uint8_t>>(unpack_woff(f));
        if (kind == 0x00010000 || kind == tag("true") || kind == tag("OTTO")) return std::make_shared<const std::vector<uint8_t>>(f.p, f.p + f.n);
        throw Bad("not a font");
    } catch (const std::exception &e) {
        if (error != nullptr) *error = e.what();
        return nullptr;
    }
}

FontBytes build_font(const std::vector<uint8_t> &font, float weight, float size, bool slant, FontTraits *traits, std::string *error) {
    try {
        return build(Span{font.data(), font.size()}, weight, size, slant, traits);
    } catch (const std::exception &e) {
        if (error != nullptr) *error = e.what();
        return nullptr;
    }
}

}  // namespace lwv::render
