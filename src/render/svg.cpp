// SPDX-License-Identifier: MIT
#include "svg.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

// nanosvg in a namespace of its own, and under other link names (it declares its functions extern "C",
// which a namespace does not rename): the native app kit links another copy into the same program. Its
// system headers are already included above, so their include guards keep them out of the namespace.
#define nsvgParse lwv_nsvgParse
#define nsvgParseFromFile lwv_nsvgParseFromFile
#define nsvgDuplicatePath lwv_nsvgDuplicatePath
#define nsvgDelete lwv_nsvgDelete
#define nsvgCreateRasterizer lwv_nsvgCreateRasterizer
#define nsvgRasterize lwv_nsvgRasterize
#define nsvgDeleteRasterizer lwv_nsvgDeleteRasterizer
namespace lwv_nanosvg {
#define NANOSVG_IMPLEMENTATION
#define NANOSVG_ALL_COLOR_KEYWORDS
#define NANOSVGRAST_IMPLEMENTATION
#include <nanosvg.h>
#include <nanosvgrast.h>
}  // namespace lwv_nanosvg

namespace lwv::render {

namespace {

namespace ns = lwv_nanosvg;

constexpr int kMaxSide = 2048;  // pixels a raster may have along each side
constexpr size_t kMaxCached = 16;

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string hex(Color c) {
    char buf[8];
    std::snprintf(buf, sizeof buf, "#%02x%02x%02x", c.r, c.g, c.b);
    return buf;
}

// Where the start tag of the root <svg> ends (at its '>' or "/>"), or npos.
size_t root_tag_end(const std::string &s) {
    const size_t open = lower(s).find("<svg");
    if (open == std::string::npos) return std::string::npos;
    char quote = 0;
    for (size_t i = open + 4; i < s.size(); i++) {
        const char c = s[i];
        if (quote != 0) {
            if (c == quote) quote = 0;
        } else if (c == '"' || c == '\'') {
            quote = c;
        } else if (c == '>') {
            return i > 0 && s[i - 1] == '/' ? i - 1 : i;
        }
    }
    return std::string::npos;
}

ns::NSVGimage *parse_copy(const std::string &source) {
    std::vector<char> text(source.begin(), source.end());
    text.push_back('\0');
    return ns::nsvgParse(text.data(), "px", 96.0f);
}

// Shapes with clip paths are drawn apart, as many at once as have the same, cut and laid on the rest.
void rasterize(ns::NSVGrasterizer *r, ns::NSVGimage *img, float tx, float ty, float scale, std::vector<uint8_t> &to, int w, int h) {
    bool any = false;
    for (const ns::NSVGshape *s = img->shapes; s != nullptr; s = s->next) any = any || s->clipCount > 0;
    if (!any) {
        ns::nsvgRasterize(r, img, tx, ty, scale, to.data(), w, h, w * 4);
        return;
    }
    const size_t bytes = to.size();
    std::map<int, std::vector<uint8_t>> cuts;  // each clip's coverage, as the alpha of a picture
    const auto cut_of = [&](int number) -> const std::vector<uint8_t> & {
        auto &cut = cuts[number];
        if (cut.empty()) {
            cut.assign(bytes, 0);
            ns::NSVGimage of = *img;
            of.shapes = img->clipShapes;
            for (ns::NSVGshape *s = of.shapes; s != nullptr; s = s->next) s->flags = s->clips[0] == number ? ns::NSVG_FLAGS_VISIBLE : 0;
            ns::nsvgRasterize(r, &of, tx, ty, scale, cut.data(), w, h, w * 4);
        }
        return cut;
    };
    const auto same = [](const ns::NSVGshape *a, const ns::NSVGshape *b) { return a->clipCount == b->clipCount && std::equal(a->clips, a->clips + a->clipCount, b->clips); };
    std::vector<uint8_t> layer(bytes);
    for (ns::NSVGshape *from = img->shapes; from != nullptr;) {
        ns::NSVGshape *last = from;
        while (last->next != nullptr && same(last->next, from)) last = last->next;
        ns::NSVGshape *const rest = last->next;
        ns::NSVGimage run = *img;
        run.shapes = from;
        last->next = nullptr;
        ns::nsvgRasterize(r, &run, tx, ty, scale, layer.data(), w, h, w * 4);
        last->next = rest;
        for (int i = 0; i < from->clipCount; ++i) {
            const auto &cut = cut_of(from->clips[i]);
            for (size_t at = 3; at < bytes; at += 4) layer[at] = static_cast<uint8_t>((layer[at] * cut[at] + 127) / 255);
        }
        for (size_t at = 0; at < bytes; at += 4) {
            const uint32_t a = layer[at + 3], under = to[at + 3] * (255 - a) / 255, all = a + under;
            if (a == 0) continue;
            for (size_t c = 0; c < 3; ++c) to[at + c] = static_cast<uint8_t>((layer[at + c] * a + to[at + c] * under + all / 2) / all);
            to[at + 3] = static_cast<uint8_t>(all);
        }
        from = rest;
    }
}

}  // namespace

bool Svg::sniff(const std::string &bytes) {
    // Past a BOM, an XML declaration, comments and a doctype, the first element is <svg.
    const std::string head = lower(bytes.substr(0, 4096));
    const size_t svg = head.find("<svg");
    if (svg == std::string::npos) return false;
    for (size_t i = 0; i < svg; i++) {
        if (head[i] == '<' && head.compare(i, 2, "<?") != 0 && head.compare(i, 2, "<!") != 0) return false;
    }
    return true;
}

std::shared_ptr<Svg> Svg::parse(std::string source) {
    ns::NSVGimage *img = parse_copy(source);
    if (img == nullptr) return nullptr;
    auto svg = std::make_shared<Svg>();
    if (img->width > 0 && img->height > 0) {
        svg->width_ = img->width;
        svg->height_ = img->height;
    }
    ns::nsvgDelete(img);
    const size_t end = root_tag_end(source), open = lower(source).find("<svg");
    if (end != std::string::npos) {
        const std::string tag = lower(source.substr(open, end - open));
        const auto says = [&](const char *name) {  // name="12" or name='12px', not in percent
            for (size_t i = tag.find(name); i != std::string::npos; i = tag.find(name, i + 1)) {
                if (std::isspace(static_cast<unsigned char>(tag[i - 1])) == 0) continue;
                size_t k = i + std::strlen(name);
                while (k < tag.size() && std::isspace(static_cast<unsigned char>(tag[k])) != 0) ++k;
                if (k + 1 >= tag.size() || tag[k] != '=') continue;
                k = tag.find_first_of("\"'", k);
                if (k == std::string::npos) return true;
                const std::string value = tag.substr(k + 1, tag.find(tag[k], k + 1) - k - 1);
                return value.find('%') == std::string::npos && value != "auto";
            }
            return false;
        };
        svg->sized_ = tag.find("viewbox") == std::string::npos || says("width") || says("height");
    }
    svg->source_ = std::move(source);
    return svg;
}

std::shared_ptr<const Image> Svg::raster(int w, int h, Color current, Fill fill, Color fill_color, float density) const {
    w = std::clamp(w, 1, kMaxSide);
    h = std::clamp(h, 1, kMaxSide);
    const auto pack = [](Color c) { return static_cast<uint32_t>(c.r) << 24 | c.g << 16 | c.b << 8 | c.a; };
    const auto key = std::make_tuple(w, h, pack(current), static_cast<int>(fill), fill == Fill::Color ? pack(fill_color) : 0u);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = cache_.find(key);
        if (it != cache_.end()) return it->second;
    }

    // currentColor, then the root's fill (last among its attributes, so it wins over one in the markup:
    // the CSS value already takes that attribute into account).
    std::string s = source_;
    const std::string cur = hex(current);
    const std::string low = lower(s);
    for (size_t at = low.rfind("currentcolor"); at != std::string::npos; at = at == 0 ? std::string::npos : low.rfind("currentcolor", at - 1)) {
        s.replace(at, 12, cur);
    }
    if (fill != Fill::Keep) {
        const size_t end = root_tag_end(s);
        if (end != std::string::npos) {
            std::string attr = " fill=\"" + (fill == Fill::None ? std::string("none") : hex(fill_color)) + "\"";
            if (fill == Fill::Color && fill_color.a < 255) {
                char op[32];
                std::snprintf(op, sizeof op, " fill-opacity=\"%.3f\"", fill_color.a / 255.0);
                attr += op;
            }
            s.insert(end, attr);
        }
    }

    std::shared_ptr<const Image> out;
    if (ns::NSVGimage *img = parse_copy(s)) {
        if (ns::NSVGrasterizer *r = ns::nsvgCreateRasterizer()) {
            auto pic = std::make_shared<Image>();
            pic->width = w;
            pic->height = h;
            pic->density = density;
            pic->rgba.assign(static_cast<size_t>(w) * h * 4, 0);
            const float iw = img->width > 0 ? img->width : width_, ih = img->height > 0 ? img->height : height_;
            const float scale = std::min(w / iw, h / ih);
            rasterize(r, img, (w - iw * scale) / 2, (h - ih * scale) / 2, scale, pic->rgba, w, h);
            ns::nsvgDeleteRasterizer(r);
            out = std::move(pic);
        }
        ns::nsvgDelete(img);
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (cache_.size() >= kMaxCached) cache_.clear();
    cache_[key] = out;
    return out;
}

}  // namespace lwv::render
