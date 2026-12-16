// SPDX-License-Identifier: MIT
#include "wasm_js.hpp"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>

#include "impl.hpp"
#include "wasm.hpp"

namespace lwv {

using namespace wasm;

class WasmPage : public std::enable_shared_from_this<WasmPage> {
 public:
    JSContext *ctx;
    JSRuntime *rt;
    Store store;
    std::vector<std::shared_ptr<const Module>> modules;
    std::vector<JSValue> host;                        // functions the page gave as imports
    std::unordered_map<uint32_t, JSValue> functions;  // store function -> the function scripts see
    std::unordered_map<void *, uint32_t> function_of;
    std::unordered_map<uint32_t, JSValue> buffers;    // memory -> its ArrayBuffer
    JSValue errors = JS_UNDEFINED;                    // [CompileError, LinkError, RuntimeError, Array.from]

    // Objects scripts pass as externref. The interpreter keeps numbers; which are still in use is found by
    // looking for them wherever it keeps values.
    std::vector<JSValue> objects{JS_UNDEFINED};  // [0] is null's
    std::vector<uint32_t> free_objects;
    std::unordered_map<void *, uint32_t> object_of;
    std::vector<uint64_t> pending;  // being converted, not on the interpreter's stack yet
    size_t sweep_at = 4096;

    explicit WasmPage(JSContext *c) : ctx(c), rt(JS_GetRuntime(c)) {}

    uint64_t object(JSValueConst v) {
        if (JS_IsNull(v)) return 0;
        void *const p = JS_IsObject(v) ? JS_VALUE_GET_PTR(v) : nullptr;
        if (p != nullptr) {
            if (const auto it = object_of.find(p); it != object_of.end()) return it->second;
        }
        if (free_objects.empty() && objects.size() >= sweep_at) sweep();
        uint32_t i;
        if (free_objects.empty()) {
            i = static_cast<uint32_t>(objects.size());
            objects.push_back(JS_DupValue(ctx, v));
        } else {
            i = free_objects.back();
            free_objects.pop_back();
            objects[i] = JS_DupValue(ctx, v);
        }
        if (p != nullptr) object_of[p] = i;
        return i;
    }
    JSValue object_value(uint64_t ref) {
        if (ref == 0 || ref >= objects.size()) return JS_NULL;
        return JS_DupValue(ctx, objects[static_cast<size_t>(ref)]);
    }
    void sweep() {
        std::vector<bool> used(objects.size());
        const auto mark = [&](uint64_t v) {
            if (v < used.size()) used[static_cast<size_t>(v)] = true;
        };
        const auto [from, to] = store.used(2048);
        for (const uint64_t *p = from; p < to; ++p) mark(*p);
        for (uint64_t v : pending) mark(v);
        for (const auto &g : store.globals) mark(g->value);
        for (const auto &t : store.tables)
            if (t->type == EXTERNREF)
                for (uint64_t v : t->refs) mark(v);
        std::vector<bool> already(objects.size());
        for (uint32_t i : free_objects) already[i] = true;
        std::vector<JSValue> gone;
        for (uint32_t i = 1; i < objects.size(); ++i) {
            if (used[i] || already[i]) continue;
            if (JS_IsObject(objects[i])) object_of.erase(JS_VALUE_GET_PTR(objects[i]));
            gone.push_back(objects[i]);
            objects[i] = JS_UNDEFINED;
            free_objects.push_back(i);
        }
        sweep_at = std::max<size_t>(4096, (objects.size() - free_objects.size()) * 2);
        for (JSValue v : gone) JS_FreeValueRT(rt, v);
    }

    JSValue raise(JSContext *c, int kind, const std::string &text) {
        if (store.closed) return JS_ThrowInternalError(c, "%s", text.c_str());
        JSValue ctor = JS_GetPropertyUint32(ctx, errors, static_cast<uint32_t>(kind));
        JSValue msg = JS_NewStringLen(ctx, text.data(), text.size());
        JSValue e = JS_CallConstructor(ctx, ctor, 1, &msg);
        JS_FreeValue(ctx, msg);
        JS_FreeValue(ctx, ctor);
        return JS_IsException(e) ? e : JS_Throw(c, e);
    }

    // false: an exception is pending
    bool to_slot(JSValueConst v, Type t, uint64_t &out) {
        out = 0;
        switch (t) {
            case I32: {
                int32_t x;
                if (JS_ToInt32(ctx, &x, v) != 0) return false;
                out = static_cast<uint32_t>(x);
                return true;
            }
            case I64: {
                int64_t x;
                if (JS_ToBigInt64(ctx, &x, v) != 0) return false;
                out = static_cast<uint64_t>(x);
                return true;
            }
            case F32:
            case F64: {
                double x;
                if (JS_ToFloat64(ctx, &x, v) != 0) return false;
                if (t == F64) {
                    std::memcpy(&out, &x, sizeof x);
                } else {
                    const float f = static_cast<float>(x);
                    std::memcpy(&out, &f, sizeof f);
                }
                return true;
            }
            case FUNCREF: {
                if (JS_IsNull(v)) return true;
                const auto it = JS_IsObject(v) ? function_of.find(JS_VALUE_GET_PTR(v)) : function_of.end();
                if (it == function_of.end()) {
                    JS_ThrowTypeError(ctx, "a funcref must be null or an exported WebAssembly function");
                    return false;
                }
                out = uint64_t{it->second} + 1;
                return true;
            }
            default: out = object(v); return true;
        }
    }
    JSValue from_slot(uint64_t v, Type t) {
        switch (t) {
            case I32: return JS_NewInt32(ctx, static_cast<int32_t>(v));
            case I64: return JS_NewBigInt64(ctx, static_cast<int64_t>(v));
            case F32: {
                float f;
                std::memcpy(&f, &v, sizeof f);
                return JS_NewFloat64(ctx, f);
            }
            case F64: {
                double d;
                std::memcpy(&d, &v, sizeof d);
                return JS_NewFloat64(ctx, d);
            }
            case FUNCREF: return v == 0 || v > store.funcs.size() ? JS_NULL : function(static_cast<uint32_t>(v - 1));
            default: return object_value(v);
        }
    }

    static JSValue call_export(JSContext *c, JSValueConst, int argc, JSValueConst *argv, int, JSValueConst *data) {
        int32_t id = 0, f = 0;
        JS_ToInt32(c, &id, data[0]);
        JS_ToInt32(c, &f, data[1]);
        const auto page = find(c, id);
        if (!page) return JS_ThrowInternalError(c, "the page of this WebAssembly function has ended");
        return page->call(c, static_cast<uint32_t>(f), argc, argv);
    }
    JSValue call(JSContext *c, uint32_t index, int argc, JSValueConst *argv) {
        const Func &f = *store.funcs[index];
        const size_t n = f.type.params.size(), first = pending.size();
        if (store.room() < std::max(n, f.type.results.size()) + 2) return raise(c, 2, "stack overflow");
        for (size_t k = 0; k < n; ++k) {
            uint64_t v = 0;
            // converting may run scripts, which may call WebAssembly: not onto the stack yet
            const bool ok = to_slot(static_cast<int>(k) < argc ? argv[k] : JSValueConst(JS_UNDEFINED), f.type.params[k], v);
            if (!ok || store.closed) {
                pending.resize(first);
                return ok ? raise(c, 2, "the page has ended") : JS_EXCEPTION;
            }
            pending.push_back(v);
        }
        uint64_t *const slots = store.slots();
        std::copy(pending.begin() + static_cast<std::ptrdiff_t>(first), pending.end(), slots);
        pending.resize(first);
        switch (store.call(index)) {
            case Result::TRAP: return raise(c, 2, store.trap);
            case Result::HOST: return JS_EXCEPTION;
            case Result::OK: break;
        }
        const auto &rs = f.type.results;
        if (rs.empty()) return JS_UNDEFINED;
        if (rs.size() == 1) return from_slot(slots[0], rs[0]);
        const std::vector<uint64_t> values(slots, slots + rs.size());
        JSValue a = JS_NewArray(ctx);
        for (uint32_t k = 0; k < rs.size(); ++k) JS_SetPropertyUint32(ctx, a, k, from_slot(values[k], rs[k]));
        return a;
    }
    bool call_import(const Func &f, uint64_t *slots) {
        const auto &ps = f.type.params;
        const auto &rs = f.type.results;
        std::vector<JSValue> args;
        args.reserve(ps.size());
        for (size_t k = 0; k < ps.size(); ++k) args.push_back(from_slot(slots[k], ps[k]));
        JSValue fn = JS_DupValue(ctx, host[f.host]);
        JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, static_cast<int>(args.size()), args.data());
        for (JSValue a : args) JS_FreeValueRT(rt, a);
        JS_FreeValueRT(rt, fn);
        if (JS_IsException(r)) return false;
        bool ok = !store.closed;
        if (ok && rs.size() == 1) {
            ok = to_slot(r, rs[0], slots[0]);
        } else if (ok && rs.size() > 1) {
            JSValue from = JS_GetPropertyUint32(ctx, errors, 3);
            JSValue list = JS_Call(ctx, from, JS_UNDEFINED, 1, &r);
            JS_FreeValueRT(rt, from);
            int64_t n = 0;
            ok = !JS_IsException(list) && JS_GetLength(ctx, list, &n) == 0;
            if (ok && n != static_cast<int64_t>(rs.size())) {
                JS_ThrowTypeError(ctx, "the imported function returned %d values, not %d", static_cast<int>(n), static_cast<int>(rs.size()));
                ok = false;
            }
            for (uint32_t k = 0; ok && k < rs.size(); ++k) {
                JSValue v = JS_GetPropertyUint32(ctx, list, k);
                ok = !JS_IsException(v) && to_slot(v, rs[k], slots[k]);
                JS_FreeValueRT(rt, v);
            }
            JS_FreeValueRT(rt, list);
        }
        JS_FreeValueRT(rt, r);
        return ok;
    }
    JSValue function(uint32_t index) {
        if (const auto it = functions.find(index); it != functions.end()) return JS_DupValue(ctx, it->second);
        JSValue data[2] = {JS_NewInt32(ctx, id), JS_NewInt32(ctx, static_cast<int32_t>(index))};
        const std::string name = std::to_string(index);
        JSValue fn = JS_NewCFunctionData2(ctx, call_export, name.c_str(), static_cast<int>(store.funcs[index]->type.params.size()), 0, 2, data);
        functions[index] = JS_DupValue(ctx, fn);
        function_of[JS_VALUE_GET_PTR(fn)] = index;
        return fn;
    }

    static void *free_buffer(JSRuntime *, void *opaque, void *, size_t size) {
        if (size == 0) delete static_cast<std::shared_ptr<Block> *>(opaque);
        return nullptr;
    }
    JSValue buffer(uint32_t m) {
        if (const auto it = buffers.find(m); it != buffers.end()) return JS_DupValue(ctx, it->second);
        Memory &mem = *store.memories[m];
        auto *hold = new std::shared_ptr<Block>(mem.block);
        JSValue b = JS_NewArrayBuffer(ctx, mem.block->data, mem.block->size, 0, free_buffer, hold, false);
        if (JS_IsException(b)) {
            delete hold;
            return b;
        }
        buffers[m] = JS_DupValue(ctx, b);
        mem.grown = [this, m] {
            const auto it = buffers.find(m);
            if (it == buffers.end()) return;
            JSValue old = it->second;
            buffers.erase(it);
            JS_DetachArrayBuffer(ctx, old);
            JS_FreeValue(ctx, old);
        };
        return b;
    }

    int id = 0;
    static std::unordered_map<int, std::weak_ptr<WasmPage>> &pages() {
        thread_local std::unordered_map<int, std::weak_ptr<WasmPage>> all;  // a runtime stays on its thread
        return all;
    }
    static std::shared_ptr<WasmPage> find(JSContext *c, int id) {
        const auto it = pages().find(id);
        if (it == pages().end()) return nullptr;
        auto p = it->second.lock();
        return p && p->rt == JS_GetRuntime(c) ? p : nullptr;
    }

    void end() {
        if (store.closed) return;
        store.closed = true;
        pages().erase(id);
        std::vector<JSValue> all{errors};
        errors = JS_UNDEFINED;
        for (auto &m : store.memories) m->grown = nullptr;
        all.insert(all.end(), host.begin(), host.end());
        all.insert(all.end(), objects.begin(), objects.end());
        for (auto &[k, v] : functions) all.push_back(v);
        for (auto &[k, v] : buffers) all.push_back(v);
        host.clear();
        objects.assign(1, JS_UNDEFINED);
        free_objects.clear();
        object_of.clear();
        functions.clear();
        function_of.clear();
        buffers.clear();
        for (JSValue v : all) JS_FreeValueRT(rt, v);
    }
};

namespace {

std::shared_ptr<WasmPage> page_of(JSContext *ctx) {
    Frame *f = frame_of_ctx(ctx);
    return f != nullptr ? f->wasm : nullptr;
}

enum Fn {
    SETUP, COMPILE, INFO, CUSTOM, HOST_FUNC, FUNC_INDEX, INSTANTIATE, FUNCTION,
    MEM_NEW, MEM_BUFFER, MEM_GROW, TABLE_NEW, TABLE_LENGTH, TABLE_GET, TABLE_SET, TABLE_GROW,
    GLOBAL_NEW, GLOBAL_GET_, GLOBAL_SET_, TYPES,
};

Type type_of(const std::string &s) {
    for (Type t : {I32, I64, F32, F64, FUNCREF, EXTERNREF})
        if (s == type_name(t)) return t;
    return s == "anyfunc" ? FUNCREF : ANY;
}
const char *kind_text(Kind k) {
    static const char *const names[] = {"function", "table", "memory", "global"};
    return names[k];
}

JSValue call(JSContext *ctx, JSValueConst, int argc, JSValueConst *argv, int magic) {
    const auto page = page_of(ctx);
    if (!page) return JS_ThrowInternalError(ctx, "no page");
    Store &st = page->store;
    const auto num = [&](int i) -> uint32_t {
        double d = 0;
        if (i < argc) JS_ToFloat64(ctx, &d, argv[i]);
        return d >= 0 && d <= 4294967295.0 ? static_cast<uint32_t>(d) : 0;
    };
    const auto text = [&](int i) {
        size_t n = 0;
        const char *s = i < argc ? JS_ToCStringLen(ctx, &n, argv[i]) : nullptr;
        std::string r(s != nullptr ? s : "", s != nullptr ? n : 0);
        if (s != nullptr) JS_FreeCString(ctx, s);
        return r;
    };
    const auto given = [&](int i) { return i < argc && !JS_IsUndefined(argv[i]); };
    const auto limits = [&](int i) {
        Limits l;
        l.min = num(i);
        l.has_max = given(i + 1);
        l.max = l.has_max ? num(i + 1) : 0;
        return l;
    };
    const auto index = [&](int i, size_t size, uint32_t &out) {
        out = num(i);
        return out < size;
    };
    const auto range = [&] { return JS_ThrowRangeError(ctx, "out of range"); };
    const auto no_memory = [&] { return JS_ThrowRangeError(ctx, "WebAssembly: could not allocate memory"); };
    const auto type_list = [&](const std::vector<Type> &ts) {
        JSValue a = JS_NewArray(ctx);
        for (uint32_t k = 0; k < ts.size(); ++k) JS_SetPropertyUint32(ctx, a, k, JS_NewString(ctx, type_name(ts[k])));
        return a;
    };
    uint32_t x = 0;
    switch (magic) {
        case SETUP:
            JS_FreeValue(ctx, page->errors);
            page->errors = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
            return JS_UNDEFINED;
        case COMPILE: {  // (Uint8Array) -> module number
            size_t off = 0, size = 0, elem = 0, total = 0;
            JSValue buf = argc > 0 ? JS_GetTypedArrayBuffer(ctx, argv[0], &off, &size, &elem) : JS_UNDEFINED;
            if (JS_IsException(buf)) return buf;
            const uint8_t *p = JS_GetArrayBuffer(ctx, &total, buf);
            const std::vector<uint8_t> bytes = p != nullptr ? std::vector<uint8_t>(p + off, p + off + size) : std::vector<uint8_t>();
            if (p == nullptr) JS_FreeValue(ctx, JS_GetException(ctx));
            JS_FreeValue(ctx, buf);
            try {
                page->modules.push_back(Module::compile(bytes.data(), bytes.size()));
            } catch (const CompileError &e) {
                return page->raise(ctx, 0, std::string("WebAssembly: ") + e.what());
            } catch (const std::bad_alloc &) {
                return no_memory();
            }
            return JS_NewInt32(ctx, static_cast<int32_t>(page->modules.size() - 1));
        }
        case INFO: {  // (module) -> [[module, name, kind, value type, mutable]...], [[name, kind]...]
            if (!index(0, page->modules.size(), x)) return range();
            const auto m = page->modules[x];
            JSValue im = JS_NewArray(ctx), ex = JS_NewArray(ctx);
            uint32_t n = 0;
            for (const auto &i : m->imports) {
                JSValue a = JS_NewArray(ctx);
                JS_SetPropertyUint32(ctx, a, 0, JS_NewStringLen(ctx, i.module.data(), i.module.size()));
                JS_SetPropertyUint32(ctx, a, 1, JS_NewStringLen(ctx, i.name.data(), i.name.size()));
                JS_SetPropertyUint32(ctx, a, 2, JS_NewString(ctx, kind_text(i.kind)));
                if (i.kind == GLOBAL) {
                    JS_SetPropertyUint32(ctx, a, 3, JS_NewString(ctx, type_name(i.global.type)));
                    JS_SetPropertyUint32(ctx, a, 4, JS_NewBool(ctx, i.global.mut));
                }
                JS_SetPropertyUint32(ctx, im, n++, a);
            }
            n = 0;
            for (const auto &e : m->exports) {
                JSValue a = JS_NewArray(ctx);
                JS_SetPropertyUint32(ctx, a, 0, JS_NewStringLen(ctx, e.name.data(), e.name.size()));
                JS_SetPropertyUint32(ctx, a, 1, JS_NewString(ctx, kind_text(e.kind)));
                JS_SetPropertyUint32(ctx, ex, n++, a);
            }
            JSValue r = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, r, 0, im);
            JS_SetPropertyUint32(ctx, r, 1, ex);
            return r;
        }
        case CUSTOM: {
            if (!index(0, page->modules.size(), x)) return range();
            const auto m = page->modules[x];
            const std::string name = text(1);
            JSValue r = JS_NewArray(ctx);
            uint32_t n = 0;
            for (const auto &[k, bytes] : m->customs)
                if (k == name) JS_SetPropertyUint32(ctx, r, n++, JS_NewArrayBufferCopy(ctx, reinterpret_cast<const uint8_t *>(bytes.data()), bytes.size()));
            return r;
        }
        case HOST_FUNC: {  // (module, import, function) -> store function
            if (!index(0, page->modules.size(), x)) return range();
            const auto m = page->modules[x];
            uint32_t i = 0;
            if (!index(1, m->imports.size(), i) || argc < 3 || m->imports[i].kind != FUNC) return range();
            page->host.push_back(JS_DupValue(ctx, argv[2]));
            return JS_NewUint32(ctx, st.add_host_func(m->types[m->imports[i].type], static_cast<uint32_t>(page->host.size() - 1)));
        }
        case FUNC_INDEX: {  // (function) -> store function, or -1 when it is not WebAssembly's
            const auto it = argc > 0 && JS_IsObject(argv[0]) ? page->function_of.find(JS_VALUE_GET_PTR(argv[0])) : page->function_of.end();
            return it == page->function_of.end() ? JS_NewInt32(ctx, -1) : JS_NewUint32(ctx, it->second);
        }
        case INSTANTIATE: {  // (module, [store index per import]) -> [[name, kind, store index]...]
            if (!index(0, page->modules.size(), x) || argc < 2) return range();
            const auto m = page->modules[x];
            std::vector<uint32_t> ids;
            for (uint32_t k = 0; k < m->imports.size(); ++k) {
                JSValue v = JS_GetPropertyUint32(ctx, argv[1], k);
                uint32_t u = 0;
                JS_ToUint32(ctx, &u, v);
                JS_FreeValue(ctx, v);
                const Kind kind = m->imports[k].kind;
                if (u >= (kind == FUNC ? st.funcs.size() : kind == TABLE ? st.tables.size() : kind == MEMORY ? st.memories.size() : st.globals.size()))
                    return range();
                ids.push_back(u);
            }
            Instance *inst = nullptr;
            std::string error;
            try {
                inst = st.instantiate(m, ids, error);
            } catch (const std::bad_alloc &) {
                return no_memory();
            }
            if (inst == nullptr) return page->raise(ctx, 1, "WebAssembly.Instance: " + error);
            switch (st.init(inst)) {
                case Result::TRAP: return page->raise(ctx, 2, st.trap);
                case Result::HOST: return JS_EXCEPTION;
                case Result::OK: break;
            }
            JSValue r = JS_NewArray(ctx);
            uint32_t n = 0;
            for (const auto &e : m->exports) {
                const auto &in = e.kind == FUNC ? inst->funcs : e.kind == TABLE ? inst->tables : e.kind == MEMORY ? inst->memories : inst->globals;
                JSValue a = JS_NewArray(ctx);
                JS_SetPropertyUint32(ctx, a, 0, JS_NewStringLen(ctx, e.name.data(), e.name.size()));
                JS_SetPropertyUint32(ctx, a, 1, JS_NewString(ctx, kind_text(e.kind)));
                JS_SetPropertyUint32(ctx, a, 2, JS_NewUint32(ctx, in[e.index]));
                JS_SetPropertyUint32(ctx, r, n++, a);
            }
            return r;
        }
        case FUNCTION: return index(0, st.funcs.size(), x) ? page->function(x) : range();

        case MEM_NEW:
            try {
                return JS_NewUint32(ctx, st.add_memory(limits(0)));
            } catch (const std::bad_alloc &) {
                return no_memory();
            }
        case MEM_BUFFER: return index(0, st.memories.size(), x) ? page->buffer(x) : range();
        case MEM_GROW: {
            if (!index(0, st.memories.size(), x)) return range();
            const int64_t was = st.grow_memory(*st.memories[x], num(1));
            return was < 0 ? JS_ThrowRangeError(ctx, "WebAssembly.Memory.grow(): cannot grow that far") : JS_NewInt64(ctx, was);
        }

        case TABLE_NEW: {  // (type, min, max, initial)
            uint64_t init = 0;
            TableType t{type_of(text(0)), limits(1)};
            if (given(3) && !page->to_slot(argv[3], t.type, init)) return JS_EXCEPTION;
            try {
                return JS_NewUint32(ctx, st.add_table(t, init));
            } catch (const std::bad_alloc &) {
                return no_memory();
            }
        }
        case TABLE_LENGTH: return index(0, st.tables.size(), x) ? JS_NewInt64(ctx, static_cast<int64_t>(st.tables[x]->refs.size())) : range();
        case TABLE_GET: {
            uint32_t i = 0;
            if (!index(0, st.tables.size(), x) || !index(1, st.tables[x]->refs.size(), i)) return range();
            return page->from_slot(st.tables[x]->refs[i], st.tables[x]->type);
        }
        case TABLE_SET:
        case TABLE_GROW: {  // (table, index or delta, value)
            if (!index(0, st.tables.size(), x)) return range();
            Table &t = *st.tables[x];
            const bool set = magic == TABLE_SET;
            uint32_t i = 0;
            if (set && !index(1, t.refs.size(), i)) return range();
            uint64_t v = 0;
            if (argc > 2 ? !page->to_slot(argv[2], t.type, v) : t.type == EXTERNREF && !page->to_slot(JS_UNDEFINED, t.type, v)) return JS_EXCEPTION;
            if (set) {
                t.refs[i] = v;
                return JS_UNDEFINED;
            }
            const int64_t was = Store::grow_table(t, num(1), v);
            return was < 0 ? JS_ThrowRangeError(ctx, "WebAssembly.Table.grow(): cannot grow that far") : JS_NewInt64(ctx, was);
        }

        case GLOBAL_NEW: {  // (type, mutable, value)
            GlobalType g{type_of(text(0)), argc > 1 && JS_ToBool(ctx, argv[1]) > 0};
            uint64_t v = 0;
            if (argc > 2 && !page->to_slot(argv[2], g.type, v)) return JS_EXCEPTION;
            return JS_NewUint32(ctx, st.add_global(g, v));
        }
        case GLOBAL_GET_: return index(0, st.globals.size(), x) ? page->from_slot(st.globals[x]->value, st.globals[x]->type.type) : range();
        case GLOBAL_SET_: {
            if (!index(0, st.globals.size(), x) || argc < 2) return range();
            Global &g = *st.globals[x];
            if (!g.type.mut) return JS_ThrowTypeError(ctx, "set WebAssembly.Global.value: the global is immutable");
            uint64_t v = 0;
            if (!page->to_slot(argv[1], g.type.type, v)) return JS_EXCEPTION;
            g.value = v;
            return JS_UNDEFINED;
        }
        case TYPES: {  // (store function) -> [parameter types, result types]
            if (!index(0, st.funcs.size(), x)) return range();
            JSValue r = JS_NewArray(ctx);
            JS_SetPropertyUint32(ctx, r, 0, type_list(st.funcs[x]->type.params));
            JS_SetPropertyUint32(ctx, r, 1, type_list(st.funcs[x]->type.results));
            return r;
        }
        default: return JS_UNDEFINED;
    }
}

const JSCFunctionListEntry kWasm[] = {
    JS_CFUNC_MAGIC_DEF("setup", 1, call, SETUP),
    JS_CFUNC_MAGIC_DEF("compile", 1, call, COMPILE),
    JS_CFUNC_MAGIC_DEF("info", 1, call, INFO),
    JS_CFUNC_MAGIC_DEF("custom", 2, call, CUSTOM),
    JS_CFUNC_MAGIC_DEF("hostFunc", 3, call, HOST_FUNC),
    JS_CFUNC_MAGIC_DEF("funcIndex", 1, call, FUNC_INDEX),
    JS_CFUNC_MAGIC_DEF("instantiate", 2, call, INSTANTIATE),
    JS_CFUNC_MAGIC_DEF("func", 1, call, FUNCTION),
    JS_CFUNC_MAGIC_DEF("memNew", 2, call, MEM_NEW),
    JS_CFUNC_MAGIC_DEF("memBuffer", 1, call, MEM_BUFFER),
    JS_CFUNC_MAGIC_DEF("memGrow", 2, call, MEM_GROW),
    JS_CFUNC_MAGIC_DEF("tableNew", 4, call, TABLE_NEW),
    JS_CFUNC_MAGIC_DEF("tableLength", 1, call, TABLE_LENGTH),
    JS_CFUNC_MAGIC_DEF("tableGet", 2, call, TABLE_GET),
    JS_CFUNC_MAGIC_DEF("tableSet", 3, call, TABLE_SET),
    JS_CFUNC_MAGIC_DEF("tableGrow", 3, call, TABLE_GROW),
    JS_CFUNC_MAGIC_DEF("globalNew", 3, call, GLOBAL_NEW),
    JS_CFUNC_MAGIC_DEF("globalGet", 1, call, GLOBAL_GET_),
    JS_CFUNC_MAGIC_DEF("globalSet", 2, call, GLOBAL_SET_),
    JS_CFUNC_MAGIC_DEF("types", 1, call, TYPES),
};

}  // namespace

std::shared_ptr<WasmPage> wasm_begin(JSContext *ctx, JSValueConst native, std::function<bool()> keep_running) {
    static std::atomic<int> next{1};
    auto page = std::make_shared<WasmPage>(ctx);
    page->id = next++;
    WasmPage::pages()[page->id] = page;
    page->store.keep_running = std::move(keep_running);
    page->store.call_host = [p = page.get()](const Func &f, uint64_t *slots) { return p->call_import(f, slots); };
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyFunctionList(ctx, o, kWasm, sizeof(kWasm) / sizeof(kWasm[0]));
    JS_SetPropertyStr(ctx, native, "wasm", o);
    return page;
}

void wasm_end(const std::shared_ptr<WasmPage> &page) {
    if (page) page->end();
}

}  // namespace lwv
