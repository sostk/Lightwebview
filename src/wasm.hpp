// SPDX-License-Identifier: MIT
// A WebAssembly interpreter: the 2.0 core specification without vector instructions (one memory). Knows
// nothing of JavaScript: host functions and external references are the embedder's (wasm_js.cpp).
//
// A module is decoded and validated whole, and each function translated to three-address code over the
// slots of its frame (locals first, then the operand stack), so local.get costs nothing and branch targets
// and stack heights need no work at run time. Values are 64-bit slots. References are numbers: 0 is null, a
// funcref is an index into Store::funcs plus one, an externref whatever number the embedder gives; a
// wrong one can name the wrong object, never memory.
#pragma once

#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace lwv::wasm {

enum Type : uint8_t { I32 = 0x7f, I64 = 0x7e, F32 = 0x7d, F64 = 0x7c, FUNCREF = 0x70, EXTERNREF = 0x6f, ANY = 0 };
inline bool is_ref(Type t) { return t == FUNCREF || t == EXTERNREF; }
const char *type_name(Type t);

enum Kind : uint8_t { FUNC = 0, TABLE = 1, MEMORY = 2, GLOBAL = 3 };

struct FuncType {
    std::vector<Type> params, results;
    bool operator==(const FuncType &o) const { return params == o.params && results == o.results; }
};
struct Limits {
    uint32_t min = 0, max = 0;
    bool has_max = false;
};
struct TableType {
    Type type = FUNCREF;
    Limits limits;
};
struct GlobalType {
    Type type = I32;
    bool mut = false;
};

struct Import {
    std::string module, name;
    Kind kind = FUNC;
    uint32_t type = 0;  // FUNC: index into types
    TableType table;
    Limits memory;
    GlobalType global;
};
struct Export {
    std::string name;
    Kind kind = FUNC;
    uint32_t index = 0;
};

struct Instr {
    uint32_t op = 0, a = 0, b = 0, c = 0;
    uint64_t imm = 0;
};
struct Code {
    std::vector<Instr> code;
    std::vector<uint32_t> br_tables;  // targets (pc), addressed by a BR_TABLE's imm
    uint32_t frame = 0;               // slots used, operands included
    uint32_t locals = 0;              // parameters included
};
// A constant expression: what an initialiser may compute.
struct ConstExpr {
    struct Op {
        uint8_t op = 0;
        uint64_t imm = 0;
    };
    std::vector<Op> ops;
};
struct Segment {
    enum Mode : uint8_t { ACTIVE, PASSIVE, DECLARED } mode = ACTIVE;
    uint32_t target = 0;  // table (elements)
    ConstExpr offset;
    Type type = FUNCREF;
    std::vector<ConstExpr> elems;
    std::string bytes;
};

struct CompileError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

struct Module {
    std::vector<FuncType> types;
    std::vector<Import> imports;
    std::vector<Export> exports;
    std::vector<uint32_t> func_types;  // imported ones first
    std::vector<TableType> tables;
    std::vector<Limits> memories;
    std::vector<GlobalType> globals;
    std::vector<ConstExpr> global_inits;  // of the module's own
    std::vector<Code> codes;              // of the module's own
    std::vector<Segment> elements, data;
    std::vector<std::pair<std::string, std::string>> customs;
    uint32_t imported_funcs = 0, imported_tables = 0, imported_memories = 0, imported_globals = 0;
    bool has_start = false;
    uint32_t start = 0;

    // Throws CompileError.
    static std::shared_ptr<const Module> compile(const uint8_t *data, size_t size);
};

constexpr uint32_t kPage = 65536;

// Memory is a block of its own for every size it had: the embedder may still hold an old one.
struct Block {
    uint8_t *data = nullptr;
    size_t size = 0;
    explicit Block(size_t n);  // zeroed; throws std::bad_alloc
    ~Block();
    Block(const Block &) = delete;
    Block &operator=(const Block &) = delete;
};

struct Memory {
    std::shared_ptr<Block> block;
    Limits limits;
    std::function<void()> grown;  // the embedder's view of the old block is void
};
struct Table {
    Type type = FUNCREF;
    Limits limits;
    std::vector<uint64_t> refs;
};
struct Global {
    GlobalType type;
    uint64_t value = 0;
};

struct Instance;
struct Func {
    FuncType type;
    Instance *instance = nullptr;  // null: a host function
    const Code *code = nullptr;
    uint32_t host = 0;  // the embedder's number
};

struct Instance {
    std::shared_ptr<const Module> module;
    std::vector<uint32_t> funcs, tables, memories, globals;  // indices into the Store
    std::vector<bool> dropped_elements, dropped_data;
};

enum class Result { OK, TRAP, HOST };  // HOST: a host function failed (the embedder knows why)

// Everything a page instantiates lives here until the page ends.
class Store {
 public:
    Store();
    ~Store();
    Store(const Store &) = delete;
    Store &operator=(const Store &) = delete;

    std::vector<std::unique_ptr<Func>> funcs;
    std::vector<std::unique_ptr<Memory>> memories;
    std::vector<std::unique_ptr<Table>> tables;
    std::vector<std::unique_ptr<Global>> globals;
    std::vector<std::unique_ptr<Instance>> instances;

    // Calls a host function: arguments in slots[0..], results to be left there; false: it failed.
    std::function<bool(const Func &, uint64_t *slots)> call_host;
    // Now and then while code runs; false ends it.
    std::function<bool()> keep_running;
    std::string trap;  // why the last TRAP happened
    bool closed = false;

    // Matches the imports (store indices, one per import) and allocates the rest; LinkError text in
    // error, nothing run yet. Then init() fills tables and memory and runs the start function.
    Instance *instantiate(std::shared_ptr<const Module> module, const std::vector<uint32_t> &imports, std::string &error);
    Result init(Instance *instance);

    // Arguments in slots(), results there afterwards.
    Result call(uint32_t func);
    uint64_t *slots() {
        if (stack_ == nullptr) make_stack();
        return top_;
    }
    size_t room() { return static_cast<size_t>(end_ - slots()); }
    // The slots in use, for an embedder that counts references to its objects.
    std::pair<const uint64_t *, const uint64_t *> used(size_t extra) const {
        if (stack_ == nullptr) return {nullptr, nullptr};
        return {stack_, std::min(top_ + extra, end_)};
    }

    uint32_t add_memory(const Limits &limits);  // throws std::bad_alloc
    uint32_t add_table(const TableType &type, uint64_t init);
    uint32_t add_global(const GlobalType &type, uint64_t value);
    uint32_t add_host_func(const FuncType &type, uint32_t host);
    int64_t grow_memory(Memory &m, uint32_t pages);  // the old size in pages, or -1
    static int64_t grow_table(Table &t, uint32_t by, uint64_t init);

 private:
    void make_stack();
    Result run(const Func &f, uint64_t *fp);
    Result call_at(const Func &f, uint64_t *fp);
    uint64_t eval(const ConstExpr &e, const Instance &i) const;
    Result fail(const char *why) {
        trap = why;
        return Result::TRAP;
    }
    bool table_init(Instance &i, uint32_t seg, uint32_t table, uint32_t d, uint32_t s, uint32_t n);
    bool memory_init(Instance &i, uint32_t seg, uint32_t d, uint32_t s, uint32_t n);

    uint64_t *stack_ = nullptr, *end_ = nullptr, *top_ = nullptr;
    const char *native_base_ = nullptr;  // the C++ stack where the outermost call began
    int ticks_ = 0;
    size_t memory_bytes_ = 0;
};

}  // namespace lwv::wasm
