#include "draw/d3d11_backend.hpp"
#include "draw/renderer.hpp"
#include "draw/sha256.hpp"
#include "error/error.hpp"
#include "log/log.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <initguid.h>
#include <d3dcompiler.h>
#include <dxgi1_5.h>
#include <wrl/client.h>
#include <SDL3/SDL.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <utility>

namespace wag::draw {
namespace {
using Microsoft::WRL::ComPtr;
constexpr DXGI_FORMAT rgba8 = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr float black[] = {0, 0, 0, 1};
constexpr float blue[] = {0, 0, 1, 1};

void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        char message[160];
        std::snprintf(message, sizeof(message), "D3D11 %s: HRESULT 0x%08lX", operation,
                      static_cast<unsigned long>(hr));
        fail_internal(message);
    }
}

// 只在选中 D3D11 后从 System32 解析，GL 进程和发行包都不需要编译器。
struct system_module {
    HMODULE handle;
    explicit system_module(const wchar_t* name)
        : handle(LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)) {
        if (!handle) check(HRESULT_FROM_WIN32(GetLastError()), "LoadLibraryExW");
    }
    ~system_module() { FreeLibrary(handle); }

    template<class T>
    T function(const char* name) const {
        auto proc = GetProcAddress(handle, name);
        if (!proc) check(HRESULT_FROM_WIN32(GetLastError()), name);
        return std::bit_cast<T>(proc);
    }
};

#include "draw/d3d11_cache.inl"

LONGLONG counter() {
    LARGE_INTEGER value;
    QueryPerformanceCounter(&value);
    return value.QuadPart;
}

struct timings {
    LONGLONG start, wait, upload, submit, present;
};

struct constants {
    float time, width, height, padding;
    std::array<float, 4> params, box;
    float tex_width, tex_height, inv_w, inv_h;
    std::array<float, 4> ndc_x, ndc_y, ndc_offset;
    std::array<float, 4> rect, world, fog;
    float near_z, far_z;
    UINT mode, replace;
};
static_assert(sizeof(constants) == 11 * 16);

constexpr char pipeline[] = R"(
cbuffer Frame : register(b0) {
    float u_time;
    float2 u_resolution;
    float padding;
    float4 u_params;
    float4 u_box;
    float2 u_tex_size;
    float2 u_tex_inv_size;
    column_major float3x3 u_pixel_to_ndc;
    float4 rect;
    float4 world;
    float4 fog;
    float2 fog_range;
    uint mode;
    uint replace_alpha;
};
struct Vertex {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
    float4 color : COLOR0;
    float dist : TEXCOORD1;
};
Vertex vertex(float2 p, float2 uv, float4 color, float dist) {
    Vertex v;
    // 场景按 GL 的左下原点光栅化，保证斜边插值和纹素边界取舍一致。
    float2 scale = float2(u_pixel_to_ndc[0][0], u_pixel_to_ndc[1][1]);
    float2 offset = float2(u_pixel_to_ndc[0][2], u_pixel_to_ndc[1][2]);
    // 分开乘加，避免亚像素边界因 FMA 移动一个光栅步长。
    precise float2 ndc = p * scale + offset;
    v.pos = float4(ndc * float2(1, -1), 0, 1);
    v.uv = uv;
    v.color = color;
    v.dist = dist;
    return v;
}
Vertex quad(float3 pos : POSITION, float2 uv : TEXCOORD, float4 color : COLOR) {
    return vertex(pos.xy, uv * u_tex_inv_size, color, pos.z);
}
float2 corner(uint id) {
    return float2(id & 1, id >> 1);
}
Vertex positions(float2 xy : INSTANCE, uint id : SV_VertexID) {
    float2 uv = corner(id);
    float2 offset = float2(uv.x ? rect.z : rect.x, uv.y ? rect.w : rect.y);
    precise float2 pixel = (xy + offset) * world.xy + world.zw;
    return vertex(pixel, uv * u_tex_inv_size, 1, 0);
}
Vertex bounds(float4 box : INSTANCE, uint id : SV_VertexID) {
    float2 uv = corner(id);
    return vertex(float2(uv.x ? box.z : box.x, uv.y ? box.w : box.y), uv * u_tex_inv_size, 1, 0);
}
float2 region_uv(float4 region, uint id) {
    return float2((id & 1) ? region.z : region.x, (id & 2) ? region.w : region.y);
}
Vertex region_xy(float2 xy : INSTANCE, float4 region : REGION, uint id : SV_VertexID) {
    Vertex v = positions(xy, id);
    v.uv = region_uv(region, id);
    return v;
}
Vertex region_bounds(float4 box : INSTANCE, float4 region : REGION, uint id : SV_VertexID) {
    Vertex v = bounds(box, id);
    v.uv = region_uv(region, id);
    return v;
}
Vertex screen(uint id : SV_VertexID) {
    float2 uv = corner(id);
    Vertex v;
    v.pos = float4(uv * float2(2,-2) + float2(-1,1), 0, 1);
    // 交换链与快照使用左上原点，呈现时翻转一次。
    v.uv = float2(uv.x, 1 - uv.y);
    v.color = 1;
    v.dist = 0;
    return v;
}
Texture2D u_tex : register(t0);
Texture2DArray pages : register(t1);
SamplerState sampler0 : register(s0);
float4 coverage() : SV_Target { return float4(1, 0, 0, 1); }
Vertex occluder(float4 area : INSTANCE0, float2 rotation_trans : INSTANCE1, uint id : SV_VertexID) {
    float2 p = (corner(id) * 2 - 1) * (area.zw * 0.5);
    float sn, cs;
    sincos(radians(rotation_trans.x), sn, cs);
    p = area.xy + float2(p.x * cs - p.y * sn, p.x * sn + p.y * cs);
    float2 uv = (p - u_params.xy) / max(u_params.zw, 0.0001);
    Vertex v;
    v.pos = float4((uv * 2 - 1) * float2(1, -1), 0, 1);
    v.color = float4(1, 0, saturate(rotation_trans.y), 1);
    v.uv = 0;
    v.dist = 0;
    return v;
}
float4 transmission(Vertex v) : SV_Target { return v.color; }
float4 composite(Vertex v) : SV_Target {
    float2 uv = (v.pos.xy - u_box.xy) / max(u_box.zw, 1);
    return float4(u_tex.Sample(sampler0, uv).rgb * u_time, 1);
}
float4 sample_color(Vertex v) : SV_Target {
    return u_tex.Sample(sampler0, v.uv) * v.color.bgra;
}
float4 shade(Vertex v, float4 t) {
    float3 vc = v.color.bgr;
    float3 rgb = mode == 0 ? t.rgb * vc : mode == 1 ? t.rgb + vc :
                 mode == 2 ? max(0, t.rgb - vc) : vc;
    if (fog.w != 0) {
        float f = saturate((v.dist - fog_range.x) / (fog_range.y - fog_range.x)) * fog.w;
        rgb = rgb * (1.0 - f) + fog.rgb * f;
    }
    return float4(rgb, replace_alpha ? v.color.a : t.a * v.color.a);
}
float4 material(Vertex v) : SV_Target {
    return shade(v, u_tex.Sample(sampler0, v.uv));
}
float4 array_material(Vertex v) : SV_Target {
    float4 color = v.dist >= 0.5 ? pages.Sample(sampler0, float3(v.uv, v.dist - 1))
                                 : u_tex.Sample(sampler0, v.uv);
    return shade(v, color);
}
)";

struct vertex_stage {
    ComPtr<ID3D11VertexShader> shader;
    ComPtr<ID3D11InputLayout> layout;
};

// 0 是空句柄。只有帧末退役后，槽位才能重新分配给新资源。
template<class T>
struct resource_slots {
    std::vector<T> slots{1};
    std::vector<UINT> free;

    UINT add(T value) {
        if (free.empty()) {
            slots.push_back(std::move(value));
            return static_cast<UINT>(slots.size() - 1);
        }
        const UINT id = free.back();
        free.pop_back();
        slots[id] = std::move(value);
        return id;
    }

    T& operator[](UINT id) { return slots[id]; }

    void erase(UINT id) {
        slots[id] = T{};
        free.push_back(id);
    }

    void reset(UINT keep = 1) {
        slots.resize(keep);
        free.clear();
    }
};

struct stream {
    ComPtr<ID3D11Buffer> buffer;
    UINT capacity = 0;
};

D3D11_TEXTURE2D_DESC texture_desc(UINT width, UINT height, UINT bind) {
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = rgba8;
    desc.BindFlags = bind;
    return desc;
}
} // namespace

struct d3d11_backend::impl {
    renderer& r;
    system_module runtime{L"d3d11.dll"};
    system_module compiler{L"d3dcompiler_47.dll"};
    shader_cache cache{compiler};
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<IDXGISwapChain2> chain;
    UINT flags = 0;
    HANDLE ready = nullptr;
    ComPtr<ID3D11Texture2D> back;
    ComPtr<ID3D11RenderTargetView> output, scene;
    ComPtr<ID3D11ShaderResourceView> scene_view;
    int width = 0, height = 0;
    vertex_stage quad, positions, bounds, region_xy, region_bounds, screen;
    ComPtr<ID3D11PixelShader> sample, material, array_material;
    ComPtr<ID3D11SamplerState> nearest, linear;
    ComPtr<ID3D11RasterizerState> raster;
    std::array<ComPtr<ID3D11BlendState>, blend_state_count> blends;
    static constexpr UINT fan_offset = batch_buffer_capacity / 4 * 6;
    ComPtr<ID3D11Buffer> indices, uniform;
    stream vertices, instances, sorted_indices;
    struct image {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11ShaderResourceView> view;
        bool linear = false;
    };
    resource_slots<image> textures;
    std::unordered_map<UINT, ComPtr<ID3D11Buffer>> regions;
    resource_slots<ComPtr<ID3D11PixelShader>> shaders;
    UINT blue_texture = 0;
    UINT next_region = 1;
    constants data{};
    bool drawable = false;
    bool started = false;
    space::rect frame_viewport{};
    double output_width = 0, output_height = 0;

    struct light_target {
        ComPtr<ID3D11RenderTargetView> rtv;
        ComPtr<ID3D11ShaderResourceView> srv;
    };
    struct light_program {
        vertex_stage vertex;
        ComPtr<ID3D11PixelShader> pixel;
    };
    struct light_resources {
        light_target mask, band, map;
        stream instances;
        vertex_stage occluder;
        ComPtr<ID3D11PixelShader> transmission, coverage, composite;
        ComPtr<ID3D11BlendState> additive;
        light_program program;
        std::vector<light_program> retired;
    } lighting;
    void begin_light_target(light_target& target, renderer::render_target& size, bool hdr);
    void draw_band(std::int64_t from, std::int64_t to);
    void draw_lights(bool self_only);
    void init_lighting();
    bool diagnose = SDL_getenv("WAG_D3D11_QPC") != nullptr;
    bool readback = SDL_getenv("WAG_D3D11_READBACK") != nullptr;
    unsigned captures = 0;
    timings frame{};
    std::vector<timings> samples;

    explicit impl(renderer& owner) : r(owner) {}
    // 设备移除后不能再使用旧交换链。先解除上下文引用，再进入引擎致命错误边界。
    void check(HRESULT hr, const char* operation) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            char message[192];
            const HRESULT reason = device ? device->GetDeviceRemovedReason() : hr;
            std::snprintf(message, sizeof(message), "D3D11 %s: %s (0x%08lX), reason=0x%08lX",
                operation, hr == DXGI_ERROR_DEVICE_REMOVED ? "DXGI_ERROR_DEVICE_REMOVED" :
                "DXGI_ERROR_DEVICE_RESET", static_cast<unsigned long>(hr), static_cast<unsigned long>(reason));
            r.d3d_.reset();
            fail_internal(message);
        }
        draw::check(hr, operation);
    }
    ~impl() {
        if (context) context->ClearState();
        if (ready) CloseHandle(ready);
        if (diagnose) {
            std::ofstream file("d3d11-qpc.csv");
            file << "start,waitable_wait,map_upload,draw_submit,present\n";
            for (const auto& t : samples)
                file << t.start << ',' << t.wait << ',' << t.upload << ',' << t.submit
                     << ',' << t.present << '\n';
            if (!file.flush()) log::warn("D3D11", "QPC 写入失败");
        }
    }

    void swap() {
        const UINT present_flags = flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING
            ? DXGI_PRESENT_ALLOW_TEARING : 0;
        check(chain->Present(0, present_flags), "Present");
    }

    UINT make_image(D3D11_TEXTURE2D_DESC desc, const D3D11_SUBRESOURCE_DATA* init,
                    bool filtered, char (&error)[4096]) {
        image result;
        auto hr = device->CreateTexture2D(&desc, init, &result.texture);
        if (SUCCEEDED(hr))
            hr = device->CreateShaderResourceView(result.texture.Get(), nullptr, &result.view);
        if (FAILED(hr)) {
            if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
                check(hr, "create image");
            std::snprintf(error, sizeof(error), "texture HRESULT 0x%08lX", static_cast<unsigned long>(hr));
            return 0;
        }
        result.linear = filtered;
        return textures.add(std::move(result));
    }
    void initialize(HWND window, std::string_view mode) {
        auto create = runtime.function<decltype(&D3D11CreateDevice)>("D3D11CreateDevice");
        const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
        check(create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &level, 1,
                     D3D11_SDK_VERSION, &device, nullptr, &context), "CreateDevice FL11_0");
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IDXGIAdapter> adapter;
        ComPtr<IDXGIFactory4> factory;
        check(device.As(&dxgi), "IDXGIDevice");
        check(dxgi->GetAdapter(&adapter), "GetAdapter");
        check(adapter->GetParent(IID_PPV_ARGS(&factory)), "IDXGIFactory4");
        const bool waitable = mode != "immediate";
        ComPtr<IDXGIFactory5> features;
        BOOL tearing = FALSE;
        if (waitable && SUCCEEDED(factory.As(&features))) {
            check(features->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING,
                                                &tearing, sizeof(tearing)), "CheckFeatureSupport");
        }
        if (tearing) flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        if (waitable) flags |= DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
        DXGI_SWAP_CHAIN_DESC1 desc{};
        desc.Format = rgba8;
        desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        // 窗口合成时 Flip 的周期性长等待会落在 Present 或等待对象上。
        // immediate 走 blt，等待链为在途帧之外留一块可写缓冲。
        const UINT latency = mode == "wait2" ? 2u : 1u;
        desc.BufferCount = waitable ? latency + 1 : 1;
        desc.SampleDesc.Count = 1;
        desc.SwapEffect = waitable ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
        desc.Flags = flags;
        ComPtr<IDXGISwapChain1> base;
        check(factory->CreateSwapChainForHwnd(device.Get(), window, &desc, nullptr, nullptr,
                                               &base), "CreateSwapChainForHwnd");
        check(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER), "MakeWindowAssociation");
        check(base.As(&chain), "IDXGISwapChain2");
        if (waitable) {
            check(chain->SetMaximumFrameLatency(latency), "SetMaximumFrameLatency");
            ready = chain->GetFrameLatencyWaitableObject();
            if (!ready) fail_internal("D3D11 GetFrameLatencyWaitableObject failed");
        }
        log::record("D3D11", waitable ? "FL11_0 FLIP_DISCARD" : "FL11_0 DISCARD",
                    std::string(mode) +
                    (tearing ? " tearing=1" : " tearing=0"));
        if (diagnose) samples.reserve(16384);
        init_pipeline();
    }

    template<class Create>
    void builtin(const char* entry, const char* profile, Create create) {
        ComPtr<ID3DBlob> errors;
        auto hr = cache.build(pipeline, "d3d11_backend", entry, profile, errors, create);
        if (FAILED(hr) && errors) fail_internal(static_cast<const char*>(errors->GetBufferPointer()));
        check(hr, entry);
    }

    void init_vertex(vertex_stage& stage, const char* entry,
                     const D3D11_INPUT_ELEMENT_DESC* layout = nullptr, UINT count = 0) {
        builtin(entry, "vs_5_0", [&](std::string_view code) {
            auto hr = device->CreateVertexShader(code.data(), code.size(), nullptr, &stage.shader);
            if (SUCCEEDED(hr) && count)
                hr = device->CreateInputLayout(layout, count, code.data(), code.size(), &stage.layout);
            return hr;
        });
    }

    void pixel_shader(const char* entry, ComPtr<ID3D11PixelShader>& ps) {
        builtin(entry, "ps_5_0", [&](std::string_view code) {
            return device->CreatePixelShader(code.data(), code.size(), nullptr, &ps);
        });
    }

    void init_pipeline() {
        const D3D11_INPUT_ELEMENT_DESC attrs[] = {
            {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, offsetof(vertex,x), D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, offsetof(vertex,u), D3D11_INPUT_PER_VERTEX_DATA, 0},
            {"COLOR", 0, rgba8, 0, offsetof(vertex,color), D3D11_INPUT_PER_VERTEX_DATA, 0}
        };
        init_vertex(quad, "quad", attrs, 3);
        init_vertex(screen, "screen");
        pixel_shader("sample_color", sample);
        D3D11_RASTERIZER_DESC rs{};
        rs.FillMode = D3D11_FILL_SOLID;
        rs.CullMode = D3D11_CULL_NONE;
        rs.DepthClipEnable = TRUE;
        check(device->CreateRasterizerState(&rs, &raster), "CreateRasterizerState");
        context->RSSetState(raster.Get());
        D3D11_BLEND_DESC blend{};
        auto& rt = blend.RenderTarget[0];
        rt.BlendEnable = TRUE;
        rt.SrcBlendAlpha = D3D11_BLEND_ONE;
        rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        struct factors { D3D11_BLEND src, dst; D3D11_BLEND_OP op; };
        constexpr factors rgb[] = {
            {D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD},
            {D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD},
            {D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD},
            {D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_REV_SUBTRACT},
            {D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_REV_SUBTRACT},
            {D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_SUBTRACT},
            {D3D11_BLEND_ZERO, D3D11_BLEND_SRC_COLOR, D3D11_BLEND_OP_ADD},
            {D3D11_BLEND_DEST_COLOR, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD}
        };
        static_assert(std::size(rgb) == blend_state_count);
        for (std::size_t i = 0; i < blends.size(); ++i) {
            rt.SrcBlend = rgb[i].src;
            rt.DestBlend = rgb[i].dst;
            rt.BlendOp = rgb[i].op;
            check(device->CreateBlendState(&blend, &blends[i]), "CreateBlendState");
        }
        D3D11_SAMPLER_DESC sampler{};
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
        sampler.MaxAnisotropy = 1;
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        check(device->CreateSamplerState(&sampler, &nearest), "nearest");
        sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        check(device->CreateSamplerState(&sampler, &linear), "linear");

        std::array<UINT16, fan_offset + (shape_vertex_limit - 2) * 3> pattern{};
        for (UINT16 i = 0; i < shape_vertex_limit - 2; ++i) {
            pattern[fan_offset + 3*i + 1] = i + 1;
            pattern[fan_offset + 3*i + 2] = i + 2;
        }
        for (UINT i = 0; i < batch_buffer_capacity / 4; ++i) {
            constexpr UINT offset[] = {0,1,2,0,2,3};
            for (UINT j = 0; j < 6; ++j) pattern[i*6+j] = static_cast<UINT16>(i*4 + offset[j]);
        }
        D3D11_BUFFER_DESC desc{};
        desc.ByteWidth = sizeof(pattern);
        desc.Usage = D3D11_USAGE_IMMUTABLE;
        desc.BindFlags = D3D11_BIND_INDEX_BUFFER;
        D3D11_SUBRESOURCE_DATA init{pattern.data(), 0, 0};
        check(device->CreateBuffer(&desc, &init, &indices), "quad indices");
        context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R16_UINT, 0);
        desc.ByteWidth = sizeof(constants);
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        check(device->CreateBuffer(&desc, nullptr, &uniform), "constants");
        context->VSSetConstantBuffers(0, 1, uniform.GetAddressOf());
        context->PSSetConstantBuffers(0, 1, uniform.GetAddressOf());
    }

    void resize_output(int w, int h) {
        if (w != r.output_w_ || h != r.output_h_ || !output) {
            context->OMSetRenderTargets(0, nullptr, nullptr);
            output.Reset();
            back.Reset();
            check(chain->ResizeBuffers(0, w, h, rgba8, flags), "ResizeBuffers");
            check(chain->GetBuffer(0, IID_PPV_ARGS(&back)), "GetBuffer");
            check(device->CreateRenderTargetView(back.Get(), nullptr, &output), "output RTV");
            r.output_w_ = w;
            r.output_h_ = h;
        }
    }
    void targets(int w, int h) {
        resize_output(w, h);
        r.fb_w_ = r.scene_w_ > 0 ? r.scene_w_ : w;
        r.fb_h_ = r.scene_h_ > 0 ? r.scene_h_ : h;
        if (width == r.fb_w_ && height == r.fb_h_) return;
        r.scene_target_.w = width = r.fb_w_;
        r.scene_target_.h = height = r.fb_h_;
        auto desc = texture_desc(width, height, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        ComPtr<ID3D11Texture2D> texture;
        check(device->CreateTexture2D(&desc, nullptr, &texture), "scene RGBA8");
        check(device->CreateRenderTargetView(texture.Get(), nullptr, &scene), "scene RTV");
        check(device->CreateShaderResourceView(texture.Get(), nullptr, &scene_view), "scene SRV");
    }

    void viewport(int x, int y, int w, int h) {
        D3D11_VIEWPORT vp{float(x), float(y), float(w), float(h), 0, 1};
        context->RSSetViewports(1, &vp);
    }

    void bind(const vertex_stage& stage, D3D11_PRIMITIVE_TOPOLOGY topology) {
        context->IASetInputLayout(stage.layout.Get());
        context->VSSetShader(stage.shader.Get(), nullptr, 0);
        context->IASetPrimitiveTopology(topology);
    }

    void blit(ID3D11ShaderResourceView* view, ID3D11SamplerState* sampler) {
        bind(screen, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        context->OMSetBlendState(nullptr, nullptr, ~0u);
        context->PSSetSamplers(0, 1, &sampler);
        context->PSSetShaderResources(0, 1, &view);
        context->PSSetShader(sample.Get(), nullptr, 0);
        context->Draw(4, 0);
    }

    void* map(stream& dst, std::size_t bytes, UINT bind_flags = D3D11_BIND_VERTEX_BUFFER) {
        if (bytes > UINT_MAX) fail_internal("D3D11 vertex buffer exceeds UINT_MAX");
        if (bytes > dst.capacity) {
            D3D11_BUFFER_DESC desc{};
            desc.Usage = D3D11_USAGE_DYNAMIC;
            desc.BindFlags = bind_flags;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            desc.ByteWidth = static_cast<UINT>(bytes);
            check(device->CreateBuffer(&desc, nullptr, &dst.buffer), "dynamic buffer");
            dst.capacity = desc.ByteWidth;
        }
        D3D11_MAPPED_SUBRESOURCE mapped;
        check(context->Map(dst.buffer.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped), "Map");
        return mapped.pData;
    }

    void upload() {
        if (!r.frame_vertices_.empty()) {
            const auto bytes = r.frame_vertices_.size() * sizeof(vertex);
            std::memcpy(map(vertices, bytes), r.frame_vertices_.data(), bytes);
            context->Unmap(vertices.buffer.Get(), 0);
        }
        if (!r.instance_floats_) return;
        auto* dest = static_cast<float*>(map(instances, r.instance_floats_ * sizeof(float)));
        std::size_t offset = 0;
        for (auto& batch : r.instance_batches_) {
            const auto size = std::size_t(batch.count) * (batch.pixel_bounds ? 4 : 2);
            // bank 直接写入映射区。只有非 bank 批占用 CPU 侧 instance_stream_。
            const float* src = batch.positions.get();
            if (!src) {
                src = r.instance_stream_.data() + offset;
                offset += size;
            }
            std::memcpy(dest + batch.stream_begin, src, size * sizeof(float));
            batch.positions.reset();
        }
        context->Unmap(instances.buffer.Get(), 0);
    }

    // 每段独立跟踪。光通道、回画和呈现都能在两段之间改写上下文。
    struct draw_bindings {
        ID3D11DeviceContext* context;
        const vertex_stage* stage = nullptr;
        ID3D11Buffer* buffer = nullptr;
        UINT stride = 0, offset = 0;
        ID3D11PixelShader* pixel = nullptr;
        ID3D11ShaderResourceView* views[2]{};

        void vertex_input(const vertex_stage& next, D3D11_PRIMITIVE_TOPOLOGY topology,
                          ID3D11Buffer* vb, UINT bytes, UINT start = 0) {
            if (stage != &next) {
                stage = &next;
                context->IASetInputLayout(next.layout.Get());
                context->VSSetShader(next.shader.Get(), nullptr, 0);
                context->IASetPrimitiveTopology(topology);
            }
            if (buffer != vb || stride != bytes || offset != start) {
                buffer = vb;
                stride = bytes;
                offset = start;
                context->IASetVertexBuffers(0, 1, &buffer, &stride, &offset);
            }
        }

        void shader(ID3D11PixelShader* next) {
            if (pixel == next) return;
            pixel = next;
            context->PSSetShader(pixel, nullptr, 0);
        }

        void texture(UINT slot, const image* tex) {
            if (!tex || views[slot] == tex->view.Get()) return;
            views[slot] = tex->view.Get();
            context->PSSetShaderResources(slot, 1, &views[slot]);
        }
    };

    vertex_stage& instance_stage(bool box, bool region) {
        auto& stage = region ? (box ? region_bounds : region_xy) : (box ? bounds : positions);
        if (!stage.shader) {
            const D3D11_INPUT_ELEMENT_DESC attrs[] = {
                {"INSTANCE", 0, box ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32G32_FLOAT,
                 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
                {"REGION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1}
            };
            const char* entry = region ? (box ? "region_bounds" : "region_xy") : (box ? "bounds" : "positions");
            init_vertex(stage, entry, attrs, region ? 2 : 1);
        }
        return stage;
    }

    void draw_instances(const renderer::instance_batch& batch, bool mask, draw_bindings& bound) {
        const auto& m = batch.world_to_pixel;
        data.world = {m[0], m[4], m[6], m[7]};
        data.rect = batch.rect;
        data.inv_w = batch.uv_end[0];
        data.inv_h = batch.uv_end[1];
        context->UpdateSubresource(uniform.Get(), 0, nullptr, &data, 0, 0);
        if (batch.region_buffer) {
            const UINT bytes = 4 * sizeof(float), start = 0;
            context->IASetVertexBuffers(1, 1, regions.at(batch.region_buffer).GetAddressOf(), &bytes, &start);
        }
        const UINT stride = batch.pixel_bounds ? 16 : 8;
        const UINT offset = static_cast<UINT>(batch.stream_begin * sizeof(float));
        bound.vertex_input(instance_stage(batch.pixel_bounds, batch.region_buffer != 0),
                           D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, instances.buffer.Get(), stride, offset);
        bound.shader(mask ? lighting.coverage.Get() : sample.Get());
        context->DrawInstanced(4, batch.count, 0, 0);
        if (!mask) r.stat_vertices_ += 4ull * batch.count;
    }

    void start(const space::rect& viewport_rect, double output_w, double output_h) {
        if (started) return;
        started = true;
        const int target_w = static_cast<int>(output_w + .5);
        const int target_h = static_cast<int>(output_h + .5);
        drawable = target_w > 0 && target_h > 0;
        if (!drawable) return;
        targets(target_w, target_h);
        const auto box = space::framebuffer_box_for(viewport_rect, width, height);
        const int x = std::max(0, box.x), y = std::max(0, box.y);
        const int w = std::min(width, box.x + box.w) - x;
        const int h = std::min(height, box.y + box.h) - y;
        context->OMSetRenderTargets(1, scene.GetAddressOf(), nullptr);
        data.box = {float(x), float(y), float(w), float(h)};
        if (w <= 0 || h <= 0) {
            context->ClearRenderTargetView(scene.Get(), black);
            return;
        }
        viewport(x, y, w, h);
        if (w == width && h == height) {
            context->ClearRenderTargetView(scene.Get(), blue);
        } else {
            context->ClearRenderTargetView(scene.Get(), black);
            blit(textures[blue_texture].view.Get(), nearest.Get());
        }
        data.time = static_cast<float>(r.logic_time());
        data.width = float(width);
        data.height = float(height);
        data.ndc_x = {float(2.0/w), 0, 0, 0};
        data.ndc_y = {0, float(-2.0/h), 0, 0};
        data.ndc_offset = {float(-2.0*x/w-1), float(2.0*(height-y)/h-1), 1, 0};
    }

    using kind = renderer::geometry_kind;
    static bool is_quad(const renderer::draw_item& item) {
        return item.topology == kind::quads || (item.topology == kind::fan && item.vertex_count == 4);
    }

    void draw_geometry(const renderer::draw_item& item, std::size_t first, std::size_t count) {
        const auto begin = static_cast<INT>(first);
        if (item.topology == kind::triangles) {
            context->Draw(static_cast<UINT>(count), begin);
        } else if (is_quad(item)) {
            context->DrawIndexed(static_cast<UINT>(count / 4 * 6), 0, begin);
        } else {
            context->DrawIndexed(static_cast<UINT>(item.index_count()), fan_offset, begin);
        }
    }

    // 排序打散了顶点顺序，或一个材质内有不同大小的扇形时，只重排索引。
    void draw_sorted(std::size_t first, std::size_t end, std::size_t count) {
        auto* indices_out = static_cast<UINT*>(map(sorted_indices, count * 3 * sizeof(UINT),
                                                   D3D11_BIND_INDEX_BUFFER));
        UINT n = 0;
        for (auto i = first; i < end; ++i) {
            const auto& item = r.draw_items_[i];
            const auto step = item.topology == kind::quads ? 4u : item.vertex_count;
            for (UINT j = 0; j < item.total_vertices(); j += step) {
                const UINT base = static_cast<UINT>(item.vertex_begin) + j;
                for (UINT k = 1; k + 1 < step; ++k) {
                    indices_out[n++] = base;
                    indices_out[n++] = base + k;
                    indices_out[n++] = base + k + 1;
                }
            }
        }
        context->Unmap(sorted_indices.buffer.Get(), 0);
        context->IASetIndexBuffer(sorted_indices.buffer.Get(), DXGI_FORMAT_R32_UINT, 0);
        context->DrawIndexed(n, 0, 0);
        context->IASetIndexBuffer(indices.Get(), DXGI_FORMAT_R16_UINT, 0);
    }

    void draw(bool restore_scene) {
        const int x = int(data.box[0]), y = int(data.box[1]);
        const int w = int(data.box[2]), h = int(data.box[3]);
        if (w <= 0 || h <= 0 || r.draw_items_.empty()) return;
        if (restore_scene) context->OMSetRenderTargets(1, scene.GetAddressOf(), nullptr);
        if (restore_scene || w != width || h != height) viewport(x, y, w, h);
        draw_bindings bound{context.Get()};
        if (!r.draw_items_sorted_)
            std::stable_sort(r.draw_items_.begin(), r.draw_items_.end(), renderer::draw_item_less);

        const auto& items = r.draw_items_;
        const bool inset = w != width || h != height;
        bool full = false, regular = false;
        int blend = -1;
        ID3D11SamplerState* sampler = nullptr;
        for (std::size_t i = 0; i < items.size();) {
            const auto first = i;
            const auto& item = items[i++];
            if (blend != static_cast<int>(item.blend)) {
                blend = static_cast<int>(item.blend);
                context->OMSetBlendState(blends[blend].Get(), nullptr, ~0u);
            }
            const auto& tex = textures[item.tex];
            auto* filter = tex.linear ? linear.Get() : nearest.Get();
            if (sampler != filter) {
                sampler = filter;
                context->PSSetSamplers(0, 1, &sampler);
            }
            const bool custom = item.shader_program != 0;
            const auto& fog = r.item_fog_(item);
            auto count = item.total_vertices();
            bool sorted = false;
            const image* views[2]{};
            views[item.array_texture] = &tex;
            // 与 GL 的双纹理批一致，2D 和数组各占一个槽。数组页只用最近点采样。
            while (item.topology != kind::instances && i < items.size()) {
                const auto& next = items[i];
                if (next.topology == kind::instances || next.stage != item.stage ||
                    next.blend != item.blend || next.alpha != item.alpha || next.vcolor != item.vcolor ||
                    next.shader_program != item.shader_program || r.item_fog_(next) != fog ||
                    (custom && (next.inv_size[0] != item.inv_size[0] ||
                                next.inv_size[1] != item.inv_size[1] ||
                                r.item_params_(next) != r.item_params_(item)))) break;
                const bool contiguous = next.vertex_begin == item.vertex_begin + count;
                const bool quads = is_quad(item) && is_quad(next);
                const bool triangles = item.topology == kind::triangles;
                if (triangles != (next.topology == kind::triangles) || (triangles && !contiguous)) break;
                if (count + next.total_vertices() > batch_buffer_capacity &&
                    (sorted || !quads || !contiguous)) break;
                auto& slot = views[next.array_texture];
                const auto& texture = textures[next.tex];
                if ((slot && slot != &texture) || texture.linear != tex.linear) break;
                slot = &texture;
                sorted |= !contiguous || (!triangles && !quads);
                count += next.total_vertices();
                ++i;
            }
            bound.texture(0, views[0]);
            bound.texture(1, views[1]);
            if (inset && full != custom) {
                full = custom;
                if (full) viewport(0, 0, width, height);
                else viewport(x, y, w, h);
            }
            ++r.stat_flushes_;
            ++r.stat_submissions_;
            if (item.topology == kind::instances) {
                draw_instances(r.instance_batches_[item.vertex_begin], false, bound);
                regular = false;
                continue;
            }

            const bool simple = !custom && !views[1] && !fog.enabled &&
                item.vcolor == vertex_color_mode::mul && item.alpha == tex_alpha::normal;
            if (!regular || !simple) {
                bound.vertex_input(quad, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST,
                                   vertices.buffer.Get(), sizeof(vertex));
                data.inv_w = custom ? item.inv_size[0] : 1;
                data.inv_h = custom ? item.inv_size[1] : 1;
                auto* ps = sample.Get();
                if (custom) {
                    data.tex_width = data.inv_w > 0 ? 1 / data.inv_w : 1;
                    data.tex_height = data.inv_h > 0 ? 1 / data.inv_h : 1;
                    data.params = r.item_params_(item);
                    ps = shaders[item.shader_program].Get();
                } else if (!simple) {
                    data.mode = static_cast<UINT>(item.vcolor);
                    data.replace = item.alpha == tex_alpha::replace;
                    data.fog = {fog.color[0], fog.color[1], fog.color[2],
                                fog.enabled ? float(fog.strength) : 0};
                    data.near_z = float(fog.near_z);
                    data.far_z = float(fog.far_z);
                    auto& program = views[1] ? array_material : material;
                    if (!program) pixel_shader(views[1] ? "array_material" : "material", program);
                    ps = program.Get();
                }
                context->UpdateSubresource(uniform.Get(), 0, nullptr, &data, 0, 0);
                bound.shader(ps);
                regular = simple;
            }

            r.stat_vertices_ += count;
            if (sorted) {
                draw_sorted(first, i, count);
            } else {
                auto begin = item.vertex_begin;
                while (count > batch_buffer_capacity) {
                    draw_geometry(item, begin, batch_buffer_capacity);
                    begin += batch_buffer_capacity;
                    count -= batch_buffer_capacity;
                    ++r.stat_flushes_;
                    ++r.stat_submissions_;
                }
                draw_geometry(item, begin, count);
            }
        }
    }
    void emit_segment(bool self_only, std::int64_t from, std::int64_t to) {
        if (!drawable) {
            r.light_clear();
            return;
        }
        const auto start = diagnose ? counter() : 0;
        upload();
        const auto uploaded = diagnose ? counter() : 0;
        if (self_only) draw_band(from, to);
        draw(self_only);
        if (!r.lights_.empty()) draw_lights(self_only);
        if (diagnose) {
            frame.upload += uploaded - start;
            frame.submit += counter() - uploaded;
        }
    }

    void clear_segment() {
        r.clear_draw_items_();
        r.frame_vertices_.clear();
        r.instance_batches_.clear();
        r.instance_stream_.clear();
        r.instance_floats_ = 0;
    }

    void finish() {
        clear_segment();
        started = false;
        lighting.retired.clear();
        if (!r.region_buffers_.empty()) {
            std::erase_if(r.region_buffers_, [&](renderer::region_buffer& entry) {
                if (std::exchange(entry.used, false)) return false;
                regions.erase(entry.vbo);
                return true;
            });
            ID3D11Buffer* empty = nullptr;
            const UINT zero = 0;
            context->IASetVertexBuffers(1, 1, &empty, &zero, &zero);
        }
        if (!r.pending_destroy_array_layers_.empty() || !r.pending_destroy_tex_.empty()) {
            for (auto [id, layer] : r.pending_destroy_array_layers_) {
                auto page = std::find_if(r.image_array_pages_.begin(), r.image_array_pages_.end(),
                    [id](const auto& p) { return p.texture == id; });
                if (page == r.image_array_pages_.end()) fail_internal("D3D11 数组页退役失配");
                if (!page->retired) page->free_layers.push_back(layer);
            }
            r.pending_destroy_array_layers_.clear();
            if (!r.image_array_pages_.empty()) {
                ID3D11ShaderResourceView* empty = nullptr;
                context->PSSetShaderResources(1, 1, &empty);
                std::erase_if(r.image_array_pages_, [&](const auto& page) {
                    if (page.retired) return true;
                    if (page.free_layers.size() != page.layer_capacity) return false;
                    textures.erase(page.texture);
                    return true;
                });
            }
            for (auto id : r.pending_destroy_tex_) textures.erase(id);
        }
        r.pending_destroy_tex_.clear();
        for (const auto& s : r.retired_shaders_) shaders.erase(s.program);
        r.retired_shaders_.clear();
        r.retired_shader_warned_ = false;
    }

    // 独立校验轮读取最终交换链输出，行序固定为自上而下。
    void capture() {
        auto desc = texture_desc(r.output_w_, r.output_h_, 0);
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        check(device->CreateTexture2D(&desc, nullptr, &staging), "readback texture");
        context->CopyResource(staging.Get(), back.Get());
        D3D11_MAPPED_SUBRESOURCE mapped;
        check(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "readback");
        std::ofstream file("capture-" + std::to_string(++captures) + ".rgba", std::ios::binary);
        for (UINT i = 0; i < desc.Height; ++i)
            file.write(static_cast<const char*>(mapped.pData) + i * mapped.RowPitch, desc.Width * 4);
        context->Unmap(staging.Get(), 0);
        if (!file.flush()) fail_internal("D3D11 readback write failed");
    }
};

#include "draw/light/d3d11.inl"

void renderer::init_d3d11(void* window, const char* mode) {
    d3d_ = std::make_unique<d3d11_backend>(*this, window, mode);
}

d3d11_backend::d3d11_backend(renderer& owner, void* window, std::string_view mode)
    : gpu_(std::make_unique<impl>(owner)) {
    auto props = SDL_GetWindowProperties(static_cast<SDL_Window*>(window));
    auto hwnd = static_cast<HWND>(SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (!hwnd) fail_internal(SDL_GetError());
    gpu_->initialize(hwnd, mode);
    char error[4096]{};
    const std::uint32_t white_pixel = 0xffffffffu, blue_pixel = 0xffff0000u;
    owner.white_texture_ = texture(1, 1, 4, &white_pixel, error);
    if (!owner.white_texture_) fail_internal(error);
    gpu_->textures[0] = gpu_->textures[owner.white_texture_];
    gpu_->blue_texture = texture(1, 1, 4, &blue_pixel, error);
    if (!gpu_->blue_texture) fail_internal(error);
}

d3d11_backend::~d3d11_backend() = default;

std::uint32_t d3d11_backend::texture(int w, int h, std::uint32_t pitch, const void* pixels,
                                 char (&error)[4096], bool linear) {
    auto desc = texture_desc(w, h, D3D11_BIND_SHADER_RESOURCE);
    D3D11_SUBRESOURCE_DATA init{pixels, pitch, 0};
    return gpu_->make_image(desc, &init, linear, error);
}

bool d3d11_backend::group_image(UINT slot, UINT tex, UINT pw, UINT ph,
                            UINT& array, int& layer, char (&error)[4096]) {
    auto& g = *gpu_;
    auto& r = g.r;
    auto& pages = r.image_array_pages_;
    auto page = std::find_if(pages.begin(), pages.end(), [&](const auto& p) {
        return !p.retired && p.width == pw && p.height == ph &&
               (!p.free_layers.empty() || p.layer_capacity < D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION);
    });
    // 第一张保留独立 2D 纹理。第二张到达后才为同尺寸组分配数组。
    std::vector<std::size_t> moving;
    for (std::size_t i = 0; i < r.images_.size(); ++i) {
        const auto& s = r.images_[i];
        if (i != slot && s.tex && s.array_eligible && !s.array_tex &&
            renderer::image_array_page_extent(s.width, s.height) == std::pair{pw, ph})
            moving.push_back(i);
    }
    if (page == pages.end() && moving.empty() && std::none_of(pages.begin(), pages.end(),
        [&](const auto& p) { return !p.retired && p.width == pw && p.height == ph; })) return true;

    renderer::image_array_page candidate;
    const bool allocate = page == pages.end() || page->free_layers.size() <= moving.size();
    const bool grow = allocate && page != pages.end() &&
        page->layer_capacity < D3D11_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
    if (allocate) {
        if (grow) {
            for (std::size_t i = 0; i < r.images_.size(); ++i)
                if (i != slot && r.images_[i].array_tex == page->texture) moving.push_back(i);
        }
        UINT capacity = grow ? page->layer_capacity * 2 : renderer::image_array_page_layers;
        while (capacity <= moving.size()) capacity *= 2;
        auto desc = texture_desc(pw, ph, D3D11_BIND_SHADER_RESOURCE);
        desc.ArraySize = capacity;
        candidate.texture = g.make_image(desc, nullptr, false, error);
        if (!candidate.texture) {
            g.textures.erase(tex);
            return false;
        }
        candidate.width = pw;
        candidate.height = ph;
        candidate.layer_capacity = capacity;
        candidate.free_layers.reserve(capacity);
        for (UINT i = capacity; i; --i) candidate.free_layers.push_back(i - 1);
    }
    auto& target = allocate ? candidate : *page;
    auto* destination = g.textures[target.texture].texture.Get();
    auto available = target.free_layers.size();
    const auto copy = [&](UINT id) {
        const UINT slice = target.free_layers[--available];
        auto* src = g.textures[id].texture.Get();
        D3D11_TEXTURE2D_DESC d;
        src->GetDesc(&d);
        g.context->CopySubresourceRegion(destination, slice, 0, 0, 0, src, 0, nullptr);
        // 方页只需沿短边复制最后一个纹素，保持边缘 clamp 语义。
        D3D11_BOX edge{d.Width - 1, 0, 0, d.Width, d.Height, 1};
        for (UINT x = d.Width; x < pw; ++x)
            g.context->CopySubresourceRegion(destination, slice, x, 0, 0, src, 0, &edge);
        edge = {0, d.Height - 1, 0, d.Width, d.Height, 1};
        for (UINT y = d.Height; y < ph; ++y)
            g.context->CopySubresourceRegion(destination, slice, 0, y, 0, src, 0, &edge);
        return slice;
    };
    for (auto i : moving) copy(r.images_[i].tex);
    const auto slice = copy(tex);
    g.check(g.device->GetDeviceRemovedReason(), "array copy");
    if (grow) {
        r.pending_destroy_tex_.push_back(page->texture);
        page->retired = true;
    }
    for (auto i : moving) {
        auto& s = r.images_[i];
        s.array_tex = target.texture;
        s.array_layer = static_cast<int>(target.free_layers.back());
        target.free_layers.pop_back();
        s.set_array_extent(pw, ph);
    }
    target.free_layers.pop_back();
    array = target.texture;
    layer = static_cast<int>(slice);
    if (allocate) pages.push_back(std::move(candidate));
    return true;
}

bool d3d11_backend::update(std::uint64_t handle, int x, int y, int w, int h,
                       const unsigned char* pixels) {
    auto& g = *gpu_;
    auto& r = g.r;
    UINT id;
    double tw, th;
    if (!pixels || w <= 0 || h <= 0 || !r.image_texture_(handle, id, tw, th) ||
        x < 0 || y < 0 || x > tw - w || y > th - h) return false;
    auto& slot = r.images_[handle & 0x1FFFFFu];
    const bool copy = r.queued_image_overlaps_(handle, x, y, w, h);
    if (copy) {
        char error[4096]{};
        auto desc = texture_desc(slot.width, slot.height, D3D11_BIND_SHADER_RESOURCE);
        id = g.make_image(desc, nullptr, g.textures[id].linear, error);
        if (!id) {
            log::warn("D3D11", error);
            return false;
        }
        g.context->CopyResource(g.textures[id].texture.Get(), g.textures[slot.tex].texture.Get());
    }
    const D3D11_BOX box{UINT(x), UINT(y), 0, UINT(x+w), UINT(y+h), 1};
    g.context->UpdateSubresource(g.textures[id].texture.Get(), 0, &box, pixels, UINT(w)*4, 0);
    g.check(g.device->GetDeviceRemovedReason(), "update image");
    if (copy) {
        r.pending_destroy_tex_.push_back(slot.tex);
        slot.tex = id;
        auto& reads = r.queued_image_reads_.at(handle);
        reads.indexed_items = r.draw_items_.size();
        reads.whole_page = false;
        reads.texels.clear();
    }
    if (slot.array_tex) {
        r.pending_destroy_array_layers_.push_back({slot.array_tex, UINT(slot.array_layer)});
        slot.array_tex = 0;
        slot.array_layer = -1;
    }
    r.invalidate_hot_images_();
    return true;
}

std::uint32_t d3d11_backend::regions(const void* data, std::size_t bytes) {
    auto& g = *gpu_;
    if (bytes > UINT_MAX) fail_internal("D3D11 instance UV buffer exceeds UINT_MAX");
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = static_cast<UINT>(bytes);
    desc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    D3D11_SUBRESOURCE_DATA init{data, 0, 0};
    const auto id = g.next_region++;
    g.check(g.device->CreateBuffer(&desc, &init, &g.regions[id]), "instance UV buffer");
    return id;
}

void d3d11_backend::capture_snapshot() {
    auto& g = *gpu_;
    auto& r = g.r;
    if (!g.drawable) return;
    auto id = r.staged_color_tex_;
    if (!id || r.staged_w_ != r.output_w_ || r.staged_h_ != r.output_h_) {
        char error[4096]{};
        auto desc = texture_desc(r.output_w_, r.output_h_, D3D11_BIND_SHADER_RESOURCE);
        id = g.make_image(desc, nullptr, false, error);
        if (!id) fail_internal(error);
    }
    g.context->CopyResource(g.textures[id].texture.Get(), g.back.Get());
    g.check(g.device->GetDeviceRemovedReason(), "capture snapshot");
    if (r.staged_color_tex_ && id != r.staged_color_tex_)
        g.textures.erase(r.staged_color_tex_);
    r.staged_color_tex_ = id;
    r.staged_w_ = r.output_w_;
    r.staged_h_ = r.output_h_;
    r.staged_valid_ = true;
}

std::uint32_t d3d11_backend::crop(int x, int y, int w, int h, char (&error)[4096]) {
    auto& g = *gpu_;
    auto desc = texture_desc(w, h, D3D11_BIND_SHADER_RESOURCE);
    const auto id = g.make_image(desc, nullptr, true, error);
    if (!id) return 0;
    const D3D11_BOX box{UINT(x), UINT(y), 0, UINT(x+w), UINT(y+h), 1};
    auto* src = g.textures[g.r.staged_color_tex_].texture.Get();
    g.context->CopySubresourceRegion(g.textures[id].texture.Get(), 0, 0, 0, 0, src, 0, &box);
    g.check(g.device->GetDeviceRemovedReason(), "crop snapshot");
    return id;
}

void d3d11_backend::redraw(int w, int h, bool restore) {
    if (w <= 0 || h <= 0) return;
    auto& g = *gpu_;
    auto& r = g.r;
    g.resize_output(w, h);
    g.context->ClearRenderTargetView(g.output.Get(), black);
    if (restore && r.staged_valid_) {
        const D3D11_BOX box{0, 0, 0, UINT(std::min(w, r.staged_w_)), UINT(std::min(h, r.staged_h_)), 1};
        auto* src = g.textures[r.staged_color_tex_].texture.Get();
        g.context->CopySubresourceRegion(g.back.Get(), 0, 0, 0, 0, src, 0, &box);
    }
    g.swap();
}

void d3d11_backend::reset() noexcept {
    auto& g = *gpu_;
    auto& r = g.r;
    ID3D11ShaderResourceView* empty[2]{};
    g.context->PSSetShaderResources(0, 2, empty);
    g.context->PSSetShader(nullptr, nullptr, 0);
    ID3D11Buffer* buffers[2]{};
    const UINT zeros[2]{};
    g.context->IASetVertexBuffers(0, 2, buffers, zeros, zeros);
    g.context->VSSetShader(nullptr, nullptr, 0);
    g.context->IASetInputLayout(nullptr);
    g.context->OMSetRenderTargets(0, nullptr, nullptr);
    g.context->OMSetBlendState(nullptr, nullptr, ~0u);
    g.lighting = {};
    g.started = false;
    r.light_map_ = r.occluder_mask_ = r.band_mask_ = {};
    r.band_mask_active_ = false;
    r.occluder_pools_.clear();
    r.occluder_pool_ids_.clear();
    r.bands_.clear();
    r.selected_lights_.clear();
    r.frame_lights_.clear();
    r.light_space_ = {-960, -540, 1920, 1080};
    r.light_space_explicit_ = r.light_space_initialized_ = false;
    r.exposure_ = 1;
    r.warned_light_count_ = r.warned_fill_ = r.warned_commits_ = false;
    r.frame_lights_max_ = r.frame_commits_ = 0;
    r.frame_fill_px_ = 0;
    r.frame_light_cpu_ms_ = r.frame_light_mask_ms_ = r.frame_light_composite_ms_ = 0;
    r.new_over_lights_ = r.new_over_fill_ = r.new_over_commits_ = false;
    r.last_light_stats_ = {};
    g.vertices = {};
    g.instances = {};
    g.sorted_indices = {};
    g.regions.clear();
    g.shaders.reset();
    g.textures.reset(g.blue_texture + 1); // 保留白纹理、蓝纹理及 0 号白纹理别名。
    r.region_buffers_.clear();
    r.retired_shaders_.clear();
    r.retired_shader_warned_ = r.shader_watermark_hit_ = false;
    for (auto& shader : r.shaders_) {
        const auto next = shader.gen + (shader.program != 0);
        shader = {};
        shader.gen = next;
    }
    r.pending_destroy_tex_.clear();
    r.pending_destroy_array_layers_.clear();
    r.image_array_pages_.clear();
    r.image_by_name_.clear();
    r.image_free_.clear();
    for (auto i = r.images_.size(); i > 0; --i) {
        auto& slot = r.images_[i-1];
        const auto next = slot.gen + (slot.tex != 0);
        slot = {};
        slot.gen = next;
        r.image_free_.push_back(static_cast<UINT>(i-1));
    }
    r.invalidate_hot_images_();
    r.image_watermark_hit_ = false;
    r.staged_color_tex_ = r.frozen_color_tex_ = 0;
    r.staged_valid_ = r.frozen_valid_ = r.snapshot_requested_ = false;
    r.staged_w_ = r.staged_h_ = r.frozen_w_ = r.frozen_h_ = 0;
    r.time_frame_offset_ = 0;
    g.data = {};
    g.drawable = false;
}

std::uint32_t d3d11_backend::shader(const char* path, const void* bytes, std::size_t size,
                                 char (&error)[4096]) {
    if (!std::string_view(path).ends_with(".hlsl")) {
        std::snprintf(error, sizeof(error), "D3D11 requires .hlsl (ps_5_0), GLSL is unsupported: %s", path);
        return 0;
    }
    auto& g = *gpu_;
    ComPtr<ID3DBlob> messages;
    ComPtr<ID3D11PixelShader> ps;
    auto hr = g.cache.build({static_cast<const char*>(bytes), size}, path, "main", "ps_5_0",
                            messages, [&](std::string_view code) {
        return g.device->CreatePixelShader(code.data(), code.size(), nullptr, &ps);
    });
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            g.check(hr, "CreatePixelShader");
        std::snprintf(error, sizeof(error), "ps_5_0 HRESULT 0x%08lX %s", static_cast<unsigned long>(hr),
                      messages ? static_cast<const char*>(messages->GetBufferPointer()) : "");
        return 0;
    }
    return g.shaders.add(std::move(ps));
}

void d3d11_backend::wait() {
    auto& g = *gpu_;
    if (g.diagnose) g.frame = {counter(), 0, 0, 0, 0};
    if (g.ready) {
        if (WaitForSingleObject(g.ready, INFINITE) == WAIT_FAILED)
            g.check(HRESULT_FROM_WIN32(GetLastError()), "frame latency wait");
        if (g.diagnose) g.frame.wait = counter() - g.frame.start;
    }
}

void d3d11_backend::render(const space::rect& viewport, double width, double height) {
    auto& g = *gpu_;
    g.start(viewport, width, height);
    g.emit_segment(false, 0, 0);
    g.finish();
}

void d3d11_backend::present() {
    auto& g = *gpu_;
    auto& r = g.r;
    const auto start = g.diagnose ? counter() : 0;
    if (!g.drawable) return;
    const auto fit = space::fit_into(g.width, g.height, r.output_w_, r.output_h_,
                                     r.present_mode_ == present_mode::stretch);
    r.present_box_ = {fit.x, fit.y, fit.w, fit.h};
    int x = int(fit.x + .5), y = int(fit.y + .5), w = int(fit.w + .5), h = int(fit.h + .5);
    g.context->OMSetRenderTargets(1, g.output.GetAddressOf(), nullptr);
    if (w != r.output_w_ || h != r.output_h_) g.context->ClearRenderTargetView(g.output.Get(), black);
    g.viewport(x, r.output_h_-y-h, w, h);
    g.blit(g.scene_view.Get(), r.present_filter_ == present_filter::nearest
                                   ? g.nearest.Get() : g.linear.Get());
    ID3D11ShaderResourceView* unbound = nullptr;
    g.context->PSSetShaderResources(0, 1, &unbound);
    if (r.snapshot_requested()) {
        capture_snapshot();
        if (g.readback) g.capture();
        r.clear_snapshot_request();
    }
    const auto submitted = g.diagnose ? counter() : 0;
    g.swap();
    if (g.diagnose) {
        g.frame.present = counter() - submitted;
        g.frame.submit += submitted - start;
        g.samples.push_back(g.frame);
    }
}

} // namespace wag::draw
