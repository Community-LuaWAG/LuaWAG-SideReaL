#include "draw/renderer.hpp"
#include "error/error.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define WAG_BOUNDS_AVX2 1
#endif

#if defined(WAG_HAVE_SDL3)
#include "draw/light/shader_util.hpp"
#include <SDL3/SDL_opengl.h>
#endif

namespace wag::draw {

namespace {

#if defined(WAG_BOUNDS_AVX2)
// Round each endpoint inward. For the upper endpoint use floor(x) = -ceil(-x).
float lower_float(double value) {
    constexpr float limit = std::numeric_limits<float>::max();
    if (value <= -limit) return -limit;
    const float f = static_cast<float>(value);
    return f < value ? std::nextafter(f, limit) : f;
}

[[gnu::target("avx2")]]
std::size_t valid_pairs(const float* xy, std::size_t count, double min_x, double max_x,
                        double min_y, double max_y) {
    constexpr double limit = std::numeric_limits<float>::max();
    if (!(min_x <= limit && max_x >= -limit && min_y <= limit && max_y >= -limit)) return 0;
    const float lx = lower_float(min_x), ly = lower_float(min_y);
    const float hx = -lower_float(-max_x), hy = -lower_float(-max_y);
    const auto lo = _mm256_setr_ps(lx, ly, lx, ly, lx, ly, lx, ly);
    const auto hi = _mm256_setr_ps(hx, hy, hx, hy, hx, hy, hx, hy);
    std::size_t i = 0;
    for (; i + 8 <= count; i += 8) {
        const auto a = _mm256_loadu_ps(xy + 2*i);
        const auto b = _mm256_loadu_ps(xy + 2*i + 8);
        const auto va = _mm256_and_ps(_mm256_cmp_ps(a, lo, _CMP_GE_OQ), _mm256_cmp_ps(a, hi, _CMP_LE_OQ));
        const auto vb = _mm256_and_ps(_mm256_cmp_ps(b, lo, _CMP_GE_OQ), _mm256_cmp_ps(b, hi, _CMP_LE_OQ));
        if (_mm256_movemask_ps(_mm256_and_ps(va, vb)) != 0xff) break;
    }
    return i;
}
#endif

constexpr bool exact_float(double value) {
    constexpr double limit = std::numeric_limits<float>::max();
    return value >= -limit && value <= limit &&
           static_cast<double>(static_cast<float>(value)) == value;
}

// draw_image 先用 double 构造两端，转 float 世界坐标，再用 double 做视口变换。
constexpr bool instance_axis_matches(double scale, double translation, double offset, double extent,
                                     const float* positions, std::size_t count) {
    const double end_offset = offset + extent;
    if (!exact_float(scale) || !exact_float(translation) ||
        !exact_float(offset) || !exact_float(end_offset)) {
        return false;
    }
    const bool check_product = translation != 0.0 && scale != 1.0 && scale != -1.0;
    if (offset == 0.0 && !check_product) return true;

    for (std::size_t i = 0; i < count; ++i) {
        const double position = positions[2 * i];
        const double first = position + offset;
        const float last = static_cast<float>(first + extent);
        // 先加位置再加尺寸，与先合并两个偏移，即使偏移可表示也可能不同。
        if (offset != 0.0 && last != static_cast<float>(position + end_offset)) return false;
        // 有平移时，乘积须可精确表示，才能让分步乘加和 GPU 融合乘加一致。
        if (check_product && (!exact_float(static_cast<float>(first) * scale) ||
                              !exact_float(last * scale))) return false;
    }
    return true;
}

constexpr std::array<float, 4> instance_pixel_bounds(const space::transform& t, float x, float y,
                                                    double dx, double dy, float w, float h) {
    const double left = x + dx;
    const double top = y + dy;
    // draw_image 在应用 double 视口变换之前将四个逻辑角写入 float 顶点。
    const float x0 = static_cast<float>(left), y0 = static_cast<float>(top);
    const float x1 = static_cast<float>(left + w), y1 = static_cast<float>(top - h);
    return {static_cast<float>(t.apply_x(x0, y0)), static_cast<float>(t.apply_y(x0, y0)),
            static_cast<float>(t.apply_x(x1, y1)), static_cast<float>(t.apply_y(x1, y1))};
}

constexpr float far_x = 16777220.0f;
static_assert(instance_axis_matches(1, 0, 0, 4, &far_x, 1));
static_assert(!instance_axis_matches(1, -16777217.0, 0, 4, &far_x, 1));
static_assert(instance_pixel_bounds({.m02 = -16777217.0}, far_x, 8, 0, 0, 4, 4) ==
              std::array<float, 4>{3, 8, 7, 4});
static_assert(!instance_axis_matches(640.0 / 1920, 0, 0, 12, &far_x, 1));
static_assert(instance_pixel_bounds({.m00 = 640.0 / 1920}, 9, 2, 0, 0, 12, 4) ==
              std::array<float, 4>{3, 2, 7, -2});
// float 锚点与宽度的乘积在 double 中精确，若先转 float 会丢掉一个投影像素。
constexpr double anchor_offset = -(1.0 + 0x1p-23) * 16777218.0;
static_assert(!instance_axis_matches(0x1p22, 0, anchor_offset, 16777218, &far_x, 1));
static_assert(instance_pixel_bounds({.m00 = 0x1p22}, far_x, 0, anchor_offset, 0,
                                    16777218, 1)[0] == -1.0f);
constexpr float mixed_xy[] = {0, 0, 16777218, 0};
static_assert(!instance_axis_matches(1.5, -25165824, 0, 4, mixed_xy, 2));

} // namespace

void renderer::draw_instances(std::uint64_t image, std::int64_t layer, double z,
                              float width, float height, const float* xy,
                              std::size_t count, std::uint64_t batch_id, std::uint64_t uv_epoch,
                              const float* regions, std::size_t first) {
    submit_instances(image, layer, z, width, height, xy, count, batch_id, uv_epoch, regions, first, false);
}

bool renderer::submit_instances(std::uint64_t image, std::int64_t layer, double z,
                              float width, float height, const float* xy,
                              std::size_t count, std::uint64_t batch_id, std::uint64_t uv_epoch,
                              const float* regions, std::size_t first, bool fast_only,
                              const position_bank* bank) {
    if (fast_only && state_.shader_set && state_.shader) return false;
    reject_shader_state_("draw_instances");
    const auto invalid = [](std::string_view where, std::string_view got,
                            std::string_view want) {
        fail_boundary({error_class::boundary_validation, where, got, want, {}});
    };
    char detail[128];
    if ((!xy && count != 0) ||
        count > static_cast<std::size_t>(std::numeric_limits<gl_api::int_t>::max()) ||
        count > static_cast<std::size_t>(std::numeric_limits<gl_api::sizeiptr_t>::max()) /
                    (2 * sizeof(float))) {
        if (fast_only) return false;
        std::snprintf(detail, sizeof(detail), "count=%zu，xy=%s", count, xy ? "有效指针" : "nullptr");
        invalid("draw_instances 的位置区间", detail,
                "可读取的连续 x,y 对，数量与字节数可由 GL 表示");
    }
    if (!std::isfinite(z) || !std::isfinite(width) || !std::isfinite(height)) {
        if (fast_only) return false;
        invalid("draw_instances 的 z / width / height", "含非有限数", "有限实数");
    }
    gl_api::uint_t tex = 0;
    double tw = 1.0, th = 1.0, ax = 0.0, ay = 0.0;
    if (image != 0) {
        const auto* hot = resolve_hot_image_(image);
        if (!hot) {
            if (fast_only) return false;
            std::snprintf(detail, sizeof(detail), "handle=%llu", static_cast<unsigned long long>(image));
            invalid("draw_instances 的 image", detail, "有效图片句柄，或 0 白纹理");
        }
        tex = hot->tex2d;
        tw = hot->width;
        th = hot->height;
        ax = hot->ax;
        ay = hot->ay;
    }
    if (count == 0) return true;
    const double left = -ax * width, top = ay * height;
    const double right = left + width, bottom = top - height;
    constexpr double limit = std::numeric_limits<float>::max();
    const double min_x = -limit - std::min(left, right);
    const double max_x = limit - std::max(left, right);
    const double min_y = -limit - std::min(top, bottom);
    const double max_y = limit - std::max(top, bottom);
    // 逐项路径也先校验完整区间，末项无效不会留下已入队的前缀。
    const bool covered = bank && bank->bounds_valid &&
        bank->bounds.min_x >= min_x && bank->bounds.max_x <= max_x &&
        bank->bounds.min_y >= min_y && bank->bounds.max_y <= max_y;
    std::size_t checked = covered ? count : 0;
#if defined(WAG_BOUNDS_AVX2)
    if (!covered && count >= 8 && __builtin_cpu_supports("avx2"))
        checked = valid_pairs(xy, count, min_x, max_x, min_y, max_y);
#endif
    for (std::size_t i = checked; i < count; ++i) {
        const float x = xy[2 * i], y = xy[2 * i + 1];
        const bool valid_x = x >= min_x && x <= max_x;
        if (!valid_x || !(y >= min_y && y <= max_y)) {
            if (fast_only) return false;
            std::snprintf(detail, sizeof(detail), "第 %zu 项 %c=%g",
                          i + 1, valid_x ? 'y' : 'x', valid_x ? y : x);
            invalid("draw_instances 的位置", detail,
                    "锚点与四角均可表示为有限 float");
        }
    }

    const bool has_regions = regions && uv_epoch;
    const auto rect_at = [&](std::size_t i) -> source_rect {
        const auto* p = regions + (first + i) * 4;
        return std::isnan(p[0]) ? source_rect{0, 0, tw, th} : source_rect{p[0], p[1], p[2], p[3]};
    };
    const auto endpoints = [&](std::size_t i, std::array<float, 4>& uv) {
        const auto r = rect_at(i);
        uv = {static_cast<float>(r.u), static_cast<float>(r.v),
                                static_cast<float>(r.u + r.w), static_cast<float>(r.v + r.h)};
        if (!valid_uv(uv[0], tw) || !valid_uv(uv[1], th) ||
            !valid_uv(uv[2], tw) || !valid_uv(uv[3], th)) {
            if (fast_only) return false;
            std::snprintf(detail, sizeof(detail), "instance %zu", first + i + 1);
            invalid("draw_instances 的取图矩形", detail, "UV within the live image");
        }
        return true;
    };
#if defined(WAG_HAVE_SDL3)
    const auto& t = transform_;
    if ((state_.vcolor_set && state_.vcolor != vertex_color_mode::mul) ||
        (state_.tex_alpha_set && state_.alpha != tex_alpha::normal) ||
        (state_.fog_set && state_.fog.enabled) || !transform_diagonal_) {
        if (fast_only) return false;
        std::array<float, 4> uv;
        if (has_regions) {
            for (std::size_t i = 0; i < count; ++i) {
                if (!endpoints(i, uv)) return false;
            }
        }
        for (std::size_t i = 0; i < count; ++i) {
            const auto rect = has_regions ? rect_at(i) : source_rect{};
            draw_image(image, layer, z, xy[2*i], xy[2*i+1], width, height, has_regions ? &rect : nullptr);
        }
        return true;
    }

    instance_batch batch{};
    if (has_regions) {
        auto entry = std::find_if(region_buffers_.begin(), region_buffers_.end(), [&](const region_buffer& r) {
            return r.batch_id == batch_id && r.epoch == uv_epoch && r.image == image &&
                   r.width == tw && r.height == th && r.first == first && r.count == count;
        });
        if (entry == region_buffers_.end()) {
            std::vector<std::array<float, 4>> normalized(count);
            const float inv_w = static_cast<float>(1.0 / tw), inv_h = static_cast<float>(1.0 / th);
            for (std::size_t i = 0; i < count; ++i) {
                auto& uv = normalized[i];
                if (!endpoints(i, uv)) return false;
                for (int j : {0, 2}) {
                    uv[j] = std::clamp(uv[j], 0.0f, static_cast<float>(tw)) * inv_w;
                    uv[j+1] = std::clamp(uv[j+1], 0.0f, static_cast<float>(th)) * inv_h;
                }
            }
            region_buffers_.push_back({batch_id, uv_epoch, image, tw, th, first, count, 0, true});
            entry = std::prev(region_buffers_.end());
#if defined(WAG_HAVE_D3D11)
            if (d3d_) {
                entry->vbo = d3d_->regions(normalized.data(), count * sizeof(normalized[0]));
            } else
#endif
            {
                gl_api::gen_buffers(1, &entry->vbo);
                gl_api::bind_buffer(gl_api::array_buffer, entry->vbo);
                gl_api::buffer_data(gl_api::array_buffer, count * sizeof(normalized[0]), normalized.data(), GL_STATIC_DRAW);
                const auto err = gl_api::get_error();
                if (err != gl_api::no_error) {
                    gl_api::delete_buffers(1, &entry->vbo);
                    region_buffers_.pop_back();
                    fail_internal("instance UV buffer upload: GL error=" + std::to_string(err));
                }
            }
        }
        entry->used = true;
        batch.region_buffer = entry->vbo;
    }
    batch.stream_begin = instance_floats_;
    batch.count = static_cast<gl_api::int_t>(count);
    batch.uv_end[0] = static_cast<float>(tw) * static_cast<float>(1.0 / tw);
    batch.uv_end[1] = static_cast<float>(th) * static_cast<float>(1.0 / th);
    batch.pixel_bounds = !instance_axis_matches(t.m00, t.m02, left, width, xy, count) ||
                         !instance_axis_matches(t.m11, t.m12, top, -height, xy + 1, count);
    const std::size_t components = batch.pixel_bounds ? 4 : 2;
    if (count > (instance_stream_.max_size() - batch.stream_begin) / components) {
        if (fast_only) return false;
        invalid("draw_instances 的位置区间", "段内累计字节数过大", "可寻址的实例缓冲范围");
    }
    if (batch.pixel_bounds) {
        const auto start = instance_stream_.size();
        instance_stream_.resize(start + components * count);
        float* out = instance_stream_.data() + start;
        for (std::size_t i = 0; i < count; ++i) {
            const auto bounds = instance_pixel_bounds(t, xy[2 * i], xy[2 * i + 1],
                                                      left, top, width, height);
            out = std::copy(bounds.begin(), bounds.end(), out);
        }
    } else {
        batch.rect = {static_cast<float>(left), static_cast<float>(top),
                      static_cast<float>(right), static_cast<float>(bottom)};
        batch.world_to_pixel = {static_cast<float>(t.m00), 0, 0, 0, static_cast<float>(t.m11), 0,
                                static_cast<float>(t.m02), static_cast<float>(t.m12), 1};
        if (bank) batch.positions = std::shared_ptr<const float[]>(bank->xy, xy);
        else instance_stream_.insert(instance_stream_.end(), xy, xy + 2 * count);
    }
    draw_item item;
    item.stage = collect_stage_;
    item.topology = geometry_kind::instances;
    item.layer = layer;
    item.z = z;
    item.tex = tex;
    item.blend = state_.blend_set ? state_.blend : blend_state::normal;
    item.vertex_begin = instance_batches_.size();
    instance_batches_.push_back(std::move(batch));
    instance_floats_ += components * count;
    append_draw_item_(item);
    stat_primitives_ += count;
#else
    (void)layer; (void)batch_id; (void)tex;
    std::array<float, 4> uv;
    if (has_regions) {
        for (std::size_t i = 0; i < count; ++i) {
            if (!endpoints(i, uv)) return false;
        }
    }
#endif
    return true;
}

#if defined(WAG_HAVE_SDL3)
void renderer::init_instance_resources_() {
    constexpr char vs_source[] = R"(
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec2 a_xy;
uniform vec4 u_rect;
uniform mat3 u_world_to_pixel;
uniform mat3 u_pixel_to_ndc;
out vec2 v_uv;
void main() {
    vec2 offset = vec2(a_corner.x == 0.0 ? u_rect.x : u_rect.z,
                       a_corner.y == 0.0 ? u_rect.y : u_rect.w);
    vec2 world = a_xy + offset;
    vec3 pixel = u_world_to_pixel * vec3(world, 1.0);
    gl_Position = vec4((u_pixel_to_ndc * pixel).xy, 0.0, 1.0);
    v_uv = instance_uv(a_corner);
}
)";
    constexpr char bounds_vs_source[] = R"(
layout(location = 0) in vec2 a_corner;
layout(location = 1) in vec4 a_bounds;
uniform mat3 u_pixel_to_ndc;
out vec2 v_uv;
void main() {
    vec2 pixel = vec2(a_corner.x == 0.0 ? a_bounds.x : a_bounds.z,
                      a_corner.y == 0.0 ? a_bounds.y : a_bounds.w);
    gl_Position = vec4((u_pixel_to_ndc * vec3(pixel, 1.0)).xy, 0.0, 1.0);
    v_uv = instance_uv(a_corner);
}
)";
    constexpr char fs_source[] = R"(#version 330 core
in vec2 v_uv;
uniform sampler2D u_texture;
uniform bool u_mask;
out vec4 frag;
void main() {
    frag = u_mask ? vec4(1.0, 0.0, 0.0, 1.0) : texture(u_texture, v_uv);
}
)";
    const auto fs = light_compile_stage(gl_api::fragment_shader, fs_source, "位置实例片元");
    constexpr char whole_uv[] = R"(
uniform vec2 u_uv_end;
vec2 instance_uv(vec2 corner) { return corner * u_uv_end; }
)";
    constexpr char retained_uv[] = R"(
layout(location = 2) in vec4 a_uv;
vec2 instance_uv(vec2 corner) {
    return vec2(corner.x == 0.0 ? a_uv.x : a_uv.z, corner.y == 0.0 ? a_uv.y : a_uv.w);
}
)";
    const auto link_pipeline = [fs](const char* uv, const char* body, const char* label) {
        const std::string source = std::string("#version 330 core\n") + uv + body;
        const auto vs = light_compile_stage(gl_api::vertex_shader, source.c_str(), label);
        instance_pipeline pipeline;
        pipeline.program = light_link_stage(vs, fs);
        gl_api::delete_shader(vs);
        pipeline.uv_end = gl_api::get_uniform_location(pipeline.program, "u_uv_end");
        pipeline.rect = gl_api::get_uniform_location(pipeline.program, "u_rect");
        pipeline.world = gl_api::get_uniform_location(pipeline.program, "u_world_to_pixel");
        pipeline.ndc = gl_api::get_uniform_location(pipeline.program, "u_pixel_to_ndc");
        pipeline.mask = gl_api::get_uniform_location(pipeline.program, "u_mask");
        return pipeline;
    };
    constexpr float corners[] = {0, 0, 1, 0, 1, 1, 0, 1};
    gl_api::gen_buffers(1, &unit_quad_vbo_);
    gl_api::gen_buffers(1, &instance_xy_vbo_);
    gl_api::bind_buffer(gl_api::array_buffer, unit_quad_vbo_);
    gl_api::buffer_data(gl_api::array_buffer, sizeof(corners), corners, GL_STATIC_DRAW);
    for (auto* layout : {&uniform_layout_, &region_layout_}) {
        const bool retained = layout == &region_layout_;
        const auto uv = retained ? retained_uv : whole_uv;
        layout->xy = link_pipeline(uv, vs_source, "位置实例顶点");
        layout->bounds = link_pipeline(uv, bounds_vs_source, "像素边界实例顶点");
        gl_api::gen_vertex_arrays(1, &layout->vao);
        gl_api::bind_vertex_array(layout->vao);
        gl_api::bind_buffer(gl_api::array_buffer, unit_quad_vbo_);
        gl_api::vertex_attrib_pointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        gl_api::enable_vertex_attrib_array(0);
        gl_api::bind_buffer(gl_api::array_buffer, instance_xy_vbo_);
        gl_api::vertex_attrib_pointer(1, 2, GL_FLOAT, GL_FALSE, 0, nullptr);
        gl_api::enable_vertex_attrib_array(1);
        gl_api::vertex_attrib_divisor(1, 1);
        if (retained) {
            gl_api::enable_vertex_attrib_array(2);
            gl_api::vertex_attrib_divisor(2, 1);
        }
    }
    gl_api::delete_shader(fs);
    gl_api::bind_vertex_array(0);
    const auto err = gl_api::get_error();
    if (err != gl_api::no_error) {
        fail_internal("位置实例 VAO/VBO 初始化失败，GL error=" + std::to_string(err));
    }
}

void renderer::upload_instance_positions_() {
    if (instance_batches_.empty()) return;
    const auto bytes = static_cast<gl_api::sizeiptr_t>(instance_floats_ * sizeof(float));
    gl_api::bind_buffer(gl_api::array_buffer, instance_xy_vbo_);
    const bool grow = bytes > instance_buffer_bytes_;
    auto& first = instance_batches_.front();
    const bool contiguous = instance_stream_.size() == instance_floats_ || instance_batches_.size() == 1;
    const float* data = first.positions ? first.positions.get() : instance_stream_.data();
    if (grow) {
        gl_api::buffer_data(gl_api::array_buffer, bytes, contiguous ? data : nullptr, gl_api::stream_draw);
        const auto err = gl_api::get_error();
        if (err != gl_api::no_error) {
            fail_internal("位置实例缓冲分配失败，bytes=" + std::to_string(bytes) +
                          " GL error=" + std::to_string(err));
        }
        instance_buffer_bytes_ = bytes;
    }
    if (contiguous) {
        if (!grow) gl_api::buffer_sub_data(gl_api::array_buffer, 0, bytes, data);
        first.positions.reset();
        return;
    }
    std::size_t staged = 0;
    for (auto& batch : instance_batches_) {
        const std::size_t size = std::size_t(batch.count) * (batch.pixel_bounds ? 4 : 2);
        const float* src = batch.positions.get();
        if (!src) {
            src = instance_stream_.data() + staged;
            staged += size;
        }
        gl_api::buffer_sub_data(gl_api::array_buffer, batch.stream_begin * sizeof(float),
                                size * sizeof(float), src);
        batch.positions.reset();
    }
}

void renderer::emit_instance_geometry_(const instance_batch& batch, gl_api::uint_t texture,
                                       bool mask) {
    const auto& layout = batch.region_buffer ? region_layout_ : uniform_layout_;
    const auto& pipeline = batch.pixel_bounds ? layout.bounds : layout.xy;
    gl_api::use_program(pipeline.program);
    gl_api::active_texture(GL_TEXTURE0);
    gl_api::bind_texture(GL_TEXTURE_2D, texture);
    gl_api::uniform_1i(pipeline.mask, mask);
    if (!batch.region_buffer) gl_api::uniform_2f(pipeline.uv_end, batch.uv_end[0], batch.uv_end[1]);
    if (!batch.pixel_bounds) {
        gl_api::uniform_4f(pipeline.rect, batch.rect[0], batch.rect[1],
                           batch.rect[2], batch.rect[3]);
        gl_api::uniform_matrix_3fv(pipeline.world, 1, GL_FALSE, batch.world_to_pixel.data());
    }
    gl_api::uniform_matrix_3fv(pipeline.ndc, 1, GL_FALSE, pixel_to_ndc_);
    gl_api::bind_vertex_array(layout.vao);
    gl_api::bind_buffer(gl_api::array_buffer, instance_xy_vbo_);
    // GL 3.3 没有 baseInstance；只移动此 VAO 的位置流起点。
    gl_api::vertex_attrib_pointer(1, batch.pixel_bounds ? 4 : 2, GL_FLOAT, GL_FALSE, 0,
        reinterpret_cast<const void*>(batch.stream_begin * sizeof(float)));
    if (batch.region_buffer) {
        gl_api::bind_buffer(gl_api::array_buffer, batch.region_buffer);
        gl_api::vertex_attrib_pointer(2, 4, GL_FLOAT, GL_FALSE, 0, nullptr);
    }
    gl_api::draw_arrays_instanced(GL_TRIANGLE_FAN, 0, 4, batch.count);
}
#endif

} // namespace wag::draw
