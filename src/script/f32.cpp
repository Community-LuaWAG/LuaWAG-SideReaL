#include "script/f32.hpp"
#include "script/f32_pool.hpp"

#if defined(WAG_HAVE_LUAJIT)
extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

#include <algorithm>
#include <bit>
#include <cmath>
#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <string_view>

#if defined(WAG_F32_DYNASM)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define DASM_CHECKS
#define DASM_FDEF static inline
#define DASM_M_GROW(ctx, t, p, sz, need) do { if ((need) > (sz)) { \
    if (*(ctx)) (*(ctx))->status = DASM_S_NOMEM; \
    return; \
} } while (0)
#define DASM_M_FREE(ctx, p, sz) ((void)0)
#include <dasm_proto.h>
#include <dasm_x86.h>
#endif

namespace wag::script {
namespace {

constexpr char plan_type[] = "wag.f32.plan";
constexpr size_t alignment = 64;

struct Column {
    float* values;
    int count;
    float* spare;
};

float* aligned_values(void* base) {
    const auto address = reinterpret_cast<uintptr_t>(base) + alignment - 1;
    return reinterpret_cast<float*>(address & ~(alignment - 1));
}

Column& column(lua_State* L, int arg) {
    return *static_cast<Column*>(luaL_checkudata(L, arg, f32_column_type));
}

bool finite_float(double value) {
    constexpr double limit = std::numeric_limits<float>::max();
    return value >= -limit && value <= limit;
}

float number(lua_State* L, int arg) {
    const double value = lua_tonumber(L, arg);
    if (lua_type(L, arg) != LUA_TNUMBER || !finite_float(value))
        luaL_error(L, "expected a finite float32");
    return static_cast<float>(value);
}

int integer(lua_State* L, int arg) {
    const double v = lua_tonumber(L, arg);
    if (lua_type(L, arg) != LUA_TNUMBER || !(v >= 0 && v <= INT_MAX && std::floor(v) == v))
        luaL_error(L, "expected a nonnegative integer");
    return static_cast<int>(v);
}

int position(lua_State* L, int count) {
    const int i = integer(L, 2);
    luaL_argcheck(L, i && i <= count, 2, "column index out of range");
    return i - 1;
}

// Only constructors populate the private weak-key table. A proxy can spoof
// the public __metatable string but cannot acquire a native payload tag.
void tag(lua_State* L, int columns) {
    if (lua_istable(L, lua_upvalueindex(1))) {
        lua_pushvalue(L, -1);
        lua_pushinteger(L, columns);
        lua_rawset(L, lua_upvalueindex(1));
    }
}

int make_column(lua_State* L) {
    const int count = integer(L, 1);
    constexpr size_t overhead = sizeof(Column) + alignment - 1;
    // LuaJIT GC objects use a signed 31-bit allocation limit.
    luaL_argcheck(L, size_t(count) <= (0x7fffff00u - overhead) / sizeof(float), 1, "column too long");
    const size_t bytes = count * sizeof(float);
    auto* c = new (lua_newuserdata(L, overhead + bytes)) Column{};
    c->values = aligned_values(c + 1);
    c->count = count;
    std::memset(c->values, 0, bytes);
    luaL_getmetatable(L, f32_column_type);
    lua_setmetatable(L, -2);
    tag(L, 0);
    return 1;
}

int length(lua_State* L) {
    lua_pushinteger(L, column(L, 1).count);
    return 1;
}

int get(lua_State* L) {
    const auto& c = column(L, 1);
    lua_pushnumber(L, c.values[position(L, c.count)]);
    return 1;
}

int set(lua_State* L) {
    auto& c = column(L, 1);
    const int i = position(L, c.count);
    c.values[i] = number(L, 3);
    return 0;
}

int fill(lua_State* L) {
    auto& c = column(L, 1);
    std::fill_n(c.values, c.count, number(L, 2));
    return 0;
}

int copy(lua_State* L) {
    auto& dst = column(L, 1);
    const auto& src = column(L, 2);
    luaL_argcheck(L, src.count == dst.count, 2, "column length mismatch");
    for (int i = 0; i < src.count; ++i)
        if (!std::isfinite(src.values[i])) return luaL_error(L, "column.copy: nonfinite value at %d", i + 1);
    if (&src != &dst) std::copy_n(src.values, src.count, dst.values);
    return 0;
}

void prepare_upload(lua_State* L, Column& c) {
    if (c.spare) return;
    lua_createtable(L, 1, 0);
    auto* bank = lua_newuserdata(L, c.count * sizeof(float) + alignment - 1);
    lua_rawseti(L, -2, 1);
    // A finalizer may have installed a bank during allocation.
    if (c.spare) {
        lua_pop(L, 1);
        return;
    }
    lua_setfenv(L, 1);
    c.spare = aligned_values(bank);
}

#if defined(LUA_RAWF32)
int fast_upload(void* ptr, const void* table) {
    auto& c = *static_cast<Column*>(ptr);
    int n = c.count;
    if (!n) return 1;
    if (!c.spare || !lua_rawf32(table, c.spare, 1, n, &n)) return 0;
    std::swap(c.values, c.spare);
    return 1;
}
#endif

int upload(lua_State* L) {
    auto& c = column(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    if (!c.count) return 0;
    prepare_upload(L, c);
#if defined(LUA_RAWF32)
    if (fast_upload(&c, lua_topointer(L, 2))) return 0;
#endif
    for (int i = 0; i < c.count; ++i) {
        lua_rawgeti(L, 2, i + 1);
        const double value = lua_tonumber(L, -1);
        if (lua_type(L, -1) != LUA_TNUMBER || !finite_float(value))
            return luaL_error(L, "column.upload: expected finite float32 at table index %d", i + 1);
        c.spare[i] = static_cast<float>(value);
        lua_pop(L, 1);
    }
    std::swap(c.values, c.spare);
    return 0;
}

int download(lua_State* L) {
    const auto& c = column(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    for (int i = 0; i < c.count; ++i) {
        lua_pushnumber(L, c.values[i]);
        lua_rawseti(L, 2, i + 1);
    }
    return 0;
}

constexpr int max_regs = 16, max_args = 16;
constexpr int max_ops = 512, max_steps = 4096;
// A compact loop adds two markers. Only a single large count=1 body
// can exceed its expanded size, since it consumes over half of max_ops.
constexpr int max_ir = max_steps + max_ops / 2;
constexpr int first_literal = max_regs + max_args;
constexpr int max_literals = 4 * max_ops + max_steps;
constexpr int slots = first_literal + max_literals;

enum class Code : uint8_t {
    load, store, mov, index, add, sub, mul, div, neg, abs, sqrt, floor, min, max, clamp, fma,
    select_lt, select_le, select_gt, select_ge, select_eq, loop, loop_begin, loop_end
};

struct Op {
    Code code;
    uint8_t dst;
    uint16_t a, b, c, d;
};

#if defined(WAG_F32_DYNASM)
struct alignas(32) Uniform {
    float lanes[8];
};
#endif

struct Plan {
    int columns, scalars, size, literals, effective_ops;
    bool needs_fma;
#if defined(WAG_F32_DYNASM)
    using Kernel = int (*)(float* const*, const float*, int, const int*, int);
    Kernel kernel;
    unsigned scalar_mask;
#endif
    float constants[max_literals];
    Op ops[max_ir];
};

int field(lua_State* L, int table, const char* name, bool optional = false) {
    lua_getfield(L, table, name);
    const int v = optional && lua_isnil(L, -1) ? 0 : integer(L, -1);
    lua_pop(L, 1);
    return v;
}

int slot(lua_State* L, int index, int limit, const char* kind) {
    if (!index || index > limit) luaL_error(L, "invalid %s slot", kind);
    return index - 1;
}

struct Compiler {
    lua_State* L;
    Plan& plan;
    unsigned defined = 0;
    int raw = 0;
    int steps = 0;
    bool named = false;

    void argument(int pos, const char* name) const {
        if (named) lua_getfield(L, -1, name);
        else lua_rawgeti(L, -1, pos);
    }

    int target(int pos, bool col) const {
        argument(pos, col ? "col" : "dst");
        const int index = integer(L, -1);
        lua_pop(L, 1);
        return slot(L, index, col ? plan.columns : max_regs, col ? "column" : "register");
    }

    int literal(float value) {
        for (int i = 0; i < plan.literals; ++i)
            if (std::bit_cast<uint32_t>(plan.constants[i]) == std::bit_cast<uint32_t>(value))
                return first_literal + i;
        if (plan.literals == max_literals) luaL_error(L, "too many plan literals");
        plan.constants[plan.literals] = value;
        return first_literal + plan.literals++;
    }

    int source(int pos, const char* name) {
        argument(pos, name);
        int src;
        if (lua_istable(L, -1)) {
            lua_getfield(L, -1, "imm");
            lua_getfield(L, -2, "scalar");
            if (lua_isnil(L, -2) == lua_isnil(L, -1)) luaL_error(L, "expected imm or scalar");
            if (lua_isnil(L, -1)) src = literal(number(L, -2));
            else src = max_regs + slot(L, integer(L, -1), plan.scalars, "scalar");
            lua_pop(L, 2);
        } else {
            src = slot(L, integer(L, -1), max_regs, "register");
            if (!(defined & (1u << src))) luaL_error(L, "read of uninitialized register");
        }
        lua_pop(L, 1);
        return src;
    }

    void emit(Op op) {
        if (++steps > max_steps) luaL_error(L, "expanded plan too long");
        plan.ops[plan.size++] = op;
        if (op.code != Code::store) defined |= 1u << op.dst;
    }

    void repeat() {
        const int count = field(L, -1, "count");
        if (!count || count > max_steps) luaL_error(L, "invalid repeat count");
        const int start = plan.size;
        lua_getfield(L, -1, "step_reg");
        const bool stepping = !lua_isnil(L, -1);
        if (stepping) {
            Op step{};
            step.code = Code::mov;
            step.dst = slot(L, integer(L, -1), max_regs, "step");
            step.a = literal(1);
            emit(step);
        }
        lua_pop(L, 1);
        lua_getfield(L, -1, "body");
        const bool compact = !stepping && (count > 16 || lua_objlen(L, -1) > size_t(256 / count));
        if (compact)
            plan.ops[plan.size++] = {Code::loop_begin, 0, uint16_t(count), 0, 0, 0};
        block(true);
        lua_pop(L, 1);
        const int end = plan.size;
        if (compact) {
            const int body = start + 1;
            steps += (count - 1) * (end - body);
            if (steps > max_steps) luaL_error(L, "expanded plan too long");
            plan.ops[plan.size++] = {Code::loop_end, 0, uint16_t(body), 0, 0, 0};
            return;
        }
        for (int k = 2; k <= count; ++k) {
            for (int i = start; i < end; ++i) {
                Op op = plan.ops[i];
                if (stepping && i == start) op.a = literal(static_cast<float>(k));
                emit(op);
            }
        }
    }

    void instruction(bool nested) {
        static constexpr std::string_view names[] = {
            "load", "store", "mov", "index", "add", "sub", "mul", "div", "neg", "abs", "sqrt",
            "floor", "min", "max", "clamp", "fma", "select_lt", "select_le", "select_gt",
            "select_ge", "select_eq", "repeat"
        };
        lua_getfield(L, -1, "op");
        named = !lua_isnil(L, -1);
        if (!named) {
            lua_pop(L, 1);
            lua_rawgeti(L, -1, 1);
        }
        luaL_checktype(L, -1, LUA_TSTRING);
        const std::string_view name(lua_tostring(L, -1), lua_objlen(L, -1));
        const auto it = std::find(std::begin(names), std::end(names), name);
        if (it == std::end(names)) luaL_error(L, "unknown f32 operation: %s", name.data());
        lua_pop(L, 1);
        Op op{};
        const Code code = op.code = static_cast<Code>(it - names);
        if (code == Code::loop) {
            if (nested) luaL_error(L, "nested repeat is unsupported");
            return repeat();
        }
        op.dst = target(2, code == Code::store);
        switch (code) {
        case Code::load: op.a = target(3, true); break;
        case Code::index: break;
        case Code::mov: case Code::store: op.a = source(3, "src"); break;
        case Code::neg: case Code::abs: case Code::floor: case Code::sqrt:
            op.a = source(3, "a");
            break;
        case Code::clamp:
            op.a = source(3, "x");
            op.b = source(4, "lo");
            op.c = source(5, "hi");
            break;
        default:
            op.a = source(3, "a");
            op.b = source(4, "b");
            if (code == Code::fma) {
                plan.needs_fma = true;
                op.c = source(5, "c");
            } else if (code >= Code::select_lt) {
                op.c = source(5, "yes");
                op.d = source(6, "no");
            }
            break;
        }
        emit(op);
    }

    void block(bool nested) {
        luaL_checktype(L, -1, LUA_TTABLE);
        const size_t n = lua_objlen(L, -1);
        if (!n || n > size_t(max_ops - raw)) luaL_error(L, "invalid plan length");
        raw += static_cast<int>(n);
        for (size_t i = 1; i <= n; ++i) {
            lua_rawgeti(L, -1, static_cast<int>(i));
            luaL_checktype(L, -1, LUA_TTABLE);
            instruction(nested);
            lua_pop(L, 1);
        }
    }
};

bool has_avx2() {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    return __builtin_cpu_supports("avx2");
#else
    return false;
#endif
}

bool has_fma() {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
    return __builtin_cpu_supports("fma");
#else
    return false;
#endif
}

#if defined(WAG_F32_DYNASM)
#include "f32_avx2.hpp"
#endif

int make_plan(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    const int columns = field(L, 1, "columns");
    const int scalars = field(L, 1, "scalars", true);
    if (!columns || columns > max_args || scalars > max_args)
        return luaL_error(L, "invalid plan argument counts");
    auto* plan = new (lua_newuserdata(L, sizeof(Plan))) Plan{};
    plan->columns = columns;
    plan->scalars = scalars;
    lua_getfield(L, 1, "ops");
    Compiler compiler{L, *plan};
    compiler.block(false);
    plan->effective_ops = compiler.steps;
    lua_pop(L, 1);
    luaL_getmetatable(L, plan_type);
    lua_setmetatable(L, -2);
#if defined(WAG_F32_DYNASM)
    compile_kernel(L, *plan);
#endif
    tag(L, columns);
    return 1;
}

struct Bindings {
    float* columns[max_args];
    float scalars[max_args];
};

void scalar_range(const Plan& plan, const Bindings& args, int i, int count) {
    float r[slots];
    std::fill_n(r, max_regs, 0.0f);
    std::copy_n(args.scalars, plan.scalars, r + max_regs);
    std::copy_n(plan.constants, plan.literals, r + first_literal);
    for (; i < count; ++i) {
        int loop_rem = 0;
        for (int pc = 0; pc < plan.size; ++pc) {
            const auto& op = plan.ops[pc];
            if (op.code == Code::loop_begin) {
                loop_rem = op.a;
                continue;
            }
            if (op.code == Code::loop_end) {
                if (--loop_rem > 0) pc = op.a - 1;
                continue;
            }
            float& dst = r[op.dst];
            const float a = r[op.a], b = r[op.b];
            switch (op.code) {
            case Code::load: dst = args.columns[op.a][i]; break;
            case Code::store: args.columns[op.dst][i] = a; break;
            case Code::mov: dst = a; break;
            case Code::index: dst = static_cast<float>(i); break;
            // A compiler may commute add/mul. Match AVX's first NaN sign
            // even when both operands are NaNs with opposite signs.
            case Code::add: dst = std::isnan(a) ? a : a + b; break;
            case Code::sub: dst = a - b; break;
            case Code::mul: dst = std::isnan(a) ? a : a * b; break;
            case Code::div: dst = a / b; break;
            case Code::neg: dst = -a; break;
            case Code::abs: dst = std::fabs(a); break;
            case Code::sqrt: dst = std::sqrt(a); break;
            case Code::floor: dst = std::floor(a); break;
            case Code::min: dst = a < b ? a : b; break;
            case Code::max: dst = a > b ? a : b; break;
            case Code::clamp: {
                const float lower = a > b ? a : b;
                dst = lower < r[op.c] ? lower : r[op.c];
                break;
            }
            case Code::fma: dst = std::fmaf(a, b, r[op.c]); break;
            case Code::select_lt: dst = a < b ? r[op.c] : r[op.d]; break;
            case Code::select_le: dst = a <= b ? r[op.c] : r[op.d]; break;
            case Code::select_gt: dst = a > b ? r[op.c] : r[op.d]; break;
            case Code::select_ge: dst = a >= b ? r[op.c] : r[op.d]; break;
            case Code::select_eq: dst = a == b ? r[op.c] : r[op.d]; break;
            default: break;
            }
        }
    }
}

#if defined(WAG_F32_DYNASM)
struct KernelJob {
    const Plan& plan;
    const Bindings& args;
    const float* uniforms;
    int count, chunk;

    void range(int start, int end) const {
        static constexpr int offsets[] = {
            0,1,2,3,4,5,6,7, 8,9,10,11,12,13,14,15,
            16,17,18,19,20,21,22,23, 24,25,26,27,28,29,30,31
        };
        const int done = plan.kernel(args.columns, uniforms, end, offsets, start);
        if (done < end) scalar_range(plan, args, done, end);
    }

    static void run(void* context, int index) {
        const auto& job = *static_cast<const KernelJob*>(context);
        const int start = index * job.chunk;
        job.range(start, std::min(start + job.chunk, job.count));
    }
};
#endif

void execute(const Plan& plan, const Bindings& args, int count, bool simd) {
#if defined(WAG_F32_DYNASM)
    if (simd && plan.kernel) {
        Uniform local[32];
        std::unique_ptr<Uniform[]> heap;
        const int size = std::popcount(plan.scalar_mask) + plan.literals;
        if (size > int(std::size(local))) heap.reset(new Uniform[size]);
        Uniform* table = heap ? heap.get() : local;
        int slot = 0;
        for (unsigned bits = plan.scalar_mask; bits; bits &= bits - 1)
            std::fill_n(table[slot++].lanes, 8, args.scalars[std::countr_zero(bits)]);
        for (int k = 0; k < plan.literals; ++k)
            std::fill_n(table[slot++].lanes, 8, plan.constants[k]);
        KernelJob job{plan, args, table->lanes, count, count};
        if (count < 4096 || int64_t(count) * plan.effective_ops < 65536)
            return job.range(0, count);
        const int threads = f32_pool::threads();
        job.chunk = ((count + threads - 1) / threads + 31) & ~31;
        return f32_pool::run((count + job.chunk - 1) / job.chunk, KernelJob::run, &job);
    }
#else
    (void)simd;
#endif
    scalar_range(plan, args, 0, count);
}

template<bool simd>
int run(lua_State* L) {
    const auto& plan = *static_cast<Plan*>(luaL_checkudata(L, 1, plan_type));
    if (lua_gettop(L) != 1 + plan.columns + plan.scalars)
        return luaL_error(L, "wrong plan argument count");
    Bindings args;
    const int count = column(L, 2).count;
    for (int i = 0; i < plan.columns; ++i) {
        const auto& c = column(L, i + 2);
        luaL_argcheck(L, c.count == count, i + 2, "column length mismatch");
        args.columns[i] = c.values;
    }
    for (int i = 0; i < plan.scalars; ++i)
        args.scalars[i] = number(L, 2 + plan.columns + i);
    execute(plan, args, count, simd);
    return 0;
}

int fast_run(const Plan* plan, Column* const* columns, const double* scalars, int n) {
    if (n != plan->scalars) return 0;
    Bindings args;
    const int count = columns[0]->count;
    for (int i = 0; i < plan->columns; ++i) {
        if (columns[i]->count != count) return 0;
        args.columns[i] = columns[i]->values;
    }
    for (int i = 0; i < n; ++i) {
        if (!finite_float(scalars[i])) return 0;
        args.scalars[i] = static_cast<float>(scalars[i]);
    }
    execute(*plan, args, count, true);
    return 1;
}

void metatable(lua_State* L, const char* name) {
    luaL_newmetatable(L, name);
    lua_pushstring(L, name);
    lua_setfield(L, -2, "__metatable");
}

} // namespace

f32_column_view f32_payload(const void* data) {
    const auto& c = *static_cast<const Column*>(data);
    return {c.values, c.count};
}

f32_column_view check_f32_column(lua_State* L, int arg) {
    const auto& c = column(L, arg);
    return {c.values, c.count};
}

void register_f32(lua_State* L, int ffi_index) {
    static const luaL_Reg functions[] = {
        {"len", length}, {"get", get}, {"set", set}, {"fill", fill}, {"copy", copy},
        {"upload", upload}, {"download", download}, {nullptr, nullptr}
    };
    metatable(L, f32_column_type);
    lua_pop(L, 1);
    metatable(L, plan_type);
#if defined(WAG_F32_DYNASM)
    lua_pushcfunction(L, free_kernel);
    lua_setfield(L, -2, "__gc");
#endif
    lua_newtable(L);
    const int methods = lua_gettop(L);
    lua_pushcfunction(L, run<false>);
    lua_setfield(L, methods, "run_scalar");
    lua_pushcfunction(L, run<true>);
    lua_setfield(L, methods, "run");

    lua_newtable(L);
    const int module = lua_gettop(L);
    luaL_register(L, nullptr, functions);
    lua_pushboolean(L, has_avx2());
    lua_setfield(L, module, "avx2");
    lua_pushboolean(L, has_fma());
    lua_setfield(L, module, "fma");
    if (ffi_index) {
#if defined(LUA_RAWF32) && defined(LUA_RAWU32)
        lua_pushu32ffi(L, upload, fast_upload, f32_column_type, nullptr);
        lua_setfield(L, module, "upload");
#endif
        lua_newtable(L);
        lua_newtable(L);
        lua_pushliteral(L, "k");
        lua_setfield(L, -2, "__mode");
        lua_setmetatable(L, -2);
        constexpr char factory[] = R"lua(
local ffi, fn, tags, slow = ...
local fast = ffi.cast("int (*)(void *, void **, double *, int)", fn)
local cols, scalars = ffi.new("void *[16]"), ffi.new("double[16]")
-- Constant select indices let LuaJIT record the entire binding sequence.
local source = {[1] = [[
local select, type, tags, cols, scalars, fast, slow = ...
return function(plan, ...)
    local k = tags[plan]
    local n = select("#", ...)
    if not k or k == 0 or n < k or n > k + 16 then return slow(plan, ...) end
]]}
for i = 1, 32 do
    source[#source+1] = ([[
    if n >= %d then
        local arg = select(%d, ...)
        if k >= %d then
            if tags[arg] ~= 0 then return slow(plan, ...) end
            cols[%d] = arg
        else
            if type(arg) ~= "number" then return slow(plan, ...) end
            scalars[%d-k] = arg
        end
    end
]]):format(i,i,i,i-1,i-1)
end
source[#source+1] = [[
    if fast(plan, cols, scalars, n-k) == 0 then return slow(plan, ...) end
end
]]
local bind = assert(loadstring(table.concat(source), "=[wag.f32.bind]"))
return bind(select, type, tags, cols, scalars, fast, slow)
)lua";
        if (luaL_loadbuffer(L, factory, sizeof(factory)-1, "=[wag.f32.run]")) lua_error(L);
        lua_pushvalue(L, ffi_index);
        lua_pushlightuserdata(L, reinterpret_cast<void*>(&fast_run));
        lua_pushvalue(L, module + 1);
        lua_getfield(L, methods, "run");
        lua_call(L, 4, 1);
        lua_setfield(L, methods, "run");
    } else {
        lua_pushnil(L);
    }
    lua_pushvalue(L, -1);
    lua_pushcclosure(L, make_column, 1);
    lua_setfield(L, module, "new");
    lua_pushcclosure(L, make_plan, 1);
    lua_setfield(L, module, "plan");
    for (const auto name : {"run", "run_scalar"}) {
        lua_getfield(L, methods, name);
        lua_setfield(L, module, name);
    }
    lua_setfield(L, methods - 2, "f32");
    lua_setfield(L, -2, "__index");
    lua_pop(L, 1);
}

} // namespace wag::script
#endif
