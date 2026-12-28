#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

namespace wag::space { struct rect; }

namespace wag::draw {

class renderer;

class d3d11_backend {
public:
    d3d11_backend(renderer& owner, void* window, std::string_view mode);
    ~d3d11_backend();

    std::uint32_t texture(int w, int h, std::uint32_t pitch, const void* pixels, char (&error)[4096],
                          bool linear = false);
    bool group_image(std::uint32_t slot, std::uint32_t tex, std::uint32_t page_w,
                     std::uint32_t page_h, std::uint32_t& array, int& layer, char (&error)[4096]);
    bool update(std::uint64_t handle, int x, int y, int w, int h, const unsigned char* pixels);
    std::uint32_t regions(const void* data, std::size_t bytes);
    void capture_snapshot();
    std::uint32_t crop(int x, int y, int w, int h, char (&error)[4096]);
    void redraw(int w, int h, bool restore);
    void reset() noexcept;
    // ps_5_0 main 的输入依次为 SV_Position、TEXCOORD0 (uv)、COLOR0、TEXCOORD1 (z)。
    // b0 前缀为 time/resolution/pad、params、box、tex_size/inv_size、column_major pixel_to_ndc。
    // t0 绑定 u_tex，s0 绑定其采样器。场景 SV_Position.xy 与 gl_FragCoord.xy 同向。
    std::uint32_t shader(const char* path, const void* bytes, std::size_t size, char (&error)[4096]);
    // light.hlsl: vs_main / ps_main。b0 依次为 time/resolution/pad、光空间、带空间、
    // mask_size/pixel_to_ndc。t0/t1 为遮挡和带掩码，s0 为线性钳位采样器。
    bool load_light_shader(const std::string& path, const std::string& source, std::string& error);
    void begin(const space::rect& viewport, double width, double height);
    void commit(bool self_only, std::int64_t from, std::int64_t to);
    void wait();
    void render(const space::rect& viewport, double width, double height);
    void present();

private:
    struct impl;
    std::unique_ptr<impl> gpu_;
};

} // namespace wag::draw
