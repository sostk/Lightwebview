// SPDX-License-Identifier: GPL-3.0-or-later
// Draws what depends on what is under it, with GLES2 in the kit's custom draw: mix-blend-mode and backdrop-filter.
#pragma once

#include <array>
#include <memory>
#include <unordered_map>

#include "lightwebview_render.hpp"
#include "wnk/render/renderer.hpp"

namespace lwv {

// Every method on the thread of the GL context.
class Blender {
 public:
    // `op` (a Fill, or an Image with its pixels, `image`) in `box`, in logical units.
    void draw(wnk::render::Renderer &r, const render::Op &op, const std::shared_ptr<const render::Image> &image, const wnk::Rect &box);
    // What is drawn already in `box`, through op.backdrop; `pixel`: how many of the drawable a CSS pixel is.
    void backdrop(wnk::render::Renderer &r, const render::Op &op, const wnk::Rect &box, float radius, float pixel);
    void sweep();  // drops the textures of images that are gone
    void clear();

 private:
    static constexpr size_t kPrograms = 1 + static_cast<size_t>(render::Blend::Luminosity);
    struct Program {
        unsigned id = 0;
        int color = -1;
        bool failed = false;
    };
    struct Texture {
        std::weak_ptr<const render::Image> image;
        unsigned id = 0;
    };
    const Program &program(render::Blend mode);
    unsigned texture(const std::shared_ptr<const render::Image> &image);
    std::array<Program, kPrograms> programs_{};  // Normal: the one that needs no copy of what is under it
    std::unordered_map<const render::Image *, Texture> textures_;
    // A program made once: 0 when it cannot be.
    unsigned made(unsigned *id, const char *fragment);
    void copy_under(const wnk::render::CustomTarget &t, int filter);
    struct Pane {  // a texture to draw on
        unsigned texture = 0, frame = 0;
        int width = 0, height = 0;
    };
    void size(Pane *pane, int width, int height);
    std::array<Pane, 2> panes_{};
    unsigned shrink_ = 0, blur_ = 0, through_ = 0;
    bool no_backdrop_ = false;
    int under_width_ = 0, under_height_ = 0;
    unsigned under_ = 0, white_ = 0;
};

}  // namespace lwv
