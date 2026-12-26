#include "script/u32.hpp"

#if defined(WAG_HAVE_LUAJIT)

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

#include <algorithm>
#include <bit>
#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <new>
#include <string_view>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#if defined(WAG_U32_DYNASM)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define DASM_CHECKS
#define DASM_M_GROW(ctx, t, p, sz, need) do { if ((need) > (sz)) { \
    if (*(ctx)) (*(ctx))->status = DASM_S_NOMEM; \
    return; \
} } while (0)
#define DASM_M_FREE(ctx, p, sz) ((void)0)
#include <dasm_proto.h>
#include <dasm_x86.h>
#endif
#define WAG_U32_AVX2 1
#endif

namespace wag::script {
namespace {

constexpr char plan_type[] = "wag.u32.plan";
constexpr size_t alignment = 32;

struct Column {
    uint32_t* values;
    int count;
};

struct Storage {
    Column column;
    uint32_t* spare;
};

uint32_t* aligned_values(void* base) {
    const auto address = reinterpret_cast<uintptr_t>(base) + alignment - 1;
    return reinterpret_cast<uint32_t*>(address & ~(uintptr_t(alignment) - 1));
}

Column column(lua_State* L, int arg) {
    return *static_cast<Column*>(luaL_checkudata(L, arg, column_type));
}

uint32_t* operand(lua_State* L, int arg, int count) {
    Column c = column(L, arg);
    luaL_argcheck(L, c.count == count, arg, "column length mismatch");
    return c.values;
}

bool valid_number(lua_State* L, int arg) {
    if (lua_type(L, arg) != LUA_TNUMBER) return false;
    const double v = lua_tonumber(L, arg);
    return v >= 0 && v <= UINT32_MAX && static_cast<uint32_t>(v) == v;
}

uint32_t number(lua_State* L, int arg) {
    if (!valid_number(L, arg)) luaL_error(L, "expected an integer in [0, 4294967295]");
    return static_cast<uint32_t>(lua_tonumber(L, arg));
}

int position(lua_State* L, int count) {
    const auto i = number(L, 2);
    luaL_argcheck(L, i && i <= static_cast<uint32_t>(count), 2, "column index out of range");
    return static_cast<int>(i - 1);
}

int make_column(lua_State* L) {
    const uint32_t count = number(L, 1);
    constexpr size_t overhead = sizeof(Storage) + alignment - 1;
    const uint64_t bytes = uint64_t(count) * sizeof(uint32_t);
    luaL_argcheck(L, count <= INT_MAX && bytes <= SIZE_MAX - overhead, 1, "column too long");
    auto* storage = new (lua_newuserdata(L, overhead + bytes)) Storage{};
    auto* c = &storage->column;
    c->values = aligned_values(storage + 1);
    c->count = static_cast<int>(count);
    std::memset(c->values, 0, bytes);
    luaL_getmetatable(L, column_type);
    lua_setmetatable(L, -2);
    return 1;
}

int length(lua_State* L) {
    lua_pushinteger(L, column(L, 1).count);
    return 1;
}

int get(lua_State* L) {
    const auto c = column(L, 1);
    lua_pushnumber(L, c.values[position(L, c.count)]);
    return 1;
}

int set(lua_State* L) {
    const auto c = column(L, 1);
    const int i = position(L, c.count);
    c.values[i] = number(L, 3);
    return 0;
}

// Root the checked-out buffer on this call's stack. A reentrant finalizer
// gets a separate buffer until the caller returns this one to the upvalue.
constexpr int scratch_slot = lua_upvalueindex(1);

void* checkout(lua_State* L, size_t bytes) {
    lua_pushvalue(L, scratch_slot);
    lua_pushnil(L);
    lua_replace(L, scratch_slot);
    if (lua_objlen(L, -1) < bytes) {
        lua_pop(L, 1);
        return lua_newuserdata(L, bytes);
    }
    return lua_touserdata(L, -1);
}

// The unpublished bank belongs to the column and is allocated only on upload.
// No Lua calls occur between selecting the bank and publishing it.
void prepare_upload(lua_State* L, Storage& storage) {
    if (storage.spare) return;
    const size_t bytes = storage.column.count * sizeof(uint32_t);
    lua_createtable(L, 1, 0);
    auto* bank = lua_newuserdata(L, bytes + alignment - 1);
    lua_rawseti(L, -2, 1);
    // A finalizer may have completed an upload during allocation.
    if (storage.spare) {
        lua_pop(L, 1);
        return;
    }
    lua_setfenv(L, 1);
    storage.spare = aligned_values(bank);
}

#if defined(LUA_RAWU32)
int fast_upload(void* ptr, const void* table) {
    auto& s = *static_cast<Storage*>(ptr);
    if (!s.column.count) return 1;
    if (!s.spare || !lua_rawu32_upload(table, s.spare, s.column.count)) return 0;
    std::swap(s.column.values, s.spare);
    return 1;
}

int fast_download(void* ptr, const void* table) {
    const auto& c = static_cast<Storage*>(ptr)->column;
    return !c.count || lua_rawu32_download(nullptr, table, c.values, c.count);
}
#endif

int upload(lua_State* L) {
    auto& s = *static_cast<Storage*>(luaL_checkudata(L, 1, column_type));
    luaL_checktype(L, 2, LUA_TTABLE);
    if (!s.column.count) return 0;
    prepare_upload(L, s);
#if defined(LUA_RAWU32)
    if (fast_upload(&s, lua_topointer(L, 2))) return 0;
#endif
    for (int i = 0; i < s.column.count; ++i) {
        lua_rawgeti(L, 2, i + 1);
        if (!valid_number(L, -1))
            return luaL_error(L, "column.upload: expected uint32 at table index %d", i + 1);
        s.spare[i] = static_cast<uint32_t>(lua_tonumber(L, -1));
        lua_pop(L, 1);
    }
    std::swap(s.column.values, s.spare);
    return 0;
}

int download(lua_State* L) {
    const auto c = column(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    if (!c.count) return 0;
#if defined(LUA_RAWU32)
    if (lua_rawu32_download(L, lua_topointer(L, 2), c.values, c.count)) return 0;
#endif
    for (int i = 0; i < c.count; ++i) {
        lua_pushnumber(L, c.values[i]);
        lua_rawseti(L, 2, i + 1);
    }
    return 0;
}

int iota(lua_State* L) {
    const auto c = column(L, 1);
    for (int i = 0; i < c.count; ++i) c.values[i] = static_cast<uint32_t>(i);
    return 0;
}

int add(lua_State* L) {
    const auto out = column(L, 1);
    const auto* a = operand(L, 2, out.count);
    if (lua_type(L, 3) == LUA_TUSERDATA) {
        const auto* b = operand(L, 3, out.count);
        for (int i = 0; i < out.count; ++i) out.values[i] = a[i] + b[i];
    } else {
        const auto b = number(L, 3);
        for (int i = 0; i < out.count; ++i) out.values[i] = a[i] + b;
    }
    return 0;
}

struct Divisor {
    uint32_t value;
    uint32_t reciprocal;
};

Divisor divisor(lua_State* L, uint32_t d) {
    if (!d) luaL_error(L, "divisor must be positive");
    return {d, std::has_single_bit(d) ? 0u : uint32_t((uint64_t{1} << 32) / d)};
}

uint32_t remainder(uint32_t x, Divisor d) {
    // Floor reciprocal underestimates the quotient by at most one.
    const uint32_t q = uint32_t((uint64_t(x) * d.reciprocal) >> 32);
    const uint32_t r = x - q * d.value;
    return r >= d.value ? r - d.value : r;
}

int rem(lua_State* L) {
    const auto out = column(L, 1);
    const auto* a = operand(L, 2, out.count);
    const auto d = divisor(L, number(L, 3));
    if (d.reciprocal) {
        for (int i = 0; i < out.count; ++i) out.values[i] = remainder(a[i], d);
    } else {
        for (int i = 0; i < out.count; ++i) out.values[i] = a[i] & (d.value - 1);
    }
    return 0;
}

int add_if(lua_State* L) {
    const auto out = column(L, 1);
    const auto* base = operand(L, 2, out.count);
    const auto* selector = operand(L, 3, out.count);
    const auto match = number(L, 4);
    const auto delta = number(L, 5);
    for (int i = 0; i < out.count; ++i)
        out.values[i] = base[i] + (selector[i] == match ? delta : 0u);
    return 0;
}

int sub_from(lua_State* L) {
    const auto out = column(L, 1);
    const auto scalar = number(L, 2);
    const auto* a = operand(L, 3, out.count);
    for (int i = 0; i < out.count; ++i) out.values[i] = scalar - a[i];
    return 0;
}

int match_indices(lua_State* L) {
    const auto c = column(L, 1);
    const auto match = number(L, 2);
    luaL_checktype(L, 3, LUA_TTABLE);
    int found = 0;
    for (int i = 0; i < c.count; ++i) {
        if (c.values[i] == match) {
            lua_pushinteger(L, i + 1);
            lua_rawseti(L, 3, ++found);
        }
    }
    lua_pushinteger(L, found);
    return 1;
}

void pack_float(unsigned char* dst, uint32_t value) {
    static_assert(std::numeric_limits<float>::is_iec559 && sizeof(float) == sizeof(uint32_t));
    uint32_t bits = std::bit_cast<uint32_t>(static_cast<float>(value));
    for (size_t i = 0; i < sizeof(bits); ++i) {
        dst[i] = static_cast<unsigned char>(bits);
        bits >>= CHAR_BIT;
    }
}

int pack_xy(lua_State* L) {
    const auto x = column(L, 1);
    const auto y = column(L, 2);
    uint32_t count = x.count;
    if (lua_isnoneornil(L, 3)) {
        luaL_argcheck(L, x.count == y.count, 2, "column length mismatch");
    } else {
        count = number(L, 3);
        luaL_argcheck(L, count <= uint32_t(std::min(x.count, y.count)), 3,
                      "packed prefix exceeds a column");
    }
    if (!count) {
        lua_pushliteral(L, "");
        return 1;
    }
    const auto bytes = uint64_t(count) * 2 * sizeof(float);
    luaL_argcheck(L, bytes <= INT_MAX, 3, "packed string too large");
    auto* scratch = static_cast<unsigned char*>(checkout(L, bytes));
    for (uint32_t i = 0; i < count; ++i) {
        pack_float(scratch + (2 * i) * sizeof(float), x.values[i]);
        pack_float(scratch + (2 * i + 1) * sizeof(float), y.values[i]);
    }
    lua_pushlstring(L, reinterpret_cast<const char*>(scratch), bytes);
    lua_insert(L, -2);
    lua_replace(L, scratch_slot);
    return 1;
}

// Registers and argument slots are one-based in Lua. A numeric source names
// a register, {imm=...} names a literal, {scalar=...} a run-time argument.
constexpr int max_regs = 16;
constexpr int max_args = 16;
constexpr int max_ops = 512;
constexpr int max_literals = 64;
constexpr int first_literal = max_regs + max_args;
constexpr int slots = first_literal + max_literals;

enum class Code : uint8_t {
    load, store, constant, scalar, mov, index, add, sub, mul, rem,
    bit_and, bit_or, bit_xor, shl, shr, add_if_eq, select_eq, loop
};

struct Op {
    Code code;
    uint8_t dst, a, b, c, d;
    Divisor div;
};

constexpr int first_uniform = max_regs + 2 * max_args;
constexpr int uniform_limit = first_uniform + max_literals + 2 * max_ops;

struct Step {
    Code code;
    bool offset;
    uint16_t dst, src[5], mask, test;
};

struct Plan {
    int steps, width, end;
    uint32_t period;
    bool packed;
    uint32_t values[uniform_limit];
    Step code[max_ops];
#if defined(WAG_U32_DYNASM)
    using Kernel = int (*)(uint32_t* const*, const __m256i*, int);
    Kernel kernel;
#endif
    int columns, scalars, size, literals;
    uint32_t constants[max_literals];
    Op ops[max_ops];
};

uint32_t field(lua_State* L, int table, const char* name, bool optional = false) {
    lua_getfield(L, table, name);
    const auto v = optional && lua_isnil(L, -1) ? 0u : number(L, -1);
    lua_pop(L, 1);
    return v;
}

uint32_t item(lua_State* L, int pos) {
    lua_rawgeti(L, -1, pos);
    const auto v = number(L, -1);
    lua_pop(L, 1);
    return v;
}

uint8_t slot(lua_State* L, uint32_t index, int limit, const char* kind) {
    if (!index || index > uint32_t(limit)) luaL_error(L, "invalid %s slot", kind);
    return static_cast<uint8_t>(index - 1);
}

Code opcode(lua_State* L) {
    static constexpr std::string_view names[] = {
        "load", "store", "const", "scalar", "mov", "index", "add", "sub", "mul", "rem",
        "bit_and", "bit_or", "bit_xor", "shl", "shr", "add_if_eq", "select_eq", "repeat"
    };
    lua_rawgeti(L, -1, 1);
    luaL_checktype(L, -1, LUA_TSTRING);
    const std::string_view name(lua_tostring(L, -1), lua_objlen(L, -1));
    const auto it = std::find(std::begin(names), std::end(names), name);
    if (it == std::end(names)) luaL_error(L, "unknown u32 operation: %s", name.data());
    lua_pop(L, 1);
    return static_cast<Code>(it - names);
}

struct Compiler {
    lua_State* L;
    Plan& plan;
    uint32_t defined = 0;

    uint8_t literal(uint32_t value) {
        for (int i = 0; i < plan.literals; ++i)
            if (plan.constants[i] == value) return first_literal + i;
        if (plan.literals == max_literals) luaL_error(L, "too many plan literals");
        plan.constants[plan.literals] = value;
        return first_literal + plan.literals++;
    }

    uint8_t scalar(uint32_t index) const {
        return max_regs + slot(L, index, plan.scalars, "scalar");
    }

    uint8_t source(int pos) {
        lua_rawgeti(L, -1, pos);
        uint8_t src;
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "imm");
            const bool immediate = !lua_isnil(L, -1);
            lua_pop(L, 1);
            src = immediate ? literal(field(L, -1, "imm")) : scalar(field(L, -1, "scalar"));
        } else {
            src = slot(L, number(L, -1), max_regs, "register");
            if (!(defined & (1u << src))) luaL_error(L, "read of uninitialized register");
        }
        lua_pop(L, 1);
        return src;
    }

    void emit(Op op) {
        if (plan.size == max_ops) luaL_error(L, "expanded plan too long");
        plan.ops[plan.size++] = op;
        if (op.code != Code::store) defined |= 1u << op.dst;
    }

    void repeat() {
        const auto count = field(L, -1, "count");
        if (!count || count > max_ops) luaL_error(L, "invalid repeat count");
        lua_getfield(L, -1, "step_reg");
        const bool stepping = !lua_isnil(L, -1);
        const auto reg = stepping ? slot(L, number(L, -1), max_regs, "step") : 0;
        lua_pop(L, 1);
        lua_getfield(L, -1, "body");
        const int start = plan.size;
        if (stepping) {
            Op step{};
            step.code = Code::mov;
            step.dst = reg;
            step.a = literal(1);
            emit(step);
        }
        block(true);
        lua_pop(L, 1);
        const int end = plan.size;
        for (uint32_t k = 2; k <= count; ++k) {
            for (int i = start; i < end; ++i) {
                Op op = plan.ops[i];
                if (stepping && i == start) op.a = literal(k);
                emit(op);
            }
        }
    }

    void instruction(bool nested) {
        Op op{};
        op.code = opcode(L);
        if (op.code == Code::loop) {
            if (nested) luaL_error(L, "nested repeat is unsupported");
            repeat();
            return;
        }
        if (op.code == Code::store) {
            op.dst = slot(L, item(L, 2), plan.columns, "column");
            op.a = source(3);
            emit(op);
            return;
        }
        op.dst = slot(L, item(L, 2), max_regs, "register");
        switch (op.code) {
        case Code::load: op.a = slot(L, item(L, 3), plan.columns, "column"); break;
        case Code::index: break;
        case Code::constant: op.a = literal(item(L, 3)); break;
        case Code::scalar: op.a = scalar(item(L, 3)); break;
        case Code::mov: op.a = source(3); break;
        case Code::rem:
            op.a = source(3);
            lua_rawgeti(L, -1, 4);
            if (lua_istable(L, -1))
                op.b = scalar(field(L, -1, "scalar"));
            else
                op.div = divisor(L, number(L, -1));
            lua_pop(L, 1);
            break;
        default:
            op.a = source(3);
            op.b = source(4);
            if (op.code == Code::add_if_eq || op.code == Code::select_eq) {
                op.c = source(5);
                op.d = source(6);
            }
            break;
        }
        emit(op);
    }

    void block(bool nested) {
        luaL_checktype(L, -1, LUA_TTABLE);
        const auto size = lua_objlen(L, -1);
        if (!size || size > max_ops) luaL_error(L, "invalid plan length");
        for (size_t i = 1; i <= size; ++i) {
            lua_rawgeti(L, -1, static_cast<int>(i));
            luaL_checktype(L, -1, LUA_TTABLE);
            instruction(nested);
            lua_pop(L, 1);
        }
    }
};

// Expanded instructions name registers. During optimization each write
// gets a distinct value ID, so a later reuse of a register cannot capture it.
struct Definition {
    Code code;
    int dst, input[5], uses, leader, reg;
    uint32_t mask = UINT32_MAX, test = UINT32_MAX;
    int arity;
};

int arity(Code code) {
    switch (code) {
    case Code::load: case Code::index: return 0;
    case Code::mov: case Code::store: return 1;
    case Code::add_if_eq: case Code::select_eq: return 4;
    default: return 2;
    }
}

int uniform(Plan& plan, uint32_t v) {
    for (int i = first_uniform; i < plan.end; ++i)
        if (plan.values[i] == v) return i;
    plan.values[plan.end] = v;
    return plan.end++;
}

uint32_t multiplier(uint32_t d) {
    // At d == 1 a quotient one below the exact value still needs only
    // the same single correction used for non-power-of-two divisors.
    return d == 1 ? UINT32_MAX : uint32_t((uint64_t{1} << 32) / d);
}

void optimize(Plan& plan, bool fuse = true) {
    Definition defs[max_ops]{};
    auto constant = [](int id) { return id >= first_uniform && id < uniform_limit; };
    int current[max_regs]{};
    plan.end = first_uniform;
    plan.steps = plan.width = 0;
    plan.period = 0;
    auto resolve = [&](int r) {
        if (r < max_regs) return current[r];
        if (r < first_literal) return r;
        return uniform(plan, plan.constants[r - first_literal]);
    };
    for (int pc = 0; pc < plan.size; ++pc) {
        const auto& op = plan.ops[pc];
        auto& d = defs[pc];
        d.leader = uniform_limit + pc;
        d.code = op.code;
        d.dst = op.dst;
        if (op.code == Code::constant || op.code == Code::scalar) d.code = Code::mov;
        d.arity = arity(d.code);
        const int src[] = {op.a, op.b, op.c, op.d};
        for (int k = 0; k < d.arity; ++k) d.input[k] = resolve(src[k]);
        if (d.code == Code::load) d.input[0] = op.a;
        if (d.code == Code::rem) {
            if (op.div.value && !op.div.reciprocal) {
                d.mask = op.div.value - 1;
                d.code = Code::mov;
                d.arity = 1;
            } else {
                if (op.div.value) {
                    d.input[1] = uniform(plan, op.div.value);
                    d.input[2] = uniform(plan, op.div.reciprocal);
                } else {
                    d.input[2] = op.b + max_args;
                }
                d.arity = 3;
            }
        }

        if (d.code == Code::bit_and) {
            if (constant(d.input[0])) std::swap(d.input[0], d.input[1]);
            if (constant(d.input[1])) {
                d.mask = plan.values[d.input[1]];
                d.code = Code::mov;
                d.arity = 1;
            }
        }
        if (d.code != Code::store)
            current[op.dst] = d.code == Code::mov && d.mask == UINT32_MAX ? d.input[0] : d.leader;
    }

    // Stores are roots, including stores to potentially aliased columns.
    for (int pc = plan.size - 1; pc >= 0; --pc) {
        auto& d = defs[pc];
        if (d.code != Code::store && !d.uses) continue;
        for (int k = 0; k < d.arity; ++k)
            if (d.input[k] >= uniform_limit) ++defs[d.input[k] - uniform_limit].uses;
    }
    for (int pc = 0; pc < plan.size; ++pc) {
        auto& d = defs[pc];
        if (!d.uses && d.code != Code::store) continue;
        for (int k = 0; k < d.arity; ++k) {
            auto& id = d.input[k];
            if (id >= uniform_limit) id = defs[id - uniform_limit].leader;
        }
        if (d.code == Code::mov && d.input[0] >= uniform_limit) {
            auto& p = defs[d.input[0] - uniform_limit];
            if (p.uses == 1) {
                p.mask &= d.mask;
                p.uses = d.uses;
                d.leader = p.leader;
                d.uses = 0;
            }
        }
        if (d.code == Code::rem && d.input[0] >= uniform_limit && constant(d.input[1])) {
            auto& p = defs[d.input[0] - uniform_limit];
            const auto period = plan.values[d.input[1]];
            if (p.code == Code::index && p.uses == 1 && p.mask == UINT32_MAX &&
                period - 1 <= UINT16_MAX / 2 && (!plan.period || plan.period == period)) {
                plan.period = period;
                d.code = Code::index;
                d.input[0] = 0;
                p.uses = 0;
            }
        }
        if (!fuse || (d.code != Code::add_if_eq && d.code != Code::select_eq)) continue;
        int& selector = d.input[d.code == Code::add_if_eq ? 1 : 0];
        if (selector < uniform_limit) continue;
        auto& p = defs[selector - uniform_limit];
        if (p.uses != 1 || (p.code != Code::add && p.code != Code::mov)) continue;
        selector = p.input[0];
        d.test = p.mask;
        if (p.code == Code::add) {
            auto& match = d.input[d.code == Code::add_if_eq ? 2 : 1];
            // Move a uniform add across a comparison modulo a power of two.
            if (constant(match) && constant(p.input[1]) && !(d.test & (d.test + 1)) &&
                !(plan.values[match] & ~d.test)) {
                match = uniform(plan, (plan.values[match] - plan.values[p.input[1]]) & d.test);
            } else {
                d.input[d.arity++] = p.input[1];
            }
        }
        p.uses = 0;
    }

    // Release last uses before allocating the result. All AVX2 instructions
    // read their inputs before committing the destination.
    unsigned live = 0;
    for (int pc = 0; pc < plan.size; ++pc) {
        auto& d = defs[pc];
        if (!d.uses && d.code != Code::store) continue;
        auto& step = plan.code[plan.steps++];
        step = {};
        step.code = d.code;
        step.dst = d.dst;
        step.src[0] = d.input[0];
        for (int k = 0; k < d.arity; ++k) {
            int id = d.input[k];
            if (id >= uniform_limit) {
                auto& producer = defs[id - uniform_limit];
                id = producer.reg;
                if (!--producer.uses) live &= ~(1u << id);
            }
            step.src[k] = id;
        }
        if (d.code != Code::store) {
            d.reg = std::countr_one(live);
            if (d.reg == max_regs) {
                // Delaying a selector may extend both input lifetimes.
                optimize(plan, false);
                return;
            }
            live |= 1u << d.reg;
            plan.width = std::max(plan.width, d.reg + 1);
            step.dst = d.reg;
        }
        if (d.mask != UINT32_MAX) step.mask = uniform(plan, d.mask);
        if (d.test != UINT32_MAX) step.test = uniform(plan, d.test);
        step.offset = d.arity == 5;
    }
}

// Propagate the highest observable bit backwards. Carry never goes from
// high bits to low bits. Remainders and right shifts require full inputs.
void trim_masks(Plan& plan) {
    uint32_t needed[max_regs]{};
    auto read = [&](int r, uint32_t bits) {
        if (r < max_regs) needed[r] |= bits;
    };
    for (int pc = plan.steps - 1; pc >= 0; --pc) {
        auto& op = plan.code[pc];
        const auto* s = op.src;
        if (op.code == Code::store) {
            read(s[0], UINT32_MAX);
            continue;
        }
        auto bits = needed[op.dst];
        needed[op.dst] = 0;
        if (op.mask) {
            const uint32_t mask = plan.values[op.mask];
            if (!(bits & ~mask)) op.mask = 0;
            bits &= mask;
        }
        const uint32_t low = bits ? UINT32_MAX >> std::countl_zero(bits) : 0;
        switch (op.code) {
        case Code::load: case Code::index: break;
        case Code::mov: read(s[0], bits); break;
        case Code::shr: case Code::rem:
            read(s[0], UINT32_MAX);
            read(s[1], UINT32_MAX);
            break;
        case Code::shl:
            read(s[0], low);
            read(s[1], 31);
            break;
        case Code::select_eq: case Code::add_if_eq: {
            const int add = op.code == Code::add_if_eq;
            uint32_t test = op.test ? plan.values[op.test] : UINT32_MAX;
            if (op.offset) {
                if (test) test = UINT32_MAX >> std::countl_zero(test);
                read(s[4], test);
            }
            read(s[add], test);
            read(s[add + 1], UINT32_MAX);
            read(s[add ? 0 : 2], low);
            read(s[3], low);
            break;
        }
        default:
            read(s[0], low);
            read(s[1], low);
            break;
        }
    }
}

#if defined(WAG_U32_DYNASM)
// In Z/(2^16), add/sub/mul and bitwise operations preserve the low
// half of every result. Only narrow when every observation is exact.
bool can_pack(const Plan& plan) {
    bool fits[max_regs]{};
    auto small = [&](int src) {
        if (src < max_regs) return fits[src];
        return src >= first_uniform && plan.values[src] <= UINT16_MAX;
    };
    for (int pc = 0; pc < plan.steps; ++pc) {
        const auto& op = plan.code[pc];
        const auto* s = op.src;
        if (op.code == Code::store) {
            if (!small(s[0])) return false;
            continue;
        }
        if (op.code == Code::shl || op.code == Code::shr || op.code == Code::rem)
            return false;
        if (op.code == Code::add_if_eq || op.code == Code::select_eq) {
            if (!op.test || !small(op.test) || !small(s[op.code == Code::add_if_eq ? 2 : 1]))
                return false;
        }
        fits[op.dst] = op.mask && small(op.mask);
    }
    return true;
}
#endif

#if defined(WAG_U32_AVX2)
constexpr int lanes = sizeof(__m256i) / sizeof(uint32_t);
#endif

#if defined(WAG_U32_DYNASM)
bool has_avx2();
#include "u32_avx2.hpp"
#endif

int make_plan(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    const auto columns = field(L, 1, "columns");
    const auto scalars = field(L, 1, "scalars", true);
    if (!columns || columns > max_args || scalars > max_args)
        return luaL_error(L, "invalid plan argument counts");
    auto* plan = new (lua_newuserdata(L, sizeof(Plan))) Plan{};
    plan->columns = static_cast<int>(columns);
    plan->scalars = static_cast<int>(scalars);
    lua_getfield(L, 1, "ops");
    Compiler{L, *plan}.block(false);
    optimize(*plan);
    trim_masks(*plan);
    lua_pop(L, 1);
    luaL_getmetatable(L, plan_type);
    lua_setmetatable(L, -2);
#if defined(WAG_U32_DYNASM)
    plan->packed = can_pack(*plan);
    compile_kernel(L, *plan);
#endif
    return 1;
}

struct Bindings {
    uint32_t* columns[max_args];
    uint32_t regs[slots];
    Divisor divisors[max_args];
};

Divisor bound_divisor(const Op& op, const Bindings& args) {
    return op.div.value ? op.div : args.divisors[op.b - max_regs];
}

void run_plan_scalar(const Plan& plan, Bindings& args, int begin, int count) {
    auto* r = args.regs;
    for (int i = begin; i < count; ++i) {
        for (int pc = 0; pc < plan.size; ++pc) {
            const auto& op = plan.ops[pc];
            auto& dst = r[op.dst];
            const uint32_t a = r[op.a], b = r[op.b];
            switch (op.code) {
            case Code::load: dst = args.columns[op.a][i]; break;
            case Code::store: args.columns[op.dst][i] = a; break;
            case Code::constant: case Code::scalar: case Code::mov: dst = a; break;
            case Code::index: dst = static_cast<uint32_t>(i); break;
            case Code::add: dst = a + b; break;
            case Code::sub: dst = a - b; break;
            case Code::mul: dst = a * b; break;
            case Code::rem: {
                const auto d = bound_divisor(op, args);
                dst = d.reciprocal ? remainder(a, d) : a & (d.value - 1);
                break;
            }
            case Code::bit_and: dst = a & b; break;
            case Code::bit_or: dst = a | b; break;
            case Code::bit_xor: dst = a ^ b; break;
            case Code::shl: dst = a << (b & 31); break;
            case Code::shr: dst = a >> (b & 31); break;
            case Code::add_if_eq: dst = a + (b == r[op.c] ? r[op.d] : 0u); break;
            case Code::select_eq: dst = a == b ? r[op.c] : r[op.d]; break;
            case Code::loop: break; // Expanded at compilation.
            }
        }
    }
}

#if defined(WAG_U32_AVX2)
__attribute__((target("avx2")))
__m256i vector_rem(__m256i x, __m256i m, __m256i d) {
    const auto even = _mm256_srli_epi64(_mm256_mul_epu32(x, m), 32);
    const auto odd = _mm256_mul_epu32(_mm256_srli_epi64(x, 32), m);
    const auto q = _mm256_blend_epi32(even, odd, 0xaa);
    const auto r = _mm256_sub_epi32(x, _mm256_mullo_epi32(q, d));
    const auto ge = _mm256_cmpeq_epi32(_mm256_max_epu32(r, d), r);
    return _mm256_sub_epi32(r, _mm256_and_si256(ge, d));
}

// Generic fallback for wider live sets and for the final full vector.
__attribute__((target("avx2")))
int run_plan_avx2(const Plan& plan, const Bindings& args, __m256i* r, int i, int count) {
    const auto mask = _mm256_set1_epi32(31);
    const auto offsets = _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7);
    for (; i <= count - lanes; i += lanes) {
        for (int pc = 0; pc < plan.steps; ++pc) {
            const auto& op = plan.code[pc];
            const auto* s = op.src;
            __m256i v{};
            switch (op.code) {
            case Code::load:
                std::memcpy(&v, args.columns[s[0]] + i, sizeof(v));
                break;
            case Code::store:
                std::memcpy(args.columns[op.dst] + i, &r[s[0]], sizeof(v));
                continue;
            case Code::mov: v = r[s[0]]; break;
            case Code::index:
                v = _mm256_add_epi32(offsets, _mm256_set1_epi32(i));
                if (s[1]) v = vector_rem(v, r[s[2]], r[s[1]]);
                break;
            case Code::add: v = _mm256_add_epi32(r[s[0]], r[s[1]]); break;
            case Code::sub: v = _mm256_sub_epi32(r[s[0]], r[s[1]]); break;
            case Code::mul: v = _mm256_mullo_epi32(r[s[0]], r[s[1]]); break;
            case Code::rem: v = vector_rem(r[s[0]], r[s[2]], r[s[1]]); break;
            case Code::bit_and: v = _mm256_and_si256(r[s[0]], r[s[1]]); break;
            case Code::bit_or: v = _mm256_or_si256(r[s[0]], r[s[1]]); break;
            case Code::bit_xor: v = _mm256_xor_si256(r[s[0]], r[s[1]]); break;
            case Code::shl: v = _mm256_sllv_epi32(r[s[0]], _mm256_and_si256(r[s[1]], mask)); break;
            case Code::shr: v = _mm256_srlv_epi32(r[s[0]], _mm256_and_si256(r[s[1]], mask)); break;
            case Code::add_if_eq: case Code::select_eq: {
                const int addend = op.code == Code::add_if_eq;
                auto test = r[s[addend]];
                if (op.offset) test = _mm256_add_epi32(test, r[s[4]]);
                if (op.test) test = _mm256_and_si256(test, r[op.test]);
                const auto eq = _mm256_cmpeq_epi32(test, r[s[addend + 1]]);
                v = addend ? _mm256_add_epi32(r[s[0]], _mm256_and_si256(eq, r[s[3]]))
                           : _mm256_blendv_epi8(r[s[3]], r[s[2]], eq);
                break;
            }
            default: __builtin_unreachable();
            }
            r[op.dst] = op.mask ? _mm256_and_si256(v, r[op.mask]) : v;
        }
    }
    return i;
}

__attribute__((target("avx2")))
int execute_vectors(const Plan& plan, const Bindings& args, int count) {
    __m256i r[uniform_limit];
    int begin = 0;
#if defined(WAG_U32_DYNASM)
    if (plan.kernel && plan.packed) {
        for (int i = 0; i < plan.scalars; ++i)
            r[max_regs + i] = _mm256_set1_epi16(args.regs[max_regs + i]);
        for (int i = first_uniform; i < plan.end; ++i)
            r[i] = _mm256_set1_epi16(plan.values[i]);
        for (int j = 0; j < 4; ++j) {
            alignas(alignment) uint16_t indices[2 * lanes];
            for (int k = 0; k < 2 * lanes; ++k) indices[k] = j * 2 * lanes + k;
            std::memcpy(&r[j], indices, sizeof(indices));
            if (plan.period) {
                for (auto& v : indices) v %= plan.period;
                std::memcpy(&r[5 + j], indices, sizeof(indices));
            }
        }
        r[4] = _mm256_set1_epi32(UINT16_MAX);
        begin = plan.kernel(args.columns, r, count);
        if (count - begin < lanes) return begin;
    }
#endif
    for (int i = 0; i < plan.scalars; ++i) {
        r[max_regs + i] = _mm256_set1_epi32(args.regs[max_regs + i]);
        if (args.divisors[i].value)
            r[max_regs + max_args + i] = _mm256_set1_epi32(multiplier(args.divisors[i].value));
    }
    for (int i = first_uniform; i < plan.end; ++i)
        r[i] = _mm256_set1_epi32(plan.values[i]);
#if defined(WAG_U32_DYNASM)
    if (plan.kernel && !plan.packed) {
        for (int j = 0; j < 4; ++j)
            r[j] = _mm256_add_epi32(_mm256_set1_epi32(j * lanes),
                                    _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
        r[4] = _mm256_set1_epi32(31);
        begin = plan.kernel(args.columns, r, count);
    }
#endif
    return run_plan_avx2(plan, args, r, begin, count);
}
#endif

bool has_avx2() {
#if defined(WAG_U32_AVX2)
    return __builtin_cpu_supports("avx2");
#else
    return false;
#endif
}

void execute(const Plan& plan, Bindings& args, int count, bool simd) {
    std::copy_n(plan.constants, plan.literals, args.regs + first_literal);
    int begin = 0;
#if defined(WAG_U32_AVX2)
    if (simd && has_avx2() && count >= lanes)
        begin = execute_vectors(plan, args, count);
#else
    (void)simd;
#endif
    run_plan_scalar(plan, args, begin, count);
}

#if defined(LUA_RAWU32)
int fast_run(void* ptr, const void* input) {
    const auto& plan = *static_cast<const Plan*>(ptr);
    if (plan.columns != 1 || plan.scalars) return 0;
    const auto& c = static_cast<const Storage*>(input)->column;
    Bindings args{};
    args.columns[0] = c.values;
    execute(plan, args, c.count, true);
    return 1;
}
#endif

template<bool allow_simd>
int run(lua_State* L) {
    const auto& plan = *static_cast<Plan*>(luaL_checkudata(L, 1, plan_type));
    if (lua_gettop(L) != 1 + plan.columns + plan.scalars)
        return luaL_error(L, "wrong plan argument count");
    Bindings args{};
    const auto first = column(L, 2);
    args.columns[0] = first.values;
    for (int i = 1; i < plan.columns; ++i)
        args.columns[i] = operand(L, 2 + i, first.count);
    for (int i = 0; i < plan.scalars; ++i)
        args.regs[max_regs + i] = number(L, 2 + plan.columns + i);
    for (int i = 0; i < plan.size && plan.scalars; ++i) {
        const auto& op = plan.ops[i];
        if (op.code == Code::rem && !op.div.value)
            args.divisors[op.b - max_regs] = divisor(L, args.regs[op.b]);
    }

    execute(plan, args, first.count, allow_simd);
    return 0;
}

void metatable(lua_State* L, const char* name) {
    luaL_newmetatable(L, name);
    lua_pushstring(L, name);
    lua_setfield(L, -2, "__metatable");
}

} // namespace

u32_column_view u32_payload(const void* data) {
    const auto& c = *static_cast<const Column*>(data);
    return {c.values, c.count};
}

u32_column_view check_u32_column(lua_State* L, int arg) {
    luaL_checktype(L, arg, LUA_TUSERDATA);
    const Column c = column(L, arg);
    return {c.values, c.count};
}

void register_u32(lua_State* L, int ffi_index) {
    static const luaL_Reg methods[] = {
        {"run", run<true>}, {"run_scalar", run<false>}, {nullptr, nullptr}
    };
    static const luaL_Reg functions[] = {
        {"new", make_column}, {"len", length}, {"get", get}, {"set", set},
        {"iota", iota}, {"add", add}, {"rem", rem}, {"add_if", add_if},
        {"sub_from", sub_from}, {"match_indices", match_indices}, {"plan", make_plan},
        {nullptr, nullptr}
    };
    metatable(L, column_type);
    lua_pop(L, 1);
    metatable(L, plan_type);
#if defined(WAG_U32_DYNASM)
    lua_pushcfunction(L, free_kernel);
    lua_setfield(L, -2, "__gc");
#endif
    lua_newtable(L);
    luaL_register(L, nullptr, methods);
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);

    lua_newtable(L);
    luaL_register(L, nullptr, functions);
    luaL_register(L, nullptr, methods);
    lua_pushboolean(L, has_avx2());
    lua_setfield(L, -2, "avx2");
    lua_pushnil(L);
    lua_pushcclosure(L, pack_xy, 1);
    lua_setfield(L, -2, "pack_xy");

#if defined(LUA_RAWU32)
    if (ffi_index) {
        lua_pushu32ffi(L, run<true>, fast_run, plan_type, column_type);
        luaL_getmetatable(L, plan_type);
        lua_getfield(L, -1, "__index");
        lua_pushvalue(L, -3);
        lua_setfield(L, -2, "run");
        lua_pop(L, 2);
        lua_setfield(L, -2, "run");
        lua_pushu32ffi(L, upload, fast_upload, column_type, nullptr);
        lua_setfield(L, -2, "upload");
        lua_pushu32ffi(L, download, fast_download, column_type, nullptr);
        lua_setfield(L, -2, "download");
    } else
#else
    (void)ffi_index;
#endif
    {
        lua_pushcfunction(L, upload);
        lua_setfield(L, -2, "upload");
        lua_pushcfunction(L, download);
        lua_setfield(L, -2, "download");
    }
    lua_setfield(L, -2, "u32");
}

} // namespace wag::script
#endif
