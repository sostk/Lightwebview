// SPDX-License-Identifier: MIT
#include "canvas.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <numbers>

namespace lwv::canvas {

namespace {

constexpr double kPi = std::numbers::pi;
constexpr int kLines = 16;          // sample lines in a pixel's height; across it, coverage is exact
constexpr int64_t kMostPixels = 1 << 25;
constexpr double kFar = 1e6;        // coordinates are kept to this

double bound(double v) { return std::isfinite(v) ? std::clamp(v, -kFar, kFar) : 0; }
uint8_t byte(double v) { return static_cast<uint8_t>(std::clamp(v, 0.0, 255.0) + 0.5); }
int over255(int v) { return (v + 128 + ((v + 128) >> 8)) >> 8; }  // v / 255, rounded
uint32_t scaled(uint32_t p, uint32_t k) {  // each channel times k / 255, as over255 has it
    constexpr uint32_t kOdd = 0x00FF00FF, kHalf = 0x00800080;
    uint32_t a = (p & kOdd) * k + kHalf, b = ((p >> 8) & kOdd) * k + kHalf;
    a = ((a + ((a >> 8) & kOdd)) >> 8) & kOdd;
    b = (b + ((b >> 8) & kOdd)) & ~kOdd;
    return a | b;
}

}  // namespace

bool Matrix::invert(Matrix *out) const {
    const double k = det();
    if (!std::isfinite(k) || std::abs(k) < 1e-14) return false;
    *out = {d / k, -b / k, -c / k, a / k, (c * f - d * e) / k, (b * e - a * f) / k};
    return true;
}

// --- paths -----------------------------------------------------------------------------------------

void Path::clear() {
    verbs_.clear();
    points_.clear();
}
void Path::move(Point p) {
    p = {bound(p.x), bound(p.y)};
    if (!verbs_.empty() && verbs_.back() == 'M') points_.back() = p;
    else verbs_.push_back('M'), points_.push_back(p);
    start_ = at_ = p;
}
void Path::line(Point p) {
    need(p);
    verbs_.push_back('L');
    points_.push_back(at_ = {bound(p.x), bound(p.y)});
}
void Path::quad(Point c, Point p) {
    need(c);
    verbs_.push_back('Q');
    points_.push_back({bound(c.x), bound(c.y)});
    points_.push_back(at_ = {bound(p.x), bound(p.y)});
}
void Path::cubic(Point c1, Point c2, Point p) {
    need(c1);
    verbs_.push_back('C');
    points_.push_back({bound(c1.x), bound(c1.y)});
    points_.push_back({bound(c2.x), bound(c2.y)});
    points_.push_back(at_ = {bound(p.x), bound(p.y)});
}
void Path::close() {
    if (verbs_.empty() || verbs_.back() == 'Z') return;
    verbs_.push_back('Z');
    at_ = start_;
}
void Path::rect(const Matrix &m, double x, double y, double w, double h) {
    move(m.map(x, y));
    line(m.map(x + w, y));
    line(m.map(x + w, y + h));
    line(m.map(x, y + h));
    close();
    move(m.map(x, y));
}
void Path::round_rect(const Matrix &m, double x, double y, double w, double h, std::array<Point, 4> r) {
    // (a negative size turns the corners over)
    if (w < 0) x += w, w = -w, std::swap(r[0], r[1]), std::swap(r[2], r[3]);
    if (h < 0) y += h, h = -h, std::swap(r[0], r[3]), std::swap(r[1], r[2]);
    double k = 1;
    auto fit = [&k](double room, double both) {
        if (both > room && both > 0) k = std::min(k, room / both);
    };
    fit(w, r[0].x + r[1].x), fit(w, r[3].x + r[2].x), fit(h, r[0].y + r[3].y), fit(h, r[1].y + r[2].y);
    for (Point &p : r) p.x *= k, p.y *= k;
    constexpr double c = 1 - 0.5522847498;
    move(m.map(x + r[0].x, y));
    line(m.map(x + w - r[1].x, y));
    cubic(m.map(x + w - r[1].x * c, y), m.map(x + w, y + r[1].y * c), m.map(x + w, y + r[1].y));
    line(m.map(x + w, y + h - r[2].y));
    cubic(m.map(x + w, y + h - r[2].y * c), m.map(x + w - r[2].x * c, y + h), m.map(x + w - r[2].x, y + h));
    line(m.map(x + r[3].x, y + h));
    cubic(m.map(x + r[3].x * c, y + h), m.map(x, y + h - r[3].y * c), m.map(x, y + h - r[3].y));
    line(m.map(x, y + r[0].y));
    cubic(m.map(x, y + r[0].y * c), m.map(x + r[0].x * c, y), m.map(x + r[0].x, y));
    close();
    move(m.map(x, y));
}
void Path::ellipse(const Matrix &m, double x, double y, double rx, double ry, double turn, double from, double to, bool backwards) {
    double sweep = to - from;
    if (!backwards && sweep >= 2 * kPi) sweep = 2 * kPi;
    else if (backwards && sweep <= -2 * kPi) sweep = -2 * kPi;
    else {
        sweep = std::fmod(sweep, 2 * kPi);
        if (!backwards && sweep < 0) sweep += 2 * kPi;
        if (backwards && sweep > 0) sweep -= 2 * kPi;
    }
    const double ct = std::cos(turn), st = std::sin(turn);
    auto at = [&](double ux, double uy) { return m.map(x + rx * ux * ct - ry * uy * st, y + rx * ux * st + ry * uy * ct); };
    const Point first = at(std::cos(from), std::sin(from));
    if (verbs_.empty()) move(first);
    else line(first);
    const int n = std::max(1, static_cast<int>(std::ceil(std::abs(sweep) / (kPi / 2) - 1e-9)));
    const double step = sweep / n, k = 4.0 / 3 * std::tan(step / 4);
    for (int i = 0; i < n && sweep != 0; ++i) {
        const double a = from + step * i, b = a + step, ca = std::cos(a), sa = std::sin(a), cb = std::cos(b), sb = std::sin(b);
        cubic(at(ca - k * sa, sa + k * ca), at(cb + k * sb, sb - k * cb), at(cb, sb));
    }
}
void Path::arc_to(const Matrix &m, const Matrix &inverse, double x1, double y1, double x2, double y2, double radius) {
    need(m.map(x1, y1));
    const Point p0 = inverse.map(at_.x, at_.y);
    const double ax = p0.x - x1, ay = p0.y - y1, bx = x2 - x1, by = y2 - y1;
    const double la = std::hypot(ax, ay), lb = std::hypot(bx, by), cross = ax * by - ay * bx;
    if (la == 0 || lb == 0 || radius == 0 || std::abs(cross) < 1e-9 * la * lb) {
        line(m.map(x1, y1));
        return;
    }
    const double angle = std::acos(std::clamp((ax * bx + ay * by) / (la * lb), -1.0, 1.0)), t = radius / std::tan(angle / 2);
    const Point from{x1 + ax / la * t, y1 + ay / la * t}, to{x1 + bx / lb * t, y1 + by / lb * t};
    // The centre is beside the first line's end; of the two sides, the one as far from the second line
    const Point one{from.x + ay / la * radius, from.y - ax / la * radius}, other{from.x - ay / la * radius, from.y + ax / la * radius};
    auto off = [&](Point c) { return std::abs(std::hypot(c.x - to.x, c.y - to.y) - radius); };
    const Point c = off(one) <= off(other) ? one : other;
    const double a0 = std::atan2(from.y - c.y, from.x - c.x), a1 = std::atan2(to.y - c.y, to.x - c.x);
    double d = a1 - a0;
    while (d > kPi) d -= 2 * kPi;
    while (d < -kPi) d += 2 * kPi;
    ellipse(m, c.x, c.y, radius, radius, 0, a0, a0 + d, d < 0);
}
void Path::add(const Path &o, const Matrix &m) {
    size_t p = 0;
    for (char v : o.verbs_) {
        auto next = [&] {
            const Point q = o.points_[p++];
            return m.map(q.x, q.y);
        };
        if (v == 'M') move(next());
        else if (v == 'L') line(next());
        else if (v == 'Z') close();
        else {
            const Point a = next(), b = next();
            if (v == 'Q') quad(a, b);
            else cubic(a, b, next());
        }
    }
}

bool Path::svg(const std::string &d) {
    const Matrix one;
    size_t i = 0;
    auto space = [&] {
        while (i < d.size() && (std::isspace(static_cast<unsigned char>(d[i])) || d[i] == ',')) ++i;
    };
    auto number = [&](double *v) {
        space();
        const char *from = d.c_str() + i;
        if (i >= d.size() || !(std::isdigit(static_cast<unsigned char>(*from)) || std::strchr("+-.", *from) != nullptr)) return false;
        char *end = nullptr;
        *v = std::strtod(from, &end);
        if (end == from) return false;
        i += static_cast<size_t>(end - from);
        return true;
    };
    auto flag = [&](double *v) {  // arcs' flags may stand without anything between
        space();
        if (i >= d.size() || (d[i] != '0' && d[i] != '1')) return false;
        *v = d[i++] - '0';
        return true;
    };
    Point at{0, 0}, first{0, 0}, last{0, 0};  // last: the control point before, for S and T
    char verb = 0, before = 0;
    for (space(); i < d.size(); space()) {
        if (std::isalpha(static_cast<unsigned char>(d[i]))) verb = d[i++];
        else if (verb == 0 || verb == 'Z' || verb == 'z') return false;
        const char v = static_cast<char>(std::toupper(static_cast<unsigned char>(verb)));
        const Point o = std::islower(static_cast<unsigned char>(verb)) ? at : Point{0, 0};
        double n[7];
        const int want = v == 'Z' ? 0 : v == 'H' || v == 'V' ? 1 : v == 'M' || v == 'L' || v == 'T' ? 2 : v == 'S' || v == 'Q' ? 4 : v == 'C' ? 6 : v == 'A' ? 7 : -1;
        if (want < 0) return false;
        for (int k = 0; k < want; ++k)
            if (!(v == 'A' && (k == 3 || k == 4) ? flag(&n[k]) : number(&n[k]))) return false;
        if (verbs_.empty() && v != 'M') return false;
        if (v == 'Z') {
            close();
            at = first;
        } else if (v == 'M') {
            move(at = first = {o.x + n[0], o.y + n[1]});
            verb = verb == 'm' ? 'l' : 'L';
        } else if (v == 'L') {
            line(at = {o.x + n[0], o.y + n[1]});
        } else if (v == 'H') {
            line(at = {o.x + n[0], at.y});
        } else if (v == 'V') {
            line(at = {at.x, o.y + n[0]});
        } else if (v == 'C' || v == 'S') {
            const Point c1 = v == 'C' ? Point{o.x + n[0], o.y + n[1]} : before == 'C' || before == 'S' ? Point{2 * at.x - last.x, 2 * at.y - last.y} : at;
            const int k = v == 'C' ? 2 : 0;
            last = {o.x + n[k], o.y + n[k + 1]};
            cubic(c1, last, at = {o.x + n[k + 2], o.y + n[k + 3]});
        } else if (v == 'Q' || v == 'T') {
            last = v == 'Q' ? Point{o.x + n[0], o.y + n[1]} : before == 'Q' || before == 'T' ? Point{2 * at.x - last.x, 2 * at.y - last.y} : at;
            const int k = v == 'Q' ? 2 : 0;
            quad(last, at = {o.x + n[k], o.y + n[k + 1]});
        } else {  // an arc, from its ends to its centre (SVG's implementation notes)
            const Point to{o.x + n[5], o.y + n[6]};
            double rx = std::abs(n[0]), ry = std::abs(n[1]);
            const double turn = n[2] * kPi / 180, c = std::cos(turn), s = std::sin(turn);
            const double dx = (at.x - to.x) / 2, dy = (at.y - to.y) / 2, x = c * dx + s * dy, y = -s * dx + c * dy;
            if (rx == 0 || ry == 0) {
                line(at = to);
            } else if (dx != 0 || dy != 0) {
                const double big = x * x / (rx * rx) + y * y / (ry * ry);
                if (big > 1) rx *= std::sqrt(big), ry *= std::sqrt(big);
                const double q = rx * rx * y * y + ry * ry * x * x;
                double k = std::sqrt(std::max(0.0, (rx * rx * ry * ry - q) / q));
                if (n[3] == n[4]) k = -k;
                const double cx = k * rx * y / ry, cy = -k * ry * x / rx;
                const double a0 = std::atan2((y - cy) / ry, (x - cx) / rx);
                double a1 = std::atan2((-y - cy) / ry, (-x - cx) / rx);
                if (n[4] != 0 && a1 < a0) a1 += 2 * kPi;
                if (n[4] == 0 && a1 > a0) a1 -= 2 * kPi;
                ellipse(one, c * cx - s * cy + (at.x + to.x) / 2, s * cx + c * cy + (at.y + to.y) / 2, rx, ry, turn, a0, a1, n[4] == 0);
                at = to;
            }
        }
        before = v;
    }
    return true;
}

std::vector<Path::Contour> Path::flatten(const Matrix &m) const {
    std::vector<Contour> out;
    size_t p = 0;
    Point at{0, 0}, start{0, 0};
    auto open = [&] {
        if (out.empty() || out.back().closed) out.push_back({{start}, false}), at = start;
        return &out.back().points;
    };
    auto next = [&] {
        const Point q = points_[p++], to = m.map(q.x, q.y);
        return Point{bound(to.x), bound(to.y)};
    };
    for (char v : verbs_) {
        if (v == 'M') {
            start = at = next();
            if (!out.empty() && !out.back().closed && out.back().points.size() == 1) out.back().points[0] = at;
            else out.push_back({{at}, false});
        } else if (v == 'L') {
            auto *to = open();
            to->push_back(at = next());
        } else if (v == 'Z') {
            if (!out.empty()) out.back().closed = true;
            at = start;
        } else {
            auto *to = open();
            Point c1 = next(), c2 = next(), end = c2;
            if (v == 'C') {
                end = next();
            } else {  // the same curve as a cubic one
                const Point q = c1;
                c1 = {at.x + (q.x - at.x) * 2 / 3, at.y + (q.y - at.y) * 2 / 3};
                c2 = {end.x + (q.x - end.x) * 2 / 3, end.y + (q.y - end.y) * 2 / 3};
            }
            // Straight pieces no more than a thirtieth of a pixel off
            const double bend = std::max(std::hypot(at.x - 2 * c1.x + c2.x, at.y - 2 * c1.y + c2.y), std::hypot(c1.x - 2 * c2.x + end.x, c1.y - 2 * c2.y + end.y));
            const int n = std::clamp(static_cast<int>(std::ceil(std::sqrt(bend * 0.75 / 0.03))), 1, 200);
            for (int i = 1; i <= n; ++i) {
                const double t = static_cast<double>(i) / n, u = 1 - t, k0 = u * u * u, k1 = 3 * u * u * t, k2 = 3 * u * t * t, k3 = t * t * t;
                to->push_back({k0 * at.x + k1 * c1.x + k2 * c2.x + k3 * end.x, k0 * at.y + k1 * c1.y + k2 * c2.y + k3 * end.y});
            }
            at = end;
        }
    }
    return out;
}

// --- the canvas ------------------------------------------------------------------------------------

Canvas::Canvas(int width, int height, bool opaque) : opaque_(opaque) { resize(width, height); }

void Canvas::resize(int width, int height) {
    width_ = std::max(0, width);
    height_ = std::max(0, height);
    if (static_cast<int64_t>(width_) * height_ > kMostPixels) width_ = height_ = 0;  // as a browser out of memory: nothing is drawn
    reset();
}
void Canvas::reset() {
    pixels_.assign(static_cast<size_t>(width_) * height_ * 4, 0);
    if (opaque_)
        for (size_t i = 3; i < pixels_.size(); i += 4) pixels_[i] = 255;
    saved_.clear();
    path_.clear();
    state_ = {};
    state_.cx1 = width_;
    state_.cy1 = height_;
    ++version_;
}
void Canvas::restore() {
    if (saved_.empty()) return;
    state_ = std::move(saved_.back());
    saved_.pop_back();
}
std::shared_ptr<const Bitmap> Canvas::snapshot() const {
    if (snapshot_version_ != version_) {
        snapshot_ = std::make_shared<const Bitmap>(Bitmap{width_, height_, pixels_});
        snapshot_version_ = version_;
    }
    return snapshot_;
}
std::shared_ptr<const Bitmap> premultiplied(const uint8_t *rgba, int width, int height) {
    Bitmap b{width, height, std::vector<uint8_t>(rgba, rgba + static_cast<size_t>(width) * height * 4)};
    for (size_t i = 0; i < b.rgba.size(); i += 4) {
        const int a = b.rgba[i + 3];
        if (a == 255) continue;
        for (int k = 0; k < 3; ++k) b.rgba[i + k] = static_cast<uint8_t>(over255(b.rgba[i + k] * a));
    }
    return std::make_shared<const Bitmap>(std::move(b));
}

// A rectangle that covers whole pixels: true, and its mask in the clip's bounds (empty: none of it is).
bool Canvas::whole(const Matrix &m, double x, double y, double w, double h, Mask *out) const {
    if (m.b != 0 || m.c != 0) return false;
    Point a = m.map(x, y), b = m.map(x + w, y + h);
    if (a.x > b.x) std::swap(a.x, b.x);
    if (a.y > b.y) std::swap(a.y, b.y);
    for (double v : {a.x, a.y, b.x, b.y})
        if (!(std::abs(v) < 1e8) || std::abs(v - std::round(v)) > 1e-6) return false;
    const int x0 = std::max(state_.cx0, static_cast<int>(std::lround(a.x))), y0 = std::max(state_.cy0, static_cast<int>(std::lround(a.y)));
    const int x1 = std::min(state_.cx1, static_cast<int>(std::lround(b.x))), y1 = std::min(state_.cy1, static_cast<int>(std::lround(b.y)));
    *out = {};
    if (x1 <= x0 || y1 <= y0) return true;
    *out = {x0, y0, x1 - x0, y1 - y0, {}};
    return true;
}

// How much of each pixel the shape covers, in the clip's bounds.
Mask Canvas::cover(const std::vector<Path::Contour> &shape, bool even_odd) const {
    struct Edge {
        double x, y0, y1, slope;  // x at y0
        int way;
    };
    std::vector<Edge> edges;
    double left = 1e9, right = -1e9, top = 1e9, bottom = -1e9;
    for (const auto &c : shape) {
        for (size_t i = 0; i < c.points.size(); ++i) {
            Point a = c.points[i], b = c.points[(i + 1) % c.points.size()];
            left = std::min(left, a.x), right = std::max(right, a.x), top = std::min(top, a.y), bottom = std::max(bottom, a.y);
            if (a.y == b.y) continue;
            const int way = a.y < b.y ? 1 : -1;
            if (way < 0) std::swap(a, b);
            edges.push_back({a.x, a.y, b.y, (b.x - a.x) / (b.y - a.y), way});
        }
    }
    Mask m;
    const int x0 = std::max(state_.cx0, static_cast<int>(std::floor(std::max(left, -1e8)))), x1 = std::min(state_.cx1, static_cast<int>(std::ceil(std::min(right, 1e8))));
    const int y0 = std::max(state_.cy0, static_cast<int>(std::floor(std::max(top, -1e8)))), y1 = std::min(state_.cy1, static_cast<int>(std::ceil(std::min(bottom, 1e8))));
    if (edges.empty() || x1 <= x0 || y1 <= y0) return m;
    m = {x0, y0, x1 - x0, y1 - y0, {}};
    m.a.assign(static_cast<size_t>(m.w) * m.h, 0);
    std::sort(edges.begin(), edges.end(), [](const Edge &a, const Edge &b) { return a.y0 < b.y0; });
    std::vector<size_t> active;
    std::vector<std::pair<double, int>> cuts;
    std::vector<float> part(static_cast<size_t>(m.w) + 2), whole(static_cast<size_t>(m.w) + 2);  // of pixels; from pixels on
    size_t next = 0;
    for (int y = 0; y < m.h; ++y) {
        std::fill(part.begin(), part.end(), 0.0f);
        std::fill(whole.begin(), whole.end(), 0.0f);
        bool any = false;
        for (int s = 0; s < kLines; ++s) {
            const double at = y0 + y + (s + 0.5) / kLines;
            while (next < edges.size() && edges[next].y0 <= at) active.push_back(next++);
            cuts.clear();
            for (size_t i = 0; i < active.size();) {
                const Edge &e = edges[active[i]];
                if (e.y1 <= at) {
                    active[i] = active.back();
                    active.pop_back();
                    continue;
                }
                cuts.emplace_back(e.x + (at - e.y0) * e.slope, e.way);
                ++i;
            }
            std::sort(cuts.begin(), cuts.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
            int wind = 0;
            for (size_t i = 0; i + 1 < cuts.size(); ++i) {
                wind += cuts[i].second;
                if (even_odd ? (i & 1) != 0 : wind == 0) continue;
                const double a = std::clamp(cuts[i].first - x0, 0.0, static_cast<double>(m.w)), b = std::clamp(cuts[i + 1].first - x0, 0.0, static_cast<double>(m.w));
                if (b <= a) continue;
                any = true;
                const auto pa = static_cast<size_t>(a), pb = static_cast<size_t>(b);
                if (pa == pb) {
                    part[pa] += static_cast<float>(b - a);
                } else {
                    part[pa] += static_cast<float>(static_cast<double>(pa) + 1 - a);
                    part[pb] += static_cast<float>(b - static_cast<double>(pb));
                    whole[pa + 1] += 1;
                    whole[pb] -= 1;
                }
            }
        }
        if (!any) continue;
        float run = 0;
        uint8_t *row = &m.a[static_cast<size_t>(y) * m.w];
        for (int x = 0; x < m.w; ++x) {
            run += whole[x];
            row[x] = byte((run + part[x]) * (255.0f / kLines));
        }
    }
    return m;
}

// The stroke's shape: a piece for each line, join and cap, all turned the same way so that they add up.
std::vector<Path::Contour> Canvas::outline(const Path &p, const Matrix &m) const {
    std::vector<Path::Contour> out;
    const State &st = state_;
    Matrix back;
    if (!(st.line_width > 0) || !st.matrix.invert(&back)) return out;
    const double half = st.line_width / 2;
    // The path as the page's units have it, but flattened as it is on the screen
    auto lines = p.flatten(m);
    for (auto &c : lines)
        for (Point &q : c.points) q = back.map(q.x, q.y);
    auto put = [&](std::vector<Point> piece) {
        double area = 0;
        for (Point &q : piece) {
            q = st.matrix.map(q.x, q.y);
            q = {bound(q.x), bound(q.y)};
        }
        for (size_t i = 0; i < piece.size(); ++i) {
            const Point &a = piece[i], &b = piece[(i + 1) % piece.size()];
            area += a.x * b.y - b.x * a.y;
        }
        if (area < 0) std::reverse(piece.begin(), piece.end());
        out.push_back({std::move(piece), true});
    };
    const double scale = std::sqrt(std::abs(st.matrix.det()));
    const int round_steps = std::clamp(static_cast<int>(std::ceil(kPi / std::acos(std::max(0.0, 1 - 0.03 / std::max(0.2, half * scale))))), 6, 200);
    auto disc = [&](Point c) {
        std::vector<Point> piece;
        for (int i = 0; i < round_steps; ++i) piece.push_back({c.x + half * std::cos(2 * kPi * i / round_steps), c.y + half * std::sin(2 * kPi * i / round_steps)});
        put(std::move(piece));
    };
    auto join = [&](Point a, Point b, Point c) {  // at b
        double ux = b.x - a.x, uy = b.y - a.y, vx = c.x - b.x, vy = c.y - b.y;
        const double lu = std::hypot(ux, uy), lv = std::hypot(vx, vy);
        if (lu == 0 || lv == 0) return;
        ux /= lu, uy /= lu, vx /= lv, vy /= lv;
        const double cross = ux * vy - uy * vx, dot = ux * vx + uy * vy;
        if (std::abs(cross) < 1e-9 && dot > 0) return;
        if (st.join == "round") {
            disc(b);
            return;
        }
        const double side = cross > 0 ? -1 : 1;  // the outer one
        const Point p1{b.x - side * uy * half, b.y + side * ux * half}, p2{b.x - side * vy * half, b.y + side * vx * half};
        const double sine = std::sqrt(std::max(0.0, (1 - dot) / 2)), cosine = std::sqrt(std::max(0.0, (1 + dot) / 2));  // of half the turn
        if (st.join == "miter" && cosine > 1e-6 && 1 / cosine <= st.miter) {
            double nx = p1.x + p2.x - 2 * b.x, ny = p1.y + p2.y - 2 * b.y;
            const double l = std::hypot(nx, ny);
            if (l > 0) {
                nx *= half / cosine / l, ny *= half / cosine / l;
                put({b, p1, {b.x + nx, b.y + ny}, p2});
                return;
            }
        }
        (void)sine;
        put({b, p1, p2});
    };
    auto cap = [&](Point end, Point from) {
        const double dx = end.x - from.x, dy = end.y - from.y, l = std::hypot(dx, dy);
        if (st.cap == "round") disc(end);
        else if (st.cap == "square" && l > 0) {
            const double ux = dx / l * half, uy = dy / l * half;
            put({{end.x - uy, end.y + ux}, {end.x - uy + ux, end.y + ux + uy}, {end.x + uy + ux, end.y - ux + uy}, {end.x + uy, end.y - ux}});
        }
    };
    auto draw = [&](const std::vector<Point> &q, bool closed) {
        std::vector<Point> pts;
        for (const Point &a : q)
            if (pts.empty() || a.x != pts.back().x || a.y != pts.back().y) pts.push_back(a);
        if (closed && pts.size() > 1 && pts.front().x == pts.back().x && pts.front().y == pts.back().y) pts.pop_back();
        if (pts.size() < 2) {  // a dot, where caps have a shape
            if (!pts.empty() && (closed || q.size() > 1)) {
                if (st.cap == "round") disc(pts[0]);
                else if (st.cap == "square") put({{pts[0].x - half, pts[0].y - half}, {pts[0].x + half, pts[0].y - half}, {pts[0].x + half, pts[0].y + half}, {pts[0].x - half, pts[0].y + half}});
            }
            return;
        }
        const size_t n = pts.size(), segments = closed ? n : n - 1;
        for (size_t i = 0; i < segments; ++i) {
            const Point &a = pts[i], &b = pts[(i + 1) % n];
            const double l = std::hypot(b.x - a.x, b.y - a.y), nx = -(b.y - a.y) / l * half, ny = (b.x - a.x) / l * half;
            put({{a.x + nx, a.y + ny}, {b.x + nx, b.y + ny}, {b.x - nx, b.y - ny}, {a.x - nx, a.y - ny}});
            if (closed || i + 1 < segments) join(a, b, pts[(i + 2) % n]);
        }
        if (!closed) cap(pts[0], pts[1]), cap(pts[n - 1], pts[n - 2]);
    };
    double total = 0;
    for (double d : st.dash) total += d;
    for (const auto &c : lines) {
        if (st.dash.empty() || !(total > 0)) {
            draw(c.points, c.closed);
            continue;
        }
        std::vector<Point> pts = c.points;
        if (c.closed && !pts.empty()) pts.push_back(pts.front());
        // Where in the pattern it starts
        double along = std::fmod(st.dash_offset, total);
        if (along < 0) along += total;
        size_t k = 0;
        while (along >= st.dash[k] && st.dash[k] < total) along -= st.dash[k], k = (k + 1) % st.dash.size();
        double left = st.dash[k] - along;
        bool on = k % 2 == 0;
        std::vector<Point> piece, first;  // first: of a closed shape, the dash it begins in, which the last may go on into
        bool begins = c.closed && on;
        if (on && !pts.empty()) piece.push_back(pts[0]);
        size_t made = 0;
        for (size_t i = 0; i + 1 < pts.size() && made < 100000; ++i) {
            const Point a = pts[i], b = pts[i + 1];
            const double l = std::hypot(b.x - a.x, b.y - a.y);
            double done = 0;
            while (l - done > left && made < 100000) {
                done += left;
                const Point at{a.x + (b.x - a.x) * done / l, a.y + (b.y - a.y) * done / l};
                if (on) {
                    piece.push_back(at);
                    if (begins) first = std::move(piece);
                    else draw(piece, false);
                    begins = false;
                    piece.clear();
                    ++made;
                }
                on = !on;
                if (on) piece = {at};
                k = (k + 1) % st.dash.size();
                left = st.dash[k];
                if (left <= 0) ++made;
            }
            left -= l - done;
            if (on) piece.push_back(b);
        }
        if (on && !first.empty()) piece.insert(piece.end(), first.begin() + 1, first.end());
        else if (!first.empty()) draw(first, false);
        if (on && piece.size() > 1) draw(piece, begins);
    }
    return out;
}

// --- colours of a paint at a place -----------------------------------------------------------------

struct Canvas::Sampler {
    enum class Kind { Color, Gradient, Image } kind = Kind::Color;
    std::array<uint8_t, 4> color{};  // premultiplied
    const Paint *paint = nullptr;
    Matrix to_user;
    std::vector<std::array<uint8_t, 4>> table;  // a gradient's colours
    std::shared_ptr<const Bitmap> image;
    bool repeat_x = false, repeat_y = false, smooth = true, edges = false;  // edges: held at the part's sides, not cut there
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;                                  // the part of the image
    bool opaque = false;

    static std::array<uint8_t, 4> pre(const Rgba &c) {
        return {static_cast<uint8_t>(over255(c.r * c.a)), static_cast<uint8_t>(over255(c.g * c.a)), static_cast<uint8_t>(over255(c.b * c.a)), c.a};
    }
    Sampler() = default;
    explicit Sampler(const Rgba &c) : color(pre(c)), opaque(c.a == 255) {}
    // user: from pixels to the units the paint is in
    Sampler(const Paint &p, const Matrix &user, bool smoothing) : paint(&p), to_user(user) {
        if (p.kind == Paint::Kind::Color) {
            color = pre(p.color);
            opaque = p.color.a == 255;
        } else if (p.kind == Paint::Kind::Pattern) {
            kind = Kind::Image;
            image = p.image;
            repeat_x = p.repeat_x;
            repeat_y = p.repeat_y;
            smooth = smoothing;
            x1 = image ? image->width : 0;
            y1 = image ? image->height : 0;
            Matrix back;
            if (p.matrix.invert(&back)) to_user = back.times(user);
        } else {
            kind = Kind::Gradient;
            opaque = !p.stops.empty() && std::all_of(p.stops.begin(), p.stops.end(), [](const Paint::Stop &s) { return s.color.a == 255; });
            table.resize(1024);
            size_t s = 0;
            for (size_t i = 0; i < table.size() && !p.stops.empty(); ++i) {
                const double t = static_cast<double>(i) / static_cast<double>(table.size() - 1);
                while (s < p.stops.size() && p.stops[s].at <= t) ++s;
                const auto &a = p.stops[s == 0 ? 0 : s - 1], &b = p.stops[std::min(s, p.stops.size() - 1)];
                const double k = b.at > a.at && s > 0 ? (t - a.at) / (b.at - a.at) : 0;
                auto mix = [k](uint8_t x, uint8_t y) { return byte(x + (y - x) * k); };
                table[i] = pre({mix(a.color.r, b.color.r), mix(a.color.g, b.color.g), mix(a.color.b, b.color.b), mix(a.color.a, b.color.a)});
            }
        }
    }

    void row(int x, int y, int n, uint8_t *out) const {
        if (kind == Kind::Color) {
            for (int i = 0; i < n; ++i) std::memcpy(out + i * 4, color.data(), 4);
            return;
        }
        Point p = to_user.map(x + 0.5, y + 0.5);
        if (kind == Kind::Image && image && std::abs(to_user.a) < 4096 && std::abs(to_user.b) < 4096) {
            pixels(p, n, out);
            return;
        }
        for (int i = 0; i < n; ++i, p.x += to_user.a, p.y += to_user.b) {
            const auto c = kind == Kind::Gradient ? gradient(p) : pixel(p);
            std::memcpy(out + i * 4, c.data(), 4);
        }
    }

 private:
    std::array<uint8_t, 4> gradient(Point p) const {
        const Paint &g = *paint;
        if (g.stops.empty()) return {};
        double t;
        if (g.kind == Paint::Kind::Linear) {
            const double dx = g.x1 - g.x0, dy = g.y1 - g.y0, l = dx * dx + dy * dy;
            if (l == 0) return {};
            t = ((p.x - g.x0) * dx + (p.y - g.y0) * dy) / l;
        } else if (g.kind == Paint::Kind::Conic) {
            t = (std::atan2(p.y - g.y0, p.x - g.x0) - g.r0) / (2 * kPi);
            t -= std::floor(t);
        } else {
            // The largest circle between the two that goes through the point, of those with a radius
            const double dx = g.x1 - g.x0, dy = g.y1 - g.y0, dr = g.r1 - g.r0;
            const double a = dx * dx + dy * dy - dr * dr, px = p.x - g.x0, py = p.y - g.y0;
            const double b = px * dx + py * dy + g.r0 * dr, c = px * px + py * py - g.r0 * g.r0;
            if (dx == 0 && dy == 0 && dr == 0) return {};
            if (std::abs(a) < 1e-12) {
                if (b == 0) return {};
                t = c / (2 * b);
                if (g.r0 + t * dr < 0) return {};
            } else {
                const double q = b * b - a * c;
                if (q < 0) return {};
                const double s = std::sqrt(q);
                t = std::max((b + s) / a, (b - s) / a);
                if (g.r0 + t * dr < 0) t = std::min((b + s) / a, (b - s) / a);
                if (g.r0 + t * dr < 0) return {};
            }
        }
        return table[static_cast<size_t>(std::clamp(std::isfinite(t) ? t : 0.0, 0.0, 1.0) * static_cast<double>(table.size() - 1) + 0.5)];
    }
    const uint8_t *at(int x, int y) const {
        static const uint8_t none[4] = {0, 0, 0, 0};
        const int left = static_cast<int>(std::floor(x0)), top = static_cast<int>(std::floor(y0)), right = static_cast<int>(std::ceil(x1)), bottom = static_cast<int>(std::ceil(y1));
        const int w = right - left, h = bottom - top;
        if (w <= 0 || h <= 0) return none;
        auto wrap = [](int v, int n) { return ((v % n) + n) % n; };
        if (repeat_x) x = left + wrap(x - left, w);
        else if (edges) x = std::clamp(x, left, right - 1);
        else if (x < left || x >= right) return none;
        if (repeat_y) y = top + wrap(y - top, h);
        else if (edges) y = std::clamp(y, top, bottom - 1);
        else if (y < top || y >= bottom) return none;
        if (x < 0 || y < 0 || x >= image->width || y >= image->height) return none;
        return &image->rgba[(static_cast<size_t>(y) * image->width + x) * 4];
    }
    // A row of the image: away from its edges, straight from its pixels.
    void pixels(Point p, int n, uint8_t *out) const {
        const double off = smooth ? 0.5 : 0;
        const int left = std::max(0, static_cast<int>(std::floor(x0))), top = std::max(0, static_cast<int>(std::floor(y0)));
        const int right = std::min(image->width, static_cast<int>(std::ceil(x1))) - 1, bottom = std::min(image->height, static_cast<int>(std::ceil(y1))) - 1;
        const auto stride = static_cast<size_t>(image->width);
        const uint8_t *data = image->rgba.data();
        auto load = [data](size_t at) {
            uint32_t v;
            std::memcpy(&v, data + at * 4, 4);
            return v;
        };
        auto mix = [](uint32_t a, uint32_t b, uint32_t k) {  // two channels at a time
            constexpr uint32_t kOdd = 0x00FF00FF;
            const uint32_t even = (((a & kOdd) * (256 - k) + (b & kOdd) * k) >> 8) & kOdd, odd = ((((a >> 8) & kOdd) * (256 - k) + ((b >> 8) & kOdd) * k)) & ~kOdd;
            return even | odd;
        };
        for (int i = 0; i < n; ++i, p.x += to_user.a, p.y += to_user.b, out += 4) {
            const double fx = p.x - off, fy = p.y - off;
            if (fx >= left && fy >= top && fx < right && fy < bottom) {
                const int ix = static_cast<int>(fx), iy = static_cast<int>(fy);
                const size_t at = static_cast<size_t>(iy) * stride + static_cast<size_t>(ix);
                uint32_t v = load(at);
                if (smooth) {
                    const auto kx = static_cast<uint32_t>((fx - ix) * 256 + 0.5), ky = static_cast<uint32_t>((fy - iy) * 256 + 0.5);
                    if ((kx | ky) != 0) v = mix(mix(v, load(at + 1), kx), mix(load(at + stride), load(at + stride + 1), kx), ky);
                }
                std::memcpy(out, &v, 4);
                continue;
            }
            const auto c = pixel(p);
            std::memcpy(out, c.data(), 4);
        }
    }
    std::array<uint8_t, 4> pixel(Point p) const {
        if (!image || !(std::abs(p.x) < 1e8) || !(std::abs(p.y) < 1e8)) return {};
        if (!smooth) {
            const uint8_t *q = at(static_cast<int>(std::floor(p.x)), static_cast<int>(std::floor(p.y)));
            return {q[0], q[1], q[2], q[3]};
        }
        const double fx = p.x - 0.5, fy = p.y - 0.5;
        const int x = static_cast<int>(std::floor(fx)), y = static_cast<int>(std::floor(fy));
        const int kx = static_cast<int>((fx - x) * 256 + 0.5), ky = static_cast<int>((fy - y) * 256 + 0.5);
        const uint8_t *a = at(x, y);
        if (kx == 0 && ky == 0) return {a[0], a[1], a[2], a[3]};
        const uint8_t *b = at(x + 1, y), *c = at(x, y + 1), *d = at(x + 1, y + 1);
        std::array<uint8_t, 4> out{};
        for (int k = 0; k < 4; ++k)
            out[static_cast<size_t>(k)] = static_cast<uint8_t>(((a[k] * (256 - kx) + b[k] * kx) * (256 - ky) + (c[k] * (256 - kx) + d[k] * kx) * ky + 32768) >> 16);
        return out;
    }
};

// --- putting it on the bitmap ----------------------------------------------------------------------

namespace {

float luminosity(const float *c) { return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; }
void with_luminosity(float *c, float l) {
    const float d = l - luminosity(c);
    for (int i = 0; i < 3; ++i) c[i] += d;
    const float lum = luminosity(c), least = std::min({c[0], c[1], c[2]}), most = std::max({c[0], c[1], c[2]});
    for (int i = 0; i < 3; ++i) {
        if (least < 0) c[i] = lum + (c[i] - lum) * lum / (lum - least);
        if (most > 1) c[i] = lum + (c[i] - lum) * (1 - lum) / (most - lum);
    }
}
float saturation(const float *c) { return std::max({c[0], c[1], c[2]}) - std::min({c[0], c[1], c[2]}); }
void with_saturation(float *c, float s) {
    const float least = std::min({c[0], c[1], c[2]}), range = saturation(c);
    for (int i = 0; i < 3; ++i) c[i] = range > 0 ? (c[i] - least) * s / range : 0;
}

// The blend modes (Compositing and Blending 1): of a colour over a backdrop, neither premultiplied.
enum class Mode { Multiply, Screen, Overlay, Darken, Lighten, Dodge, Burn, HardLight, SoftLight, Difference, Exclusion, Hue, Saturation, Color, Luminosity };
const std::map<std::string, Mode> kModes{{"multiply", Mode::Multiply}, {"screen", Mode::Screen}, {"overlay", Mode::Overlay}, {"darken", Mode::Darken}, {"lighten", Mode::Lighten},
                                         {"color-dodge", Mode::Dodge}, {"color-burn", Mode::Burn}, {"hard-light", Mode::HardLight}, {"soft-light", Mode::SoftLight},
                                         {"difference", Mode::Difference}, {"exclusion", Mode::Exclusion}, {"hue", Mode::Hue}, {"saturation", Mode::Saturation},
                                         {"color", Mode::Color}, {"luminosity", Mode::Luminosity}};
void mixed(Mode mode, const float *b, const float *s, float *out) {
    auto hard = [](float x, float y) { return y <= 0.5f ? x * 2 * y : x + (2 * y - 1) - x * (2 * y - 1); };  // y over x
    switch (mode) {
        case Mode::Hue:
            std::copy(s, s + 3, out);
            with_saturation(out, saturation(b));
            with_luminosity(out, luminosity(b));
            return;
        case Mode::Saturation:
            std::copy(b, b + 3, out);
            with_saturation(out, saturation(s));
            with_luminosity(out, luminosity(b));
            return;
        case Mode::Color:
            std::copy(s, s + 3, out);
            with_luminosity(out, luminosity(b));
            return;
        case Mode::Luminosity:
            std::copy(b, b + 3, out);
            with_luminosity(out, luminosity(s));
            return;
        default: break;
    }
    for (int i = 0; i < 3; ++i) {
        const float x = b[i], y = s[i];
        switch (mode) {
            case Mode::Multiply: out[i] = x * y; break;
            case Mode::Screen: out[i] = x + y - x * y; break;
            case Mode::Overlay: out[i] = hard(y, x); break;
            case Mode::Darken: out[i] = std::min(x, y); break;
            case Mode::Lighten: out[i] = std::max(x, y); break;
            case Mode::Dodge: out[i] = x <= 0 ? 0 : y >= 1 ? 1 : std::min(1.0f, x / (1 - y)); break;
            case Mode::Burn: out[i] = x >= 1 ? 1 : y <= 0 ? 0 : 1 - std::min(1.0f, (1 - x) / y); break;
            case Mode::HardLight: out[i] = hard(x, y); break;
            case Mode::SoftLight: {
                const float d = x <= 0.25f ? ((16 * x - 12) * x + 4) * x : std::sqrt(x);
                out[i] = y <= 0.5f ? x - (1 - 2 * y) * x * (1 - x) : x + (2 * y - 1) * (d - x);
                break;
            }
            case Mode::Difference: out[i] = std::abs(x - y); break;
            default: out[i] = x + y - 2 * x * y; break;
        }
    }
}
// Those that change what the shape does not cover
bool everywhere(const std::string &op) {
    return op == "copy" || op == "source-in" || op == "source-out" || op == "destination-in" || op == "destination-atop";
}

}  // namespace

void Canvas::blend(const Mask &given, const Sampler &with, double alpha, const std::string &op) {
    ++version_;
    const State &st = state_;
    Mask all;
    const Mask *mask = &given;
    if (everywhere(op) && (given.empty() || given.x > st.cx0 || given.y > st.cy0 || given.w < st.cx1 - st.cx0 || given.h < st.cy1 - st.cy0)) {
        all = {st.cx0, st.cy0, st.cx1 - st.cx0, st.cy1 - st.cy0, {}};
        if (all.empty()) return;
        all.a.assign(static_cast<size_t>(all.w) * all.h, 0);
        for (int y = 0; y < given.h; ++y) {
            uint8_t *to = &all.a[static_cast<size_t>(given.y - all.y + y) * all.w + (given.x - all.x)];
            if (given.a.empty()) std::fill_n(to, given.w, uint8_t{255});
            else std::copy_n(&given.a[static_cast<size_t>(y) * given.w], given.w, to);
        }
        mask = &all;
    }
    if (mask->empty()) return;
    const int ga = static_cast<int>(std::clamp(alpha, 0.0, 1.0) * 255 + 0.5);
    const auto mode = kModes.find(op);
    const bool over = op == "source-over";
    std::vector<uint8_t> line(static_cast<size_t>(mask->w) * 4), full;
    if (mask->a.empty()) full.assign(static_cast<size_t>(mask->w), 255);
    // An opaque colour, or what takes away all of it, over whole pixels is written as it is.
    const bool plain = over && ga == 255 && with.kind == Sampler::Kind::Color && with.opaque;
    const bool takes = op == "destination-out" && with.kind == Sampler::Kind::Color && with.opaque && !opaque_;
    if (with.kind == Sampler::Kind::Color) with.row(0, 0, mask->w, line.data());
    for (int y = 0; y < mask->h; ++y) {
        const int py = mask->y + y;
        const uint8_t *m = full.empty() ? &mask->a[static_cast<size_t>(y) * mask->w] : full.data();
        const uint8_t *cut = st.clip ? &(*st.clip)[static_cast<size_t>(py) * width_ + mask->x] : nullptr;
        // Only the part of the row with something in it
        int from = 0, to = mask->w;
        if (mask == &given && full.empty() && !everywhere(op)) {
            while (from < to && m[from] == 0) ++from;
            while (to > from && m[to - 1] == 0) --to;
            if (from == to) continue;
        }
        if (with.kind != Sampler::Kind::Color) with.row(mask->x + from, py, to - from, line.data());
        uint8_t *d = &pixels_[(static_cast<size_t>(py) * width_ + mask->x + from) * 4];
        const uint8_t *s = line.data();
        if (plain && cut == nullptr && !full.empty()) {
            std::memcpy(d, s, static_cast<size_t>(to - from) * 4);
            continue;
        }
        if (takes) {
            for (int x = from; x < to; ++x, d += 4) {
                const int gone = cut != nullptr ? over255(over255(m[x] * ga) * cut[x]) : over255(m[x] * ga);
                for (int k = 0; k < 4; ++k) d[k] = static_cast<uint8_t>(over255(d[k] * (255 - gone)));
            }
            continue;
        }
        for (int x = from; x < to; ++x, d += 4, s += 4) {
            int c = ga == 255 ? m[x] : over255(m[x] * ga);
            const int clip = cut != nullptr ? cut[x] : 255;
            if (over) {
                if (clip != 255) c = over255(c * clip);
                if (c == 0) continue;
                const int sa = over255(s[3] * c), keep = 255 - sa;
                if (c == 255 && sa == 255) {
                    std::memcpy(d, s, 4);
                    continue;
                }
                uint32_t from, to;
                std::memcpy(&from, s, 4);
                std::memcpy(&to, d, 4);
                to = (c == 255 ? from : scaled(from, static_cast<uint32_t>(c))) + scaled(to, static_cast<uint32_t>(keep));  // (no colour is above its alpha: no carry)
                std::memcpy(d, &to, 4);
                continue;
            }
            if (clip == 0) continue;
            float sc[4], dc[4], r[4];
            for (int k = 0; k < 4; ++k) sc[k] = static_cast<float>(s[k]) * c / 65025.0f, dc[k] = d[k] / 255.0f;
            const float sa = sc[3], da = dc[3];
            if (mode != kModes.end()) {
                float b0[3], s0[3], o[3];
                for (int k = 0; k < 3; ++k) b0[k] = da > 0 ? std::min(1.0f, dc[k] / da) : 0, s0[k] = sa > 0 ? std::min(1.0f, sc[k] / sa) : 0;
                mixed(mode->second, b0, s0, o);
                for (int k = 0; k < 3; ++k) r[k] = (1 - da) * sc[k] + (1 - sa) * dc[k] + sa * da * o[k];
                r[3] = sa + da - sa * da;
            } else {
                float fs = 1, fd = 0;  // copy
                if (op == "source-in") fs = da, fd = 0;
                else if (op == "source-out") fs = 1 - da, fd = 0;
                else if (op == "source-atop") fs = da, fd = 1 - sa;
                else if (op == "destination-over") fs = 1 - da, fd = 1;
                else if (op == "destination-in") fs = 0, fd = sa;
                else if (op == "destination-out") fs = 0, fd = 1 - sa;
                else if (op == "destination-atop") fs = 1 - da, fd = sa;
                else if (op == "lighter") fs = 1, fd = 1;
                else if (op == "xor") fs = 1 - da, fd = 1 - sa;
                for (int k = 0; k < 4; ++k) r[k] = std::min(1.0f, sc[k] * fs + dc[k] * fd);
            }
            const float k1 = static_cast<float>(clip) / 255.0f;
            for (int k = 0; k < 4; ++k) d[k] = byte((r[k] * k1 + dc[k] * (1 - k1)) * 255);
            if (opaque_) d[3] = 255;
        }
    }
}

void Canvas::shadow_of(const Mask &mask, const Sampler &with) {
    const auto cover_at = [&mask](int x, int y) { return mask.a.empty() ? 255.0f : static_cast<float>(mask.a[static_cast<size_t>(y) * mask.w + x]); };
    const State &st = state_;
    if (st.shadow.a == 0 || (st.shadow_blur <= 0 && st.shadow_x == 0 && st.shadow_y == 0) || mask.empty()) return;
    const double sigma = std::min(st.shadow_blur, 300.0) / 2;
    const int pad = sigma > 0.2 ? static_cast<int>(std::ceil(sigma * 3)) : 0;
    Mask cast{mask.x - pad, mask.y - pad, mask.w + 2 * pad, mask.h + 2 * pad, {}};
    std::vector<float> a(static_cast<size_t>(cast.w) * cast.h);
    std::vector<uint8_t> line(static_cast<size_t>(mask.w) * 4);
    for (int y = 0; y < mask.h; ++y) {
        if (!with.opaque) with.row(mask.x, mask.y + y, mask.w, line.data());
        for (int x = 0; x < mask.w; ++x)
            a[static_cast<size_t>(y + pad) * cast.w + x + pad] = cover_at(x, y) * (with.opaque ? 1.0f : line[static_cast<size_t>(x) * 4 + 3] / 255.0f);
    }
    if (sigma > 3) {  // three running means are as good as the curve, however wide
        std::vector<float> line;
        auto pass = [&](int n, int lines, size_t step, size_t next, int from, int to) {  // the mean of [-from, to]
            line.resize(static_cast<size_t>(n));
            const float k = 1.0f / static_cast<float>(from + to + 1);
            for (int j = 0; j < lines; ++j) {
                float *at = &a[static_cast<size_t>(j) * next];
                for (int i = 0; i < n; ++i) line[static_cast<size_t>(i)] = at[static_cast<size_t>(i) * step];
                double sum = 0;
                for (int i = 0; i < std::min(to, n); ++i) sum += line[static_cast<size_t>(i)];
                for (int i = 0; i < n; ++i) {
                    if (i + to < n) sum += line[static_cast<size_t>(i + to)];
                    if (i - from > 0) sum -= line[static_cast<size_t>(i - from - 1)];
                    at[static_cast<size_t>(i) * step] = static_cast<float>(sum) * k;
                }
            }
        };
        // (the sizes of CSS filter effects' feGaussianBlur)
        const int d = std::max(1, static_cast<int>(sigma * 3 * std::sqrt(2 * kPi) / 4 + 0.5)), h = d / 2;
        for (int i = 0; i < 3; ++i) {
            const int from = d % 2 != 0 || i == 2 ? h : i == 0 ? h : h - 1, to = d % 2 != 0 || i == 2 ? h : i == 0 ? h - 1 : h;
            pass(cast.w, cast.h, 1, static_cast<size_t>(cast.w), from, to);
            pass(cast.h, cast.w, static_cast<size_t>(cast.w), 1, from, to);
        }
    } else if (pad > 0) {
        std::vector<float> k(static_cast<size_t>(pad) + 1), b(a.size());
        float sum = 0;
        for (int i = 0; i <= pad; ++i) k[i] = static_cast<float>(std::exp(-i * i / (2 * sigma * sigma))), sum += i == 0 ? k[i] : 2 * k[i];
        for (float &v : k) v /= sum;
        auto pass = [&](const std::vector<float> &from, std::vector<float> &to, int n, int lines, size_t step, size_t next) {
            for (int j = 0; j < lines; ++j)
                for (int i = 0; i < n; ++i) {
                    float v = 0;
                    for (int q = std::max(-pad, -i); q <= std::min(pad, n - 1 - i); ++q) v += from[j * next + (i + q) * step] * k[static_cast<size_t>(std::abs(q))];
                    to[j * next + i * step] = v;
                }
        };
        pass(a, b, cast.w, cast.h, 1, static_cast<size_t>(cast.w));
        pass(b, a, cast.h, cast.w, static_cast<size_t>(cast.w), 1);
    }
    // Moved, and cut to the clip's bounds
    const int dx = static_cast<int>(std::lround(std::clamp(st.shadow_x, -1e5, 1e5))), dy = static_cast<int>(std::lround(std::clamp(st.shadow_y, -1e5, 1e5)));
    const int x0 = std::max(st.cx0, cast.x + dx), y0 = std::max(st.cy0, cast.y + dy), x1 = std::min(st.cx1, cast.x + dx + cast.w), y1 = std::min(st.cy1, cast.y + dy + cast.h);
    if (x1 <= x0 || y1 <= y0) return;
    Mask out{x0, y0, x1 - x0, y1 - y0, {}};
    out.a.resize(static_cast<size_t>(out.w) * out.h);
    for (int y = 0; y < out.h; ++y)
        for (int x = 0; x < out.w; ++x) out.a[static_cast<size_t>(y) * out.w + x] = byte(a[static_cast<size_t>(y0 - cast.y - dy + y) * cast.w + (x0 - cast.x - dx + x)]);
    blend(out, Sampler(st.shadow), st.alpha, st.op);
}

void Canvas::paint(const Mask &mask, const Sampler &with) {
    shadow_of(mask, with);
    blend(mask, with, state_.alpha, state_.op);
}

void Canvas::fill(const Path &p, const Matrix &m, bool even_odd) {
    Matrix back;
    if (!state_.matrix.invert(&back)) return;
    paint(cover(p.flatten(m), even_odd), Sampler(*state_.fill, back, state_.smoothing));
}
void Canvas::stroke(const Path &p, const Matrix &m) {
    Matrix back;
    if (!state_.matrix.invert(&back)) return;
    paint(cover(outline(p, m), false), Sampler(*state_.stroke, back, state_.smoothing));
}
void Canvas::clip(const Path &p, const Matrix &m, bool even_odd) {
    const Mask mask = cover(p.flatten(m), even_odd);
    State &st = state_;
    if (mask.empty()) {
        st.cx1 = st.cx0;
        st.cy1 = st.cy0;
        return;
    }
    st.cx0 = mask.x, st.cy0 = mask.y, st.cx1 = mask.x + mask.w, st.cy1 = mask.y + mask.h;
    if (!st.clip && std::all_of(mask.a.begin(), mask.a.end(), [](uint8_t v) { return v == 255; })) return;
    auto all = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(width_) * height_);
    for (int y = 0; y < mask.h; ++y)
        for (int x = 0; x < mask.w; ++x) {
            const size_t at = static_cast<size_t>(mask.y + y) * width_ + mask.x + x;
            const int v = mask.a[static_cast<size_t>(y) * mask.w + x];
            (*all)[at] = static_cast<uint8_t>(st.clip ? over255(v * (*st.clip)[at]) : v);
        }
    st.clip = std::move(all);
}
void Canvas::fill_rect(double x, double y, double w, double h) {
    Mask mask;
    Matrix back;
    if (whole(state_.matrix, x, y, w, h, &mask)) {
        if (state_.matrix.invert(&back)) paint(mask, Sampler(*state_.fill, back, state_.smoothing));
        return;
    }
    Path p;
    p.rect(state_.matrix, x, y, w, h);
    fill(p, {}, false);
}
void Canvas::stroke_rect(double x, double y, double w, double h) {
    Path p;
    if (w != 0 && h != 0) {
        p.rect(state_.matrix, x, y, w, h);
    } else if (w != 0 || h != 0) {
        p.move(state_.matrix.map(x, y));
        p.line(state_.matrix.map(x + w, y + h));
    }
    stroke(p, {});
}
void Canvas::clear_rect(double x, double y, double w, double h) {
    Mask mask;
    if (!state_.clip && !opaque_ && whole(state_.matrix, x, y, w, h, &mask)) {
        for (int v = 0; v < mask.h; ++v) std::memset(&pixels_[(static_cast<size_t>(mask.y + v) * width_ + mask.x) * 4], 0, static_cast<size_t>(mask.w) * 4);
        ++version_;
        return;
    }
    Path p;
    p.rect(state_.matrix, x, y, w, h);
    blend(cover(p.flatten({}), false), Sampler(Rgba{0, 0, 0, 255}), 1, "destination-out");
}
bool Canvas::contains(const Path &p, const Matrix &m, double x, double y, bool even_odd, bool stroked) const {
    if (!std::isfinite(x) || !std::isfinite(y)) return false;
    int wind = 0, cuts = 0;
    for (const auto &c : stroked ? outline(p, m) : p.flatten(m)) {
        for (size_t i = 0; i < c.points.size(); ++i) {
            const Point &a = c.points[i], &b = c.points[(i + 1) % c.points.size()];
            if ((a.y <= y) == (b.y <= y)) {
                if (a.y == y && b.y == y && x >= std::min(a.x, b.x) && x <= std::max(a.x, b.x)) return true;  // on it
                continue;
            }
            const double at = a.x + (y - a.y) * (b.x - a.x) / (b.y - a.y);
            if (std::abs(at - x) < 1e-9) return true;
            if (at > x) wind += a.y < b.y ? 1 : -1, ++cuts;
        }
    }
    return even_odd && !stroked ? cuts % 2 != 0 : wind != 0;
}

void Canvas::draw_image(const std::shared_ptr<const Bitmap> &image, double sx, double sy, double sw, double sh, double dx, double dy, double dw, double dh) {
    if (!image || sw == 0 || sh == 0 || dw == 0 || dh == 0) return;
    if (sw < 0) sx += sw, sw = -sw, dx += dw, dw = -dw;
    if (sh < 0) sy += sh, sh = -sh, dy += dh, dh = -dh;
    // Of what there is of the image
    const double kx = dw / sw, ky = dh / sh;
    const double x0 = std::max(0.0, sx), y0 = std::max(0.0, sy), x1 = std::min<double>(image->width, sx + sw), y1 = std::min<double>(image->height, sy + sh);
    if (x1 <= x0 || y1 <= y0) return;
    dx += (x0 - sx) * kx, dy += (y0 - sy) * ky, dw = (x1 - x0) * kx, dh = (y1 - y0) * ky;
    const Matrix place = state_.matrix.times({kx, 0, 0, ky, dx - x0 * kx, dy - y0 * ky});  // from the image to pixels
    Sampler s;
    s.kind = Sampler::Kind::Image;
    s.image = image;
    s.smooth = state_.smoothing;
    s.edges = true;
    s.x0 = x0, s.y0 = y0, s.x1 = x1, s.y1 = y1;
    if (!place.invert(&s.to_user)) return;
    // Drawn much smaller, each pixel has many of the image's: it is made smaller first, whole pixels into one.
    const double shrink = std::min(std::hypot(s.to_user.a, s.to_user.b), std::hypot(s.to_user.c, s.to_user.d));
    if (const int by = static_cast<int>(std::min(64.0, shrink)); s.smooth && by >= 2) {
        if (reduced_from_ != image || reduced_by_ != by) {
            Bitmap small{(image->width + by - 1) / by, (image->height + by - 1) / by, {}};
            small.rgba.resize(static_cast<size_t>(small.width) * small.height * 4);
            for (int y = 0; y < small.height; ++y)
                for (int x = 0; x < small.width; ++x) {
                    int sum[4] = {0, 0, 0, 0}, n = 0;
                    for (int v = y * by; v < std::min(image->height, (y + 1) * by); ++v)
                        for (int u = x * by; u < std::min(image->width, (x + 1) * by); ++u, ++n)
                            for (int k = 0; k < 4; ++k) sum[k] += image->rgba[(static_cast<size_t>(v) * image->width + u) * 4 + k];
                    for (int k = 0; k < 4; ++k) small.rgba[(static_cast<size_t>(y) * small.width + x) * 4 + k] = static_cast<uint8_t>((sum[k] + n / 2) / n);
                }
            reduced_ = std::make_shared<const Bitmap>(std::move(small));
            reduced_from_ = image;
            reduced_by_ = by;
        }
        s.image = reduced_;
        const double k = 1.0 / by;
        s.to_user = Matrix{k, 0, 0, k, 0, 0}.times(s.to_user);
        s.x0 *= k, s.y0 *= k, s.x1 *= k, s.y1 *= k;
    }
    Mask mask;
    if (!whole(state_.matrix, dx, dy, dw, dh, &mask)) {
        Path p;
        p.rect(state_.matrix, dx, dy, dw, dh);
        mask = cover(p.flatten({}), false);
    }
    paint(mask, s);
}

TextSize Canvas::advance(const TextSource &source, const std::string &text) const {
    TextSize t = source ? source(state_.font, text, 1, nullptr) : TextSize{};
    if (state_.letter_spacing != 0) {
        size_t n = 0;
        for (char c : text) n += (static_cast<unsigned char>(c) & 0xC0) != 0x80;
        t.width += static_cast<float>(state_.letter_spacing * static_cast<double>(n));
    }
    return t;
}

Point Canvas::anchor(const TextSize &size) const {
    const State &st = state_;
    const bool rtl = st.direction == "rtl";
    const std::string align = st.align == "start" ? (rtl ? "right" : "left") : st.align == "end" ? (rtl ? "left" : "right") : st.align;
    const double left = align == "center" ? -size.width / 2 : align == "right" ? -size.width : 0;
    const double down = st.baseline == "top" ? size.em_ascent : st.baseline == "hanging" ? size.ascent * 0.8 : st.baseline == "middle" ? size.em_ascent - st.font.size / 2
                      : st.baseline == "bottom" ? size.em_ascent - st.font.size : st.baseline == "ideographic" ? -size.descent : 0;
    return {left, down};
}

TextExtent Canvas::measure(const TextSource &source, const std::string &text) const {
    TextExtent out;
    if (!source) return out;
    std::vector<Glyph> glyphs;
    const TextSize size = advance(source, text);
    const float scale = std::min(1.0f, 400 / std::max(1.0f, state_.font.size));
    source(state_.font, text, scale, &glyphs);
    const Point at = anchor(size);
    out.width = size.width;
    out.font_up = size.ascent - at.y;
    out.font_down = size.descent + at.y;
    double x0 = 1e9, y0 = 1e9, x1 = -1e9, y1 = -1e9;
    size_t index = 0;
    for (const Glyph &g : glyphs) {
        const double x = at.x + g.pen + g.left / scale + state_.letter_spacing * static_cast<double>(index++), y = at.y + g.top / scale;
        if (g.w <= 0 || g.h <= 0) continue;
        x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x + g.w / scale), y1 = std::max(y1, y + g.h / scale);
    }
    if (x1 > x0) out.left = -x0, out.right = x1, out.up = -y0, out.down = y1;
    return out;
}

namespace {

// How far each place is from the nearest with `in`, squared (Felzenszwalb and Huttenlocher).
std::vector<float> distances(const std::vector<uint8_t> &in, bool of, int w, int h) {
    constexpr float kNone = 1e12f;
    std::vector<float> d(in.size());
    for (size_t i = 0; i < in.size(); ++i) d[i] = (in[i] >= 128) == of ? 0 : kNone;
    const auto most = static_cast<size_t>(std::max(w, h));
    std::vector<float> f(most), edge(most + 1);
    std::vector<int> low(most);
    auto pass = [&](float *at, int n, size_t step) {
        for (int i = 0; i < n; ++i) f[static_cast<size_t>(i)] = at[static_cast<size_t>(i) * step];
        int k = 0;
        low[0] = 0, edge[0] = -kNone, edge[1] = kNone;
        for (int q = 1; q < n; ++q) {
            float s;
            for (;;) {
                const int v = low[static_cast<size_t>(k)];
                s = ((f[static_cast<size_t>(q)] + static_cast<float>(q * q)) - (f[static_cast<size_t>(v)] + static_cast<float>(v * v))) / static_cast<float>(2 * (q - v));
                if (s > edge[static_cast<size_t>(k)] || k == 0) break;
                --k;
            }
            if (s > edge[static_cast<size_t>(k)]) ++k;
            low[static_cast<size_t>(k)] = q, edge[static_cast<size_t>(k)] = s, edge[static_cast<size_t>(k) + 1] = kNone;
        }
        for (int q = 0, j = 0; q < n; ++q) {
            while (j < k && edge[static_cast<size_t>(j) + 1] < static_cast<float>(q)) ++j;
            const int v = low[static_cast<size_t>(j)];
            at[static_cast<size_t>(q) * step] = static_cast<float>((q - v) * (q - v)) + f[static_cast<size_t>(v)];
        }
    };
    for (int x = 0; x < w; ++x) pass(&d[static_cast<size_t>(x)], h, static_cast<size_t>(w));
    for (int y = 0; y < h; ++y) pass(&d[static_cast<size_t>(y) * w], w, 1);
    return d;
}

// The stroke of a letter whose picture is `fine` times as large as it is drawn: what is within `half` (of the
// drawn size) of its edge.
Glyph outlined(const Glyph &g, int fine, double half) {
    const float reach = static_cast<float>(half * fine);
    const int pad = static_cast<int>(std::ceil(half)) + 1;
    const int left = static_cast<int>(std::floor(g.left / static_cast<float>(fine))) - pad, top = static_cast<int>(std::floor(g.top / static_cast<float>(fine))) - pad;
    const int dx = static_cast<int>(g.left) - left * fine, dy = static_cast<int>(g.top) - top * fine;
    Glyph out{g.pen, (dx + g.w + pad * fine + fine - 1) / fine, (dy + g.h + pad * fine + fine - 1) / fine, static_cast<float>(left), static_cast<float>(top), nullptr};
    const int w = out.w * fine, h = out.h * fine;
    std::vector<uint8_t> large(static_cast<size_t>(w) * h, 0), alpha(static_cast<size_t>(out.w) * out.h);
    for (int y = 0; y < g.h; ++y) std::copy_n(&(*g.alpha)[static_cast<size_t>(y) * g.w], g.w, &large[static_cast<size_t>(y + dy) * w + dx]);
    const auto to_ink = distances(large, true, w, h), to_paper = distances(large, false, w, h);
    for (int y = 0; y < out.h; ++y)
        for (int x = 0; x < out.w; ++x) {
            float sum = 0;
            for (int v = 0; v < fine; ++v)
                for (int u = 0; u < fine; ++u) {
                    const size_t at = static_cast<size_t>(y * fine + v) * w + x * fine + u;
                    const float d = std::sqrt(std::max(to_ink[at], to_paper[at])) - 0.5f;  // from the edge between them
                    sum += std::clamp(reach - d + 0.5f, 0.0f, 1.0f);
                }
            alpha[static_cast<size_t>(y) * out.w + x] = byte(sum * 255 / static_cast<float>(fine * fine));
        }
    out.alpha = std::make_shared<const std::vector<uint8_t>>(std::move(alpha));
    return out;
}

}  // namespace

void Canvas::draw_text(const TextSource &source, const std::string &text, double x, double y, double max_width, bool stroked) {
    Matrix back;
    if (!source || text.empty() || !state_.matrix.invert(&back) || !std::isfinite(x) || !std::isfinite(y)) return;
    const TextSize size = advance(source, text);
    Matrix m = state_.matrix.times({1, 0, 0, 1, x, y});
    if (std::isfinite(max_width)) {
        if (max_width <= 0) return;
        if (size.width > max_width) m = m.times({max_width / size.width, 0, 0, 1, 0, 0});
    }
    const State &st = state_;
    const Point from_here = anchor(size);
    m = m.times({1, 0, 0, 1, from_here.x, from_here.y});
    const double sx = std::hypot(m.a, m.b), sy = std::hypot(m.c, m.d);
    if (!(st.font.size > 0) || !std::isfinite(sx) || !std::isfinite(sy)) return;
    // At the size it is drawn, up to a point: larger letters are stretched
    const float scale = static_cast<float>(std::min(std::max({sx, sy, 0.01}), (stroked ? 500.0 : 1000.0) / std::max(st.font.size, 1.0f)));
    std::vector<Glyph> glyphs;
    const float tall = st.font.size * scale;
    const int fine = !stroked || tall > 250 ? 1 : tall > 120 ? 2 : 4;  // outlines are found in larger letters
    source(st.font, text, scale * static_cast<float>(fine), &glyphs);
    const double grow = stroked ? std::clamp(st.line_width * scale / 2, 0.0, 40.0) : 0;  // the stroke: what is this near the letters' edges
    const bool plain = std::abs(m.b) < 1e-9 && std::abs(m.c) < 1e-9 && std::abs(m.a - scale) < 1e-4 && std::abs(m.d - scale) < 1e-4;
    Mask mask{st.cx0, st.cy0, st.cx1 - st.cx0, st.cy1 - st.cy0, {}};
    if (mask.empty()) return;
    int bx0 = mask.w, by0 = mask.h, bx1 = 0, by1 = 0;
    mask.a.assign(static_cast<size_t>(mask.w) * mask.h, 0);
    size_t index = 0;
    for (Glyph &g : glyphs) {
        const double pen = g.pen + st.letter_spacing * static_cast<double>(index++);
        if (g.w <= 0 || g.h <= 0) continue;
        if (stroked) {
            g = outlined(g, fine, grow);
        }
        if (plain) {
            const Point at = m.map(pen, 0);
            if (!(std::abs(at.x) < 1e6 && std::abs(at.y) < 1e6)) continue;
            const int ox = static_cast<int>(std::lround(at.x)) + static_cast<int>(std::lround(g.left)) - mask.x, oy = static_cast<int>(std::lround(at.y)) + static_cast<int>(std::lround(g.top)) - mask.y;
            for (int v = std::max(0, -oy); v < std::min(g.h, mask.h - oy); ++v)
                for (int u = std::max(0, -ox); u < std::min(g.w, mask.w - ox); ++u) {
                    uint8_t &to = mask.a[static_cast<size_t>(oy + v) * mask.w + ox + u];
                    to = std::max(to, (*g.alpha)[static_cast<size_t>(v) * g.w + u]);
                }
            bx0 = std::min(bx0, ox), by0 = std::min(by0, oy), bx1 = std::max(bx1, ox + g.w), by1 = std::max(by1, oy + g.h);
            continue;
        }
        // Turned or stretched: each pixel looks up the letter's picture
        const Matrix to = m.times({1.0 / scale, 0, 0, 1.0 / scale, pen + g.left / scale, g.top / scale});
        Matrix from;
        if (!to.invert(&from)) continue;
        double lx = 1e9, ly = 1e9, hx = -1e9, hy = -1e9;
        for (const Point q : {to.map(0, 0), to.map(g.w, 0), to.map(0, g.h), to.map(g.w, g.h)}) lx = std::min(lx, q.x), ly = std::min(ly, q.y), hx = std::max(hx, q.x), hy = std::max(hy, q.y);
        lx = std::max(lx, -kFar), ly = std::max(ly, -kFar), hx = std::min(hx, kFar), hy = std::min(hy, kFar);
        if (!(lx < hx && ly < hy)) continue;
        const int x0 = std::max(mask.x, static_cast<int>(std::floor(lx)) - 1), y0 = std::max(mask.y, static_cast<int>(std::floor(ly)) - 1);
        const int x1 = std::min(mask.x + mask.w, static_cast<int>(std::ceil(hx)) + 1), y1 = std::min(mask.y + mask.h, static_cast<int>(std::ceil(hy)) + 1);
        auto a = [&](int u, int v) { return u < 0 || v < 0 || u >= g.w || v >= g.h ? 0 : static_cast<int>((*g.alpha)[static_cast<size_t>(v) * g.w + u]); };
        for (int py = y0; py < y1; ++py)
            for (int px = x0; px < x1; ++px) {
                const Point q = from.map(px + 0.5, py + 0.5);
                const double fu = q.x - 0.5, fv = q.y - 0.5;
                const int u = static_cast<int>(std::floor(fu)), v = static_cast<int>(std::floor(fv));
                if (u < -1 || v < -1 || u >= g.w || v >= g.h) continue;
                const double ku = fu - u, kv = fv - v;
                const uint8_t c = byte((a(u, v) * (1 - ku) + a(u + 1, v) * ku) * (1 - kv) + (a(u, v + 1) * (1 - ku) + a(u + 1, v + 1) * ku) * kv);
                uint8_t &at = mask.a[static_cast<size_t>(py - mask.y) * mask.w + px - mask.x];
                at = std::max(at, c);
            }
        bx0 = std::min(bx0, x0 - mask.x), by0 = std::min(by0, y0 - mask.y), bx1 = std::max(bx1, x1 - mask.x), by1 = std::max(by1, y1 - mask.y);
    }
    bx0 = std::max(0, bx0), by0 = std::max(0, by0), bx1 = std::min(mask.w, bx1), by1 = std::min(mask.h, by1);
    if (bx1 <= bx0 || by1 <= by0) return;
    Mask used{mask.x + bx0, mask.y + by0, bx1 - bx0, by1 - by0, {}};
    used.a.resize(static_cast<size_t>(used.w) * used.h);
    for (int v = 0; v < used.h; ++v) std::copy_n(&mask.a[static_cast<size_t>(by0 + v) * mask.w + bx0], used.w, &used.a[static_cast<size_t>(v) * used.w]);
    paint(used, Sampler(stroked ? *st.stroke : *st.fill, back, st.smoothing));
}

std::vector<uint8_t> Canvas::get(int x, int y, int w, int h) const {
    std::vector<uint8_t> out(static_cast<size_t>(w) * h * 4);
    for (int v = std::max(0, -y); v < h && y + v < height_; ++v)
        for (int u = std::max(0, -x); u < w && x + u < width_; ++u) {
            const uint8_t *s = &pixels_[(static_cast<size_t>(y + v) * width_ + x + u) * 4];
            uint8_t *d = &out[(static_cast<size_t>(v) * w + u) * 4];
            const int a = s[3];
            if (a == 255) std::memcpy(d, s, 4);
            else if (a != 0) {
                for (int k = 0; k < 3; ++k) d[k] = static_cast<uint8_t>(std::min(255, (s[k] * 255 + a / 2) / a));
                d[3] = s[3];
            }
        }
    return out;
}
void Canvas::put(const uint8_t *rgba, int w, int h, int x, int y, int fx, int fy, int fw, int fh) {
    if (fw < 0) fx += fw, fw = -fw;
    if (fh < 0) fy += fh, fh = -fh;
    const int u0 = std::max({0, fx, -x}), v0 = std::max({0, fy, -y}), u1 = std::min({w, fx + fw, width_ - x}), v1 = std::min({h, fy + fh, height_ - y});
    for (int v = v0; v < v1; ++v)
        for (int u = u0; u < u1; ++u) {
            const uint8_t *s = rgba + (static_cast<size_t>(v) * w + u) * 4;
            uint8_t *d = &pixels_[(static_cast<size_t>(y + v) * width_ + x + u) * 4];
            for (int k = 0; k < 3; ++k) d[k] = static_cast<uint8_t>(over255(s[k] * s[3]));
            d[3] = opaque_ ? 255 : s[3];
        }
    ++version_;
}

// --- text and colours read -------------------------------------------------------------------------

bool Font::parse(const std::string &css) {
    Font f;
    f.families.clear();
    size_t i = 0;
    bool sized = false;
    while (i < css.size()) {
        while (i < css.size() && std::isspace(static_cast<unsigned char>(css[i]))) ++i;
        if (sized) break;
        const size_t from = i;
        while (i < css.size() && !std::isspace(static_cast<unsigned char>(css[i]))) ++i;
        std::string word = css.substr(from, i - from);
        for (char &c : word) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (word.empty()) break;
        if (word == "italic" || word == "oblique") f.italic = true;
        else if (word == "bold" || word == "bolder") f.weight = 700;
        else if (word == "lighter") f.weight = 300;
        else if (word == "normal" || word == "small-caps" || word.find("condensed") != std::string::npos || word.find("expanded") != std::string::npos) continue;
        else {
            char *end = nullptr;
            const double v = std::strtod(word.c_str(), &end);
            const std::string unit(end);
            if (end == word.c_str()) {
                static const std::map<std::string, float> named{{"xx-small", 9.f}, {"x-small", 10.f}, {"small", 13.f}, {"medium", 16.f}, {"large", 18.f}, {"x-large", 24.f}, {"xx-large", 32.f}};
                const auto it = named.find(word.substr(0, word.find('/')));
                if (it == named.end()) return false;
                f.size = it->second;
                sized = true;
            } else if (unit.empty() && v >= 1 && v <= 1000) {
                f.weight = static_cast<int>(v);
            } else {
                const std::string u = unit.substr(0, unit.find('/'));
                const double k = u == "px" ? 1 : u == "pt" ? 96.0 / 72 : u == "em" || u == "rem" ? 16 : u == "%" ? 0.16 : u == "in" ? 96 : u == "cm" ? 96 / 2.54 : u == "mm" ? 96 / 25.4 : u == "pc" ? 16 : u == "vh" ? 7.2 : u == "vw" ? 12.8 : 0;
                if (k == 0 || v < 0) return false;
                f.size = static_cast<float>(std::min(v * k, 10000.0));
                sized = true;
                if (word.back() == '/') {  // the line height may stand apart: "12px/ 14px"
                    while (i < css.size() && std::isspace(static_cast<unsigned char>(css[i]))) ++i;
                    while (i < css.size() && !std::isspace(static_cast<unsigned char>(css[i]))) ++i;
                }
            }
        }
    }
    if (!sized || i >= css.size()) return false;
    f.families = css.substr(i);
    *this = f;
    return true;
}

bool parse_color(const std::string &css, Rgba *out) {
    std::string s;
    for (char c : css) s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    s.erase(0, std::min(s.size(), s.find_first_not_of(" \t\n\r")));
    if (!s.empty() && s[0] == '#') {
        const size_t n = s.size() - 1;
        if ((n != 3 && n != 4 && n != 6 && n != 8) || s.find_first_not_of("0123456789abcdef", 1) != std::string::npos) return false;
        auto digit = [&](size_t i) { return static_cast<uint8_t>(s[1 + i] <= '9' ? s[1 + i] - '0' : s[1 + i] - 'a' + 10); };
        auto part = [&](size_t i) { return n < 6 ? static_cast<uint8_t>(digit(i) * 17) : static_cast<uint8_t>(digit(2 * i) * 16 + digit(2 * i + 1)); };
        *out = {part(0), part(1), part(2), n == 4 || n == 8 ? part(3) : uint8_t{255}};
        return true;
    }
    const size_t open = s.find('(');
    if (open != std::string::npos && s.back() == ')') {
        const std::string fn = s.substr(0, open);
        double v[4] = {0, 0, 0, 1};
        int n = 0;
        for (size_t i = open + 1; i < s.size() && n < 4;) {
            if (std::strchr(" ,/)", s[i]) != nullptr) {
                ++i;
                continue;
            }
            char *end = nullptr;
            v[n] = std::strtod(s.c_str() + i, &end);
            if (end == s.c_str() + i) return false;
            i = static_cast<size_t>(end - s.c_str());
            if (s[i] == '%') v[n] = n == 3 ? v[n] / 100 : fn.rfind("rgb", 0) == 0 ? v[n] * 2.55 : v[n] / 100, ++i;
            else if (s.compare(i, 3, "deg") == 0) i += 3;
            ++n;
        }
        if (n < 3) return false;
        const uint8_t a = byte(v[3] * 255);
        if (fn == "rgb" || fn == "rgba") {
            *out = {byte(v[0]), byte(v[1]), byte(v[2]), a};
            return true;
        }
        if (fn == "hsl" || fn == "hsla") {
            const double h = std::fmod(std::fmod(v[0], 360) + 360, 360) / 30, sat = std::clamp(v[1], 0.0, 1.0), l = std::clamp(v[2], 0.0, 1.0);
            auto f = [&](double k0) {
                const double k = std::fmod(k0 + h, 12);
                return byte((l - sat * std::min(l, 1 - l) * std::max(-1.0, std::min({k - 3, 9 - k, 1.0}))) * 255);
            };
            *out = {f(0), f(8), f(4), a};
            return true;
        }
        return false;
    }
    static const std::map<std::string, uint32_t> names{{"black", 0x000000}, {"white", 0xffffff}, {"red", 0xff0000}, {"green", 0x008000}, {"blue", 0x0000ff}, {"yellow", 0xffff00},
        {"orange", 0xffa500}, {"gray", 0x808080}, {"grey", 0x808080}, {"silver", 0xc0c0c0}, {"purple", 0x800080}, {"pink", 0xffc0cb}, {"cyan", 0x00ffff}, {"aqua", 0x00ffff},
        {"magenta", 0xff00ff}, {"fuchsia", 0xff00ff}, {"lime", 0x00ff00}, {"navy", 0x000080}, {"teal", 0x008080}, {"maroon", 0x800000}, {"olive", 0x808000}, {"brown", 0xa52a2a}};
    if (s == "transparent") {
        *out = {0, 0, 0, 0};
        return true;
    }
    const auto it = names.find(s);
    if (it == names.end()) return false;
    *out = {static_cast<uint8_t>(it->second >> 16), static_cast<uint8_t>(it->second >> 8), static_cast<uint8_t>(it->second), 255};
    return true;
}

// --- PNG -------------------------------------------------------------------------------------------

std::vector<uint8_t> encode_png(const std::vector<uint8_t> &rgba, int width, int height) {
    static const std::array<uint32_t, 256> table = [] {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    std::vector<uint8_t> out{0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    auto u32 = [](std::vector<uint8_t> &to, uint32_t v) {
        for (int k = 24; k >= 0; k -= 8) to.push_back(static_cast<uint8_t>(v >> k));
    };
    auto chunk = [&](const char *type, const std::vector<uint8_t> &data) {
        u32(out, static_cast<uint32_t>(data.size()));
        const size_t from = out.size();
        out.insert(out.end(), type, type + 4);
        out.insert(out.end(), data.begin(), data.end());
        uint32_t c = 0xFFFFFFFFu;
        for (size_t i = from; i < out.size(); ++i) c = table[(c ^ out[i]) & 255] ^ (c >> 8);
        u32(out, ~c);
    };
    std::vector<uint8_t> head;
    u32(head, static_cast<uint32_t>(width));
    u32(head, static_cast<uint32_t>(height));
    head.insert(head.end(), {8, 6, 0, 0, 0});
    chunk("IHDR", head);
    // Rows as differences from the one before, then runs of a byte (deflate's fixed codes)
    std::vector<uint8_t> raw;
    const size_t stride = static_cast<size_t>(width) * 4;
    raw.reserve((stride + 1) * height);
    for (int y = 0; y < height; ++y) {
        raw.push_back(y == 0 ? 0 : 2);
        for (size_t x = 0; x < stride; ++x) raw.push_back(static_cast<uint8_t>(rgba[y * stride + x] - (y > 0 ? rgba[(y - 1) * stride + x] : 0)));
    }
    std::vector<uint8_t> z{0x78, 0x01};
    uint32_t hold = 0;
    int held = 0;
    auto bits = [&](uint32_t v, int n) {
        hold |= v << held;
        held += n;
        while (held >= 8) z.push_back(static_cast<uint8_t>(hold)), hold >>= 8, held -= 8;
    };
    auto code = [&](uint32_t v, int n) {  // codes go from their first bit
        uint32_t r = 0;
        for (int i = 0; i < n; ++i) r |= ((v >> i) & 1) << (n - 1 - i);
        bits(r, n);
    };
    auto symbol = [&](int s) {
        if (s < 144) code(static_cast<uint32_t>(0x30 + s), 8);
        else if (s < 256) code(static_cast<uint32_t>(0x190 + s - 144), 9);
        else if (s < 280) code(static_cast<uint32_t>(s - 256), 7);
        else code(static_cast<uint32_t>(0xC0 + s - 280), 8);
    };
    bits(1, 1);
    bits(1, 2);
    for (size_t i = 0; i < raw.size();) {
        size_t run = 0;
        if (i > 0)
            while (run < 258 && i + run < raw.size() && raw[i + run] == raw[i - 1]) ++run;
        if (run < 3) {
            symbol(raw[i++]);
            continue;
        }
        static constexpr int base[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static constexpr int extra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        int k = 28;
        while (base[k] > static_cast<int>(run)) --k;
        symbol(257 + k);
        bits(static_cast<uint32_t>(static_cast<int>(run) - base[k]), extra[k]);
        code(0, 5);  // the byte before
        i += run;
    }
    symbol(256);
    if (held > 0) bits(0, 8 - held);
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) a = (a + v) % 65521, b = (b + a) % 65521;
    u32(z, b << 16 | a);
    chunk("IDAT", z);
    chunk("IEND", {});
    return out;
}

}  // namespace lwv::canvas
