// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's scRGB present, included inside its anonymous
   namespace after the helpers it reuses.

   On a window with Windows HDR on, NVIDIA's Vulkan driver composites an 8-bit
   SDR swapchain unreliably (Windows Graphics Capture: 0.41x of Direct3D 11 in
   one run, brighter in another), where Direct3D 11 and 12 show the same
   picture right. The compositor takes an scRGB swapchain right, so the
   window then gets the finished picture as linear light times the window's
   SDR white level, as SDL's own renderer scales SDR content. The picture and
   the overlay still go to an 8-bit image first, so every pass before this
   one is unchanged. */

const char kHdrShader[] =
    "[[vk::binding(0, 2)]] Texture2D pixels : register(t0);\n"
    "[[vk::binding(0, 2)]] SamplerState pixel_sampler : register(s0);\n"
    "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Hdr : register(b0) { float4 white; float4 viewport; };\n"
    RECOMP_FULLSCREEN_TRIANGLE_VS
    "float4 ps_main(float4 p : SV_Position) : SV_Target {\n"
    " float2 uv = (p.xy - viewport.xy) * viewport.zw;\n"
    " float3 c = pixels.SampleLevel(pixel_sampler, uv, white.y).rgb;\n"
    " float3 linear_c = lerp(pow((c + 0.055) / 1.055, 2.4), c / 12.92, (float3)(c <= 0.04045));\n"
    " return float4(linear_c * white.x, 1); }\n";

// The offline precompile (d3d_backend_precompile_boot_shaders) owns every shader a start compiles.
unsigned precompileHdr(const std::vector<RecompShaderTarget> &targets)
{
    unsigned compiled = 0u;
    for (const RecompShaderTarget target : targets) {
        for (const bool vertex : {true, false}) {
            RecompCompiledShader shader;
            std::string error;
            if (recomp_shader_compile(kHdrShader, vertex ? "vs_main" : "ps_main", vertex, target, {}, shader, error)) ++compiled;
            else std::fprintf(stderr, "recomp d3d presenter: scRGB shader %s failed: %s\n",
                vertex ? "vs_main" : "ps_main", error.c_str());
        }
    }
    return compiled;
}

bool createHdrPipeline(RecompD3dPresenter *presenter)
{
    presenter->hdr.pipeline = createFullscreenPipeline(presenter, kHdrShader, 1u, 1u,
        SDL_GPU_TEXTUREFORMAT_R16G16B16A16_FLOAT);
    if (presenter->hdr.pipeline == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: scRGB present unavailable: %s\n", SDL_GetError());
    }
    return presenter->hdr.pipeline != nullptr;
}

// Switches the swapchain between SDR and scRGB to match the window's HDR state.
void switchHdr(RecompD3dPresenter *presenter)
{
    if (!presenter->hdr.allowed) return;
    const SDL_PropertiesID properties = SDL_GetWindowProperties(presenter->window);
    presenter->hdr.white = SDL_GetFloatProperty(properties, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1.0f);
    const bool wanted = SDL_GetBooleanProperty(properties, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false) &&
        SDL_WindowSupportsGPUSwapchainComposition(presenter->device, presenter->window,
            SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR) &&
        (presenter->hdr.pipeline != nullptr || createHdrPipeline(presenter));
    const SDL_GPUSwapchainComposition composition = wanted ? SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR
        : SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
    if (composition == presenter->hdr.composition) return;
    const bool immediate = immediate_present.load(std::memory_order_relaxed);
    if (SDL_SetGPUSwapchainParameters(presenter->device, presenter->window, composition,
            presentMode(presenter, immediate))) {
        presenter->hdr.composition = composition;
        presenter->immediate_present_applied = immediate;
        std::fprintf(stderr, "recomp d3d presenter: %s present, SDR white %.2f\n",
            wanted ? "scRGB" : "SDR", presenter->hdr.white);
    } else {
        std::fprintf(stderr, "recomp d3d presenter: swapchain composition failed: %s\n", SDL_GetError());
    }
}

void releaseHdrImage(RecompD3dPresenter *presenter)
{
    if (presenter->hdr.image != nullptr) {
        SDL_ReleaseGPUTexture(presenter->device, presenter->hdr.image);
        presenter->hdr.image = nullptr;
        presenter->hdr.image_width = presenter->hdr.image_height = 0u;
    }
}

/* Follows the window's HDR state: at startup, and when SDL reports it changed
   (HDR switched, the SDR brightness slider moved, or another display). */
void updateHdr(RecompD3dPresenter *presenter)
{
    presenter->hdr.changed = false;
    switchHdr(presenter);
    if (presenter->hdr.composition != SDL_GPU_SWAPCHAINCOMPOSITION_SDR) return;
    // Release the 8-bit scRGB window image now that the swapchain is SDR again.
    releaseHdrImage(presenter);
    // Another display's SDR swapchain may use another format; the window image and overlay follow it.
    const SDL_GPUTextureFormat format = SDL_GetGPUSwapchainTextureFormat(presenter->device, presenter->window);
    if (format == presenter->hdr.window_format) return;
    presenter->hdr.window_format = format;
}

// After the presenter's resources exist: the Vulkan driver is the only one that needs the scRGB present.
void startHdr(RecompD3dPresenter *presenter)
{
    presenter->hdr.window_format = SDL_GetGPUSwapchainTextureFormat(presenter->device, presenter->window);
    presenter->hdr.allowed = std::strcmp(SDL_GetGPUDeviceDriver(presenter->device), "vulkan") == 0 &&
        recompD3dEnvFlag("RECOMP_D3D_HDR", true);
    updateHdr(presenter);
}

bool hdrActive(const RecompD3dPresenter *presenter)
{
    return presenter->hdr.composition == SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR;
}

// The 8-bit image the window's picture and overlay are drawn on, at the swapchain's size.
// Without one, the acquired swapchain image is cleared to black so the frame is defined.
SDL_GPUTexture *hdrImage(RecompD3dPresenter *presenter, SDL_GPUCommandBuffer *commands,
    SDL_GPUTexture *swapchain, uint32_t width, uint32_t height)
{
    if (presenter->hdr.image != nullptr && presenter->hdr.image_width == width && presenter->hdr.image_height == height)
        return presenter->hdr.image;
    if (presenter->hdr.image != nullptr) SDL_ReleaseGPUTexture(presenter->device, presenter->hdr.image);
    presenter->hdr.image = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, presenter->hdr.window_format,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, width, height);
    presenter->hdr.image_width = width;
    presenter->hdr.image_height = height;
    if (presenter->hdr.image == nullptr) {
        static bool logged = false;
        if (!logged) std::fprintf(stderr, "recomp d3d presenter: scRGB window image failed: %s\n", SDL_GetError());
        logged = true;
        SDL_GPUColorTargetInfo target{};
        target.texture = swapchain;
        target.load_op = SDL_GPU_LOADOP_CLEAR;
        target.store_op = SDL_GPU_STOREOP_STORE;
        target.clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) SDL_EndGPURenderPass(pass);
    }
    return presenter->hdr.image;
}

// Draws an 8-bit sRGB image (either the game picture directly or hdr.image with
// overlay) onto the scRGB swapchain image inside (x, y, width, height).
void hdrPresent(RecompD3dPresenter *presenter, SDL_GPUCommandBuffer *commands, SDL_GPUTexture *image,
    SDL_GPUSampler *sampler, uint32_t mip_level, SDL_GPUTexture *swapchain,
    int x, int y, int width, int height, Uint32 swap_width, Uint32 swap_height)
{
    if (width <= 0 || height <= 0) return;
    const bool full = x == 0 && y == 0 &&
        static_cast<Uint32>(width) == swap_width && static_cast<Uint32>(height) == swap_height;
    SDL_GPUColorTargetInfo target{};
    target.texture = swapchain;
    target.load_op = full ? SDL_GPU_LOADOP_DONT_CARE : SDL_GPU_LOADOP_CLEAR;
    target.clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
    target.store_op = SDL_GPU_STOREOP_STORE;
    SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr);
    if (pass == nullptr) return;
    const SDL_GPUViewport vp{static_cast<float>(x), static_cast<float>(y),
        static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
    SDL_SetGPUViewport(pass, &vp);
    SDL_BindGPUGraphicsPipeline(pass, presenter->hdr.pipeline);
    const SDL_GPUTextureSamplerBinding pixels{image, sampler};
    SDL_BindGPUFragmentSamplers(pass, 0u, &pixels, 1u);
    const float constants[8] = {
        presenter->hdr.white, static_cast<float>(mip_level), 0.0f, 0.0f,
        static_cast<float>(x), static_cast<float>(y), 1.0f / width, 1.0f / height};
    SDL_PushGPUFragmentUniformData(commands, 0u, constants, sizeof constants);
    SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
    SDL_EndGPURenderPass(pass);
}
