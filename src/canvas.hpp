// SPDX-License-Identifier: MIT
// What <canvas> draws on: a bitmap, and the 2D context's drawing model over it (HTML's canvas chapter), in
// software. No scripts here; canvas_js.cpp gives it to them. One thread.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lwv::canvas {

struct Rgba {
    uint8_t r = 0, g = 0, b = 0, a = 255;
};

struct Matrix {
    double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
    struct Point {
        double x, y;
    };
    Point map(double x, double y) const { return {a * x + c * y + e, b * x + d * y + f}; }
    Matrix times(const Matrix &m) const {  // m first
        return {a * m.a + c * m.b, b * m.a + d * m.b, a * m.c + c * m.d, b * m.c + d * m.d, a * m.e + c * m.f + e, b * m.e + d * m.f + f};
    }
    double det() const { return a * d - b * c; }
    bool invert(Matrix *out) const;
};
using Point = Matrix::Point;

// Lines and curves; arcs are kept as curves.
class Path {
 public:
    void move(Point p);
    void line(Point p);
    void quad(Point c, Point p);
    void cubic(Point c1, Point c2, Point p);
    void close();
    void rect(const Matrix &m, double x, double y, double w, double h);
    void round_rect(const Matrix &m, double x, double y, double w, double h, std::array<Point, 4> radii);  // from the top left, clockwise
    // An ellipse's arc, joined to what there is by a line.
    void ellipse(const Matrix &m, double x, double y, double rx, double ry, double turn, double from, double to, bool backwards);
    void arc_to(const Matrix &m, const Matrix &inverse, double x1, double y1, double x2, double y2, double radius);
    bool svg(const std::string &d);  // an SVG path's text; what comes before an error is kept
    void add(const Path &other, const Matrix &m);
    bool empty() const { return verbs_.empty(); }
    void clear();

    struct Contour {
        std::vector<Point> points;
        bool closed = false;
    };
    std::vector<Contour> flatten(const Matrix &m) const;

 private:
    void need(Point p) {
        if (verbs_.empty()) move(p);
    }
    std::vector<char> verbs_;
    std::vector<Point> points_;
    Point start_{0, 0}, at_{0, 0};
};

struct Bitmap {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;  // premultiplied
};

// What a shape is filled with: a colour, a gradient (its points in the user space of when it is drawn) or a pattern.
struct Paint {
    enum class Kind { Color, Linear, Radial, Conic, Pattern } kind = Kind::Color;
    Rgba color;
    double x0 = 0, y0 = 0, r0 = 0, x1 = 0, y1 = 0, r1 = 0;  // conic: r0 is the angle
    struct Stop {
        double at;
        Rgba color;
    };
    std::vector<Stop> stops;  // in order
    std::shared_ptr<const Bitmap> image;
    bool repeat_x = true, repeat_y = true;
    Matrix matrix;  // the pattern's own
    void *object = nullptr;  // the scripts' object of it (canvas_js.cpp)
};

// Coverage of a part of the bitmap.
struct Mask {
    int x = 0, y = 0, w = 0, h = 0;
    std::vector<uint8_t> a;  // none: all of it is covered
    bool empty() const { return w <= 0 || h <= 0; }
};

struct Font {
    std::string families = "sans-serif";
    float size = 10;
    int weight = 400;
    bool italic = false;
    bool parse(const std::string &css);  // the font shorthand; false leaves it as it was
};
// A character drawn: where it is along the text (in user units) and its picture at `scale` times the size.
struct Glyph {
    float pen = 0;
    int w = 0, h = 0;
    float left = 0, top = 0;  // from the pen on the baseline to the picture's corner, in its pixels
    std::shared_ptr<const std::vector<uint8_t>> alpha;
};
struct TextSize {
    float width = 0, ascent = 0, descent = 0, em_ascent = 0;
};
// As measureText has it: what is drawn, from the point the text is drawn at.
struct TextExtent {
    double width = 0, left = 0, right = 0, up = 0, down = 0, font_up = 0, font_down = 0;
};
using TextSource = std::function<TextSize(const Font &, const std::string &text, float scale, std::vector<Glyph> *glyphs)>;

class Canvas {
 public:
    Canvas(int width, int height, bool opaque = false);
    void resize(int width, int height);  // clears it and its state
    int width() const { return width_; }
    int height() const { return height_; }
    uint64_t version() const { return version_; }  // grows as it is drawn on
    std::shared_ptr<const Bitmap> snapshot() const;
    const std::vector<uint8_t> &pixels() const { return pixels_; }

    struct State {
        Matrix matrix;
        std::shared_ptr<const Paint> fill = std::make_shared<Paint>(), stroke = std::make_shared<Paint>();
        double alpha = 1, line_width = 1, miter = 10, dash_offset = 0, shadow_blur = 0, shadow_x = 0, shadow_y = 0, letter_spacing = 0;
        Rgba shadow{0, 0, 0, 0};
        std::vector<double> dash;
        std::string op = "source-over", cap = "butt", join = "miter", align = "start", baseline = "alphabetic", direction = "inherit",
                    font_text = "10px sans-serif", smoothing_quality = "low", filter = "none";
        Font font;
        bool smoothing = true;
        int cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;     // the clip's bounds
        std::shared_ptr<const std::vector<uint8_t>> clip;  // over the whole bitmap; null: all of the bounds
    };
    State &state() { return state_; }
    void save() { saved_.push_back(state_); }
    void restore();
    void reset();
    Path &path() { return path_; }

    void fill(const Path &p, const Matrix &m, bool even_odd);
    void stroke(const Path &p, const Matrix &m);
    void clip(const Path &p, const Matrix &m, bool even_odd);
    void clear_rect(double x, double y, double w, double h);
    void fill_rect(double x, double y, double w, double h);
    void stroke_rect(double x, double y, double w, double h);
    bool contains(const Path &p, const Matrix &m, double x, double y, bool even_odd, bool stroked) const;  // (x, y) in pixels
    void draw_image(const std::shared_ptr<const Bitmap> &image, double sx, double sy, double sw, double sh, double dx, double dy, double dw, double dh);
    void draw_text(const TextSource &source, const std::string &text, double x, double y, double max_width, bool stroked);
    TextExtent measure(const TextSource &source, const std::string &text) const;
    std::vector<uint8_t> get(int x, int y, int w, int h) const;  // straight RGBA; outside: transparent
    void put(const uint8_t *rgba, int w, int h, int x, int y, int dirty_x, int dirty_y, int dirty_w, int dirty_h);

 private:
    struct Sampler;
    TextSize advance(const TextSource &source, const std::string &text) const;
    Point anchor(const TextSize &size) const;  // from where text is drawn to its left end on the baseline
    std::vector<Path::Contour> outline(const Path &p, const Matrix &m) const;  // the stroke's shape, in pixels
    bool whole(const Matrix &m, double x, double y, double w, double h, Mask *out) const;
    Mask cover(const std::vector<Path::Contour> &shape, bool even_odd) const;
    void paint(const Mask &mask, const Sampler &with);
    void shadow_of(const Mask &mask, const Sampler &with);
    void blend(const Mask &mask, const Sampler &with, double alpha, const std::string &op);

    int width_ = 0, height_ = 0;
    std::vector<uint8_t> pixels_;  // premultiplied RGBA
    bool opaque_ = false;  // {alpha: false}: black where nothing is drawn
    uint64_t version_ = 1;
    mutable std::shared_ptr<const Bitmap> snapshot_;
    mutable uint64_t snapshot_version_ = 0;
    State state_;
    std::vector<State> saved_;
    Path path_;
    mutable std::shared_ptr<const Bitmap> reduced_, reduced_from_;  // the last picture drawn much smaller, made so
    mutable int reduced_by_ = 0;
};

std::vector<uint8_t> encode_png(const std::vector<uint8_t> &straight_rgba, int width, int height);
// #rgb, rgb(), hsl() and the names of colours; what more CSS has is the layout's to read.
bool parse_color(const std::string &css, Rgba *out);
std::shared_ptr<const Bitmap> premultiplied(const uint8_t *rgba, int width, int height);

}  // namespace lwv::canvas
