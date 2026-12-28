// D3D11 分别创建两个阶段，不会在创建时检查阶段间的寄存器和语义。
static bool light_stages_match(const system_module& compiler, ID3DBlob* vs, ID3DBlob* ps) {
    const auto reflect = compiler.function<decltype(&D3DReflect)>("D3DReflect");
    ComPtr<ID3D11ShaderReflection> vertex, pixel;
    D3D11_SHADER_DESC v{}, p{};
    if (FAILED(reflect(vs->GetBufferPointer(), vs->GetBufferSize(), IID_ID3D11ShaderReflection, &vertex)) ||
        FAILED(reflect(ps->GetBufferPointer(), ps->GetBufferSize(), IID_ID3D11ShaderReflection, &pixel)) ||
        FAILED(vertex->GetDesc(&v)) || FAILED(pixel->GetDesc(&p))) return false;

    D3D11_SIGNATURE_PARAMETER_DESC target{};
    if (FAILED(pixel->GetOutputParameterDesc(0, &target)) ||
        target.SystemValueType != D3D_NAME_TARGET || target.SemanticIndex != 0) return false;
    bool position = false;
    UINT matched = 0;
    for (UINT i = 0; i < v.OutputParameters; ++i) {
        D3D11_SIGNATURE_PARAMETER_DESC out{};
        if (FAILED(vertex->GetOutputParameterDesc(i, &out))) return false;
        if (out.SystemValueType == D3D_NAME_POSITION) position = true;
        if (matched == p.InputParameters) continue;
        D3D11_SIGNATURE_PARAMETER_DESC in{};
        if (FAILED(pixel->GetInputParameterDesc(matched, &in))) return false;
        if (out.Register == in.Register && out.ComponentType == in.ComponentType &&
            (out.Mask & in.Mask) == in.Mask && out.SemanticIndex == in.SemanticIndex &&
            _stricmp(out.SemanticName, in.SemanticName) == 0) ++matched;
    }
    return position && matched == p.InputParameters;
}

bool d3d11_backend::load_light_shader(const std::string& path, const std::string& source,
                                  std::string& error) {
    auto& g = *gpu_;
    auto& lights = g.lighting;
    if (lights.retired.size() >= renderer::retired_shader_cap) {
        error = path + " 光照着色器单帧退役队列已满";
        return false;
    }
    // 与 pack_lights_ 的 14 个 float 一一对应，角点由 SV_VertexID 产生。
    const D3D11_INPUT_ELEMENT_DESC attributes[] = {
        {"CENTER", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"SIZE", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"INTENSITY", 0, DXGI_FORMAT_R32_FLOAT, 0, 32, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"ANGLE_SPREAD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 36, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"SOFT_FALLOFF", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 44, D3D11_INPUT_PER_INSTANCE_DATA, 1},
        {"SHAPE", 0, DXGI_FORMAT_R32_FLOAT, 0, 52, D3D11_INPUT_PER_INSTANCE_DATA, 1}
    };
    shader_cache::shader vs, ps;
    impl::light_program candidate;
    const auto build = [&](bool fresh) {
        const auto load = [&](shader_cache::shader& stage, const char* entry, const char* profile) {
            ComPtr<ID3DBlob> messages;
            auto hr = g.cache.load(stage, source, path.c_str(), entry, profile, messages, fresh);
            if (FAILED(hr)) {
                error = path + " " + entry + ": " +
                        (messages ? static_cast<const char*>(messages->GetBufferPointer()) : profile);
            }
            return hr;
        };
        auto hr = load(vs, "vs_main", "vs_5_0");
        if (SUCCEEDED(hr)) hr = load(ps, "ps_main", "ps_5_0");
        if (FAILED(hr)) return hr;
        if (!light_stages_match(g.compiler, vs.code.Get(), ps.code.Get())) {
            error = path + " vs_main / ps_main 签名不匹配或缺少 SV_Position / SV_Target0";
            return E_INVALIDARG;
        }
        const auto vertex = vs.bytes(), pixel = ps.bytes();
        hr = g.device->CreateVertexShader(vertex.data(), vertex.size(), nullptr, &candidate.vertex.shader);
        if (SUCCEEDED(hr))
            hr = g.device->CreateInputLayout(attributes, std::size(attributes), vertex.data(),
                                             vertex.size(), &candidate.vertex.layout);
        if (SUCCEEDED(hr))
            hr = g.device->CreatePixelShader(pixel.data(), pixel.size(), nullptr, &candidate.pixel);
        return hr;
    };
    error.clear();
    auto hr = build(false);
    if (FAILED(hr) && (vs.hit || ps.hit)) {
        error.clear();
        hr = build(true);
    }
    if (!error.empty()) return false;
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)
            g.check(hr, "light program");
        char detail[64];
        std::snprintf(detail, sizeof(detail), " light program HRESULT 0x%08lX", static_cast<unsigned long>(hr));
        error = path + detail;
        return false;
    }
    vs.publish();
    ps.publish();
    if (lights.program.pixel) lights.retired.push_back(std::move(lights.program));
    lights.program = std::move(candidate);
    return true;
}

void d3d11_backend::begin(const space::rect& viewport, double width, double height) {
    // 首次非空 commit 才需要提前打开场景。没有 commit 的帧沿用帧末提交。
    gpu_->frame_viewport = viewport;
    gpu_->output_width = width;
    gpu_->output_height = height;
}

void d3d11_backend::commit(bool self_only, std::int64_t from, std::int64_t to) {
    auto& g = *gpu_;
    g.start(g.frame_viewport, g.output_width, g.output_height);
    g.emit_segment(self_only, from, to);
    // 只消费这一段的几何。纹理、区域表和程序仍按整帧退役。
    g.clear_segment();
}

void d3d11_backend::impl::init_lighting() {
    pixel_shader("composite", lighting.composite);
    D3D11_BLEND_DESC desc{};
    blends[static_cast<UINT>(blend_state::add_no_alpha)]->GetDesc(&desc);
    desc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    check(device->CreateBlendState(&desc, &lighting.additive), "light blend");
}

void d3d11_backend::impl::begin_light_target(light_target& target, renderer::render_target& size, bool hdr) {
    constexpr int w = light::map_width, h = light::map_height;
    if (!target.rtv || size.w != w || size.h != h || size.hdr != hdr) {
        auto desc = texture_desc(w, h, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
        if (hdr) desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        ComPtr<ID3D11Texture2D> texture;
        check(device->CreateTexture2D(&desc, nullptr, &texture), "light texture");
        check(device->CreateRenderTargetView(texture.Get(), nullptr, &target.rtv), "light RTV");
        check(device->CreateShaderResourceView(texture.Get(), nullptr, &target.srv), "light SRV");
        size.w = w;
        size.h = h;
        size.hdr = hdr;
    }
    context->OMSetRenderTargets(1, target.rtv.GetAddressOf(), nullptr);
    if (!hdr) context->OMSetBlendState(nullptr, nullptr, ~0u);
    viewport(0, 0, w, h);
    constexpr float transparent[4]{};
    context->ClearRenderTargetView(target.rtv.Get(), hdr ? black : transparent);
}

void d3d11_backend::impl::draw_band(std::int64_t from, std::int64_t to) {
    if (!lighting.coverage) pixel_shader("coverage", lighting.coverage);
    begin_light_target(lighting.band, r.band_mask_, false);
    draw_bindings bound{context.Get()};
    for (const auto& item : r.draw_items_) {
        if (item.layer < from || item.layer > to) continue;
        if (item.topology == renderer::geometry_kind::instances) {
            draw_instances(r.instance_batches_[item.vertex_begin], true, bound);
            continue;
        }
        if (bound.stage != &quad) {
            bound.vertex_input(quad, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, vertices.buffer.Get(), sizeof(vertex));
            context->UpdateSubresource(uniform.Get(), 0, nullptr, &data, 0, 0);
            bound.shader(lighting.coverage.Get());
        }
        draw_geometry(item, item.vertex_begin, item.total_vertices());
    }
}

void d3d11_backend::impl::draw_lights(bool self_only) {
    using clock = std::chrono::steady_clock;
    const auto mask_start = clock::now();
    if (!lighting.additive) init_lighting();
    const auto rect = [](const space::rect& box) {
        return std::array<float, 4>{float(box.l), float(box.b), float(box.w), float(box.h)};
    };
    const auto stream_instances = [&](const auto& list, UINT stride) {
        auto& buffer = lighting.instances;
        const auto bytes = list.size() * sizeof(list.front());
        std::memcpy(map(buffer, bytes), list.data(), bytes);
        context->Unmap(buffer.buffer.Get(), 0);
        const UINT offset = 0;
        context->IASetVertexBuffers(0, 1, buffer.buffer.GetAddressOf(), &stride, &offset);
    };

    begin_light_target(lighting.mask, r.occluder_mask_, false);
    if (r.collect_occluders_()) {
        if (!lighting.transmission) {
            const D3D11_INPUT_ELEMENT_DESC attrs[] = {
                {"INSTANCE", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1},
                {"INSTANCE", 1, DXGI_FORMAT_R32G32_FLOAT, 0, 16, D3D11_INPUT_PER_INSTANCE_DATA, 1}
            };
            init_vertex(lighting.occluder, "occluder", attrs, std::size(attrs));
            pixel_shader("transmission", lighting.transmission);
        }
        data.params = rect(r.light_space_);
        context->UpdateSubresource(uniform.Get(), 0, nullptr, &data, 0, 0);
        bind(lighting.occluder, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        stream_instances(r.occluder_instances_, sizeof(renderer::occluder_instance));
        context->PSSetShader(lighting.transmission.Get(), nullptr, 0);
        context->DrawInstanced(4, static_cast<UINT>(r.occluder_instances_.size()), 0, 0);
    }
    r.frame_light_mask_ms_ += std::chrono::duration<double, std::milli>(clock::now() - mask_start).count();

    if (!lighting.program.pixel) {
        std::string err;
        if (!r.light_load_shader("Luminosa/Project/shaders", err))
            fail_internal("光通道：未加载光 shader（" + err + "）");
    }
    begin_light_target(lighting.map, r.light_map_, true);
    r.count_light_fill_();
    r.pack_lights_();
    constants light_data = data;
    light_data.params = rect(r.light_space_);
    light_data.box = rect(r.render_space_);
    light_data.tex_width = light::map_width;
    light_data.tex_height = light::map_height;
    light_data.inv_w = 2.0f / light::map_width;
    light_data.inv_h = 2.0f / light::map_height;
    context->UpdateSubresource(uniform.Get(), 0, nullptr, &light_data, 0, 0);
    bind(lighting.program.vertex, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    stream_instances(r.light_vertices_, 14 * sizeof(float));
    ID3D11ShaderResourceView* masks[] = {
        lighting.mask.srv.Get(), self_only ? lighting.band.srv.Get() : lighting.mask.srv.Get()
    };
    context->PSSetShaderResources(0, 2, masks);
    context->PSSetSamplers(0, 1, linear.GetAddressOf());
    context->PSSetShader(lighting.program.pixel.Get(), nullptr, 0);
    context->OMSetBlendState(lighting.additive.Get(), nullptr, ~0u);
    context->DrawInstanced(4, static_cast<UINT>(r.lights_.size()), 0, 0);

    const auto composite_start = clock::now();
    context->OMSetRenderTargets(1, scene.GetAddressOf(), nullptr);
    viewport(0, 0, width, height);
    bind(screen, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    light_data.time = r.exposure_;
    light_data.box = data.box;
    context->UpdateSubresource(uniform.Get(), 0, nullptr, &light_data, 0, 0);
    context->PSSetShaderResources(0, 1, lighting.map.srv.GetAddressOf());
    context->PSSetShader(lighting.composite.Get(), nullptr, 0);
    context->Draw(4, 0);
    ID3D11ShaderResourceView* unbound[2]{};
    context->PSSetShaderResources(0, 2, unbound);
    r.frame_light_composite_ms_ += std::chrono::duration<double, std::milli>(clock::now() - composite_start).count();
    r.light_clear();
}
