// SPDX-License-Identifier: MIT
#include "render/motion.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

#include "../canvas.hpp"

namespace lwv::render {

namespace {

double bezier(double x1, double y1, double x2, double y2, double x) {
    if (x <= 0 || x >= 1) return std::clamp(x, 0.0, 1.0);
    const auto at = [](double a, double b, double t) { return 3 * a * t * (1 - t) * (1 - t) + 3 * b * t * t * (1 - t) + t * t * t; };
    double lo = 0, hi = 1;
    for (int i = 0; i < 30; ++i) {
        const double mid = (lo + hi) / 2;
        (at(x1, x2, mid) < x ? lo : hi) = mid;
    }
    return at(y1, y2, (lo + hi) / 2);
}

std::vector<double> numbers(const std::string &s) {
    std::vector<double> out;
    for (const char *p = s.c_str(); *p != 0;) {
        char *end = nullptr;
        const double v = std::strtod(p, &end);
        if (end == p) ++p;
        else out.push_back(v), p = end;
    }
    return out;
}

std::string text(double v) {
    char s[40];
    std::snprintf(s, sizeof s, "%.5f", v);
    return s;
}

// A value in pieces: numbers with their unit, words, and the marks between.
struct Piece {
    enum Kind { Number, Word, Mark } kind = Mark;
    double value = 0;
    std::string word;  // a number's unit
};
std::vector<Piece> pieces(const std::string &s) {
    std::vector<Piece> out;
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (std::isspace(c)) {
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
            if (!out.empty() && i < s.size()) out.push_back({Piece::Mark, 0, " "});
            continue;
        }
        const bool sign = (c == '-' || c == '+' || c == '.') && i + 1 < s.size() && (std::isdigit(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '.');
        if (std::isdigit(c) || sign) {
            char *end = nullptr;
            const double v = std::strtod(s.c_str() + i, &end);
            i = static_cast<size_t>(end - s.c_str());
            std::string unit;
            while (i < s.size() && (std::isalpha(static_cast<unsigned char>(s[i])) || s[i] == '%')) unit += static_cast<char>(std::tolower(static_cast<unsigned char>(s[i++])));
            out.push_back({Piece::Number, v, unit});
        } else if (std::isalpha(c) || c == '#' || c == '-' || c == '_') {
            std::string w;
            while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) || s[i] == '-' || s[i] == '#' || s[i] == '_')) w += s[i++];
            out.push_back({Piece::Word, 0, w});
        } else {
            out.push_back({Piece::Mark, 0, std::string(1, s[i++])});
        }
    }
    return out;
}

// Colours as numbers, so that all of them are alike.
std::string plain_colours(const std::string &s) {
    std::string out;
    for (size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (!(std::isalpha(c) || c == '#') || (i > 0 && (std::isalnum(static_cast<unsigned char>(s[i - 1])) || s[i - 1] == '-' || s[i - 1] == '.'))) {
            out += s[i++];
            continue;
        }
        size_t e = i + 1;
        while (e < s.size() && (std::isalnum(static_cast<unsigned char>(s[e])) || s[e] == '-')) ++e;
        if (e < s.size() && s[e] == '(' && (s.compare(i, 3, "rgb") == 0 || s.compare(i, 3, "hsl") == 0)) e = std::min(s.find(')', e), s.size() - 1) + 1;
        const std::string w = s.substr(i, e - i);
        canvas::Rgba q;
        if (canvas::parse_color(w, &q)) out += "rgba(" + std::to_string(q.r) + "," + std::to_string(q.g) + "," + std::to_string(q.b) + "," + text(q.a / 255.0) + ")";
        else out += w;
        i = e;
    }
    return out;
}

struct Function {
    std::string name, args;
};
std::vector<Function> functions(const std::string &s) {
    std::vector<Function> out;
    for (size_t i = 0; i < s.size();) {
        const size_t open = s.find('(', i);
        if (open == std::string::npos) break;
        size_t close = open + 1;
        for (int depth = 1; close < s.size() && depth > 0; ++close) depth += s[close] == '(' ? 1 : s[close] == ')' ? -1 : 0;
        std::string name;
        for (size_t k = i; k < open; ++k)
            if (!std::isspace(static_cast<unsigned char>(s[k]))) name += static_cast<char>(std::tolower(static_cast<unsigned char>(s[k])));
        out.push_back({name, s.substr(open + 1, close - open - 2)});
        i = close;
    }
    return out;
}

}  // namespace

double eased(const std::string &f, double t) {
    if (f == "linear") return t;
    if (f.empty() || f == "ease") return bezier(0.25, 0.1, 0.25, 1, t);
    if (f == "ease-in") return bezier(0.42, 0, 1, 1, t);
    if (f == "ease-out") return bezier(0, 0, 0.58, 1, t);
    if (f == "ease-in-out") return bezier(0.42, 0, 0.58, 1, t);
    if (f.rfind("cubic-bezier(", 0) == 0) {
        const auto v = numbers(f.substr(13));
        return v.size() >= 4 ? bezier(std::clamp(v[0], 0.0, 1.0), v[1], std::clamp(v[2], 0.0, 1.0), v[3], t) : t;
    }
    if (f.rfind("step", 0) == 0) {
        const auto v = numbers(f);
        const double n = f == "step-start" || f == "step-end" || v.empty() ? 1 : std::max(1.0, std::floor(std::abs(v[0])));
        const bool start = f == "step-start" || f.find("start") != std::string::npos;
        return std::clamp((std::floor(t * n + 1e-9) + (start ? 1 : 0)) / n, 0.0, 1.0);
    }
    if (f.rfind("linear(", 0) == 0) {
        const auto v = numbers(f.find('%') == std::string::npos ? f.substr(7) : "");  // (stops with places of their own: as linear)
        if (v.size() < 2) return t;
        const double x = std::clamp(t, 0.0, 1.0) * static_cast<double>(v.size() - 1);
        const size_t i = std::min(static_cast<size_t>(x), v.size() - 2);
        return v[i] + (v[i + 1] - v[i]) * (x - static_cast<double>(i));
    }
    return t;
}

std::string nth(const std::string &list, size_t i) {
    std::vector<std::string> all(1);
    int depth = 0;
    for (char c : list) {
        depth += c == '(' ? 1 : c == ')' ? -1 : 0;
        if (c == ',' && depth == 0) all.emplace_back();
        else if (!all.back().empty() || !std::isspace(static_cast<unsigned char>(c))) all.back() += c;
    }
    std::string s = all[i % all.size()];
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

double milliseconds(const std::string &time) {
    char *end = nullptr;
    const double v = std::strtod(time.c_str(), &end);
    return std::string(end).rfind("ms", 0) == 0 ? v : v * 1000;
}

Moment moment(const Timing &t, double since) {
    Moment m;
    const double at = since - t.delay, whole = t.duration * t.iterations;
    const bool before = t.fill == "backwards" || t.fill == "both", after = t.fill == "forwards" || t.fill == "both";
    double part = 0;
    if (at < 0) {
        m.applies = before;
    } else if (t.duration > 0 && at < whole) {
        m.applies = m.active = true;
        m.iteration = std::floor(at / t.duration);
        part = at / t.duration - m.iteration;
    } else {
        m.over = true;
        m.applies = after;
        m.iteration = std::isinf(t.iterations) ? 0 : std::max(0.0, std::ceil(t.iterations) - 1);
        part = t.iterations <= 0 ? 0 : std::isinf(t.iterations) ? 1 : t.iterations - m.iteration;
    }
    const bool odd = std::fmod(m.iteration, 2) >= 1;
    const bool back = t.direction == "reverse" || (t.direction == "alternate" && odd) || (t.direction == "alternate-reverse" && !odd);
    m.part = back ? 1 - part : part;
    if (t.whole != "linear") m.part = eased(t.whole, m.part);
    return m;
}

std::optional<Between> between(const Keyframes &k, const std::string &property, double part, const std::string &easing) {
    Between b;
    double from = 0, to = 1;
    const std::string *ease = &easing;
    bool any = false;
    const std::string *first_ease = !k.frames.empty() && k.frames.front().at == 0 && !k.frames.front().easing.empty() ? &k.frames.front().easing : &easing;
    ease = first_ease;
    for (const auto &f : k.frames) {
        const std::string *v = nullptr;
        for (const auto &[name, value] : f.values)
            if (name == property) v = &value;
        if (v == nullptr) continue;
        any = true;
        if (f.at <= part) {
            b.from = v, from = f.at;
            ease = f.easing.empty() ? &easing : &f.easing;
        } else {
            b.to = v, to = f.at;
            break;
        }
    }
    if (!any) return std::nullopt;
    if (b.to == nullptr && b.from != nullptr && from >= 1) {
        b.to = b.from;
        b.part = 1;
        return b;
    }
    b.part = to > from ? eased(*ease, std::clamp((part - from) / (to - from), 0.0, 1.0)) : 1;
    return b;
}

std::optional<std::string> mixed(const std::string &a, const std::string &b, double part) {
    if (a == b) return a;
    const auto x = pieces(plain_colours(a)), y = pieces(plain_colours(b));
    if (x.size() != y.size()) return std::nullopt;
    std::string out;
    bool colour = false;
    int in_colour = 0;
    for (size_t i = 0; i < x.size(); ++i) {
        if (x[i].kind != y[i].kind) return std::nullopt;
        if (x[i].kind != Piece::Number) {
            if (x[i].word != y[i].word) return std::nullopt;
            colour = x[i].word == "rgba" || (colour && x[i].word != ")");
            if (x[i].word == "rgba") in_colour = 0;
            out += x[i].word;
            continue;
        }
        std::string unit = x[i].word;
        if (unit != y[i].word) {
            if (x[i].value == 0 && unit.empty()) unit = y[i].word;
            else if (!(y[i].value == 0 && y[i].word.empty())) return std::nullopt;
        }
        double v = x[i].value + (y[i].value - x[i].value) * part;
        if (colour && ++in_colour <= 3) out += std::to_string(static_cast<int>(std::lround(std::clamp(v, 0.0, 255.0))));
        else out += text(v) + unit;
    }
    return out;
}

std::optional<std::string> mixed_transform(const std::string &a, const std::string &b, double part) {
    if (a.find("var(") != std::string::npos || b.find("var(") != std::string::npos) return std::nullopt;
    auto x = functions(a), y = functions(b);
    // Nothing is the same functions doing nothing.
    const auto idle = [](std::vector<Function> of) {
        for (Function &f : of) {
            const bool one = f.name.rfind("scale", 0) == 0;
            if (f.name.rfind("matrix", 0) == 0) return std::vector<Function>{};
            std::string args;
            for (const Piece &p : pieces(f.args)) args += p.kind == Piece::Number ? (one ? "1" : "0" + p.word) : p.word;
            f.args = args;
        }
        return of;
    };
    if (x.empty() && y.empty()) return "none";
    if (x.empty()) x = idle(y);
    if (y.empty()) y = idle(x);
    if (x.size() != y.size()) return std::nullopt;
    std::string out;
    for (size_t i = 0; i < x.size(); ++i) {
        if (x[i].name.rfind("matrix", 0) == 0) return std::nullopt;
        if (x[i].name != y[i].name) return std::nullopt;
        const auto args = mixed(x[i].args, y[i].args, part);
        if (!args) return std::nullopt;
        out += x[i].name + "(" + *args + ") ";
    }
    return out;
}

}  // namespace lwv::render
