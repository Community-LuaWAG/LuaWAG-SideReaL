#pragma once

#if defined(WAG_HAVE_LUAJIT)
#include <cstdint>

struct lua_State;

namespace wag::script {

inline constexpr char column_type[] = "wag.u32.column";

struct u32_column_view {
    const std::uint32_t* values;
    int count;
};

u32_column_view u32_payload(const void* data);
u32_column_view check_u32_column(lua_State* L, int arg);

// The wag table is on top. ffi_index is zero in interpreter mode.
void register_u32(lua_State* L, int ffi_index);

} // namespace wag::script
#endif
