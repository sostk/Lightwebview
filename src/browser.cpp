// SPDX-License-Identifier: MIT
// The browser: frames, the event loop (tasks, timers, microtasks), the network log, and the native
// functions the prelude builds the Web APIs on.
#include <lexbor/css/css.h>
#include <lexbor/selectors/selectors.h>
#include <lexbor/url/url.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <random>
#include <thread>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <dirent.h>
#include <cerrno>
#include <cstdio>

#include "zone.hpp"
#include "impl.hpp"

namespace lwv {

namespace {

const char kPrelude[] = {
#include "prelude.inc"
};

lxb_dom_interface_destroy_f g_lexbor_destroy = nullptr;

// A JavaScript value held by a queued task; released through the runtime, so dropping the task is safe
// even after its context is gone.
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

bool import_map(lxb_dom_node_t *script) {
    std::string type = attr(script, "type");
    for (char &c : type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return type == "importmap" && !has_attr(script, "src");
}

RequestKind media_kind(const std::string &tag) {
    if (tag == "img") return RequestKind::Image;
    if (tag == "video" || tag == "audio" || tag == "source" || tag == "track" || tag == "embed" || tag == "object") {
        return RequestKind::Media;
    }
    return RequestKind::Other;
}

// --- origins and kept data ---------------------------------------------------------------------------

}  // namespace
// scheme://host[:port] of an absolute URL; "null" for those with no origin (about:, data:, blob:).
std::string url_origin(const std::string &u) {
    const size_t s = u.find("://");
    if (s == std::string::npos) return "null";
    const size_t e = u.find_first_of("/?#", s + 3);
    std::string o = u.substr(0, e);
    for (char &c : o) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return o;
}
namespace {

// A frame's origin: about:blank and srcdoc documents have their parent's, a blob: document its maker's.
// "null" for one equal to no other.
const Frame *origin_frame(const Frame *f) {
    while (f != nullptr && !f->own_origin && f->url.rfind("about:", 0) == 0 && f->parent != nullptr) f = f->parent;
    return f;
}
std::string frame_origin(const Frame *f) {
    f = origin_frame(f);
    if (f == nullptr || f->own_origin) return "null";
    return url_origin(f->url.rfind("blob:", 0) == 0 ? f->url.substr(5) : f->url);
}
bool same_origin(const Frame *a, const Frame *b) {
    a = origin_frame(a), b = origin_frame(b);
    return a == b || (a != nullptr && b != nullptr && !a->own_origin && !b->own_origin && frame_origin(a) == frame_origin(b));
}

bool make_dir(const std::string &path) {
    if (path.empty()) return false;
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/') {
            const std::string p = path.substr(0, i);
            if (mkdir(p.c_str(), 0700) != 0 && errno != EEXIST) return false;
        }
    }
    return true;
}

// Written whole or not at all, readable by the user only.
bool write_file(const std::string &path, const std::string &data) {
    const std::string tmp = path + ".tmp";
    FILE *fp = std::fopen(tmp.c_str(), "wb");
    if (fp == nullptr) return false;
    chmod(tmp.c_str(), 0600);
    const bool ok = std::fwrite(data.data(), 1, data.size(), fp) == data.size();
    if (std::fclose(fp) != 0 || !ok) {
        std::remove(tmp.c_str());
        return false;
    }
    return std::rename(tmp.c_str(), path.c_str()) == 0;
}

bool read_file(const std::string &path, std::string *out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    *out = ss.str();
    return true;
}

// A file name for an origin: letters, digits, '.' and '-' as they are, the rest %XX.
std::string origin_file(const std::string &origin) {
    std::string out;
    for (unsigned char c : origin) {
        if (std::isalnum(c) || c == '.' || c == '-') {
            out += static_cast<char>(c);
        } else {
            char h[4];
            std::snprintf(h, sizeof h, "%%%02X", c);
            out += h;
        }
    }
    return out;
}

constexpr size_t kStorageQuota = 5u << 20;  // bytes of keys and values per origin, as browsers

}  // namespace

Browser::Impl::StorageArea &Browser::Impl::storage_area(Frame *f, bool local) {
    const std::string origin = frame_origin(f);
    auto &areas = local ? local_storage : session_storage;
    auto it = areas.find(origin);
    if (it != areas.end()) return it->second;
    StorageArea &a = areas[origin];
    // Kept items: netstrings, key then value ("3:key,5:value,").
    std::string data;
    if (local && origin != "null" && !opt.data_dir.empty() && read_file(opt.data_dir + "/storage/" + origin_file(origin), &data)) {
        size_t pos = 0;
        auto next = [&](std::string *out) {
            const size_t colon = data.find(':', pos);
            if (colon == std::string::npos) return false;
            char *end = nullptr;
            const unsigned long long n = std::strtoull(data.c_str() + pos, &end, 10);
            if (end != data.c_str() + colon || colon + 1 + n >= data.size() + 1 || colon + 1 + n >= data.size() ||
                data[colon + 1 + n] != ',') {
                return false;
            }
            *out = data.substr(colon + 1, n);
            pos = colon + 2 + n;
            return true;
        };
        std::string k, v;
        while (pos < data.size() && next(&k) && next(&v)) {
            a.bytes += k.size() + v.size();
            a.items[std::move(k)] = std::move(v);
        }
    }
    return a;
}

void Browser::Impl::flush() {
    if (opt.data_dir.empty()) return;
    const bool cookies = jar.changed();
    bool storage = false;
    for (auto &[origin, a] : local_storage) storage = storage || (a.dirty && origin != "null");
    if (!cookies && !storage) return;
    if (!make_dir(opt.data_dir + "/storage")) return;
    if (cookies) write_file(opt.data_dir + "/cookies", jar.save());
    for (auto &[origin, a] : local_storage) {
        if (!a.dirty || origin == "null") continue;
        a.dirty = false;
        const std::string path = opt.data_dir + "/storage/" + origin_file(origin);
        if (a.items.empty()) {
            std::remove(path.c_str());
            continue;
        }
        std::string out;
        for (const auto &[k, v] : a.items) {
            out += std::to_string(k.size()) + ':' + k + ',' + std::to_string(v.size()) + ':' + v + ',';
        }
        write_file(path, out);
    }
}

namespace {

// --- native functions for the prelude ---------------------------------------------------------------

enum Native {
    N_REQUEST, N_REQUEST_SYNC, N_SET_TIMER, N_CLEAR_TIMER, N_RESOLVE, N_ATOB, N_BTOA, N_UTF8_ENCODE, N_UTF8_DECODE,
    N_RANDOM, N_NOW, N_FRAME_MS, N_LOG, N_GET_COOKIE, N_SET_COOKIE, N_URL, N_NAVIGATE, N_RELOAD, N_FRAME_WINDOW, N_WINDOW_AT, N_WINDOW_SAME_ORIGIN, N_WINDOW_VIEW, N_REAL_WINDOW, N_WINDOW_PROPERTIES, N_ORIGIN, N_OBSERVE_MUTATIONS, N_PARENT, N_TOP, N_POST,
    N_FRAME_ELEMENT, N_FRAME_NAME, N_CURRENT_SCRIPT, N_MEDIA, N_REFERRER, N_ACTIVE_WINDOW,
    N_MEDIA_COMMAND, N_LAYOUT_RECT, N_LINE_RECTS, N_FONT_FACES, N_COMPUTED_STYLE, N_TAKES_STYLE, N_SCRIPT_ASYNC, N_SCROLL_TO, N_SCROLL_POSITION, N_LOAD_IMAGE, N_KEEP_IMAGE, N_IMAGE_CLEAN, N_SET_CANVAS,
    N_ELEMENT_SCROLL, N_SCROLL_ELEMENT, N_SCROLLED_WITHIN, N_SCROLL_INTO_VIEW, N_VISIBLE_BOX, N_WHEEL_LISTENED, N_SET_LAYER, N_ANIMATE,
    N_MSE_SUPPORTED, N_MSE_OPEN, N_MSE_ADD, N_MSE_APPEND, N_MSE_REMOVE, N_MSE_ABORT, N_MSE_DURATION, N_MSE_END, N_MSE_BUFFERED,
    N_HISTORY_PUSH, N_HISTORY_BACK, N_HOST_MESSAGE, N_SET_VALUE, N_SET_CARET, N_CARET_AT, N_ELEMENT_AT, N_SHOW_MESSAGE, N_SET_FOCUS, N_OPEN_SELECT, N_STORAGE,
    N_CLONE, N_CLASS_ID, N_WINDOW_POST, N_BROADCAST, N_PORT_NEW, N_PORT_POST, N_PORT_START, N_PORT_CLOSE, N_PORT_MOVE, N_PORT_TAKE, N_WORKER_START, N_WORKER_POST, N_WORKER_END, N_WORKER_REPLY, N_IMPORT_SCRIPT,
    N_SOCKET_OPEN, N_SOCKET_SEND, N_SOCKET_CLOSE, N_SOCKET_BUFFERED, N_STREAM, N_STREAM_END, N_ZONE_TIME, N_LOCAL_ZONE, N_IMAGE_CHOSEN, N_SLOT_HOSTS, N_MEMORY, N_SHEET_TEXT
};

// structuredClone and messages: a value written out in one context and read back in another (or the same),
// so typed arrays, ArrayBuffers, Maps, Dates and shared references survive, as in browsers. Functions and
// other uncloneable values throw. A message is written when posted and read when delivered.
using Clone = std::shared_ptr<std::vector<uint8_t>>;
// All the memory of the device, in bytes.
int64_t device_memory() {
    static const int64_t all = std::max<int64_t>(int64_t{sysconf(_SC_PHYS_PAGES)} * sysconf(_SC_PAGESIZE), 256 << 20);
    return all;
}
Clone write_clone(JSContext *ctx, JSValueConst v) {
    size_t n = 0;
    uint8_t *buf = JS_WriteObject(ctx, &n, v, JS_WRITE_OBJ_REFERENCE | JS_WRITE_OBJ_SAB);
    if (buf == nullptr) return nullptr;
    auto out = std::make_shared<std::vector<uint8_t>>(buf, buf + n);
    js_free(ctx, buf);
    return out;
}
JSValue read_clone(JSContext *ctx, const Clone &c) {
    return JS_ReadObject(ctx, c->data(), c->size(), JS_READ_OBJ_REFERENCE | JS_READ_OBJ_SAB);
}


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
    JS_FreeValue(ctx, JS_GetException(ctx));  // not an ArrayBuffer: nothing may stay pending for the script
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
    JSValue body = JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(r.body.data()), r.body.size());
    const bool held = !JS_IsException(body);  // no memory for it: the request failed
    if (!held) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        body = JS_NULL;
    }
    JS_SetPropertyStr(ctx, o, "status", JS_NewInt32(ctx, held ? static_cast<int32_t>(r.status) : 0));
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
    JS_SetPropertyStr(ctx, o, "body", body);
    JS_SetPropertyStr(ctx, o, "error", !held ? JS_NewString(ctx, "out of memory") : r.error.empty() ? JS_NULL : JS_NewStringLen(ctx, r.error.data(), r.error.size()));
    return o;
}

// What a page reaches through its window without having defined it: window[0] (its iframes, in order),
// the iframe of a name, the element of an id. Last in the window's prototype chain, so anything else wins.
// NodeList and HTMLCollection (the prelude's listOf and liveOf): nodes in an array out of scripts' sight, for a
// live one what make() gave when the tree was at `version`.
struct List {
    Browser::Impl *browser = nullptr;
    JSValue items = JS_UNDEFINED, make = JS_UNDEFINED;
    uint64_t version = ~0ull;
    uint32_t count = 0;
    bool named = false;  // nodes also by their id and name
};

bool list_fresh(JSContext *ctx, List *l) {
    if (JS_IsUndefined(l->make) || l->version == l->browser->tree_version) return true;
    l->version = l->browser->tree_version;
    JSValue items = JS_Call(ctx, l->make, JS_UNDEFINED, 0, nullptr);
    if (JS_IsException(items)) return false;
    JS_FreeValue(ctx, l->items);
    l->items = items;
    int64_t n = 0;
    if (JS_GetLength(ctx, items, &n) < 0) return false;
    l->count = static_cast<uint32_t>(n);
    return true;
}

JSClassID list_class = 0;

int list_property(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst obj, JSAtom prop) {
    auto *l = static_cast<List *>(JS_GetOpaque(obj, list_class));
    if (l == nullptr) return 0;
    constexpr JSAtom kIndex = 1u << 31;  // JS_ATOM_TAG_INT
    JSValue found = JS_UNDEFINED;
    if ((prop & kIndex) != 0) {
        if (!list_fresh(ctx, l)) return -1;
        const uint32_t i = prop & ~kIndex;
        if (i >= l->count) return 0;
        if (desc != nullptr) found = JS_GetPropertyUint32(ctx, l->items, i);
    } else {
        if (!l->named) return 0;
        JSValue key = JS_AtomToValue(ctx, prop);
        const std::string name = JS_IsString(key) ? js_string(ctx, key) : std::string();
        JS_FreeValue(ctx, key);
        if (name.empty()) return 0;
        JSValue proto = JS_GetPrototype(ctx, obj);
        const int has = JS_HasProperty(ctx, proto, prop);
        JS_FreeValue(ctx, proto);
        if (has != 0) return has < 0 ? -1 : 0;
        if (!list_fresh(ctx, l)) return -1;
        bool is = false;
        for (uint32_t i = 0; i < l->count && !is; ++i) {
            JSValue v = JS_GetPropertyUint32(ctx, l->items, i);
            lxb_dom_node_t *n = node_of(l->browser, v);
            is = n != nullptr && n->type == LXB_DOM_NODE_TYPE_ELEMENT && (attr(n, "id") == name || attr(n, "name") == name);
            if (is) found = v;
            else JS_FreeValue(ctx, v);
        }
        if (!is) return 0;
    }
    if (desc != nullptr) {
        desc->flags = JS_PROP_CONFIGURABLE | ((prop & kIndex) != 0 ? JS_PROP_ENUMERABLE : 0);
        desc->getter = desc->setter = JS_UNDEFINED;
        desc->value = found;
    } else {
        JS_FreeValue(ctx, found);
    }
    return 1;
}

int list_names(JSContext *ctx, JSPropertyEnum **out, uint32_t *n, JSValueConst obj) {
    auto *l = static_cast<List *>(JS_GetOpaque(obj, list_class));
    *out = nullptr;
    *n = 0;
    if (l == nullptr) return 0;
    if (!list_fresh(ctx, l)) return -1;
    if (l->count == 0) return 0;
    *out = static_cast<JSPropertyEnum *>(js_malloc(ctx, sizeof(JSPropertyEnum) * l->count));
    if (*out == nullptr) return -1;
    for (uint32_t i = 0; i < l->count; ++i) (*out)[i] = {true, JS_NewAtomUInt32(ctx, i)};
    *n = l->count;
    return 0;
}

// list(prototype, named, nodes) or list(prototype, named, undefined, make)
JSValue new_list(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv) {
    if (argc < 3) return JS_ThrowTypeError(ctx, "list: what of?");
    JSValue obj = JS_NewObjectProtoClass(ctx, argv[0], list_class);
    if (JS_IsException(obj)) return obj;
    auto *l = new List;
    l->browser = static_cast<Frame *>(JS_GetContextOpaque(ctx))->browser;
    l->named = JS_ToBool(ctx, argv[1]) != 0;
    l->items = JS_DupValue(ctx, argv[2]);
    if (argc > 3) l->make = JS_DupValue(ctx, argv[3]);
    JS_SetOpaque(obj, l);
    int64_t n = 0;
    if (argc <= 3 && JS_GetLength(ctx, argv[2], &n) == 0) l->count = static_cast<uint32_t>(n);
    return obj;
}

JSValue list_length(JSContext *ctx, JSValueConst obj, int, JSValueConst *) {
    auto *l = static_cast<List *>(JS_GetOpaque(obj, list_class));
    if (l == nullptr) return JS_ThrowTypeError(ctx, "Illegal invocation");
    if (!list_fresh(ctx, l)) return JS_EXCEPTION;
    return JS_NewUint32(ctx, l->count);
}

int window_property(JSContext *ctx, JSPropertyDescriptor *desc, JSValueConst obj, JSAtom prop) {
    JSClassID id = 0;
    Frame *f = static_cast<Frame *>(JS_GetAnyOpaque(obj, &id));
    if (f == nullptr || f->doc == nullptr || f->ctx == nullptr || JS_IsUndefined(f->hooks)) return 0;
    JSValue key = JS_AtomToValue(ctx, prop);
    const bool number = JS_IsNumber(key);
    if (!number && !JS_IsString(key)) {
        JS_FreeValue(ctx, key);
        return 0;
    }
    const std::string name = js_string(ctx, key);
    JS_FreeValue(ctx, key);
    if (name.empty()) return 0;
    const bool index = name.find_first_not_of("0123456789") == std::string::npos && name.size() < 6;
    size_t left = index ? static_cast<size_t>(std::atoi(name.c_str())) : 0;
    lxb_dom_node_t *frame = nullptr, *element = nullptr;
    const size_t len = name.size();
    auto is = [&](lxb_dom_node_t *n, const char *attribute) {
        size_t vl = 0;
        const lxb_char_t *v = lxb_dom_element_get_attribute(lxb_dom_interface_element(n), reinterpret_cast<const lxb_char_t *>(attribute), std::strlen(attribute), &vl);
        return v != nullptr && vl == len && std::memcmp(v, name.data(), len) == 0;
    };
    lxb_dom_node_t *root = lxb_dom_interface_node(f->doc);
    for (lxb_dom_node_t *n = root; n != nullptr && frame == nullptr;) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT) {
            const bool iframe = n->local_name == LXB_TAG_IFRAME || n->local_name == LXB_TAG_FRAME;
            if (index) {
                if (iframe && left-- == 0) frame = n;
            } else if (iframe && is(n, "name")) {
                frame = n;
            } else if (element == nullptr) {
                const bool named = n->local_name == LXB_TAG_FORM || n->local_name == LXB_TAG_IMG || n->local_name == LXB_TAG_EMBED || n->local_name == LXB_TAG_OBJECT;
                if (is(n, "id") || (named && is(n, "name"))) element = n;
            }
        }
        if (n->first_child != nullptr) {
            n = n->first_child;
        } else {
            while (n != nullptr && n != root && n->next == nullptr) n = n->parent;
            n = n == nullptr || n == root ? nullptr : n->next;
        }
    }
    if (frame == nullptr && element == nullptr) return 0;
    if (desc != nullptr) {
        desc->flags = JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE;
        desc->getter = desc->setter = JS_UNDEFINED;
        desc->value = frame != nullptr ? f->browser->window_of(f, f->browser->child_frame(f, frame)) : f->browser->wrap(f, element);
    }
    return 1;
}

JSValue native(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int magic) {
    Frame *f = frame_of_ctx(ctx);
    Browser::Impl *b = f->browser;
    auto arg = [&](int i) { return i < argc ? js_string(ctx, argv[i]) : std::string(); };
    if (f->ctx == nullptr) return JS_UNDEFINED;  // kept by another document, after its own is gone
    switch (magic) {
        case N_ZONE_TIME: {  // (zone, Unix time): [seconds east of UTC, its short name, summer time], or null
            int64_t at = 0;
            if (argc > 1) JS_ToInt64(ctx, &at, argv[1]);
            ZoneTime z;
            if (!zone_time(arg(0), at, &z)) return JS_NULL;
            JSValue a = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, a, 0, JS_NewInt32(ctx, z.offset));
            JS_SetPropertyUint32(ctx, a, 1, JS_NewStringLen(ctx, z.name.data(), z.name.size()));
            JS_SetPropertyUint32(ctx, a, 2, JS_NewBool(ctx, z.summer));
            return a;
        }
        case N_SLOT_HOSTS: {  // the hosts whose slots are to be looked at
            JSValue a = JS_NewArray(ctx);
            uint32_t i = 0;
            for (lxb_dom_node_t *n : std::exchange(f->slot_hosts, {})) JS_SetPropertyUint32(ctx, a, i++, b->wrap(f, n));
            return a;
        }
        case N_IMAGE_CHOSEN: {  // (<img>, address, density): what it shows, when that is not simply its src
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            if (n == nullptr) return JS_UNDEFINED;
            Frame *of = frame_of_node(n);
            if (of == nullptr) of = f;
            double density = 1;
            if (argc > 2) JS_ToFloat64(ctx, &density, argv[2]);
            const std::string url = arg(1);
            const auto old = of->chosen_images.find(n);
            if (std::fabs(density - 1) < 1e-6 && (url.empty() || url == of->resolve(attr(n, "src")))) {
                if (old == of->chosen_images.end()) return JS_UNDEFINED;
                of->chosen_images.erase(old);
            } else {
                if (old != of->chosen_images.end() && old->second.first == url && old->second.second == density) return JS_UNDEFINED;
                of->chosen_images[n] = {url, density};
            }
            if (is_connected(n)) b->attr_changed(of, n, "src");
            return JS_UNDEFINED;
        }
        case N_SHEET_TEXT: {  // (address): a linked style sheet's text, null when it is not there; (address, text): changes it
            if (!b->sheet_text || argc < 1) return JS_NULL;
            const std::string url = arg(0);
            bool ok = false;
            if (!b->want_sheet(f, url, &ok) || !ok) return JS_NULL;
            const std::string to = argc > 1 ? arg(1) : std::string();
            const std::string text = b->sheet_text(url, argc > 1 ? &to : nullptr);
            return JS_NewStringLen(ctx, text.data(), text.size());
        }
        case N_MEMORY: return JS_NewInt64(ctx, argc > 0 && JS_ToBool(ctx, argv[0]) > 0 ? static_cast<int64_t>(b->opt.memory_limit) : device_memory());  // (of scripts): bytes
        case N_LOCAL_ZONE: {
            const std::string z = local_zone();
            return JS_NewStringLen(ctx, z.data(), z.size());
        }
        case N_STREAM_END: {  // (number): nothing more of it is wanted
            int32_t id = 0;
            if (argc > 0) JS_ToInt32(ctx, &id, argv[0]);
            if (const auto it = f->streams.find(id); it != f->streams.end()) {
                it->second.stream->cancel = true;
                f->streams.erase(it);
            }
            return JS_UNDEFINED;
        }
        case N_REQUEST:
        case N_STREAM:
        case N_REQUEST_SYNC: {
            // (method, url, headers, body, kind[, callback[, cache mode]]). stream: gives its number; the callback gets
            // (answer or null, bytes or null, whether that was all, error or null) as often as something came
            HttpRequest req;
            req.method = arg(0);
            for (char &c : req.method) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
            req.url = f->resolve(arg(1));
            req.headers = header_list(ctx, argc > 2 ? argv[2] : JS_UNDEFINED);
            req.body = argc > 3 ? bytes_of(ctx, argv[3]) : std::string();
            const RequestKind kind = kind_from(arg(4));
            if (argc > 6) {  // fetch()'s cache option
                static const std::map<std::string, CacheMode> modes{{"no-store", CacheMode::NoStore}, {"reload", CacheMode::Reload}, {"no-cache", CacheMode::NoCache},
                                                                    {"force-cache", CacheMode::ForceCache}, {"only-if-cached", CacheMode::OnlyIfCached}};
                if (const auto m = modes.find(arg(6)); m != modes.end()) req.cache = m->second;
            }
            // Referer and Origin, as the page's requests would carry them.
            bool has_referer = false;
            for (const auto &[k, v] : req.headers) {
                std::string lk = k;
                for (char &c : lk) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (lk == "referer") has_referer = true;
            }
            if (!has_referer && !f->referrer().empty()) req.headers.emplace_back("Referer", f->referrer());
            if (magic == N_REQUEST_SYNC) {
                if (req.url.empty()) return JS_ThrowTypeError(ctx, "invalid URL");
                return response_object(ctx, b->fetch(f, kind, req));
            }
            if (argc < 6 || !JS_IsFunction(ctx, argv[5])) return JS_ThrowTypeError(ctx, "request: no callback");
            auto cb = std::make_shared<Held>(ctx, argv[5]);
            if (magic == N_STREAM) return JS_NewInt32(ctx, b->start_stream(f, kind, std::move(req), cb));
            auto deliver = [b, f, cb](HttpResponse &r) {
                JSValue o = response_object(f->ctx, r);
                JSValue ret = JS_Call(f->ctx, cb->v, JS_UNDEFINED, 1, &o);
                if (JS_IsException(ret)) b->report_exception(f);
                JS_FreeValue(f->ctx, ret);
                JS_FreeValue(f->ctx, o);
            };
            if (req.url.empty()) {
                b->post(f, [deliver] {
                    HttpResponse r;
                    r.error = "invalid URL";
                    deliver(r);
                });
            } else {
                b->fetch_async(f, kind, req, deliver);
            }
            return JS_UNDEFINED;
        }
        case N_LOAD_IMAGE: {  // (url, callback(ok, width, height)): an <img> loads its image
            if (argc < 2 || !JS_IsFunction(ctx, argv[1])) return JS_ThrowTypeError(ctx, "loadImage: no callback");
            const std::string url = f->resolve(arg(0));
            auto cb = std::make_shared<Held>(ctx, argv[1]);
            auto deliver = [b, f, cb](bool ok, int w, int h) {
                JSValue args[3] = {JS_NewBool(f->ctx, ok), JS_NewInt32(f->ctx, w), JS_NewInt32(f->ctx, h)};
                JSValue ret = JS_Call(f->ctx, cb->v, JS_UNDEFINED, 3, args);
                if (JS_IsException(ret)) b->report_exception(f);
                JS_FreeValue(f->ctx, ret);
                b->run_jobs();
            };
            if (url.rfind("data:", 0) == 0) {
                const std::string bytes = data_url_bytes(url);
                int w = 0, h = 0;
                const bool known = image_dimensions(bytes, &w, &h);
                b->post(f, [deliver, ok = !bytes.empty(), known, w, h] { deliver(ok, known ? w : 0, known ? h : 0); });
            } else if (url.rfind("http", 0) != 0 && !b->image_loads.count(url)) {
                b->post(f, [deliver] { deliver(false, 0, 0); });  // blob: and others: not loaded
            } else if (!b->opt.load_images && url.rfind("http", 0) == 0) {
                const bool allowed = b->allow(f, RequestKind::Image, "GET", url);  // reported, not made
                b->post(f, [deliver, allowed] { deliver(allowed, 0, 0); });
            } else {
                b->image_bytes(f, url, [deliver](std::shared_ptr<const std::string> bytes) {
                    int w = 0, h = 0;
                    const bool known = bytes && image_dimensions(*bytes, &w, &h);
                    deliver(bytes != nullptr, known ? w : 0, known ? h : 0);
                });
            }
            return JS_UNDEFINED;
        }
        case N_KEEP_IMAGE: {  // (url, bytes): what a blob: URL stands for, for its <img>
            size_t offset = 0, size = 0, each = 0, whole = 0;
            JSValue buffer = argc > 1 ? JS_GetTypedArrayBuffer(ctx, argv[1], &offset, &size, &each) : JS_EXCEPTION;
            if (JS_IsException(buffer)) return JS_EXCEPTION;
            const uint8_t *data = JS_GetArrayBuffer(ctx, &whole, buffer);
            JS_FreeValue(ctx, buffer);
            if (data != nullptr && offset + size <= whole) b->keep_image(arg(0), std::string(reinterpret_cast<const char *>(data) + offset, size), frame_origin(f));
            return JS_UNDEFINED;
        }
        case N_IMAGE_CLEAN: {  // (url, asked with CORS): whether scripts may read its pixels
            const std::string url = arg(0);
            if (url.rfind("data:", 0) == 0) return JS_TRUE;
            const auto it = b->image_loads.find(url);
            if (it == b->image_loads.end() || !it->second.done) return JS_FALSE;
            const std::string own = frame_origin(f);
            const auto &e = it->second;
            if (own != "null" && (url.rfind("blob:", 0) == 0 || url_origin(url) == own) && e.origin == own) return JS_TRUE;
            return JS_NewBool(ctx, argc > 1 && JS_ToBool(ctx, argv[1]) > 0 && (e.shared_with == "*" || e.shared_with == own));
        }
        case N_SET_CANVAS: {  // (element, context): what it shows
            lxb_dom_node_t *n = argc > 1 ? node_of(b, argv[0]) : nullptr;
            const auto shown = argc > 1 ? canvas_of(argv[1]) : nullptr;
            if (n != nullptr && shown) f->canvases[n] = shown;
            return JS_UNDEFINED;
        }
        // --- MediaSource (MediaHost::mse_*): the element's buffers, by index -------------------------
        case N_MSE_SUPPORTED:  // (mime)
            return JS_NewBool(ctx, b->opt.media && b->opt.media->mse_supported(arg(0)));
        case N_MSE_OPEN: {  // (element): it plays a MediaSource now
            if (!b->opt.media || argc < 1) return JS_FALSE;
            lxb_dom_node_t *n = node_of(b, argv[0]);
            if (n == nullptr) return JS_FALSE;
            const int id = b->media_id(f, n);
            b->mse[id].clear();
            b->media[id].state = {};
            b->media[id].state.phase = MediaState::Phase::Opening;
            b->opt.media->mse_open(id, tag_name(n) == "video", has_attr(n, "autoplay"));
            return JS_TRUE;
        }
        case N_MSE_ADD:
        case N_MSE_APPEND:
        case N_MSE_REMOVE:
        case N_MSE_ABORT:
        case N_MSE_DURATION:
        case N_MSE_END: {
            if (!b->opt.media || argc < 1) return JS_UNDEFINED;
            lxb_dom_node_t *n = node_of(b, argv[0]);
            if (n == nullptr) return JS_UNDEFINED;
            const int id = b->media_id(f, n);
            auto &buffers = b->mse[id];
            double x = 0, y = 0;
            if (magic == N_MSE_DURATION || magic == N_MSE_END) {
                if (argc > 1) JS_ToFloat64(ctx, &x, argv[1]);
                if (magic == N_MSE_DURATION) b->opt.media->mse_duration(id, x);
                else b->opt.media->mse_end(id, JS_ToBool(ctx, argv[1]));
                return JS_UNDEFINED;
            }
            if (magic == N_MSE_ADD) {  // (element, mime): the buffer's index
                const std::string mime = arg(1);
                std::string lower = mime;
                for (char &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                const bool webm = lower.find("webm") != std::string::npos;
                // Chrome's limits: 150 MB of video, 12 MB of audio.
                const size_t quota = lower.rfind("audio", 0) == 0 ? (12u << 20) : (150u << 20);
                buffers.emplace_back(webm, quota);
                b->opt.media->mse_add_buffer(id, static_cast<int>(buffers.size()) - 1, mime);
                return JS_NewInt32(ctx, static_cast<int>(buffers.size()) - 1);
            }
            int32_t index = -1;
            if (argc > 1) JS_ToInt32(ctx, &index, argv[1]);
            if (index < 0 || static_cast<size_t>(index) >= buffers.size()) return JS_ThrowRangeError(ctx, "no such SourceBuffer");
            Browser::Impl::MseBuffer &buf = buffers[static_cast<size_t>(index)];
            if (magic == N_MSE_ABORT) {
                buf.parser.reset();
                return JS_UNDEFINED;
            }
            if (magic == N_MSE_APPEND) {  // (element, index, bytes, timestampOffset): "" or an error ("quota", or why it failed)
                const std::string data = argc > 2 ? bytes_of(ctx, argv[2]) : std::string();
                double offset = 0;
                if (argc > 3) JS_ToFloat64(ctx, &offset, argv[3]);
                buf.parser.set_offset(offset);
                if (buf.info.bytes + data.size() > buf.quota) return JS_NewString(ctx, "quota");
                std::vector<std::shared_ptr<MseSegment>> segments;
                std::string error;
                const bool ok = buf.parser.feed(data, &segments, &error);
                for (auto &s : segments) {
                    if (!s->init) buf.info.add(s->start, s->end, s->bytes.size());
                    b->opt.media->mse_append(id, index, std::move(s));
                }
                return JS_NewString(ctx, ok ? "" : error.c_str());
            }
            // N_MSE_REMOVE (element, index, start, end)
            if (argc > 2) JS_ToFloat64(ctx, &x, argv[2]);
            if (argc > 3) JS_ToFloat64(ctx, &y, argv[3]);
            buf.info.remove(x, y);
            b->opt.media->mse_remove(id, index, x, y);
            return JS_UNDEFINED;
        }
        case N_MSE_BUFFERED: {  // (element, index): [[start, end], ...]
            JSValue a = JS_NewArray(ctx);
            if (argc < 2) return a;
            lxb_dom_node_t *n = node_of(b, argv[0]);
            if (n == nullptr) return a;
            auto it = b->mse.find(b->media_id(f, n));
            int32_t index = -1;
            JS_ToInt32(ctx, &index, argv[1]);
            if (it == b->mse.end() || index < 0 || static_cast<size_t>(index) >= it->second.size()) return a;
            uint32_t i = 0;
            for (const auto &[s, e] : it->second[static_cast<size_t>(index)].info.ranges()) {
                JSValue r = JS_NewArray(ctx);
                JS_SetPropertyUint32(ctx, r, 0, JS_NewFloat64(ctx, s));
                JS_SetPropertyUint32(ctx, r, 1, JS_NewFloat64(ctx, e));
                JS_SetPropertyUint32(ctx, a, i++, r);
            }
            return a;
        }
        case N_SET_TIMER: {  // (fn, ms, repeat, args)
            if (argc < 1) return JS_NewInt32(ctx, 0);
            double ms = 0;
            if (argc > 1) JS_ToFloat64(ctx, &ms, argv[1]);
            if (!(ms >= 0)) ms = 0;
            ms = std::min(ms, 2147483647.0);
            const bool repeat = argc > 2 && JS_ToBool(ctx, argv[2]);
            // One that a timer sets whose own was set by one, and so on: four milliseconds at least, as browsers do it.
            const int depth = b->timer_depth + 1;
            if (depth > 5) ms = std::max(ms, 4.0);
            const int id = b->next_timer++;
            b->timers[id] = Timer{f, f->generation, JS_DupValue(ctx, argv[0]),
                                  argc > 3 ? JS_DupValue(ctx, argv[3]) : JS_NewArray(ctx),
                                  b->now_ms() + static_cast<int64_t>(ms), repeat ? std::max(1, static_cast<int>(ms)) : -1, depth};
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
        case N_SOCKET_OPEN: {  // (url, protocols, origin, callback(event, ...)): its number, or 0 when refused
            if (argc < 4 || !JS_IsFunction(ctx, argv[3])) return JS_ThrowTypeError(ctx, "socketOpen: no callback");
            return JS_NewInt32(ctx, b->open_socket(f, {arg(0), arg(1), arg(2), b->opt.user_agent, &b->jar}, std::make_shared<Held>(ctx, argv[3])));
        }
        case N_SOCKET_SEND:
        case N_SOCKET_CLOSE:
        case N_SOCKET_BUFFERED: {
            int32_t id = 0, code = 0;
            if (argc > 0) JS_ToInt32(ctx, &id, argv[0]);
            const auto it = f->sockets.find(id);
            if (it == f->sockets.end()) return JS_NewInt32(ctx, 0);
            if (magic == N_SOCKET_SEND) {
                if (argc > 1) it->second->send(JS_IsString(argv[1]), bytes_of(ctx, argv[1]));
            } else if (magic == N_SOCKET_CLOSE) {
                if (argc > 1) JS_ToInt32(ctx, &code, argv[1]);
                it->second->close(code, arg(2));
            }
            return JS_NewFloat64(ctx, static_cast<double>(it->second->buffered()));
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
        case N_FRAME_MS: return JS_NewFloat64(ctx, b->frame_ms);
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
            const std::string r = f->parent != nullptr ? f->parent->referrer() : std::string();
            return JS_NewStringLen(ctx, r.data(), r.size());
        }
        case N_NAVIGATE: {
            const std::string url = f->resolve(arg(0));
            if (url.empty()) return JS_ThrowTypeError(ctx, "invalid URL");
            if (url.rfind("javascript:", 0) == 0) return JS_UNDEFINED;
            // (..., where): another frame than this: an <iframe>, "_top", "_parent", or the name of one elsewhere.
            const std::string origin = url_origin(f->url);
            if (argc >= 5 && !JS_IsUndefined(argv[4])) {
                Frame *to = f;
                if (lxb_dom_node_t *n = node_of(b, argv[4])) {
                    Frame *of = frame_of_node(n);
                    to = of != nullptr ? b->child_frame(of, n) : nullptr;
                    if (to == nullptr) return JS_UNDEFINED;  // (it left the page, or there are too many)
                } else {
                    const std::string where = arg(4);
                    if (where == "_top") to = b->main;
                    else if (where == "_parent") to = f->parent != nullptr ? f->parent : f;
                    else
                        for (const auto &one : b->frames)
                            if (one->element != nullptr && one->doc != nullptr && attr(one->element, "name") == where) to = one.get();
                }
                f = to;
            }
            if (f == b->main && b->interactive) {
                if (b->opt.on_navigation && !b->opt.on_navigation(url)) return JS_UNDEFINED;
                b->leave_for_new();
            }
            std::shared_ptr<const Browser::Impl::FormPost> post;
            if (argc >= 4 && arg(1) == "POST") post = std::make_shared<const Browser::Impl::FormPost>(Browser::Impl::FormPost{arg(2), arg(3)});
            b->navigate(f, url, std::move(post), nullptr, origin);
            return JS_UNDEFINED;
        }
        case N_RELOAD:
            b->reload(f);
            return JS_UNDEFINED;
        case N_HISTORY_PUSH: {
            // pushState / replaceState / a #fragment: the document's URL changes, the document stays.
            // Same origin only, as in browsers.
            const std::string url = f->resolve(arg(0));
            if (url.empty()) return JS_ThrowTypeError(ctx, "invalid URL");
            if (url_origin(url) != url_origin(f->url)) return JS_ThrowTypeError(ctx, "SecurityError: not the document's origin");
            const bool replace = argc > 1 && JS_ToBool(ctx, argv[1]);
            if (!replace && f == b->main && b->interactive) b->leave_for_new();
            if (f->base_url == f->url) f->base_url = url;
            f->url = url;
            b->url_changed(f);
            return JS_UNDEFINED;
        }
        case N_HISTORY_BACK:
            // historyBack(forward): history.back() and forward(), as the host's, after the script returns.
            if (f == b->main && b->interactive) b->post(f, [b, on = argc > 0 && JS_ToBool(ctx, argv[0]) > 0] { on ? b->go_forward() : b->go_back(); });
            return JS_UNDEFINED;
        case N_SET_VALUE: {
            // A form control's value changed (typed or set): the renderer draws it.
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            if (n == nullptr) return JS_UNDEFINED;
            f->values[n] = arg(1);
            b->node_changed(f, n);
            return JS_UNDEFINED;
        }
        case N_SET_CARET: {  // (field, from, to): UTF-16 units
            lxb_dom_node_t *n = argc > 2 ? node_of(b, argv[0]) : nullptr;
            uint32_t from = 0, to = 0;
            if (n == nullptr || JS_ToUint32(ctx, &from, argv[1]) != 0 || JS_ToUint32(ctx, &to, argv[2]) != 0) return JS_UNDEFINED;
            auto [it, fresh] = f->carets.try_emplace(n, from, to);
            if (!fresh && it->second == std::pair(from, to)) return JS_UNDEFINED;
            it->second = {from, to};
            if (f->focused == n) b->node_changed(f, n);
            return JS_UNDEFINED;
        }
        case N_CARET_AT: {  // (field, x, y)
            lxb_dom_node_t *n = argc > 2 ? node_of(b, argv[0]) : nullptr;
            double x = 0, y = 0;
            if (n == nullptr || !b->caret_at || JS_ToFloat64(ctx, &x, argv[1]) != 0 || JS_ToFloat64(ctx, &y, argv[2]) != 0) return JS_NewInt32(ctx, -1);
            return JS_NewInt32(ctx, b->caret_at(f, n, x, y));
        }
        case N_ELEMENT_AT: {  // (x, y)
            double x = 0, y = 0;
            if (argc < 2 || !b->element_at || JS_ToFloat64(ctx, &x, argv[0]) != 0 || JS_ToFloat64(ctx, &y, argv[1]) != 0) return JS_NULL;
            lxb_dom_node_t *n = b->element_at(f, x, y);
            while (n != nullptr && n->type != LXB_DOM_NODE_TYPE_ELEMENT) n = n->parent;
            return n != nullptr ? b->wrap(f, n) : JS_NULL;
        }
        case N_SHOW_MESSAGE: {  // (control, text)
            lxb_dom_node_t *n = argc > 1 ? node_of(b, argv[0]) : nullptr;
            if (n != nullptr && b->show_message) b->show_message(f, n, arg(1));
            return JS_UNDEFINED;
        }
        case N_OPEN_SELECT: {
            // openSelect(select, multiple, rows): rows are [label, index, disabled, selected, grouped].
            // False: nothing shows lists here (headless).
            lxb_dom_node_t *n = argc > 2 ? node_of(b, argv[0]) : nullptr;
            if (n == nullptr || !b->open_select) return JS_FALSE;
            std::vector<Browser::Impl::ListRow> rows;
            int64_t count = 0;
            JS_GetLength(ctx, argv[2], &count);
            for (int64_t i = 0; i < count; ++i) {
                JSValue r = JS_GetPropertyInt64(ctx, argv[2], i);
                auto flag = [&](uint32_t k) {
                    JSValue v = JS_GetPropertyUint32(ctx, r, k);
                    const bool on = JS_ToBool(ctx, v) > 0;
                    JS_FreeValue(ctx, v);
                    return on;
                };
                Browser::Impl::ListRow row;
                JSValue v = JS_GetPropertyUint32(ctx, r, 0);
                if (const char *s = JS_ToCString(ctx, v)) {
                    row.label = s;
                    JS_FreeCString(ctx, s);
                }
                JS_FreeValue(ctx, v);
                v = JS_GetPropertyUint32(ctx, r, 1);
                int32_t index = -1;
                JS_ToInt32(ctx, &index, v);
                JS_FreeValue(ctx, v);
                row.index = index;
                row.disabled = flag(2);
                row.selected = flag(3);
                row.grouped = flag(4);
                JS_FreeValue(ctx, r);
                rows.push_back(std::move(row));
            }
            b->open_select(f, n, JS_ToBool(ctx, argv[1]) > 0, std::move(rows));
            return JS_TRUE;
        }
        case N_SET_FOCUS: {
            // The focused element (null: none); both are drawn again (caret, focus ring).
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            if (n == f->focused) return JS_UNDEFINED;
            const auto drawn = [&](lxb_dom_node_t *e) {  // what draws itself differently with the focus: a caret, a player's controls
                static const std::set<std::string> kinds{"input", "textarea", "select", "video", "audio"};
                if (e != nullptr && kinds.count(tag_name(e))) b->node_changed(f, e);
            };
            drawn(f->focused);
            f->focused = n;
            drawn(n);
            ++b->focus_version;
            return JS_UNDEFINED;
        }
        case N_STORAGE: {
            // storage(op, local, key, value): 0 get (null if none), 1 set (false: over the quota),
            // 2 remove, 3 clear, 4 keys.
            int32_t op = 0;
            if (argc > 0) JS_ToInt32(ctx, &op, argv[0]);
            const bool local = argc > 1 && JS_ToBool(ctx, argv[1]);
            Browser::Impl::StorageArea &a = b->storage_area(f, local);
            const std::string key = arg(2);
            switch (op) {
                case 0: {
                    auto it = a.items.find(key);
                    return it == a.items.end() ? JS_NULL : JS_NewStringLen(ctx, it->second.data(), it->second.size());
                }
                case 1: {
                    const std::string v = arg(3);
                    auto it = a.items.find(key);
                    const size_t old = it == a.items.end() ? 0 : key.size() + it->second.size();
                    if (a.bytes - old + key.size() + v.size() > kStorageQuota) return JS_FALSE;
                    if (it != a.items.end() && it->second == v) return JS_TRUE;
                    a.bytes = a.bytes - old + key.size() + v.size();
                    a.items[key] = v;
                    a.dirty = true;
                    return JS_TRUE;
                }
                case 2: {
                    auto it = a.items.find(key);
                    if (it != a.items.end()) {
                        a.bytes -= key.size() + it->second.size();
                        a.items.erase(it);
                        a.dirty = true;
                    }
                    return JS_UNDEFINED;
                }
                case 3:
                    if (!a.items.empty()) a.dirty = true;
                    a.items.clear();
                    a.bytes = 0;
                    return JS_UNDEFINED;
                default: {
                    JSValue arr = JS_NewArray(ctx);
                    uint32_t i = 0;
                    for (const auto &[k, v] : a.items) {
                        (void)v;
                        JS_SetPropertyUint32(ctx, arr, i++, JS_NewStringLen(ctx, k.data(), k.size()));
                    }
                    return arr;
                }
            }
        }
        case N_HOST_MESSAGE:
            if (f == b->main && b->opt.on_host_message) b->opt.on_host_message(arg(0));
            return JS_UNDEFINED;
        case N_FRAME_WINDOW: {
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            Frame *of = frame_of_node(n);
            return of != nullptr ? b->window_of(f, b->child_frame(of, n)) : JS_NULL;
        }
        case N_WINDOW_AT:             // (frame id): the window it has now, or null
        case N_WINDOW_SAME_ORIGIN: {  // (frame id): whether this frame may use it
            int32_t id = -1;
            if (argc < 1 || JS_ToInt32(ctx, &id, argv[0]) < 0 || id < 0 || id >= static_cast<int32_t>(b->frames.size())) return JS_NULL;
            Frame *t = b->frames[static_cast<size_t>(id)].get();
            if (magic == N_WINDOW_SAME_ORIGIN) return JS_NewBool(ctx, same_origin(f, t));
            return t->ctx != nullptr ? JS_GetGlobalObject(t->ctx) : JS_NULL;
        }
        case N_WINDOW_VIEW: {  // (value): a window as this frame sees it; anything else as it is
            if (argc < 1) return JS_UNDEFINED;
            Frame *t = b->seen_window(argv[0]);
            return t != nullptr ? b->window_of(f, t) : JS_DupValue(ctx, argv[0]);
        }
        case N_REAL_WINDOW: {  // (value): the window itself for a view of one; anything else as it is
            if (argc < 1) return JS_UNDEFINED;
            Frame *t = b->seen_window(argv[0]);
            return t != nullptr && t->ctx != nullptr ? JS_GetGlobalObject(t->ctx) : JS_DupValue(ctx, argv[0]);
        }
        case N_WINDOW_PROPERTIES: {  // (prototype): window[0], window.<id or name>
            JSValue o = JS_NewObjectProtoClass(ctx, argc > 0 ? argv[0] : JS_NULL, b->window_class);
            if (!JS_IsException(o)) {
                JS_SetOpaque(o, f);
                JS_FreeValue(ctx, f->window_properties);
                f->window_properties = JS_DupValue(ctx, o);
            }
            return o;
        }
        case N_ORIGIN: {  // () this document's; (true) that of the one whose code runs
            const std::string o = frame_origin(argc > 0 && b->active != nullptr ? b->active : f);
            return JS_NewStringLen(ctx, o.data(), o.size());
        }
        case N_OBSERVE_MUTATIONS:
            f->observed = argc > 0 && JS_ToBool(ctx, argv[0]);
            return JS_UNDEFINED;
        case N_PARENT:
            if (f->parent == nullptr && f != b->main) return JS_NULL;  // removed
            return b->window_of(f, f->parent != nullptr && f->parent->ctx != nullptr ? f->parent : f);
        case N_TOP: {
            Frame *t = f;
            while (t->parent != nullptr && t->parent->ctx != nullptr) t = t->parent;
            return t == f && f != b->main ? JS_NULL : b->window_of(f, t);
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
        case N_CLONE: {
            if (argc < 1) return JS_UNDEFINED;
            Clone c = write_clone(ctx, argv[0]);
            return c ? read_clone(ctx, c) : JS_EXCEPTION;
        }
        case N_CLASS_ID:  // (value): its class, told apart from others by the prelude's samples
            return JS_NewInt32(ctx, argc > 0 && JS_IsObject(argv[0]) ? static_cast<int>(JS_GetClassID(argv[0])) : 0);
        case N_WINDOW_POST: {  // (frame id, data, target origin): postMessage to that frame's window
            int32_t id = -1;
            if (argc < 3 || JS_ToInt32(ctx, &id, argv[0]) < 0 || id < 0 || id >= static_cast<int32_t>(b->frames.size())) return JS_UNDEFINED;
            Clone c = write_clone(ctx, argv[1]);
            if (!c) return JS_EXCEPTION;
            Frame *t = b->frames[static_cast<size_t>(id)].get();
            const std::string wanted = arg(2), origin = frame_origin(f);
            b->post(t, [b, t, f, c, wanted, origin] {
                const std::string own = frame_origin(t);
                if (wanted != "*" && (wanted != own || own == "null")) {
                    if (b->opt.on_console) b->opt.on_console("error", "Failed to execute 'postMessage' on 'DOMWindow': The target origin provided ('" + wanted + "') does not match the recipient window's origin ('" + own + "').");
                    return;
                }
                JSValue v = read_clone(t->ctx, c);
                if (JS_IsException(v)) return b->report_exception(t);
                JSValue a = JS_NewArray(t->ctx);
                JS_SetPropertyUint32(t->ctx, a, 0, v);
                JS_SetPropertyUint32(t->ctx, a, 1, JS_NewStringLen(t->ctx, origin.data(), origin.size()));
                JS_SetPropertyUint32(t->ctx, a, 2, f->ctx != nullptr ? b->window_of(t, f) : JS_NULL);
                b->call_hook(t, "windowMessage", a);
                JS_FreeValue(t->ctx, a);
            });
            return JS_UNDEFINED;
        }
        case N_BROADCAST: {  // (channel name, data, sender): to the BroadcastChannels of the origin's documents
            if (argc < 3) return JS_UNDEFINED;
            Clone c = write_clone(ctx, argv[1]);
            if (!c) return JS_EXCEPTION;
            const std::string name = arg(0), origin = frame_origin(f);
            int32_t sender = 0;
            JS_ToInt32(ctx, &sender, argv[2]);
            for (const auto &to : b->frames) {
                Frame *t = to.get();
                if (t->ctx == nullptr || !same_origin(f, t)) continue;
                b->post(t, [b, t, c, name, origin, sender = t == f ? sender : 0] {
                    JSValue v = read_clone(t->ctx, c);
                    if (JS_IsException(v)) return b->report_exception(t);
                    JSValue a = JS_NewArray(t->ctx);
                    JS_SetPropertyUint32(t->ctx, a, 0, JS_NewStringLen(t->ctx, name.data(), name.size()));
                    JS_SetPropertyUint32(t->ctx, a, 1, v);
                    JS_SetPropertyUint32(t->ctx, a, 2, JS_NewStringLen(t->ctx, origin.data(), origin.size()));
                    JS_SetPropertyUint32(t->ctx, a, 3, JS_NewInt32(t->ctx, sender));
                    b->call_hook(t, "broadcast", a);
                    JS_FreeValue(t->ctx, a);
                });
            }
            return JS_UNDEFINED;
        }
        case N_PORT_NEW: {  // (): a pair; the first one's number, the other's is the next
            const int one = b->next_port;
            b->next_port += 2;
            b->ports[one] = {one + 1, f, false, {}};
            b->ports[one + 1] = {one, f, false, {}};
            return JS_NewInt32(ctx, one);
        }
        case N_PORT_POST: case N_PORT_START: case N_PORT_CLOSE: case N_PORT_MOVE: case N_PORT_TAKE: {
            int32_t id = 0;
            if (argc < 1 || JS_ToInt32(ctx, &id, argv[0]) < 0) return JS_UNDEFINED;
            const auto it = b->ports.find(id);
            if (it == b->ports.end()) return JS_UNDEFINED;
            Browser::Impl::Port &port = it->second;
            if (magic == N_PORT_POST) {  // (port, data): to its peer
                Clone c = argc > 1 ? write_clone(ctx, argv[1]) : nullptr;
                if (!c) return JS_EXCEPTION;
                const auto peer = b->ports.find(port.peer);
                if (peer == b->ports.end()) return JS_UNDEFINED;
                peer->second.queue.push_back(c);
                if (peer->second.started && peer->second.owner != nullptr) b->post(peer->second.owner, [b, id = port.peer] { b->deliver_port(id); });
            } else if (magic == N_PORT_START) {
                if (!port.started) {
                    port.started = true;
                    b->pump_port(id);
                }
            } else if (magic == N_PORT_CLOSE) {
                b->ports.erase(it);
            } else if (magic == N_PORT_MOVE) {  // on its way to another document
                port.owner = nullptr;
                port.started = false;
            } else {
                port.owner = f;
            }
            return JS_UNDEFINED;
        }
        case N_WORKER_START: {  // (url, code) -> id; the worker starts as a task
            auto w = std::make_unique<Frame>();
            Frame *wf = w.get();
            wf->browser = b;
            wf->parent = f;
            wf->worker = true;
            wf->worker_id = ++f->next_worker;
            f->workers[wf->worker_id] = wf;
            wf->id = static_cast<int>(b->frames.size());
            b->frames.push_back(std::move(w));
            const std::string url = arg(0), code = arg(1);
            b->post(f, [b, wf, url, code] { b->start_worker(wf, url, code); });
            return JS_NewInt32(ctx, wf->worker_id);
        }
        case N_WORKER_POST: {  // (id, data): to the worker's onmessage
            int32_t id = 0;
            if (argc < 2 || JS_ToInt32(ctx, &id, argv[0]) < 0) return JS_UNDEFINED;
            auto it = f->workers.find(id);
            if (it == f->workers.end()) return JS_UNDEFINED;
            Clone c = write_clone(ctx, argv[1]);
            if (!c) return JS_EXCEPTION;
            Frame *w = it->second;
            b->post(w, [b, w, c] {
                if (w->ctx == nullptr) return;
                JSValue v = read_clone(w->ctx, c);
                if (JS_IsException(v)) { b->report_exception(w); return; }
                b->call_hook(w, "workerMessage", v);
                JS_FreeValue(w->ctx, v);
            });
            return JS_UNDEFINED;
        }
        case N_WORKER_END: {  // (id) from the creator, or (-1) from the worker: close()
            int32_t id = -1;
            if (argc > 0) JS_ToInt32(ctx, &id, argv[0]);
            Frame *parent = id < 0 ? f->parent : f;
            if (id < 0) id = f->worker_id;
            if (parent == nullptr) return JS_UNDEFINED;
            b->post(nullptr, [b, parent, id] { b->end_worker(parent, id); });  // not from inside its own script
            return JS_UNDEFINED;
        }
        case N_WORKER_REPLY: {  // (data) from a worker: to its Worker object's onmessage
            if (!f->worker || f->parent == nullptr || argc < 1) return JS_UNDEFINED;
            Clone c = write_clone(ctx, argv[0]);
            if (!c) return JS_EXCEPTION;
            Frame *p = f->parent;
            const int id = f->worker_id;
            b->post(p, [b, p, id, c] {
                if (p->ctx == nullptr || !p->workers.count(id)) return;
                JSValue v = read_clone(p->ctx, c);
                if (JS_IsException(v)) { b->report_exception(p); return; }
                JSValue a = JS_NewArray(p->ctx);
                JS_SetPropertyUint32(p->ctx, a, 0, JS_NewInt32(p->ctx, id));
                JS_SetPropertyUint32(p->ctx, a, 1, v);
                b->call_hook(p, "workerReply", a);
                JS_FreeValue(p->ctx, a);
            });
            return JS_UNDEFINED;
        }
        case N_IMPORT_SCRIPT: {  // (url): importScripts, run now, in order
            const std::string url = f->resolve(arg(0));
            if (url.empty()) return JS_ThrowTypeError(ctx, "importScripts: invalid URL");
            HttpRequest req;
            req.url = url;
            if (!f->referrer().empty()) req.headers.emplace_back("Referer", f->referrer());
            HttpResponse r = b->fetch(f, RequestKind::Script, req);
            if (r.status < 200 || r.status >= 300) return JS_ThrowTypeError(ctx, "importScripts: could not load %s", url.c_str());
            return JS_Eval(ctx, r.body.data(), r.body.size(), url.c_str(), JS_EVAL_TYPE_GLOBAL);
        }
        case N_FRAME_ELEMENT:
            if (f->parent == nullptr || f->element == nullptr || f->parent->ctx == nullptr) return JS_NULL;
            return b->wrap(f->parent, f->element);
        case N_FRAME_NAME: {
            const std::string name = f->element != nullptr ? attr(f->element, "name") : std::string();
            return JS_NewStringLen(ctx, name.data(), name.size());
        }
        case N_CURRENT_SCRIPT:
            return f->current_script != nullptr ? b->wrap(f, f->current_script) : JS_NULL;
        case N_MEDIA: {  // (url, kind): a player gave a URL to the media stack (e.g. video.src)
            const std::string url = f->resolve(arg(0));
            if (!url.empty()) b->record_media(f, nullptr, url, kind_from(arg(1)));
            return JS_UNDEFINED;
        }
        case N_MEDIA_COMMAND: {  // (element, command, a, b)
            if (!b->opt.media || argc < 2) return JS_FALSE;
            lxb_dom_node_t *n = node_of(b, argv[0]);
            if (n == nullptr) return JS_FALSE;
            const std::string cmd = arg(1);
            double x = 0, y = 0;
            if (argc > 2) JS_ToFloat64(ctx, &x, argv[2]);
            if (argc > 3) y = JS_ToBool(ctx, argv[3]) ? 1 : 0;
            const auto known = f->media_ids.find(n);
            const bool loaded = known != f->media_ids.end() && b->media[known->second].state.phase != MediaState::Phase::Idle;
            MediaHost &host = *b->opt.media;
            if (cmd == "load") {
                b->media_load(f, n, false);
            } else if (cmd == "play") {
                if (!loaded) {
                    b->media_load(f, n, true);
                } else {
                    host.play(known->second);
                }
            } else if (loaded && cmd == "pause") {
                host.pause(known->second);
            } else if (loaded && cmd == "seek") {
                host.seek(known->second, x);
            } else if (cmd == "volume") {
                host.set_volume(b->media_id(f, n), x, y != 0);
            } else if (cmd == "rate" && std::isfinite(x) && x > 0) {
                host.set_rate(b->media_id(f, n), x);
            }
            return JS_TRUE;
        }
        case N_LAYOUT_RECT: {
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            if (n == nullptr || !b->layout_box) return JS_NULL;  // null: nothing is laid out here
            const auto r = b->layout_box(f, n);
            JSValue a = JS_NewArray(ctx);
            uint32_t i = 0;
            for (double v : {r.x, r.y, r.w, r.h, r.left, r.top, r.right, r.bottom, r.scroll_w, r.scroll_h, r.positioned ? 1.0 : 0.0, r.fixed ? 1.0 : 0.0, r.shaped[0], r.shaped[1], r.shaped[2], r.shaped[3]})
                JS_SetPropertyUint32(ctx, a, i++, JS_NewFloat64(ctx, v));
            return a;
        }
        case N_FONT_FACES: {  // null: nothing is drawn here
            if (!b->font_faces) return JS_NULL;
            JSValue a = JS_NewArray(ctx);
            uint32_t i = 0;
            for (const std::string &v : b->font_faces(f)) JS_SetPropertyUint32(ctx, a, i++, JS_NewStringLen(ctx, v.data(), v.size()));
            return a;
        }
        case N_LINE_RECTS: {
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            JSValue a = JS_NewArray(ctx);
            uint32_t i = 0;
            if (n != nullptr && b->line_boxes)
                for (double v : b->line_boxes(f, n)) JS_SetPropertyUint32(ctx, a, i++, JS_NewFloat64(ctx, v));
            return a;
        }
        case N_SCRIPT_ASYNC: {  // (script): one made by a script is async until told otherwise; (script, false): told so
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            Frame *of = frame_of_node(n);
            if (of == nullptr) return JS_FALSE;
            if (argc > 1) of->not_async.insert(n);
            return JS_NewBool(ctx, of->not_async.count(n) == 0);
        }
        case N_COMPUTED_STYLE: {  // (element): [name, value, ...] or null; (element, name): its value, or null if it has no styles
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            Frame *of = frame_of_node(n);
            if (of == nullptr || !b->computed_style) return JS_NULL;
            int32_t pseudo = 0;
            if (argc > 2) JS_ToInt32(ctx, &pseudo, argv[2]);
            if (argc > 1 && JS_IsString(argv[1])) {
                const std::string name = arg(1);
                if (name.compare(0, 2, "--") == 0) {
                    const std::string v = b->custom_property(of, n, name);
                    return JS_NewStringLen(ctx, v.data(), v.size());
                }
                const auto &all = b->computed_style(of, n, pseudo);
                if (all.empty()) return JS_NULL;
                for (const auto &[have, v] : all)
                    if (have == name) return JS_NewStringLen(ctx, v.data(), v.size());
                return JS_UNDEFINED;
            }
            JSValue a = JS_NewArray(ctx);
            uint32_t i = 0;
            for (const auto &[name, v] : b->computed_style(of, n, pseudo)) {
                JS_SetPropertyUint32(ctx, a, i++, JS_NewStringLen(ctx, name.data(), name.size()));
                JS_SetPropertyUint32(ctx, a, i++, JS_NewStringLen(ctx, v.data(), v.size()));
            }
            return a;
        }
        case N_TAKES_STYLE:  // (property, value): whether it is a value of it; null if there is no one to tell
            return b->takes_style ? JS_NewBool(ctx, b->takes_style(arg(0), arg(1))) : JS_NULL;
        case N_ELEMENT_SCROLL: {  // (element): [left, top], or null when it does not scroll
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            Frame *of = frame_of_node(n);
            double x = 0, y = 0;
            if (of == nullptr || !b->element_scroll || !b->element_scroll(of, n, x, y)) return JS_NULL;
            JSValue a = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, a, 0, JS_NewFloat64(ctx, x));
            JS_SetPropertyUint32(ctx, a, 1, JS_NewFloat64(ctx, y));
            return a;
        }
        case N_SCROLL_ELEMENT: {  // (element, left, top)
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            Frame *of = frame_of_node(n);
            double x = 0, y = 0;
            if (argc > 1) JS_ToFloat64(ctx, &x, argv[1]);
            if (argc > 2) JS_ToFloat64(ctx, &y, argv[2]);
            if (of != nullptr && b->scroll_element && std::isfinite(x) && std::isfinite(y)) b->scroll_element(of, n, x, y);
            return JS_UNDEFINED;
        }
        case N_SCROLLED_WITHIN: {  // (element, one it is in): [x, y]
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr, *up = argc > 1 ? node_of(b, argv[1]) : nullptr;
            Frame *of = frame_of_node(n);
            const auto p = of != nullptr && b->scrolled_within ? b->scrolled_within(of, n, up) : std::pair<double, double>{0, 0};
            JSValue a = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, a, 0, JS_NewFloat64(ctx, p.first));
            JS_SetPropertyUint32(ctx, a, 1, JS_NewFloat64(ctx, p.second));
            return a;
        }
        case N_SCROLL_INTO_VIEW: {  // (element, block, inline)
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            Frame *of = frame_of_node(n);
            using Align = Browser::Impl::Align;
            auto align = [](const std::string &s) {
                return s == "center" ? Align::Center : s == "end" ? Align::End : s == "nearest" ? Align::Nearest : Align::Start;
            };
            if (of != nullptr && b->scroll_into_view) b->scroll_into_view(of, n, align(arg(1)), align(arg(2)));
            return JS_UNDEFINED;
        }
        case N_VISIBLE_BOX: {  // (element, root or null): [x, y, w, h], or null when nothing of it shows
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr, *up = argc > 1 ? node_of(b, argv[1]) : nullptr;
            Frame *of = frame_of_node(n);
            double r[4];
            if (of == nullptr || !b->visible_box || !b->visible_box(of, n, up, r)) return JS_NULL;
            JSValue a = JS_NewArray(ctx);
            for (uint32_t i = 0; i < 4; ++i) JS_SetPropertyUint32(ctx, a, i, JS_NewFloat64(ctx, r[i]));
            return a;
        }
        case N_ANIMATE: {  // (element, id, keyframes or null: no more, timing list, how far it is in ms, paused)
            lxb_dom_node_t *n = argc > 1 ? node_of(b, argv[0]) : nullptr;
            Frame *of = n != nullptr ? frame_of_node(n) : nullptr;
            int32_t id = 0;
            if (of == nullptr || JS_ToInt32(ctx, &id, argv[1]) < 0) return JS_UNDEFINED;
            std::erase_if(of->scripted, [&](const Frame::Scripted &s) { return s.id == id && s.node == n; });
            ++of->scripted_version;
            if (argc < 6 || JS_IsNull(argv[2])) return JS_UNDEFINED;
            double at = 0;
            JS_ToFloat64(ctx, &at, argv[4]);
            Frame::Scripted s{n, id, arg(2), {}, 0, JS_ToBool(ctx, argv[5]) != 0, at};
            for (uint32_t i = 0; i < 6; ++i) {
                JSValue v = JS_GetPropertyUint32(ctx, argv[3], i);
                s.timing.push_back(js_string(ctx, v));
                JS_FreeValue(ctx, v);
            }
            s.began = static_cast<double>(b->now_ms()) - s.paused_at;
            of->scripted.push_back(std::move(s));
            return JS_UNDEFINED;
        }
        case N_SET_LAYER: {  // (element, 0 none, 1 modal dialog, 2 popover)
            lxb_dom_node_t *n = argc > 0 ? node_of(b, argv[0]) : nullptr;
            Frame *of = frame_of_node(n);
            int32_t kind = 0;
            if (argc > 1) JS_ToInt32(ctx, &kind, argv[1]);
            if (of == nullptr) return JS_UNDEFINED;
            std::erase_if(of->layers, [n](const Frame::Layer &l) { return l.node == n; });
            if (kind != 0) of->layers.push_back({n, kind == 1});
            b->attr_changed(of, n, "lwv-layer");
            if (n->parent != nullptr) b->children_changed(of, n->parent);  // the backdrop beside it
            return JS_UNDEFINED;
        }
        case N_WHEEL_LISTENED: b->wheel_listened = true; return JS_UNDEFINED;
        case N_SCROLL_TO: {
            double x = 0, y = 0;
            if (argc > 0) JS_ToFloat64(ctx, &x, argv[0]);
            if (argc > 1) JS_ToFloat64(ctx, &y, argv[1]);
            if (b->scroll_to && std::isfinite(x) && std::isfinite(y)) b->scroll_to(f, x, y);
            return JS_UNDEFINED;
        }
        case N_SCROLL_POSITION: {
            const auto p = b->scroll_position ? b->scroll_position(f) : std::pair<double, double>{0, 0};
            JSValue a = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, a, 0, JS_NewFloat64(ctx, p.first));
            JS_SetPropertyUint32(ctx, a, 1, JS_NewFloat64(ctx, p.second));
            return a;
        }
        case N_ACTIVE_WINDOW:
            return b->active != nullptr && b->active->ctx != nullptr ? b->window_of(f, b->active) : JS_NULL;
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
    JS_CFUNC_MAGIC_DEF("zoneTime", 2, native, N_ZONE_TIME),
    JS_CFUNC_MAGIC_DEF("imageChosen", 3, native, N_IMAGE_CHOSEN),
    JS_CFUNC_MAGIC_DEF("slotHosts", 0, native, N_SLOT_HOSTS),
    JS_CFUNC_MAGIC_DEF("localZone", 0, native, N_LOCAL_ZONE),
    JS_CFUNC_MAGIC_DEF("stream", 7, native, N_STREAM),
    JS_CFUNC_MAGIC_DEF("streamEnd", 1, native, N_STREAM_END),
    JS_CFUNC_MAGIC_DEF("memory", 1, native, N_MEMORY),
    JS_CFUNC_MAGIC_DEF("sheetText", 2, native, N_SHEET_TEXT),
    JS_CFUNC_MAGIC_DEF("socketOpen", 4, native, N_SOCKET_OPEN),
    JS_CFUNC_MAGIC_DEF("socketSend", 2, native, N_SOCKET_SEND),
    JS_CFUNC_MAGIC_DEF("socketClose", 3, native, N_SOCKET_CLOSE),
    JS_CFUNC_MAGIC_DEF("socketBuffered", 1, native, N_SOCKET_BUFFERED),
    JS_CFUNC_MAGIC_DEF("now", 0, native, N_NOW),
    JS_CFUNC_MAGIC_DEF("frameMs", 0, native, N_FRAME_MS),
    JS_CFUNC_MAGIC_DEF("log", 2, native, N_LOG),
    JS_CFUNC_MAGIC_DEF("getCookie", 0, native, N_GET_COOKIE),
    JS_CFUNC_MAGIC_DEF("setCookie", 1, native, N_SET_COOKIE),
    JS_CFUNC_MAGIC_DEF("url", 0, native, N_URL),
    JS_CFUNC_MAGIC_DEF("referrer", 0, native, N_REFERRER),
    JS_CFUNC_MAGIC_DEF("navigate", 1, native, N_NAVIGATE),
    JS_CFUNC_MAGIC_DEF("reload", 0, native, N_RELOAD),
    JS_CFUNC_MAGIC_DEF("historyPush", 2, native, N_HISTORY_PUSH),
    JS_CFUNC_MAGIC_DEF("historyBack", 0, native, N_HISTORY_BACK),
    JS_CFUNC_MAGIC_DEF("hostMessage", 1, native, N_HOST_MESSAGE),
    JS_CFUNC_MAGIC_DEF("setValue", 2, native, N_SET_VALUE),
    JS_CFUNC_MAGIC_DEF("setCaret", 3, native, N_SET_CARET),
    JS_CFUNC_MAGIC_DEF("caretAt", 3, native, N_CARET_AT),
    JS_CFUNC_MAGIC_DEF("elementAt", 2, native, N_ELEMENT_AT),
    JS_CFUNC_MAGIC_DEF("showMessage", 2, native, N_SHOW_MESSAGE),
    JS_CFUNC_MAGIC_DEF("setFocus", 1, native, N_SET_FOCUS),
    JS_CFUNC_MAGIC_DEF("openSelect", 3, native, N_OPEN_SELECT),
    JS_CFUNC_MAGIC_DEF("storage", 4, native, N_STORAGE),
    JS_CFUNC_MAGIC_DEF("frameWindow", 1, native, N_FRAME_WINDOW),
    JS_CFUNC_MAGIC_DEF("windowAt", 1, native, N_WINDOW_AT),
    JS_CFUNC_MAGIC_DEF("windowSameOrigin", 1, native, N_WINDOW_SAME_ORIGIN),
    JS_CFUNC_MAGIC_DEF("windowView", 1, native, N_WINDOW_VIEW),
    JS_CFUNC_MAGIC_DEF("realWindow", 1, native, N_REAL_WINDOW),
    JS_CFUNC_MAGIC_DEF("windowProperties", 1, native, N_WINDOW_PROPERTIES),
    JS_CFUNC_MAGIC_DEF("origin", 1, native, N_ORIGIN),
    JS_CFUNC_MAGIC_DEF("observeMutations", 1, native, N_OBSERVE_MUTATIONS),
    JS_CFUNC_MAGIC_DEF("parentWindow", 0, native, N_PARENT),
    JS_CFUNC_MAGIC_DEF("topWindow", 0, native, N_TOP),
    JS_CFUNC_MAGIC_DEF("post", 1, native, N_POST),
    JS_CFUNC_MAGIC_DEF("frameElement", 0, native, N_FRAME_ELEMENT),
    JS_CFUNC_MAGIC_DEF("frameName", 0, native, N_FRAME_NAME),
    JS_CFUNC_MAGIC_DEF("clone", 1, native, N_CLONE),
    JS_CFUNC_MAGIC_DEF("workerStart", 2, native, N_WORKER_START),
    JS_CFUNC_MAGIC_DEF("classId", 1, native, N_CLASS_ID),
    JS_CFUNC_MAGIC_DEF("windowPost", 3, native, N_WINDOW_POST),
    JS_CFUNC_MAGIC_DEF("broadcast", 3, native, N_BROADCAST),
    JS_CFUNC_MAGIC_DEF("portNew", 0, native, N_PORT_NEW),
    JS_CFUNC_MAGIC_DEF("portPost", 2, native, N_PORT_POST),
    JS_CFUNC_MAGIC_DEF("portStart", 1, native, N_PORT_START),
    JS_CFUNC_MAGIC_DEF("portClose", 1, native, N_PORT_CLOSE),
    JS_CFUNC_MAGIC_DEF("portMove", 1, native, N_PORT_MOVE),
    JS_CFUNC_MAGIC_DEF("portTake", 1, native, N_PORT_TAKE),
    JS_CFUNC_MAGIC_DEF("workerPost", 2, native, N_WORKER_POST),
    JS_CFUNC_MAGIC_DEF("workerEnd", 1, native, N_WORKER_END),
    JS_CFUNC_MAGIC_DEF("workerReply", 1, native, N_WORKER_REPLY),
    JS_CFUNC_MAGIC_DEF("importScript", 1, native, N_IMPORT_SCRIPT),
    JS_CFUNC_MAGIC_DEF("currentScript", 0, native, N_CURRENT_SCRIPT),
    JS_CFUNC_MAGIC_DEF("media", 2, native, N_MEDIA),
    JS_CFUNC_MAGIC_DEF("activeWindow", 0, native, N_ACTIVE_WINDOW),
    JS_CFUNC_MAGIC_DEF("mediaCommand", 4, native, N_MEDIA_COMMAND),
    JS_CFUNC_MAGIC_DEF("loadImage", 2, native, N_LOAD_IMAGE),
    JS_CFUNC_MAGIC_DEF("keepImage", 2, native, N_KEEP_IMAGE),
    JS_CFUNC_MAGIC_DEF("imageClean", 2, native, N_IMAGE_CLEAN),
    JS_CFUNC_MAGIC_DEF("setCanvas", 2, native, N_SET_CANVAS),
    JS_CFUNC_MAGIC_DEF("mseSupported", 1, native, N_MSE_SUPPORTED),
    JS_CFUNC_MAGIC_DEF("mseOpen", 1, native, N_MSE_OPEN),
    JS_CFUNC_MAGIC_DEF("mseAdd", 2, native, N_MSE_ADD),
    JS_CFUNC_MAGIC_DEF("mseAppend", 4, native, N_MSE_APPEND),
    JS_CFUNC_MAGIC_DEF("mseRemove", 4, native, N_MSE_REMOVE),
    JS_CFUNC_MAGIC_DEF("mseAbort", 2, native, N_MSE_ABORT),
    JS_CFUNC_MAGIC_DEF("mseDuration", 2, native, N_MSE_DURATION),
    JS_CFUNC_MAGIC_DEF("mseEnd", 2, native, N_MSE_END),
    JS_CFUNC_MAGIC_DEF("mseBuffered", 2, native, N_MSE_BUFFERED),
    JS_CFUNC_MAGIC_DEF("layoutRect", 1, native, N_LAYOUT_RECT),
    JS_CFUNC_MAGIC_DEF("lineRects", 1, native, N_LINE_RECTS),
    JS_CFUNC_MAGIC_DEF("fontFaces", 0, native, N_FONT_FACES),
    JS_CFUNC_MAGIC_DEF("computedStyle", 2, native, N_COMPUTED_STYLE),
    JS_CFUNC_MAGIC_DEF("takesStyle", 2, native, N_TAKES_STYLE),
    JS_CFUNC_MAGIC_DEF("scriptAsync", 2, native, N_SCRIPT_ASYNC),
    JS_CFUNC_MAGIC_DEF("scrollTo", 2, native, N_SCROLL_TO),
    JS_CFUNC_MAGIC_DEF("scrollPosition", 0, native, N_SCROLL_POSITION),
    JS_CFUNC_MAGIC_DEF("elementScroll", 1, native, N_ELEMENT_SCROLL),
    JS_CFUNC_MAGIC_DEF("scrollElement", 3, native, N_SCROLL_ELEMENT),
    JS_CFUNC_MAGIC_DEF("scrolledWithin", 2, native, N_SCROLLED_WITHIN),
    JS_CFUNC_MAGIC_DEF("scrollIntoView", 3, native, N_SCROLL_INTO_VIEW),
    JS_CFUNC_MAGIC_DEF("visibleBox", 2, native, N_VISIBLE_BOX),
    JS_CFUNC_MAGIC_DEF("wheelListened", 0, native, N_WHEEL_LISTENED),
    JS_CFUNC_MAGIC_DEF("setLayer", 2, native, N_SET_LAYER),
    JS_CFUNC_MAGIC_DEF("animate", 6, native, N_ANIMATE),
    JS_CFUNC_DEF("list", 4, new_list),
    JS_CFUNC_DEF("listLength", 0, list_length),
};

// Modules: import specifiers resolve against the importing module's URL and load through the network.
// A specifier that is a URL: absolute, or relative with its /, ./ or ../; "" for a bare name ("react").
std::string url_specifier(const std::string &name, const std::string &base) {
    if (name.rfind("/", 0) == 0 || name.rfind("./", 0) == 0 || name.rfind("../", 0) == 0) return resolve_url(name, base);
    return resolve_url(name, "");
}

// What an import means, by the page's import maps; false, with why, when it means nothing.
bool resolve_module(Frame *f, const std::string &name, const std::string &base, std::string *out) {
    const std::string url = url_specifier(name, base), &key = url.empty() ? name : url;
    enum class Found { No, Yes, Blocked };
    auto look = [&](const Frame::Specifiers &map) {
        for (const auto &[from, to] : map) {
            const bool below = !from.empty() && from.back() == '/' && key.rfind(from, 0) == 0;
            if (from != key && !below) continue;
            if (to.empty()) return Found::Blocked;
            *out = from == key ? to : resolve_url(key.substr(from.size()), to);
            if (from != key && out->rfind(to, 0) != 0) return Found::Blocked;  // out of it by ../
            return out->empty() ? Found::Blocked : Found::Yes;
        }
        return Found::No;
    };
    for (const auto &[scope, map] : f->scopes) {
        if (scope != base && !(scope.back() == '/' && base.rfind(scope, 0) == 0)) continue;
        if (const Found r = look(map); r != Found::No) return r == Found::Yes;
    }
    if (const Found r = look(f->imports); r != Found::No) return r == Found::Yes;
    *out = url;
    return !url.empty();
}

// An import map's text into the frame's. Maps add up; the first to name something keeps it.
void add_import_map(Frame *f, const std::string &text) {
    JSContext *ctx = f->ctx;
    JSValue map = JS_ParseJSON(ctx, text.c_str(), text.size(), "importmap");
    if (JS_IsException(map)) {
        f->browser->report_exception(f);
        return;
    }
    auto each = [&](JSValueConst of, auto fn) {  // fn(name, value)
        JSPropertyEnum *names = nullptr;
        uint32_t n = 0;
        if (!JS_IsObject(of) || JS_GetOwnPropertyNames(ctx, &names, &n, of, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) return;
        for (uint32_t i = 0; i < n; ++i) {
            const char *name = JS_AtomToCString(ctx, names[i].atom);
            JSValue v = JS_GetProperty(ctx, of, names[i].atom);
            if (name != nullptr) fn(std::string(name), v);
            JS_FreeValue(ctx, v);
            JS_FreeCString(ctx, name);
        }
        JS_FreePropertyEnum(ctx, names, n);
    };
    auto longest_first = [](const auto &a, const auto &b) { return a.first.size() > b.first.size(); };
    auto read = [&](JSValueConst from, Frame::Specifiers &into) {
        each(from, [&](const std::string &name, JSValueConst v) {
            const std::string url = url_specifier(name, f->base_url), &key = url.empty() ? name : url;
            if (key.empty() || std::any_of(into.begin(), into.end(), [&](const auto &e) { return e.first == key; })) return;
            std::string to;
            if (const char *s = JS_IsString(v) ? JS_ToCString(ctx, v) : nullptr) {
                to = url_specifier(s, f->base_url);
                JS_FreeCString(ctx, s);
            }
            if (key.back() == '/' && !to.empty() && to.back() != '/') to.clear();
            into.emplace_back(key, std::move(to));
        });
        std::stable_sort(into.begin(), into.end(), longest_first);
    };
    JSValue imports = JS_GetPropertyStr(ctx, map, "imports"), scopes = JS_GetPropertyStr(ctx, map, "scopes");
    read(imports, f->imports);
    each(scopes, [&](const std::string &name, JSValueConst v) {
        const std::string scope = resolve_url(name, f->base_url);
        if (scope.empty()) return;
        auto it = std::find_if(f->scopes.begin(), f->scopes.end(), [&](const auto &s) { return s.first == scope; });
        if (it == f->scopes.end()) it = f->scopes.insert(f->scopes.end(), {scope, {}});
        read(v, it->second);
    });
    std::stable_sort(f->scopes.begin(), f->scopes.end(), longest_first);
    JS_FreeValue(ctx, imports);
    JS_FreeValue(ctx, scopes);
    JS_FreeValue(ctx, map);
}

char *module_normalize(JSContext *ctx, const char *base, const char *name, void *) {
    Frame *f = frame_of_ctx(ctx);
    std::string r;
    if (!resolve_module(f, name, base != nullptr && std::strchr(base, ':') ? base : f->base_url, &r)) {
        JS_ThrowTypeError(ctx, "Failed to resolve module specifier '%s'", name);
        return nullptr;
    }
    return js_strdup(ctx, r.c_str());
}

// import.meta.url and import.meta.resolve(), which bundlers use to find their chunks.
JSValue import_meta_resolve(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int, JSValueConst *data) {
    const char *spec = argc > 0 ? JS_ToCString(ctx, argv[0]) : nullptr;
    const char *base = JS_ToCString(ctx, data[0]);
    std::string r;
    if (spec != nullptr && base != nullptr && !resolve_module(frame_of_ctx(ctx), spec, base, &r)) r.clear();
    if (spec != nullptr) JS_FreeCString(ctx, spec);
    if (base != nullptr) JS_FreeCString(ctx, base);
    if (r.empty()) return JS_ThrowTypeError(ctx, "Failed to resolve module specifier");
    return JS_NewString(ctx, r.c_str());
}

bool set_import_meta(JSContext *ctx, JSValueConst module, const std::string &url) {
    auto *def = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(module));
    JSValue meta = JS_GetImportMeta(ctx, def);
    if (JS_IsException(meta)) return false;
    JSValue u = JS_NewString(ctx, url.c_str());
    JS_DefinePropertyValueStr(ctx, meta, "url", JS_DupValue(ctx, u), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, meta, "resolve", JS_NewCFunctionData(ctx, import_meta_resolve, 1, 0, 1, &u), JS_PROP_C_W_E);
    JS_FreeValue(ctx, u);
    JS_FreeValue(ctx, meta);
    return true;
}

// LWV_WAITS=1: what the pages stood still for (debugging), and the requests that took long.
void waited(const char *what, const std::string &url, int64_t ms) {
    static const bool on = std::getenv("LWV_WAITS") != nullptr;
    if (on && ms >= 100) std::fprintf(stderr, "waited %lld ms: %s %s\n", static_cast<long long>(ms), what, url.substr(0, 150).c_str());
}

JSModuleDef *module_load(JSContext *ctx, const char *name, void *) {
    Frame *f = frame_of_ctx(ctx);
    Browser::Impl *b = f->browser;
    HttpResponse r;
    if (std::strncmp(name, "data:", 5) == 0) {
        r.status = 200, r.body = data_url_bytes(name);
    } else {
        const auto load = b->want_module(f, name);
        const auto all = f->modules;
        const int64_t from = b->now_ms();
        for (bool done = false; !done && !b->stop_requested && (b->interactive || !b->out_of_time());) {
            b->follow_modules(f);
            {
                std::lock_guard<std::mutex> lock(load->mutex);
                done = load->done;
            }
            if (done) break;
            std::unique_lock<std::mutex> lock(all->mutex);
            all->came.wait_for(lock, std::chrono::milliseconds(20), [&] { return !all->found.empty(); });
        }
        if (b->interactive) b->deadline_ms += b->now_ms() - from;  // it limits scripts, not the network
        waited("module", name, b->now_ms() - from);
        if (b->now_ms() > from) b->last_activity_ms = b->now_ms();
        all->loads.erase(name);  // it is made a module now, or asked for again
        std::lock_guard<std::mutex> lock(load->mutex);
        if (load->done) r = std::move(load->response);
    }
    if (r.status < 200 || r.status >= 300) {
        JS_ThrowReferenceError(ctx, "could not load module '%s'", name);
        return nullptr;
    }
    JSValue m = HttpCache::keepable(r) ? b->compile_kept(ctx, r.body, name, JS_EVAL_TYPE_MODULE)
                                       : JS_Eval(ctx, r.body.data(), r.body.size(), name, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(m)) return nullptr;
    set_import_meta(ctx, m, name);
    auto *def = static_cast<JSModuleDef *>(JS_VALUE_GET_PTR(m));
    JS_FreeValue(ctx, m);
    return def;
}

}  // namespace

std::vector<std::string> imports_of(const std::string &s) {
    std::vector<std::string> out;
    size_t i = 0;
    const auto word = [&](const char *w) {
        const size_t n = std::strlen(w);
        if (s.compare(i, n, w) != 0) return false;
        const char c = i + n < s.size() ? s[i + n] : ' ';
        return std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' && c != '$';
    };
    const auto space = [&] {  // and comments
        while (i < s.size()) {
            if (std::isspace(static_cast<unsigned char>(s[i])) != 0) ++i;
            else if (s.compare(i, 2, "//") == 0) i = std::min(s.size(), s.find('\n', i));
            else if (s.compare(i, 2, "/*") == 0) i = s.find("*/", i + 2) == std::string::npos ? s.size() : s.find("*/", i + 2) + 2;
            else if (s.compare(i, 3, "\xEF\xBB\xBF") == 0) i += 3;
            else break;
        }
    };
    const auto quoted = [&](std::string *to) {
        if (i >= s.size() || (s[i] != '"' && s[i] != '\'')) return false;
        const size_t end = s.find(s[i], i + 1);
        if (end == std::string::npos) return false;
        *to = s.substr(i + 1, end - i - 1);
        i = end + 1;
        return to->find_first_of("\\\n") == std::string::npos;
    };
    std::string name;
    for (;;) {
        space();
        if (i < s.size() && s[i] == ';') {
            ++i;
            continue;
        }
        if (quoted(&name)) continue;  // "use strict"
        const bool imports = word("import"), exports = !imports && word("export");
        if (!imports && !exports) {
            // Bundlers put a little of their own before them: the next that looks like one, if it is near. (One in a string
            // would be a file fetched for nothing.)
            const size_t end = std::min(s.size(), i + 8192);
            size_t at = i;
            for (;;) {
                at = s.find("import", at + 1);
                if (at == std::string::npos || at + 7 >= end) return out;
                const char before = s[at - 1], after = s[at + 6];
                if ((before == ';' || before == '\n' || before == '}') && (after == '{' || after == '"' || after == '\'' || after == '*' || after == ' ')) break;
            }
            i = at;
            continue;
        }
        i += 6;
        space();
        if (imports && i < s.size() && (s[i] == '(' || s[i] == '.')) return out;  // import() and import.meta are code
        // What is taken: names, * as n, { a as b, "c" as d }; for an export only * and { }
        bool from = imports && quoted(&name);
        if (!from) {
            if (exports && i < s.size() && s[i] != '*' && s[i] != '{') return out;
            while (i < s.size() && !from) {
                space();
                if (i >= s.size()) return out;
                if (s[i] == '{') {
                    i = s.find('}', i);
                    if (i == std::string::npos) return out;
                    ++i;
                } else if (s[i] == '*' || s[i] == ',') {
                    ++i;
                } else if (word("from")) {
                    i += 4;
                    space();
                    if (!quoted(&name)) return out;
                    from = true;
                } else if (std::isalnum(static_cast<unsigned char>(s[i])) != 0 || s[i] == '_' || s[i] == '$' || static_cast<unsigned char>(s[i]) >= 0x80) {
                    while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) != 0 || s[i] == '_' || s[i] == '$' || static_cast<unsigned char>(s[i]) >= 0x80)) ++i;
                } else {
                    break;  // export { a, b }; with nothing after
                }
            }
        }
        if (from && !name.empty()) out.push_back(name);
        space();
        if (word("with") || word("assert")) {  // import attributes: such are not scripts
            if (!out.empty() && from) out.pop_back();
            i = s.find('}', i);
            if (i == std::string::npos) return out;
            ++i;
        }
    }
}

namespace {

// The module, run, or why not; takes the token.
void finish_import(JSContext *ctx, JSValue token, const char *base, const char *name) {
    JSValue promise = JS_LoadModule(ctx, base, name, JS_UNDEFINED), error = JS_UNDEFINED;
    if (JS_IsException(promise)) error = JS_GetException(ctx);
    JS_FinishDynamicImport(ctx, token, promise, error);
}

// import(): its modules come in the background, all at once, and then it goes on.
void dynamic_import(JSContext *ctx, const char *base, const char *name, JSValue token, JSValueConst, void *opaque) {
    auto *b = static_cast<Browser::Impl *>(opaque);
    Frame *f = frame_of_ctx(ctx);
    std::string url;
    if (!resolve_module(f, name, base != nullptr && std::strchr(base, ':') ? base : f->base_url, &url) || url.rfind("http", 0) != 0) {
        finish_import(ctx, token, base, name);  // (or its error)
        return;
    }
    f->modules->waiting.push_back({base != nullptr ? base : "", name, url, std::make_shared<Held>(ctx, token)});
    JS_FreeValue(ctx, token);
    if (!f->modules->known.count(url)) b->want_module(f, url);
    b->post(f, [b, f] { b->finish_imports(f); });
}

// LWV_JSPROF=1: which functions of the pages the time goes to (debugging). The interpreter asks every few
// thousand calls and loops whether to stop; where it is then stands for the time since the last such place.
struct ScriptProfile {
    using Clock = std::chrono::steady_clock;
    Clock::time_point last = Clock::now();
    double total = 0;
    std::map<std::string, double> self, within;

    void sample(Browser::Impl *b, JSContext *ctx) {
        const auto now = Clock::now();
        const double ms = std::chrono::duration<double, std::milli>(now - last).count();
        if (ms < 5) return;
        last = now;
        JS_ThrowInternalError(ctx, "sample");
        JSValue e = JS_GetException(ctx), s = JS_GetPropertyStr(ctx, e, "stack");
        std::istringstream lines(js_string(ctx, s));
        JS_FreeValue(ctx, s);
        JS_FreeValue(ctx, e);
        const double counted = std::min(ms, 50.0);  // (more: nothing ran in between)
        std::set<std::string> seen;
        bool first = true;
        for (std::string line; std::getline(lines, line);) {
            line.erase(0, line.find_first_not_of(' '));
            if (line.empty()) continue;
            if (first) self[line] += counted;
            first = false;
            if (seen.insert(line).second) within[line] += counted;
        }
        if ((total += counted) < 2000) return;
        for (auto *m : {&self, &within}) {
            std::vector<std::pair<double, std::string>> top;
            for (auto &[k, v] : *m) top.emplace_back(v, k);
            std::sort(top.rbegin(), top.rend());
            std::string all = m == &self ? "script time, in itself:" : "script time, with what it calls:";
            for (size_t i = 0; i < top.size() && i < 15; ++i) all += "\n  " + std::to_string(static_cast<int>(top[i].first)) + " ms " + top[i].second;
            if (b->opt.on_console) b->opt.on_console("info", all);
            m->clear();
        }
        total = 0;
    }
};

int interrupt(JSContext *ctx, void *opaque) {
    auto *b = static_cast<Browser::Impl *>(opaque);
    static const bool profiled = std::getenv("LWV_JSPROF") != nullptr;
    if (profiled) {
        static ScriptProfile profile;
        profile.sample(b, ctx);
    }
    // LWV_WAITS=1: where a turn that takes very long is, every three seconds.
    static const bool waits = std::getenv("LWV_WAITS") != nullptr;
    if (waits && b->turn_ms > 0 && b->now_ms() - b->turn_ms > 3000) {
        b->turn_ms = b->now_ms();
        JS_ThrowInternalError(ctx, "long turn");
        JSValue e = JS_GetException(ctx), s = JS_GetPropertyStr(ctx, e, "stack");
        std::fprintf(stderr, "a turn of over 3 s is in:\n%s", js_string(ctx, s).c_str());
        JS_FreeValue(ctx, s);
        JS_FreeValue(ctx, e);
    }
    return b->out_of_time() ? 1 : 0;
}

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
        case RequestKind::Socket: return "socket";
        default: return "other";
    }
}

Frame *frame_of_ctx(JSContext *ctx) { return static_cast<Frame *>(JS_GetContextOpaque(ctx)); }

std::string Frame::resolve(const std::string &relative) const { return resolve_url(relative, base_url); }

Browser::Impl::Impl(Options o) : opt(std::move(o)) {
    rt = JS_NewRuntime();
    if (opt.memory_limit == 0) opt.memory_limit = static_cast<size_t>(std::clamp<int64_t>(device_memory() / 6, 256 << 20, 1 << 30));
    JS_SetMemoryLimit(rt, opt.memory_limit);
    JS_SetMaxStackSize(rt, 1024 * 1024);
    jar.set_accept(opt.accept_cookies);
    if (!opt.data_dir.empty()) {
        std::string kept;
        if (read_file(opt.data_dir + "/cookies", &kept)) jar.load(kept);
    }
    if (!opt.cache_dir.empty()) cache = std::make_unique<HttpCache>(opt.cache_dir, std::max<int64_t>(opt.cache_bytes, 1 << 20));
    JS_SetInterruptHandler(rt, interrupt, this);
    JS_SetModuleLoaderFunc(rt, module_normalize, module_load, this);
    JS_SetDynamicImportFunc(rt, dynamic_import, this);
    // A rejected promise nobody handles is the usual way a modern page fails: report it as an error.
    JS_SetHostPromiseRejectionTracker(
        rt,
        [](JSContext *ctx, JSValueConst promise, JSValueConst reason, bool is_handled, void *opaque) {
            auto *b = static_cast<Browser::Impl *>(opaque);
            Frame *f = frame_of_ctx(ctx);
            if (f == nullptr) return;
            // Reported once the jobs have run (report_rejections): a handler often comes right after.
            if (!is_handled) {
                b->rejections.push_back({f, std::make_shared<Held>(ctx, promise), std::make_shared<Held>(ctx, reason)});
                return;
            }
            auto &r = b->rejections;
            r.erase(std::remove_if(r.begin(), r.end(), [&](const Rejection &x) { return JS_VALUE_GET_PTR(x.promise->v) == JS_VALUE_GET_PTR(promise); }), r.end());
        },
        this);
    JS_NewClassID(rt, &node_class);
    JSClassDef def{};
    def.class_name = "Node";
    JS_NewClass(rt, node_class, &def);
    JS_NewClassID(rt, &window_class);
    static JSClassExoticMethods named{};
    named.get_own_property = window_property;
    JSClassDef wdef{};
    wdef.class_name = "WindowProperties";
    wdef.exotic = &named;
    JS_NewClass(rt, window_class, &wdef);
    JS_NewClassID(rt, &list_class);
    static JSClassExoticMethods lists{};
    lists.get_own_property = list_property;
    lists.get_own_property_names = list_names;
    JSClassDef ldef{};
    ldef.class_name = "List";
    ldef.exotic = &lists;
    ldef.finalizer = [](JSRuntime *r, JSValueConst v) {
        auto *l = static_cast<List *>(JS_GetOpaque(v, list_class));
        if (l == nullptr) return;
        JS_FreeValueRT(r, l->items);
        JS_FreeValueRT(r, l->make);
        delete l;
    };
    ldef.gc_mark = [](JSRuntime *r, JSValueConst v, JS_MarkFunc *mark) {
        auto *l = static_cast<List *>(JS_GetOpaque(v, list_class));
        if (l == nullptr) return;
        JS_MarkValue(r, l->items, mark);
        JS_MarkValue(r, l->make, mark);
    };
    JS_NewClass(rt, list_class, &ldef);
    if (opt.resolve_host) Http::set_resolver(opt.resolve_host);
    if (!opt.block_regex.empty()) {
        block = std::make_unique<std::regex>(opt.block_regex, std::regex::ECMAScript | std::regex::icase);
    }
}

Browser::Impl::~Impl() {
    flush();
    quitting = true;
    for (auto &f : frames) f->end_streams();
    jobs_cv.notify_all();
    for (auto &w : workers) w.join();
    for (auto &f : frames) {
        for (auto &[id, s] : f->sockets) s->stop(), ended_sockets.push_back(s);
        f->sockets.clear();
    }
    ended_sockets.clear();  // waits for their threads, which call enqueue
    // Requests never started (and answers never run) hold scripts' callbacks: free them while the runtime is
    // still there.
    jobs.clear();
    urgent_jobs.clear();
    inbox.clear();
    tasks.clear();
    image_loads.clear();  // their callbacks hold script values: freed before the runtime
    for (auto &f : frames) teardown(f.get());
    timers.clear();
    JS_RunGC(rt);
    JS_FreeRuntime(rt);
}

int64_t Browser::Impl::now_ms() const {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
}

bool Browser::Impl::allow(Frame *frame, RequestKind kind, const std::string &method, const std::string &url, const HttpRequest *request) {
    RequestInfo info{kind, method, url, kind == RequestKind::Frame ? url : frame != nullptr ? frame->url : std::string(), 0, {}};
    if (request != nullptr) info.headers = request->headers;
    served.reset();
    bool ok = !(block && std::regex_search(url, *block));
    if (ok && opt.on_request && !opt.on_request(info)) ok = false;
    if (ok && request != nullptr && opt.on_intercept) {
        ServedResponse out;
        if (opt.on_intercept(info, out)) {
            served = std::make_shared<HttpResponse>();
            served->status = out.status;
            served->url = url;
            if (!out.mime.empty()) served->headers.emplace_back("content-type", out.mime);
            served->headers.emplace_back("access-control-allow-origin", "*");
            served->body = std::move(out.body);
        }
    }
    if (!ok) info.status = -1;
    if (result != nullptr) {
        if (interactive && result->requests.size() >= 5000) result->requests.erase(result->requests.begin(), result->requests.begin() + 2500);
        result->requests.push_back(info);
    }
    last_activity_ms = now_ms();
    return ok;
}

HttpResponse Browser::Impl::fetch(Frame *frame, RequestKind kind, HttpRequest request) {
    HttpResponse r;
    if (!allow(frame, kind, request.method, request.url, &request)) {
        r.error = "blocked";
        return r;
    }
    if (served) {
        const auto given = std::move(served);
        return *given;
    }
    const size_t index = result != nullptr ? result->requests.size() - 1 : 0;
    request.timeout_ms = std::max<int64_t>(1000, std::min<int64_t>(request.timeout_ms, deadline_ms - now_ms()));
    const int64_t from = now_ms();
    r = Http::perform(request, &jar, opt.user_agent, cache.get());
    waited("fetch", request.url, now_ms() - from);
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
    raw->id = static_cast<int>(frames.size());
    frames.push_back(std::move(f));
    if (parent != nullptr) parent->children[element] = raw;
    return raw;
}

// A task per waiting message: each is an event of its own, in order.
void Browser::Impl::pump_port(int id) {
    const Port &p = ports[id];
    for (size_t i = 0; i < p.queue.size() && p.owner != nullptr; ++i) post(p.owner, [this, id] { deliver_port(id); });
}

void Browser::Impl::deliver_port(int id) {
    const auto it = ports.find(id);
    if (it == ports.end() || it->second.owner == nullptr || it->second.owner->ctx == nullptr || !it->second.started || it->second.queue.empty()) return;
    Frame *f = it->second.owner;
    const Clone c = it->second.queue.front();
    it->second.queue.pop_front();
    JSValue v = read_clone(f->ctx, c);
    if (JS_IsException(v)) return report_exception(f);
    JSValue a = JS_NewArray(f->ctx);
    JS_SetPropertyUint32(f->ctx, a, 0, JS_NewInt32(f->ctx, id));
    JS_SetPropertyUint32(f->ctx, a, 1, v);
    call_hook(f, "portMessage", a);
    JS_FreeValue(f->ctx, a);
}

size_t Browser::Impl::live_frames() const {
    return static_cast<size_t>(std::count_if(frames.begin(), frames.end(), [this](const std::unique_ptr<Frame> &f) {
        return (f->doc != nullptr || f->pending) && (f.get() == main || f->parent != nullptr);  // else removed, about to go
    }));
}

Frame *Browser::Impl::seen_window(JSValueConst v) {
    if (!JS_IsObject(v)) return nullptr;
    void *p = JS_VALUE_GET_PTR(v);
    for (const auto &f : frames) {
        if (f->ctx == nullptr) continue;
        JSValue g = JS_GetGlobalObject(f->ctx);
        const bool itself = JS_VALUE_GET_PTR(g) == p;
        JS_FreeValue(f->ctx, g);
        if (itself) return f.get();
        for (const auto &[target, view] : f->views)
            if (JS_VALUE_GET_PTR(view) == p) return target;
    }
    return nullptr;
}

JSValue Browser::Impl::window_of(Frame *viewer, Frame *target) {
    if (target == nullptr || viewer->ctx == nullptr) return JS_NULL;
    if (viewer == target) return JS_GetGlobalObject(viewer->ctx);
    if (auto it = viewer->views.find(target); it != viewer->views.end()) return JS_DupValue(viewer->ctx, it->second);
    if (JS_IsUndefined(viewer->hooks)) return JS_NULL;
    JSValue fn = JS_GetPropertyStr(viewer->ctx, viewer->hooks, "windowProxy");
    JSValue id = JS_NewInt32(viewer->ctx, target->id);
    JSValue view = JS_Call(viewer->ctx, fn, JS_UNDEFINED, 1, &id);
    JS_FreeValue(viewer->ctx, fn);
    if (JS_IsException(view)) return view;
    viewer->views[target] = JS_DupValue(viewer->ctx, view);
    return view;
}

// The views themselves stay with the scripts that hold them, and show the last document (closed).
void Browser::Impl::forget_views(Frame *gone) {
    for (const auto &f : frames) {
        const auto it = f->views.find(gone);
        if (it == f->views.end()) continue;
        JSValue view = it->second;
        f->views.erase(it);
        JSValue a = JS_NewArray(f->ctx);
        JS_SetPropertyUint32(f->ctx, a, 0, JS_NewInt32(f->ctx, gone->id));
        JS_SetPropertyUint32(f->ctx, a, 1, gone->ctx != nullptr ? JS_GetGlobalObject(gone->ctx) : JS_NULL);
        call_hook(f.get(), "windowGone", a);
        JS_FreeValue(f->ctx, a);
        JS_FreeValue(f->ctx, view);
    }
}

Frame *Browser::Impl::child_frame(Frame *f, lxb_dom_node_t *n) {
    const std::string tag = tag_name(n);
    if ((tag != "iframe" && tag != "frame") || f->doc == nullptr || !is_connected(n)) return nullptr;
    auto it = f->children.find(n);
    Frame *child = it != f->children.end() ? it->second : nullptr;
    if (child == nullptr) {
        if (live_frames() >= static_cast<size_t>(opt.max_frames) + 1) return nullptr;
        child = new_frame(f, n);
    }
    // about:blank until something loads in it, as in browsers.
    if (child->ctx == nullptr) {
        const std::string blank;
        load_frame(child, "about:blank", &blank, {});
    }
    return child->ctx != nullptr ? child : nullptr;
}

void Browser::Impl::load_element(Frame *f, lxb_dom_node_t *n, Frame *child) {
    const auto at = f->children.find(n);
    if (at == f->children.end() || at->second != child || !child->pending) return;
    child->pending = false;
    std::string url = has_attr(n, "src") ? f->resolve(attr(n, "src")) : std::string();
    std::string markup;
    bool local = has_attr(n, "srcdoc");
    if (local) {
        markup = attr(n, "srcdoc");
        url = "about:srcdoc";
    } else if (url.rfind("data:", 0) == 0 || url.rfind("blob:", 0) == 0) {
        // The page's own: the prelude has the blobs, and makes a document of what is not HTML.
        local = true;
        JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "frameMarkup");
        JSValue u = JS_NewStringLen(f->ctx, url.data(), url.size());
        JSValue r = JS_Call(f->ctx, fn, JS_UNDEFINED, 1, &u);
        if (JS_IsString(r)) markup = js_string(f->ctx, r);
        else if (JS_IsException(r)) report_exception(f);
        JS_FreeValue(f->ctx, r);
        JS_FreeValue(f->ctx, u);
        JS_FreeValue(f->ctx, fn);
    } else if (url.rfind("http", 0) != 0) {
        return;
    }
    const uint64_t navigation = ++child->navigation;
    if (local) {
        teardown(child);
        load_frame(child, url, &markup, {});
        return;
    }
    // The page goes on while it is on its way, and the frame stays as it is.
    start_request(child, RequestKind::Frame, document_request(child, url, {}, nullptr), nullptr, [this, child, url, navigation](HttpResponse &r) {
        if (child->navigation != navigation || child->parent == nullptr || child->parent->ctx == nullptr) return;
        teardown(child);
        load_frame(child, url, nullptr, {}, nullptr, &r);
    });
}

void Browser::Impl::unload(Frame *f, lxb_dom_node_t *element) {
    const auto it = f->children.find(element);
    if (it == f->children.end()) return;
    Frame *child = it->second;
    f->children.erase(it);
    forget_views(child);
    child->parent = nullptr;
    child->element = nullptr;
    child->pending = false;
    // Before anything else runs, but not now: the script that removed it can be its own.
    tasks.push_front(Task{nullptr, 0, [this, child] { teardown(child); }});
}

void Browser::Impl::leaving(Frame *f, lxb_dom_node_t *node, bool inside) {
    if (f->children.empty()) return;
    std::vector<lxb_dom_node_t *> gone;
    for (const auto &[el, child] : f->children) {
        (void)child;
        for (lxb_dom_node_t *p = el; p != nullptr; p = p->parent != nullptr ? p->parent : shadow_host(p)) {
            if (p != node) continue;
            if (!inside || p != el) gone.push_back(el);
            break;
        }
    }
    for (lxb_dom_node_t *el : gone) unload(f, el);
}

void Browser::Impl::fire_blank_loads() {
    if (blank_loads.empty() && inline_scripts.empty()) return;
    const bool was_nested = nested;
    nested = true;
    while (!inline_scripts.empty()) {
        const auto [f, el] = inline_scripts.front();
        inline_scripts.erase(inline_scripts.begin());
        lxb_dom_node_t *n = node_of(this, el);
        Frame *running = active;
        if (n != nullptr && f->ctx != nullptr && is_connected(n)) run_script(f, n);
        active = running;
        JS_FreeValueRT(rt, el);
    }
    while (!blank_loads.empty()) {
        const auto [f, el] = blank_loads.back();
        blank_loads.pop_back();
        // The element may have left, or been given something to load, by now.
        lxb_dom_node_t *n = node_of(this, el);
        const auto it = n != nullptr ? f->children.find(n) : f->children.end();
        if (n != nullptr && is_connected(n) && (it == f->children.end() || !it->second->pending)) fire(f, el, "load");
        JS_FreeValueRT(rt, el);
    }
    nested = was_nested;
}

void Browser::Impl::teardown(Frame *f) {
    for (auto &[target, view] : f->views) {
        (void)target;
        JS_FreeValue(f->ctx, view);
    }
    f->views.clear();
    if (f->doc == nullptr && f->ctx == nullptr) return;
    if (active == f) active = nullptr;
    ++f->generation;
    for (auto &[node, id] : f->media_ids) {
        (void)node;
        if (opt.media) opt.media->unload(id);
        media.erase(id);
        mse.erase(id);
    }
    f->media_ids.clear();
    f->canvases.clear();
    f->chosen_images.clear();
    f->slot_hosts.clear();
    f->values.clear();
    f->carets.clear();
    f->focused = f->hovered = f->pressed = nullptr;
    f->layers.clear();
    f->scripted.clear();
    f->imports.clear();
    f->modules = std::make_shared<ModuleLoads>();
    f->scopes.clear();
    ++dom_version;
    forget_shadow_roots(f);
    f->end_streams();
    for (auto &[id, s] : f->sockets) {
        (void)id;
        s->stop();
        ended_sockets.push_back(s);
    }
    f->sockets.clear();
    std::erase_if(ports, [f](const auto &p) { return p.second.owner == f; });
    rejections.erase(std::remove_if(rejections.begin(), rejections.end(), [f](const Rejection &r) { return r.frame == f; }), rejections.end());
    for (auto &[el, child] : f->children) {
        (void)el;
        forget_views(child);
        child->pending = false;
        teardown(child);
        child->parent = nullptr;
    }
    f->children.clear();
    f->observed = false;
    for (auto &[id, w] : f->workers) {
        (void)id;
        teardown(w);
    }
    f->workers.clear();
    // Images still loading for this page hold its scripts' callbacks: drop them (a load that finishes later
    // finds nothing to answer).
    for (auto it = image_loads.begin(); it != image_loads.end();) {
        if (!it->second.done && it->second.frame == f) it = image_loads.erase(it);
        else ++it;
    }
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
        if (!JS_IsUndefined(f->window_properties)) {
            JS_SetOpaque(f->window_properties, nullptr);
            JS_FreeValue(f->ctx, f->window_properties);
            f->window_properties = JS_UNDEFINED;
        }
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
        wasm_end(f->wasm);
        f->wasm.reset();
    }
    f->wrappers.clear();
    f->kept.clear();
    f->protos.clear();
    f->started_scripts.clear();
    f->script_loads.clear();
    f->async_scripts.clear();
    f->ordered_scripts.clear();
    f->not_async.clear();
    f->links.clear();
    f->load_waits = 0;
    f->on_complete = nullptr;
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

void Browser::Impl::navigate(Frame *f, const std::string &url, std::shared_ptr<const FormPost> form,
                             std::shared_ptr<const std::string> html, const std::string &by) {
    // As a task, so the script that asked finishes first; later script work in that document is dropped.
    Frame *parent = f->parent;
    lxb_dom_node_t *element = f->element;
    // A form's POST goes to the server with the origin of the document that sent it.
    const std::string origin = !form ? std::string() : by.empty() ? url_origin(f->url) : by;
    post(f, [this, f, url, parent, element, form, origin, html] {
        ++f->navigation;
        teardown(f);
        f->parent = parent;
        f->element = element;
        if (parent != nullptr) parent->children[element] = f;
        std::vector<std::pair<std::string, std::string>> headers;
        if (form && origin != "null") headers.emplace_back("Origin", origin);
        load_frame(f, url, html.get(), headers, form.get());
    });
}

// The main document with the app's markup is that markup again, not a fetch of its URL.
void Browser::Impl::reload(Frame *f) {
    if (f == nullptr || f->url.empty()) return;
    f->reloading = true;
    navigate(f, f->url, nullptr, f == main ? main_html : nullptr);
}

void Browser::reload() {
    Impl *b = impl_.get();
    if (b->main != nullptr) b->reload(b->main);
}

HttpRequest Browser::Impl::document_request(Frame *f, const std::string &url, const std::vector<std::pair<std::string, std::string>> &headers, const FormPost *form) {
    HttpRequest req;
    req.url = url;
    req.headers = headers;
    if (f->reloading) req.headers.emplace_back("Cache-Control", "max-age=0");
    f->reloading = false;
    if (form != nullptr) {
        req.method = "POST";
        req.body = form->body;
        req.headers.emplace_back("Content-Type", form->type);
    }
    if (f->parent != nullptr && !f->parent->referrer().empty()) req.headers.emplace_back("Referer", f->parent->referrer());
    req.headers.emplace_back("Accept", "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8");
    return req;
}

void Browser::Impl::load_frame(Frame *f, const std::string &url, const std::string *srcdoc,
                               const std::vector<std::pair<std::string, std::string>> &headers, const FormPost *form, HttpResponse *given) {
    std::string html;
    f->url = url;
    f->no_scripts = f->parent != nullptr && f->parent->no_scripts;
    f->sandbox_origin = f->parent != nullptr && f->parent->sandbox_origin;
    if (f->element != nullptr && has_attr(f->element, "sandbox")) {
        std::string allowed = " " + attr(f->element, "sandbox") + " ";
        for (char &c : allowed) c = std::isspace(static_cast<unsigned char>(c)) ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (allowed.find(" allow-scripts ") == std::string::npos) f->no_scripts = true;
        if (allowed.find(" allow-same-origin ") == std::string::npos) f->sandbox_origin = true;
    }
    f->own_origin = f->sandbox_origin || url.rfind("data:", 0) == 0;
    if (f == main) main_html = srcdoc != nullptr ? std::make_shared<const std::string>(*srcdoc) : nullptr;
    const bool top = f == main && interactive;
    if (f == main && opt.user_agent_for) {
        if (usual_user_agent.empty()) usual_user_agent = opt.user_agent;
        const std::string other = opt.user_agent_for(url);
        opt.user_agent = other.empty() ? usual_user_agent : other;
    }
    if (top && opt.on_load_started) opt.on_load_started(url);
    if (srcdoc != nullptr) {
        html = *srcdoc;
    } else {
        HttpResponse r = given != nullptr ? std::move(*given)
                                          : fetch(f, f->parent == nullptr ? RequestKind::Document : RequestKind::Frame, document_request(f, url, headers, form));
        if (r.status == 0 && f == main && result != nullptr) result->error = r.error.empty() ? "no response" : r.error;
        if (r.status != 0) {
            f->url = r.url;
            html = std::move(r.body);
            if (f == main && result != nullptr) result->ok = true;
            if (top && f->url != url) url_changed(f);  // redirected
        } else if (top && opt.on_load_finished) {
            opt.on_load_finished(url, r.error.empty() ? "no response" : r.error);
        }
    }
    // about:srcdoc and about:blank documents take their base from the parent, as in browsers.
    f->base_url = (f->url.rfind("about:", 0) == 0 && f->parent != nullptr) ? f->parent->base_url : f->url;
    if (f->url.rfind("blob:", 0) == 0) f->base_url = f->url.substr(5);

    f->doc = lxb_html_document_create();
    lxb_html_document_scripting_set(f->doc, true);  // <noscript> is a text: one in the head with an image would end it
    lxb_dom_document_t *dd = lxb_dom_interface_document(f->doc);
    if (g_lexbor_destroy == nullptr) g_lexbor_destroy = dd->destroy_interface;
    dd->destroy_interface = on_destroy;
    dd->user = f;
    if (!parser) {
        lxb_html_parser_t *p = lxb_html_parser_create();
        if (lxb_html_parser_init(p) != LXB_STATUS_OK) throw std::bad_alloc();
        parser = std::shared_ptr<void>(p, [](void *q) { lxb_html_parser_unref(static_cast<lxb_html_parser_t *>(q)); });
    }
    dd->parser = lxb_html_parser_ref(static_cast<lxb_html_parser_t *>(parser.get()));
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
    dom_changed(f);
    if (new_document) new_document(f);
    setup_context(f);
    if (f->ctx == nullptr) return;
    if (top) run_user_script(f, user_start, "lwv:user-start");

    f->parsing = true;
    run_parser_scripts(f);
    f->parsing = false;
    if (f->ctx == nullptr) return;
    connected(f, root, false);  // iframes and media in the markup; every script has run by now
    fire_blank_loads();
    if (f->ctx == nullptr) return;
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
    if (url == "about:blank" && f->element != nullptr) return ready(f, "complete");  // there at once; its element's "load" has fired
    f->on_complete = [this, f, ready] {
        ready(f, "complete");
        if (f == main && interactive) run_user_script(f, user_end, "lwv:user-end");
        if (f == main && interactive && opt.on_load_finished) opt.on_load_finished(f->url, "");
        Frame *parent = f->parent;  // the load event can remove the frame
        if (parent != nullptr && parent->ctx != nullptr && f->element != nullptr) {
            JSValue el = wrap(parent, f->element);
            fire(parent, el, "load");
            JS_FreeValue(parent->ctx, el);
        }
    };
    if (f->load_waits == 0) post(f, std::move(f->on_complete)), f->on_complete = nullptr;
}

// A worker: an empty document under its creator, the prelude in worker form, then its script.
void Browser::Impl::start_worker(Frame *w, const std::string &url, const std::string &code) {
    w->url = url;
    w->base_url = url;
    w->doc = lxb_html_document_create();
    lxb_dom_document_t *dd = lxb_dom_interface_document(w->doc);
    if (g_lexbor_destroy == nullptr) g_lexbor_destroy = dd->destroy_interface;
    dd->destroy_interface = on_destroy;
    dd->user = w;
    static const char kEmpty[] = "<!doctype html><html><head></head><body></body></html>";
    lxb_html_document_parse(w->doc, reinterpret_cast<const lxb_char_t *>(kEmpty), sizeof(kEmpty) - 1);
    setup_context(w);
    if (w->ctx == nullptr) return;
    call_hook(w, "workerScope", JS_UNDEFINED);
    JSValue r = JS_Eval(w->ctx, code.data(), code.size(), url.c_str(), JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        // to the worker's log, and as an "error" event on its Worker object
        JSValue e = JS_GetException(w->ctx);
        const std::string message = js_string(w->ctx, e);
        JS_Throw(w->ctx, e);
        report_exception(w, "worker: ");
        Frame *p = w->parent;
        const int id = w->worker_id;
        post(p, [this, p, id, message] {
            if (p->ctx == nullptr || !p->workers.count(id)) return;
            JSValue a = JS_NewArray(p->ctx);
            JS_SetPropertyUint32(p->ctx, a, 0, JS_NewInt32(p->ctx, id));
            JS_SetPropertyUint32(p->ctx, a, 1, JS_NewStringLen(p->ctx, message.data(), message.size()));
            call_hook(p, "workerFailed", a);
            JS_FreeValue(p->ctx, a);
        });
    }
    JS_FreeValue(w->ctx, r);
    run_jobs();
}

// What a script's compiled form is kept under: the form is this build of QuickJS's own, so that is in it; the
// script's digest is too, so another script never gets it, whatever its URL.
static std::string compiled_key(const std::string &name, const char *code, size_t size) {
    static const char *hex = "0123456789abcdef";
    std::string sum;
    for (const unsigned char c : crypto::digest(crypto::Hash::Sha256, std::string(code, size))) {
        sum += hex[c >> 4];
        sum += hex[c & 15];
    }
    return "compiled " LWV_QUICKJS_ID " " + std::to_string(sizeof(void *)) + " " + sum + " " + name;
}

void Browser::Impl::end_worker(Frame *parent, int id) {
    auto it = parent->workers.find(id);
    if (it == parent->workers.end()) return;
    Frame *w = it->second;
    parent->workers.erase(it);
    teardown(w);
}

// Compiled once, then read by each document, which takes a fraction of the time. Without its source: its
// functions are the browser's own, whose text is "function name() { [native code] }" by the standard.
static JSValue prelude(JSContext *ctx, HttpCache *cache) {
    JS_SetRegExpQuietScript(ctx, "lwv:prelude");  // the page's RegExp.$1 is of its own matches
    static std::mutex mutex;
    static std::vector<uint8_t> compiled;
    std::lock_guard<std::mutex> lock(mutex);
    std::string key, kept;
    if (compiled.empty() && cache != nullptr) {
        key = compiled_key("lwv:prelude", kPrelude, sizeof(kPrelude) - 1);
        if (cache->load(key, &kept)) compiled.assign(kept.begin(), kept.end());
    }
    if (compiled.empty()) {
        JSValue code = JS_Eval(ctx, kPrelude, sizeof(kPrelude) - 1, "lwv:prelude", JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(code)) return code;
        size_t size = 0;
        uint8_t *bytes = JS_WriteObject(ctx, &size, code, JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_STRIP_SOURCE);
        JS_FreeValue(ctx, code);
        if (bytes == nullptr) return JS_EXCEPTION;
        compiled.assign(bytes, bytes + size);
        js_free(ctx, bytes);
        if (cache != nullptr) cache->save(key, std::string(compiled.begin(), compiled.end()));
    }
    JSValue code = JS_ReadObject(ctx, compiled.data(), compiled.size(), JS_READ_OBJ_BYTECODE);
    return JS_IsException(code) ? code : JS_EvalFunction(ctx, code);
}

void Browser::Impl::setup_context(Frame *f) {
    f->ctx = JS_NewContext(rt);
    JS_SetContextOpaque(f->ctx, f);
    JSValue nat = JS_NewObject(f->ctx);
    JS_SetPropertyFunctionList(f->ctx, nat, kNative, sizeof(kNative) / sizeof(kNative[0]));
    JS_SetPropertyStr(f->ctx, nat, "userAgent", JS_NewString(f->ctx, opt.user_agent.c_str()));
    JS_SetPropertyStr(f->ctx, nat, "isTop", JS_NewBool(f->ctx, f->parent == nullptr));
    JS_SetPropertyStr(f->ctx, nat, "frameId", JS_NewInt32(f->ctx, f->id));
    JS_SetPropertyStr(f->ctx, nat, "isWorker", JS_NewBool(f->ctx, f->worker));
    JS_SetPropertyStr(f->ctx, nat, "mediaHost", JS_NewBool(f->ctx, opt.media != nullptr));
    // A frame's viewport is its element's box; with nothing laid out, what its attributes say.
    FrameView view{static_cast<double>(opt.viewport_width), static_cast<double>(opt.viewport_height)};
    if (f->parent != nullptr && !f->worker && f->element != nullptr) {
        if (frame_view) {
            view = frame_view(f);
        } else {
            const std::string w = attr(f->element, "width"), h = attr(f->element, "height");
            if (!w.empty() && w.find_first_not_of("0123456789") == std::string::npos) view.w = std::atoi(w.c_str());
            if (!h.empty() && h.find_first_not_of("0123456789") == std::string::npos) view.h = std::atoi(h.c_str());
        }
    }
    JS_SetPropertyStr(f->ctx, nat, "viewportWidth", JS_NewInt32(f->ctx, static_cast<int>(std::lround(view.w))));
    JS_SetPropertyStr(f->ctx, nat, "viewportHeight", JS_NewInt32(f->ctx, static_cast<int>(std::lround(view.h))));
    JS_SetPropertyStr(f->ctx, nat, "screenWidth", JS_NewInt32(f->ctx, opt.viewport_width));
    JSValue all = JS_NewObject(f->ctx);  // document.all: an object that says it is undefined
    JS_SetIsHTMLDDA(f->ctx, all);
    JS_SetPropertyStr(f->ctx, nat, "documentAll", all);
    JS_SetPropertyStr(f->ctx, nat, "drawn", JS_NewBool(f->ctx, frame_view != nullptr));
    JS_SetPropertyStr(f->ctx, nat, "domStorage", JS_NewBool(f->ctx, opt.dom_storage));
    crypto::install(f->ctx, nat);
    f->wasm = wasm_begin(f->ctx, nat, [this] { return !out_of_time(); });
    {
        auto host = std::make_shared<CanvasHost>();
        if (canvas_text)
            host->text = [this, f](const canvas::Font &font, const std::string &text, float scale, std::vector<canvas::Glyph> *glyphs) {
                return canvas_text ? canvas_text(f, font, text, scale, glyphs) : canvas::TextSize{};
            };
        host->color = [this](const std::string &css, canvas::Rgba *out) { return css_color && css_color(css, out); };
        host->image = [this](const std::string &url) { return canvas_image ? canvas_image(url) : nullptr; };
        canvas_begin(f->ctx, nat, std::move(host));
    }
    install_dom(this, f, nat);
    JSValue fn = prelude(f->ctx, cache.get());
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
    const bool element = node->type == LXB_DOM_NODE_TYPE_ELEMENT;
    const int space = !element || node->ns == LXB_NS_HTML ? 0 : node->ns == LXB_NS_SVG ? 1 : node->ns == LXB_NS_MATH ? 2 : 3;
    const std::string key = std::to_string(node->type) + ":" + std::to_string(space) + tag_name(node);
    JSValue proto;
    if (auto p = f->protos.find(key); p != f->protos.end()) {
        proto = p->second;
    } else {
        JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "proto");
        JSValue args[3] = {JS_NewInt32(f->ctx, node->type), JS_NewString(f->ctx, tag_name(node).c_str()), JS_NewInt32(f->ctx, space)};
        proto = JS_Call(f->ctx, fn, JS_UNDEFINED, 3, args);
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

void Browser::Impl::call_hook(Frame *f, const char *name, JSValue arg) {
    if (f->ctx == nullptr || JS_IsUndefined(f->hooks)) return;
    JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, name);
    JSValue a = JS_DupValue(f->ctx, arg);
    JSValue r = JS_Call(f->ctx, fn, JS_UNDEFINED, 1, &a);
    if (JS_IsException(r)) report_exception(f);
    JS_FreeValue(f->ctx, r);
    JS_FreeValue(f->ctx, a);
    JS_FreeValue(f->ctx, fn);
}

void Browser::Impl::fire(Frame *f, JSValue target, const char *type) {
    if (f->ctx == nullptr || JS_IsUndefined(f->hooks)) return;
    Frame *running = active;
    active = f;
    JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "fire");
    JSValue args[2] = {JS_DupValue(f->ctx, target), JS_NewString(f->ctx, type)};
    JSValue r = JS_Call(f->ctx, fn, JS_UNDEFINED, 2, args);
    if (JS_IsException(r)) report_exception(f);
    JS_FreeValue(f->ctx, r);
    JS_FreeValue(f->ctx, args[0]);
    JS_FreeValue(f->ctx, args[1]);
    JS_FreeValue(f->ctx, fn);
    run_jobs();
    active = running;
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

// A script or module (type) from the network, compiled or as it was kept: reading that takes a tenth of the time.
// A module's imports are there then too.
JSValue Browser::Impl::compile_kept(JSContext *ctx, const std::string &code, const std::string &filename, int type) {
    constexpr size_t kLeast = 16384;  // smaller ones compile in no time
    if (!cache || code.size() < kLeast) return JS_Eval(ctx, code.c_str(), code.size(), filename.c_str(), type | JS_EVAL_FLAG_COMPILE_ONLY);
    const std::string key = compiled_key(filename, code.data(), code.size());
    std::string kept;
    JSValue fn = JS_UNDEFINED;
    if (cache->load(key, &kept)) {
        fn = JS_ReadObjectWithSource(ctx, reinterpret_cast<const uint8_t *>(kept.data()), kept.size(), JS_READ_OBJ_BYTECODE, code.data(), code.size());
        if (JS_IsException(fn)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            fn = JS_UNDEFINED;
        } else if (type == JS_EVAL_TYPE_MODULE && JS_ResolveModule(ctx, fn) < 0) {
            return JS_EXCEPTION;
        }
    }
    if (JS_IsUndefined(fn)) {
        fn = JS_Eval(ctx, code.c_str(), code.size(), filename.c_str(), type | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(fn)) return fn;
        size_t size = 0;
        if (uint8_t *bytes = JS_WriteObject(ctx, &size, fn, JS_WRITE_OBJ_BYTECODE | JS_WRITE_OBJ_SOURCE_REF)) {
            cache->save(key, std::string(reinterpret_cast<const char *>(bytes), size));
            js_free(ctx, bytes);
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    return fn;
}

bool Browser::Impl::eval_kept(Frame *f, const std::string &code, const std::string &filename) {
    active = f;
    JSContext *ctx = f->ctx;
    JSValue fn = compile_kept(ctx, code, filename, JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(fn)) {
        report_exception(f);
        return false;
    }
    JSValue r = JS_EvalFunction(ctx, fn);
    if (JS_IsException(r)) {
        report_exception(f);
        return false;
    }
    JS_FreeValue(ctx, r);
    return true;
}

void Browser::Impl::report_rejections() {
    const std::vector<Rejection> now = std::move(rejections);
    rejections.clear();
    for (const Rejection &r : now) {
        if (r.frame->ctx == nullptr) continue;
        JS_Throw(r.frame->ctx, JS_DupValue(r.frame->ctx, r.reason->v));
        report_exception(r.frame, "Uncaught (in promise) ", r.promise->v);
    }
}

void Browser::Impl::run_jobs() {
    if (nested) return;
    for (int i = 0; i < 100000 && !out_of_time(); ++i) {
        JSContext *c = nullptr;
        const int r = JS_ExecutePendingJob(rt, &c);
        if (r == 0) {
            if (rejections.empty()) break;
            report_rejections();  // which can make more jobs
            continue;
        }
        if (r < 0 && c != nullptr) report_exception(frame_of_ctx(c));
    }
}

void Browser::Impl::report_exception(Frame *f, const char *prefix, JSValueConst promise) {
    JSValue e = JS_GetException(f->ctx);
    std::string text = prefix + js_string(f->ctx, e);
    if (JS_IsObject(e)) {
        JSValue stack = JS_GetPropertyStr(f->ctx, e, "stack");
        if (JS_IsString(stack)) text += "\n" + js_string(f->ctx, stack);
        JS_FreeValue(f->ctx, stack);
    }
    // to the page too (window "error"), unless this is an error in the page's own error handling
    static int depth = 0;
    if (depth == 0 && !JS_IsUndefined(f->hooks)) {
        ++depth;
        if (JS_IsUndefined(promise)) {
            call_hook(f, "uncaught", e);
        } else {
            JSValue pair = JS_NewArray(f->ctx);
            JS_SetPropertyUint32(f->ctx, pair, 0, JS_DupValue(f->ctx, promise));
            JS_SetPropertyUint32(f->ctx, pair, 1, JS_DupValue(f->ctx, e));
            call_hook(f, "rejected", pair);
            JS_FreeValue(f->ctx, pair);
        }
        --depth;
    }
    JS_FreeValue(f->ctx, e);
    if (result != nullptr && result->script_errors.size() < 200) result->script_errors.push_back(f->url + ": " + text);
    if (interactive && result != nullptr && result->script_errors.size() >= 200) result->script_errors.erase(result->script_errors.begin());
    if (opt.on_console) opt.on_console("error", text);
}

std::shared_ptr<ScriptLoad> Browser::Impl::load_script(Frame *f, lxb_dom_node_t *script) {
    const std::string url = f->resolve(attr(script, "src"));
    auto &known = f->script_loads[script];
    if (known && known->url == url) return known;  // else its src, or <base>, changed since
    auto load = known = std::make_shared<ScriptLoad>();
    load->url = url;
    bool is_module = false;
    const bool ahead = runnable_type(script, &is_module) && is_module;
    auto finish = [load, ahead, all = f->modules](HttpResponse r) {
        std::vector<std::string> names;
        if (ahead && r.status >= 200 && r.status < 300) names = imports_of(r.body);
        {
            std::lock_guard<std::mutex> lock(load->mutex);
            load->response = std::move(r);
            load->done = true;
        }
        if (!names.empty()) {
            std::lock_guard<std::mutex> lock(all->mutex);
            all->found.emplace_back(load->url, std::move(names));
        }
        load->arrived.notify_all();
    };
    if (url.empty()) {
        finish({});
        return load;
    }
    if (url.rfind("data:", 0) == 0) {
        HttpResponse r;
        r.status = 200;
        r.body = data_url_bytes(url);
        finish(std::move(r));
        return load;
    }
    HttpRequest req;
    req.url = url;
    if (!f->referrer().empty()) req.headers.emplace_back("Referer", f->referrer());
    start_request(f, RequestKind::Script, std::move(req), [finish](const std::shared_ptr<HttpResponse> &r) { finish(std::move(*r)); },
                  [this, f, gen = f->generation](HttpResponse &) {
                      if (f->ctx != nullptr && f->generation == gen) run_arrived(f);
                  });
    return load;
}

std::shared_ptr<ScriptLoad> Browser::Impl::want_module(Frame *f, const std::string &url) {
    auto &load = f->modules->loads[url];
    if (load) return load;
    f->modules->known.insert(url);
    f->modules->missing.insert(url);
    load = std::make_shared<ScriptLoad>();
    load->url = url;
    HttpRequest req;
    req.url = url;
    if (!f->referrer().empty()) req.headers.emplace_back("Referer", f->referrer());
    const auto keep = load;
    start_request(f, RequestKind::Script, std::move(req),
                  [load = keep, all = f->modules](const std::shared_ptr<HttpResponse> &r) {
                      std::vector<std::string> names;
                      if (r->status >= 200 && r->status < 300) names = imports_of(r->body);
                      {
                          std::lock_guard<std::mutex> lock(load->mutex);
                          load->response = std::move(*r);
                          load->done = true;
                      }
                      load->arrived.notify_all();
                      {
                          std::lock_guard<std::mutex> lock(all->mutex);
                          all->found.emplace_back(load->url, std::move(names));
                      }
                      all->came.notify_all();
                  },
                  [this, f, gen = f->generation](HttpResponse &) {
                      if (f->ctx == nullptr || f->generation != gen) return;
                      active = f;
                      follow_modules(f);
                      const auto all = f->modules;
                      finish_imports(f);
                      if (f->ctx != nullptr && f->modules == all) run_arrived(f);
                  });
    return keep;
}

void Browser::Impl::want_imports(Frame *f, const std::string &base, const std::vector<std::string> &names) {
    for (const std::string &name : names) {
        std::string url;
        if (!resolve_module(f, name, base, &url) || url.rfind("http", 0) != 0) continue;
        f->modules->imports[base].push_back(url);
        if (!f->modules->known.count(url)) want_module(f, url);
    }
}

void Browser::Impl::follow_modules(Frame *f) {
    std::vector<std::pair<std::string, std::vector<std::string>>> found;
    {
        std::lock_guard<std::mutex> lock(f->modules->mutex);
        found.swap(f->modules->found);
    }
    for (const auto &[base, names] : found) {
        f->modules->missing.erase(base);
        want_imports(f, base, names);
    }
}

// Whether a module and all it imports, as far as their beginnings tell, has come.
static bool module_here(const ModuleLoads &all, const std::string &root) {
    std::set<std::string> seen{root};
    std::vector<std::string> left{root};
    while (!left.empty()) {
        const std::string url = std::move(left.back());
        left.pop_back();
        if (all.missing.count(url)) return false;
        if (const auto it = all.imports.find(url); it != all.imports.end())
            for (const auto &next : it->second)
                if (seen.insert(next).second) left.push_back(next);
    }
    return true;
}

void Browser::Impl::finish_imports(Frame *f) {
    const auto all = f->modules;
    const auto here = [&](const std::string &root) { return module_here(*all, root); };
    for (size_t i = 0; i < all->waiting.size();) {
        if (!here(all->waiting[i].url)) {
            ++i;
            continue;
        }
        const ModuleLoads::Waiting w = all->waiting[i];
        all->waiting.erase(all->waiting.begin() + static_cast<std::ptrdiff_t>(i));
        if (interactive) deadline_ms = now_ms() + opt.script_timeout_ms;
        JSContext *ctx = f->ctx;
        finish_import(ctx, JS_DupValue(ctx, w.token->v), w.base.c_str(), w.name.c_str());
        run_jobs();
        if (f->ctx != ctx || f->modules != all) return;  // it left the page
        i = 0;  // (more may have come and gone)
    }
}

static bool has_arrived(ScriptLoad &load) {
    std::lock_guard<std::mutex> lock(load.mutex);
    return load.done;
}

void Browser::Impl::script_done(Frame *f) {
    if (--f->load_waits > 0 || !f->on_complete) return;
    post(f, std::move(f->on_complete));
    f->on_complete = nullptr;
}

// Whether a script can run now: its file is there and, for a module, all it imports. (What was missed of those, and only
// that, is waited for as it runs.)
bool Browser::Impl::script_ready(Frame *f, lxb_dom_node_t *n) {
    bool module = false;
    const bool external = has_attr(n, "src"), runs = runnable_type(n, &module);
    std::string name = f->url + "#" + std::to_string(reinterpret_cast<uintptr_t>(n)), code;
    if (external) {
        const auto load = load_script(f, n);
        std::lock_guard<std::mutex> lock(load->mutex);
        if (!load->done) return false;
        if (!runs || !module) return true;
        name = load->url;
        if (!f->modules->looked.count(name)) code = load->response.body;
    } else if (!runs || !module) {
        return true;
    } else if (!f->modules->looked.count(name)) {
        code = text_content(n);
    }
    if (f->modules->looked.insert(name).second) {
        const std::vector<std::string> names = imports_of(code);
        for (const auto &one : names) {
            std::string url;
            if (!resolve_module(f, one, external ? name : f->base_url, &url) || url.rfind("http", 0) != 0) continue;
            f->modules->imports[name].push_back(url);
            if (!f->modules->known.count(url)) want_module(f, url);
        }
    }
    follow_modules(f);
    return module_here(*f->modules, name);
}

// The scripts that need not wait for others, as they arrive, and the ordered ones up to the first on its way.
void Browser::Impl::run_arrived(Frame *f) {
    auto run = [this, f](lxb_dom_node_t *n) {
        run_script(f, n);
        if (f->ctx != nullptr) script_done(f);
    };
    for (bool ran = true; ran && f->ctx != nullptr;) {
        ran = false;
        for (size_t i = 0; i < f->async_scripts.size(); ++i) {
            lxb_dom_node_t *n = f->async_scripts[i];
            if (!script_ready(f, n)) continue;
            f->async_scripts.erase(f->async_scripts.begin() + static_cast<std::ptrdiff_t>(i));
            run(n);
            ran = true;
            break;  // it may have changed the list
        }
        if (ran || f->ctx == nullptr || f->ordered_scripts.empty()) continue;
        lxb_dom_node_t *n = f->ordered_scripts.front();
        if (!script_ready(f, n)) continue;
        f->ordered_scripts.pop_front();
        run(n);
        ran = true;
    }
}

// Until it is there; the scripts that wait for nobody run meanwhile, as in browsers.
void Browser::Impl::wait_script(Frame *f, ScriptLoad &load) {
    const int64_t from = now_ms();
    int64_t busy = 0;
    while (!has_arrived(load) && !stop_requested && (interactive || !out_of_time()) && f->ctx != nullptr) {
        const int64_t at = now_ms();
        if (interactive) deadline_ms = at + opt.script_timeout_ms;  // it limits scripts, not the network
        follow_modules(f);
        run_arrived(f);
        busy += now_ms() - at;
        std::unique_lock<std::mutex> lock(load.mutex);
        load.arrived.wait_for(lock, std::chrono::milliseconds(20), [&load] { return load.done; });
    }
    if (now_ms() - from - busy > 0) last_activity_ms = now_ms();
    waited("script", load.url, now_ms() - from - busy);
    if (interactive) deadline_ms = now_ms() + opt.script_timeout_ms;
}

void Browser::Impl::run_parser_scripts(Frame *f) {
    ++tree_version;  // (what the parser has added)
    lxb_dom_node_t *root = lxb_dom_interface_node(f->doc);
    std::deque<lxb_dom_node_t *> deferred;
    uint64_t seen = 0;
    for (lxb_dom_node_t *n = root; n != nullptr && !f->no_scripts;) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && n->local_name == LXB_TAG_LINK && has_attr(n, "href")) {
            if (attr(n, "rel") == "modulepreload") want_imports(f, f->base_url, {f->resolve(attr(n, "href"))});
            link_changed(f, n);
        }
        if (n->first_child != nullptr) {
            n = n->first_child;
        } else {
            while (n != nullptr && n->next == nullptr) n = n->parent;
            if (n != nullptr) n = n->next;
        }
    }
    // Looks through the document: the files of all its scripts are asked for, and those to run as they arrive
    // or at the end are put aside. Gives the first of the others.
    auto look = [&]() -> lxb_dom_node_t * {
        lxb_dom_node_t *next = nullptr;
        const bool all = seen != f->dom_version + 1;  // else it looked since the last change
        seen = f->dom_version + 1;
        for (lxb_dom_node_t *n = root; n != nullptr && (all || next == nullptr);) {
            bool module = false;
            if (tag_name(n) == "script" && !f->started_scripts.count(n)) {
                f->not_async.insert(n);
                const bool runs = !f->no_scripts && runnable_type(n, &module);
                const bool external = has_attr(n, "src");
                if (runs && external) load_script(f, n);
                if (runs && (external || module) && has_attr(n, "async")) {
                    f->started_scripts.insert(n);
                    f->async_scripts.push_back(n);
                    ++f->load_waits;
                } else if (runs && (module || (external && has_attr(n, "defer")))) {
                    f->started_scripts.insert(n);
                    deferred.push_back(n);
                } else if (next == nullptr) {
                    next = n;
                }
            }
            if (n->first_child != nullptr) {
                n = n->first_child;
            } else {
                while (n != nullptr && n->next == nullptr) n = n->parent;
                if (n != nullptr) n = n->next;
            }
        }
        return next;
    };
    auto run = [&](lxb_dom_node_t *n) {
        f->started_scripts.insert(n);
        bool module = false;
        if (has_attr(n, "src") && !f->no_scripts && runnable_type(n, &module)) {
            const auto load = load_script(f, n);
            wait_script(f, *load);
            if (f->ctx == nullptr) return;
        }
        if (wait_for_styles) {
            wait_for_styles(f);
            if (interactive) deadline_ms = now_ms() + opt.script_timeout_ms;  // it limits scripts, not the network
        }
        run_script(f, n);
    };
    while (f->ctx != nullptr && !out_of_time()) {
        lxb_dom_node_t *next = look();
        if (next == nullptr && !deferred.empty()) {
            next = deferred.front();
            deferred.pop_front();
        }
        if (next == nullptr) break;
        run(next);
    }
    if (f->ctx != nullptr) run_arrived(f);
}

void Browser::Impl::run_script(Frame *f, lxb_dom_node_t *script) {
    f->started_scripts.insert(script);
    bool module = false;
    if (!f->no_scripts && import_map(script)) {
        add_import_map(f, text_content(script));
        return;
    }
    if (f->no_scripts || !runnable_type(script, &module)) return;
    std::string code, name;
    bool keep = false;
    const bool external = has_attr(script, "src");
    if (external) {
        const auto load = load_script(f, script);
        f->script_loads.erase(script);
        std::lock_guard<std::mutex> lock(load->mutex);
        name = load->url;
        if (!load->done || load->response.status < 200 || load->response.status >= 300) {
            JSValue el = wrap(f, script);
            fire(f, el, "error");
            JS_FreeValue(f->ctx, el);
            return;
        }
        code = std::move(load->response.body);
        keep = HttpCache::keepable(load->response);
    } else {
        code = text_content(script);
        name = f->url;
    }
    if (f->ctx == nullptr) return;
    lxb_dom_node_t *previous = f->current_script;
    f->current_script = module ? nullptr : script;
    active = f;
    if (module) {
        want_imports(f, external ? name : f->base_url, imports_of(code));
        JSValue r = keep ? compile_kept(f->ctx, code, name, JS_EVAL_TYPE_MODULE)
                         : JS_Eval(f->ctx, code.data(), code.size(), name.c_str(), JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (!JS_IsException(r)) {
            set_import_meta(f->ctx, r, name);
            r = JS_EvalFunction(f->ctx, r);
        }
        if (JS_IsException(r)) report_exception(f);
        JS_FreeValue(f->ctx, r);
    } else if (keep) {
        eval_kept(f, code, name);
    } else {
        eval(f, code, name);
    }
    if (f->ctx == nullptr) return;  // the script navigated its own frame away (not possible synchronously)
    run_jobs();  // (for which document.currentScript is still this one)
    f->current_script = previous;
    if (f->ctx != nullptr && external) {
        JSValue el = wrap(f, script);
        fire(f, el, "load");
        JS_FreeValue(f->ctx, el);
    }
}

// One that a script put into the document: it runs when it arrives or, with async = false, in its turn.
void Browser::Impl::start_script(Frame *f, lxb_dom_node_t *n, bool now) {
    f->started_scripts.insert(n);
    bool module = false;
    if (!f->no_scripts && import_map(n)) add_import_map(f, text_content(n));
    if (f->no_scripts || !runnable_type(n, &module)) return;
    const bool external = has_attr(n, "src");
    if (!external && !module && now) {
        inline_scripts.emplace_back(f, wrap(f, n));
        return;
    }
    if (!external && !module) {
        post(f, [this, f, n] { run_script(f, n); });
        return;
    }
    if (external) load_script(f, n);
    if (f->not_async.count(n) && !has_attr(n, "async")) f->ordered_scripts.push_back(n);
    else f->async_scripts.push_back(n);
    ++f->load_waits;
    if (!external || has_arrived(*load_script(f, n))) post(f, [this, f] { run_arrived(f); });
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
            if (f->parsing && f->writing) return;  // the in-order run will reach it
            if (!has_attr(n, "src") && text_content(n).empty()) return;  // runs when it gets text or src
            start_script(f, n, true);
        } else if (tag == "link") {
            link_changed(f, n);
        } else if (tag == "iframe" || tag == "frame") {
            attribute_changed(f, n, "src");
        } else if (opt.media && (tag == "video" || tag == "audio")) {
            if (!f->media_ids.count(n)) media_load(f, n, false);
        } else if (opt.media && tag == "source" && n->parent != nullptr &&
                   (tag_name(n->parent) == "video" || tag_name(n->parent) == "audio") && !has_attr(n->parent, "src")) {
            auto it = f->media_ids.find(n->parent);
            if (it == f->media_ids.end() || media[it->second].state.phase == MediaState::Phase::Idle) media_load(f, n->parent, false);
        } else if (tag == "img" || (tag == "source" && n->parent != nullptr && tag_name(n->parent) == "picture" && has_attr(n, "srcset"))) {
            if (tag == "source" || has_attr(n, "src") || has_attr(n, "srcset") || (n->parent != nullptr && tag_name(n->parent) == "picture")) {
                JSValue el = wrap(f, n);
                call_hook(f, "image", el);  // the prelude loads it (and fires load or error)
                JS_FreeValue(f->ctx, el);
            }
        } else if (has_attr(n, "src")) {
            const RequestKind k = media_kind(tag);
            if (k != RequestKind::Other) record_media(f, n, f->resolve(attr(n, "src")), k);
        } else if (tag == "object" && has_attr(n, "data")) {
            record_media(f, n, f->resolve(attr(n, "data")), RequestKind::Media);
        }
    };
    // A shadow tree joins the document with its host.
    auto shadow = [&](lxb_dom_node_t *n) {
        const auto it = f->shadow_roots.find(n);
        if (it == f->shadow_roots.end()) return;
        std::vector<lxb_dom_node_t *> top;
        for (lxb_dom_node_t *c = it->second->first_child; c != nullptr; c = c->next) top.push_back(c);
        for (lxb_dom_node_t *c : top) connected(f, c, scripts_allowed);
    };
    visit(root);
    shadow(root);
    for (lxb_dom_node_t *n = root->first_child; n != nullptr;) {
        visit(n);
        shadow(n);
        if (n->first_child != nullptr) {
            n = n->first_child;
            continue;
        }
        while (n != root && n->next == nullptr) n = n->parent;
        if (n == root) break;
        n = n->next;
    }
}

// A <link> that is to load something else than before: its load or error event comes when that is there. What is only
// asked for ahead (preload) is not fetched but for style sheets, which most turn to with that event.
void Browser::Impl::link_changed(Frame *f, lxb_dom_node_t *n) {
    if (f->no_scripts || f->ctx == nullptr) return;
    std::string rel = " " + attr(n, "rel") + " ", as = attr(n, "as"), what;
    for (char &c : rel) c = std::isspace(static_cast<unsigned char>(c)) ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    for (char &c : as) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const std::string url = has_attr(n, "href") && !attr(n, "href").empty() ? f->resolve(attr(n, "href")) : std::string();
    const bool sheet = rel.find(" stylesheet ") != std::string::npos && rel.find(" alternate ") == std::string::npos && !has_attr(n, "disabled");
    const bool ahead = !sheet && (rel.find(" preload ") != std::string::npos ? !as.empty() : rel.find(" modulepreload ") != std::string::npos || rel.find(" prefetch ") != std::string::npos);
    if (!url.empty() && (sheet || ahead)) what = (sheet ? "sheet " : "ahead ") + url;
    const auto it = f->links.find(n);
    if (it != f->links.end() ? it->second == what || it->second == what + '\n' : what.empty()) return;
    if (what.empty()) {
        f->links.erase(it);
        return;
    }
    f->links[n] = what;
    bool ok = true;
    if ((sheet || as == "style") && url.rfind("data:", 0) != 0 && want_sheet && !want_sheet(f, url, &ok)) return;  // sheet_came
    post(f, [this, f, n, what, ok] { link_done(f, n, what, ok); });
}

void Browser::Impl::sheet_came(const std::string &url, bool ok) {
    for (const auto &f : frames) {
        if (f->ctx == nullptr) continue;
        for (const auto &[n, what] : f->links)
            if (what.size() == url.size() + 6 && what.compare(6, std::string::npos, url) == 0)
                post(f.get(), [this, f = f.get(), n = n, what = what, ok] { link_done(f, n, what, ok); });
    }
}

void Browser::Impl::link_done(Frame *f, lxb_dom_node_t *n, const std::string &what, bool ok) {
    const auto it = f->links.find(n);
    if (f->ctx == nullptr || it == f->links.end() || it->second != what) return;  // gone, or loads another now
    it->second += '\n';  // told; the same again is no change
    active = f;
    JSValue el = wrap(f, n);
    fire(f, el, ok ? "load" : "error");
    JS_FreeValue(f->ctx, el);
    run_jobs();
}

void Browser::Impl::attribute_changed(Frame *f, lxb_dom_node_t *n, const std::string &name) {
    const std::string tag = tag_name(n);
    if (!is_connected(n)) return;
    if (tag == "script") {
        if ((name == "src" || name == "#text") && !f->not_async.count(n) && !f->started_scripts.count(n)) {
            if (!has_attr(n, "src") && text_content(n).empty()) return;
            start_script(f, n, false);
        }
        return;
    }
    if (tag == "link") {
        if (name == "rel" || name == "href" || name == "as" || name == "disabled") link_changed(f, n);
        return;
    }
    if (tag == "iframe" || tag == "frame") {
        if (name != "src" && name != "srcdoc") return;
        const bool markup = has_attr(n, "srcdoc");
        const std::string src = has_attr(n, "src") ? f->resolve(attr(n, "src")) : std::string();
        auto it = f->children.find(n);
        if (it != f->children.end()) {
            Frame *child = it->second;
            if (child->pending) return;  // with what its attributes say then
            if (markup ? name != "srcdoc" : (src.empty() || src == child->url || src.rfind("javascript:", 0) == 0)) return;
            child->pending = true;
            post(f, [this, f, n, child] { load_element(f, n, child); });
            return;
        }
        if (!markup && (src.empty() || src.rfind("about:", 0) == 0 || src.rfind("javascript:", 0) == 0)) {
            // Nothing to load: an empty document, there at once (child_frame makes it when a script asks).
            if (f->ctx != nullptr && blank_loads.size() < 1000) blank_loads.emplace_back(f, wrap(f, n));
            return;
        }
        if (live_frames() >= static_cast<size_t>(opt.max_frames) + 1) {
            if (src.rfind("http", 0) == 0) allow(f, RequestKind::Frame, "GET", src);  // still seen, not loaded
            return;
        }
        Frame *child = new_frame(f, n);
        child->pending = true;
        post(f, [this, f, n, child] { load_element(f, n, child); });
        return;
    }
    if (opt.media && name == "src" && (tag == "video" || tag == "audio")) {
        media_load(f, n, false);
        return;
    }
    if (tag == "img") return;  // the prelude's setAttribute loads images
    if (name == "src" || (tag == "object" && name == "data")) {
        const RequestKind k = media_kind(tag);
        if (k != RequestKind::Other) record_media(f, n, f->resolve(attr(n, name.c_str())), k);
    }
}

// --- threads, media, the event loop -------------------------------------------------------------

void Browser::Impl::enqueue(std::function<void()> fn) {
    {
        std::lock_guard<std::mutex> lock(inbox_mutex);
        inbox.push_back(std::move(fn));
    }
    inbox_cv.notify_all();
}

void Browser::Impl::wait_inbox(int64_t ms) {
    if (ms <= 0) return;
    std::unique_lock<std::mutex> lock(inbox_mutex);
    inbox_cv.wait_for(lock, std::chrono::milliseconds(ms), [this] { return !inbox.empty(); });
}

void Browser::Impl::start_request(Frame *frame, RequestKind kind, HttpRequest request, std::function<void(std::shared_ptr<HttpResponse>)> arrived,
                                  std::function<void(HttpResponse &)> done) {
    const uint64_t ep = epoch;
    std::shared_ptr<HttpResponse> ready;
    if (!allow(frame, kind, request.method, request.url, &request)) {
        ready = std::make_shared<HttpResponse>();
        ready->error = "blocked";
    } else if (served) {
        ready = std::move(served);
    }
    if (ready) {
        if (arrived) arrived(ready);
        post(nullptr, [this, ep, done, ready] {
            if (ep == epoch) done(*ready);
        });
        return;
    }
    const size_t index = result != nullptr ? result->requests.size() - 1 : 0;
    LoadResult *log_to = result;
    ensure_workers();
    ++pending_requests;
    request.cancel = &quitting;
    auto job = [this, ep, request, arrived, done, index, log_to, ua = opt.user_agent] {
        const int64_t from = now_ms();
        auto r = std::make_shared<HttpResponse>(Http::perform(request, &jar, ua, cache.get()));
        waited("(in the background)", request.url, now_ms() - from);
        const long status = r->status;
        if (arrived) arrived(r);
        enqueue([this, ep, r, status, done, index, log_to, asked = request.url] {
            --pending_requests;
            if (ep != epoch) return;  // an older page
            log_status(log_to, index, asked, status);
            last_activity_ms = now_ms();
            done(*r);
            run_jobs();
        });
    };
    {
        std::lock_guard<std::mutex> lock(jobs_mutex);
        const bool urgent = kind != RequestKind::Image && kind != RequestKind::Media && kind != RequestKind::Other;
        (urgent ? urgent_jobs : jobs).push_back(std::move(job));
        if (urgent) enough_workers();
    }
    jobs_cv.notify_one();
}

void Browser::Impl::log_status(LoadResult *log, size_t index, const std::string &url, long status) {
    if (log == nullptr || log != result) return;
    if (index < result->requests.size() && result->requests[index].url == url) {
        result->requests[index].status = status;
        return;
    }
    for (size_t i = result->requests.size(); i-- > 0;) {
        if (result->requests[i].status == 0 && result->requests[i].url == url) {
            result->requests[i].status = status;
            break;
        }
    }
}

int Browser::Impl::start_stream(Frame *f, RequestKind kind, HttpRequest request, std::shared_ptr<Held> callback) {
    const int id = ++next_stream;
    const uint64_t gen = f->generation, ep = epoch;
    auto s = std::make_shared<Frame::Stream>();
    s->since = now_ms();
    f->streams[id] = {s, std::move(callback)};
    // Has the callback told; s->mutex is held.
    auto tell = [this, f, gen, id, s] {
        if (s->queued) return;
        s->queued = true;
        enqueue([this, f, gen, id] {
            if (f->ctx != nullptr && f->generation == gen) give_stream(f, id);
        });
    };
    std::shared_ptr<HttpResponse> ready;
    if (request.url.empty()) {
        ready = std::make_shared<HttpResponse>();
        ready->error = "invalid URL";
    } else if (!allow(f, kind, request.method, request.url, &request)) {
        ready = std::make_shared<HttpResponse>();
        ready->error = "blocked";
    } else if (served) {
        ready = std::move(served);
    }
    if (ready) {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->data = std::move(ready->body);
        s->error = ready->error;
        s->head = std::move(ready);
        s->ended = true;
        tell();
        return id;
    }
    const size_t index = result != nullptr ? result->requests.size() - 1 : 0;
    LoadResult *log_to = result;
    ensure_workers();
    // One that lasts (events, a long poll) takes a worker for as long: others are to go on.
    size_t lasting = 0;
    for (const auto &x : frames)
        for (const auto &[n, other] : x->streams) lasting += now_ms() - other.stream->since > 2000;
    if (workers.size() < 8 + lasting && workers.size() < 40) add_worker();
    ++pending_requests;
    request.cancel = &s->cancel;
    if (interactive) request.timeout_ms = 0;
    // It counts as pending until it ends; one of events, which need not end, until it begins.
    auto settled = [this, ep, s, index, log_to, asked = request.url](long status) {
        enqueue([this, ep, s, index, log_to, asked, status] {
            if (!s->counted) return;
            s->counted = false;
            --pending_requests;
            if (ep != epoch) return;
            log_status(log_to, index, asked, status);
            last_activity_ms = now_ms();
        });
    };
    request.on_head = [s, tell, settled](const HttpResponse &r) {
        if (!r.whole) settled(r.status);
        std::lock_guard<std::mutex> lock(s->mutex);
        s->head = std::make_shared<HttpResponse>(r);
        tell();
    };
    request.on_data = [s, tell](const char *p, size_t n) {
        std::lock_guard<std::mutex> lock(s->mutex);
        if (s->cancel) return;
        s->data.append(p, n);
        tell();
    };
    auto job = [this, request, s, tell, settled, ua = opt.user_agent] {
        HttpResponse r;
        if (!s->cancel) r = Http::perform(request, &jar, ua, cache.get());
        {
            std::lock_guard<std::mutex> lock(s->mutex);
            if (!r.told) {
                s->data = std::move(r.body);
                s->head = std::make_shared<HttpResponse>(r);
            }
            s->error = r.error;
            s->ended = true;
            tell();
        }
        settled(r.status);
    };
    {
        std::lock_guard<std::mutex> lock(jobs_mutex);
        urgent_jobs.push_back(std::move(job));
        enough_workers();
    }
    jobs_cv.notify_one();
    return id;
}

void Browser::Impl::give_stream(Frame *f, int id) {
    const auto it = f->streams.find(id);
    if (it == f->streams.end()) return;
    const std::shared_ptr<Frame::Stream> s = it->second.stream;
    const std::shared_ptr<Held> callback = it->second.callback;
    std::shared_ptr<HttpResponse> head;
    std::string data, error;
    bool ended = false;
    {
        std::lock_guard<std::mutex> lock(s->mutex);
        s->queued = false;
        head.swap(s->head);
        data.swap(s->data);
        error = s->error;
        ended = s->ended;
    }
    active = f;
    JSContext *ctx = f->ctx;
    JSValue bytes = data.empty() ? JS_NULL : JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(data.data()), data.size());
    if (JS_IsException(bytes)) {  // no memory for it: the transfer ends as a failed one
        JS_FreeValue(ctx, JS_GetException(ctx));
        bytes = JS_NULL;
        if (!ended) s->cancel = true;
        ended = true;
        error = "out of memory";
    }
    if (ended) f->streams.erase(it);
    if (head) std::string().swap(head->body);
    JSValue args[4] = {head ? response_object(ctx, *head) : JS_NULL, bytes,
                       JS_NewBool(ctx, ended), error.empty() ? JS_NULL : JS_NewStringLen(ctx, error.data(), error.size())};
    JSValue ret = JS_Call(ctx, callback->v, JS_UNDEFINED, 4, args);
    if (JS_IsException(ret)) report_exception(f);
    JS_FreeValue(ctx, ret);
    for (JSValue &a : args) JS_FreeValue(ctx, a);
    run_jobs();
}

void Browser::Impl::fetch_async(Frame *frame, RequestKind kind, HttpRequest request, std::function<void(HttpResponse &)> done) {
    const uint64_t gen = frame != nullptr ? frame->generation : 0;
    start_request(frame, kind, std::move(request), nullptr, [this, frame, gen, done = std::move(done)](HttpResponse &r) {
        if (frame != nullptr && (frame->ctx == nullptr || frame->generation != gen)) return;
        active = frame;
        done(r);
    });
}

int Browser::Impl::open_socket(Frame *f, WebSocket::Request request, const std::shared_ptr<Held> &callback) {
    if (!allow(f, RequestKind::Socket, "GET", request.url)) return 0;
    ended_sockets.erase(std::remove_if(ended_sockets.begin(), ended_sockets.end(), [](const auto &s) { return s->ended(); }), ended_sockets.end());
    int open = 0;
    for (const auto &x : frames) open += static_cast<int>(x->sockets.size());
    if (open >= 32) return 0;  // each is a thread
    const int id = ++next_socket;
    const uint64_t gen = f->generation;
    auto call = [this, f, gen, id, callback](const char *event, const std::function<std::vector<JSValue>(JSContext *)> &args, bool last) {
        // the callback is the page's: only the engine's thread may hold or free it
        enqueue([this, f, gen, id, callback, event, args, last] {
            if (f->ctx == nullptr || f->generation != gen) return;
            std::shared_ptr<WebSocket> ended;
            if (last) {
                const auto it = f->sockets.find(id);
                if (it != f->sockets.end()) ended = it->second, f->sockets.erase(it);
            }
            last_activity_ms = now_ms();
            active = f;
            std::vector<JSValue> a = args(f->ctx);
            a.insert(a.begin(), JS_NewString(f->ctx, event));
            JSValue r = JS_Call(f->ctx, callback->v, JS_UNDEFINED, static_cast<int>(a.size()), a.data());
            if (JS_IsException(r)) report_exception(f);
            JS_FreeValue(f->ctx, r);
            for (JSValue v : a) JS_FreeValue(f->ctx, v);
            run_jobs();
        });
    };
    auto text = [](JSContext *ctx, const std::string &s) { return JS_NewStringLen(ctx, s.data(), s.size()); };
    f->sockets[id] = std::make_shared<WebSocket>(std::move(request), WebSocket::Events{
        [call, text](std::string protocol) { call("open", [text, protocol](JSContext *c) { return std::vector<JSValue>{text(c, protocol)}; }, false); },
        [call, text](bool is_text, std::string data) {
            auto d = std::make_shared<std::string>(std::move(data));
            call("message", [text, is_text, d](JSContext *c) {
                return std::vector<JSValue>{is_text ? text(c, *d) : JS_NewArrayBufferCopy(c, reinterpret_cast<const uint8_t *>(d->data()), d->size())};
            }, false);
        },
        [call, text](int code, std::string reason, bool clean) {
            call("close", [text, code, reason, clean](JSContext *c) { return std::vector<JSValue>{JS_NewInt32(c, code), text(c, reason), JS_NewBool(c, clean)}; }, true);
        }});
    return id;
}

void Browser::Impl::ensure_workers() {
    if (!workers.empty()) return;
    for (int i = 0; i < 8; ++i) add_worker();
}

// Some servers take their time: what the page needs to go on does not wait behind them. jobs_mutex is held.
void Browser::Impl::enough_workers() {
    for (size_t need = urgent_jobs.size(), have = static_cast<size_t>(idle_workers); have < need && workers.size() < 20; ++have) add_worker();
}

void Browser::Impl::add_worker() {
    workers.emplace_back([this] {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock<std::mutex> lock(jobs_mutex);
                ++idle_workers;
                jobs_cv.wait(lock, [this] { return quitting || !jobs.empty() || !urgent_jobs.empty(); });
                --idle_workers;
                if (quitting) return;
                auto &from = urgent_jobs.empty() ? jobs : urgent_jobs;
                job = std::move(from.front());
                from.pop_front();
            }
            job();
        }
    });
}

void Browser::Impl::work(std::function<void()> fn) {
    ensure_workers();
    {
        std::lock_guard<std::mutex> lock(jobs_mutex);
        jobs.push_back(std::move(fn));
    }
    jobs_cv.notify_one();
}

void Browser::Impl::dom_changed(Frame *frame) {
    ++tree_version;
    if (frame != nullptr) {
        ++frame->dom_version;
        frame->changes_all = true;
        frame->changes.clear();
    }
    ++dom_version;
}

namespace {
constexpr size_t kMaxChanges = 4096;  // more: build everything
}

void Browser::Impl::node_changed(Frame *frame, lxb_dom_node_t *node) {
    ++tree_version;
    if (frame == nullptr) return;
    if (node == nullptr || frame->changes.size() >= kMaxChanges) return dom_changed(frame);
    ++frame->dom_version;
    ++dom_version;
    if (!frame->changes_all) frame->changes[node].subtree = true;
    slots_changed(frame, node);
}

// What is in the slots of the shadow trees around node may be other nodes now: the prelude looks, once the script
// that is running has ended, and sends slotchange.
void Browser::Impl::slots_changed(Frame *f, lxb_dom_node_t *node) {
    if (f->shadow_roots.empty() || f->ctx == nullptr) return;
    const bool first = f->slot_hosts.empty();
    if (f->shadow_roots.count(node)) f->slot_hosts.insert(node);
    if (node->parent != nullptr && f->shadow_roots.count(node->parent)) f->slot_hosts.insert(node->parent);
    lxb_dom_node_t *top = node;
    while (top->parent != nullptr) top = top->parent;
    if (lxb_dom_node_t *host = shadow_host(top); host != nullptr) f->slot_hosts.insert(host);
    if (first && !f->slot_hosts.empty()) call_hook(f, "slots", JS_UNDEFINED);
}

void Browser::Impl::children_changed(Frame *frame, lxb_dom_node_t *node) {
    ++tree_version;
    if (frame == nullptr) return;
    if (node == nullptr || frame->changes.size() >= kMaxChanges) return dom_changed(frame);
    ++frame->dom_version;
    ++dom_version;
    if (!frame->changes_all) frame->changes[node].children = true;
    slots_changed(frame, node);
}

void Browser::Impl::attr_changed(Frame *frame, lxb_dom_node_t *node, const std::string &name) {
    if (name == "class" || name == "name" || name == "id" || name == "form" || name == "href") ++tree_version;
    if (frame == nullptr || name == "lwv-scope") return;  // (:scope, while the prelude looks for something)
    if (node == nullptr || frame->changes.size() >= kMaxChanges) return dom_changed(frame);
    ++frame->dom_version;
    ++dom_version;
    if (name == "slot" || (name == "name" && tag_name(node) == "slot")) slots_changed(frame, node);
    if (frame->changes_all) return;
    auto &attrs = frame->changes[node].attrs;
    if (std::find(attrs.begin(), attrs.end(), name) == attrs.end()) attrs.push_back(name);
}

int Browser::Impl::media_id(Frame *f, lxb_dom_node_t *node) {
    auto it = f->media_ids.find(node);
    if (it != f->media_ids.end()) return it->second;
    const int id = next_media++;
    f->media_ids[node] = id;
    media[id] = MediaElement{f, f->generation, node, {}};
    return id;
}

void Browser::Impl::media_load(Frame *f, lxb_dom_node_t *node, bool autoplay) {
    if (!opt.media) return;
    std::string src = has_attr(node, "src") ? attr(node, "src") : std::string();
    if (src.empty()) {
        for (lxb_dom_node_t *c = node->first_child; c != nullptr; c = c->next) {
            if (tag_name(c) == "source" && has_attr(c, "src")) {
                src = attr(c, "src");
                break;
            }
        }
    }
    const int id = media_id(f, node);
    const std::string url = src.empty() ? std::string() : f->resolve(src);
    if (url.rfind("blob:", 0) == 0) return;  // a MediaSource: the prelude opens it (mseOpen)
    if (url.empty()) {
        opt.media->unload(id);
        media[id].state = {};
        return;
    }
    record_media(f, node, url, RequestKind::Media);
    std::vector<std::pair<std::string, std::string>> headers;
    if (!f->referrer().empty()) headers.emplace_back("Referer", f->referrer());
    headers.emplace_back("User-Agent", opt.user_agent);
    const std::string cookie = jar.header_for(url);
    if (!cookie.empty()) headers.emplace_back("Cookie", cookie);
    media[id].state = {};
    media[id].state.phase = MediaState::Phase::Opening;
    opt.media->load(id, tag_name(node) == "video", url, headers, autoplay || has_attr(node, "autoplay"));
}

void Browser::Impl::media_report(int id, const MediaState &st) {
    auto it = media.find(id);
    if (it == media.end()) return;
    MediaElement &m = it->second;
    Frame *f = m.frame;
    if (f->ctx == nullptr || f->generation != m.generation) return;
    const bool resized = st.video_width != m.state.video_width || st.video_height != m.state.video_height;
    const bool poster = shows_poster(st) != shows_poster(m.state);
    // the browser's controls show the phase and the time in whole seconds
    const bool controls = has_attr(m.node, "controls") &&
                          (st.phase != m.state.phase || std::floor(st.position) != std::floor(m.state.position) ||
                           !(st.duration == m.state.duration || (std::isnan(st.duration) && std::isnan(m.state.duration))));
    m.state = st;
    if (resized || poster || controls) node_changed(f, m.node);
    JSValue el = wrap(f, m.node);
    JSValue o = JS_NewObject(f->ctx);
    static const char *const kPhase[] = {"idle", "opening", "ready", "playing", "paused", "seeking", "ended", "error"};
    JS_SetPropertyStr(f->ctx, o, "phase", JS_NewString(f->ctx, kPhase[static_cast<int>(st.phase)]));
    JS_SetPropertyStr(f->ctx, o, "position", JS_NewFloat64(f->ctx, st.position));
    JS_SetPropertyStr(f->ctx, o, "duration", JS_NewFloat64(f->ctx, st.duration));
    JS_SetPropertyStr(f->ctx, o, "width", JS_NewInt32(f->ctx, st.video_width));
    JS_SetPropertyStr(f->ctx, o, "height", JS_NewInt32(f->ctx, st.video_height));
    JS_SetPropertyStr(f->ctx, o, "buffering", JS_NewBool(f->ctx, st.buffering));
    JS_SetPropertyStr(f->ctx, o, "error", JS_NewString(f->ctx, st.error.c_str()));
    JSValue fn = JS_GetPropertyStr(f->ctx, f->hooks, "media");
    JSValue args[2] = {el, o};
    active = f;
    JSValue r = JS_Call(f->ctx, fn, JS_UNDEFINED, 2, args);
    if (JS_IsException(r)) report_exception(f);
    JS_FreeValue(f->ctx, r);
    JS_FreeValue(f->ctx, fn);
    JS_FreeValue(f->ctx, o);
    JS_FreeValue(f->ctx, el);
    run_jobs();
}

void Browser::Impl::reset() {
    ++epoch;
    tasks.clear();
    for (auto &[f, el] : blank_loads) {
        (void)f;
        JS_FreeValueRT(rt, el);
    }
    blank_loads.clear();
    ports.clear();
    for (auto &f : frames) {
        for (auto &[target, view] : f->views) {
            (void)target;
            JS_FreeValue(f->ctx, view);
        }
        f->views.clear();
    }
    for (auto &f : frames) teardown(f.get());
    frames.clear();
    for (auto &[id, t] : timers) {
        (void)id;
        (void)t;  // values were freed with their frames
    }
    timers.clear();
    main = nullptr;
    active = nullptr;
    ++dom_version;
}

int64_t Browser::Impl::next_due() {
    int64_t best = -1;
    for (auto it = timers.begin(); it != timers.end();) {
        Frame *tf = it->second.frame;
        if (tf->ctx == nullptr || it->second.generation != tf->generation) {
            it = timers.erase(it);
            continue;
        }
        const int64_t d = std::max<int64_t>(0, it->second.due_ms - now_ms());
        if (best < 0 || d < best) best = d;
        ++it;
    }
    return best;
}

Browser::Impl::Step Browser::Impl::step() {
    // LWV_JSMEM=SECONDS: what the scripts' memory is made of, every so often (debugging).
    static const int mem_every = std::getenv("LWV_JSMEM") != nullptr ? std::atoi(std::getenv("LWV_JSMEM")) * 1000 : 0;
    if (mem_every > 0) {
        static int64_t next = 0;
        if (now_ms() >= next) {
            next = now_ms() + mem_every;
            JSMemoryUsage use;
            JS_ComputeMemoryUsage(rt, &use);
            const long long with = use.malloc_size;
            JS_RunGC(rt);
            JS_ComputeMemoryUsage(rt, &use);
            std::fprintf(stderr, "script memory at %lld ms: %lld, without what nothing needs %lld\n", static_cast<long long>(now_ms()), with, static_cast<long long>(use.malloc_size));
            JS_DumpMemoryUsage(stderr, &use, rt);
        }
    }
    if (interactive) {
        stop_requested = false;
        deadline_ms = now_ms() + opt.script_timeout_ms;
    }
    turn_ms = now_ms();
    std::function<void()> in;
    {
        std::lock_guard<std::mutex> lock(inbox_mutex);
        if (!inbox.empty()) {
            in = std::move(inbox.front());
            inbox.pop_front();
        }
    }
    if (in) {
        in();
        return Step::Work;
    }
    while (!tasks.empty()) {
        Task t = std::move(tasks.front());
        tasks.pop_front();
        if (t.frame != nullptr && (t.frame->ctx == nullptr || t.generation != t.frame->generation)) continue;
        active = t.frame;
        t.run();
        run_jobs();
        return Step::Work;
    }
    // The earliest due timer.
    auto next = timers.end();
    for (auto it = timers.begin(); it != timers.end();) {
        Frame *tf = it->second.frame;
        if (tf->ctx == nullptr || it->second.generation != tf->generation) {
            it = timers.erase(it);  // values freed with the frame
            continue;
        }
        if (next == timers.end() || it->second.due_ms < next->second.due_ms) next = it;
        ++it;
    }
    if (next == timers.end() || next->second.due_ms > now_ms()) return Step::None;
    Frame *tf = next->second.frame;
    active = tf;
    const bool interval = next->second.interval_ms >= 0;
    timer_depth = next->second.depth;
    if (interval && ++next->second.depth > 5) next->second.interval_ms = std::max(next->second.interval_ms, 4);
    JSValue fn = JS_DupValue(tf->ctx, next->second.fn), args = JS_DupValue(tf->ctx, next->second.args);
    if (interval) {
        next->second.due_ms = now_ms() + next->second.interval_ms;
    } else {
        JS_FreeValue(tf->ctx, next->second.fn);
        JS_FreeValue(tf->ctx, next->second.args);
        timers.erase(next);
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
    timer_depth = 0;
    return interval ? Step::Interval : Step::Work;
}

void Browser::Impl::loop() {
    // Headless: until nothing is left, or only intervals run (or sockets are open) and nothing else happened for a while.
    constexpr int64_t kIdleWithIntervalsMs = 1500;
    while (!out_of_time()) {
        bool sockets = false, connecting = false;  // asked before step(), which runs the answer
        for (const auto &f : frames) {
            for (const auto &[id, s] : f->sockets) {
                (void)id;
                sockets = true;
                connecting = connecting || s->connecting();
            }
        }
        const Step st = step();
        if (st == Step::Work) {
            last_activity_ms = now_ms();
            continue;
        }
        if (st == Step::Interval) continue;
        bool only_intervals = true;
        for (auto &[id, t] : timers) {
            (void)id;
            if (t.interval_ms < 0) only_intervals = false;
        }
        const int64_t due = next_due();
        if (pending_requests == 0 && tasks.empty() && !connecting) {
            if (due < 0 && !sockets) break;  // nothing left to do
            if (only_intervals && now_ms() - last_activity_ms > kIdleWithIntervalsMs) break;
        }
        wait_inbox(std::min<int64_t>({due < 0 ? 50 : due, deadline_ms - now_ms(), 50}));
    }
}

// --- public API ------------------------------------------------------------------------------------

Browser::Browser(Options options) : impl_(std::make_unique<Impl>(std::move(options))) {}
Browser::~Browser() = default;

LoadResult Browser::load(const std::string &url) {
    Impl &b = *impl_;
    b.reset();
    b.interactive = false;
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

void Browser::open(const std::string &url) { open(url, {}); }

void Browser::open(const std::string &url, const std::vector<std::pair<std::string, std::string>> &headers) {
    open_document(url, nullptr, headers);
}

void Browser::open_html(const std::string &html, const std::string &base_url) {
    open_document(base_url.empty() ? std::string("about:blank") : base_url, &html, {});
}

void Browser::open_document(const std::string &url, const std::string *html,
                            const std::vector<std::pair<std::string, std::string>> &headers) {
    Impl &b = *impl_;
    b.reset();
    b.history.clear();
    b.forward.clear();
    b.interactive = true;
    b.log = {};
    b.result = &b.log;
    b.stop_requested = false;
    b.deadline_ms = b.now_ms() + b.opt.timeout_ms;
    b.main = b.new_frame(nullptr, nullptr);
    std::string why;
    if (!Http::available(&why)) {
        b.log.error = why;
        return;
    }
    std::vector<std::pair<std::string, std::string>> all = b.opt.headers;
    all.insert(all.end(), headers.begin(), headers.end());
    b.load_frame(b.main, url, html, all);
    b.log.final_url = b.main->url;
}

bool Browser::run_for(int max_ms) {
    Impl &b = *impl_;
    const int64_t end = b.now_ms() + max_ms;
    bool any = false;
    for (size_t i = 0; i < b.frames.size(); ++i) b.frames[i]->free_kept();  // no script runs now
    while (b.now_ms() < end) {
        if (b.step() != Impl::Step::None) {
            any = true;
            continue;
        }
        const int64_t due = b.next_due();
        b.wait_inbox(std::min<int64_t>(due < 0 ? end - b.now_ms() : due, end - b.now_ms()));
    }
    if (b.main != nullptr) b.log.final_url = b.main->url;
    return any;
}

void Browser::set_frame_ms(double ms) { impl_->frame_ms = std::max(1000.0 / 60, ms); }

void Browser::post(std::function<void()> fn) { impl_->enqueue(std::move(fn)); }

void Browser::media_state(int id, const MediaState &state) {
    Impl *b = impl_.get();
    b->enqueue([b, id, state] { b->media_report(id, state); });
}

std::string Browser::url() const { return impl_->main != nullptr ? impl_->main->url : std::string(); }

bool Browser::back() { return impl_->go_back(); }

bool Browser::can_go_back() const { return !impl_->history.empty() && impl_->main != nullptr; }

bool Browser::forward() { return impl_->go_forward(); }

void Browser::go_to(const std::string &url) {
    Impl &b = *impl_;
    if (b.main == nullptr || !b.interactive) return open(url);
    b.leave_for_new();
    b.navigate(b.main, url);
}

PageHistory Browser::history() const {
    PageHistory h;
    const Impl &b = *impl_;
    if (b.main == nullptr) return h;
    for (const auto &e : b.history) h.urls.push_back(e.url);
    h.at = h.urls.size();
    h.urls.push_back(b.main->url);
    for (auto e = b.forward.rbegin(); e != b.forward.rend(); ++e) h.urls.push_back(e->url);
    return h;
}

void Browser::open_history(const PageHistory &h) {
    if (h.at >= h.urls.size()) return;
    open(h.urls[h.at]);
    // (no document of theirs is there: going to one loads it)
    for (size_t i = 0; i < h.at; ++i) impl_->history.push_back({h.urls[i], ~0ull, nullptr});
    for (size_t i = h.urls.size(); --i > h.at;) impl_->forward.push_back({h.urls[i], ~0ull, nullptr});
}

bool Browser::Impl::go_back() {
    // Back closes what is open above the page first.
    if (main != nullptr && main->ctx != nullptr && !main->layers.empty()) {
        active = main;
        JSValue fn = JS_GetPropertyStr(main->ctx, main->hooks, "closeTop");
        JSValue r = JS_Call(main->ctx, fn, JS_UNDEFINED, 0, nullptr);
        const bool closed = JS_IsBool(r) && JS_ToBool(main->ctx, r);
        if (JS_IsException(r)) report_exception(main);
        JS_FreeValue(main->ctx, r);
        JS_FreeValue(main->ctx, fn);
        run_jobs();
        if (closed) return true;
    }
    return traverse(history, forward, -1);
}

bool Browser::Impl::go_forward() { return traverse(forward, history, 1); }

void Browser::Impl::leave_for_new() {
    if (main != nullptr) history.push_back({main->url, main->generation, main_html});
    forward.clear();
}

bool Browser::Impl::traverse(std::vector<HistoryEntry> &from, std::vector<HistoryEntry> &to, int by) {
    if (from.empty() || main == nullptr) return false;
    const HistoryEntry e = from.back();
    from.pop_back();
    to.push_back({main->url, main->generation, main_html});
    if (e.generation == main->generation && main->ctx != nullptr) {
        // An entry of this document (pushState, a fragment): no load, popstate.
        const std::string old = main->url;
        if (main->base_url == main->url) main->base_url = e.url;
        main->url = e.url;
        url_changed(main);
        JSValue a = JS_NewArray(main->ctx);
        JS_SetPropertyUint32(main->ctx, a, 0, JS_NewStringLen(main->ctx, old.data(), old.size()));
        JS_SetPropertyUint32(main->ctx, a, 1, JS_NewInt32(main->ctx, by));
        call_hook(main, "traverse", a);
        JS_FreeValue(main->ctx, a);
        run_jobs();
        return true;
    }
    navigate(main, e.url, nullptr, e.html);
    return true;
}

void Browser::Impl::url_changed(Frame *f) {
    if (f == main && interactive && opt.on_url_changed) opt.on_url_changed(f->url);
}

std::string Browser::title() const {
    const Impl &b = *impl_;
    if (b.main == nullptr || b.main->doc == nullptr) return {};
    lxb_dom_node_t *t = nullptr;  // the first <title> in document order
    for (lxb_dom_node_t *n = lxb_dom_interface_node(b.main->doc); n != nullptr && t == nullptr;) {
        if (n->type == LXB_DOM_NODE_TYPE_ELEMENT && tag_name(n) == "title") t = n;
        if (n->first_child != nullptr) {
            n = n->first_child;
        } else {
            while (n != nullptr && n->next == nullptr) n = n->parent;
            if (n != nullptr) n = n->next;
        }
    }
    if (t == nullptr) return {};
    // Whitespace collapsed, as document.title.
    std::string out;
    for (char c : text_content(t)) {
        const bool space = c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
        if (space) {
            if (!out.empty() && out.back() != ' ') out += ' ';
        } else {
            out += c;
        }
    }
    if (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

void Browser::set_cookie(const std::string &url, const std::string &set_cookie) { impl_->jar.set_from_header(url, set_cookie); }
std::string Browser::cookies(const std::string &url) const { return impl_->jar.header_for(url); }
void Browser::clear_cookies(bool session_only) { impl_->jar.clear(session_only); }
void Browser::set_accept_cookies(bool accept) { impl_->jar.set_accept(accept); }
void Browser::flush() { impl_->flush(); }

void Browser::clear_storage() {
    Impl &b = *impl_;
    b.session_storage.clear();
    b.local_storage.clear();
    if (b.opt.data_dir.empty()) return;
    // Every kept origin's file.
    const std::string dir = b.opt.data_dir + "/storage";
    if (DIR *d = opendir(dir.c_str())) {
        while (dirent *e = readdir(d)) {
            if (e->d_name[0] == '.') continue;
            std::remove((dir + "/" + e->d_name).c_str());
        }
        closedir(d);
    }
}

void Browser::clear_cache() {
    if (impl_->cache) impl_->cache->clear();
}

void Browser::post_message(const std::string &text) {
    Impl &b = *impl_;
    if (b.main == nullptr || b.main->ctx == nullptr) return;
    JSValue a = JS_NewStringLen(b.main->ctx, text.data(), text.size());
    b.call_hook(b.main, "hostMessage", a);
    JS_FreeValue(b.main->ctx, a);
    b.run_jobs();
}

std::string Browser::evaluate(const std::string &script) {
    Impl &b = *impl_;
    if (b.main == nullptr || b.main->ctx == nullptr) return "Error: no document";
    b.stop_requested = false;
    b.deadline_ms = b.now_ms() + (b.interactive ? b.opt.script_timeout_ms : b.opt.timeout_ms);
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

void Browser::Impl::set_viewport(int width, int height) {
    if (width == opt.viewport_width && height == opt.viewport_height) return;
    opt.viewport_width = width;
    opt.viewport_height = height;
    if (main == nullptr || main->ctx == nullptr) return;
    JSValue size = JS_NewArray(main->ctx);
    JS_SetPropertyUint32(main->ctx, size, 0, JS_NewInt32(main->ctx, width));
    JS_SetPropertyUint32(main->ctx, size, 1, JS_NewInt32(main->ctx, height));
    call_hook(main, "resize", size);
    JS_FreeValue(main->ctx, size);
    run_jobs();
}

void Browser::set_user_scripts(const std::string &at_start, const std::string &at_end) {
    impl_->user_start = at_start;
    impl_->user_end = at_end;
}

void Browser::Impl::run_user_script(Frame *f, const std::string &script, const char *name) {
    if (script.empty() || f->ctx == nullptr) return;
    JSValue v;
    if (eval(f, script, name, &v)) JS_FreeValue(f->ctx, v);  // a failure is reported as the page's own are
    run_jobs();
}

}  // namespace lwv
