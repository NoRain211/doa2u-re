// SPDX-License-Identifier: GPL-3.0-or-later
/* The Direct3D 11 presenter's motion vector passes, included inside its
   anonymous namespace after ambient occlusion's (d3d_motion.h has the HLSL).
   d3d_motion_sdl.h is the SDL_GPU presenter's. */
#ifndef DOA2U_RECOMP_D3D_MOTION_D3D11_H
#define DOA2U_RECOMP_D3D_MOTION_D3D11_H

/* Motion vectors (d3d_motion.h): the reprojection and debug passes, built
   for the current main target size and sample count. */
bool ensureMotion(RecompD3dPresenter *presenter)
{
    const uint32_t width = mainWidth(presenter), height = mainHeight(presenter);
    if (presenter->motion_pixel != nullptr && presenter->motion_width == width &&
        presenter->motion_height == height && presenter->motion_samples == presenter->msaa) return true;
    releaseMotion(presenter);
    static const char vertex_source[] =
        "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
        " float2 p = float2((id << 1) & 2, id & 2);\n"
        " return float4(p * float2(2,-2) + float2(-1,1), 0, 1); }\n";
    static const char motion_source[] =
        "#ifdef RECOMP_MOTION_MSAA\nTexture2DMS<float4> motion_depth_texture : register(t0);\n"
        "float recompMotionDepthAt(int2 p) { return motion_depth_texture.Load(p, 0).x; }\n"
        "#else\nTexture2D<float4> motion_depth_texture : register(t0);\n"
        "float recompMotionDepthAt(int2 p) { return motion_depth_texture.Load(int3(p, 0)).x; }\n#endif\n"
        "cbuffer Motion : register(b0) { " RECOMP_MOTION_FIELDS " };\n"
        RECOMP_MOTION_HLSL
        "float4 ps(float4 p : SV_Position) : SV_Target { return float4(recompMotion(p), 0, 0); }\n";
    static const char debug_source[] =
        "Texture2D<float4> motion_value : register(t0);\n"
        "float2 recompMotionAt(int2 p) { return motion_value.Load(int3(p, 0)).xy; }\n"
        RECOMP_MOTION_DEBUG_HLSL
        "float4 ps(float4 p : SV_Position) : SV_Target { return recompMotionDebug(p); }\n";
    const D3D_SHADER_MACRO msaa_macro[] = {{"RECOMP_MOTION_MSAA", "1"}, {nullptr, nullptr}};
    const auto compile = [&](const char *source, size_t size, const char *entry, const char *profile,
        const D3D_SHADER_MACRO *defines, ID3DBlob **blob) {
        ID3DBlob *errors = nullptr;
        const HRESULT result = D3DCompile(source, size, nullptr, defines, nullptr, entry, profile,
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, blob, &errors);
        if (FAILED(result) && errors != nullptr) {
            std::fprintf(stderr, "recomp d3d presenter: motion vectors %s: %s\n", entry,
                static_cast<const char *>(errors->GetBufferPointer()));
        }
        releaseCom(errors);
        return SUCCEEDED(result);
    };
    ID3DBlob *vertex = nullptr, *motion = nullptr, *debug = nullptr;
    HRESULT result = E_FAIL;
    if (compile(vertex_source, sizeof vertex_source - 1u, "vs", "vs_4_0", nullptr, &vertex)) {
        result = presenter->device->CreateVertexShader(
            vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &presenter->motion_vertex_shader);
    }
    // An unsized Texture2DMS needs shader model 4.1, as ambient occlusion's does.
    if (SUCCEEDED(result)) result = compile(motion_source, sizeof motion_source - 1u, "ps",
        presenter->msaa > 1u ? "ps_4_1" : "ps_4_0", presenter->msaa > 1u ? msaa_macro : nullptr, &motion)
        ? S_OK : E_FAIL;
    if (SUCCEEDED(result)) {
        result = presenter->device->CreatePixelShader(
            motion->GetBufferPointer(), motion->GetBufferSize(), nullptr, &presenter->motion_pixel);
    }
    if (SUCCEEDED(result)) result = compile(debug_source, sizeof debug_source - 1u, "ps", "ps_4_0", nullptr, &debug)
        ? S_OK : E_FAIL;
    if (SUCCEEDED(result)) {
        result = presenter->device->CreatePixelShader(
            debug->GetBufferPointer(), debug->GetBufferSize(), nullptr, &presenter->motion_debug_pixel);
    }
    releaseCom(vertex);
    releaseCom(motion);
    releaseCom(debug);
    if (SUCCEEDED(result)) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1u;
        desc.Format = DXGI_FORMAT_R16G16_FLOAT;
        desc.SampleDesc.Count = 1u;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        result = presenter->device->CreateTexture2D(&desc, nullptr, &presenter->motion_texture);
        if (SUCCEEDED(result)) result = presenter->device->CreateRenderTargetView(
            presenter->motion_texture, nullptr, &presenter->motion_target);
        if (SUCCEEDED(result)) result = presenter->device->CreateShaderResourceView(
            presenter->motion_texture, nullptr, &presenter->motion_view);
    }
    if (SUCCEEDED(result)) {
        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = sizeof(RecompMotionConstants);
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        result = presenter->device->CreateBuffer(&buffer, nullptr, &presenter->motion_buffer);
    }
    if (SUCCEEDED(result)) {
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        result = presenter->device->CreateRasterizerState(&raster, &presenter->motion_raster);
    }
    if (SUCCEEDED(result)) {
        // The debug view blends over the scene by its alpha and keeps the target's alpha.
        D3D11_BLEND_DESC blend{};
        D3D11_RENDER_TARGET_BLEND_DESC &target = blend.RenderTarget[0];
        target.BlendEnable = TRUE;
        target.SrcBlend = D3D11_BLEND_SRC_ALPHA;
        target.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        target.BlendOp = D3D11_BLEND_OP_ADD;
        target.SrcBlendAlpha = D3D11_BLEND_ZERO;
        target.DestBlendAlpha = D3D11_BLEND_ONE;
        target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        result = presenter->device->CreateBlendState(&blend, &presenter->motion_blend);
    }
    if (SUCCEEDED(result)) {
        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = FALSE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        result = presenter->device->CreateDepthStencilState(&depth, &presenter->motion_depth_state);
    }
    if (FAILED(result)) {
        std::fprintf(stderr, "recomp d3d presenter: motion vectors unavailable hr=0x%08lX\n",
            static_cast<unsigned long>(result));
        releaseMotion(presenter);
        return false;
    }
    presenter->motion_width = width;
    presenter->motion_height = height;
    presenter->motion_samples = presenter->msaa;
    return true;
}

/* Writes this frame's vectors from the main depth, then with the debug view
   blends them over the scene. Without a readable depth or the passes, motion
   vectors and jitter turn off for the run. */
bool runMotion(RecompD3dPresenter *presenter)
{
    presenter->motion_done = true;
    if (presenter->depth_sample == nullptr || !ensureMotion(presenter)) {
        std::fprintf(stderr, "recomp d3d presenter: motion vectors cannot read this depth buffer;"
            " they and the jitter stay off\n");
        presenter->motion = {};
        presenter->motion_jitter[0] = presenter->motion_jitter[1] = 0.0f;
        return false;
    }
    auto *context = presenter->context;
    const RecompMotionConstants constants =
        recomp_motion_constants(presenter->motion_camera, presenter->motion_previous);
    context->UpdateSubresource(presenter->motion_buffer, 0u, nullptr, &constants, 0u, 0u);
    const D3D11_VIEWPORT full = fullViewport(mainWidth(presenter), mainHeight(presenter));
    // The depth view doubles as a texture, so it must leave the output merger first.
    context->OMSetRenderTargets(1u, &presenter->motion_target, nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(nullptr);
    context->VSSetShader(presenter->motion_vertex_shader, nullptr, 0u);
    context->GSSetShader(nullptr, nullptr, 0u);
    context->PSSetShader(presenter->motion_pixel, nullptr, 0u);
    context->PSSetConstantBuffers(0u, 1u, &presenter->motion_buffer);
    context->PSSetShaderResources(0u, 1u, &presenter->depth_sample);
    context->OMSetDepthStencilState(presenter->motion_depth_state, 0u);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    context->RSSetState(presenter->motion_raster);
    context->RSSetViewports(1u, &full);
    context->Draw(3u, 0u);
    ID3D11ShaderResourceView *none = nullptr;
    context->PSSetShaderResources(0u, 1u, &none);
    if (presenter->motion.debug) {
        context->OMSetRenderTargets(1u, &presenter->render_target_view, nullptr);
        context->PSSetShader(presenter->motion_debug_pixel, nullptr, 0u);
        context->PSSetShaderResources(0u, 1u, &presenter->motion_view);
        context->OMSetBlendState(presenter->motion_blend, nullptr, 0xffffffffu);
        context->Draw(3u, 0u);
        context->PSSetShaderResources(0u, 1u, &none);
    }
    return true;
}

/* A frame with no scene draw has no motion: zero what the last scene frame left. */
void clearMotion(RecompD3dPresenter *presenter)
{
    if (presenter->motion_target == nullptr) return;
    const float zero[4] = {};
    presenter->context->ClearRenderTargetView(presenter->motion_target, zero);
}

/* A 3D draw into the main target and its depth, outside a visibility test:
   the scene, including its blended effects, which an upscaler resolves too. */
bool motionJitters(const RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    return presenter->motion.jitter && presenter->visibility_active == nullptr && !draw.target.offscreen &&
        !draw.target.no_depth && !draw.target.custom_depth && !layout.pretransformed &&
        (draw.has_transform || draw.program_count != 0u) && draw.depth.depth_test_enable;
}

void motionDrawBoundary(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    if (!presenter->motion.vectors) return;
    if (aoSceneDraw(draw, layout)) {
        presenter->motion_scene = true;
        if (!draw.has_transform || draw.program_count != 0u) return;
        /* The camera's viewport in host pixels, as submitDraw sets it. The main
           target is not bound yet, so its scale comes from its size. */
        const float width = static_cast<float>(mainWidth(presenter));
        const float height = static_cast<float>(mainHeight(presenter));
        float viewport[6] = {0.0f, 0.0f, width, height, 0.0f, 1.0f};
        if (draw.viewport[2] > 0.0f) {
            const float scale_x = width / presenter->config.width, scale_y = height / presenter->config.height;
            viewport[0] = draw.viewport[0] * scale_x;
            viewport[1] = draw.viewport[1] * scale_y;
            viewport[2] = draw.viewport[2] * scale_x;
            viewport[3] = draw.viewport[3] * scale_y;
            viewport[4] = draw.viewport[4];
            viewport[5] = draw.viewport[5];
        }
        recomp_motion_offer_camera(presenter->motion_camera, draw.view_projection, viewport,
            presenter->motion_jitter, draw.index_count != 0u ? draw.index_count : draw.vertex_count);
    } else if (presenter->motion_scene && !presenter->motion_done && !draw.target.offscreen &&
        layout.pretransformed) {
        runMotion(presenter);
    }
}

#endif
