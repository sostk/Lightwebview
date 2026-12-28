// SPDX-License-Identifier: GPL-3.0-or-later
#include "blend.hpp"

#include <GLES2/gl2.h>

#include <algorithm>
#include <array>
#include <cmath>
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

// The mean of four, half the size, with its colours changed.
constexpr const char *kShrink = R"(
varying vec2 v_under;
uniform sampler2D image;
uniform vec4 rows[3];
void main() {
    vec4 c = vec4(texture2D(image, v_under).rgb, 1.0);
    gl_FragColor = vec4(dot(rows[0], c), dot(rows[1], c), dot(rows[2], c), 1.0);
}
)";
// Along one way, 12 pixels to each side: two at a time, read between them.
constexpr const char *kBlur = R"(
varying vec2 v_under;
uniform sampler2D image;
uniform vec2 along;
uniform vec2 taps[7];
vec2 in_it(vec2 p) { return 1.0 - abs(1.0 - abs(p)); }  // past an edge it is seen in a mirror
void main() {
    vec4 sum = texture2D(image, v_under) * taps[0].y;
    for (int i = 1; i < 7; ++i) {
        vec2 d = along * taps[i].x;
        sum += (texture2D(image, in_it(v_under + d)) + texture2D(image, in_it(v_under - d))) * taps[i].y;
    }
    gl_FragColor = vec4(sum.rgb, 1.0);
}
)";
constexpr const char *kThrough = R"(
varying vec2 v_under;
uniform sampler2D image;
uniform vec4 rows[3];
uniform vec4 box;
uniform vec4 seen;
uniform float alpha;
void main() {
    vec4 c = vec4(texture2D(image, v_under).rgb, 1.0);
    vec2 q = abs(v_under * seen.xy - box.xy) - box.zw + seen.z;
    float out_by = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - seen.z;
    gl_FragColor = vec4(clamp(vec3(dot(rows[0], c), dot(rows[1], c), dot(rows[2], c)), 0.0, 1.0), alpha * clamp(0.5 - out_by, 0.0, 1.0));
}
)";
constexpr const char *kPrecise = "#ifdef GL_FRAGMENT_PRECISION_HIGH\nprecision highp float;\n#else\nprecision mediump float;\n#endif\n";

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

GLuint link(const std::string &text) {
    const GLuint vertex = compile(GL_VERTEX_SHADER, kVertex), fragment = compile(GL_FRAGMENT_SHADER, text);
    GLint ok = 0;
    GLuint id = 0;
    if (vertex != 0 && fragment != 0) {
        id = glCreateProgram();
        glAttachShader(id, vertex);
        glAttachShader(id, fragment);
        glBindAttribLocation(id, 0, "at");
        glBindAttribLocation(id, 1, "uv");
        glLinkProgram(id);
        glGetProgramiv(id, GL_LINK_STATUS, &ok);
    }
    if (vertex != 0) glDeleteShader(vertex);
    if (fragment != 0) glDeleteShader(fragment);
    if (ok) return id;
    if (id != 0) glDeleteProgram(id);
    return 0;
}

// All of the viewport.
void quad(const std::array<GLfloat, 4> &uv = {0, 0, 1, 1}) {  // left, bottom, right, top
    const GLfloat corners[] = {-1, -1, uv[0], uv[1], 1, -1, uv[2], uv[1], -1, 1, uv[0], uv[3], 1, 1, uv[2], uv[3]};
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    for (GLuint i = 2; i < 6; ++i) glDisableVertexAttribArray(i);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), corners);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), corners + 2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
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
        text = std::string(kPrecise) + kMixed;
        text.replace(text.find("MIXED"), 5, formula(mode));
    }
    p.id = link(text);
    if (p.id == 0) {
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
            copy_under(t, GL_NEAREST);
        }
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, texture(image));
        glUseProgram(p.id);
        glUniform4f(p.color, op.color.r / 255.0f, op.color.g / 255.0f, op.color.b / 255.0f, op.color.a / 255.0f);
        glEnable(GL_BLEND);
        glBlendFuncSeparate(s, d, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        // The viewport is the box, or what is seen of it.
        const float top = static_cast<float>(t.drawable_height - t.y - t.height);
        const auto u = [&](float x) { return op.uv.x + op.uv.w * (x - from.x) / (to.x - from.x); };
        const auto v = [&](float y) { return op.uv.y + op.uv.h * (y - from.y) / (to.y - from.y); };
        quad({u(static_cast<float>(t.x)), v(top + static_cast<float>(t.height)), u(static_cast<float>(t.x + t.width)), v(top)});
    });
}

unsigned Blender::made(unsigned *id, const char *fragment) {
    if (*id == 0) *id = link(std::string(kPrecise) + fragment);
    if (*id == 0) no_backdrop_ = true;
    return *id;
}

void Blender::copy_under(const wnk::render::CustomTarget &t, int how) {
    if (under_ == 0) glGenTextures(1, &under_);
    glBindTexture(GL_TEXTURE_2D, under_);
    filter(how);
    wrap();
    if (under_width_ == t.width && under_height_ == t.height) {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t.x, t.y, t.width, t.height);
        return;
    }
    glCopyTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, t.x, t.y, t.width, t.height, 0);
    under_width_ = t.width, under_height_ = t.height;
}

void Blender::size(Pane *pane, int width, int height) {
    if (pane->texture == 0) glGenTextures(1, &pane->texture), glGenFramebuffers(1, &pane->frame);
    if (pane->width == width && pane->height == height) return;
    pane->width = width, pane->height = height;
    glBindTexture(GL_TEXTURE_2D, pane->texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    filter(GL_LINEAR);
    wrap();
    glBindFramebuffer(GL_FRAMEBUFFER, pane->frame);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, pane->texture, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) no_backdrop_ = true;
}

void Blender::backdrop(wnk::render::Renderer &r, const render::Op &op, const wnk::Rect &box, float radius, float pixel) {
    if (box.w <= 0 || box.h <= 0 || !op.backdrop || no_backdrop_) return;
    const auto &m = op.backdrop->colours;
    uint64_t version = 1469598103934665603ull;
    const auto add = [&version](float v) { version = (version ^ std::hash<float>{}(v)) * 1099511628211ull; };
    for (float v : m) add(v);
    for (float v : {box.x, box.y, box.w, box.h, radius, op.backdrop->blur, static_cast<float>(op.color.a)}) add(v);
    const wnk::Point from = r.mapping().to_pixels({box.x, box.y}), to = r.mapping().to_pixels({box.x + box.w, box.y + box.h});
    r.draw_custom(box, version, [&](const wnk::render::CustomTarget &t) {
        if (made(&shrink_, kShrink) == 0 || made(&blur_, kBlur) == 0 || made(&through_, kThrough) == 0) return;
        glActiveTexture(GL_TEXTURE0);
        copy_under(t, GL_LINEAR);
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        unsigned now = under_;
        int w = t.width, h = t.height, on = 0;
        float deviation = op.backdrop->blur * pixel;
        const auto pass = [&](int width, int height) {
            Pane &p = panes_[on];
            size(&p, width, height);
            if (no_backdrop_) return;
            glBindFramebuffer(GL_FRAMEBUFFER, p.frame);
            glViewport(0, 0, width, height);
            glBindTexture(GL_TEXTURE_2D, now);
            quad();
            now = p.texture;
            on = 1 - on;
        };
        // A wide blur has nothing fine in it: it is made of a smaller picture.
        static constexpr std::array<GLfloat, 12> kAsTheyAre{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        bool changed = !op.backdrop->colours_first || deviation <= 0.3f || m == kAsTheyAre;
        const bool after = changed;
        glUseProgram(shrink_);
        while ((deviation > 4 && (w > 1 || h > 1)) || !changed) {
            if (deviation > 4) w = std::max(1, w / 2), h = std::max(1, h / 2), deviation /= 2;
            glUniform4fv(glGetUniformLocation(shrink_, "rows"), 3, changed ? kAsTheyAre.data() : m.data());
            changed = true;
            pass(w, h);
            if (no_backdrop_) break;
        }
        if (deviation > 0.3f && !no_backdrop_) {
            GLfloat taps[14] = {0, 1};
            float sum = 1;
            const auto weight = [&](int k) { return std::exp(-static_cast<float>(k * k) / (2 * deviation * deviation)); };
            for (int i = 1; i < 7; ++i) {
                const float a = weight(2 * i - 1), b = weight(2 * i), both = std::max(a + b, 1e-6f);
                taps[i * 2] = static_cast<float>(2 * i - 1) + b / both, taps[i * 2 + 1] = a + b;
                sum += 2 * (a + b);
            }
            for (int i = 0; i < 7; ++i) taps[i * 2 + 1] /= sum;
            glUseProgram(blur_);
            glUniform2fv(glGetUniformLocation(blur_, "taps"), 7, taps);
            glUniform2f(glGetUniformLocation(blur_, "along"), 1.0f / static_cast<float>(w), 0);
            pass(w, h);
            glUniform2f(glGetUniformLocation(blur_, "along"), 0, 1.0f / static_cast<float>(h));
            pass(w, h);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (no_backdrop_) return;
        glViewport(t.x, t.y, t.width, t.height);
        glEnable(GL_SCISSOR_TEST);
        glEnable(GL_BLEND);
        glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        glUseProgram(through_);
        glBindTexture(GL_TEXTURE_2D, now);
        const float half_w = (to.x - from.x) / 2, half_h = (to.y - from.y) / 2, round = std::min({radius * r.mapping().scale, half_w, half_h});
        glUniform4fv(glGetUniformLocation(through_, "rows"), 3, after ? m.data() : kAsTheyAre.data());
        // (GL counts rows from the bottom)
        glUniform4f(glGetUniformLocation(through_, "box"), from.x + half_w - static_cast<float>(t.x), static_cast<float>(t.drawable_height - t.y) - from.y - half_h, half_w, half_h);
        glUniform4f(glGetUniformLocation(through_, "seen"), static_cast<float>(t.width), static_cast<float>(t.height), round, 0);
        glUniform1f(glGetUniformLocation(through_, "alpha"), op.color.a / 255.0f);
        quad();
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
    for (Pane &p : panes_) {
        if (p.texture != 0) glDeleteTextures(1, &p.texture), glDeleteFramebuffers(1, &p.frame);
        p = {};
    }
    for (unsigned *id : {&shrink_, &blur_, &through_}) {
        if (*id != 0) glDeleteProgram(*id);
        *id = 0;
    }
    under_width_ = under_height_ = 0;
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
