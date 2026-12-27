#pragma once

#if defined(WAG_HAVE_LUAJIT)
struct lua_State;

namespace wag::script {

inline constexpr char f32_column_type[] = "wag.f32.column";

struct f32_column_view {
    const float* values;
    int count;
};

f32_column_view f32_payload(const void* data);
f32_column_view check_f32_column(lua_State* L, int arg);
void register_f32(lua_State* L, int ffi_index);

} // namespace wag::script
#endif
