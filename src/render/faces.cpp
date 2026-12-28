// SPDX-License-Identifier: MIT
#include "render/faces.hpp"

#include "lightwebview_render.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string_view>

namespace lwv::render {
namespace {

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
std::string trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return std::string(s);
}
// Past a string or a comment that starts at i, else i.
size_t skip(std::string_view s, size_t i) {
    if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') {
        const size_t e = s.find("*/", i + 2);
        return e == std::string_view::npos ? s.size() : e + 2;
    }
    if (s[i] == '"' || s[i] == '\'') {
        size_t e = i + 1;
        while (e < s.size() && s[e] != s[i]) e += s[e] == '\\' ? 2 : 1;
        return std::min(e + 1, s.size());
    }
    return i;
}
// Split at `by` outside strings, comments and brackets.
std::vector<std::string> split(std::string_view s, char by) {
    std::vector<std::string> out(1);
    int depth = 0;
    for (size_t i = 0; i < s.size();) {
        if (const size_t e = skip(s, i); e != i) {
            if (s[i] != '/') out.back().append(s.substr(i, e - i));
            i = e;
            continue;
        }
        const char c = s[i++];
        // (an unquoted url() may hold quotes' and separators' characters: a data: URL)
        if (c == '(' && lower(std::string(out.back().substr(out.back().size() - std::min<size_t>(3, out.back().size())))) == "url") {
            size_t k = i;
            while (k < s.size() && std::isspace(static_cast<unsigned char>(s[k]))) ++k;
            if (k < s.size() && s[k] != '"' && s[k] != '\'') {
                const size_t e = std::min(s.find(')', k), s.size());
                out.back().append(s.substr(i - 1, e - i + 1));
                i = e;
                ++depth;
                continue;
            }
        }
        if (c == '(') ++depth;
        if (c == ')') depth = std::max(0, depth - 1);
        if (c == by && depth == 0) out.emplace_back();
        else out.back() += c;
    }
    for (auto &p : out) p = trim(p);
    return out;
}
std::string unquote(std::string s) {
    s = trim(s);
    if (s.size() >= 2 && (s[0] == '"' || s[0] == '\'') && s.back() == s[0]) s = s.substr(1, s.size() - 2);
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '\\' && i + 1 < s.size()) ++i;
        out += s[i];
    }
    return out;
}
// What is in name( ... ) at the start of s.
std::optional<std::string> call(const std::string &s, const char *name) {
    const std::string l = lower(s), n = std::string(name) + "(";
    const size_t at = l.find(n);
    if (at == std::string::npos) return std::nullopt;
    size_t i = at + n.size();
    const size_t from = i;
    while (i < s.size() && s[i] != ')') {
        const size_t e = skip(s, i);
        i = e != i && s[i] != '/' ? e : i + 1;
    }
    return unquote(s.substr(from, i - from));
}
int weight_of(const std::string &s) {
    if (s == "normal") return 400;
    if (s == "bold") return 700;
    const int v = std::atoi(s.c_str());
    return v >= 1 && v <= 1000 ? v : 400;
}

void read_face(const std::string &block, const std::function<std::string(const std::string &)> &resolve, std::vector<FaceRule> &out) {
    FaceRule f;
    for (const std::string &d : split(block, ';')) {
        const size_t colon = d.find(':');
        if (colon == std::string::npos) continue;
        const std::string name = lower(trim(d.substr(0, colon))), value = trim(d.substr(colon + 1)), low = lower(value);
        auto percent = [&]() -> std::optional<float> {
            if (low.find('%') == std::string::npos) return std::nullopt;
            return std::strtof(low.c_str(), nullptr) / 100;
        };
        if (name == "font-family") {
            f.name = unquote(value);
            f.family = lower(f.name);
        } else if (name == "font-style") {
            f.italic = low.rfind("italic", 0) == 0 || low.rfind("oblique", 0) == 0;
        } else if (name == "font-weight") {
            const auto parts = split(low, ' ');
            f.weight_low = f.weight_high = weight_of(parts[0]);
            if (parts.size() > 1 && !parts.back().empty()) f.weight_high = std::max(f.weight_low, weight_of(parts.back()));
        } else if (name == "unicode-range") {
            f.ranges.clear();
            for (const std::string &r : split(low, ',')) {
                if (r.size() < 3 || r[0] != 'u' || r[1] != '+') continue;
                std::string from = r.substr(2), to = from;
                if (const size_t dash = from.find('-'); dash != std::string::npos) {
                    to = from.substr(dash + 1);
                    from = from.substr(0, dash);
                }
                std::replace(from.begin(), from.end(), '?', '0');
                std::replace(to.begin(), to.end(), '?', 'f');
                f.ranges.emplace_back(static_cast<uint32_t>(std::strtoul(from.c_str(), nullptr, 16)), static_cast<uint32_t>(std::strtoul(to.c_str(), nullptr, 16)));
            }
        } else if (name == "font-display") {
            f.block = low == "block";
        } else if (name == "size-adjust") {
            if (auto v = percent(); v && *v > 0) f.size_adjust = *v;
        } else if (name == "ascent-override") {
            f.ascent = percent();
        } else if (name == "descent-override") {
            f.descent = percent();
        } else if (name == "line-gap-override") {
            f.line_gap = percent();
        } else if (name == "src") {
            std::vector<FaceRule::Source> sources;
            for (const std::string &s : split(value, ',')) {
                if (auto l = call(s, "local")) {
                    sources.push_back({{}, lower(*l)});
                    continue;
                }
                auto url = call(s, "url");
                if (!url || url->empty()) continue;
                std::string format = lower(call(s, "format").value_or(""));
                if (format.empty()) {
                    const std::string path = lower(url->substr(0, url->find_first_of("?#")));
                    if (path.size() > 4 && (path.compare(path.size() - 4, 4, ".eot") == 0 || path.compare(path.size() - 4, 4, ".svg") == 0)) continue;
                } else if (format.rfind("woff", 0) != 0 && format.rfind("truetype", 0) != 0 && format.rfind("opentype", 0) != 0) {
                    continue;
                }
                std::string full = url->rfind("data:", 0) == 0 ? *url : resolve(*url);
                if (!full.empty()) sources.push_back({std::move(full), {}});
            }
            if (!sources.empty()) f.sources = std::move(sources);  // (an earlier src was for browsers that take no lists)
        }
    }
    if (!f.family.empty() && !f.sources.empty()) out.push_back(std::move(f));
}

void read_keyframes(const std::string &block, Keyframes &out) {
    for (size_t i = 0; i < block.size();) {
        const size_t open = block.find('{', i);
        if (open == std::string::npos) break;
        size_t k = open + 1;
        while (k < block.size() && block[k] != '}') {
            const size_t e = skip(block, k);
            k = e != k ? e : k + 1;
        }
        Keyframes::Frame f;
        for (const std::string &d : split(block.substr(open + 1, k - open - 1), ';')) {
            const size_t colon = d.find(':');
            if (colon == std::string::npos) continue;
            std::string name = trim(d.substr(0, colon)), value = trim(d.substr(colon + 1));
            if (name.rfind("--", 0) != 0) name = lower(name);
            if (name.rfind("-webkit-", 0) == 0) name.erase(0, 8);
            if (value.find('!') != std::string::npos) continue;  // (!important is not for here)
            if (name == "animation-timing-function") f.easing = lower(value);
            else if (!value.empty()) f.values.emplace_back(std::move(name), std::move(value));
        }
        for (std::string at : split(block.substr(i, open - i), ',')) {
            at = lower(at);
            char *end = nullptr;
            const double v = std::strtod(at.c_str(), &end);
            if (at == "from" || at == "to") f.at = at == "to" ? 1 : 0;
            else if (end != at.c_str() && *end == '%' && v >= 0 && v <= 100) f.at = v / 100;
            else continue;
            out.frames.push_back(f);
        }
        i = k + 1;
    }
    std::stable_sort(out.frames.begin(), out.frames.end(), [](const auto &a, const auto &b) { return a.at < b.at; });
}

}  // namespace

Keyframes parse_keyframes(const std::string &block) {
    Keyframes k;
    read_keyframes(block, k);
    return k;
}

std::string FaceRule::source_key() const {
    std::string k;
    for (const Source &s : sources) k += s.url.empty() ? "l:" + s.local + "\n" : "u:" + s.url + "\n";
    return k;
}

SheetScan scan_sheet(const std::string &css, const std::function<std::string(const std::string &)> &resolve) {
    SheetScan out;
    for (size_t i = 0; i < css.size();) {
        if (const size_t e = skip(css, i); e != i) {
            i = e;
            continue;
        }
        if (css[i] != '@') {
            ++i;
            continue;
        }
        if (css.size() - i > 10 && lower(css.substr(i, 10)) == "@font-face") {
            size_t from = css.find('{', i), k = from;
            if (from == std::string::npos) break;
            ++k;
            while (k < css.size() && css[k] != '}') {
                const size_t e = skip(css, k);
                k = e != k ? e : k + 1;
            }
            read_face(css.substr(from + 1, k - from - 1), resolve, out.faces);
            i = k;
        } else if (const size_t w = lower(css.substr(i, 18)) == "@-webkit-keyframes" ? 18 : lower(css.substr(i, 10)) == "@keyframes" ? 10 : 0; w != 0) {
            const size_t from = css.find('{', i);
            if (from == std::string::npos) break;
            size_t k = from + 1;
            for (int depth = 1; k < css.size() && depth > 0;) {
                const size_t e = skip(css, k);
                if (e != k) { k = e; continue; }
                depth += css[k] == '{' ? 1 : css[k] == '}' ? -1 : 0;
                ++k;
            }
            auto rule = std::make_shared<Keyframes>();
            read_keyframes(css.substr(from + 1, k - from - 2), *rule);
            const std::string name = unquote(css.substr(i + w, from - i - w));
            const bool known = w == 18 && std::any_of(out.keyframes.begin(), out.keyframes.end(), [&](const auto &x) { return x.first == name; });
            if (!name.empty() && !known) out.keyframes.emplace_back(name, std::move(rule));
            i = k;
        } else if (css.size() - i > 7 && lower(css.substr(i, 7)) == "@import") {
            size_t k = i + 7;
            while (k < css.size() && css[k] != ';') {
                const size_t e = skip(css, k);
                k = e != k ? e : k + 1;
            }
            const std::string rule = trim(css.substr(i + 7, k - i - 7));
            std::string url = call(rule, "url").value_or("");
            if (url.empty() && !rule.empty() && (rule[0] == '"' || rule[0] == '\'')) url = unquote(rule.substr(0, skip(rule, 0)));
            if (std::string full = url.empty() ? std::string() : resolve(url); !full.empty()) out.imports.push_back(std::move(full));
            i = k;
        } else {
            ++i;
        }
    }
    return out;
}

std::vector<const FaceRule *> match_faces(const std::vector<FaceRule> &faces, const std::string &family, int weight, bool italic) {
    // How far a rule is from what is asked: the style first, then the weight in the order CSS Fonts looks for it.
    auto distance = [&](const FaceRule &f) {
        int d = f.italic == italic ? 0 : 100000;
        if (weight >= f.weight_low && weight <= f.weight_high) return d;
        const bool above = f.weight_low > weight;
        const int off = above ? f.weight_low - weight : weight - f.weight_high;
        if (weight >= 400 && weight <= 500) d += above && f.weight_low <= 500 ? off : above ? 20000 + off : 10000 + off;
        else d += above == (weight > 500) ? off : 10000 + off;
        return d;
    };
    const FaceRule *best = nullptr;
    int least = 0;
    for (const FaceRule &f : faces) {
        if (f.family != family) continue;
        const int d = distance(f);
        if (best == nullptr || d <= least) best = &f, least = d;
    }
    std::vector<const FaceRule *> out;
    if (best == nullptr) return out;
    for (auto f = faces.rbegin(); f != faces.rend(); ++f)  // a later rule wins over an earlier one
        if (f->family == family && f->italic == best->italic && f->weight_low == best->weight_low && f->weight_high == best->weight_high) out.push_back(&*f);
    return out;
}

char32_t next_char(std::string_view s, size_t &at) {
    const auto b = static_cast<unsigned char>(s[at++]);
    if (b < 0x80) return b;
    const int more = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : -1;
    if (more < 0) return 0xFFFD;
    char32_t c = b & (0x3F >> more);
    for (int i = 0; i < more; ++i) {
        if (at >= s.size() || (static_cast<unsigned char>(s[at]) & 0xC0) != 0x80) return 0xFFFD;
        c = c << 6 | (static_cast<unsigned char>(s[at++]) & 0x3F);
    }
    return c;
}

std::vector<std::string> family_names(const std::string &list) {
    std::vector<std::string> out;
    for (const std::string &n : split(list, ',')) out.push_back(lower(unquote(n)));
    return out;
}

}  // namespace lwv::render
