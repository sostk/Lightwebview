// SPDX-License-Identifier: MIT
// SVG documents drawn as images: inline <svg> elements and SVG files (img, CSS backgrounds), with nanosvg.
// nanosvg draws paths, basic shapes, gradients, transforms and presentation attributes; it has no
// <style> sheets or filters, which then draw nothing. <text> is drawn after it (svg_text.cpp).
#pragma once

#include "../canvas.hpp"
#include "lightwebview_render.hpp"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>

namespace lwv::render {

// The value of a transform attribute.
canvas::Matrix svg_transform(const std::string &value);

// The element of an SVG document with an id, as text; a <symbol> as an <svg>. Empty: there is none.
std::string svg_element(const std::string &document, const std::string &id);
// Each <use> of a document replaced by what it stands for.
std::string expand_uses(const std::string &document);

class Svg {
 public:
    // Null if the source is not an SVG document nanosvg can read.
    static std::shared_ptr<Svg> parse(std::string source);
    // True if bytes look like an SVG document (for content fetched as an image).
    static bool sniff(const std::string &bytes);

    // Intrinsic size in CSS pixels (width/height, else the viewBox; 300x150 without either).
    float width() const { return width_; }
    float height() const { return height_; }
    // Whether the root element says how wide or high it is (in more than percent).
    bool sized() const { return sized_; }

    enum class Fill { Keep, None, Color };
    // Whether the root element says what its units are.
    bool has_view() const { return view_; }
    // An <svg> of a page without a viewBox: its units are the page's, in a box of any size. Null: it has one.
    std::shared_ptr<Svg> in_box(float w, float h) const;
    // The picture at w x h pixels, letterboxed as preserveAspectRatio="xMidYMid meet" does. currentColor
    // becomes `current`; fill (Fill::None, Fill::Color) is given to the root element, so shapes without a
    // fill of their own take it. Results are cached. Null if it cannot be drawn.
    std::shared_ptr<const Image> raster(int w, int h, Color current, Fill fill = Fill::Keep, Color fill_color = {},
                                        float density = 1, const canvas::TextSource *text = nullptr) const;
    // Whether a mask has text in it: raster() needs `text` then, and keeps nothing.
    static bool text_in_mask(const std::string &source);

    // pic, a picture of the document source (of width x height CSS pixels), with its text on it.
    static bool has_text(const std::string &source);
    static std::shared_ptr<const Image> lettered(const std::shared_ptr<const Image> &pic, const std::string &source, float width, float height, Color current, Fill fill,
                                                 Color fill_color, const canvas::TextSource &text);
    const std::string &source() const { return source_; }

 private:
    std::string source_;
    float width_ = 300, height_ = 150;
    bool sized_ = true, view_ = false;
    mutable std::mutex mutex_;
    mutable std::map<std::tuple<int, int, uint32_t, int, uint32_t>, std::shared_ptr<const Image>> cache_;
};

}  // namespace lwv::render
