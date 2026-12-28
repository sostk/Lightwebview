#include "effects.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace lwv::render {

std::vector<FilterStep> filter_steps(const std::string &value) {
    std::vector<FilterStep> steps;
    const auto length = [](const std::string &word, float *out) {
        char *end = nullptr;
        const float v = std::strtof(word.c_str(), &end);
        if (end == word.c_str() || !std::isfinite(v)) return false;
        *out = v * (std::strcmp(end, "rem") == 0 || std::strcmp(end, "em") == 0 ? 16.0f : 1.0f);
        return true;
    };
    for (size_t i = 0; i < value.size();) {
        const size_t open = value.find('(', i);
        if (open == std::string::npos) break;
        std::string name;
        for (size_t k = i; k < open; ++k)
            if (std::isspace(static_cast<unsigned char>(value[k])) == 0) name += static_cast<char>(std::tolower(static_cast<unsigned char>(value[k])));
        size_t close = open + 1;
        for (int depth = 1; close < value.size(); ++close) {
            if (value[close] == '(') ++depth;
            if (value[close] == ')' && --depth == 0) break;
        }
        const std::string arg = value.substr(open + 1, std::min(close, value.size()) - open - 1);
        i = close + 1;
        if (name != "blur" && name != "drop-shadow") {
            if (steps.empty() || steps.back().kind != FilterStep::Kind::Colours) steps.emplace_back();
            steps.back().value += name + "(" + arg + ") ";
            continue;
        }
        // Its words: lengths, and a colour before or after them.
        FilterStep s;
        s.kind = name == "blur" ? FilterStep::Kind::Blur : FilterStep::Kind::Shadow;
        float v[3] = {0, 0, 0};
        int n = 0, depth = 0;
        std::string word;
        for (size_t k = 0; k <= arg.size(); ++k) {
            const char c = k < arg.size() ? arg[k] : ' ';
            depth += c == '(' ? 1 : c == ')' ? -1 : 0;
            if (depth > 0 || std::isspace(static_cast<unsigned char>(c)) == 0) { word += c; continue; }
            if (word.empty()) continue;
            if (n < 3 && length(word, &v[n])) ++n;
            else s.value = word;
            word.clear();
        }
        if (name == "blur") {
            s.deviation = std::max(0.0f, v[0]);
            if (s.deviation <= 0) continue;
        } else {
            if (n < 2) continue;
            s.x = v[0], s.y = v[1], s.deviation = std::max(0.0f, v[2]);
        }
        steps.push_back(std::move(s));
    }
    return steps;
}

std::shared_ptr<const Image> blurred(const Image &image, float deviation, int pad, const Color *shape) {
    const int n = shape != nullptr ? 1 : 4, w = image.width + 2 * pad, h = image.height + 2 * pad;
    const size_t row = static_cast<size_t>(w) * n;
    std::vector<float> in(row * h), across(in.size());  // premultiplied
    for (int y = 0; y < image.height; ++y)
        for (int x = 0; x < image.width; ++x) {
            const uint8_t *p = &image.rgba[(static_cast<size_t>(y) * image.width + x) * 4];
            float *to = &in[static_cast<size_t>(y + pad) * row + static_cast<size_t>(x + pad) * n];
            const float a = p[3];
            if (n == 1) { *to = a; continue; }
            to[0] = p[0] * a / 255, to[1] = p[1] * a / 255, to[2] = p[2] * a / 255, to[3] = a;
        }
    const int reach = deviation > 0.05f ? std::max(1, static_cast<int>(std::ceil(deviation * 3))) : 0;
    if (reach > 0) {
        std::vector<float> weight(static_cast<size_t>(reach) + 1);
        float sum = 0;
        for (int k = 0; k <= reach; ++k) {
            weight[k] = std::exp(-static_cast<float>(k * k) / (2 * deviation * deviation));
            sum += k == 0 ? weight[k] : 2 * weight[k];
        }
        for (float &v : weight) v /= sum;
        for (int y = pad; y < pad + image.height; ++y) {
            const float *from = &in[static_cast<size_t>(y) * row];
            float *to = &across[static_cast<size_t>(y) * row];
            for (int k = -reach; k <= reach; ++k) {
                const float by = weight[std::abs(k)];
                const int x0 = std::max(0, -k), x1 = std::min(w, w - k);
                const float *f = from + static_cast<std::ptrdiff_t>(k) * n;
                for (int i = x0 * n; i < x1 * n; ++i) to[i] += f[i] * by;
            }
        }
        std::fill(in.begin(), in.end(), 0.0f);
        for (int y = 0; y < h; ++y) {
            float *to = &in[static_cast<size_t>(y) * row];
            for (int k = std::max(-reach, -y); k <= std::min(reach, h - 1 - y); ++k) {
                const float by = weight[std::abs(k)];
                const float *f = &across[static_cast<size_t>(y + k) * row];
                for (size_t i = 0; i < row; ++i) to[i] += f[i] * by;
            }
        }
    }
    auto out = std::make_shared<Image>();
    out->width = w, out->height = h;
    out->rgba.resize(static_cast<size_t>(w) * h * 4);
    const auto byte = [](float v) { return static_cast<uint8_t>(std::clamp(v, 0.0f, 255.0f) + 0.5f); };
    for (size_t i = 0; i < static_cast<size_t>(w) * h; ++i) {
        uint8_t *to = &out->rgba[i * 4];
        const float *p = &in[i * n];
        if (shape != nullptr) {
            to[0] = shape->r, to[1] = shape->g, to[2] = shape->b, to[3] = byte(*p * shape->a / 255);
        } else if (p[3] > 0.2f) {
            for (int k = 0; k < 3; ++k) to[k] = byte(p[k] * 255 / p[3]);
            to[3] = byte(p[3]);
        }
    }
    return out;
}

Filter::Filter(const std::string &value) {
    size_t i = 0;
    while (i < value.size()) {
        const size_t open = value.find('(', i);
        if (open == std::string::npos) return;
        std::string name;
        for (size_t k = i; k < open; ++k)
            if (std::isspace(static_cast<unsigned char>(value[k])) == 0) name += static_cast<char>(std::tolower(static_cast<unsigned char>(value[k])));
        size_t close = open + 1;
        for (int depth = 1; close < value.size(); ++close) {
            if (value[close] == '(') ++depth;
            if (value[close] == ')' && --depth == 0) break;
        }
        const std::string arg = value.substr(open + 1, std::min(close, value.size()) - open - 1);
        i = close + 1;
        const char *from = arg.c_str();
        char *end = nullptr;
        float v = std::strtof(from, &end);
        const bool given = end != from;
        while (*end == ' ') ++end;
        const std::string unit = end;
        if (!std::isfinite(v)) v = 0;
        Step s;
        if (name == "hue-rotate") {
            if (!given) continue;
            const float turn = unit.rfind("turn", 0) == 0 ? 2 * static_cast<float>(M_PI)
                               : unit.rfind("grad", 0) == 0 ? static_cast<float>(M_PI) / 200
                               : unit.rfind("rad", 0) == 0  ? 1
                                                            : static_cast<float>(M_PI) / 180;
            const float c = std::cos(v * turn), n = std::sin(v * turn);
            s.m = {0.213f + c * 0.787f - n * 0.213f, 0.715f - c * 0.715f - n * 0.715f, 0.072f - c * 0.072f + n * 0.928f, 0,
                   0.213f - c * 0.213f + n * 0.143f, 0.715f + c * 0.285f + n * 0.140f, 0.072f - c * 0.072f - n * 0.283f, 0,
                   0.213f - c * 0.213f - n * 0.787f, 0.715f - c * 0.715f + n * 0.715f, 0.072f + c * 0.928f + n * 0.072f, 0};
            steps_.push_back(s);
            continue;
        }
        if (!given) v = 1;
        else if (unit.rfind('%', 0) == 0) v /= 100;
        v = std::max(v, 0.0f);
        const float u = std::min(v, 1.0f), w = 1 - u;
        if (name == "brightness") {
            s.m[0] = s.m[5] = s.m[10] = v;
        } else if (name == "contrast") {
            s.m[0] = s.m[5] = s.m[10] = v;
            s.m[3] = s.m[7] = s.m[11] = 0.5f - v / 2;
        } else if (name == "invert") {
            s.m[0] = s.m[5] = s.m[10] = 1 - 2 * u;
            s.m[3] = s.m[7] = s.m[11] = u;
        } else if (name == "opacity") {
            s.alpha = u;
        } else if (name == "grayscale") {
            s.m = {0.2126f + 0.7874f * w, 0.7152f - 0.7152f * w, 0.0722f - 0.0722f * w, 0, 0.2126f - 0.2126f * w, 0.7152f + 0.2848f * w,
                   0.0722f - 0.0722f * w, 0, 0.2126f - 0.2126f * w, 0.7152f - 0.7152f * w, 0.0722f + 0.9278f * w, 0};
        } else if (name == "saturate") {
            s.m = {0.213f + 0.787f * v, 0.715f - 0.715f * v, 0.072f - 0.072f * v, 0, 0.213f - 0.213f * v, 0.715f + 0.285f * v,
                   0.072f - 0.072f * v, 0, 0.213f - 0.213f * v, 0.715f - 0.715f * v, 0.072f + 0.928f * v, 0};
        } else if (name == "sepia") {
            s.m = {0.393f + 0.607f * w, 0.769f - 0.769f * w, 0.189f - 0.189f * w, 0, 0.349f - 0.349f * w, 0.686f + 0.314f * w,
                   0.168f - 0.168f * w, 0, 0.272f - 0.272f * w, 0.534f - 0.534f * w, 0.131f + 0.869f * w, 0};
        } else {
            continue;
        }
        steps_.push_back(s);
    }
}

std::array<float, 12> Filter::colours() const {
    std::array<float, 12> all = Step{}.m;
    for (const Step &s : steps_) {
        std::array<float, 12> to{};
        for (size_t row = 0; row < 3; ++row)
            for (size_t k = 0; k < 4; ++k) {
                for (size_t j = 0; j < 3; ++j) to[row * 4 + k] += s.m[row * 4 + j] * all[j * 4 + k];
                if (k == 3) to[row * 4 + 3] += s.m[row * 4 + 3];
            }
        all = to;
    }
    return all;
}

Color Filter::apply(Color in) const {
    float c[3] = {in.r / 255.0f, in.g / 255.0f, in.b / 255.0f}, a = in.a / 255.0f;
    for (const Step &s : steps_) {
        float o[3];
        for (int k = 0; k < 3; ++k) {
            const float *m = &s.m[static_cast<size_t>(k) * 4];
            o[k] = std::clamp(m[0] * c[0] + m[1] * c[1] + m[2] * c[2] + m[3], 0.0f, 1.0f);
        }
        std::memcpy(c, o, sizeof c);
        a *= s.alpha;
    }
    const auto byte = [](float v) { return static_cast<uint8_t>(std::lround(v * 255)); };
    return Color{byte(c[0]), byte(c[1]), byte(c[2]), byte(a)};
}

std::shared_ptr<const Image> Filter::apply(const Image &image) const {
    auto out = std::make_shared<Image>(image);
    uint32_t last = 0;  // (nothing stays nothing)
    uint32_t made = 0;
    for (size_t i = 0; i + 3 < out->rgba.size(); i += 4) {
        uint8_t *p = &out->rgba[i];
        if (p[3] == 0) continue;
        uint32_t now;
        std::memcpy(&now, p, 4);
        if (now != last) {
            const Color c = apply(Color{p[0], p[1], p[2], p[3]});
            const uint8_t to[4] = {c.r, c.g, c.b, c.a};
            last = now;
            std::memcpy(&made, to, 4);
        }
        std::memcpy(p, &made, 4);
    }
    return out;
}

bool RoundBox::cuts(const Box &b, float own) const {
    const float right = box.x + box.w, bottom = box.y + box.h;
    // Of b, the point nearest to each corner, from the corner inwards.
    const float l = b.x - box.x, t = b.y - box.y, rr = right - (b.x + b.w), bb = bottom - (b.y + b.h);
    const float in[4][2] = {{l, t}, {rr, t}, {rr, bb}, {l, bb}};
    for (size_t k = 0; k < 4; ++k) {
        const float rx = r[k * 2], ry = r[k * 2 + 1];
        if (rx < 1 || ry < 1 || own + 1 >= std::max(rx, ry)) continue;
        const float dx = 1 - std::max(in[k][0], 0.0f) / rx, dy = 1 - std::max(in[k][1], 0.0f) / ry;
        if (dx > 0 && dy > 0 && dx * dx + dy * dy > 1.02f) return true;
    }
    return false;
}

float RoundBox::cover(float x, float y, float scale) const {
    const bool east = x > box.x + box.w / 2, south = y > box.y + box.h / 2;
    const size_t k = south ? (east ? 2 : 3) : (east ? 1 : 0);
    const float rx = r[k * 2], ry = r[k * 2 + 1];
    const float ix = east ? box.x + box.w - x : x - box.x, iy = south ? box.y + box.h - y : y - box.y;
    float edge = std::min(ix, iy);  // how far inside
    if (rx > 0 && ry > 0 && ix < rx && iy < ry) {
        const float dx = 1 - ix / rx, dy = 1 - iy / ry;
        edge = (1 - std::sqrt(dx * dx + dy * dy)) * std::min(rx, ry);
    }
    return std::clamp(edge * scale + 0.5f, 0.0f, 1.0f);
}

std::shared_ptr<const Image> cut_round(const Image *image, const Box &uv, const Box &at, const std::vector<RoundBox> &rounds) {
    if (at.w <= 0 || at.h <= 0) return nullptr;
    const float iw = image != nullptr ? static_cast<float>(image->width) : 0, ih = image != nullptr ? static_cast<float>(image->height) : 0;
    // As sharp as the picture, and for the edge at least two pixels to one of the page where that is not large.
    const float least = at.w * at.h > 200000 ? 1.0f : 2.0f;
    const int w = static_cast<int>(std::clamp(std::max(iw * uv.w, at.w * least), 1.0f, 2048.0f));
    const int h = static_cast<int>(std::clamp(std::max(ih * uv.h, at.h * least), 1.0f, 2048.0f));
    auto out = std::make_shared<Image>();
    out->width = w;
    out->height = h;
    out->density = static_cast<float>(w) / at.w;
    out->rgba.assign(static_cast<size_t>(w) * static_cast<size_t>(h) * 4, 255);
    const bool same = image != nullptr && w == image->width && h == image->height && uv.w == 1 && uv.h == 1;
    if (same) out->rgba = image->rgba;
    const float px = at.w / static_cast<float>(w), py = at.h / static_cast<float>(h);
    const float scale = 1 / std::max(px, py);
    for (int y = 0; y < h; ++y) {
        const float cy = at.y + (static_cast<float>(y) + 0.5f) * py;
        for (int x = 0; x < w; ++x) {
            uint8_t *p = &out->rgba[(static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)) * 4];
            const float cx = at.x + (static_cast<float>(x) + 0.5f) * px;
            if (image != nullptr && !same) {
                // between the four pixels around, by their alpha
                const float sx = std::clamp((uv.x + (static_cast<float>(x) + 0.5f) / static_cast<float>(w) * uv.w) * iw - 0.5f, 0.0f, iw - 1);
                const float sy = std::clamp((uv.y + (static_cast<float>(y) + 0.5f) / static_cast<float>(h) * uv.h) * ih - 0.5f, 0.0f, ih - 1);
                const int x0 = static_cast<int>(sx), y0 = static_cast<int>(sy);
                const int x1 = std::min(x0 + 1, image->width - 1), y1 = std::min(y0 + 1, image->height - 1);
                const float fx = sx - static_cast<float>(x0), fy = sy - static_cast<float>(y0);
                float sum[4] = {0, 0, 0, 0};
                const auto take = [&](int ax, int ay, float k) {
                    const uint8_t *q = &image->rgba[(static_cast<size_t>(ay) * static_cast<size_t>(image->width) + static_cast<size_t>(ax)) * 4];
                    const float a = k * q[3];
                    for (int c = 0; c < 3; ++c) sum[c] += a * q[c];
                    sum[3] += a;
                };
                take(x0, y0, (1 - fx) * (1 - fy));
                take(x1, y0, fx * (1 - fy));
                take(x0, y1, (1 - fx) * fy);
                take(x1, y1, fx * fy);
                for (int c = 0; c < 3; ++c) p[c] = sum[3] > 0 ? static_cast<uint8_t>(sum[c] / sum[3] + 0.5f) : 0;
                p[3] = static_cast<uint8_t>(sum[3] + 0.5f);
            }
            float in = 1;
            for (const RoundBox &r : rounds) in = std::min(in, r.cover(cx, cy, scale));
            if (in < 1) p[3] = static_cast<uint8_t>(static_cast<float>(p[3]) * in + 0.5f);
        }
    }
    return out;
}

}  // namespace lwv::render
