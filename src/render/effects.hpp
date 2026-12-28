// Changes to what a page has drawn: the colour functions of CSS filter, and round corners that cut pictures.
#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "lightwebview_render.hpp"

namespace lwv::render {

// What a filter's value does, one after the other; url() is left out.
struct FilterStep {
    enum class Kind { Colours, Blur, Shadow } kind = Kind::Colours;
    std::string value;                // Colours: the functions; Shadow: its colour, or empty
    float deviation = 0, x = 0, y = 0;  // Blur and Shadow, in CSS pixels
};
std::vector<FilterStep> filter_steps(const std::string &value);

// An image with a Gaussian blur, `pad` pixels larger on each side; with a colour: its shape in it, as a shadow.
std::shared_ptr<const Image> blurred(const Image &image, float deviation, int pad, const Color *shape);

// The colour functions of a filter's value (brightness, contrast, grayscale, hue-rotate, invert, opacity,
// saturate, sepia), in order; blur, drop-shadow and url() are left out.
class Filter {
 public:
    explicit Filter(const std::string &value);
    bool empty() const { return steps_.empty(); }
    Color apply(Color c) const;
    std::array<float, 12> colours() const;  // all of them as one, without their alpha
    std::shared_ptr<const Image> apply(const Image &image) const;

 private:
    // Each colour is its row times (r, g, b), plus the row's last; then the alpha's factor.
    struct Step {
        std::array<float, 12> m{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        float alpha = 1;
    };
    std::vector<Step> steps_;
};

// A box with round corners: x and y radii from the top left one, clockwise.
struct RoundBox {
    Box box;
    std::array<float, 8> r{};
    // Whether a corner cuts into b, which is round itself by `own`.
    bool cuts(const Box &b, float own = 0) const;
    // How much of the point (with a pixel of 1/scale around it) is inside: 0 to 1.
    float cover(float x, float y, float scale) const;
};

// The part uv of an image, drawn in `at`, with what is outside of the round boxes cut away. Null for `image`: a
// fill of `at` in white. The result fills `at`.
std::shared_ptr<const Image> cut_round(const Image *image, const Box &uv, const Box &at, const std::vector<RoundBox> &rounds);

}  // namespace lwv::render
