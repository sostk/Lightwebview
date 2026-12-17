// SPDX-License-Identifier: MIT
#include "wasm.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <unordered_map>
#include <unordered_set>

namespace lwv::wasm {
namespace {

constexpr size_t kStackSlots = 512 * 1024;             // 4 MiB, touched as used
constexpr size_t kNativeStack = 1536 * 1024;           // C++ stack nested calls may take
constexpr size_t kMaxMemory = size_t{512} << 20;       // all memories of a page together
constexpr uint32_t kMaxTable = 10'000'000;
constexpr int kTicks = 200'000;  // loop turns and calls between two keep_running()

// Internal operations: the specification's opcode where one fits (0xfc xx is 0x100 + xx), and these.
enum Op : uint32_t {
    OP_MOV = 0x200, OP_CONST, OP_JMP, OP_BR_IF, OP_BR_UNLESS, OP_BR_TABLE, OP_RETURN, OP_RETURN1, OP_RETURNN, OP_LOOP,
    OP_CALL, OP_CALL_INDIRECT, OP_SELECT, OP_GLOBAL_GET, OP_GLOBAL_SET, OP_TRAP,
    OP_TABLE_GET, OP_TABLE_SET, OP_MEMORY_SIZE, OP_MEMORY_GROW, OP_REF_IS_NULL, OP_REF_FUNC,
    OP_ADDI,  // i32.add of a constant
};

[[noreturn]] void bad(const std::string &why) { throw CompileError(why); }

struct Reader {
    const uint8_t *p, *end;
    bool done() const { return p == end; }
    uint8_t u8() {
        if (p >= end) bad("unexpected end");
        return *p++;
    }
    uint32_t u32() {
        uint32_t r = 0;
        for (int s = 0; s < 35; s += 7) {
            const uint8_t b = u8();
            if (s == 28 && (b & 0xf0) != 0) bad(b & 0x80 ? "integer representation too long" : "integer too large");
            r |= static_cast<uint32_t>(b & 0x7f) << s;
            if (!(b & 0x80)) return r;
        }
        bad("integer representation too long");
    }
    int64_t sleb(int bits) {
        int64_t r = 0;
        int s = 0;
        for (;;) {
            const uint8_t b = u8();
            const int left = bits - s;
            if (left < 7) {
                // the last byte: its unused bits must repeat the sign
                if (b & 0x80) bad("integer representation too long");
                const int sign = static_cast<int8_t>(b << 1) >> left;  // the bits from the sign up
                if (sign != 0 && sign != -1) bad("integer too large");
            }
            r |= static_cast<int64_t>(static_cast<uint64_t>(b & 0x7f) << s);
            s += 7;
            if (!(b & 0x80)) {
                if (s < 64 && (b & 0x40)) r |= static_cast<int64_t>(~uint64_t{0} << s);
                return r;
            }
            if (s >= bits) bad("integer representation too long");
        }
    }
    uint64_t fixed(int n) {
        if (end - p < n) bad("unexpected end");
        uint64_t v = 0;
        std::memcpy(&v, p, static_cast<size_t>(n));
        p += n;
        return v;
    }
    Reader sub(uint32_t n) {
        if (static_cast<size_t>(end - p) < n) bad("length out of bounds");
        Reader r{p, p + n};
        p += n;
        return r;
    }
    std::string name() {
        const uint32_t n = u32();
        const Reader r = sub(n);
        // must be UTF-8
        for (const uint8_t *q = r.p; q < r.end;) {
            const uint8_t c = *q;
            const int len = c < 0x80 ? 1 : c >= 0xc2 && c < 0xe0 ? 2 : c >= 0xe0 && c < 0xf0 ? 3 : c >= 0xf0 && c < 0xf5 ? 4 : 0;
            if (len == 0 || r.end - q < len) bad("malformed UTF-8 encoding");
            for (int i = 1; i < len; ++i)
                if ((q[i] & 0xc0) != 0x80) bad("malformed UTF-8 encoding");
            if ((c == 0xe0 && q[1] < 0xa0) || (c == 0xed && q[1] >= 0xa0) || (c == 0xf0 && q[1] < 0x90) || (c == 0xf4 && q[1] >= 0x90))
                bad("malformed UTF-8 encoding");
            q += len;
        }
        return {reinterpret_cast<const char *>(r.p), n};
    }
    Type type() {
        const uint8_t b = u8();
        if ((b >= 0x7c && b <= 0x7f) || b == 0x70 || b == 0x6f) return static_cast<Type>(b);
        if (b == 0x7b) bad("vector instructions are not supported");
        bad("malformed value type");
    }
    Type ref_type() {
        const uint8_t b = u8();
        if (b != 0x70 && b != 0x6f) bad("malformed reference type");
        return static_cast<Type>(b);
    }
    Limits limits(uint32_t range, const char *too_big) {
        const uint8_t f = u8();
        if (f > 1) bad("integer too large: malformed limits flags");
        Limits l;
        l.min = u32();
        l.has_max = f == 1;
        if (l.has_max) l.max = u32();
        if (l.min > range || (l.has_max && l.max > range)) bad(too_big);
        if (l.has_max && l.max < l.min) bad("size minimum must not be greater than maximum");
        return l;
    }
};

uint64_t rotl64(uint64_t v, uint64_t n) { n &= 63; return n ? v << n | v >> (64 - n) : v; }
uint32_t rotl32(uint32_t v, uint32_t n) { n &= 31; return n ? v << n | v >> (32 - n) : v; }

// Numeric instructions 0x45..0xc4: parameter types and the result.
struct Sig {
    Type p0, p1, r;  // p1 ANY: one parameter
};
Sig numeric(uint32_t op) {
    const auto in = [op](uint32_t a, uint32_t b) { return op >= a && op <= b; };
    if (op == 0x45) return {I32, ANY, I32};
    if (in(0x46, 0x4f)) return {I32, I32, I32};
    if (op == 0x50) return {I64, ANY, I32};
    if (in(0x51, 0x5a)) return {I64, I64, I32};
    if (in(0x5b, 0x60)) return {F32, F32, I32};
    if (in(0x61, 0x66)) return {F64, F64, I32};
    if (in(0x67, 0x69)) return {I32, ANY, I32};
    if (in(0x6a, 0x78)) return {I32, I32, I32};
    if (in(0x79, 0x7b)) return {I64, ANY, I64};
    if (in(0x7c, 0x8a)) return {I64, I64, I64};
    if (in(0x8b, 0x91)) return {F32, ANY, F32};
    if (in(0x92, 0x98)) return {F32, F32, F32};
    if (in(0x99, 0x9f)) return {F64, ANY, F64};
    if (in(0xa0, 0xa6)) return {F64, F64, F64};
    switch (op) {
        case 0xa7: return {I64, ANY, I32};
        case 0xa8: case 0xa9: case 0xbc: return {F32, ANY, I32};
        case 0xaa: case 0xab: return {F64, ANY, I32};
        case 0xac: case 0xad: return {I32, ANY, I64};
        case 0xae: case 0xaf: return {F32, ANY, I64};
        case 0xb0: case 0xb1: case 0xbd: return {F64, ANY, I64};
        case 0xb2: case 0xb3: case 0xbe: return {I32, ANY, F32};
        case 0xb4: case 0xb5: return {I64, ANY, F32};
        case 0xb6: return {F64, ANY, F32};
        case 0xb7: case 0xb8: return {I32, ANY, F64};
        case 0xb9: case 0xba: case 0xbf: return {I64, ANY, F64};
        case 0xbb: return {F32, ANY, F64};
        case 0xc0: case 0xc1: return {I32, ANY, I32};
        case 0xc2: case 0xc3: case 0xc4: return {I64, ANY, I64};
        case 0x100: case 0x101: return {F32, ANY, I32};
        case 0x102: case 0x103: return {F64, ANY, I32};
        case 0x104: case 0x105: return {F32, ANY, I64};
        case 0x106: case 0x107: return {F64, ANY, I64};
        default: bad("illegal opcode " + std::to_string(op));
    }
}

// Validates one function body and translates it.
class Translator {
 public:
    Translator(const Module &m, const std::unordered_set<uint32_t> &declared, bool data_count, uint32_t datas)
        : m_(m), declared_(declared), data_count_(data_count), datas_(datas) {}

    Code body(const FuncType &type, Reader r) {
        r_ = r;
        out_ = {};
        stack_.clear();
        ctrl_.clear();
        locals_ = type.params;
        uint64_t total = locals_.size();
        for (uint32_t n = r_.u32(); n > 0; --n) {
            const uint32_t count = r_.u32();
            const Type t = r_.type();
            total += count;
            if (total > 50000) bad("too many locals");
            locals_.insert(locals_.end(), count, t);
        }
        nlocals_ = static_cast<uint32_t>(locals_.size());
        out_.locals = nlocals_;
        out_.frame = std::max<uint32_t>(nlocals_, static_cast<uint32_t>(type.results.size())) + 1;
        barrier_ = 0;
        push_ctrl(0x00, {}, type.results);
        while (!ctrl_.empty()) instruction();
        if (!r_.done()) bad("section size mismatch: code after the function's end");
        return std::move(out_);
    }

 private:
    struct Value {
        Type type;
        uint32_t slot;
    };
    struct Ctrl {
        uint8_t op;  // 0x00 the function, 0x02 block, 0x03 loop, 0x04 if, 0x05 else
        std::vector<Type> params, results;
        size_t height;
        bool unreachable = false, dead = false;  // dead: entered in unreachable code
        uint32_t start = 0;                      // loop: its pc
        std::vector<std::pair<size_t, bool>> fixups;  // instructions (false) or br_table entries (true) to point at the end
        size_t else_jump = SIZE_MAX;
    };

    bool dead() const { return ctrl_.back().unreachable || ctrl_.back().dead; }
    uint32_t canon(size_t i) const { return nlocals_ + static_cast<uint32_t>(i); }
    size_t emit(uint32_t op, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0, uint64_t imm = 0) {
        if (dead()) return SIZE_MAX;
        out_.code.push_back({op, a, b, c, imm});
        return out_.code.size() - 1;
    }
    uint32_t here() {
        barrier_ = out_.code.size();  // a branch lands here: the code before it is not the only way in
        return static_cast<uint32_t>(barrier_);
    }
    void room(size_t height) { out_.frame = std::max(out_.frame, canon(height) + 1); }
    uint32_t push(Type t) {  // in its own slot
        const uint32_t s = canon(stack_.size());
        stack_.push_back({t, s});
        room(stack_.size());
        if (stack_.size() > 60000) bad("function too deep");
        return s;
    }
    void push_all(const std::vector<Type> &ts) {
        for (Type t : ts) push(t);
    }
    Value pop(Type want = ANY) {
        Ctrl &c = ctrl_.back();
        if (stack_.size() == c.height) {
            if (c.unreachable) return {ANY, canon(stack_.size())};
            bad("type mismatch: nothing on the stack");
        }
        const Value v = stack_.back();
        stack_.pop_back();
        if (want != ANY && v.type != ANY && v.type != want)
            bad(std::string("type mismatch: expected ") + type_name(want) + ", got " + type_name(v.type));
        return v;
    }
    void pop_all(const std::vector<Type> &ts) {
        for (size_t i = ts.size(); i-- > 0;) pop(ts[i]);
    }
    // Values that still are a local's move to their own slots.
    void settle(size_t from, uint32_t local = UINT32_MAX) {
        for (size_t i = from; i < stack_.size(); ++i) {
            if (stack_[i].slot == canon(i) || (local != UINT32_MAX && stack_[i].slot != local)) continue;
            emit(OP_MOV, canon(i), stack_[i].slot);
            stack_[i].slot = canon(i);
        }
    }
    void push_ctrl(uint8_t op, std::vector<Type> params, std::vector<Type> results) {
        Ctrl c;
        c.op = op;
        c.params = std::move(params);
        c.results = std::move(results);
        c.height = stack_.size();
        c.dead = !ctrl_.empty() && dead();
        ctrl_.push_back(std::move(c));
        push_all(ctrl_.back().params);
    }
    void unreachable() {
        Ctrl &c = ctrl_.back();
        stack_.resize(c.height);
        c.unreachable = true;
    }
    Ctrl &label(uint32_t depth) {
        if (depth >= ctrl_.size()) bad("unknown label");
        return ctrl_[ctrl_.size() - 1 - depth];
    }
    static const std::vector<Type> &label_types(const Ctrl &c) { return c.op == 0x03 ? c.params : c.results; }
    // Where a branch's values must be: directly above the target's own stack.
    bool in_place(const Ctrl &c, size_t n) const {
        for (size_t i = 0; i < n; ++i)
            if (stack_[stack_.size() - n + i].slot != canon(c.height + i)) return false;
        return true;
    }
    void place(const Ctrl &c, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            const uint32_t from = stack_[stack_.size() - n + i].slot, to = canon(c.height + i);
            if (from != to) emit(OP_MOV, to, from);
        }
    }
    void aim(Ctrl &c, size_t at, bool table = false) {
        if (at == SIZE_MAX) return;
        if (c.op == 0x03) {
            if (table) out_.br_tables[at] = c.start;
            else out_.code[at].imm = c.start;
        } else {
            c.fixups.emplace_back(at, table);
        }
    }
    void emit_return() {
        const auto &rs = ctrl_[0].results;
        const size_t n = rs.size();
        if (dead()) return;
        if (n == 0) {
            emit(OP_RETURN);
        } else if (n == 1) {
            emit(OP_RETURN1, 0, stack_.back().slot);
        } else {
            settle(stack_.size() - n);
            emit(OP_RETURNN, 0, canon(stack_.size() - n), static_cast<uint32_t>(n));
        }
    }
    // The branch itself, its values on the stack already checked.
    void branch(uint32_t depth) {
        if (dead()) return;
        Ctrl &c = label(depth);
        const size_t n = label_types(c).size();
        if (c.op == 0x00) {
            emit_return();
            return;
        }
        place(c, n);
        aim(c, emit(OP_JMP));
    }
    // Every target's types fit what is on the stack, which stays.
    void check_label(uint32_t depth, bool retype = false) {
        const auto types = label_types(label(depth));
        check_types(types);
        if (retype)
            for (size_t i = 0; i < types.size(); ++i) stack_[stack_.size() - types.size() + i].type = types[i];
    }
    void check_types(const std::vector<Type> &types, size_t exactly = SIZE_MAX) {
        std::vector<Value> popped;
        for (size_t i = types.size(); i-- > 0;) popped.push_back(pop(types[i]));
        if (exactly != SIZE_MAX && stack_.size() != exactly) bad("type mismatch: values remaining on stack at end of block");
        for (size_t i = popped.size(); i-- > 0;) {
            // those unreachable code only supposes have the slot they would have
            if (popped[i].type == ANY) popped[i].slot = canon(stack_.size());
            stack_.push_back(popped[i]);
        }
        room(stack_.size());
    }
    void check_label_end(const Ctrl &c) { check_types(c.results, c.height); }
    void call(const FuncType &t, uint32_t op, uint32_t what, uint64_t imm) {
        settle(stack_.size() - std::min(stack_.size(), t.params.size()));
        pop_all(t.params);
        const uint32_t base = canon(stack_.size());
        room(stack_.size() + std::max(t.params.size(), t.results.size()));
        emit(op, base, what, 0, imm);
        push_all(t.results);
    }
    FuncType block_type() {
        if (r_.p < r_.end && (*r_.p & 0xc0) == 0x40) {
            if (*r_.p == 0x40) {
                ++r_.p;
                return {};
            }
            return {{}, {r_.type()}};
        }
        const int64_t i = r_.sleb(33);
        if (i < 0 || static_cast<size_t>(i) >= m_.types.size()) bad("unknown type");
        return m_.types[static_cast<size_t>(i)];
    }
    const TableType &table(uint32_t i) {
        if (i >= m_.tables.size()) bad("unknown table");
        return m_.tables[i];
    }
    void need_memory() {
        if (m_.memories.empty()) bad("unknown memory");
    }
    uint32_t memarg(uint32_t natural) {
        need_memory();
        const uint32_t align = r_.u32();
        if (align >= 32) bad("malformed memop flags");
        if (align > natural) bad("alignment must not be larger than natural");
        return r_.u32();
    }
    void zero() {
        if (r_.u8() != 0) bad("zero byte expected");
    }
    void set_local(uint32_t x, const Value &v) {
        settle(0, x);  // readers of the old value
        if (v.slot == x || dead()) return;
        // The instruction that just made the value can write the local itself.
        std::vector<Instr> &code = out_.code;
        if (v.slot >= nlocals_ && code.size() > barrier_ && code.back().a == v.slot && writes(code.back().op)) {
            code.back().a = x;
            return;
        }
        emit(OP_MOV, x, v.slot);
    }
    static bool writes(uint32_t op) {
        return (op >= 0x28 && op <= 0x35) || (op >= 0x45 && op <= 0xc4) || (op >= 0x100 && op <= 0x107) || op == OP_MOV || op == OP_CONST ||
               op == OP_SELECT || op == OP_GLOBAL_GET || op == OP_MEMORY_SIZE || op == OP_REF_IS_NULL || op == OP_REF_FUNC || op == OP_ADDI;
    }

    void instruction();
    void extended();

    const Module &m_;
    const std::unordered_set<uint32_t> &declared_;
    bool data_count_;
    uint32_t datas_;
    Reader r_{};
    Code out_;
    std::vector<Type> locals_;
    uint32_t nlocals_ = 0;
    std::vector<Value> stack_;
    std::vector<Ctrl> ctrl_;
    size_t barrier_ = 0;
};

void Translator::instruction() {
    const uint8_t op = r_.u8();
    switch (op) {
        case 0x00:
            emit(OP_TRAP);
            unreachable();
            return;
        case 0x01: return;
        case 0x02:
        case 0x03: {
            const FuncType t = block_type();
            settle(0);
            pop_all(t.params);
            push_ctrl(op, t.params, t.results);
            if (op == 0x03) {
                ctrl_.back().start = here();
                emit(OP_LOOP);
            }
            return;
        }
        case 0x04: {
            const FuncType t = block_type();
            const Value cond = pop(I32);
            settle(0);
            pop_all(t.params);
            const size_t at = emit(OP_BR_UNLESS, 0, cond.slot);
            push_ctrl(op, t.params, t.results);
            ctrl_.back().else_jump = at;
            return;
        }
        case 0x05:
        case 0x0b: {
            Ctrl &c = ctrl_.back();
            if (op == 0x05 && c.op != 0x04) bad("else without if");
            const size_t n = c.results.size();
            check_label_end(c);
            if (op == 0x05) {
                if (!dead()) {
                    place(c, n);
                    const size_t at = emit(OP_JMP);
                    if (at != SIZE_MAX) c.fixups.emplace_back(at, false);
                }
                if (c.else_jump != SIZE_MAX) out_.code[c.else_jump].imm = here();
                c.else_jump = SIZE_MAX;
                c.op = 0x05;
                c.unreachable = false;
                stack_.resize(c.height);
                push_all(c.params);
                return;
            }
            if (c.op == 0x00) {
                emit_return();
                ctrl_.pop_back();
                return;
            }
            if (c.op == 0x04 && c.params != c.results) bad("type mismatch: if without else");
            place(c, n);
            if (c.else_jump != SIZE_MAX) out_.code[c.else_jump].imm = here();
            if (!c.fixups.empty()) {
                const uint32_t pc = here();
                for (const auto &[at, table] : c.fixups) {
                    if (table) out_.br_tables[at] = pc;
                    else out_.code[at].imm = pc;
                }
            }
            const std::vector<Type> results = std::move(c.results);
            const size_t height = c.height;
            ctrl_.pop_back();
            stack_.resize(height);
            push_all(results);
            return;
        }
        case 0x0c: {
            const uint32_t d = r_.u32();
            check_label(d);
            branch(d);
            unreachable();
            return;
        }
        case 0x0d: {
            const uint32_t d = r_.u32();
            const Value cond = pop(I32);
            check_label(d, true);
            if (dead()) return;
            Ctrl &c = label(d);
            if (c.op != 0x00 && in_place(c, label_types(c).size())) {
                aim(c, emit(OP_BR_IF, 0, cond.slot));
            } else {
                // the moves must not touch what stays when the branch is not taken: they go to slots below
                // the values only, but a kept value may live in one of those
                const size_t skip = emit(OP_BR_UNLESS, 0, cond.slot);
                const std::vector<Value> kept = stack_;
                branch(d);
                stack_ = kept;
                out_.code[skip].imm = here();
            }
            return;
        }
        case 0x0e: {
            const uint32_t n = r_.u32();
            if (n > 1'000'000 || n > static_cast<size_t>(r_.end - r_.p)) bad("br_table too large");
            std::vector<uint32_t> targets;
            for (uint32_t i = 0; i <= n; ++i) targets.push_back(r_.u32());
            const Value index = pop(I32);
            const size_t arity = label_types(label(targets.back())).size();
            for (uint32_t d : targets) {
                if (label_types(label(d)).size() != arity) bad("type mismatch: br_table targets differ");
                check_label(d);
            }
            if (!dead()) {
                // index may sit in the slot above the values: read before any move
                const size_t at = out_.br_tables.size();
                emit(OP_BR_TABLE, n, index.slot, 0, at);
                out_.br_tables.resize(at + targets.size());
                std::unordered_map<uint32_t, uint32_t> stubs;  // depth -> code that moves the values and jumps
                for (size_t i = 0; i < targets.size(); ++i) {
                    Ctrl &c = label(targets[i]);
                    if (c.op != 0x00 && in_place(c, arity)) {
                        aim(c, at + i, true);
                        continue;
                    }
                    auto [it, fresh] = stubs.emplace(targets[i], 0);
                    if (fresh) {
                        it->second = here();
                        const std::vector<Value> kept = stack_;
                        branch(targets[i]);
                        stack_ = kept;
                    }
                    out_.br_tables[at + i] = it->second;
                }
                here();
            }
            unreachable();
            return;
        }
        case 0x0f:
            check_label(static_cast<uint32_t>(ctrl_.size() - 1));
            emit_return();
            unreachable();
            return;
        case 0x10: {
            const uint32_t f = r_.u32();
            if (f >= m_.func_types.size()) bad("unknown function");
            const FuncType &t = m_.types[m_.func_types[f]];
            call(t, OP_CALL, f, 0);
            return;
        }
        case 0x11: {
            const uint32_t ty = r_.u32(), tb = r_.u32();
            if (table(tb).type != FUNCREF) bad("type mismatch: call_indirect needs a funcref table");
            if (ty >= m_.types.size()) bad("unknown type");
            const Value index = pop(I32);
            call(m_.types[ty], OP_CALL_INDIRECT, index.slot, static_cast<uint64_t>(tb) << 32 | ty);
            return;
        }
        case 0x1a: pop(); return;
        case 0x1b:
        case 0x1c: {
            Type t = ANY;
            if (op == 0x1c) {
                if (r_.u32() != 1) bad("invalid result arity");
                t = r_.type();
            }
            const Value cond = pop(I32), b = pop(t), a = pop(t);
            if (op == 0x1b) {
                if (is_ref(a.type) || is_ref(b.type)) bad("type mismatch: select of references needs a type");
                if (a.type != ANY && b.type != ANY && a.type != b.type) bad("type mismatch: select");
                t = a.type != ANY ? a.type : b.type;
            }
            const uint32_t to = push(t);
            emit(OP_SELECT, to, a.slot, b.slot, cond.slot);
            return;
        }
        case 0x20:
        case 0x21:
        case 0x22: {
            const uint32_t x = r_.u32();
            if (x >= nlocals_) bad("unknown local");
            if (op == 0x20) {
                push(locals_[x]);
                stack_.back().slot = x;
                return;
            }
            const Value v = pop(locals_[x]);
            set_local(x, v);
            if (op == 0x22) {
                push(locals_[x]);
                stack_.back().slot = x;
            }
            return;
        }
        case 0x23:
        case 0x24: {
            const uint32_t x = r_.u32();
            if (x >= m_.globals.size()) bad("unknown global");
            const GlobalType &g = m_.globals[x];
            if (op == 0x23) {
                emit(OP_GLOBAL_GET, push(g.type), x);
            } else {
                if (!g.mut) bad("global is immutable");
                emit(OP_GLOBAL_SET, x, pop(g.type).slot);
            }
            return;
        }
        case 0x25: {
            const uint32_t t = r_.u32();
            const Type ty = table(t).type;
            const Value i = pop(I32);
            emit(OP_TABLE_GET, push(ty), i.slot, t);
            return;
        }
        case 0x26: {
            const uint32_t t = r_.u32();
            const Value v = pop(table(t).type), i = pop(I32);
            emit(OP_TABLE_SET, t, i.slot, v.slot);
            return;
        }
        case 0x3f:
            zero();
            need_memory();
            emit(OP_MEMORY_SIZE, push(I32));
            return;
        case 0x40: {
            zero();
            need_memory();
            const Value n = pop(I32);
            emit(OP_MEMORY_GROW, push(I32), n.slot);
            return;
        }
        case 0x41: emit(OP_CONST, push(I32), 0, 0, static_cast<uint32_t>(r_.sleb(32))); return;
        case 0x42: emit(OP_CONST, push(I64), 0, 0, static_cast<uint64_t>(r_.sleb(64))); return;
        case 0x43: emit(OP_CONST, push(F32), 0, 0, r_.fixed(4)); return;
        case 0x44: emit(OP_CONST, push(F64), 0, 0, r_.fixed(8)); return;
        case 0xd0: emit(OP_CONST, push(r_.ref_type()), 0, 0, 0); return;
        case 0xd1: {
            const Value v = pop();
            if (v.type != ANY && !is_ref(v.type)) bad("type mismatch: ref.is_null");
            emit(OP_REF_IS_NULL, push(I32), v.slot);
            return;
        }
        case 0xd2: {
            const uint32_t f = r_.u32();
            if (f >= m_.func_types.size()) bad("unknown function");
            if (!declared_.count(f)) bad("undeclared function reference");
            emit(OP_REF_FUNC, push(FUNCREF), f);
            return;
        }
        case 0xfc: extended(); return;
        case 0xfd: bad("vector instructions are not supported");
        default: break;
    }
    if (op >= 0x28 && op <= 0x3e) {
        static const struct {
            uint8_t align;
            Type type;
        } kMem[] = {{2, I32}, {3, I64}, {2, F32}, {3, F64}, {0, I32}, {0, I32}, {1, I32}, {1, I32}, {0, I64}, {0, I64}, {1, I64}, {1, I64},
                    {2, I64}, {2, I64}, {2, I32}, {3, I64}, {2, F32}, {3, F64}, {0, I32}, {1, I32}, {0, I64}, {1, I64}, {2, I64}};
        const auto &k = kMem[op - 0x28];
        const uint32_t offset = memarg(k.align);
        if (op <= 0x35) {
            const Value a = pop(I32);
            emit(op, push(k.type), a.slot, 0, offset);
        } else {
            const Value v = pop(k.type), a = pop(I32);
            emit(op, 0, a.slot, v.slot, offset);
        }
        return;
    }
    if (op < 0x45 || op > 0xc4) bad("illegal opcode " + std::to_string(op));
    const Sig s = numeric(op);
    const Value y = pop(s.p1 == ANY ? s.p0 : s.p1);
    if (s.p1 == ANY) {
        emit(op, push(s.r), y.slot);
        return;
    }
    const Value x = pop(s.p0);
    std::vector<Instr> &code = out_.code;
    // x + constant
    if ((op == 0x6a || op == 0x6b) && !dead() && code.size() > barrier_ && code.back().op == OP_CONST && code.back().a == y.slot && y.slot >= nlocals_) {
        const uint32_t k = static_cast<uint32_t>(code.back().imm);
        code.pop_back();
        emit(OP_ADDI, push(s.r), x.slot, 0, op == 0x6a ? k : 0u - k);
        return;
    }
    emit(op, push(s.r), x.slot, y.slot);
}

void Translator::extended() {
    const uint32_t op = r_.u32();
    if (op <= 7) {
        const Sig s = numeric(0x100 + op);
        const Value x = pop(s.p0);
        emit(0x100 + op, push(s.r), x.slot);
        return;
    }
    const auto three = [&](uint32_t code, uint64_t imm, Type a, Type b, Type c) {
        const Value n = pop(c), s = pop(b), d = pop(a);
        emit(code, d.slot, s.slot, n.slot, imm);
    };
    switch (op) {
        case 8: {
            const uint32_t seg = r_.u32();
            zero();
            need_memory();
            if (!data_count_) bad("data count section required");
            if (seg >= datas_) bad("unknown data segment");
            three(0x108, seg, I32, I32, I32);
            return;
        }
        case 9: {
            const uint32_t seg = r_.u32();
            if (!data_count_) bad("data count section required");
            if (seg >= datas_) bad("unknown data segment");
            emit(0x109, seg);
            return;
        }
        case 10:
            zero();
            zero();
            need_memory();
            three(0x10a, 0, I32, I32, I32);
            return;
        case 11:
            zero();
            need_memory();
            three(0x10b, 0, I32, I32, I32);
            return;
        case 12: {
            const uint32_t seg = r_.u32(), t = r_.u32();
            if (seg >= m_.elements.size()) bad("unknown elem segment");
            if (table(t).type != m_.elements[seg].type) bad("type mismatch: table.init");
            three(0x10c, static_cast<uint64_t>(t) << 32 | seg, I32, I32, I32);
            return;
        }
        case 13: {
            const uint32_t seg = r_.u32();
            if (seg >= m_.elements.size()) bad("unknown elem segment");
            emit(0x10d, seg);
            return;
        }
        case 14: {
            const uint32_t d = r_.u32(), s = r_.u32();
            if (table(d).type != table(s).type) bad("type mismatch: table.copy");
            three(0x10e, static_cast<uint64_t>(d) << 32 | s, I32, I32, I32);
            return;
        }
        case 15: {
            const uint32_t t = r_.u32();
            const Type ty = table(t).type;
            const Value n = pop(I32), v = pop(ty);
            emit(0x10f, push(I32), v.slot, n.slot, t);
            return;
        }
        case 16: {
            const uint32_t t = r_.u32();
            table(t);
            emit(0x110, push(I32), t);
            return;
        }
        case 17: {
            const uint32_t t = r_.u32();
            three(0x111, t, I32, table(t).type, I32);
            return;
        }
        default: bad("illegal opcode 0xfc " + std::to_string(op));
    }
}

}  // namespace

const char *type_name(Type t) {
    switch (t) {
        case I32: return "i32";
        case I64: return "i64";
        case F32: return "f32";
        case F64: return "f64";
        case FUNCREF: return "funcref";
        case EXTERNREF: return "externref";
        default: return "any";
    }
}

// ---- modules ------------------------------------------------------------------------------------------

namespace {

ConstExpr const_expr(Reader &r, const Module &m, Type want, std::unordered_set<uint32_t> &declared) {
    ConstExpr e;
    std::vector<Type> st;
    for (;;) {
        const uint8_t op = r.u8();
        if (op == 0x0b) break;
        switch (op) {
            case 0x41: e.ops.push_back({op, static_cast<uint32_t>(r.sleb(32))}); st.push_back(I32); break;
            case 0x42: e.ops.push_back({op, static_cast<uint64_t>(r.sleb(64))}); st.push_back(I64); break;
            case 0x43: e.ops.push_back({op, r.fixed(4)}); st.push_back(F32); break;
            case 0x44: e.ops.push_back({op, r.fixed(8)}); st.push_back(F64); break;
            case 0xd0: st.push_back(r.ref_type()); e.ops.push_back({op, 0}); break;
            case 0xd2: {
                const uint32_t f = r.u32();
                if (f >= m.func_types.size()) bad("unknown function");
                declared.insert(f);
                e.ops.push_back({op, f});
                st.push_back(FUNCREF);
                break;
            }
            case 0x23: {
                const uint32_t g = r.u32();
                if (g >= m.globals.size()) bad("unknown global");
                if (m.globals[g].mut) bad("constant expression required");
                e.ops.push_back({op, g});
                st.push_back(m.globals[g].type);
                break;
            }
            case 0x6a: case 0x6b: case 0x6c: case 0x7c: case 0x7d: case 0x7e: {  // extended constant expressions
                const Type t = op < 0x70 ? I32 : I64;
                if (st.size() < 2 || st.back() != t || st[st.size() - 2] != t) bad("type mismatch");
                st.pop_back();
                e.ops.push_back({op, 0});
                break;
            }
            default:
                if (op == 0xfd) bad("vector instructions are not supported");
                if (op > 0xc4 && op != 0xfc) bad("illegal opcode " + std::to_string(op));
                bad("constant expression required");
        }
    }
    if (st.size() != 1 || st[0] != want) bad("type mismatch: constant expression");
    return e;
}

}  // namespace

std::shared_ptr<const Module> Module::compile(const uint8_t *data, size_t size) {
    auto mod = std::make_shared<Module>();
    Module &m = *mod;
    Reader r{data, data + size};
    if (size < 4 || std::memcmp(data, "\0asm", 4) != 0) bad("expected magic word 00 61 73 6d");
    r.p += 4;
    if (r.fixed(4) != 1) bad("unknown binary version");
    static const int kOrder[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 12, 10};  // data count sits before code
    int last = 0;
    std::unordered_set<uint32_t> declared;
    bool has_count = false;
    uint32_t count = 0, bodies = 0;
    const auto table_type = [&](Reader &s) {
        TableType t;
        t.type = s.ref_type();
        t.limits = s.limits(UINT32_MAX, "");
        return t;
    };
    const auto memory_type = [&](Reader &s) {
        return s.limits(65536, "memory size must be at most 65536 pages (4GiB)");
    };
    const auto global_type = [&](Reader &s) {
        GlobalType g;
        g.type = s.type();
        const uint8_t mut = s.u8();
        if (mut > 1) bad("malformed mutability");
        g.mut = mut == 1;
        return g;
    };
    // a count can be no more than the bytes that follow, whatever it says
    const auto entries = [](Reader &s) {
        const uint32_t n = s.u32();
        if (n > static_cast<size_t>(s.end - s.p)) bad("unexpected end of section or function");
        return n;
    };
    while (!r.done()) {
        const uint8_t id = r.u8();
        if (id > 12) bad("malformed section id");
        const uint32_t len = r.u32();
        Reader s = r.sub(len);
        if (id == 0) {
            std::string name = s.name();
            m.customs.emplace_back(std::move(name), std::string(reinterpret_cast<const char *>(s.p), static_cast<size_t>(s.end - s.p)));
            continue;
        }
        if (kOrder[id] <= last) bad("unexpected content after last section");
        last = kOrder[id];
        switch (id) {
            case 1:
                for (uint32_t n = entries(s); n > 0; --n) {
                    if (s.u8() != 0x60) bad("malformed function type");
                    FuncType t;
                    for (uint32_t k = entries(s); k > 0; --k) t.params.push_back(s.type());
                    for (uint32_t k = entries(s); k > 0; --k) t.results.push_back(s.type());
                    if (t.params.size() > 1000 || t.results.size() > 1000) bad("too many parameters or results");
                    m.types.push_back(std::move(t));
                }
                break;
            case 2:
                for (uint32_t n = entries(s); n > 0; --n) {
                    Import i;
                    i.module = s.name();
                    i.name = s.name();
                    const uint8_t k = s.u8();
                    if (k > 3) bad("malformed import kind");
                    i.kind = static_cast<Kind>(k);
                    if (k == FUNC) {
                        i.type = s.u32();
                        if (i.type >= m.types.size()) bad("unknown type");
                        m.func_types.push_back(i.type);
                        ++m.imported_funcs;
                    } else if (k == TABLE) {
                        m.tables.push_back(i.table = table_type(s));
                        ++m.imported_tables;
                    } else if (k == MEMORY) {
                        m.memories.push_back(i.memory = memory_type(s));
                        ++m.imported_memories;
                    } else {
                        m.globals.push_back(i.global = global_type(s));
                        ++m.imported_globals;
                    }
                    m.imports.push_back(std::move(i));
                }
                break;
            case 3:
                for (uint32_t n = entries(s); n > 0; --n) {
                    const uint32_t t = s.u32();
                    if (t >= m.types.size()) bad("unknown type");
                    m.func_types.push_back(t);
                }
                break;
            case 4:
                for (uint32_t n = entries(s); n > 0; --n) m.tables.push_back(table_type(s));
                break;
            case 5:
                for (uint32_t n = entries(s); n > 0; --n) m.memories.push_back(memory_type(s));
                break;
            case 6:
                for (uint32_t n = entries(s); n > 0; --n) {
                    const GlobalType g = global_type(s);
                    m.global_inits.push_back(const_expr(s, m, g.type, declared));
                    m.globals.push_back(g);
                }
                break;
            case 7: {
                std::unordered_set<std::string> names;
                for (uint32_t n = entries(s); n > 0; --n) {
                    Export e;
                    e.name = s.name();
                    const uint8_t k = s.u8();
                    if (k > 3) bad("malformed export kind");
                    e.kind = static_cast<Kind>(k);
                    e.index = s.u32();
                    const size_t have = k == FUNC ? m.func_types.size() : k == TABLE ? m.tables.size() : k == MEMORY ? m.memories.size() : m.globals.size();
                    if (e.index >= have) bad(std::string("unknown ") + (k == FUNC ? "function" : k == TABLE ? "table" : k == MEMORY ? "memory" : "global"));
                    if (!names.insert(e.name).second) bad("duplicate export name");
                    if (k == FUNC) declared.insert(e.index);
                    m.exports.push_back(std::move(e));
                }
                break;
            }
            case 8: {
                m.start = s.u32();
                m.has_start = true;
                if (m.start >= m.func_types.size()) bad("unknown function");
                const FuncType &t = m.types[m.func_types[m.start]];
                if (!t.params.empty() || !t.results.empty()) bad("start function must take and return nothing");
                break;
            }
            case 9:
                for (uint32_t n = entries(s); n > 0; --n) {
                    const uint32_t f = s.u32();
                    if (f > 7) bad("malformed elements segment kind");
                    Segment g;
                    g.mode = !(f & 1) ? Segment::ACTIVE : f & 2 ? Segment::DECLARED : Segment::PASSIVE;
                    if (!(f & 1)) {
                        if (f & 2) g.target = s.u32();
                        g.offset = const_expr(s, m, I32, declared);
                    }
                    if (f & 3) {
                        if (f & 4) g.type = s.ref_type();
                        else if (s.u8() != 0) bad("malformed element kind");
                    }
                    if (g.mode == Segment::ACTIVE) {
                        if (g.target >= m.tables.size()) bad("unknown table");
                        if (m.tables[g.target].type != g.type) bad("type mismatch: element segment");
                    }
                    for (uint32_t k = entries(s); k > 0; --k) {
                        if (f & 4) {
                            g.elems.push_back(const_expr(s, m, g.type, declared));
                        } else {
                            const uint32_t fn = s.u32();
                            if (fn >= m.func_types.size()) bad("unknown function");
                            declared.insert(fn);
                            ConstExpr e;
                            e.ops.push_back({0xd2, fn});
                            g.elems.push_back(std::move(e));
                        }
                    }
                    m.elements.push_back(std::move(g));
                }
                break;
            case 10: {
                const uint32_t n = entries(s);
                bodies = n;
                if (n != m.func_types.size() - m.imported_funcs) bad("function and code section have inconsistent lengths");
                if (m.memories.size() > 1) bad("multiple memories");
                Translator t(m, declared, has_count, count);
                m.codes.reserve(n);
                for (uint32_t i = 0; i < n; ++i) {
                    const uint32_t bytes = s.u32();
                    m.codes.push_back(t.body(m.types[m.func_types[m.imported_funcs + i]], s.sub(bytes)));
                }
                break;
            }
            case 11:
                for (uint32_t n = entries(s); n > 0; --n) {
                    const uint32_t f = s.u32();
                    if (f > 2) bad("malformed data segment kind");
                    Segment g;
                    g.mode = f == 1 ? Segment::PASSIVE : Segment::ACTIVE;
                    if (f == 2) g.target = s.u32();
                    if (f != 1) {
                        if (g.target >= m.memories.size()) bad("unknown memory");
                        g.offset = const_expr(s, m, I32, declared);
                    }
                    const uint32_t bytes = s.u32();
                    const Reader b = s.sub(bytes);
                    g.bytes.assign(reinterpret_cast<const char *>(b.p), bytes);
                    m.data.push_back(std::move(g));
                }
                break;
            case 12:
                count = s.u32();
                has_count = true;
                break;
            default: break;
        }
        if (!s.done()) bad("section size mismatch");
    }
    if (bodies != m.func_types.size() - m.imported_funcs) bad("function and code section have inconsistent lengths");
    if (has_count && count != m.data.size()) bad("data count and data section have inconsistent lengths");
    if (m.memories.size() > 1) bad("multiple memories");
    return mod;
}

// ---- the store ----------------------------------------------------------------------------------------

Block::Block(size_t n) : size(n) {
    data = static_cast<uint8_t *>(std::calloc(n > 0 ? n : 1, 1));
    if (data == nullptr) throw std::bad_alloc();
}
Block::~Block() { std::free(data); }

Store::Store() = default;
Store::~Store() { std::free(stack_); }

// Made for the first call: every page has a store, few run WebAssembly.
void Store::make_stack() {
    stack_ = static_cast<uint64_t *>(std::calloc(kStackSlots, sizeof(uint64_t)));
    if (stack_ == nullptr) throw std::bad_alloc();
    end_ = stack_ + kStackSlots;
    top_ = stack_;
}

uint32_t Store::add_memory(const Limits &l) {
    const size_t n = static_cast<size_t>(l.min) * kPage;
    if (l.min > kMaxMemory / kPage || memory_bytes_ + n > kMaxMemory) throw std::bad_alloc();
    auto m = std::make_unique<Memory>();
    m->block = std::make_shared<Block>(n);
    m->limits = l;
    memory_bytes_ += n;
    memories.push_back(std::move(m));
    return static_cast<uint32_t>(memories.size() - 1);
}
uint32_t Store::add_table(const TableType &t, uint64_t init) {
    if (t.limits.min > kMaxTable) throw std::bad_alloc();
    auto x = std::make_unique<Table>();
    x->type = t.type;
    x->limits = t.limits;
    x->refs.assign(t.limits.min, init);
    tables.push_back(std::move(x));
    return static_cast<uint32_t>(tables.size() - 1);
}
uint32_t Store::add_global(const GlobalType &t, uint64_t v) {
    globals.push_back(std::make_unique<Global>(Global{t, v}));
    return static_cast<uint32_t>(globals.size() - 1);
}
uint32_t Store::add_host_func(const FuncType &t, uint32_t host) {
    auto f = std::make_unique<Func>();
    f->type = t;
    f->host = host;
    funcs.push_back(std::move(f));
    return static_cast<uint32_t>(funcs.size() - 1);
}

int64_t Store::grow_memory(Memory &m, uint32_t pages) {
    const size_t old = m.block->size;
    const uint64_t now = old / kPage, want = now + pages, most = m.limits.has_max ? m.limits.max : 65536;
    if (want > most || memory_bytes_ + static_cast<uint64_t>(pages) * kPage > kMaxMemory) return -1;
    try {
        auto b = std::make_shared<Block>(static_cast<size_t>(want) * kPage);
        if (old > 0) std::memcpy(b->data, m.block->data, old);
        m.block = std::move(b);
    } catch (const std::bad_alloc &) {
        return -1;
    }
    memory_bytes_ += static_cast<size_t>(pages) * kPage;
    if (m.grown) m.grown();
    return static_cast<int64_t>(now);
}

int64_t Store::grow_table(Table &t, uint32_t by, uint64_t init) {
    const uint64_t now = t.refs.size(), want = now + by;
    if (want > (t.limits.has_max ? t.limits.max : UINT32_MAX) || want > kMaxTable) return -1;
    t.refs.resize(static_cast<size_t>(want), init);
    return static_cast<int64_t>(now);
}

uint64_t Store::eval(const ConstExpr &e, const Instance &i) const {
    std::vector<uint64_t> st;
    for (const auto &o : e.ops) {
        switch (o.op) {
            case 0x23: st.push_back(globals[i.globals[o.imm]]->value); break;
            case 0xd2: st.push_back(uint64_t{i.funcs[o.imm]} + 1); break;
            case 0x6a: case 0x6b: case 0x6c: case 0x7c: case 0x7d: case 0x7e: {
                const uint64_t b = st.back();
                st.pop_back();
                uint64_t &a = st.back();
                a = o.op == 0x6a || o.op == 0x7c ? a + b : o.op == 0x6b || o.op == 0x7d ? a - b : a * b;
                if (o.op < 0x70) a = static_cast<uint32_t>(a);
                break;
            }
            default: st.push_back(o.imm);
        }
    }
    return st.back();
}

Instance *Store::instantiate(std::shared_ptr<const Module> module, const std::vector<uint32_t> &imports, std::string &error) {
    const Module &m = *module;
    auto inst = std::make_unique<Instance>();
    Instance &i = *inst;
    const auto fits = [](const Limits &have, uint64_t size, const Limits &want) {
        return size >= want.min && (!want.has_max || (have.has_max && have.max <= want.max));
    };
    for (size_t k = 0; k < m.imports.size(); ++k) {
        const Import &im = m.imports[k];
        const uint32_t x = imports.at(k);
        bool ok = false;
        switch (im.kind) {
            case FUNC: ok = funcs.at(x)->type == m.types[im.type]; i.funcs.push_back(x); break;
            case TABLE: {
                const Table &t = *tables.at(x);
                ok = t.type == im.table.type && fits(t.limits, t.refs.size(), im.table.limits);
                i.tables.push_back(x);
                break;
            }
            case MEMORY: {
                const Memory &mem = *memories.at(x);
                ok = fits(mem.limits, mem.block->size / kPage, im.memory);
                i.memories.push_back(x);
                break;
            }
            case GLOBAL: {
                const GlobalType &g = globals.at(x)->type;
                ok = g.type == im.global.type && g.mut == im.global.mut;
                i.globals.push_back(x);
                break;
            }
        }
        if (!ok) {
            error = "import " + im.module + "." + im.name + ": incompatible import type";
            return nullptr;
        }
    }
    for (size_t k = 0; k < m.codes.size(); ++k) {
        auto f = std::make_unique<Func>();
        f->type = m.types[m.func_types[m.imported_funcs + k]];
        f->instance = &i;
        f->code = &m.codes[k];
        i.funcs.push_back(static_cast<uint32_t>(funcs.size()));
        funcs.push_back(std::move(f));
    }
    for (size_t k = m.imported_tables; k < m.tables.size(); ++k) i.tables.push_back(add_table(m.tables[k], 0));
    for (size_t k = m.imported_memories; k < m.memories.size(); ++k) i.memories.push_back(add_memory(m.memories[k]));
    for (size_t k = 0; k < m.global_inits.size(); ++k) i.globals.push_back(add_global(m.globals[m.imported_globals + k], eval(m.global_inits[k], i)));
    i.dropped_elements.resize(m.elements.size());
    i.dropped_data.resize(m.data.size());
    i.module = std::move(module);
    instances.push_back(std::move(inst));
    return instances.back().get();
}

Result Store::init(Instance *inst) {
    Instance &i = *inst;
    const Module &m = *i.module;
    for (size_t k = 0; k < m.elements.size(); ++k) {
        const Segment &g = m.elements[k];
        if (g.mode == Segment::ACTIVE) {
            const uint32_t at = static_cast<uint32_t>(eval(g.offset, i));
            if (!table_init(i, static_cast<uint32_t>(k), g.target, at, 0, static_cast<uint32_t>(g.elems.size()))) return fail("out of bounds table access");
        }
        if (g.mode != Segment::PASSIVE) i.dropped_elements[k] = true;
    }
    for (size_t k = 0; k < m.data.size(); ++k) {
        const Segment &g = m.data[k];
        if (g.mode != Segment::ACTIVE) continue;
        const uint32_t at = static_cast<uint32_t>(eval(g.offset, i));
        if (!memory_init(i, static_cast<uint32_t>(k), at, 0, static_cast<uint32_t>(g.bytes.size()))) return fail("out of bounds memory access");
        i.dropped_data[k] = true;
    }
    return m.has_start ? call(i.funcs[m.start]) : Result::OK;
}

bool Store::table_init(Instance &i, uint32_t seg, uint32_t table, uint32_t d, uint32_t s, uint32_t n) {
    const auto &elems = i.module->elements[seg].elems;
    auto &refs = tables[i.tables[table]]->refs;
    const size_t have = i.dropped_elements[seg] ? 0 : elems.size();
    if (uint64_t{s} + n > have || uint64_t{d} + n > refs.size()) return false;
    for (uint32_t k = 0; k < n; ++k) refs[d + k] = eval(elems[s + k], i);
    return true;
}
bool Store::memory_init(Instance &i, uint32_t seg, uint32_t d, uint32_t s, uint32_t n) {
    const std::string &bytes = i.module->data[seg].bytes;
    Block &b = *memories[i.memories[0]]->block;
    const size_t have = i.dropped_data[seg] ? 0 : bytes.size();
    if (uint64_t{s} + n > have || uint64_t{d} + n > b.size) return false;
    if (n > 0) std::memcpy(b.data + d, bytes.data() + s, n);
    return true;
}

Result Store::call(uint32_t func) {
    const bool outermost = native_base_ == nullptr;
    if (outermost) native_base_ = static_cast<const char *>(__builtin_frame_address(0));
    const Result r = call_at(*funcs[func], slots());
    if (outermost) native_base_ = nullptr;
    return r;
}

// fp[0..] holds the arguments, then the results.
Result Store::call_at(const Func &f, uint64_t *fp) {
    if (closed) return fail("the page has ended");
    const std::ptrdiff_t deep = native_base_ - static_cast<const char *>(__builtin_frame_address(0));
    if (static_cast<size_t>(deep < 0 ? -deep : deep) > kNativeStack) return fail("stack overflow");
    uint64_t *const saved = top_;
    if (f.instance == nullptr) {
        const size_t n = std::max(f.type.params.size(), f.type.results.size()) + 1;
        if (static_cast<size_t>(end_ - fp) < n) return fail("stack overflow");
        top_ = fp + n;  // what the host calls back runs above
        const bool ok = call_host(f, fp);
        top_ = saved;
        if (closed) return fail("the page has ended");
        return ok ? Result::OK : Result::HOST;
    }
    if (static_cast<size_t>(end_ - fp) < size_t{f.code->frame} + 1) return fail("stack overflow");
    const size_t params = f.type.params.size();
    std::fill(fp + params, fp + f.code->locals, 0);
    top_ = fp + f.code->frame;
    const Result r = run(f, fp);
    top_ = saved;
    return r;
}

// ---- running ------------------------------------------------------------------------------------------

namespace {

template <class T> T get(uint64_t v) {
    T t;
    std::memcpy(&t, &v, sizeof t);
    return t;
}
template <class T> uint64_t put(T t) {
    uint64_t v = 0;
    std::memcpy(&v, &t, sizeof t);
    return v;
}
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);

template <class F> F fmin_(F a, F b) {
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<F>::quiet_NaN();
    if (a == b) return std::signbit(a) ? a : b;
    return a < b ? a : b;
}
template <class F> F fmax_(F a, F b) {
    if (std::isnan(a) || std::isnan(b)) return std::numeric_limits<F>::quiet_NaN();
    if (a == b) return std::signbit(a) ? b : a;
    return a > b ? a : b;
}
// 0: fits; 1: NaN; 2: overflow
template <class I, class F> int fits(F v) {
    if (std::isnan(v)) return 1;
    constexpr int bits = std::numeric_limits<I>::digits;
    const F top = std::ldexp(F{1}, bits), t = std::trunc(v);
    const F low = std::is_signed_v<I> ? -top : F{0};
    return t >= low && t < top ? 0 : 2;
}
template <class I, class F> I sat(F v) {
    switch (fits<I>(v)) {
        case 0: return static_cast<I>(v);
        case 1: return 0;
        default: return v < 0 ? std::numeric_limits<I>::min() : std::numeric_limits<I>::max();
    }
}

}  // namespace

Result Store::run(const Func &f, uint64_t *const fp) {
    Instance &inst = *f.instance;
    const Instr *const code = f.code->code.data();
    const Instr *i = code;
    Memory *const mem = inst.memories.empty() ? nullptr : memories[inst.memories[0]].get();
    uint8_t *base = nullptr;
    uint64_t size = 0;
    const auto reload = [&] {
        if (mem != nullptr) {
            base = mem->block->data;
            size = mem->block->size;
        }
    };
    reload();

#define A fp[i->a]
#define B fp[i->b]
#define C fp[i->c]
#define NEXT { ++i; continue; }
#define OOB return fail("out of bounds memory access")
#define LOAD(T, R) { const uint64_t ea = static_cast<uint32_t>(B) + i->imm; if (ea + sizeof(T) > size) OOB; T t; std::memcpy(&t, base + ea, sizeof t); A = put<R>(static_cast<R>(t)); NEXT }
#define STORE(T) { const uint64_t ea = static_cast<uint32_t>(B) + i->imm; if (ea + sizeof(T) > size) OOB; const T t = static_cast<T>(C); std::memcpy(base + ea, &t, sizeof t); NEXT }
#define BIN(T, R, E) { const T x = get<T>(B), y = get<T>(C); A = put<R>(static_cast<R>(E)); NEXT }
#define UN(T, R, E) { const T x = get<T>(B); A = put<R>(static_cast<R>(E)); NEXT }
#define TRUNC(I, F, R) { const F x = get<F>(B); const int bad_ = fits<I>(x); if (bad_) return fail(bad_ == 1 ? "invalid conversion to integer" : "integer overflow"); A = put<R>(static_cast<R>(static_cast<I>(x))); NEXT }
    for (;;) {
        switch (i->op) {
            case OP_MOV: A = B; NEXT
            case OP_CONST: A = i->imm; NEXT
            case OP_JMP: i = code + i->imm; continue;
            case OP_BR_IF: i = static_cast<uint32_t>(B) ? code + i->imm : i + 1; continue;
            case OP_BR_UNLESS: i = static_cast<uint32_t>(B) ? i + 1 : code + i->imm; continue;
            case OP_BR_TABLE: {
                const uint32_t x = static_cast<uint32_t>(B);
                i = code + f.code->br_tables[i->imm + (x < i->a ? x : i->a)];
                continue;
            }
            case OP_RETURN: return Result::OK;
            case OP_RETURN1: fp[0] = B; return Result::OK;
            case OP_RETURNN:
                for (uint32_t k = 0; k < i->c; ++k) fp[k] = fp[i->b + k];
                return Result::OK;
            case OP_LOOP:
                if (--ticks_ < 0) {
                    ticks_ = kTicks;
                    if (keep_running && !keep_running()) return fail("the script was stopped");
                }
                NEXT
            case OP_CALL:
            case OP_CALL_INDIRECT: {
                const Func *to;
                if (i->op == OP_CALL) {
                    to = funcs[inst.funcs[i->b]].get();
                } else {
                    const auto &refs = tables[inst.tables[i->imm >> 32]]->refs;
                    const uint32_t x = static_cast<uint32_t>(B);
                    if (x >= refs.size()) return fail("undefined element");
                    const uint64_t ref = refs[x];
                    if (ref == 0) return fail("uninitialized element");
                    to = funcs[static_cast<size_t>(ref - 1)].get();
                    if (!(to->type == inst.module->types[static_cast<uint32_t>(i->imm)])) return fail("indirect call type mismatch");
                }
                if (--ticks_ < 0) {
                    ticks_ = kTicks;
                    if (keep_running && !keep_running()) return fail("the script was stopped");
                }
                const Result r = call_at(*to, fp + i->a);
                if (r != Result::OK) return r;
                reload();
                NEXT
            }
            case OP_SELECT: A = static_cast<uint32_t>(fp[i->imm]) ? B : C; NEXT
            case OP_GLOBAL_GET: A = globals[inst.globals[i->b]]->value; NEXT
            case OP_GLOBAL_SET: globals[inst.globals[i->a]]->value = B; NEXT
            case OP_TRAP: return fail("unreachable");
            case OP_TABLE_GET: {
                const auto &refs = tables[inst.tables[i->c]]->refs;
                const uint32_t x = static_cast<uint32_t>(B);
                if (x >= refs.size()) return fail("out of bounds table access");
                A = refs[x];
                NEXT
            }
            case OP_TABLE_SET: {
                auto &refs = tables[inst.tables[i->a]]->refs;
                const uint32_t x = static_cast<uint32_t>(B);
                if (x >= refs.size()) return fail("out of bounds table access");
                refs[x] = C;
                NEXT
            }
            case OP_MEMORY_SIZE: A = size / kPage; NEXT
            case OP_MEMORY_GROW: {
                A = static_cast<uint32_t>(grow_memory(*mem, static_cast<uint32_t>(B)));
                reload();
                NEXT
            }
            case OP_REF_IS_NULL: A = B == 0; NEXT
            case OP_REF_FUNC: A = uint64_t{inst.funcs[i->b]} + 1; NEXT
            case OP_ADDI: A = static_cast<uint32_t>(B) + static_cast<uint32_t>(i->imm); NEXT

            case 0x28: LOAD(uint32_t, uint32_t)
            case 0x29: LOAD(uint64_t, uint64_t)
            case 0x2a: LOAD(uint32_t, uint32_t)
            case 0x2b: LOAD(uint64_t, uint64_t)
            case 0x2c: LOAD(int8_t, int32_t)
            case 0x2d: LOAD(uint8_t, uint32_t)
            case 0x2e: LOAD(int16_t, int32_t)
            case 0x2f: LOAD(uint16_t, uint32_t)
            case 0x30: LOAD(int8_t, int64_t)
            case 0x31: LOAD(uint8_t, uint64_t)
            case 0x32: LOAD(int16_t, int64_t)
            case 0x33: LOAD(uint16_t, uint64_t)
            case 0x34: LOAD(int32_t, int64_t)
            case 0x35: LOAD(uint32_t, uint64_t)
            case 0x36: case 0x38: case 0x3e: STORE(uint32_t)
            case 0x37: case 0x39: STORE(uint64_t)
            case 0x3a: case 0x3c: STORE(uint8_t)
            case 0x3b: case 0x3d: STORE(uint16_t)

            case 0x45: UN(uint32_t, uint32_t, x == 0)
            case 0x46: BIN(uint32_t, uint32_t, x == y)
            case 0x47: BIN(uint32_t, uint32_t, x != y)
            case 0x48: BIN(int32_t, uint32_t, x < y)
            case 0x49: BIN(uint32_t, uint32_t, x < y)
            case 0x4a: BIN(int32_t, uint32_t, x > y)
            case 0x4b: BIN(uint32_t, uint32_t, x > y)
            case 0x4c: BIN(int32_t, uint32_t, x <= y)
            case 0x4d: BIN(uint32_t, uint32_t, x <= y)
            case 0x4e: BIN(int32_t, uint32_t, x >= y)
            case 0x4f: BIN(uint32_t, uint32_t, x >= y)
            case 0x50: UN(uint64_t, uint32_t, x == 0)
            case 0x51: BIN(uint64_t, uint32_t, x == y)
            case 0x52: BIN(uint64_t, uint32_t, x != y)
            case 0x53: BIN(int64_t, uint32_t, x < y)
            case 0x54: BIN(uint64_t, uint32_t, x < y)
            case 0x55: BIN(int64_t, uint32_t, x > y)
            case 0x56: BIN(uint64_t, uint32_t, x > y)
            case 0x57: BIN(int64_t, uint32_t, x <= y)
            case 0x58: BIN(uint64_t, uint32_t, x <= y)
            case 0x59: BIN(int64_t, uint32_t, x >= y)
            case 0x5a: BIN(uint64_t, uint32_t, x >= y)
            case 0x5b: BIN(float, uint32_t, x == y)
            case 0x5c: BIN(float, uint32_t, x != y)
            case 0x5d: BIN(float, uint32_t, x < y)
            case 0x5e: BIN(float, uint32_t, x > y)
            case 0x5f: BIN(float, uint32_t, x <= y)
            case 0x60: BIN(float, uint32_t, x >= y)
            case 0x61: BIN(double, uint32_t, x == y)
            case 0x62: BIN(double, uint32_t, x != y)
            case 0x63: BIN(double, uint32_t, x < y)
            case 0x64: BIN(double, uint32_t, x > y)
            case 0x65: BIN(double, uint32_t, x <= y)
            case 0x66: BIN(double, uint32_t, x >= y)

            case 0x67: UN(uint32_t, uint32_t, x ? __builtin_clz(x) : 32)
            case 0x68: UN(uint32_t, uint32_t, x ? __builtin_ctz(x) : 32)
            case 0x69: UN(uint32_t, uint32_t, __builtin_popcount(x))
            case 0x6a: BIN(uint32_t, uint32_t, x + y)
            case 0x6b: BIN(uint32_t, uint32_t, x - y)
            case 0x6c: BIN(uint32_t, uint32_t, x * y)
            case 0x6d: {
                const int32_t x = get<int32_t>(B), y = get<int32_t>(C);
                if (y == 0) return fail("integer divide by zero");
                if (x == INT32_MIN && y == -1) return fail("integer overflow");
                A = put(x / y);
                NEXT
            }
            case 0x6e: {
                const uint32_t x = get<uint32_t>(B), y = get<uint32_t>(C);
                if (y == 0) return fail("integer divide by zero");
                A = x / y;
                NEXT
            }
            case 0x6f: {
                const int32_t x = get<int32_t>(B), y = get<int32_t>(C);
                if (y == 0) return fail("integer divide by zero");
                A = put(y == -1 ? 0 : x % y);
                NEXT
            }
            case 0x70: {
                const uint32_t x = get<uint32_t>(B), y = get<uint32_t>(C);
                if (y == 0) return fail("integer divide by zero");
                A = x % y;
                NEXT
            }
            case 0x71: BIN(uint32_t, uint32_t, x & y)
            case 0x72: BIN(uint32_t, uint32_t, x | y)
            case 0x73: BIN(uint32_t, uint32_t, x ^ y)
            case 0x74: BIN(uint32_t, uint32_t, x << (y & 31))
            case 0x75: BIN(int32_t, int32_t, x >> (y & 31))
            case 0x76: BIN(uint32_t, uint32_t, x >> (y & 31))
            case 0x77: BIN(uint32_t, uint32_t, rotl32(x, y))
            case 0x78: BIN(uint32_t, uint32_t, rotl32(x, 32 - (y & 31)))
            case 0x79: UN(uint64_t, uint64_t, x ? __builtin_clzll(x) : 64)
            case 0x7a: UN(uint64_t, uint64_t, x ? __builtin_ctzll(x) : 64)
            case 0x7b: UN(uint64_t, uint64_t, __builtin_popcountll(x))
            case 0x7c: BIN(uint64_t, uint64_t, x + y)
            case 0x7d: BIN(uint64_t, uint64_t, x - y)
            case 0x7e: BIN(uint64_t, uint64_t, x * y)
            case 0x7f: {
                const int64_t x = get<int64_t>(B), y = get<int64_t>(C);
                if (y == 0) return fail("integer divide by zero");
                if (x == INT64_MIN && y == -1) return fail("integer overflow");
                A = put(x / y);
                NEXT
            }
            case 0x80: {
                const uint64_t x = B, y = C;
                if (y == 0) return fail("integer divide by zero");
                A = x / y;
                NEXT
            }
            case 0x81: {
                const int64_t x = get<int64_t>(B), y = get<int64_t>(C);
                if (y == 0) return fail("integer divide by zero");
                A = put(y == -1 ? int64_t{0} : x % y);
                NEXT
            }
            case 0x82: {
                const uint64_t x = B, y = C;
                if (y == 0) return fail("integer divide by zero");
                A = x % y;
                NEXT
            }
            case 0x83: BIN(uint64_t, uint64_t, x & y)
            case 0x84: BIN(uint64_t, uint64_t, x | y)
            case 0x85: BIN(uint64_t, uint64_t, x ^ y)
            case 0x86: BIN(uint64_t, uint64_t, x << (y & 63))
            case 0x87: BIN(int64_t, int64_t, x >> (y & 63))
            case 0x88: BIN(uint64_t, uint64_t, x >> (y & 63))
            case 0x89: BIN(uint64_t, uint64_t, rotl64(x, y))
            case 0x8a: BIN(uint64_t, uint64_t, rotl64(x, 64 - (y & 63)))

            case 0x8b: UN(uint32_t, uint32_t, x & 0x7fffffffu)
            case 0x8c: UN(uint32_t, uint32_t, x ^ 0x80000000u)
            case 0x8d: UN(float, float, std::ceil(x))
            case 0x8e: UN(float, float, std::floor(x))
            case 0x8f: UN(float, float, std::trunc(x))
            case 0x90: UN(float, float, std::nearbyint(x))
            case 0x91: UN(float, float, std::sqrt(x))
            case 0x92: BIN(float, float, x + y)
            case 0x93: BIN(float, float, x - y)
            case 0x94: BIN(float, float, x * y)
            case 0x95: BIN(float, float, x / y)
            case 0x96: BIN(float, float, fmin_(x, y))
            case 0x97: BIN(float, float, fmax_(x, y))
            case 0x98: BIN(uint32_t, uint32_t, (x & 0x7fffffffu) | (y & 0x80000000u))
            case 0x99: UN(uint64_t, uint64_t, x & ~(uint64_t{1} << 63))
            case 0x9a: UN(uint64_t, uint64_t, x ^ (uint64_t{1} << 63))
            case 0x9b: UN(double, double, std::ceil(x))
            case 0x9c: UN(double, double, std::floor(x))
            case 0x9d: UN(double, double, std::trunc(x))
            case 0x9e: UN(double, double, std::nearbyint(x))
            case 0x9f: UN(double, double, std::sqrt(x))
            case 0xa0: BIN(double, double, x + y)
            case 0xa1: BIN(double, double, x - y)
            case 0xa2: BIN(double, double, x * y)
            case 0xa3: BIN(double, double, x / y)
            case 0xa4: BIN(double, double, fmin_(x, y))
            case 0xa5: BIN(double, double, fmax_(x, y))
            case 0xa6: BIN(uint64_t, uint64_t, (x & ~(uint64_t{1} << 63)) | (y & (uint64_t{1} << 63)))

            case 0xa7: UN(uint64_t, uint32_t, x)
            case 0xa8: TRUNC(int32_t, float, int32_t)
            case 0xa9: TRUNC(uint32_t, float, uint32_t)
            case 0xaa: TRUNC(int32_t, double, int32_t)
            case 0xab: TRUNC(uint32_t, double, uint32_t)
            case 0xac: UN(int32_t, int64_t, x)
            case 0xad: UN(uint32_t, uint64_t, x)
            case 0xae: TRUNC(int64_t, float, int64_t)
            case 0xaf: TRUNC(uint64_t, float, uint64_t)
            case 0xb0: TRUNC(int64_t, double, int64_t)
            case 0xb1: TRUNC(uint64_t, double, uint64_t)
            case 0xb2: UN(int32_t, float, x)
            case 0xb3: UN(uint32_t, float, x)
            case 0xb4: UN(int64_t, float, x)
            case 0xb5: UN(uint64_t, float, x)
            case 0xb6: UN(double, float, x)
            case 0xb7: UN(int32_t, double, x)
            case 0xb8: UN(uint32_t, double, x)
            case 0xb9: UN(int64_t, double, x)
            case 0xba: UN(uint64_t, double, x)
            case 0xbb: UN(float, double, x)
            case 0xbc: case 0xbd: case 0xbe: case 0xbf: A = B; NEXT
            case 0xc0: UN(int8_t, int32_t, x)
            case 0xc1: UN(int16_t, int32_t, x)
            case 0xc2: UN(int8_t, int64_t, x)
            case 0xc3: UN(int16_t, int64_t, x)
            case 0xc4: UN(int32_t, int64_t, x)

            case 0x100: UN(float, int32_t, (sat<int32_t>(x)))
            case 0x101: UN(float, uint32_t, (sat<uint32_t>(x)))
            case 0x102: UN(double, int32_t, (sat<int32_t>(x)))
            case 0x103: UN(double, uint32_t, (sat<uint32_t>(x)))
            case 0x104: UN(float, int64_t, (sat<int64_t>(x)))
            case 0x105: UN(float, uint64_t, (sat<uint64_t>(x)))
            case 0x106: UN(double, int64_t, (sat<int64_t>(x)))
            case 0x107: UN(double, uint64_t, (sat<uint64_t>(x)))
            case 0x108:
                if (!memory_init(inst, static_cast<uint32_t>(i->imm), static_cast<uint32_t>(A), static_cast<uint32_t>(B), static_cast<uint32_t>(C))) OOB;
                NEXT
            case 0x109: inst.dropped_data[i->a] = true; NEXT
            case 0x10a: {
                const uint64_t d = static_cast<uint32_t>(A), s = static_cast<uint32_t>(B), n = static_cast<uint32_t>(C);
                if (d + n > size || s + n > size) OOB;
                if (n > 0) std::memmove(base + d, base + s, static_cast<size_t>(n));
                NEXT
            }
            case 0x10b: {
                const uint64_t d = static_cast<uint32_t>(A), n = static_cast<uint32_t>(C);
                if (d + n > size) OOB;
                if (n > 0) std::memset(base + d, static_cast<uint8_t>(B), static_cast<size_t>(n));
                NEXT
            }
            case 0x10c:
                if (!table_init(inst, static_cast<uint32_t>(i->imm), static_cast<uint32_t>(i->imm >> 32), static_cast<uint32_t>(A), static_cast<uint32_t>(B),
                                static_cast<uint32_t>(C)))
                    return fail("out of bounds table access");
                NEXT
            case 0x10d: inst.dropped_elements[i->a] = true; NEXT
            case 0x10e: {
                auto &to = tables[inst.tables[i->imm >> 32]]->refs;
                const auto &from = tables[inst.tables[static_cast<uint32_t>(i->imm)]]->refs;
                const uint64_t d = static_cast<uint32_t>(A), s = static_cast<uint32_t>(B), n = static_cast<uint32_t>(C);
                if (d + n > to.size() || s + n > from.size()) return fail("out of bounds table access");
                if (n > 0) std::memmove(to.data() + d, from.data() + s, static_cast<size_t>(n) * sizeof(uint64_t));
                NEXT
            }
            case 0x10f: A = static_cast<uint32_t>(grow_table(*tables[inst.tables[i->imm]], static_cast<uint32_t>(C), B)); NEXT
            case 0x110: A = tables[inst.tables[i->b]]->refs.size(); NEXT
            case 0x111: {
                auto &refs = tables[inst.tables[i->imm]]->refs;
                const uint64_t d = static_cast<uint32_t>(A), n = static_cast<uint32_t>(C);
                if (d + n > refs.size()) return fail("out of bounds table access");
                std::fill_n(refs.begin() + static_cast<std::ptrdiff_t>(d), n, B);
                NEXT
            }
            default: return fail("unknown instruction");
        }
    }
#undef A
#undef B
#undef C
#undef NEXT
#undef OOB
#undef LOAD
#undef STORE
#undef BIN
#undef UN
#undef TRUNC
}

}  // namespace lwv::wasm
