// SPDX-License-Identifier: MIT
#include "svg.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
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

// Coverages by the id of a mask; an empty one: it does not count.
using MaskOf = std::function<const std::vector<uint8_t> &(const std::string &id)>;

// The document with only what is in one of its masks to be drawn; empty: it has no such mask. *alpha: mask-type.
std::string only_mask(const std::string &source, const std::string &id, bool *alpha) {
    const std::string low = lower(source);
    for (size_t at = low.find("<mask"); at != std::string::npos; at = low.find("<mask", at + 1)) {
        const size_t end = source.find('>', at), close = low.find("</mask", at);
        if (end == std::string::npos || close == std::string::npos || source[end - 1] == '/') continue;
        const std::string tag = source.substr(at, end - at);
        if (tag.find("id=\"" + id + "\"") == std::string::npos && tag.find("id='" + id + "'") == std::string::npos) continue;
        std::string inside = low.substr(end, close - end);
        if (inside.find("<use") != std::string::npos) return {};
        const size_t type = tag.find("mask-type");
        *alpha = type != std::string::npos && tag.find("alpha", type) != std::string::npos && tag.find("alpha", type) < type + 14;
        std::string out = source;
        out.replace(close, 6, "</lwv-mask");
        out.replace(at, 5, "<lwv-mask");
        out.insert(root_tag_end(out), " lwv-only=\"1\"");
        return out;
    }
    return {};
}

// Shapes with clip paths and masks are drawn apart, as many at once as have the same, cut and laid on the rest.
void rasterize(ns::NSVGrasterizer *r, ns::NSVGimage *img, float tx, float ty, float scale, std::vector<uint8_t> &to, int w, int h, const MaskOf &mask_of) {
    bool any = false;
    for (const ns::NSVGshape *s = img->shapes; s != nullptr; s = s->next) any = any || s->clipCount > 0 || s->maskCount > 0;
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
    const auto same = [](const ns::NSVGshape *a, const ns::NSVGshape *b) { 
        if (a->clipCount != b->clipCount || a->maskCount != b->maskCount || !std::equal(a->clips, a->clips + a->clipCount, b->clips)) return false;
        for (int i = 0; i < a->maskCount; ++i)
            if (std::strcmp(a->maskIds[i], b->maskIds[i]) != 0) return false;
        return true;
    };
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
        for (int i = 0; i < from->maskCount; ++i)
            if (const auto &mask = mask_of(from->maskIds[i]); !mask.empty())
                for (size_t at = 0; at < bytes; at += 4) layer[at + 3] = static_cast<uint8_t>((layer[at + 3] * mask[at / 4] + 127) / 255);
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

std::shared_ptr<Svg> Svg::in_box(float w, float h) const {
    const size_t end = root_tag_end(source_), open = lower(source_).find("<svg");
    if (end == std::string::npos || lower(source_.substr(open, end - open)).find("viewbox") != std::string::npos) return nullptr;
    std::string s = source_.substr(0, open + 4), rest = source_.substr(open + 4, end - open - 4);
    // (what it says of its size is the layout's)
    for (const char *name : {"width", "height"})
        for (size_t i = lower(rest).find(name); i != std::string::npos; i = lower(rest).find(name, i + 1)) {
            const size_t is = rest.find_first_not_of(" \t\r\n", i + std::strlen(name));
            if (i == 0 || std::isspace(static_cast<unsigned char>(rest[i - 1])) == 0 || is == std::string::npos || rest[is] != '=') continue;
            const size_t from = rest.find_first_not_of(" \t\r\n", is + 1);
            if (from == std::string::npos || (rest[from] != '"' && rest[from] != '\'')) break;
            const size_t to = rest.find(rest[from], from + 1);
            if (to != std::string::npos) rest.erase(i, to + 1 - i);
            break;
        }
    char size[120];
    std::snprintf(size, sizeof size, " width=\"%.2f\" height=\"%.2f\" viewBox=\"0 0 %.2f %.2f\"", w, h, w, h);
    return parse(s + size + rest + source_.substr(end));
}

bool Svg::text_in_mask(const std::string &source) {
    const size_t from = source.find("<mask"), text = from == std::string::npos ? from : source.find("<text", from);
    return text != std::string::npos && source.find("</mask", text) != std::string::npos;
}

std::shared_ptr<const Image> Svg::raster(int w, int h, Color current, Fill fill, Color fill_color, float density, const canvas::TextSource *text) const {
    w = std::clamp(w, 1, kMaxSide);
    h = std::clamp(h, 1, kMaxSide);
    const auto pack = [](Color c) { return static_cast<uint32_t>(c.r) << 24 | c.g << 16 | c.b << 8 | c.a; };
    const auto key = std::make_tuple(w, h, pack(current), static_cast<int>(fill), fill == Fill::Color ? pack(fill_color) : 0u);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto it = cache_.find(key);
        if (it != cache_.end() && text == nullptr) return it->second;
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

    // The picture of a document, and those of the masks in it.
    std::function<std::shared_ptr<Image>(const std::string &, int)> picture = [&](const std::string &doc, int depth) -> std::shared_ptr<Image> {
        ns::NSVGimage *img = parse_copy(doc);
        if (img == nullptr) return nullptr;
        std::shared_ptr<Image> pic;
        if (ns::NSVGrasterizer *r = ns::nsvgCreateRasterizer()) {
            pic = std::make_shared<Image>();
            pic->width = w;
            pic->height = h;
            pic->density = density;
            pic->rgba.assign(static_cast<size_t>(w) * h * 4, 0);
            const float iw = img->width > 0 ? img->width : width_, ih = img->height > 0 ? img->height : height_;
            const float scale = std::min(w / iw, h / ih);
            std::map<std::string, std::vector<uint8_t>> masks;
            rasterize(r, img, (w - iw * scale) / 2, (h - ih * scale) / 2, scale, pic->rgba, w, h, [&](const std::string &id) -> const std::vector<uint8_t> & {
                const auto [it, fresh] = masks.try_emplace(id);
                bool alpha = false;
                const std::string only = fresh && depth < 3 ? only_mask(s, id, &alpha) : std::string();
                std::shared_ptr<const Image> mask = only.empty() ? nullptr : picture(only, depth + 1);
                if (mask && text != nullptr && has_text(only)) mask = lettered(mask, only, width_, height_, current, Fill::Keep, {}, *text);
                if (!mask) return it->second;
                it->second.resize(mask->rgba.size() / 4);
                for (size_t i = 0; i < it->second.size(); ++i) {
                    const uint8_t *c = &mask->rgba[i * 4];
                    it->second[i] = alpha ? c[3] : static_cast<uint8_t>(std::lround((0.2126f * c[0] + 0.7152f * c[1] + 0.0722f * c[2]) * c[3] / 255));
                }
                return it->second;
            });
            ns::nsvgDeleteRasterizer(r);
        }
        ns::nsvgDelete(img);
        return pic;
    };
    std::shared_ptr<const Image> out = picture(s, 0);
    if (text != nullptr) return out;
    std::lock_guard<std::mutex> lock(mutex_);
    if (cache_.size() >= kMaxCached) cache_.clear();
    cache_[key] = out;
    return out;
}

}  // namespace lwv::render
