// SPDX-License-Identifier: MIT
// The <text> of SVG documents, which nanosvg leaves out: found in the markup, and drawn over the picture of the
// rest with the canvas's text. Text comes on top of all shapes, and gradients do not fill it.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <optional>
#include <vector>

#include "../canvas.hpp"
#include "svg.hpp"

namespace lwv::render {

namespace {

using canvas::Matrix;
using Attrs = std::vector<std::pair<std::string, std::string>>;  // a name can come twice (two style attributes)

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string trim(const std::string &s) {
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

void put_utf8(std::string &out, uint32_t c) {
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) (out += static_cast<char>(0xC0 | c >> 6)) += static_cast<char>(0x80 | (c & 63));
    else if (c < 0x10000) ((out += static_cast<char>(0xE0 | c >> 12)) += static_cast<char>(0x80 | (c >> 6 & 63))) += static_cast<char>(0x80 | (c & 63));
    else (((out += static_cast<char>(0xF0 | (c >> 18 & 7))) += static_cast<char>(0x80 | (c >> 12 & 63))) += static_cast<char>(0x80 | (c >> 6 & 63))) += static_cast<char>(0x80 | (c & 63));
}

std::string entities(const std::string &s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        const size_t end = s[i] == '&' ? s.find(';', i) : std::string::npos;
        if (end == std::string::npos || end - i > 10) {
            out += s[i];
            continue;
        }
        static const std::map<std::string, uint32_t> kNames = {{"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''}, {"nbsp", 0xA0}};
        const std::string name = s.substr(i + 1, end - i - 1);
        if (const auto it = kNames.find(name); it != kNames.end()) put_utf8(out, it->second);
        else if (name.size() > 1 && name[0] == '#') put_utf8(out, static_cast<uint32_t>(std::strtoul(name.c_str() + (name[1] == 'x' ? 2 : 1), nullptr, name[1] == 'x' ? 16 : 10)));
        else {
            out += s[i];
            continue;
        }
        i = end;
    }
    return out;
}

// What a <text> takes from what it is in.
struct Look {
    Matrix matrix;
    canvas::Font font{"serif", 16, 400, false};
    std::string fill = "black", anchor = "start", baseline = "auto";
    double opacity = 1, fill_opacity = 1, spacing = 0;
    bool shown = true, keep_spaces = false;
};

std::vector<double> numbers(const std::string &s) {
    std::vector<double> out;
    for (const char *p = s.c_str(); *p != 0;) {
        char *end = nullptr;
        const double v = std::strtod(p, &end);
        if (end == p) {
            ++p;
            continue;
        }
        out.push_back(v);
        p = end;
    }
    return out;
}

double length(const std::string &s, double em, double whole = 0) {
    char *end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    const std::string unit = lower(trim(end));
    static const std::map<std::string, double> kUnits = {{"pt", 4.0 / 3}, {"pc", 16}, {"in", 96}, {"cm", 96 / 2.54}, {"mm", 96 / 25.4}};
    if (unit.rfind("em", 0) == 0) return v * em;
    if (unit.rfind("rem", 0) == 0) return v * 16;
    if (unit.rfind("ex", 0) == 0) return v * em / 2;
    if (unit.rfind('%', 0) == 0) return v / 100 * whole;
    const auto it = kUnits.find(unit.substr(0, 2));
    return it != kUnits.end() ? v * it->second : v;
}

Matrix transform(const std::string &s) {
    Matrix m;
    constexpr double kTurn = 3.14159265358979323846 / 180;
    for (size_t at = 0; at < s.size();) {
        const size_t open = s.find('(', at), close = s.find(')', at);
        if (open == std::string::npos || close == std::string::npos || close < open) break;
        std::string name;
        for (size_t i = at; i < open; ++i)
            if (std::isalpha(static_cast<unsigned char>(s[i]))) name += s[i];
        const std::vector<double> v = numbers(s.substr(open + 1, close - open - 1));
        const auto n = [&](size_t i, double other = 0) { return i < v.size() ? v[i] : other; };
        if (name == "matrix" && v.size() == 6) m = m.times({v[0], v[1], v[2], v[3], v[4], v[5]});
        else if (name == "translate") m = m.times({1, 0, 0, 1, n(0), n(1)});
        else if (name == "scale") m = m.times({n(0, 1), 0, 0, n(1, n(0, 1)), 0, 0});
        else if (name == "rotate") {
            const double c = std::cos(n(0) * kTurn), k = std::sin(n(0) * kTurn);
            m = m.times({1, 0, 0, 1, n(1), n(2)}).times({c, k, -k, c, 0, 0}).times({1, 0, 0, 1, -n(1), -n(2)});
        } else if (name == "skewX") m = m.times({1, 0, std::tan(n(0) * kTurn), 1, 0, 0});
        else if (name == "skewY") m = m.times({1, std::tan(n(0) * kTurn), 0, 1, 0, 0});
        at = close + 1;
    }
    return m;
}

void apply(Look &look, const std::string &name, const std::string &raw) {
    const std::string v = trim(raw), l = lower(v);
    if (v.empty() || l == "inherit") return;
    if (name == "fill") look.fill = v;
    else if (name == "fill-opacity") look.fill_opacity = std::atof(v.c_str());
    else if (name == "opacity") look.opacity *= std::clamp(std::atof(v.c_str()), 0.0, 1.0);
    else if (name == "font-size") {
        static const std::map<std::string, float> kSizes = {{"xx-small", 9.f}, {"x-small", 10.f}, {"small", 13.f}, {"medium", 16.f}, {"large", 18.f}, {"x-large", 24.f}, {"xx-large", 32.f}};
        const auto it = kSizes.find(l);
        look.font.size = it != kSizes.end() ? it->second : static_cast<float>(length(v, look.font.size, look.font.size));
    } else if (name == "font-family") look.font.families = v;
    else if (name == "font-weight") look.font.weight = l == "bold" || l == "bolder" ? 700 : l == "normal" ? 400 : l == "lighter" ? 300 : std::clamp(std::atoi(v.c_str()), 1, 1000);
    else if (name == "font-style") look.font.italic = l == "italic" || l.rfind("oblique", 0) == 0;
    else if (name == "font") {
        canvas::Font f = look.font;
        if (f.parse(v)) look.font = f;
    } else if (name == "text-anchor") look.anchor = l;
    else if (name == "dominant-baseline" || name == "alignment-baseline") look.baseline = l;
    else if (name == "letter-spacing") look.spacing = l == "normal" ? 0 : length(v, look.font.size);
    else if (name == "display") look.shown = look.shown && l != "none";
    else if (name == "visibility") look.shown = look.shown && l == "visible";
    else if (name == "white-space") look.keep_spaces = l.rfind("pre", 0) == 0;
    else if (name == "xml:space") look.keep_spaces = l == "preserve";
}

void style(Look &look, const Attrs &attrs) {
    for (const auto &[name, v] : attrs) {
        if (name == "transform") look.matrix = look.matrix.times(transform(v));
        else if (name != "style") apply(look, name, v);
    }
    // Styles win over the attributes, and the later of two over the earlier.
    for (const auto &[name, v] : attrs) {
        if (name != "style") continue;
        for (size_t at = 0; at < v.size();) {
            const size_t end = std::min(v.find(';', at), v.size()), colon = v.find(':', at);
            if (colon < end) {
                std::string value = v.substr(colon + 1, end - colon - 1);
                if (const size_t bang = value.find('!'); bang != std::string::npos) value.resize(bang);
                const std::string prop = lower(trim(v.substr(at, colon - at)));
                if (prop == "transform") look.matrix = look.matrix.times(transform(value));
                else apply(look, prop, value);
            }
            at = end + 1;
        }
    }
}

// Pieces in one look; those of a chunk (from one given x or y to the next) are aligned together.
struct Piece {
    Look look;
    std::string text;
    double dx = 0, dy = 0;
};
struct Chunk {
    double x = 0, y = 0;
    std::vector<Piece> pieces;
};

class Reader {
 public:
    Reader(const std::string &s, canvas::Canvas &on, const canvas::TextSource &source) : s_(s), on_(on), source_(source) {}

    void read(Look base, double w, double h) {
        std::vector<std::pair<std::string, Look>> open;  // what is around, by tag
        base_ = std::move(base);
        int hidden = 0;  // within what is not drawn where it stands
        for (size_t at = 0; at < s_.size();) {
            const size_t lt = std::min(s_.find('<', at), s_.size());
            if (lt > at && in_text_ > 0 && hidden == 0 && !open.empty()) say(entities(s_.substr(at, lt - at)), open.back().second);
            if (lt == s_.size()) break;
            if (s_.compare(lt, 4, "<!--") == 0) {
                at = after("-->", lt);
                continue;
            }
            if (s_.compare(lt, 9, "<![CDATA[") == 0 || s_.compare(lt, 2, "<!") == 0 || s_.compare(lt, 2, "<?") == 0) {
                at = after(s_.compare(lt, 3, "<![") == 0 ? "]]>" : ">", lt);
                continue;
            }
            bool closed = false;
            std::string tag;
            const Attrs attrs = tag_at(lt, &tag, &closed, &at);
            const bool leaves = tag.size() > 1 && tag[0] == '/';
            const std::string name = leaves ? tag.substr(1) : tag;
            static const std::vector<std::string> kHidden = {"defs", "symbol", "clippath", "mask", "pattern", "marker", "title", "desc", "style", "script", "metadata", "foreignobject"};
            const bool hides = std::find(kHidden.begin(), kHidden.end(), name) != kHidden.end();
            if (leaves) {
                if (hides && hidden > 0) --hidden;
                while (!open.empty()) {
                    const std::string was = open.back().first;
                    open.pop_back();
                    if (was == "text" && --in_text_ == 0) finish();
                    if (was == name) break;
                }
                continue;
            }
            if (name == "lwv-mask") {  // (only_mask in svg.cpp)
                inside_ = !leaves;
                if (inside_) hidden = 0;
            }
            if (hides) {
                if (!closed) ++hidden;
                if (!closed) open.emplace_back(name, open.empty() ? base_ : open.back().second);
                continue;
            }
            Look look = open.empty() ? base_ : open.back().second;
            const bool root = open.empty() && name == "svg";
            style(look, attrs);
            if (root) only_ = std::any_of(attrs.begin(), attrs.end(), [](const auto &a) { return a.first == "lwv-only"; });
            if (root) look.matrix = base_.matrix.times(view(attrs, w, h));
            if (name == "text") {
                if (!closed && ++in_text_ == 1) chunks_.assign(1, Chunk{});
                if (in_text_ == 1) place(attrs, look, true);
            } else if (in_text_ > 0) {
                place(attrs, look, false);
            }
            if (!closed) open.emplace_back(name, std::move(look));
        }
    }

 private:
    size_t after(const char *what, size_t at) const {
        const size_t i = s_.find(what, at);
        return i == std::string::npos ? s_.size() : i + std::strlen(what);
    }
    Attrs tag_at(size_t at, std::string *name, bool *closed, size_t *next) const {
        Attrs out;
        size_t i = at + 1;
        const auto space = [&](size_t k) { return std::isspace(static_cast<unsigned char>(s_[k])) != 0; };
        while (i < s_.size() && !space(i) && s_[i] != '>' && !(s_[i] == '/' && i > at + 1)) *name += s_[i++];
        *name = lower(*name);
        while (i < s_.size() && s_[i] != '>') {
            if (space(i) || s_[i] == '/') {
                *closed = s_[i] == '/';
                ++i;
                continue;
            }
            *closed = false;
            std::string key, value;
            while (i < s_.size() && !space(i) && s_[i] != '=' && s_[i] != '>' && s_[i] != '/') key += s_[i++];
            while (i < s_.size() && space(i)) ++i;
            if (i < s_.size() && s_[i] == '=') {
                ++i;
                while (i < s_.size() && space(i)) ++i;
                if (i < s_.size() && (s_[i] == '"' || s_[i] == '\'')) {
                    const size_t end = std::min(s_.find(s_[i], i + 1), s_.size());
                    value = s_.substr(i + 1, end - i - 1);
                    i = end + 1;
                } else {
                    while (i < s_.size() && !space(i) && s_[i] != '>') value += s_[i++];
                }
            }
            out.emplace_back(lower(key), entities(value));
        }
        *next = std::min(i + 1, s_.size());
        return out;
    }
    // The root's viewBox in the w x h it is shown in, as nanosvg places it.
    Matrix view(const Attrs &attrs, double w, double h) {
        wide_ = w, high_ = h;
        std::vector<double> box;
        std::string keep;
        for (const auto &[name, v] : attrs) {
            if (name == "viewbox") box = numbers(v);
            if (name == "preserveaspectratio") keep = lower(v);
        }
        if (box.size() != 4 || !(box[2] > 0) || !(box[3] > 0)) return {};
        wide_ = box[2], high_ = box[3];
        double sx = w / box[2], sy = h / box[3];
        if (keep.find("none") == std::string::npos) sx = sy = keep.find("slice") != std::string::npos ? std::max(sx, sy) : std::min(sx, sy);
        const auto spare = [&](double all, double used, const char *low, const char *high) { return keep.find(low) != std::string::npos ? 0 : keep.find(high) != std::string::npos ? all - used : (all - used) / 2; };
        return {sx, 0, 0, sy, spare(w, box[2] * sx, "xmin", "xmax") - box[0] * sx, spare(h, box[3] * sy, "ymin", "ymax") - box[1] * sy};
    }

    void place(const Attrs &attrs, const Look &look, bool first) {
        std::optional<double> x, y;
        for (const auto &[name, v] : attrs) {
            if (v.empty()) continue;
            if (name == "x") x = length(v, look.font.size, wide_);
            else if (name == "y") y = length(v, look.font.size, high_);
            else if (name == "dx") dx_ += length(v, look.font.size, wide_);
            else if (name == "dy") dy_ += length(v, look.font.size, high_);
        }
        if (first) {
            chunks_.back().x = x.value_or(0), chunks_.back().y = y.value_or(0);
        } else if (x || y) {
            Chunk c;
            c.x = x.value_or(std::numeric_limits<double>::quiet_NaN());  // where the one before ends
            c.y = y.value_or(std::numeric_limits<double>::quiet_NaN());
            chunks_.push_back(std::move(c));
        }
    }
    void say(const std::string &raw, const Look &look) {
        std::string text;
        if (look.keep_spaces) {
            text = raw;
        } else {
            const auto &now = chunks_.back().pieces;
            bool space = now.empty() || (!now.back().text.empty() && now.back().text.back() == ' ');
            for (char c : raw) {
                const bool is = std::isspace(static_cast<unsigned char>(c)) != 0;
                if (!is || !space) text += is ? ' ' : c;
                space = is;
            }
        }
        if (text.empty()) return;
        chunks_.back().pieces.push_back({look, std::move(text), dx_, dy_});
        dx_ = dy_ = 0;
    }
    void finish() {
        double end_x = 0, end_y = 0;
        for (Chunk &c : chunks_) {
            if (c.pieces.empty()) continue;
            if (std::string &last = c.pieces.back().text; !c.pieces.back().look.keep_spaces && last.back() == ' ') last.pop_back();
            double x = std::isnan(c.x) ? end_x : c.x, y = std::isnan(c.y) ? end_y : c.y, all = 0;
            std::vector<double> widths;
            for (const Piece &p : c.pieces) {
                use(p.look);
                widths.push_back(on_.measure(source_, p.text).width);
                all += widths.back() + p.dx;
            }
            const std::string &anchor = c.pieces.front().look.anchor;
            x -= anchor == "middle" ? all / 2 : anchor == "end" ? all : 0;
            for (size_t i = 0; i < c.pieces.size(); ++i) {
                const Piece &p = c.pieces[i];
                x += p.dx, y += p.dy;
                if (p.look.shown && (!only_ || inside_) && use(p.look)) on_.draw_text(source_, p.text, x, y, std::numeric_limits<double>::infinity(), false);
                x += widths[i];
            }
            end_x = x, end_y = y;
        }
        chunks_.clear();
        dx_ = dy_ = 0;
    }
    bool use(const Look &look) {
        auto &st = on_.state();
        st.matrix = look.matrix;
        st.font = look.font;
        st.letter_spacing = look.spacing;
        const std::string &b = look.baseline;
        st.baseline = b == "middle" || b == "central" ? "middle" : b == "hanging" || b == "text-before-edge" || b == "text-top" ? (b == "hanging" ? "hanging" : "top")
                    : b == "text-after-edge" || b == "ideographic" || b == "text-bottom" ? "ideographic" : "alphabetic";
        st.alpha = std::clamp(look.opacity * look.fill_opacity, 0.0, 1.0);
        auto paint = std::make_shared<canvas::Paint>();
        const std::string fill = lower(look.fill);
        if (fill == "none" || fill == "transparent") return false;
        if (fill.rfind("url(", 0) != 0) canvas::parse_color(look.fill, &paint->color);
        st.fill = std::move(paint);
        return true;
    }

    const std::string &s_;
    canvas::Canvas &on_;
    const canvas::TextSource &source_;
    Look base_;
    double wide_ = 0, high_ = 0;  // what percentages are of
    bool only_ = false, inside_ = false;  // only what is in <lwv-mask>
    int in_text_ = 0;
    std::vector<Chunk> chunks_;
    double dx_ = 0, dy_ = 0;
};

}  // namespace

bool Svg::has_text(const std::string &source) { return source.find("<text") != std::string::npos; }

std::shared_ptr<const Image> Svg::lettered(const std::shared_ptr<const Image> &pic, const std::string &source, float width, float height, Color current, Fill fill,
                                           Color fill_color, const canvas::TextSource &text) {
    if (!pic || pic->width <= 0 || pic->height <= 0 || !(width > 0) || !(height > 0)) return pic;
    std::string s = source;
    char hex[8];
    std::snprintf(hex, sizeof hex, "#%02x%02x%02x", current.r, current.g, current.b);
    for (std::string low = lower(s); size_t at = low.rfind("currentcolor");) {
        if (at == std::string::npos) break;
        s.replace(at, 12, hex);
        low.resize(at);
    }
    canvas::Canvas on(pic->width, pic->height);
    on.put(pic->rgba.data(), pic->width, pic->height, 0, 0, 0, 0, pic->width, pic->height);
    Look base;
    const double w = pic->width, h = pic->height, scale = std::min(w / width, h / height);
    base.matrix = {scale, 0, 0, scale, (w - width * scale) / 2, (h - height * scale) / 2};
    if (fill == Fill::None) base.fill = "none";
    if (fill == Fill::Color) {
        std::snprintf(hex, sizeof hex, "#%02x%02x%02x", fill_color.r, fill_color.g, fill_color.b);
        base.fill = hex;
        base.fill_opacity = fill_color.a / 255.0;
    }
    Reader(s, on, text).read(base, width, height);
    auto out = std::make_shared<Image>(*pic);
    out->rgba = on.get(0, 0, pic->width, pic->height);
    return out;
}

canvas::Matrix svg_transform(const std::string &value) { return transform(value); }

}  // namespace lwv::render
