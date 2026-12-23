// SPDX-License-Identifier: MIT
// The 2D context's native half: its methods and properties over canvas.hpp (the rest is in prelude.js).
#pragma once

#include <quickjs.h>

#include <functional>
#include <memory>
#include <string>

#include "canvas.hpp"

namespace lwv {

struct CanvasHost {
    canvas::TextSource text;                                                        // null: no fonts, nothing is written
    std::function<bool(const std::string &, canvas::Rgba *)> color;                 // CSS colours canvas::parse_color does not know
    std::function<std::shared_ptr<const canvas::Bitmap>(const std::string &)> image;  // an image that has loaded, by its URL
};

// Adds native.canvas for a document: context(width, height), path(), and the prototypes the page's classes take.
void canvas_begin(JSContext *ctx, JSValueConst native, std::shared_ptr<CanvasHost> host);
// What a context made there draws on; null for anything else.
std::shared_ptr<canvas::Canvas> canvas_of(JSValueConst context);

}  // namespace lwv
