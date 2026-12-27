#pragma once

namespace wag::script::f32_pool {

inline constexpr unsigned max_participants = 6;

using Task = void (*)(void* context, int index);

void retain();
void release();
void on_frame_begin();
int threads();
void run(int participants, Task task, void* context);

} // namespace wag::script::f32_pool
