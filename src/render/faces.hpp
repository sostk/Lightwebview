// SPDX-License-Identifier: MIT
// @font-face: the rules of a style sheet, and which of them an element's font asks for.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace lwv::render {

struct FaceRule {
    std::string family;  // lower case
    std::string name;    // as written
    int weight_low = 400, weight_high = 400;
    bool italic = false;
    std::vector<std::pair<uint32_t, uint32_t>> ranges;  // unicode-range; empty: everything
    struct Source {
        std::string url, local;  // one of them; local in lower case
    };
    std::vector<Source> sources;
    bool block = false;  // font-display: block: text is not seen until it is here
    float size_adjust = 1;
    std::optional<float> ascent, descent, line_gap;  // the overrides, in ems

    bool has(char32_t c) const {
        if (ranges.empty()) return true;
        for (const auto &[from, to] : ranges)
            if (c >= from && c <= to) return true;
        return false;
    }
    std::string source_key() const;  // the same for rules of the same files
};

// An @keyframes rule: what it gives at each part of the way (0 to 1), in order.
struct Keyframes {
    struct Frame {
        double at = 0;
        std::vector<std::pair<std::string, std::string>> values;  // property, value
        std::string easing;  // animation-timing-function, until the next; empty: the animation's
    };
    std::vector<Frame> frames;
};

Keyframes parse_keyframes(const std::string &block);  // what is in the rule's braces

struct SheetScan {
    std::vector<FaceRule> faces;
    std::vector<std::pair<std::string, std::shared_ptr<const Keyframes>>> keyframes;
    std::vector<std::string> imports;  // resolved
};
// The @font-face rules and @imports of a style sheet, wherever in it. resolve: a URL as the sheet means it.
SheetScan scan_sheet(const std::string &css, const std::function<std::string(const std::string &)> &resolve);

// The rules of a family that suit best (several when they share a style and differ in unicode-range), those that
// come first in use first.
std::vector<const FaceRule *> match_faces(const std::vector<FaceRule> &faces, const std::string &family, int weight, bool italic);

// The next character of UTF-8 text from `at` on, which moves past it (U+FFFD for what is not UTF-8).
char32_t next_char(std::string_view text, size_t &at);

}  // namespace lwv::render
