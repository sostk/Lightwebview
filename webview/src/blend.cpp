// SPDX-License-Identifier: GPL-3.0-or-later
#include "blend.hpp"

#include <GLES2/gl2.h>

#include <functional>
#include <string>

#include "wnk/log.hpp"

namespace lwv {

namespace {

using render::Blend;

constexpr const char *kVertex = R"(
attribute vec2 at;
attribute vec2 uv;
varying vec2 v_uv;
varying vec2 v_under;
void main() {
    v_uv = uv;
    v_under = at * 0.5 + 0.5;
    gl_Position = vec4(at, 0.0, 1.0);
}
)";

// The colour is premultiplied when it goes out.
constexpr const char *kPlain = R"(
precision mediump float;
varying vec2 v_uv;
uniform sampler2D image;
uniform vec4 color;
void main() {
    vec4 s = texture2D(image, v_uv) * color;
    gl_FragColor = vec4(s.rgb * s.a, s.a);
}
)";

// As Canvas::blend has them (Compositing and Blending 1): s over b, both without their alpha; b is opaque.
constexpr const char *kMixed = R"(
varying vec2 v_uv;
varying vec2 v_under;
uniform sampler2D image;
uniform sampler2D under;
uniform vec4 color;
float lum(vec3 c) { return dot(c, vec3(0.3, 0.59, 0.11)); }
float sat(vec3 c) { return max(c.r, max(c.g, c.b)) - min(c.r, min(c.g, c.b)); }
vec3 with_lum(vec3 c, float l) {
    c += l - lum(c);
    float n = min(c.r, min(c.g, c.b)), x = max(c.r, max(c.g, c.b));
    if (n < 0.0) c = l + (c - l) * l / max(l - n, 0.0001);
    if (x > 1.0) c = l + (c - l) * (1.0 - l) / max(x - l, 0.0001);
    return c;
}
vec3 with_sat(vec3 c, float s) {
    float n = min(c.r, min(c.g, c.b)), range = sat(c);
    return range > 0.0 ? (c - n) * s / range : vec3(0.0);
}
vec3 hard(vec3 b, vec3 s) { return mix(2.0 * b * s, b + (2.0 * s - 1.0) - b * (2.0 * s - 1.0), step(0.5, s)); }
vec3 mixed(vec3 b, vec3 s) { return clamp(MIXED, 0.0, 1.0); }
void main() {
    vec4 s = texture2D(image, v_uv) * color;
    vec3 b = texture2D(under, v_under).rgb;
    gl_FragColor = vec4(mix(b, mixed(b, s.rgb), s.a), s.a);
}
)";

const char *formula(Blend mode) {
    switch (mode) {
        case Blend::Overlay: return "hard(s, b)";
        case Blend::Darken: return "min(b, s)";
        case Blend::Lighten: return "max(b, s)";
        case Blend::ColorDodge: return "mix(min(vec3(1.0), b / max(1.0 - s, 0.0001)), vec3(0.0), step(b, vec3(0.0)))";
        case Blend::ColorBurn: return "mix(1.0 - min(vec3(1.0), (1.0 - b) / max(s, 0.0001)), vec3(1.0), step(1.0, b))";
        case Blend::HardLight: return "hard(b, s)";
        case Blend::SoftLight:
            return "mix(b - (1.0 - 2.0 * s) * b * (1.0 - b), b + (2.0 * s - 1.0) * (mix(((16.0 * b - 12.0) * b + 4.0) * b, sqrt(b), step(0.25, b)) - b), step(0.5, s))";
        case Blend::Difference: return "abs(b - s)";
        case Blend::Hue: return "with_lum(with_sat(s, sat(b)), lum(b))";
        case Blend::Saturation: return "with_lum(with_sat(b, sat(s)), lum(b))";
        case Blend::Color: return "with_lum(s, lum(b))";
        case Blend::Luminosity: return "with_lum(b, lum(s))";
        default: return "s";
    }
}

// Those GL mixes itself, without reading what is under them.
bool factors(Blend mode, GLenum *s, GLenum *d) {
    switch (mode) {
        case Blend::Normal: *s = GL_ONE, *d = GL_ONE_MINUS_SRC_ALPHA; return true;
        case Blend::Multiply: *s = GL_DST_COLOR, *d = GL_ONE_MINUS_SRC_ALPHA; return true;
        case Blend::Screen: *s = GL_ONE, *d = GL_ONE_MINUS_SRC_COLOR; return true;
        case Blend::Exclusion: *s = GL_ONE_MINUS_DST_COLOR, *d = GL_ONE_MINUS_SRC_COLOR; return true;
        case Blend::PlusLighter: *s = GL_ONE, *d = GL_ONE; return true;
        default: return false;
    }
}

GLuint compile(GLenum type, const std::string &text) {
    const GLuint id = glCreateShader(type);
    const char *source = text.c_str();
    glShaderSource(id, 1, &source, nullptr);
    glCompileShader(id);
    GLint ok = 0;
    glGetShaderiv(id, GL_COMPILE_STATUS, &ok);
    if (ok) return id;
    char log[512] = "";
    glGetShaderInfoLog(id, sizeof log, nullptr, log);
    WNK_LOGW("blend", "shader: %s", log);
    glDeleteShader(id);
    return 0;
}

void wrap() {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}
void filter(GLint how) {
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, how);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, how);
}

}  // namespace

const Blender::Program &Blender::program(Blend mode) {
    GLenum s, d;
    Program &p = programs_[factors(mode, &s, &d) ? 0 : static_cast<size_t>(mode)];
    if (p.id != 0 || p.failed) return p;
    std::string text = kPlain;
    if (&p != &programs_[0]) {
        text = std::string("#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n") + kMixed;
        text.replace(text.find("MIXED"), 5, formula(mode));
    }
    const GLuint vertex = compile(GL_VERTEX_SHADER, kVertex), fragment = compile(GL_FRAGMENT_SHADER, text);
    GLint ok = 0;
    if (vertex != 0 && fragment != 0) {
        p.id = glCreateProgram();
        glAttachShader(p.id, vertex);
        glAttachShader(p.id, fragment);
        glBindAttribLocation(p.id, 0, "at");
        glBindAttribLocation(p.id, 1, "uv");
        glLinkProgram(p.id);
        glGetProgramiv(p.id, GL_LINK_STATUS, &ok);
    }
    if (vertex != 0) glDeleteShader(vertex);
    if (fragment != 0) glDeleteShader(fragment);
    if (!ok) {
        if (p.id != 0) glDeleteProgram(p.id);
        p.id = 0;
        p.failed = true;
        return p;
    }
    glUseProgram(p.id);
    glUniform1i(glGetUniformLocation(p.id, "image"), 0);
    glUniform1i(glGetUniformLocation(p.id, "under"), 1);
    p.color = glGetUniformLocation(p.id, "color");
    return p;
}

unsigned Blender::texture(const std::shared_ptr<const render::Image> &image) {
    static const uint8_t kWhite[4] = {255, 255, 255, 255};
    unsigned &id = image ? textures_[image.get()].id : white_;
    if (image) {
        Texture &t = textures_[image.get()];
        if (t.id != 0 && t.image.expired()) glDeleteTextures(1, &t.id), t.id = 0;  // another's address
        t.image = image;
    }
    if (id != 0) return id;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, image ? image->width : 1, image ? image->height : 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, image ? image->rgba.data() : kWhite);
    filter(GL_LINEAR);
    wrap();
    return id;
}

void Blender::draw(wnk::render::Renderer &r, const render::Op &op, const std::shared_ptr<const render::Image> &image, const wnk::Rect &box) {
    if (box.w <= 0 || box.h <= 0) return;
    uint64_t version = 1469598103934665603ull;  // of what is drawn: FNV-1a
    const auto add = [&version](uint64_t v) { version = (version ^ v) * 1099511628211ull; };
    add(reinterpret_cast<uintptr_t>(image.get()));
    add(static_cast<uint64_t>(op.blend));
    for (uint8_t v : {op.color.r, op.color.g, op.color.b, op.color.a}) add(v);
    for (float v : {box.x, box.y, box.w, box.h, op.uv.x, op.uv.y, op.uv.w, op.uv.h}) add(std::hash<float>{}(v));
    const wnk::Point from = r.mapping().to_pixels({box.x, box.y}), to = r.mapping().to_pixels({box.x + box.w, box.y + box.h});
    r.draw_custom(box, version, [&](const wnk::render::CustomTarget &t) {
        const Program &p = program(op.blend);
        if (p.id == 0) return;
        GLenum s = GL_ONE, d = GL_ZERO;
        const bool reads = !factors(op.blend, &s, &d);
        if (reads) {
            glActiveTexture(GL_TEXTURE1);
            if (under_ == 0) glGenTextures(1, &under_);
            glBindTexture(GL_TEXTURE_2D, under_);
            filter(GL_NEAREST);
            wrap();
            glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, t.x, t.y, t.width, t.height, 0);
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture(image));
        glUseProgram(p.id);
        glUniform4f(p.color, op.color.r / 255.0f, op.color.g / 255.0f, op.color.b / 255.0f, op.color.a / 255.0f);
        glEnable(GL_BLEND);
        glBlendFuncSeparate(s, d, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        // All of the viewport, which is the box or what is seen of it.
        const float top = static_cast<float>(t.drawable_height - t.y - t.height);
        const auto u = [&](float x) { return op.uv.x + op.uv.w * (x - from.x) / (to.x - from.x); };
        const auto v = [&](float y) { return op.uv.y + op.uv.h * (y - from.y) / (to.y - from.y); };
        const float u0 = u(static_cast<float>(t.x)), u1 = u(static_cast<float>(t.x + t.width)), v0 = v(top), v1 = v(top + static_cast<float>(t.height));
        const GLfloat corners[] = {-1, -1, u0, v1, 1, -1, u1, v1, -1, 1, u0, v0, 1, 1, u1, v0};
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        for (GLuint i = 2; i < 6; ++i) glDisableVertexAttribArray(i);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), corners);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), corners + 2);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    });
}

void Blender::sweep() {
    std::erase_if(textures_, [](const auto &entry) {
        if (!entry.second.image.expired()) return false;
        if (entry.second.id != 0) glDeleteTextures(1, &entry.second.id);
        return true;
    });
}

void Blender::clear() {
    for (auto &[of, t] : textures_)
        if (t.id != 0) glDeleteTextures(1, &t.id);
    textures_.clear();
    for (unsigned *id : {&under_, &white_}) {
        if (*id != 0) glDeleteTextures(1, id);
        *id = 0;
    }
    for (Program &p : programs_) {
        if (p.id != 0) glDeleteProgram(p.id);
        p = {};
    }
}

}  // namespace lwv
