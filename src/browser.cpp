// SPDX-License-Identifier: MIT
// The browser: frames, the event loop (tasks, timers, microtasks), the network log, and the native
// functions the prelude builds the Web APIs on.
#include <lexbor/css/css.h>
#include <lexbor/selectors/selectors.h>
#include <lexbor/url/url.h>

#include <algorithm>
#include <cstring>
#include <random>
#include <thread>

#include "impl.hpp"

namespace lwv {

namespace {

const char kPrelude[] = {
#include "prelude.inc"
};

lxb_dom_interface_destroy_f g_lexbor_destroy = nullptr;

// A JavaScript value held by a queued task; released through the runtime, so dropping the task is safe
// even after its context is gone.
struct Held {
    JSRuntime *rt;
    JSValue v;
    Held(JSContext *ctx, JSValueConst value) : rt(JS_GetRuntime(ctx)), v(JS_DupValue(ctx, value)) {}
    ~Held() { JS_FreeValueRT(rt, v); }
    Held(const Held &) = delete;
    Held &operator=(const Held &) = delete;
};

lxb_dom_interface_t *on_destroy(lxb_dom_interface_t *intrfc) {
    lxb_dom_node_t *node = lxb_dom_interface_node(intrfc);
    if (node->owner_document != nullptr && node->owner_document->user != nullptr) {
        wrapper_destroyed(static_cast<Frame *>(node->owner_document->user), node);
    }
    return g_lexbor_destroy(intrfc);
}

std::string js_string(JSContext *ctx, JSValueConst v) {
    size_t len = 0;
    const char *s = JS_ToCStringLen(ctx, &len, v);
    if (s == nullptr) return {};
    std::string out(s, len);
    JS_FreeCString(ctx, s);
    return out;
}

lxb_status_t append_cb(const lxb_char_t *data, size_t len, void *ctx) {
    static_cast<std::string *>(ctx)->append(reinterpret_cast<const char *>(data), len);
    return LXB_STATUS_OK;
}

// WHATWG URL resolution (lexbor): the absolute, normalised URL, or empty when it is not one.
std::string resolve_url(const std::string &relative, const std::string &base) {
    lxb_url_parser_t parser;
    if (lxb_url_parser_init(&parser, nullptr) != LXB_STATUS_OK) return {};
    std::string out;
    lxb_url_t *base_url = nullptr;
    if (!base.empty()) {
        base_url = lxb_url_parse(&parser, nullptr, reinterpret_cast<const lxb_char_t *>(base.data()), base.size());
        lxb_url_parser_clean(&parser);
    }
    lxb_url_t *url = lxb_url_parse(&parser, base_url, reinterpret_cast<const lxb_char_t *>(relative.data()), relative.size());
    if (url != nullptr) lxb_url_serialize(url, append_cb, &out, false);
    lxb_url_parser_memory_destroy(&parser);
    lxb_url_parser_destroy(&parser, false);
    return out;
}

bool runnable_type(lxb_dom_node_t *script, bool *module) {
    *module = false;
    if (has_attr(script, "nomodule")) return false;  // module scripts run, so their fallbacks do not
    std::string type = attr(script, "type");
    type.erase(0, type.find_first_not_of(" \t\n\r"));
    type.erase(type.find_last_not_of(" \t\n\r") + 1);
    for (char &c : type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (type == "module") {
        *module = true;
        return true;
    }
    if (type.empty() && has_attr(script, "language")) {
        std::string lang = attr(script, "language");
        for (char &c : lang) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return lang.empty() || lang.rfind("javascript", 0) == 0;
    }
    return type.empty() || type == "text/javascript" || type == "application/javascript" ||
           type == "text/ecmascript" || type == "application/ecmascript" || type == "application/x-javascript" ||
           type == "text/jscript" || type == "text/livescript";
}

RequestKind media_kind(const std::string &tag) {
    if (tag == "img") return RequestKind::Image;
    if (tag == "video" || tag == "audio" || tag == "source" || tag == "track" || tag == "embed" || tag == "object") {
        return RequestKind::Media;
    }
    return RequestKind::Other;
}

// --- native functions for the prelude ---------------------------------------------------------------

enum Native {
    N_REQUEST, N_REQUEST_SYNC, N_SET_TIMER, N_CLEAR_TIMER, N_RESOLVE, N_ATOB, N_BTOA, N_UTF8_ENCODE, N_UTF8_DECODE,
    N_RANDOM, N_NOW, N_LOG, N_GET_COOKIE, N_SET_COOKIE, N_URL, N_NAVIGATE, N_FRAME_WINDOW, N_PARENT, N_TOP, N_POST,
    N_FRAME_ELEMENT, N_CURRENT_SCRIPT, N_MEDIA, N_REFERRER, N_ACTIVE_URL, N_ACTIVE_WINDOW
};

std::vector<std::pair<std::string, std::string>> header_list(JSContext *ctx, JSValueConst arr) {
    std::vector<std::pair<std::string, std::string>> out;
    if (!JS_IsArray(arr)) return out;
    int64_t len = 0;
    JS_GetLength(ctx, arr, &len);
    for (int64_t i = 0; i < len; ++i) {
        JSValue pair = JS_GetPropertyInt64(ctx, arr, i);
        JSValue k = JS_GetPropertyInt64(ctx, pair, 0), v = JS_GetPropertyInt64(ctx, pair, 1);
        out.emplace_back(js_string(ctx, k), js_string(ctx, v));
        JS_FreeValue(ctx, k);
        JS_FreeValue(ctx, v);
        JS_FreeValue(ctx, pair);
    }
    return out;
}

std::string bytes_of(JSContext *ctx, JSValueConst v) {
    if (JS_IsUndefined(v) || JS_IsNull(v)) return {};
    size_t size = 0;
    if (uint8_t *p = JS_GetArrayBuffer(ctx, &size, v)) return std::string(reinterpret_cast<char *>(p), size);
    size_t off = 0, elem = 0;
    JSValue buf = JS_GetTypedArrayBuffer(ctx, v, &off, &size, &elem);
    if (!JS_IsException(buf)) {
        size_t total = 0;
        uint8_t *p = JS_GetArrayBuffer(ctx, &total, buf);
        std::string out = p != nullptr ? std::string(reinterpret_cast<char *>(p) + off, size) : std::string();
        JS_FreeValue(ctx, buf);
        return out;
    }
    JS_FreeValue(ctx, JS_GetException(ctx));  // not a typed array: send its string form
    return js_string(ctx, v);
}

RequestKind kind_from(const std::string &s) {
    if (s == "xhr") return RequestKind::Xhr;
    if (s == "fetch") return RequestKind::Fetch;
    if (s == "script") return RequestKind::Script;
    if (s == "image") return RequestKind::Image;
    if (s == "media") return RequestKind::Media;
    return RequestKind::Other;
}

JSValue response_object(JSContext *ctx, const HttpResponse &r) {
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "status", JS_NewInt32(ctx, static_cast<int32_t>(r.status)));
    JS_SetPropertyStr(ctx, o, "url", JS_NewStringLen(ctx, r.url.data(), r.url.size()));
    JSValue headers = JS_NewArray(ctx);
    uint32_t i = 0;
    for (const auto &[k, v] : r.headers) {
        JSValue pair = JS_NewArray(ctx);
        JS_SetPropertyUint32(ctx, pair, 0, JS_NewStringLen(ctx, k.data(), k.size()));
        JS_SetPropertyUint32(ctx, pair, 1, JS_NewStringLen(ctx, v.data(), v.size()));
        JS_SetPropertyUint32(ctx, headers, i++, pair);
    }
    JS_SetPropertyStr(ctx, o, "headers", headers);
    JS_SetPropertyStr(ctx, o, "body",
                      JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(r.body.data()), r.body.size()));
    JS_SetPropertyStr(ctx, o, "error", r.error.empty() ? JS_NULL : JS_NewStringLen(ctx, r.error.data(), r.error.size()));
    return o;
}

JSValue native(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int magic) {
    Frame *f = frame_of_ctx(ctx);
    Browser::Impl *b = f->browser;
    auto arg = [&](int i) { return i < argc ? js_string(ctx, argv[i]) : std::string(); };
    switch (magic) {
        case N_REQUEST:
        case N_REQUEST_SYNC: {
            // (method, url, headers, body, kind[, callback])
            HttpRequest req;
            req.method = arg(0);
            for (char &c : req.method) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            req.url = f->resolve(arg(1));
            req.headers = header_list(ctx, argc > 2 ? argv[2] : JS_UNDEFINED);
            req.body = argc > 3 ? bytes_of(ctx, argv[3]) : std::string();
            const RequestKind kind = kind_from(arg(4));
            // Referer and Origin, as the page's requests would carry them.
            bool has_referer = false;
            for (const auto &[k, v] : req.headers) {
                std::string lk = k;
                for (char &c : lk) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (lk == "referer") has_referer = true;
            }
            if (!has_referer && f->url.rfind("http", 0) == 0) req.headers.emplace_back("Referer", f->url);
            if (magic == N_REQUEST_SYNC) {
                if (req.url.empty()) return JS_ThrowTypeError(ctx, "invalid URL");
                return response_object(ctx, b->fetch(f, kind, req));
            }
            if (argc < 6 || !JS_IsFunction(ctx, argv[5])) return JS_ThrowTypeError(ctx, "request: no callback");
            auto cb = std::make_shared<Held>(ctx, argv[5]);
            b->post(f, [b, f, req, kind, cb] {
                HttpResponse r;
                if (req.url.empty()) {
                    r.error = "invalid URL";
                } else {
                    r = b->fetch(f, kind, req);
                }
                JSValue o = response_object(f->ctx, r);
                JSValue ret = JS_Call(f->ctx, cb->v, JS_UNDEFINED, 1, &o);
                if (JS_IsException(ret)) b->report_exception(f);
                JS_FreeValue(f->ctx, ret);
                JS_FreeValue(f->ctx, o);
            });
            return JS_UNDEFINED;
        }
        case N_SET_TIMER: {  // (fn, ms, repeat, args)
            if (argc < 1) return JS_NewInt32(ctx, 0);
            double ms = 0;
            if (argc > 1) JS_ToFloat64(ctx, &ms, argv[1]);
            if (!(ms >= 0)) ms = 0;
            ms = std::min(ms, 2147483647.0);
            const bool repeat = argc > 2 && JS_ToBool(ctx, argv[2]);
            const int id = b->next_timer++;
            b->timers[id] = Timer{f, f->generation, JS_DupValue(ctx, argv[0]),
                                  argc > 3 ? JS_DupValue(ctx, argv[3]) : JS_NewArray(ctx),
                                  b->now_ms() + static_cast<int64_t>(ms), repeat ? std::max(1, static_cast<int>(ms)) : -1};
            return JS_NewInt32(ctx, id);
        }
        case N_CLEAR_TIMER: {
            int32_t id = 0;
            if (argc > 0) JS_ToInt32(ctx, &id, argv[0]);
            auto it = b->timers.find(id);
            if (it != b->timers.end() && it->second.frame == f) {
                JS_FreeValue(ctx, it->second.fn);
                JS_FreeValue(ctx, it->second.args);
                b->timers.erase(it);
            }
            return JS_UNDEFINED;
        }
        case N_RESOLVE: {  // (url[, base])
            const std::string base = argc > 1 && !JS_IsUndefined(argv[1]) ? arg(1) : f->base_url;
            const std::string r = resolve_url(arg(0), base);
            return r.empty() ? JS_NULL : JS_NewStringLen(ctx, r.data(), r.size());
        }
        case N_ATOB: {
            static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string in;
            for (char c : arg(0)) {
                if (c != ' ' && c != '\t' && c != '\n' && c != '\f' && c != '\r') in += c;
            }
            if (in.size() % 4 == 0) {
                while (!in.empty() && in.back() == '=') in.pop_back();
            }
            if (in.size() % 4 == 1) return JS_ThrowTypeError(ctx, "InvalidCharacterError: atob");
            std::u16string out;
            int val = 0, bits = -8;
            for (char c : in) {
                const size_t p = chars.find(c);
                if (p == std::string::npos) return JS_ThrowTypeError(ctx, "InvalidCharacterError: atob");
                val = (val << 6) | static_cast<int>(p);
                bits += 6;
                if (bits >= 0) {
                    out += static_cast<char16_t>((val >> bits) & 0xff);
                    bits -= 8;
                }
            }
            // Latin-1 code units, as in browsers: build the string from UTF-16.
            std::string utf8;
            for (char16_t c : out) {
                if (c < 0x80) {
                    utf8 += static_cast<char>(c);
                } else {
                    utf8 += static_cast<char>(0xc0 | (c >> 6));
                    utf8 += static_cast<char>(0x80 | (c & 0x3f));
                }
            }
            return JS_NewStringLen(ctx, utf8.data(), utf8.size());
        }
        case N_BTOA: {
            // The argument's code units must be Latin-1.
            JSValue s = JS_ToString(ctx, argc > 0 ? argv[0] : JS_UNDEFINED);
            if (JS_IsException(s)) return s;
            int64_t len = 0;
            JS_GetLength(ctx, s, &len);
            std::string bytes;
            const std::string u8 = js_string(ctx, s);
            JS_FreeValue(ctx, s);
            for (size_t i = 0; i < u8.size();) {
                const unsigned char c = u8[i];
                if (c < 0x80) {
                    bytes += static_cast<char>(c);
                    ++i;
                } else if ((c & 0xe0) == 0xc0 && i + 1 < u8.size()) {
                    const int cp = ((c & 0x1f) << 6) | (u8[i + 1] & 0x3f);
                    if (cp > 0xff) return JS_ThrowTypeError(ctx, "InvalidCharacterError: btoa");
                    bytes += static_cast<char>(cp);
                    i += 2;
                } else {
                    return JS_ThrowTypeError(ctx, "InvalidCharacterError: btoa");
                }
            }
            static const char chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            std::string out;
            int val = 0, bits = -6;
            for (unsigned char c : bytes) {
                val = (val << 8) + c;
                bits += 8;
                while (bits >= 0) {
                    out += chars[(val >> bits) & 0x3f];
                    bits -= 6;
                }
            }
            if (bits > -6) out += chars[((val << 8) >> (bits + 8)) & 0x3f];
            while (out.size() % 4) out += '=';
            (void)len;
            return JS_NewStringLen(ctx, out.data(), out.size());
        }
        case N_UTF8_ENCODE: {
            const std::string s = arg(0);
            return JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(s.data()), s.size());
        }
        case N_UTF8_DECODE: {
            const std::string s = argc > 0 ? bytes_of(ctx, argv[0]) : std::string();
            return JS_NewStringLen(ctx, s.data(), s.size());
        }
        case N_RANDOM: {
            int32_t n = 0;
            if (argc > 0) JS_ToInt32(ctx, &n, argv[0]);
            n = std::clamp(n, 0, 65536);
            std::string bytes(static_cast<size_t>(n), '\0');
            static std::random_device rd;
            for (auto &c : bytes) c = static_cast<char>(rd() & 0xff);
            return JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size());
        }
        case N_NOW:
            return JS_NewFloat64(ctx, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - b->start).count());
        case N_LOG:
            if (b->opt.on_console) b->opt.on_console(arg(0), arg(1));
            return JS_UNDEFINED;
        case N_GET_COOKIE: {
            const std::string c = b->jar.header_for(f->url, true);
            return JS_NewStringLen(ctx, c.data(), c.size());
        }
        case N_SET_COOKIE:
            b->jar.set_from_script(f->url, arg(0));
            return JS_UNDEFINED;
        case N_URL: return JS_NewStringLen(ctx, f->url.data(), f->url.size());
        case N_REFERRER: {
            const std::string r = f->parent != nullptr ? f->parent->url : std::string();
            return JS_NewStringLen(ctx, r.data(), r.size());
        }
        case N_NAVIGATE: {
            const std::string url = f->resolve(arg(0));
            if (url.empty()) return JS_ThrowTypeError(ctx, "invalid URL");
            if (url.rfind("javascript:", 0) == 0) return JS_UNDEFINED;
            b->navigate(f, url);
            return JS_UNDEFINED;
        }
        case N_FRAME_WINDOW: {
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            if (n == nullptr) return JS_NULL;
            auto it = f->children.find(n);
            if (it == f->children.end()) {
                // about:blank until something loads in it, as in browsers.
                if (!is_connected(n) || static_cast<int>(b->frames.size()) >= b->opt.max_frames + 1) return JS_NULL;
                Frame *child = b->new_frame(f, n);
                const std::string blank;
                b->load_frame(child, "about:blank", &blank, {});
                it = f->children.find(n);
                if (it == f->children.end()) return JS_NULL;
            }
            if (it->second->ctx == nullptr) return JS_NULL;
            return JS_GetGlobalObject(it->second->ctx);
        }
        case N_PARENT: return JS_GetGlobalObject(f->parent != nullptr && f->parent->ctx != nullptr ? f->parent->ctx : ctx);
        case N_TOP: {
            Frame *t = f;
            while (t->parent != nullptr && t->parent->ctx != nullptr) t = t->parent;
            return JS_GetGlobalObject(t->ctx);
        }
        case N_POST: {
            if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
            auto fn = std::make_shared<Held>(ctx, argv[0]);
            b->post(f, [b, f, fn] {
                JSValue ret = JS_Call(f->ctx, fn->v, JS_UNDEFINED, 0, nullptr);
                if (JS_IsException(ret)) b->report_exception(f);
                JS_FreeValue(f->ctx, ret);
            });
            return JS_UNDEFINED;
        }
        case N_FRAME_ELEMENT:
            if (f->parent == nullptr || f->element == nullptr || f->parent->ctx == nullptr) return JS_NULL;
            return b->wrap(f->parent, f->element);
        case N_CURRENT_SCRIPT:
            return f->current_script != nullptr ? b->wrap(f, f->current_script) : JS_NULL;
        case N_MEDIA: {  // (url, kind): a player gave a URL to the media stack (e.g. video.src)
            const std::string url = f->resolve(arg(0));
            if (!url.empty()) b->record_media(f, nullptr, url, kind_from(arg(1)));
            return JS_UNDEFINED;
        }
        case N_ACTIVE_URL: {
            const std::string u = b->active != nullptr ? b->active->url : f->url;
            return JS_NewStringLen(ctx, u.data(), u.size());
        }
        case N_ACTIVE_WINDOW:
            return b->active != nullptr && b->active->ctx != nullptr ? JS_GetGlobalObject(b->active->ctx) : JS_NULL;
        default: return JS_UNDEFINED;
    }
}

const JSCFunctionListEntry kNative[] = {
    JS_CFUNC_MAGIC_DEF("request", 6, native, N_REQUEST),
    JS_CFUNC_MAGIC_DEF("requestSync", 5, native, N_REQUEST_SYNC),
    JS_CFUNC_MAGIC_DEF("setTimer", 4, native, N_SET_TIMER),
    JS_CFUNC_MAGIC_DEF("clearTimer", 1, native, N_CLEAR_TIMER),
    JS_CFUNC_MAGIC_DEF("resolve", 2, native, N_RESOLVE),
    JS_CFUNC_MAGIC_DEF("atob", 1, native, N_ATOB),
    JS_CFUNC_MAGIC_DEF("btoa", 1, native, N_BTOA),
    JS_CFUNC_MAGIC_DEF("utf8Encode", 1, native, N_UTF8_ENCODE),
    JS_CFUNC_MAGIC_DEF("utf8Decode", 1, native, N_UTF8_DECODE),
    JS_CFUNC_MAGIC_DEF("random", 1, native, N_RANDOM),
    JS_CFUNC_MAGIC_DEF("now", 0, native, N_NOW),
    JS_CFUNC_MAGIC_DEF("log", 2, native, N_LOG),
    JS_CFUNC_MAGIC_DEF("getCookie", 0, native, N_GET_COOKIE),
    JS_CFUNC_MAGIC_DEF("setCookie", 1, native, N_SET_COOKIE),
    JS_CFUNC_MAGIC_DEF("url", 0, native, N_URL),
    JS_CFUNC_MAGIC_DEF("referrer", 0, native, N_REFERRER),
    JS_CFUNC_MAGIC_DEF("navigate", 1, native, N_NAVIGATE),
    JS_CFUNC_MAGIC_DEF("frameWindow", 1, native, N_FRAME_WINDOW),
    JS_CFUNC_MAGIC_DEF("parentWindow", 0, native, N_PARENT),
    JS_CFUNC_MAGIC_DEF("topWindow", 0, native, N_TOP),
    JS_CFUNC_MAGIC_DEF("post", 1, native, N_POST),
    JS_CFUNC_MAGIC_DEF("frameElement", 0, native, N_FRAME_ELEMENT),
    JS_CFUNC_MAGIC_DEF("currentScript", 0, native, N_CURRENT_SCRIPT),
    JS_CFUNC_MAGIC_DEF("media", 2, native, N_MEDIA),
    JS_CFUNC_MAGIC_DEF("activeUrl", 0, native, N_ACTIVE_URL),
    JS_CFUNC_MAGIC_DEF("activeWindow", 0, native, N_ACTIVE_WINDOW),
};

// Modules: import specifiers resolve against the importing module's URL and load through the network.
char *module_normalize(JSContext *ctx, const char *base, const char *name, void *) {
    Frame *f = frame_of_ctx(ctx);
    std::string r = resolve_url(name, base != nullptr && std::strchr(base, ':') ? base : f->base_url);
    if (r.empty()) r = name;
    return js_strdup(ctx, r.c_str());
}

JSModuleDef *module_load(JSContext *ctx, const char *name, void *) {
    Frame *f = frame_of_ctx(ctx);
    HttpRequest req;
    req.url = name;
    if (f->url.rfind("http", 0) == 0) req.headers.emplace_back("Referer", f->url);
    HttpResponse r = f->browser->fetch(f, RequestKind::Script, req);
    if (r.status < 200 || r.status >= 300) {
        JS_ThrowReferenceError(ctx, "could not load module '%s'", name);
        return nullptr;
    }
    JSValue m = JS_Eval(ctx, r.body.data(), r.body.size(), name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(m)) return nullptr;
    auto *def = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(m));
    JS_FreeValue(ctx, m);
    return def;
}

int interrupt(JSContext *, void *opaque) { return static_cast<Browser::Impl *>(opaque)->out_of_time() ? 1 : 0; }

}  // namespace

const char *kind_name(RequestKind kind) {
    switch (kind) {
        case RequestKind::Document: return "document";
        case RequestKind::Frame: return "frame";
        case RequestKind::Script: return "script";
        case RequestKind::Fetch: return "fetch";
        case RequestKind::Xhr: return "xhr";
        case RequestKind::Media: return "media";
        case RequestKind::Image: return "image";
        default: return "other";
    }
}

Frame *frame_of_ctx(JSContext *ctx) { return static_cast<Frame *>(JS_GetContextOpaque(ctx)); }

std::string Frame::resolve(const std::string &relative) const { return resolve_url(relative, base_url); }

Browser::Impl::Impl(Options o) : opt(std::move(o)) {
    rt = JS_NewRuntime();
    JS_SetMemoryLimit(rt, opt.memory_limit);
    JS_SetMaxStackSize(rt, 1024 * 1024);
    JS_SetInterruptHandler(rt, interrupt, this);
    JS_SetModuleLoaderFunc(rt, module_normalize, module_load, this);
    JS_NewClassID(rt, &node_class);
    JSClassDef def{};
    def.class_name = "Node";
    JS_NewClass(rt, node_class, &def);
    if (!opt.block_regex.empty()) {
        block = std::make_unique<std::regex>(opt.block_regex, std::regex::ECMAScript | std::regex::icase);
    }
}

Browser::Impl::~Impl() {
    tasks.clear();
    for (auto &f : frames) teardown(f.get());
    timers.clear();
    JS_RunGC(rt);
    JS_FreeRuntime(rt);
}

int64_t Browser::Impl::now_ms() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

bool Browser::Impl::allow(Frame *frame, RequestKind kind, const std::string &method, const std::string &url) {
    RequestInfo info{kind, method, url, frame != nullptr ? frame->url : std::string(), 0};
    bool ok = !(block && std::regex_search(url, *block));
    if (ok && opt.on_request && !opt.on_request(info)) ok = false;
    if (!ok) info.status = -1;
    if (result != nullptr) result->requests.push_back(info);
    last_activity_ms = now_ms();
    return ok;
}

HttpResponse Browser::Impl::fetch(Frame *frame, RequestKind kind, HttpRequest request) {
    HttpResponse r;
    if (!allow(frame, kind, request.method, request.url)) {
        r.error = "blocked";
        return r;
    }
    const size_t index = result != nullptr ? result->requests.size() - 1 : 0;
    request.timeout_ms = std::max<int64_t>(1000, std::min<int64_t>(request.timeout_ms, deadline_ms - now_ms()));
    r = Http::perform(request, &jar, opt.user_agent);
    if (result != nullptr && index < result->requests.size()) result->requests[index].status = r.status;
    last_activity_ms = now_ms();
    return r;
}

void Browser::Impl::record_media(Frame *frame, lxb_dom_node_t *node, const std::string &url, RequestKind kind) {
    if (url.empty() || url.rfind("blob:", 0) == 0 || url.rfind("data:", 0) == 0) return;
    if (node != nullptr && !frame->media_seen.insert({node, url}).second) return;
    allow(frame, kind, "GET", url);
}

void Browser::Impl::post(Frame *frame, std::function<void()> fn) {
    tasks.push_back(Task{frame, frame != nullptr ? frame->generation : 0, std::move(fn)});
}

Frame *Browser::Impl::new_frame(Frame *parent, lxb_dom_node_t *element) {
    auto f = std::make_unique<Frame>();
    f->browser = this;
    f->parent = parent;
    f->element = element;
    Frame *raw = f.get();
    frames.push_back(std::move(f));
    if (parent != nullptr) parent->children[element] = raw;
    return raw;
}

void Browser::Impl::teardown(Frame *f) {
    if (f->doc == nullptr && f->ctx == nullptr) return;
    if (active == f) active = nullptr;
    ++f->generation;
    for (auto &[el, child] : f->children) {
        (void)el;
        teardown(child);
        child->parent = nullptr;
    }
    f->children.clear();
    for (auto it = timers.begin(); it != timers.end();) {
        if (it->second.frame == f) {
            JS_FreeValue(f->ctx, it->second.fn);
            JS_FreeValue(f->ctx, it->second.args);
            it = timers.erase(it);
        } else {
            ++it;
        }
    }
    if (f->ctx != nullptr) {
        for (auto &[n, w] : f->wrappers) {
            (void)n;
            JS_SetOpaque(w, nullptr);
            JS_FreeValue(f->ctx, w);
        }
        for (auto &[k, p] : f->protos) {
            (void)k;
            JS_FreeValue(f->ctx, p);
        }
        JS_FreeValue(f->ctx, f->hooks);
        f->hooks = JS_UNDEFINED;
    }
    f->wrappers.clear();
    f->protos.clear();
    f->started_scripts.clear();
    f->media_seen.clear();
    f->current_script = nullptr;
    if (f->selectors != nullptr) lxb_selectors_destroy(f->selectors, true);
    if (f->css != nullptr) {
        // Selector lists come from the parser's memory pool, which the parser does not free itself.
        if (f->css->memory != nullptr) lxb_css_memory_destroy(f->css->memory, true);
        lxb_css_parser_destroy(f->css, true);
    }
    f->selectors = nullptr;
    f->css = nullptr;
    if (f->ctx != nullptr) JS_FreeContext(f->ctx);
    f->ctx = nullptr;
    if (f->doc != nullptr) {
        lxb_dom_interface_document(f->doc)->user = nullptr;
        lxb_html_document_destroy(f->doc);
    }
    f->doc = nullptr;
}

void Browser::Impl::navigate(Frame *f, const std::string &url) {
    // As a task, so the script that asked finishes first; later script work in that document is dropped.
    Frame *parent = f->parent;
    lxb_dom_node_t *element = f->element;
    post(f, [this, f, url, parent, element] {
        teardown(f);
        f->parent = parent;
        f->element = element;
        if (parent != nullptr) parent->children[element] = f;
        load_frame(f, url, nullptr, {});
    });
}

void Browser::Impl::load_frame(Frame *f, const std::string &url, const std::string *srcdoc,
                               const std::vector<std::pair<std::string, std::string>> &headers) {
    std::string html;
    f->url = url;
    if (srcdoc != nullptr) {
        html = *srcdoc;
        if (url != "about:blank") f->url = "about:srcdoc";
    } else {
        HttpRequest req;
        req.url = url;
        req.headers = headers;
        if (f->parent != nullptr && f->parent->url.rfind("http", 0) == 0) req.headers.emplace_back("Referer", f->parent->url);
        req.headers.emplace_back("Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
        HttpResponse r = fetch(f, f->parent == nullptr ? RequestKind::Document : RequestKind::Frame, req);
        if (r.status == 0 && f == main && result != nullptr) result->error = r.error.empty() ? "no response" : r.error;
        if (r.status != 0) {
            f->url = r.url;
            html = std::move(r.body);
            if (f == main && result != nullptr) result->ok = true;
        }
    }
    // about:srcdoc and about:blank documents take their base from the parent, as in browsers.
    f->base_url = (f->url.rfind("about:", 0) == 0 && f->parent != nullptr) ? f->parent->base_url : f->url;

    f->doc = lxb_html_document_create();
    lxb_dom_document_t *dd = lxb_dom_interface_document(f->doc);
    if (g_lexbor_destroy == nullptr) g_lexbor_destroy = dd->destroy_interface;
    dd->destroy_interface = on_destroy;
    dd->user = f;
    lxb_html_document_parse(f->doc, reinterpret_cast<const lxb_char_t *>(html.data()), html.size());
    // <base href>
    lxb_dom_node_t *root = lxb_dom_interface_node(f->doc);
    for (lxb_dom_node_t *n = root; n != nullptr;) {
        if (tag_name(n) == "base" && has_attr(n, "href")) {
            const std::string b = resolve_url(attr(n, "href"), f->base_url);
            if (!b.empty()) f->base_url = b;
            break;
        }
        if (n->first_child != nullptr) {
            n = n->first_child;
        } else {
            while (n != nullptr && n->next == nullptr) n = n->parent;
            if (n != nullptr) n = n->next;
        }
    }
    setup_context(f);
    if (f->ctx == nullptr) return;

    f->parsing = true;
    run_parser_scripts(f);
    f->parsing = false;
    if (f->ctx == nullptr) return;
    connected(f, root, false);  // iframes and media in the markup; every script has run by now
    auto ready = [this](Frame *fr, const char *state) {
        if (fr->ctx == nullptr) return;
        JSValue fn = JS_GetPropertyStr(fr->ctx, fr->hooks, "ready");
        JSValue arg = JS_NewString(fr->ctx, state);
        JSValue r = JS_Call(fr->ctx, fn, JS_UNDEFINED, 1, &arg);
        if (JS_IsException(r)) report_exception(fr);
        JS_FreeValue(fr->ctx, r);
        JS_FreeValue(fr->ctx, arg);
        JS_FreeValue(fr->ctx, fn);
        run_jobs();
    };
    ready(f, "interactive");
    post(f, [this, f, ready] {
        ready(f, "complete");
        if (f->parent != nullptr && f->parent->ctx != nullptr && f->element != nullptr) {
            JSValue el = wrap(f->parent, f->element);
            fire(f->parent, el, "load");
            JS_FreeValue(f->parent->ctx, el);
        }
    });
}

void Browser::Impl::setup_context(Frame *f) {
    f->ctx = JS_NewContext(rt);
    JS_SetContextOpaque(f->ctx, f);
    JSValue nat = JS_NewObject(f->ctx);
    JS_SetPropertyFunctionList(f->ctx, nat, kNative, sizeof(kNative) / sizeof(kNative[0]));
    JS_SetPropertyStr(f->ctx, nat, "userAgent", JS_NewString(f->ctx, opt.user_agent.c_str()));
    JS_SetPropertyStr(f->ctx, nat, "isTop", JS_NewBool(f->ctx, f->parent == nullptr));
    install_dom(this, f, nat);
    JSValue fn = JS_Eval(f->ctx, kPrelude, sizeof(kPrelude) - 1, "lwv:prelude", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(fn)) {
        report_exception(f);
        JS_FreeValue(f->ctx, nat);
        return;
    }
    f->hooks = JS_Call(f->ctx, fn, JS_UNDEFINED, 1, &nat);
    JS_FreeValue(f->ctx, fn);
    JS_FreeValue(f->ctx, nat);
    if (JS_IsException(f->hooks)) {
        report_exception(f);
        f->hooks = JS_UNDEFINED;
        return;
    }
    // Now the prelude can give prototypes, the document gets its wrapper.
    JSValue doc = wrap(f, lxb_dom_interface_node(f->doc));
    JSValue init = JS_GetPropertyStr(f->ctx, f->hooks, "init");
    JSValue r = JS_Call(f->ctx, init, JS_UNDEFINED, 1, &doc);
    if (JS_IsException(r)) report_exception(f);
    JS_FreeValue(f->ctx, r);
    JS_FreeValue(f->ctx, init);
    JS_FreeValue(f->ctx, doc);
    run_jobs();
}

JSValue Browser::Impl::wrap(Frame *f, lxb_dom_node_t *node) {
    if (auto it = f->wrappers.find(node); it != f->wrappers.end()) return JS_DupValue(f->ctx, it->second);
    if (JS_IsUndefined(f->hooks)) {
        // Before the prelude ran: a bare wrapper, replaced once the prelude can give its prototype.
        JSValue obj = JS_NewObjectClass(f->ctx, static_cast<int>(node_class));
        JS_SetOpaque(obj, node);
        return obj;
    }
    const std::string key = std::to_string(node->type) + ":" + tag_name(node);
    JSValue proto;
    if (auto p = f->protos.find(key); p != f->protos.end()) {
        proto = p->second;
    } else {
        JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "proto");
        JSValue args[2] = {JS_NewInt32(f->ctx, node->type), JS_NewString(f->ctx, tag_name(node).c_str())};
        proto = JS_Call(f->ctx, fn, JS_UNDEFINED, 2, args);
        JS_FreeValue(f->ctx, args[1]);
        JS_FreeValue(f->ctx, fn);
        if (JS_IsException(proto)) {
            report_exception(f);
            proto = JS_NULL;
        }
        f->protos[key] = proto;
    }
    JSValue obj = JS_NewObjectProtoClass(f->ctx, proto, node_class);
    JS_SetOpaque(obj, node);
    f->wrappers[node] = JS_DupValue(f->ctx, obj);
    return obj;
}

void Browser::Impl::fire(Frame *f, JSValue target, const char *type) {
    if (f->ctx == nullptr || JS_IsUndefined(f->hooks)) return;
    JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "fire");
    JSValue args[2] = {JS_DupValue(f->ctx, target), JS_NewString(f->ctx, type)};
    JSValue r = JS_Call(f->ctx, fn, JS_UNDEFINED, 2, args);
    if (JS_IsException(r)) report_exception(f);
    JS_FreeValue(f->ctx, r);
    JS_FreeValue(f->ctx, args[0]);
    JS_FreeValue(f->ctx, args[1]);
    JS_FreeValue(f->ctx, fn);
    run_jobs();
}

bool Browser::Impl::eval(Frame *f, const std::string &code, const std::string &filename, JSValue *out) {
    active = f;
    JSValue r = JS_Eval(f->ctx, code.c_str(), code.size(), filename.c_str(), JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        report_exception(f);
        return false;
    }
    if (out != nullptr) {
        *out = r;
    } else {
        JS_FreeValue(f->ctx, r);
    }
    return true;
}

void Browser::Impl::run_jobs() {
    for (int i = 0; i < 100000 && !out_of_time(); ++i) {
        JSContext *c = nullptr;
        const int r = JS_ExecutePendingJob(rt, &c);
        if (r == 0) break;
        if (r < 0 && c != nullptr) report_exception(frame_of_ctx(c));
    }
}

void Browser::Impl::report_exception(Frame *f) {
    JSValue e = JS_GetException(f->ctx);
    std::string text = js_string(f->ctx, e);
    if (JS_IsObject(e)) {
        JSValue stack = JS_GetPropertyStr(f->ctx, e, "stack");
        if (JS_IsString(stack)) text += "\n" + js_string(f->ctx, stack);
        JS_FreeValue(f->ctx, stack);
    }
    JS_FreeValue(f->ctx, e);
    if (result != nullptr && result->script_errors.size() < 200) result->script_errors.push_back(f->url + ": " + text);
    if (opt.on_console) opt.on_console("error", text);
}

void Browser::Impl::run_parser_scripts(Frame *f) {
    lxb_dom_node_t *root = lxb_dom_interface_node(f->doc);
    while (f->ctx != nullptr && !out_of_time()) {
        lxb_dom_node_t *next = nullptr;
        for (lxb_dom_node_t *n = root; n != nullptr && next == nullptr;) {
            if (tag_name(n) == "script" && !f->started_scripts.count(n)) next = n;
            if (n->first_child != nullptr) {
                n = n->first_child;
            } else {
                while (n != nullptr && n->next == nullptr) n = n->parent;
                if (n != nullptr) n = n->next;
            }
        }
        if (next == nullptr) break;
        run_script(f, next, false);
    }
}

void Browser::Impl::run_script(Frame *f, lxb_dom_node_t *script, bool dynamic) {
    f->started_scripts.insert(script);
    bool module = false;
    if (!runnable_type(script, &module)) return;
    std::string code, name;
    const bool external = has_attr(script, "src");
    if (external) {
        name = f->resolve(attr(script, "src"));
        HttpResponse r;
        if (!name.empty()) {
            HttpRequest req;
            req.url = name;
            if (f->url.rfind("http", 0) == 0) req.headers.emplace_back("Referer", f->url);
            r = fetch(f, RequestKind::Script, req);
        }
        if (r.status < 200 || r.status >= 300) {
            JSValue el = wrap(f, script);
            fire(f, el, "error");
            JS_FreeValue(f->ctx, el);
            return;
        }
        code = std::move(r.body);
    } else {
        code = text_content(script);
        name = f->url;
    }
    if (f->ctx == nullptr) return;
    lxb_dom_node_t *previous = f->current_script;
    f->current_script = module ? nullptr : script;
    active = f;
    if (module) {
        JSValue r = JS_Eval(f->ctx, code.data(), code.size(), name.c_str(), JS_EVAL_TYPE_MODULE);
        if (JS_IsException(r)) report_exception(f);
        JS_FreeValue(f->ctx, r);
    } else {
        eval(f, code, name);
    }
    if (f->ctx == nullptr) return;  // the script navigated its own frame away (not possible synchronously)
    f->current_script = previous;
    run_jobs();
    if (external) {
        JSValue el = wrap(f, script);
        fire(f, el, "load");
        JS_FreeValue(f->ctx, el);
    }
    (void)dynamic;
}

void Browser::Impl::connected(Frame *f, lxb_dom_node_t *root, bool scripts_allowed) {
    if (!is_connected(root)) return;
    auto visit = [&](lxb_dom_node_t *n) {
        const std::string tag = tag_name(n);
        if (tag.empty()) return;
        if (tag == "script") {
            if (f->started_scripts.count(n)) return;
            if (!scripts_allowed) {
                f->started_scripts.insert(n);  // innerHTML: never runs
                return;
            }
            if (f->parsing) return;  // the in-order run will reach it
            if (!has_attr(n, "src") && text_content(n).empty()) return;  // runs when it gets text or src
            f->started_scripts.insert(n);
            post(f, [this, f, n] { run_script(f, n, true); });
        } else if (tag == "iframe" || tag == "frame") {
            attribute_changed(f, n, "src");
        } else if (has_attr(n, "src")) {
            const RequestKind k = media_kind(tag);
            if (k != RequestKind::Other) record_media(f, n, f->resolve(attr(n, "src")), k);
        } else if (tag == "object" && has_attr(n, "data")) {
            record_media(f, n, f->resolve(attr(n, "data")), RequestKind::Media);
        }
    };
    visit(root);
    for (lxb_dom_node_t *n = root->first_child; n != nullptr;) {
        visit(n);
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        if (n == root) break;
        n = n->next;
    }
}

void Browser::Impl::attribute_changed(Frame *f, lxb_dom_node_t *n, const std::string &name) {
    const std::string tag = tag_name(n);
    if (!is_connected(n)) return;
    if (tag == "script") {
        if ((name == "src" || name == "#text") && !f->parsing && !f->started_scripts.count(n)) {
            if (!has_attr(n, "src") && text_content(n).empty()) return;
            f->started_scripts.insert(n);
            post(f, [this, f, n] { run_script(f, n, true); });
        }
        return;
    }
    if (tag == "iframe" || tag == "frame") {
        if (name != "src" && name != "srcdoc") return;
        const bool has_srcdoc = has_attr(n, "srcdoc");
        const std::string src = has_attr(n, "src") ? f->resolve(attr(n, "src")) : std::string();
        auto it = f->children.find(n);
        if (it != f->children.end() && it->second->doc != nullptr) {
            if (!has_srcdoc && !src.empty() && src != it->second->url) navigate(it->second, src);
            return;
        }
        if (!has_srcdoc && (src.empty() || src.rfind("http", 0) != 0)) return;  // about:blank made on access
        if (static_cast<int>(frames.size()) >= opt.max_frames + 1) {
            if (!src.empty()) allow(f, RequestKind::Frame, "GET", src);  // still seen, not loaded
            return;
        }
        Frame *child = new_frame(f, n);
        const std::string doc = has_srcdoc ? attr(n, "srcdoc") : std::string();
        post(f, [this, child, src, doc, has_srcdoc] {
            if (child->doc != nullptr) return;
            load_frame(child, has_srcdoc ? "about:srcdoc" : src, has_srcdoc ? &doc : nullptr, {});
        });
        return;
    }
    if (name == "src" || (tag == "object" && name == "data")) {
        const RequestKind k = media_kind(tag);
        if (k != RequestKind::Other) record_media(f, n, f->resolve(attr(n, name.c_str())), k);
    }
}

void Browser::Impl::loop() {
    constexpr int64_t kIdleWithIntervalsMs = 1500;
    while (!out_of_time()) {
        if (!tasks.empty()) {
            Task t = std::move(tasks.front());
            tasks.pop_front();
            if (t.frame != nullptr && (t.frame->ctx == nullptr || t.generation != t.frame->generation)) continue;
            active = t.frame;
            t.run();
            run_jobs();
            last_activity_ms = now_ms();
            continue;
        }
        // Timers: the earliest due one.
        auto next = timers.end();
        bool only_intervals = true;
        for (auto it = timers.begin(); it != timers.end();) {
            Frame *tf = it->second.frame;
            if (tf->ctx == nullptr || it->second.generation != tf->generation) {
                it = timers.erase(it);  // values freed with the frame
                continue;
            }
            if (it->second.interval_ms < 0) only_intervals = false;
            if (next == timers.end() || it->second.due_ms < next->second.due_ms) next = it;
            ++it;
        }
        if (next == timers.end()) break;  // nothing left to do
        if (only_intervals && now_ms() - last_activity_ms > kIdleWithIntervalsMs) break;
        const int64_t wait = next->second.due_ms - now_ms();
        if (wait > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min<int64_t>({wait, deadline_ms - now_ms(), 50})));
            continue;
        }
        Frame *tf = next->second.frame;
        active = tf;
        JSValue fn = JS_DupValue(tf->ctx, next->second.fn), args = JS_DupValue(tf->ctx, next->second.args);
        if (next->second.interval_ms >= 0) {
            next->second.due_ms = now_ms() + next->second.interval_ms;
        } else {
            JS_FreeValue(tf->ctx, next->second.fn);
            JS_FreeValue(tf->ctx, next->second.args);
            timers.erase(next);
            last_activity_ms = now_ms();
        }
        if (JS_IsFunction(tf->ctx, fn)) {
            int64_t n = 0;
            JS_GetLength(tf->ctx, args, &n);
            std::vector<JSValue> argv;
            for (int64_t i = 0; i < n && i < 16; ++i) argv.push_back(JS_GetPropertyInt64(tf->ctx, args, i));
            JSValue r = JS_Call(tf->ctx, fn, JS_UNDEFINED, static_cast<int>(argv.size()), argv.data());
            if (JS_IsException(r)) report_exception(tf);
            JS_FreeValue(tf->ctx, r);
            for (JSValue v : argv) JS_FreeValue(tf->ctx, v);
        } else {
            eval(tf, js_string(tf->ctx, fn), tf->url + "#timer");
        }
        if (tf->ctx != nullptr) {
            JS_FreeValue(tf->ctx, fn);
            JS_FreeValue(tf->ctx, args);
        }
        run_jobs();
    }
}

// --- public API ------------------------------------------------------------------------------------

Browser::Browser(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}
Browser::~Browser() = default;

LoadResult Browser::load(const std::string &url) {
    Impl &b = *impl_;
    b.tasks.clear();
    for (auto &f : b.frames) b.teardown(f.get());
    b.frames.clear();
    b.timers.clear();
    LoadResult result;
    b.result = &result;
    b.stop_requested = false;
    b.deadline_ms = b.now_ms() + b.opt.timeout_ms;
    b.last_activity_ms = b.now_ms();
    std::string why;
    if (!Http::available(&why)) {
        result.error = why;
        b.result = nullptr;
        return result;
    }
    b.main = b.new_frame(nullptr, nullptr);
    b.load_frame(b.main, url, nullptr, b.opt.headers);
    b.loop();
    result.stopped_early = b.stop_requested;
    result.final_url = b.main->url;
    if (b.main->doc != nullptr) result.html = serialize(lxb_dom_interface_node(b.main->doc), false);
    b.result = nullptr;
    return result;
}

std::string Browser::evaluate(const std::string &script) {
    Impl &b = *impl_;
    if (b.main == nullptr || b.main->ctx == nullptr) return "Error: no document";
    b.stop_requested = false;
    b.deadline_ms = b.now_ms() + b.opt.timeout_ms;
    JSValue v;
    if (!b.eval(b.main, script, "evaluate", &v)) return "Error: script failed";
    b.run_jobs();
    JSValue json = JS_JSONStringify(b.main->ctx, v, JS_UNDEFINED, JS_UNDEFINED);
    std::string out = JS_IsUndefined(json) ? "null" : js_string(b.main->ctx, json);
    JS_FreeValue(b.main->ctx, json);
    JS_FreeValue(b.main->ctx, v);
    return out;
}

void Browser::stop() { impl_->stop_requested = true; }

}  // namespace lwv
