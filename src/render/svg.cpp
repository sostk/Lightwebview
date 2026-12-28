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

// With a viewBox and only one of its sizes, the other goes by its shape.
static void add_size(std::string *source) {
    const size_t end = root_tag_end(*source), open = lower(source->substr(0, end)).find("<svg");
    if (end == std::string::npos || open == std::string::npos) return;
    const std::string tag = lower(source->substr(open, end - open));
    const auto value = [&tag](const char *name, std::string *out) {
        for (size_t i = tag.find(name); i != std::string::npos; i = tag.find(name, i + 1)) {
            if (std::isspace(static_cast<unsigned char>(tag[i - 1])) == 0) continue;
            const size_t k = tag.find_first_not_of(" \t\r\n", i + std::strlen(name));
            if (k == std::string::npos || tag[k] != '=') continue;
            const size_t from = tag.find_first_of("\"'", k), to = from == std::string::npos ? from : tag.find(tag[from], from + 1);
            if (to == std::string::npos) return true;
            *out = tag.substr(from + 1, to - from - 1);
            return true;
        }
        return false;
    };
    std::string width, height, box;
    const bool wide = value("width", &width), high = value("height", &height);
    if (wide == high || !value("viewbox", &box)) return;
    float b[4] = {0, 0, 0, 0};
    const char *at = box.c_str();
    for (float &v : b) {
        char *next = nullptr;
        v = std::strtof(at, &next);
        for (at = next; *at == ',' || std::isspace(static_cast<unsigned char>(*at)) != 0;) ++at;
    }
    char *unit = nullptr;
    const float size = std::strtof(wide ? width.c_str() : height.c_str(), &unit);
    if (*unit == '%' || !(size > 0) || !(b[2] > 0) || !(b[3] > 0)) return;
    source->insert(open + 4, " " + std::string(wide ? "height" : "width") + "=\"" + std::to_string(wide ? size * b[3] / b[2] : size * b[2] / b[3]) + unit + "\"");
}

std::shared_ptr<Svg> Svg::parse(std::string source) {
    add_size(&source);
    if (source.find("<use") != std::string::npos) source = expand_uses(source);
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
    if (end != std::string::npos) svg->view_ = lower(source.substr(open, end - open)).find("viewbox") != std::string::npos;
    svg->source_ = std::move(source);
    return svg;
}

// --- <use> --------------------------------------------------------------------------------------------

namespace {

struct Tag {
    size_t start = 0, end = 0;  // from its '<' to past its '>'
    std::string name;
    bool closes = false, closed = false;  // </name>, <name/>
    std::vector<std::pair<std::string, std::string>> attrs;
    const std::string *get(const char *attr) const {
        for (const auto &[n, v] : attrs)
            if (n == attr) return &v;
        return nullptr;
    }
};
// The next tag from `at` on; false: there is none.
bool next_tag(const std::string &s, size_t at, Tag *out) {
    for (;;) {
        at = s.find('<', at);
        if (at == std::string::npos) return false;
        if (s.compare(at, 4, "<!--") == 0) at = s.find("-->", at);
        else if (s.compare(at, 9, "<![CDATA[") == 0) at = s.find("]]>", at);
        else if (s.compare(at, 2, "<!") == 0 || s.compare(at, 2, "<?") == 0) at = s.find('>', at);
        else break;
        if (at == std::string::npos) return false;
    }
    *out = Tag{};
    out->start = at;
    size_t i = at + 1;
    if (i < s.size() && s[i] == '/') out->closes = true, ++i;
    const auto space = [&](size_t k) { return std::isspace(static_cast<unsigned char>(s[k])) != 0; };
    while (i < s.size() && !space(i) && s[i] != '>' && s[i] != '/') out->name += s[i++];
    while (i < s.size() && s[i] != '>') {
        if (space(i) || s[i] == '/') {
            out->closed = s[i++] == '/';
            continue;
        }
        out->closed = false;
        std::string name, value;
        while (i < s.size() && !space(i) && s[i] != '=' && s[i] != '>' && s[i] != '/') name += s[i++];
        while (i < s.size() && space(i)) ++i;
        if (i < s.size() && s[i] == '=') {
            ++i;
            while (i < s.size() && space(i)) ++i;
            if (i < s.size() && (s[i] == '"' || s[i] == '\'')) {
                const size_t to = s.find(s[i], i + 1);
                if (to == std::string::npos) return false;
                value = s.substr(i + 1, to - i - 1);
                i = to + 1;
            } else {
                while (i < s.size() && !space(i) && s[i] != '>') value += s[i++];
            }
        }
        if (name.empty()) ++i;
        else out->attrs.emplace_back(std::move(name), std::move(value));
    }
    if (i >= s.size()) return false;
    out->end = i + 1;
    return true;
}
std::string write_tag(const std::string &name, const std::vector<std::pair<std::string, std::string>> &attrs) {
    std::string out = "<" + name;
    for (const auto &[n, v] : attrs) {
        const char quote = v.find('"') == std::string::npos ? '"' : '\'';
        out += ' ' + n + '=' + quote + v + quote;
    }
    return out + '>';
}
// Where the element that begins with a tag ends, past its closing tag.
size_t element_end(const std::string &s, const Tag &first, size_t *inside_end) {
    *inside_end = first.end;
    if (first.closed) return first.end;
    int depth = 1;
    Tag t;
    for (size_t at = first.end; next_tag(s, at, &t); at = t.end) {
        if (t.name != first.name || t.closed) continue;
        depth += t.closes ? -1 : 1;
        if (depth == 0) return *inside_end = t.start, t.end;
    }
    return *inside_end = s.size();
}

}  // namespace

std::string svg_element(const std::string &document, const std::string &id) {
    Tag t;
    for (size_t at = 0; next_tag(document, at, &t); at = t.end) {
        const std::string *is = t.closes ? nullptr : t.get("id");
        if (is == nullptr || *is != id) continue;
        size_t inside = 0;
        const size_t end = element_end(document, t, &inside);
        if (t.name != "symbol") return document.substr(t.start, end - t.start);
        return write_tag("svg", t.attrs) + document.substr(t.end, inside - t.end) + "</svg>";
    }
    return {};
}

std::string expand_uses(const std::string &document) {
    constexpr size_t kMost = size_t{4} << 20;
    size_t made = 0;  // (one that uses one that uses ... may be without end)
    std::function<std::string(const std::string &, int)> expand = [&](const std::string &s, int depth) {
        std::string out;
        size_t done = 0;
        Tag t;
        for (size_t at = 0; next_tag(s, at, &t); at = std::max(t.end, done)) {
            if (t.name != "use" || t.closes) continue;
            size_t inside = 0;
            const size_t end = element_end(s, t, &inside);
            out.append(s, done, t.start - done);
            done = end;
            const std::string *href = t.get("href");
            if (href == nullptr) href = t.get("xlink:href");
            if (href == nullptr || href->size() < 2 || (*href)[0] != '#' || depth > 6 || made > kMost) continue;
            std::string what = svg_element(document, href->substr(1));
            made += what.size();
            if (what.empty()) continue;
            std::string place;
            std::vector<std::pair<std::string, std::string>> of;
            for (const auto &[n, v] : t.attrs) {
                if (n == "transform") place = v + place;
                else if (n != "x" && n != "y" && n != "width" && n != "height" && n != "href" && n != "xlink:href" && n != "id") of.emplace_back(n, v);
            }
            const auto number = [&](const char *n) { return t.get(n) != nullptr ? std::strtod(t.get(n)->c_str(), nullptr) : 0.0; };
            if (number("x") != 0 || number("y") != 0) place += " translate(" + std::to_string(number("x")) + " " + std::to_string(number("y")) + ")";
            if (!place.empty()) of.emplace_back("transform", place);
            if (Tag first; what.compare(0, 4, "<svg") == 0 && next_tag(what, 0, &first)) {  // as large as the <use> says
                for (const char *n : {"width", "height"}) {
                    if (t.get(n) == nullptr) continue;
                    std::erase_if(first.attrs, [n](const auto &a) { return a.first == n; });
                    first.attrs.emplace_back(n, *t.get(n));
                }
                what = write_tag("svg", first.attrs) + (first.closed ? "</svg>" : what.substr(first.end));
            }
            out += write_tag("g", of) + expand(what, depth + 1) + "</g>";
        }
        return out.append(s, done, std::string::npos);
    };
    return expand(document, 0);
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
