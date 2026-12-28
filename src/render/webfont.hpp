// SPDX-License-Identifier: MIT
// A site's font file made into one any renderer may trust: WOFF2, WOFF, TrueType or OpenType (CFF) in, a plain
// TrueType font out. Nothing of the file is passed on: its outlines, widths and character map are read with every
// offset checked, and written anew, with a variable font's weight and optical size applied and composite glyphs taken
// apart. Kerning is written as a list of pairs; hints and other layout features are dropped, but for
// what ligatures there are.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lwv::render {

using FontBytes = std::shared_ptr<const std::vector<uint8_t>>;

// Unpacks WOFF2 and WOFF; TrueType and OpenType come back as they are. Null, with why, when it is none of them.
FontBytes unpack_font(std::string_view file, std::string *error);

// A clean TrueType font from what unpack_font() gave. weight: for a variable font, its place on the wght axis.
// size: the same for the opsz axis (0: the font's own). slant: leaned over, for italics of a family that has none.
// *traits: whether there are these axes (another weight or size then makes another font), and its ligatures.
struct Ligature {
    std::u32string rest;  // what follows the first character
    char32_t is;          // the character of the made font that is all of them
};
using Ligatures = std::unordered_map<char32_t, std::vector<Ligature>>;  // by the first character; the first that fits counts
struct FontTraits {
    bool weight = false;
    float size_low = 0, size_high = 0;
    std::shared_ptr<const Ligatures> ligatures;
};
FontBytes build_font(const std::vector<uint8_t> &font, float weight, float size, bool slant, FontTraits *traits, std::string *error);

}  // namespace lwv::render
