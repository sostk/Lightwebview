// SPDX-License-Identifier: MIT
#include "canvas_js.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace lwv {

using namespace canvas;

namespace {

struct Context {
    std::shared_ptr<Canvas> canvas;
    std::shared_ptr<CanvasHost> host;
};
// A gradient's or a pattern's object. fillStyle gives the very object back that it was set to: the paint
// knows it (not counted) while it is there.
struct PaintBox {
    std::shared_ptr<Paint> paint;
    std::shared_ptr<CanvasHost> host;
};

JSClassID context_class, gradient_class, pattern_class, path_class;

PaintBox *paint_of(JSValueConst v) {
    void *p = JS_GetOpaque(v, gradient_class);
    return static_cast<PaintBox *>(p != nullptr ? p : JS_GetOpaque(v, pattern_class));
}
void finish_paint(JSRuntime *, JSValueConst v) {
    PaintBox *b = paint_of(v);
    if (b != nullptr && b->paint->object == JS_VALUE_GET_PTR(v)) b->paint->object = nullptr;
    delete b;
}

template <class T>
void finish(JSRuntime *, JSValueConst v) {
    JSClassID id = 0;
    delete static_cast<T *>(JS_GetAnyOpaque(v, &id));
}

Context *context_of(JSValueConst v) { return static_cast<Context *>(JS_GetOpaque(v, context_class)); }
Path *path_of(JSValueConst v) { return static_cast<Path *>(JS_GetOpaque(v, path_class)); }

struct Args {
    JSContext *ctx;
    int n;
    JSValueConst *v;
    double num(int i, double other = 0) const {
        double d = other;
        if (i < n && !JS_IsUndefined(v[i]) && JS_ToFloat64(ctx, &d, v[i]) != 0) JS_FreeValue(ctx, JS_GetException(ctx)), d = std::nan("");
        return d;
    }
    std::string str(int i) const {
        if (i >= n) return {};
        const char *c = JS_ToCString(ctx, v[i]);
        std::string s = c != nullptr ? c : "";
        if (c != nullptr) JS_FreeCString(ctx, c);
        else JS_FreeValue(ctx, JS_GetException(ctx));
        return s;
    }
    int whole(int i, int least, int most) const {
        const double d = num(i);
        return std::isfinite(d) ? static_cast<int>(std::clamp<double>(d, least, most)) : std::max(0, least);
    }
    // Drawing with anything not finite does nothing.
    bool finite(int count) const {
        for (int i = 0; i < count; ++i)
            if (i >= n || !std::isfinite(num(i, std::nan("")))) return false;
        return true;
    }
};

std::string color_text(const Rgba &c) {
    char b[64];
    if (c.a == 255) std::snprintf(b, sizeof b, "#%02x%02x%02x", c.r, c.g, c.b);
    else {
        // The fewest digits that give the same alpha back
        double a = std::round(c.a / 255.0 * 100) / 100;
        if (std::lround(a * 255) != c.a) a = std::round(c.a / 255.0 * 1000) / 1000;
        std::snprintf(b, sizeof b, "rgba(%d, %d, %d, %g)", c.r, c.g, c.b, a);
    }
    return b;
}
bool read_color(const CanvasHost &host, const std::string &css, Rgba *out) { return parse_color(css, out) || (host.color && host.color(css, out)); }
JSValue text(JSContext *ctx, const std::string &s) { return JS_NewStringLen(ctx, s.data(), s.size()); }

JSValue throw_dom(JSContext *ctx, const char *name, const char *message) {
    JSValue e = JS_NewError(ctx);
    JS_DefinePropertyValueStr(ctx, e, "name", JS_NewString(ctx, name), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, e, "message", JS_NewString(ctx, message), JS_PROP_C_W_E);
    return JS_Throw(ctx, e);
}

JSValue new_paint(JSContext *ctx, const std::shared_ptr<CanvasHost> &host, std::shared_ptr<Paint> p) {
    if (p->object != nullptr) return JS_DupValue(ctx, JS_MKPTR(JS_TAG_OBJECT, p->object));
    JSValue o = JS_NewObjectClass(ctx, static_cast<int>(p->kind == Paint::Kind::Pattern ? pattern_class : gradient_class));
    if (JS_IsException(o)) return o;
    p->object = JS_VALUE_GET_PTR(o);
    JS_SetOpaque(o, new PaintBox{std::move(p), host});
    return o;
}

// --- paths: the context's own and Path2D's ---------------------------------------------------------

enum PathOp { P_MOVE, P_LINE, P_QUAD, P_CUBIC, P_ARC, P_ARC_TO, P_ELLIPSE, P_RECT, P_ROUND_RECT, P_CLOSE, P_ADD, P_SVG };

JSValue path_op(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv, int op) {
    Context *c = context_of(self);
    Path *own = c == nullptr ? path_of(self) : nullptr;
    if (c == nullptr && own == nullptr) return JS_ThrowTypeError(ctx, "Illegal invocation");
    Path &p = c != nullptr ? c->canvas->path() : *own;
    const Matrix m = c != nullptr ? c->canvas->state().matrix : Matrix{};
    const Args a{ctx, argc, argv};
    static constexpr int kNeeds[] = {2, 2, 4, 6, 5, 5, 7, 4, 4, 0, 0, 0};
    if (!a.finite(kNeeds[op])) return JS_UNDEFINED;
    auto at = [&](int i) { return m.map(a.num(i), a.num(i + 1)); };
    switch (op) {
        case P_MOVE: p.move(at(0)); break;
        case P_LINE: p.line(at(0)); break;
        case P_QUAD: p.quad(at(0), at(2)); break;
        case P_CUBIC: p.cubic(at(0), at(2), at(4)); break;
        case P_ARC:
            if (a.num(2) < 0) return throw_dom(ctx, "IndexSizeError", "Failed to execute 'arc': The radius provided is negative.");
            p.ellipse(m, a.num(0), a.num(1), a.num(2), a.num(2), 0, a.num(3), a.num(4), argc > 5 && JS_ToBool(ctx, argv[5]) > 0);
            break;
        case P_ELLIPSE:
            if (a.num(2) < 0 || a.num(3) < 0) return throw_dom(ctx, "IndexSizeError", "Failed to execute 'ellipse': The radius provided is negative.");
            p.ellipse(m, a.num(0), a.num(1), a.num(2), a.num(3), a.num(4), a.num(5), a.num(6), argc > 7 && JS_ToBool(ctx, argv[7]) > 0);
            break;
        case P_ARC_TO: {
            Matrix back;
            if (a.num(4) < 0) return throw_dom(ctx, "IndexSizeError", "Failed to execute 'arcTo': The radius provided is negative.");
            if (m.invert(&back)) p.arc_to(m, back, a.num(0), a.num(1), a.num(2), a.num(3), a.num(4));
            break;
        }
        case P_RECT: p.rect(m, a.num(0), a.num(1), a.num(2), a.num(3)); break;
        case P_ROUND_RECT: {  // radii: a list of one to four numbers (the prelude makes it so)
            std::vector<double> r;
            for (int i = 4; i < argc && r.size() < 8; ++i) r.push_back(a.num(i));
            if (std::any_of(r.begin(), r.end(), [](double v) { return !std::isfinite(v); })) break;
            if (std::any_of(r.begin(), r.end(), [](double v) { return v < 0; })) return JS_ThrowRangeError(ctx, "Failed to execute 'roundRect': Radii must be non-negative.");
            r.resize(8);
            p.round_rect(m, a.num(0), a.num(1), a.num(2), a.num(3), {Point{r[0], r[1]}, Point{r[2], r[3]}, Point{r[4], r[5]}, Point{r[6], r[7]}});
            break;
        }
        case P_CLOSE: p.close(); break;
        case P_ADD: {  // (path, a, b, c, d, e, f)
            const Path *other = argc > 0 ? path_of(argv[0]) : nullptr;
            if (other == nullptr) return JS_ThrowTypeError(ctx, "Failed to execute 'addPath': parameter 1 is not of type 'Path2D'.");
            const Path copy = *other;
            p.add(copy, argc > 6 ? Matrix{a.num(1), a.num(2), a.num(3), a.num(4), a.num(5), a.num(6)} : Matrix{});
            break;
        }
        case P_SVG: p.svg(a.str(0)); break;
        default: break;
    }
    return JS_UNDEFINED;
}

// --- the context -----------------------------------------------------------------------------------

enum Op {
    C_SAVE, C_RESTORE, C_RESET, C_SCALE, C_ROTATE, C_TRANSLATE, C_TRANSFORM, C_SET_TRANSFORM, C_GET_TRANSFORM, C_BEGIN, C_FILL, C_STROKE, C_CLIP,
    C_IN_PATH, C_IN_STROKE, C_CLEAR_RECT, C_FILL_RECT, C_STROKE_RECT, C_FILL_TEXT, C_STROKE_TEXT, C_MEASURE, C_SET_DASH, C_GET_DASH, C_DRAW,
    C_GET, C_PUT, C_LINEAR, C_RADIAL, C_CONIC, C_PATTERN, C_SIZE, C_PNG,
};

std::string rule_of(JSContext *ctx, int argc, JSValueConst *argv, int i) { return Args{ctx, argc, argv}.str(i); }

JSValue context_op(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv, int op) {
    Context *c = context_of(self);
    if (c == nullptr) return JS_ThrowTypeError(ctx, "Illegal invocation");
    Canvas &v = *c->canvas;
    Canvas::State &st = v.state();
    const Args a{ctx, argc, argv};
    switch (op) {
        case C_SAVE: v.save(); break;
        case C_RESTORE: v.restore(); break;
        case C_RESET: v.reset(); break;
        case C_SCALE:
            if (a.finite(2)) st.matrix = st.matrix.times({a.num(0), 0, 0, a.num(1), 0, 0});
            break;
        case C_ROTATE:
            if (a.finite(1)) st.matrix = st.matrix.times({std::cos(a.num(0)), std::sin(a.num(0)), -std::sin(a.num(0)), std::cos(a.num(0)), 0, 0});
            break;
        case C_TRANSLATE:
            if (a.finite(2)) st.matrix = st.matrix.times({1, 0, 0, 1, a.num(0), a.num(1)});
            break;
        case C_TRANSFORM:
            if (a.finite(6)) st.matrix = st.matrix.times({a.num(0), a.num(1), a.num(2), a.num(3), a.num(4), a.num(5)});
            break;
        case C_SET_TRANSFORM:
            if (argc == 0) st.matrix = {};
            else if (a.finite(6)) st.matrix = {a.num(0), a.num(1), a.num(2), a.num(3), a.num(4), a.num(5)};
            break;
        case C_GET_TRANSFORM: {
            JSValue out = JS_NewArray(ctx);
            const double m[] = {st.matrix.a, st.matrix.b, st.matrix.c, st.matrix.d, st.matrix.e, st.matrix.f};
            for (uint32_t i = 0; i < 6; ++i) JS_SetPropertyUint32(ctx, out, i, JS_NewFloat64(ctx, m[i]));
            return out;
        }
        case C_BEGIN: v.path().clear(); break;
        case C_FILL:
        case C_CLIP: {
            const Path *p = argc > 0 ? path_of(argv[0]) : nullptr;
            const bool even_odd = rule_of(ctx, argc, argv, p != nullptr ? 1 : 0) == "evenodd";
            const Path &path = p != nullptr ? *p : v.path();
            const Matrix m = p != nullptr ? st.matrix : Matrix{};  // the context's own is in pixels already
            if (op == C_FILL) v.fill(path, m, even_odd);
            else v.clip(path, m, even_odd);
            break;
        }
        case C_STROKE: {
            const Path *p = argc > 0 ? path_of(argv[0]) : nullptr;
            if (p != nullptr) v.stroke(*p, st.matrix);
            else v.stroke(v.path(), {});
            break;
        }
        case C_IN_PATH:
        case C_IN_STROKE: {
            const Path *p = argc > 0 ? path_of(argv[0]) : nullptr;
            const int i = p != nullptr ? 1 : 0;
            const bool even_odd = op == C_IN_PATH && rule_of(ctx, argc, argv, i + 2) == "evenodd";
            return JS_NewBool(ctx, v.contains(p != nullptr ? *p : v.path(), p != nullptr ? st.matrix : Matrix{}, a.num(i, std::nan("")), a.num(i + 1, std::nan("")), even_odd, op == C_IN_STROKE));
        }
        case C_CLEAR_RECT:
            if (a.finite(4)) v.clear_rect(a.num(0), a.num(1), a.num(2), a.num(3));
            break;
        case C_FILL_RECT:
            if (a.finite(4)) v.fill_rect(a.num(0), a.num(1), a.num(2), a.num(3));
            break;
        case C_STROKE_RECT:
            if (a.finite(4)) v.stroke_rect(a.num(0), a.num(1), a.num(2), a.num(3));
            break;
        case C_FILL_TEXT:
        case C_STROKE_TEXT: {
            std::string t = a.str(0);
            for (char &ch : t)
                if (ch != 0 && std::strchr("\t\n\r\f", ch) != nullptr) ch = ' ';
            v.draw_text(c->host->text, t, a.num(1), a.num(2), argc > 3 && !JS_IsUndefined(argv[3]) ? a.num(3) : std::numeric_limits<double>::infinity(), op == C_STROKE_TEXT);
            break;
        }
        case C_MEASURE: {  // [width, left, right, up, down, the font's up and down], or null without fonts
            if (!c->host->text) return JS_NULL;
            const TextExtent s = v.measure(c->host->text, a.str(0));
            JSValue out = JS_NewArray(ctx);
            const double m[] = {s.width, s.left, s.right, s.up, s.down, s.font_up, s.font_down};
            for (uint32_t i = 0; i < std::size(m); ++i) JS_SetPropertyUint32(ctx, out, i, JS_NewFloat64(ctx, m[i]));
            return out;
        }
        case C_SET_DASH: {
            std::vector<double> dash;
            for (int i = 0; i < argc && i < 1000; ++i) {
                const double d = a.num(i);
                if (!std::isfinite(d) || d < 0) return JS_UNDEFINED;
                dash.push_back(d);
            }
            if (dash.size() % 2 != 0) dash.insert(dash.end(), dash.begin(), dash.end());
            st.dash = std::move(dash);
            break;
        }
        case C_GET_DASH: {
            JSValue out = JS_NewArray(ctx);
            for (uint32_t i = 0; i < st.dash.size(); ++i) JS_SetPropertyUint32(ctx, out, i, JS_NewFloat64(ctx, st.dash[i]));
            return out;
        }
        case C_DRAW: {  // (url or context, density, sx, sy, sw, sh, dx, dy, dw, dh): false when the image is not there
            std::shared_ptr<const Bitmap> b;
            if (argc > 0 && JS_IsString(argv[0])) b = c->host->image ? c->host->image(a.str(0)) : nullptr;
            else if (const auto from = argc > 0 ? canvas_of(argv[0]) : nullptr) b = from->snapshot();
            if (!b) return JS_FALSE;
            for (int i = 2; i < 10; ++i)
                if (!std::isfinite(a.num(i, std::nan("")))) return JS_TRUE;
            const double k = JS_IsString(argv[0]) ? static_cast<double>(b->width) / std::max(1.0, a.num(1, b->width)) : 1;  // its pixels to one of the page's
            v.draw_image(b, a.num(2) * k, a.num(3) * k, a.num(4) * k, a.num(5) * k, a.num(6), a.num(7), a.num(8), a.num(9));
            return JS_TRUE;
        }
        case C_GET: {  // (x, y, width, height): an ArrayBuffer
            const double w = a.num(2), h = a.num(3);
            if (!(w >= 1 && h >= 1 && w * h <= 1 << 25)) return JS_ThrowRangeError(ctx, "Out of memory at ImageData creation");
            const auto px = v.get(a.whole(0, -(1 << 26), 1 << 26), a.whole(1, -(1 << 26), 1 << 26), static_cast<int>(w), static_cast<int>(h));
            return JS_NewArrayBufferCopy(ctx, px.data(), px.size());
        }
        case C_PUT: {  // (typed array, width, height, x, y, dirty x, y, width, height)
            size_t offset = 0, size = 0, each = 0, whole = 0;
            JSValue buffer = argc > 0 ? JS_GetTypedArrayBuffer(ctx, argv[0], &offset, &size, &each) : JS_EXCEPTION;
            if (JS_IsException(buffer)) return JS_EXCEPTION;
            const uint8_t *data = JS_GetArrayBuffer(ctx, &whole, buffer);
            JS_FreeValue(ctx, buffer);
            const int w = a.whole(1, 0, 1 << 26), h = a.whole(2, 0, 1 << 26);
            if (data == nullptr || w <= 0 || h <= 0 || size < static_cast<size_t>(w) * h * 4 || offset + size > whole) return JS_UNDEFINED;
            auto whole_number = [&](int i) { return a.whole(i, -1000000, 1000000); };
            v.put(data + offset, w, h, whole_number(3), whole_number(4), whole_number(5), whole_number(6), whole_number(7), whole_number(8));
            break;
        }
        case C_LINEAR:
        case C_RADIAL:
        case C_CONIC: {
            const int n = op == C_LINEAR ? 4 : op == C_RADIAL ? 6 : 3;
            if (!a.finite(n)) return JS_ThrowTypeError(ctx, "Failed to create a gradient: The provided double value is non-finite.");
            auto p = std::make_shared<Paint>();
            if (op == C_LINEAR) {
                p->kind = Paint::Kind::Linear;
                p->x0 = a.num(0), p->y0 = a.num(1), p->x1 = a.num(2), p->y1 = a.num(3);
            } else if (op == C_RADIAL) {
                p->kind = Paint::Kind::Radial;
                p->x0 = a.num(0), p->y0 = a.num(1), p->r0 = a.num(2), p->x1 = a.num(3), p->y1 = a.num(4), p->r1 = a.num(5);
                if (p->r0 < 0 || p->r1 < 0) return throw_dom(ctx, "IndexSizeError", "Failed to execute 'createRadialGradient': The radius provided is less than 0.");
            } else {
                p->kind = Paint::Kind::Conic;
                p->r0 = a.num(0), p->x0 = a.num(1), p->y0 = a.num(2);
            }
            return new_paint(ctx, c->host, std::move(p));
        }
        case C_PATTERN: {  // (url or context, repetition)
            auto p = std::make_shared<Paint>();
            p->kind = Paint::Kind::Pattern;
            if (argc > 0 && JS_IsString(argv[0])) p->image = c->host->image ? c->host->image(a.str(0)) : nullptr;
            else if (const auto from = argc > 0 ? canvas_of(argv[0]) : nullptr) p->image = from->snapshot();
            if (!p->image) return JS_NULL;
            const std::string r = a.str(1);
            p->repeat_x = r != "no-repeat" && r != "repeat-y";
            p->repeat_y = r != "no-repeat" && r != "repeat-x";
            return new_paint(ctx, c->host, std::move(p));
        }
        case C_SIZE:
            v.resize(a.whole(0, 0, 1 << 26), a.whole(1, 0, 1 << 26));
            break;
        case C_PNG: {
            const auto png = encode_png(v.get(0, 0, v.width(), v.height()), v.width(), v.height());
            return JS_NewArrayBufferCopy(ctx, png.data(), png.size());
        }
        default: break;
    }
    return JS_UNDEFINED;
}

enum Prop {
    A_ALPHA, A_LINE_WIDTH, A_MITER, A_DASH_OFFSET, A_SHADOW_BLUR, A_SHADOW_X, A_SHADOW_Y, A_OP, A_CAP, A_JOIN, A_ALIGN, A_BASELINE, A_DIRECTION, A_QUALITY,
    A_SMOOTHING, A_FONT, A_FILL, A_STROKE, A_SHADOW, A_SPACING, A_FILTER,
};

JSValue get_prop(JSContext *ctx, JSValueConst self, int prop) {
    Context *c = context_of(self);
    if (c == nullptr) return JS_UNDEFINED;
    const Canvas::State &st = c->canvas->state();
    auto paint = [&](const std::shared_ptr<const Paint> &p) {
        return p->kind == Paint::Kind::Color ? text(ctx, color_text(p->color)) : new_paint(ctx, c->host, std::const_pointer_cast<Paint>(p));
    };
    switch (prop) {
        case A_ALPHA: return JS_NewFloat64(ctx, st.alpha);
        case A_LINE_WIDTH: return JS_NewFloat64(ctx, st.line_width);
        case A_MITER: return JS_NewFloat64(ctx, st.miter);
        case A_DASH_OFFSET: return JS_NewFloat64(ctx, st.dash_offset);
        case A_SHADOW_BLUR: return JS_NewFloat64(ctx, st.shadow_blur);
        case A_SHADOW_X: return JS_NewFloat64(ctx, st.shadow_x);
        case A_SHADOW_Y: return JS_NewFloat64(ctx, st.shadow_y);
        case A_OP: return text(ctx, st.op);
        case A_CAP: return text(ctx, st.cap);
        case A_JOIN: return text(ctx, st.join);
        case A_ALIGN: return text(ctx, st.align);
        case A_BASELINE: return text(ctx, st.baseline);
        case A_DIRECTION: return text(ctx, st.direction == "inherit" ? "ltr" : st.direction);
        case A_QUALITY: return text(ctx, st.smoothing_quality);
        case A_SMOOTHING: return JS_NewBool(ctx, st.smoothing);
        case A_FONT: return text(ctx, st.font_text);
        case A_FILL: return paint(st.fill);
        case A_STROKE: return paint(st.stroke);
        case A_SHADOW: return text(ctx, color_text(st.shadow));
        case A_SPACING: {
            char b[40];
            std::snprintf(b, sizeof b, "%gpx", st.letter_spacing);
            return text(ctx, b);
        }
        default: return text(ctx, "none");
    }
}

JSValue set_prop(JSContext *ctx, JSValueConst self, JSValueConst value, int prop) {
    Context *c = context_of(self);
    if (c == nullptr) return JS_UNDEFINED;
    Canvas::State &st = c->canvas->state();
    const Args a{ctx, 1, &value};
    auto number = [&](double *to, bool positive, bool zero) {
        const double d = a.num(0, std::nan(""));
        if (std::isfinite(d) && (!positive || d > 0 || (zero && d == 0))) *to = d;
    };
    auto one_of = [&](std::string *to, std::initializer_list<const char *> all) {
        const std::string s = a.str(0);
        for (const char *x : all)
            if (s == x) *to = s;
    };
    auto paint = [&](std::shared_ptr<const Paint> *to) {
        if (auto *p = paint_of(value)) {
            *to = p->paint;
            return;
        }
        Rgba color;
        if (!read_color(*c->host, a.str(0), &color)) return;
        auto p = std::make_shared<Paint>();
        p->color = color;
        *to = std::move(p);
    };
    switch (prop) {
        case A_ALPHA: {
            const double d = a.num(0, std::nan(""));
            if (d >= 0 && d <= 1) st.alpha = d;
            break;
        }
        case A_LINE_WIDTH: number(&st.line_width, true, false); break;
        case A_MITER: number(&st.miter, true, false); break;
        case A_DASH_OFFSET: number(&st.dash_offset, false, true); break;
        case A_SHADOW_BLUR: number(&st.shadow_blur, true, true); break;
        case A_SHADOW_X: number(&st.shadow_x, false, true); break;
        case A_SHADOW_Y: number(&st.shadow_y, false, true); break;
        case A_OP:
            one_of(&st.op, {"source-over", "source-in", "source-out", "source-atop", "destination-over", "destination-in", "destination-out", "destination-atop", "lighter", "copy", "xor",
                            "multiply", "screen", "overlay", "darken", "lighten", "color-dodge", "color-burn", "hard-light", "soft-light", "difference", "exclusion", "hue", "saturation",
                            "color", "luminosity"});
            break;
        case A_CAP: one_of(&st.cap, {"butt", "round", "square"}); break;
        case A_JOIN: one_of(&st.join, {"round", "bevel", "miter"}); break;
        case A_ALIGN: one_of(&st.align, {"start", "end", "left", "right", "center"}); break;
        case A_BASELINE: one_of(&st.baseline, {"top", "hanging", "middle", "alphabetic", "ideographic", "bottom"}); break;
        case A_DIRECTION: one_of(&st.direction, {"ltr", "rtl", "inherit"}); break;
        case A_QUALITY: one_of(&st.smoothing_quality, {"low", "medium", "high"}); break;
        case A_SMOOTHING: st.smoothing = JS_ToBool(ctx, value) > 0; break;
        case A_FONT: {
            const std::string s = a.str(0);
            if (s != st.font_text && st.font.parse(s)) {
                char size[40];
                std::snprintf(size, sizeof size, "%gpx ", st.font.size);
                st.font_text = std::string(st.font.italic ? "italic " : "") + (st.font.weight == 700 ? "bold " : st.font.weight != 400 ? std::to_string(st.font.weight) + " " : "") + size + st.font.families;
            }
            break;
        }
        case A_FILL: paint(&st.fill); break;
        case A_STROKE: paint(&st.stroke); break;
        case A_SHADOW: {
            Rgba color;
            if (read_color(*c->host, a.str(0), &color)) st.shadow = color;
            break;
        }
        case A_SPACING: {
            const double d = std::strtod(a.str(0).c_str(), nullptr);
            if (std::isfinite(d)) st.letter_spacing = d;
            break;
        }
        default: break;
    }
    return JS_UNDEFINED;
}

JSValue add_stop(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv) {
    auto *p = paint_of(self);
    if (p == nullptr) return JS_ThrowTypeError(ctx, "Illegal invocation");
    const Args a{ctx, argc, argv};
    const double at = a.num(0, std::nan(""));
    if (!(at >= 0 && at <= 1)) return throw_dom(ctx, "IndexSizeError", "Failed to execute 'addColorStop' on 'CanvasGradient': The provided value is outside the range (0.0, 1.0).");
    Rgba color;
    const std::string css = a.str(1);
    if (!read_color(*p->host, css, &color)) {
        return throw_dom(ctx, "SyntaxError", ("Failed to execute 'addColorStop' on 'CanvasGradient': The value provided ('" + css + "') could not be parsed as a color.").c_str());
    }
    auto &stops = p->paint->stops;
    stops.insert(std::upper_bound(stops.begin(), stops.end(), at, [](double v, const Paint::Stop &s) { return v < s.at; }), {at, color});
    return JS_UNDEFINED;
}
JSValue set_pattern_transform(JSContext *ctx, JSValueConst self, int argc, JSValueConst *argv) {
    auto *p = paint_of(self);
    const Args a{ctx, argc, argv};
    if (p != nullptr && a.finite(6)) p->paint->matrix = {a.num(0), a.num(1), a.num(2), a.num(3), a.num(4), a.num(5)};
    return JS_UNDEFINED;
}

struct HostBox {
    std::shared_ptr<CanvasHost> host;
};
JSClassID host_class;

JSValue new_context(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int, JSValueConst *data) {
    const Args a{ctx, argc, argv};
    JSValue o = JS_NewObjectClass(ctx, static_cast<int>(context_class));
    if (JS_IsException(o)) return o;
    auto *c = new Context;
    c->host = static_cast<HostBox *>(JS_GetOpaque(data[0], host_class))->host;
    c->canvas = std::make_shared<Canvas>(a.whole(0, 0, 1 << 26), a.whole(1, 0, 1 << 26), argc > 2 && JS_ToBool(ctx, argv[2]) > 0);
    JS_SetOpaque(o, c);
    return o;
}
JSValue new_path(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    JSValue o = JS_NewObjectClass(ctx, static_cast<int>(path_class));
    if (JS_IsException(o)) return o;
    auto *p = new Path;
    if (argc > 0) {
        if (const Path *other = path_of(argv[0])) *p = *other;
        else if (!JS_IsUndefined(argv[0])) p->svg(Args{ctx, argc, argv}.str(0));
    }
    JS_SetOpaque(o, p);
    return o;
}

#define CONTEXT_OP(name, n, op) JS_CFUNC_MAGIC_DEF(name, n, context_op, op)
#define PATH_OP(name, n, op) JS_CFUNC_MAGIC_DEF(name, n, path_op, op)
#define PROPERTY(name, prop) JS_CGETSET_MAGIC_DEF(name, get_prop, set_prop, prop)

const JSCFunctionListEntry kPathFunctions[] = {
    PATH_OP("moveTo", 2, P_MOVE), PATH_OP("lineTo", 2, P_LINE), PATH_OP("quadraticCurveTo", 4, P_QUAD), PATH_OP("bezierCurveTo", 6, P_CUBIC),
    PATH_OP("arc", 5, P_ARC), PATH_OP("arcTo", 5, P_ARC_TO), PATH_OP("ellipse", 7, P_ELLIPSE), PATH_OP("rect", 4, P_RECT),
    PATH_OP("_roundRect", 4, P_ROUND_RECT), PATH_OP("closePath", 0, P_CLOSE),
};
const JSCFunctionListEntry kPathOnly[] = {PATH_OP("_addPath", 1, P_ADD)};
const JSCFunctionListEntry kContext[] = {
    CONTEXT_OP("save", 0, C_SAVE), CONTEXT_OP("restore", 0, C_RESTORE), CONTEXT_OP("reset", 0, C_RESET), CONTEXT_OP("scale", 2, C_SCALE),
    CONTEXT_OP("rotate", 1, C_ROTATE), CONTEXT_OP("translate", 2, C_TRANSLATE), CONTEXT_OP("transform", 6, C_TRANSFORM), CONTEXT_OP("_setTransform", 0, C_SET_TRANSFORM),
    CONTEXT_OP("_getTransform", 0, C_GET_TRANSFORM), CONTEXT_OP("beginPath", 0, C_BEGIN), CONTEXT_OP("fill", 0, C_FILL), CONTEXT_OP("stroke", 0, C_STROKE),
    CONTEXT_OP("clip", 0, C_CLIP), CONTEXT_OP("isPointInPath", 2, C_IN_PATH), CONTEXT_OP("isPointInStroke", 2, C_IN_STROKE), CONTEXT_OP("clearRect", 4, C_CLEAR_RECT),
    CONTEXT_OP("fillRect", 4, C_FILL_RECT), CONTEXT_OP("strokeRect", 4, C_STROKE_RECT), CONTEXT_OP("fillText", 3, C_FILL_TEXT), CONTEXT_OP("strokeText", 3, C_STROKE_TEXT),
    CONTEXT_OP("_measure", 1, C_MEASURE), CONTEXT_OP("_setDash", 0, C_SET_DASH), CONTEXT_OP("getLineDash", 0, C_GET_DASH), CONTEXT_OP("_draw", 10, C_DRAW),
    CONTEXT_OP("_get", 4, C_GET), CONTEXT_OP("_put", 9, C_PUT), CONTEXT_OP("createLinearGradient", 4, C_LINEAR), CONTEXT_OP("createRadialGradient", 6, C_RADIAL),
    CONTEXT_OP("createConicGradient", 3, C_CONIC), CONTEXT_OP("_pattern", 2, C_PATTERN), CONTEXT_OP("_size", 2, C_SIZE), CONTEXT_OP("_png", 0, C_PNG),
    PROPERTY("globalAlpha", A_ALPHA), PROPERTY("lineWidth", A_LINE_WIDTH), PROPERTY("miterLimit", A_MITER), PROPERTY("lineDashOffset", A_DASH_OFFSET),
    PROPERTY("shadowBlur", A_SHADOW_BLUR), PROPERTY("shadowOffsetX", A_SHADOW_X), PROPERTY("shadowOffsetY", A_SHADOW_Y), PROPERTY("globalCompositeOperation", A_OP),
    PROPERTY("lineCap", A_CAP), PROPERTY("lineJoin", A_JOIN), PROPERTY("textAlign", A_ALIGN), PROPERTY("textBaseline", A_BASELINE), PROPERTY("direction", A_DIRECTION),
    PROPERTY("imageSmoothingQuality", A_QUALITY), PROPERTY("imageSmoothingEnabled", A_SMOOTHING), PROPERTY("font", A_FONT), PROPERTY("fillStyle", A_FILL),
    PROPERTY("strokeStyle", A_STROKE), PROPERTY("shadowColor", A_SHADOW), PROPERTY("letterSpacing", A_SPACING), PROPERTY("filter", A_FILTER),
};

void make_class(JSRuntime *rt, JSClassID *id, const char *name, JSClassFinalizer *done) {
    JS_NewClassID(rt, id);
    if (JS_IsRegisteredClass(rt, *id)) return;
    JSClassDef def{};
    def.class_name = name;
    def.finalizer = done;
    JS_NewClass(rt, *id, &def);
}

}  // namespace

std::shared_ptr<Canvas> canvas_of(JSValueConst v) {
    const Context *c = context_of(v);
    return c != nullptr ? c->canvas : nullptr;
}

void canvas_begin(JSContext *ctx, JSValueConst native, std::shared_ptr<CanvasHost> host) {
    JSRuntime *rt = JS_GetRuntime(ctx);
    make_class(rt, &context_class, "CanvasRenderingContext2D", finish<Context>);
    make_class(rt, &gradient_class, "CanvasGradient", finish_paint);
    make_class(rt, &pattern_class, "CanvasPattern", finish_paint);
    make_class(rt, &path_class, "Path2D", finish<Path>);
    make_class(rt, &host_class, "CanvasHost", finish<HostBox>);
    JSValue out = JS_NewObject(ctx), context = JS_NewObject(ctx), gradient = JS_NewObject(ctx), pattern = JS_NewObject(ctx), path = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, context, kPathFunctions, static_cast<int>(std::size(kPathFunctions)));
    JS_SetPropertyFunctionList(ctx, context, kContext, static_cast<int>(std::size(kContext)));
    JS_SetPropertyFunctionList(ctx, path, kPathFunctions, static_cast<int>(std::size(kPathFunctions)));
    JS_SetPropertyFunctionList(ctx, path, kPathOnly, static_cast<int>(std::size(kPathOnly)));
    JSValue box = JS_NewObjectClass(ctx, static_cast<int>(host_class));
    JS_SetOpaque(box, new HostBox{std::move(host)});
    JS_SetPropertyStr(ctx, gradient, "addColorStop", JS_NewCFunction(ctx, add_stop, "addColorStop", 2));
    JS_SetPropertyStr(ctx, pattern, "_setTransform", JS_NewCFunction(ctx, set_pattern_transform, "setTransform", 6));
    JS_SetPropertyStr(ctx, out, "context", JS_NewCFunctionData(ctx, new_context, 2, 0, 1, &box));
    JS_SetPropertyStr(ctx, out, "path", JS_NewCFunction(ctx, new_path, "path", 1));
    JS_SetPropertyStr(ctx, out, "contextProto", JS_DupValue(ctx, context));
    JS_SetPropertyStr(ctx, out, "gradientProto", JS_DupValue(ctx, gradient));
    JS_SetPropertyStr(ctx, out, "patternProto", JS_DupValue(ctx, pattern));
    JS_SetPropertyStr(ctx, out, "pathProto", JS_DupValue(ctx, path));
    JS_SetClassProto(ctx, context_class, context);
    JS_SetClassProto(ctx, gradient_class, gradient);
    JS_SetClassProto(ctx, pattern_class, pattern);
    JS_SetClassProto(ctx, path_class, path);
    JS_FreeValue(ctx, box);
    JS_SetPropertyStr(ctx, native, "canvas", out);
}

}  // namespace lwv
