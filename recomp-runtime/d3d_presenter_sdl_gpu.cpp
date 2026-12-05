// SPDX-License-Identifier: GPL-3.0-or-later
/* The presenter backend for macOS (Metal), and Linux and Windows (Vulkan, or
   Direct3D 12 when SDL_GPU_DRIVER asks for it), through SDL_GPU. It follows
   the Direct3D 11 backend (d3d_presenter_d3d11.cpp) call for call: the same
   draw shader and constants (d3d_draw_shader.cpp), target sizes, declines and
   resource lifetimes. Where SDL_GPU lacks a Direct3D 11
   feature this file says so: widened lines are expanded on the CPU instead of
   in a geometry shader, coverage probes rasterize on the CPU, and occlusion
   counts come from an additive pass. RECOMP_D3D_PRESENT_LOG is Direct3D 11
   only. */
#include "d3d_presenter_backend.h"
#include "d3d_presenter_common.h"
#include "d3d_ao.h"
#include "d3d_boot_shaders.h"
#include "d3d_cas.h"
#include "d3d_draw_model.h"
#include "d3d_draw_shader.h"
#include "d3d_hdr_state.h"
#include "d3d_motion.h"
#include "d3d_sdl_gpu_state.h"
#include "d3d_shader_compiler.h"
#include "d3d_texture_model.h"
#include "d3d_vblank.h"
#include "input_keyboard_win32.h"
#include "overlay_sdl_gpu.h"
#include "screenshot.h"
#include "playstation_buttons.h"
#include "texture_pack.h"
#include "texture_upscale.h"
#include "widescreen.h"

#include <SDL3/SDL.h>

#include <sys/stat.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef RECOMP_SMAA
#include "AreaTex.h"
#include "SearchTex.h"
static const unsigned char kSmaaSource[] = {
#include "smaa_hlsl.inc"
};
#endif

/* SMAA 1x (iryoku/smaa, ultra preset) on the final resolved image, from the
   same HLSL as the Direct3D 11 presenter. Textures 0-4 are color, edges,
   area, search and weights; slots 0 and 1 also carry the linear and point
   samplers the shader names. The presenter and the DXIL test compile this one
   source. */
void d3d_backend_smaa_source(uint32_t width, uint32_t height, std::string &source,
    std::vector<std::string> &defines)
{
#ifdef RECOMP_SMAA
    static const char prefix[] =
        "#define SMAA_CUSTOM_SL\n#define SMAA_PRESET_ULTRA\n"
        "[[vk::binding(0, 2)]] SamplerState LinearSampler : register(s0);\n"
        "[[vk::binding(1, 2)]] SamplerState PointSampler : register(s1);\n"
        "#define SMAATexture2D(tex) Texture2D tex\n"
        "#define SMAATexturePass2D(tex) tex\n"
        "#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)\n"
        "#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)\n"
        "#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)\n"
        "#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)\n"
        "#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)\n"
        "#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)\n"
        "#define SMAA_FLATTEN [flatten]\n#define SMAA_BRANCH [branch]\n";
    static const char suffix[] =
        "\n[[vk::binding(0, 2)]] Texture2D colorTex : register(t0);\n"
        "[[vk::binding(1, 2)]] Texture2D edgesTex : register(t1);\n"
        "[[vk::binding(2, 2)]] Texture2D areaTex : register(t2);\n"
        "[[vk::binding(3, 2)]] Texture2D searchTex : register(t3);\n"
        "[[vk::binding(4, 2)]] Texture2D blendTex : register(t4);\n"
        "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer OutputPass : register(b0) { " RECOMP_OUTPUT_PASS_FIELDS " };\n"
        RECOMP_FULLSCREEN_TRIANGLE_FN_HLSL
        RECOMP_GAMMA_RAMP_HLSL
        "void vs_edges(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float4 offset[3] : TEXCOORD1) { recompFullscreenTriangle(id, pos, uv); SMAAEdgeDetectionVS(uv, offset); }\n"
        "float2 ps_edges(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 offset[3] : TEXCOORD1)\n"
        " : SV_Target {\n"
        " float2 e = SMAALumaEdgeDetectionPS(uv, offset, colorTex);\n"
        " if (dot(e, float2(1.0, 1.0)) == 0.0) discard;\n"
        " return e; }\n"
        "void vs_weights(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float2 pix : TEXCOORD1, out float4 offset[3] : TEXCOORD2) {\n"
        " recompFullscreenTriangle(id, pos, uv); SMAABlendingWeightCalculationVS(uv, pix, offset); }\n"
        "float4 ps_weights(float4 pos : SV_Position, float2 uv : TEXCOORD0, float2 pix : TEXCOORD1,\n"
        " float4 offset[3] : TEXCOORD2) : SV_Target {\n"
        " return SMAABlendingWeightCalculationPS(uv, pix, offset, edgesTex, areaTex, searchTex, 0); }\n"
        "void vs_blend(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float4 offset : TEXCOORD1) { recompFullscreenTriangle(id, pos, uv); SMAANeighborhoodBlendingVS(uv, offset); }\n"
        "float4 ps_blend(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 offset : TEXCOORD1)\n"
        " : SV_Target { return applyGammaRamp(SMAANeighborhoodBlendingPS(uv, offset, colorTex, blendTex)); }\n";
    char metrics[160];
    std::snprintf(metrics, sizeof metrics, "SMAA_RT_METRICS=float4(1.0/%u.0,1.0/%u.0,%u.0,%u.0)",
        width, height, width, height);
    source = prefix;
    source.append(reinterpret_cast<const char *>(kSmaaSource), sizeof kSmaaSource);
    source += suffix;
    defines.assign(1u, metrics);
#else
    (void)width;
    (void)height;
    source.clear();
    defines.clear();
#endif
}

namespace {

constexpr uint32_t kTextureSlots = kRecompD3dTextureSlots;
constexpr uint32_t kSamplerSlots = 128u;
constexpr uint32_t kPaletteBytes = kRecompD3dPaletteBytes;
/* As in the D3D11 backend: guest target storage is budgeted, not host texels. */
constexpr uint64_t kTargetByteLimit = kRecompD3dTargetByteLimit;
constexpr uint32_t kMaxTextureSize = 16384u;
constexpr uint32_t kMaxVolumeSize = 2048u;
constexpr float kMipLodBiasMin = -16.0f, kMipLodBiasMax = 15.99f;
constexpr uint32_t kCoreFloats = kRecompD3dDrawCoreFloats;
constexpr uint32_t kProgramFloats = kRecompD3dDrawProgramFloats;
constexpr uint32_t kLightingFloats = kRecompD3dDrawLightingFloats;
constexpr uint32_t kExtraFloats = kRecompD3dDrawExtraFloats;
constexpr uint32_t kInitialVertexCapacity = 32u * 1024u * 1024u;
constexpr uint32_t kInitialIndexCapacity = 16u * 1024u * 1024u;
constexpr uint32_t kTextureStagingBytes = 8u * 1024u * 1024u;  // larger uploads get their own transfer buffer

bool fileExists(const char *path)
{
    struct stat info;
    return path != nullptr && stat(path, &info) == 0;
}

uint64_t hashBytes(const void *bytes, size_t count, uint64_t hash = 0xcbf29ce484222325ull)
{
    const auto *data = static_cast<const uint8_t *>(bytes);
    for (size_t i = 0u; i < count; ++i) hash = (hash ^ data[i]) * 0x100000001b3ull;
    return hash;
}

enum class DepthCopyState : uint8_t { Discarded, Dirty, Resolved };

struct TextureEntry {
    bool used = false;
    uint32_t data = 0u;
    uint32_t format_byte = 0u;
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t volume_depth = 0u;
    uint32_t mip_levels = 0u;
    uint8_t palette[kPaletteBytes]{};
    uint64_t fingerprint = 0u;
    uint32_t scale = 1u;  // texture_upscale.h: the 2D art's redrawn copy
    uint64_t upscale_job = 0u;  // while that copy is drawn, texture is the plain one
    SDL_GPUTexture *texture = nullptr;
};

/* Rendered pixels have no CPU copy, so targets live until their guest
   storage is released. A multisampled target draws into render and samples
   resolve, which is refreshed only after new writes. */
struct RenderTargetEntry {
    RecompD3dTextureDesc desc{};
    SDL_GPUTexture *render = nullptr;
    SDL_GPUTexture *resolve = nullptr;
    bool multisampled = false;
    bool resolved = true;
    uint64_t bytes = 0u;
    uint32_t host_width = 0u, host_height = 0u;
    SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1;
    bool scaled = false;  // an offscreen scene with its own depth, sized by the scale
    bool uses_depth = false;  // main-sized offscreen target needs MSAA only once bound with depth
    bool draw_logged = false;  // RECOMP_PERF_COUNTER: first draw's depth binding reported
};

struct DepthTargetEntry {
    RecompD3dTextureDesc desc{};
    SDL_GPUTexture *texture = nullptr;
    bool host_main = false;
    uint64_t bytes = 0u;
    uint32_t host_width = 0u;
};

struct SamplerSlot {
    bool used = false;
    uint64_t key = 0u;
    SDL_GPUSampler *sampler = nullptr;
};

struct ShaderPair {
    SDL_GPUShader *vertex = nullptr;
    SDL_GPUShader *fragment = nullptr;
    RecompD3dVertexLayout layout{};
    uint32_t ps_buffers = 1u;  // uniform buffers the fragment shader declares
};

/* Everything that selects one SDL graphics pipeline. Zero-filled before use,
   so it hashes and compares as bytes. Shaders already fix the FVF and vertex
   attribute layout; stride stays because guest draws may pad past layout.stride. */
struct PipelineKey {
    SDL_GPUShader *vertex;
    SDL_GPUShader *fragment;
    uint32_t stride;
    uint32_t primitive;
    uint32_t cull;
    uint32_t color_format;
    uint32_t depth_format;
    uint32_t samples;
    int32_t depth_bias;
    float slope_bias;
    uint8_t count_pass, depth_copy, depth_copy_format;
    uint8_t depth_test, depth_write, depth_func;
    uint8_t stencil_enable, stencil_read, stencil_write, stencil_func;
    uint8_t stencil_fail, stencil_zfail, stencil_pass;
    uint8_t blend_enable, write_mask, src_factor, dst_factor, blend_op;
};

struct PipelineKeyHash {
    size_t operator()(const PipelineKey &key) const
    {
        return static_cast<size_t>(hashBytes(&key, sizeof key));
    }
};

struct PipelineKeyEqual {
    bool operator()(const PipelineKey &a, const PipelineKey &b) const
    {
        return std::memcmp(&a, &b, sizeof a) == 0;
    }
};

struct ShaderKey {
    uint32_t fvf;
    uint32_t program_count;
    uint64_t program_hash;
    uint8_t scaled_depth_bias, sample_depth_bias, output, projected_stages;  // output: a DrawOutput
    uint32_t samples;
    bool alpha_discard = true, per_pixel_lighting = true;
};

struct ShaderKeyHash {
    size_t operator()(const ShaderKey &key) const { return static_cast<size_t>(hashBytes(&key, sizeof key)); }
};

struct ShaderKeyEqual {
    bool operator()(const ShaderKey &a, const ShaderKey &b) const { return std::memcmp(&a, &b, sizeof a) == 0; }
};

struct QueuedDraw {
    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    uint32_t vertex_offset = 0u;
    uint32_t vertex_count = 0u;
    uint32_t vertex_stride = 0u;
    uint32_t index_offset = 0u;
    uint32_t index_count = 0u;
    SDL_GPUTexture *textures[4]{};
    SDL_GPUSampler *samplers[4]{};
    uint32_t uniform_offset = 0u;
    uint32_t program_offset = UINT32_MAX;
    uint32_t lighting_offset = UINT32_MAX;
    uint32_t extra_offset = UINT32_MAX;
    bool pixel_lighting = false;
    bool extra_vs = false;
    bool extra_ps = false;
    SDL_GPUGraphicsPipeline *replay_pipeline = nullptr;  // its depth into ao_replay_depth (aoReplayDepth)
    SDL_FColor blend_constants{};
    float sampler_bias[4]{};  // Metal applies sampler LOD bias in the shader
    uint8_t stencil_ref = 0u;
    uint8_t merge_mode = 0u;  // 0 none, 1 triangle list, 2 triangle strip
    SDL_GPUViewport viewport{};
    SDL_Rect scissor{};
};

/* Draws for one bound target, recorded as one render pass when the target
   changes or something must observe what they drew. */
struct Segment {
    SDL_GPUTexture *color = nullptr;
    SDL_GPUTexture *depth = nullptr;
    SDL_GPUTexture *depth_copy = nullptr;  // a second color target: aoDepthCopy
    SDL_GPUTexture *replay_depth = nullptr;  // a depth-only pass after it: aoReplayDepth
    std::vector<uint8_t> vertex_data;
    std::vector<uint8_t> index_data;
    std::vector<float> uniform_data;
    std::vector<QueuedDraw> draws;
};

/* The bound target of a clear or draw, as the D3D11 backend's bindTarget. */
struct BoundTarget {
    SDL_GPUTexture *color = nullptr;
    SDL_GPUTexture *depth = nullptr;
    RenderTargetEntry *entry = nullptr;  // null for the main target
    uint32_t guest_width = 0u, guest_height = 0u;
    uint32_t host_width = 0u, host_height = 0u;
    SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1;
    float scale_x = 1.0f, scale_y = 1.0f;
};

/* Target scale kept across draws for visibility-end normalisation (no raw pointers). */
struct LastBoundScale {
    uint32_t host_width = 0u;
    float scale_x = 1.0f, scale_y = 1.0f;
};

/* PC Settings' quality, set from the game thread and applied by the
   presenter after a present (applyQuality). */
struct QualityRequest {
    float scale = 1.0f;
    uint32_t msaa = 1u;
    bool smaa = false;
    float sharpen = 0.0f;
    bool ao = false;
    unsigned generation = 0u;
};

/* An occlusion count: draws between BEGIN and END also add one per passing
   sample into count, which END resolves, reduces with mipmaps and reads back. */
struct VisibilityQuery {
    uint32_t index = 0u;
    SDL_GPUTexture *count = nullptr;       // counting target (the draws' sample count)
    SDL_GPUTexture *resolved = nullptr;    // count resolved, with MSAA
    SDL_GPUTexture *reduce = nullptr;      // R32F with a mip chain
    uint32_t width = 0u, height = 0u;      // count's host size
    SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1;
    float host_pixels_per_guest_pixel = 1.0f;
    SDL_GPUTransferBuffer *download = nullptr;
    uint32_t level = 0u, level_width = 0u, level_height = 0u;
    SDL_GPUFence *fence = nullptr;
    bool reusable = true;                  // false once a quality change outdates the size
};

} // namespace

struct RecompD3dPresenter {
    RecompD3dPresenterConfig config{};  // its programs point at the copies below
    RecompD3dBootProgram programs[RECOMP_D3D_BOOT_PROGRAMS] = {};
    uint32_t program_count = 0u;
    std::thread::id owner_thread;
    SDL_Window *window = nullptr;
    SDL_GPUDevice *device = nullptr;
    RecompShaderTarget shader_target = RecompShaderTarget::Spirv;
    SDL_GPUShaderFormat shader_format = SDL_GPU_SHADERFORMAT_SPIRV;
    SDL_GPUTextureFormat depth_format = SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    bool close_requested = false;
    // Display mode shown (d3d_display_mode_sdl.h), F11's fullscreen kind, request applied.
    unsigned display_mode = 0u, preferred_fullscreen = 1u, display_mode_applied = 0u;
    // The last two presents' GPU work, oldest first. Swap waits for the newer one, so one frame is in flight.
    SDL_GPUFence *present_fences[2] = {};
    bool vrr = false;           // RECOMP_D3D_VRR=1: the game's 60 Hz timer paces a VRR display
    long long vrr_slot_ns = 0;  // steady_clock time of the last VRR present slot
    bool widescreen = false;
    uint32_t aspect_w = 16u, aspect_h = 9u; // widescreen shape, from RECOMP_D3D_WIDESCREEN
    float scale = 1.0f;
    SDL_GPUSampleCount msaa = SDL_GPU_SAMPLECOUNT_1;
    uint32_t msaa_count = 1u;

    SDL_GPUTexture *main_color = nullptr;    // the guest back buffer (multisampled with MSAA)
    SDL_GPUTexture *main_resolve = nullptr;  // main_color itself without MSAA
    SDL_GPUTexture *main_depth = nullptr;
    bool main_resolved = true;
    bool back_buffer_copy_dirty = true;
    bool back_buffer_mips_valid = false;
    bool previous_frame_mips_valid = false;
    struct PendingColorClear {
        SDL_GPUTexture *texture;
        SDL_FColor color;
    };
    struct PendingDepthClear {
        SDL_GPUTexture *texture;
        bool clear_depth;
        float z;
        bool clear_stencil;
        uint8_t stencil;
    };
    std::vector<PendingColorClear> pending_color_clears;
    std::vector<PendingDepthClear> pending_depth_clears;
    SDL_GPUTexture *present_texture = nullptr;  // main picture with mips, for a smaller window
    HdrPresent hdr;
    SDL_GPUTexture *back_buffer_copy = nullptr;   // GetBackBuffer(0) snapshots
    SDL_GPUTexture *previous_frame = nullptr;     // GetBackBuffer(-1)
    bool copy_mips = false;
    SDL_GPUTexture *white_texture = nullptr;
    SDL_GPUTexture *white_volume = nullptr;

    SDL_GPUSampler *draw_sampler = nullptr;       // linear, wrap
    SDL_GPUSampler *filter_sampler = nullptr;     // linear, point mips, clamp
    SDL_GPUSampler *program_mask_sampler = nullptr;
    SDL_GPUSampler *point_sampler = nullptr;
    std::array<SamplerSlot, kSamplerSlots> samplers{};
    std::unordered_map<uint64_t, uint32_t> sampler_index;
    uint32_t next_sampler_slot = 0u;
    std::vector<SDL_GPUSampler *> retired_samplers;

    SDL_GPUBuffer *vertex_buffer = nullptr;
    SDL_GPUBuffer *index_buffer = nullptr;
    SDL_GPUTransferBuffer *vertex_transfer = nullptr;
    SDL_GPUTransferBuffer *index_transfer = nullptr;
    SDL_GPUTransferBuffer *texture_transfer = nullptr;
    uint32_t vertex_capacity = 0u, index_capacity = 0u;
    uint32_t vertex_used = 0u, index_used = 0u, texture_used = 0u;

    Segment segment;
    Segment count_segment;  // batched visibility-test count draws
    SDL_GPUCommandBuffer *command_buffer = nullptr;

    std::mutex shader_lock;
    std::condition_variable shader_ready;
    std::unordered_set<ShaderKey, ShaderKeyHash, ShaderKeyEqual> shaders_in_flight;
    std::unordered_map<ShaderKey, ShaderPair, ShaderKeyHash, ShaderKeyEqual> shaders;
    std::unordered_map<PipelineKey, SDL_GPUGraphicsPipeline *, PipelineKeyHash, PipelineKeyEqual> pipelines;
    std::thread precompile;
    std::atomic<bool> precompile_stop{false};

    std::vector<TextureEntry> textures = std::vector<TextureEntry>(kTextureSlots);
    std::unordered_multimap<uint32_t, uint32_t> texture_index;
    RecompD3dFingerprintMemo fingerprint_memo;
    uint32_t texture_count = 0u;
    uint32_t next_texture_slot = 0u;
    RecompTextureUpscaler upscaler;
    // Resources replaced while submitDraw or queued draws still bind them; released once safe.
    uint32_t defer_retire = 0u;
    std::vector<SDL_GPUTexture *> retired_textures;

    std::vector<RenderTargetEntry> render_targets;
    std::vector<DepthTargetEntry> depth_targets;
    uint64_t target_bytes = 0u;

    // SetGammaRamp applies when a frame is shown; guest reads stay uncorrected.
    bool gamma_enabled = false;
    float gamma_ramp[256][4]{};
    bool smaa = false;  // RECOMP_D3D_SMAA: post-process the output
    float sharpen = 0.0f;  // RECOMP_D3D_SHARPEN: CAS sharpness in the gamma pass, 0 for off
    /* RECOMP_D3D_AO: screen-space ambient occlusion (d3d_ao.h). SDL_GPU cannot
       sample or resolve a multisampled depth target, so with MSAA the main
       target's draws also write their depth to ao_copy (aoDepthCopy). */
    bool ao = false;
    bool ao_scene = false;   // this frame drew depth-tested geometry into the main target
    bool ao_done = false;    // the frame's occlusion has been baked into the main target
    bool ao_reported = false;
    float ao_projection[16]{};
    RecompAoFog ao_fog{};
    SDL_GPUGraphicsPipeline *ao_linear_z_pipeline = nullptr;  // half-res linear view depth
    SDL_GPUTexture *ao_linear_z_texture = nullptr;             // R16_FLOAT, read by the occlusion pass
    SDL_GPUGraphicsPipeline *ao_occlusion_pipeline = nullptr;
    SDL_GPUGraphicsPipeline *ao_blur_pipeline = nullptr;
    SDL_GPUGraphicsPipeline *ao_apply_pipeline = nullptr;
    SDL_GPUTexture *ao_texture[2]{};  // half size: occlusion, blurred
    SDL_GPUTexture *ao_copy = nullptr;           // R16_FLOAT (reversed) or R32_FLOAT at main samples
    SDL_GPUTexture *ao_copy_resolved = nullptr;  // ao_copy resolved, what occlusion reads
    SDL_GPUTextureFormat ao_copy_format = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;
    bool ao_copy_reversed = false;
    bool ao_depth_reversed = false;
    bool ao_copy_failed = false;
    DepthCopyState depth_copy_state = DepthCopyState::Discarded;  // ao_copy's, or ao_replay_depth's
    float last_depth_clear = 1.0f;
    /* RECOMP_D3D_AO_DEPTH_REPLAY (default on): with MSAA and no motion vectors,
       scene draws are drawn again, depth only, into this 1x depth at the
       occlusion size instead of writing ao_copy (aoReplayDepth). */
    bool ao_depth_replay = true;
    SDL_GPUTexture *ao_replay_depth = nullptr;
    SDL_GPUTextureFormat ao_replay_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    uint32_t ao_replay_width = 0u, ao_replay_height = 0u;
    uint32_t ao_width = 0u, ao_height = 0u;
    SDL_GPUSampleCount ao_samples = SDL_GPU_SAMPLECOUNT_1;  // the apply pipeline's
    /* RECOMP_D3D_MOTION_VECTORS, _JITTER and _MOTION_DEBUG (d3d_motion.h).
       With MSAA they read ambient occlusion's depth copy. */
    RecompMotionSettings motion;
    bool motion_scene = false;  // this frame drew a scene draw into the main target
    bool motion_done = false;   // the frame's vectors are written
    uint32_t motion_frame = 0u;  // presents so far, the jitter phase
    float motion_jitter[2]{};    // this frame's, in host pixels
    RecompMotionCamera motion_camera{}, motion_previous{};
    SDL_GPUGraphicsPipeline *motion_pipeline = nullptr;
    SDL_GPUGraphicsPipeline *motion_debug_pipeline = nullptr;
    SDL_GPUTexture *motion_texture = nullptr;  // R16G16_FLOAT at the main size
    uint32_t motion_width = 0u, motion_height = 0u;
    SDL_GPUSampleCount motion_samples = SDL_GPU_SAMPLECOUNT_1;  // the debug pipeline's
    SDL_GPUGraphicsPipeline *smaa_pipelines[3]{};  // edges, weights, blend
    SDL_GPUTexture *smaa_textures[5]{};  // edges, area, search, weights, output
    SDL_GPUTexture *smaa_stencil = nullptr;  // edges mark kept pixels in it, weights tests them
    SDL_GPUTextureFormat smaa_stencil_format = SDL_GPU_TEXTUREFORMAT_INVALID;
    SDL_GPUGraphicsPipeline *gamma_pipeline = nullptr;
    SDL_GPUTexture *gamma_target = nullptr;
    SDL_GPUGraphicsPipeline *msaa_copy_pipeline = nullptr;
    SDL_GPUSampleCount msaa_copy_samples = SDL_GPU_SAMPLECOUNT_1;

    // Per-presenter quality request state (copied from pending_quality_request on creation).
    std::mutex quality_lock;
    QualityRequest quality_request;
    unsigned quality_applied = 0u;
    bool immediate_present_applied = false;

    // The target scale of the last clear or draw: a visibility test's scale.
    LastBoundScale last_bound;
    bool visibility_open = false;
    VisibilityQuery visibility_active;
    std::vector<VisibilityQuery> visibility_pending;
    std::vector<VisibilityQuery> visibility_free;

    uint32_t present_count = 0u;
    uint32_t draw_count = 0u;
    // Slope-biased draws on a scaled target, and their indices, since the last performance line.
    uint32_t scaled_bias_draws = 0u, scaled_bias_indices = 0u;
    // RECOMP_D3D_NATIVE_DEPTH_BIAS: the rasterizer applies their slope bias instead of SV_Depth.
    bool native_depth_bias = false;
    bool performance_counter = false;
    std::chrono::steady_clock::time_point second_start{}, last_present{};
    uint32_t second_presents = 0u;
    double second_max_ms = 0.0;
    int64_t subframe_start_ns = 0;
    int64_t second_cpu_ns = 0;
    int64_t second_gpu_wait_ns = 0;
    int64_t second_sleep_ns = 0;
    unsigned frame_dump_count = 0u;
    uint64_t next_frame_dump_ms = 0u;
    const char *draw_log_trigger = nullptr;
    bool draw_log_active = false;
    unsigned draw_log_index = 0u;
};

namespace {

RecompD3dPresenter *active_presenter;
std::atomic<bool> immediate_present{false};

/* Pending quality request arriving before d3d_backend_create, copied into the
   presenter on creation (also synchronizes set_quality against create/destroy). */
std::mutex pending_quality_lock;
bool pending_quality_set = false;
QualityRequest pending_quality_request;


uint32_t presentClientWidth(const RecompD3dPresenter *presenter, uint64_t height)
{
    return recompD3dPresentClientWidth(presenter->widescreen, presenter->aspect_w, presenter->aspect_h, height);
}

uint32_t mainHeight(const RecompD3dPresenter *presenter)
{
    return recompD3dMainHeight(presenter->config.height, presenter->scale);
}

uint32_t mainWidth(const RecompD3dPresenter *presenter)
{
    return recompD3dMainWidth(presenter->config.width, presenter->config.height, presenter->scale,
        presenter->widescreen, presenter->aspect_w, presenter->aspect_h);
}

uint32_t scaledSize(const RecompD3dPresenter *presenter, uint32_t guest)
{
    return recompD3dScaledSize(guest, presenter->scale, kMaxTextureSize);
}

uint32_t mipLevels(uint32_t width, uint32_t height)
{
    uint32_t levels = 1u;
    while (((std::max)(width, height) >> levels) != 0u) ++levels;
    return levels;
}

uint32_t sampleCount(SDL_GPUSampleCount samples)
{
    switch (samples) {
    case SDL_GPU_SAMPLECOUNT_2: return 2u;
    case SDL_GPU_SAMPLECOUNT_4: return 4u;
    case SDL_GPU_SAMPLECOUNT_8: return 8u;
    default: return 1u;
    }
}

// The guest paces itself to 60 Hz. On Linux (gamescope on the Steam Deck),
// MAILBOX presents without a second wait for the swapchain.
bool preferMailbox(bool immediate)
{
#ifdef __linux__
    (void)immediate;
    return true;
#else
    return immediate;
#endif
}

// steady_clock now, in nanoseconds since its epoch, as recomp_d3d_sleep_until takes it.
long long steadyNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// VRR presents IMMEDIATE and paces itself, so it outranks immediate_present, as in the D3D11 backend.
SDL_GPUPresentMode presentMode(RecompD3dPresenter *presenter, bool immediate)
{
    if (presenter->vrr) return SDL_GPU_PRESENTMODE_IMMEDIATE;
    return preferMailbox(immediate) &&
            SDL_WindowSupportsGPUPresentMode(presenter->device, presenter->window, SDL_GPU_PRESENTMODE_MAILBOX)
        ? SDL_GPU_PRESENTMODE_MAILBOX : SDL_GPU_PRESENTMODE_VSYNC;
}

SDL_GPUPresentMode presentMode(RecompD3dPresenter *presenter)
{
    return presentMode(presenter, immediate_present.load(std::memory_order_relaxed));
}

SDL_GPUCommandBuffer *commandBuffer(RecompD3dPresenter *presenter)
{
    if (presenter->command_buffer == nullptr) {
        presenter->command_buffer = SDL_AcquireGPUCommandBuffer(presenter->device);
    }
    return presenter->command_buffer;
}

void submitCommands(RecompD3dPresenter *presenter)
{
    if (presenter->command_buffer != nullptr) {
        SDL_SubmitGPUCommandBuffer(presenter->command_buffer);
        presenter->command_buffer = nullptr;
    }
}

SDL_GPUTexture *createTexture(RecompD3dPresenter *presenter, SDL_GPUTextureType type,
    SDL_GPUTextureFormat format, SDL_GPUTextureUsageFlags usage, uint32_t width, uint32_t height,
    uint32_t depth = 1u, uint32_t levels = 1u, SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1,
    float clear_alpha = 0.0f)
{
    SDL_GPUTextureCreateInfo info{};
    info.type = type;
    info.format = format;
    info.usage = usage;
    info.width = width;
    info.height = height;
    info.layer_count_or_depth = depth;
    info.num_levels = levels;
    info.sample_count = samples;
    /* Direct3D 12 fast-clears only to the value a target was created with, zero
       by default. The guest clears depth to 1 and opaque colour alpha to 1. */
    const bool depth_target = (usage & SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET) != 0u;
    if (depth_target || clear_alpha != 0.0f) {
        info.props = SDL_CreateProperties();
        if (depth_target) SDL_SetFloatProperty(info.props, SDL_PROP_GPU_TEXTURE_CREATE_D3D12_CLEAR_DEPTH_FLOAT, 1.0f);
        else SDL_SetFloatProperty(info.props, SDL_PROP_GPU_TEXTURE_CREATE_D3D12_CLEAR_A_FLOAT, clear_alpha);
    }
    SDL_GPUTexture *texture = SDL_CreateGPUTexture(presenter->device, &info);
    if (info.props != 0u) SDL_DestroyProperties(info.props);
    return texture;
}

/* The mip whose texels cover the window's pixels, so the blit averages what it
   drops instead of taking one bilinear tap from level 0. Below 2x a bilinear tap
   already reads every pixel; D3D11's trilinear sample blends two levels instead. */
uint32_t presentMipLevel(uint32_t width, uint32_t height,
    uint32_t destination_width, uint32_t destination_height)
{
    if (destination_width == 0u || destination_height == 0u) return 0u;
    const float ratio = (std::max)(static_cast<float>(width) / destination_width,
        static_cast<float>(height) / destination_height);
    if (ratio < 2.0f) return 0u;
    const uint32_t last = mipLevels(width, height) - 1u;
    return (std::min)(static_cast<uint32_t>(std::floor(std::log2(ratio))), last);
}

/* The window blit's source: level 0 of the picture, or for a window at least 2x
   smaller, a mip of a main-sized copy (released by applyQuality like gamma_target). */
SDL_GPUBlitRegion presentSource(RecompD3dPresenter *presenter, SDL_GPUCommandBuffer *commands,
    SDL_GPUTexture *shown, uint32_t window_width, uint32_t window_height)
{
    SDL_GPUBlitRegion source{};
    source.texture = shown;
    source.w = mainWidth(presenter);
    source.h = mainHeight(presenter);
    const uint32_t mip = presentMipLevel(source.w, source.h, window_width, window_height);
    if (mip == 0u) {
        if (presenter->present_texture != nullptr) {
            SDL_ReleaseGPUTexture(presenter->device, presenter->present_texture);
            presenter->present_texture = nullptr;
        }
        return source;
    }
    if (presenter->present_texture == nullptr) {
        presenter->present_texture = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D,
            SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
            SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET,
            source.w, source.h, 1u, mipLevels(source.w, source.h));
    }
    if (presenter->present_texture == nullptr) {
        static bool reported;
        if (!reported) {
            reported = true;
            std::fprintf(stderr, "recomp d3d presenter: present mips unavailable: %s\n", SDL_GetError());
        }
        return source;
    }
    SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands);
    if (pass == nullptr) return source;
    const SDL_GPUTextureLocation copy_source{shown, 0u, 0u, 0u, 0u, 0u};
    const SDL_GPUTextureLocation copy_destination{presenter->present_texture, 0u, 0u, 0u, 0u, 0u};
    SDL_CopyGPUTextureToTexture(pass, &copy_source, &copy_destination, source.w, source.h, 1u, false);
    SDL_EndGPUCopyPass(pass);
    SDL_GenerateMipmapsForGPUTexture(commands, presenter->present_texture);
    source.texture = presenter->present_texture;
    source.mip_level = mip;
    source.w = (std::max)(source.w >> mip, 1u);
    source.h = (std::max)(source.h >> mip, 1u);
    return source;
}

void clearTexture(RecompD3dPresenter *presenter, SDL_GPUTexture *color, const SDL_FColor *clear_color,
    SDL_GPUTexture *depth, const float *clear_depth, const uint8_t *clear_stencil);

void queueColorClear(RecompD3dPresenter *presenter, SDL_GPUTexture *texture, const SDL_FColor &color)
{
    if (texture == nullptr) return;
    for (auto &entry : presenter->pending_color_clears) {
        if (entry.texture == texture) {
            entry.color = color;
            return;
        }
    }
    presenter->pending_color_clears.push_back({texture, color});
}

void queueDepthClear(RecompD3dPresenter *presenter, SDL_GPUTexture *texture,
    bool clear_depth, float z, bool clear_stencil, uint8_t stencil)
{
    if (texture == nullptr || (!clear_depth && !clear_stencil)) return;
    for (auto &entry : presenter->pending_depth_clears) {
        if (entry.texture == texture) {
            if (clear_depth) {
                entry.clear_depth = true;
                entry.z = z;
            }
            if (clear_stencil) {
                entry.clear_stencil = true;
                entry.stencil = stencil;
            }
            return;
        }
    }
    presenter->pending_depth_clears.push_back({texture, clear_depth, z, clear_stencil, stencil});
}

bool takeColorClear(RecompD3dPresenter *presenter, SDL_GPUTexture *texture, SDL_FColor &color)
{
    if (texture == nullptr) return false;
    auto &clears = presenter->pending_color_clears;
    for (auto it = clears.begin(); it != clears.end(); ++it) {
        if (it->texture == texture) {
            color = it->color;
            clears.erase(it);
            return true;
        }
    }
    return false;
}

bool takeDepthClear(RecompD3dPresenter *presenter, SDL_GPUTexture *texture,
    RecompD3dPresenter::PendingDepthClear &out)
{
    if (texture == nullptr) return false;
    auto &clears = presenter->pending_depth_clears;
    for (auto it = clears.begin(); it != clears.end(); ++it) {
        if (it->texture == texture) {
            out = *it;
            clears.erase(it);
            return true;
        }
    }
    return false;
}

void dropPendingClearFor(RecompD3dPresenter *presenter, SDL_GPUTexture *texture)
{
    if (texture == nullptr) return;
    SDL_FColor ignored_color{};
    takeColorClear(presenter, texture, ignored_color);
    RecompD3dPresenter::PendingDepthClear ignored_depth{};
    takeDepthClear(presenter, texture, ignored_depth);
}

void flushPendingClearFor(RecompD3dPresenter *presenter, SDL_GPUTexture *texture)
{
    if (texture == nullptr) return;
    SDL_FColor color{};
    if (takeColorClear(presenter, texture, color)) {
        clearTexture(presenter, texture, &color, nullptr, nullptr, nullptr);
    }
    RecompD3dPresenter::PendingDepthClear depth{};
    if (takeDepthClear(presenter, texture, depth)) {
        clearTexture(presenter, nullptr, nullptr, texture,
            depth.clear_depth ? &depth.z : nullptr,
            depth.clear_stencil ? &depth.stencil : nullptr);
    }
}

void flushAllPendingClears(RecompD3dPresenter *presenter)
{
    while (!presenter->pending_color_clears.empty()) {
        const auto entry = presenter->pending_color_clears.back();
        presenter->pending_color_clears.pop_back();
        clearTexture(presenter, entry.texture, &entry.color, nullptr, nullptr, nullptr);
    }
    while (!presenter->pending_depth_clears.empty()) {
        const auto entry = presenter->pending_depth_clears.back();
        presenter->pending_depth_clears.pop_back();
        clearTexture(presenter, nullptr, nullptr, entry.texture,
            entry.clear_depth ? &entry.z : nullptr,
            entry.clear_stencil ? &entry.stencil : nullptr);
    }
}

/* Resolves a multisampled color target into its single-sample twin with an
   empty pass that loads and resolves. When discard_msaa is true, the MSAA
   source is not stored back to VRAM. */
void resolveTarget(RecompD3dPresenter *presenter, SDL_GPUTexture *source, SDL_GPUTexture *destination,
    bool discard_msaa = false)
{
    flushPendingClearFor(presenter, source);
    dropPendingClearFor(presenter, destination);
    SDL_GPUColorTargetInfo color{};
    color.texture = source;
    color.load_op = SDL_GPU_LOADOP_LOAD;
    color.store_op = discard_msaa ? SDL_GPU_STOREOP_RESOLVE : SDL_GPU_STOREOP_RESOLVE_AND_STORE;
    color.resolve_texture = destination;
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commandBuffer(presenter), &color, 1, nullptr)) {
        SDL_EndGPURenderPass(pass);
    }
}

void flushSegment(RecompD3dPresenter *presenter);
void flushAllSegments(RecompD3dPresenter *presenter);
void applyQuality(RecompD3dPresenter *presenter);
void applyDisplayMode(RecompD3dPresenter *presenter);
void setWindowMode(RecompD3dPresenter *presenter, unsigned mode);
/* d3d_ao.h: runs before the frame's 2D layers and at PRESENT. */
void aoDrawBoundary(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout);
bool runAo(RecompD3dPresenter *presenter);
// d3d_ao_sdl.h: ambient occlusion's depth copy with MSAA.
void releaseAoCopy(RecompD3dPresenter *presenter);
SDL_GPUTexture *aoDepthCopy(RecompD3dPresenter *presenter, SDL_GPUTexture *color, SDL_GPUTexture *depth);
SDL_GPUTexture *aoReplayDepth(RecompD3dPresenter *presenter, SDL_GPUTexture *color, SDL_GPUTexture *depth);
bool aoDepthCopySource(std::string &hlsl, bool reversed);
void dropAoCopy(RecompD3dPresenter *presenter, SDL_GPUTexture *color, SDL_GPUTexture *depth);
void aoPrecompile(RecompD3dPresenter *presenter);
/* d3d_motion_sdl.h: records the camera, and writes the vectors at the first 2D draw. */
void releaseMotion(RecompD3dPresenter *presenter);
void motionDrawBoundary(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout);
bool runMotion(RecompD3dPresenter *presenter);
void clearMotion(RecompD3dPresenter *presenter);
bool motionJitters(const RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout);

void resolveMain(RecompD3dPresenter *presenter)
{
    flushPendingClearFor(presenter, presenter->main_color);
    if (presenter->main_resolved) return;
    if (presenter->main_resolve != presenter->main_color) {
        resolveTarget(presenter, presenter->main_color, presenter->main_resolve);
    }
    presenter->main_resolved = true;
}

void unindexTexture(RecompD3dPresenter *presenter, uint32_t slot)
{
    presenter->upscaler.cancel(presenter->textures[slot].upscale_job);
    presenter->textures[slot].upscale_job = 0u;
    const auto range = presenter->texture_index.equal_range(presenter->textures[slot].data);
    for (auto it = range.first; it != range.second; ++it) {
        if (it->second == slot) {
            presenter->texture_index.erase(it);
            return;
        }
    }
}

void retireTexture(RecompD3dPresenter *presenter, SDL_GPUTexture *&texture)
{
    if (texture != nullptr) presenter->retired_textures.push_back(texture);
    texture = nullptr;
}

struct RetireGuard {
    RecompD3dPresenter *presenter;
    explicit RetireGuard(RecompD3dPresenter *p) : presenter(p) { ++presenter->defer_retire; }
    ~RetireGuard() { --presenter->defer_retire; }
};

void releaseRetiredResources(RecompD3dPresenter *presenter)
{
    if (presenter->defer_retire != 0u) return;
    for (SDL_GPUTexture *texture : presenter->retired_textures) {
        SDL_ReleaseGPUTexture(presenter->device, texture);
    }
    presenter->retired_textures.clear();
    for (SDL_GPUSampler *sampler : presenter->retired_samplers) {
        SDL_ReleaseGPUSampler(presenter->device, sampler);
    }
    presenter->retired_samplers.clear();
}

RenderTargetEntry *findRenderTarget(RecompD3dPresenter *presenter, const RecompD3dTextureDesc &desc)
{
    if (desc.volume_depth != 0u) return nullptr;
    for (RenderTargetEntry &entry : presenter->render_targets) {
        if (entry.desc.data == desc.data && entry.desc.format_byte == desc.format_byte &&
            entry.desc.width == desc.width && entry.desc.height == desc.height) {
            return &entry;
        }
    }
    return nullptr;
}

RecompD3dPresenterError lookupDepthTarget(RecompD3dPresenter *presenter,
    const RecompD3dPresenterTarget &target, uint32_t color_width, uint32_t color_height,
    uint32_t host_width, uint32_t host_height, SDL_GPUTexture *&texture)
{
    texture = nullptr;
    if (target.no_depth) return RECOMP_D3D_PRESENTER_OK;
    const RecompD3dTextureDesc &desc = target.depth;
    const uint32_t width = target.custom_depth ? desc.width : presenter->config.width;
    const uint32_t height = target.custom_depth ? desc.height : presenter->config.height;
    if (width != color_width || height != color_height) {
        std::fprintf(stderr,
            "recomp d3d presenter: target size mismatch "
            "color=0x%08X fmt=0x%02X size=%ux%u "
            "depth=0x%08X fmt=0x%02X size=%ux%u custom_depth=%d\n",
            target.color.data, target.color.format_byte, color_width, color_height,
            desc.data, desc.format_byte, width, height, target.custom_depth ? 1 : 0);
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (!target.custom_depth) {
        texture = presenter->main_depth;
        return RECOMP_D3D_PRESENTER_OK;
    }
    if (!desc.depth || desc.data == 0u || width == 0u || height == 0u ||
        width > kMaxTextureSize || height > kMaxTextureSize ||
        (desc.format_byte != 0x2au && desc.format_byte != 0x2eu)) {
        std::fprintf(stderr,
            "recomp d3d presenter: unsupported depth target data=0x%08X "
            "fmt=0x%02X size=%ux%u depth=%d\n",
            desc.data, desc.format_byte, width, height, desc.depth ? 1 : 0);
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    /* A custom depth bound with the main target must match its host size and samples. */
    const bool host_main = color_width == presenter->config.width &&
        color_height == presenter->config.height &&
        (presenter->scale != 1.0f || presenter->msaa_count > 1u);
    const SDL_GPUSampleCount samples = host_main ? presenter->msaa : SDL_GPU_SAMPLECOUNT_1;
    for (const DepthTargetEntry &entry : presenter->depth_targets) {
        if (entry.desc.data == desc.data && entry.desc.format_byte == desc.format_byte &&
            entry.desc.width == width && entry.desc.height == height &&
            entry.host_main == host_main && entry.host_width == host_width) {
            texture = entry.texture;
            return RECOMP_D3D_PRESENTER_OK;
        }
    }
    // Like the main color target, a main-sized depth is outside the offscreen budget.
    const uint64_t bytes = host_main ? 0u : static_cast<uint64_t>(width) * height * 4u * sampleCount(samples);
    if (bytes > kTargetByteLimit - presenter->target_bytes) {
        std::fprintf(stderr, "recomp d3d presenter: target memory budget exhausted\n");
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }
    texture = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, presenter->depth_format,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET, host_width, host_height, 1u, 1u, samples);
    if (texture == nullptr) {
        std::fprintf(stderr,
            "recomp d3d presenter: depth target create failed data=0x%08X fmt=0x%02X size=%ux%u: %s\n",
            desc.data, desc.format_byte, width, height, SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    presenter->depth_targets.push_back({desc, texture, host_main, bytes, host_width});
    presenter->target_bytes += bytes;
    std::fprintf(stderr, "recomp d3d presenter: depth target data=0x%08X fmt=0x%02X size=%ux%u\n",
        desc.data, desc.format_byte, host_width, host_height);
    return RECOMP_D3D_PRESENTER_OK;
}

void releaseColorTarget(RecompD3dPresenter *presenter, SDL_GPUTexture *&render, SDL_GPUTexture *&resolve)
{
    if (resolve != nullptr && resolve != render) SDL_ReleaseGPUTexture(presenter->device, resolve);
    if (render != nullptr) SDL_ReleaseGPUTexture(presenter->device, render);
    render = resolve = nullptr;
}

/* A colour target and, when multisampled, the texture it resolves to (the
   target itself otherwise). False, keeping neither, when one fails. */
bool createColorTarget(RecompD3dPresenter *presenter, uint32_t width, uint32_t height,
    SDL_GPUSampleCount samples, SDL_GPUTexture *&render, SDL_GPUTexture *&resolve, float clear_alpha = 0.0f)
{
    const bool multisampled = samples != SDL_GPU_SAMPLECOUNT_1;
    render = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
        SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | (multisampled ? 0u : SDL_GPU_TEXTUREUSAGE_SAMPLER),
        width, height, 1u, 1u, samples, clear_alpha);
    resolve = !multisampled ? render : createTexture(presenter, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        width, height);
    if (render != nullptr && resolve != nullptr) return true;
    releaseColorTarget(presenter, render, resolve);
    return false;
}

/* The main colour target, its resolve and its depth. */
bool createMainTargets(RecompD3dPresenter *presenter, uint32_t width, uint32_t height, SDL_GPUSampleCount msaa,
    SDL_GPUTexture *&color, SDL_GPUTexture *&resolve, SDL_GPUTexture *&depth)
{
    depth = nullptr;
    // The X8R8G8B8 back buffer clears with alpha 1 (recomp_d3d8_submit); its colour varies.
    if (!createColorTarget(presenter, width, height, msaa, color, resolve, 1.0f)) return false;
    // Ambient occlusion samples the depth, which needs a single sample to bind.
    depth = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, presenter->depth_format,
        SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET |
            (msaa == SDL_GPU_SAMPLECOUNT_1 ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0u),
        width, height, 1u, 1u, msaa);
    if (depth != nullptr) return true;
    releaseColorTarget(presenter, color, resolve);
    return false;
}

void blitPicture(RecompD3dPresenter *presenter, SDL_GPUTexture *source, uint32_t source_width,
    uint32_t source_height, SDL_GPUTexture *destination, uint32_t width, uint32_t height);
void seedMsaaTarget(RecompD3dPresenter *presenter, SDL_GPUTexture *source,
    SDL_GPUTexture *render, SDL_GPUTexture *resolve, uint32_t width, uint32_t height);

RecompD3dPresenterError bindTarget(RecompD3dPresenter *presenter,
    const RecompD3dPresenterTarget &target, BoundTarget &bound)
{
    bound = {};
    bound.color = presenter->main_color;
    uint32_t width = presenter->config.width, height = presenter->config.height;
    uint32_t host_width = mainWidth(presenter), host_height = mainHeight(presenter);
    /* Full-frame offscreen targets match the main depth's dimensions and samples
       only when bound with depth; depthless full-frame targets (post-process /
       back-buffer snapshots) stay 1x to avoid wasted 4K MSAA storage and resolves. */
    const bool host_main = !target.offscreen ||
        (target.color.width == width && target.color.height == height);
    const bool need_msaa = !target.offscreen || (host_main && !target.no_depth);
    const SDL_GPUSampleCount samples = need_msaa ? presenter->msaa : SDL_GPU_SAMPLECOUNT_1;

    if (target.offscreen) {
        const RecompD3dTextureDesc &desc = target.color;
        if (desc.depth || desc.data == 0u || desc.width == 0u || desc.height == 0u ||
            desc.width > kMaxTextureSize || desc.height > kMaxTextureSize ||
            (desc.format_byte != RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8 && desc.format_byte != 0x07u &&
             desc.format_byte != 0x12u)) {
            std::fprintf(stderr,
                "recomp d3d presenter: unsupported target data=0x%08X fmt=0x%02X size=%ux%u no_depth=%d\n",
                desc.data, desc.format_byte, desc.width, desc.height, target.no_depth ? 1 : 0);
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        RenderTargetEntry *entry = findRenderTarget(presenter, desc);
        if (entry == nullptr) {
            const bool scaled = !host_main && target.custom_depth;
            host_width = scaled ? scaledSize(presenter, desc.width) : host_main ? host_width : desc.width;
            host_height = scaled ? scaledSize(presenter, desc.height) : host_main ? host_height : desc.height;
            // Budget guest storage, as with main-sized depth; quality must not reduce capacity.
            const uint64_t bytes = static_cast<uint64_t>(desc.width) * desc.height * 4u;
            if (bytes > kTargetByteLimit - presenter->target_bytes) {
                std::fprintf(stderr, "recomp d3d presenter: target memory budget exhausted\n");
                return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
            }
            RenderTargetEntry created{};
            created.desc = desc;
            created.multisampled = samples != SDL_GPU_SAMPLECOUNT_1;
            created.samples = samples;
            created.bytes = bytes;
            created.host_width = host_width;
            created.host_height = host_height;
            created.scaled = scaled;
            created.uses_depth = !target.no_depth;
            if (!createColorTarget(presenter, host_width, host_height, samples, created.render, created.resolve)) {
                std::fprintf(stderr,
                    "recomp d3d presenter: render target create failed data=0x%08X fmt=0x%02X size=%ux%u: %s\n",
                    desc.data, desc.format_byte, desc.width, desc.height, SDL_GetError());
                return RECOMP_D3D_PRESENTER_HOST_FAILURE;
            }
            presenter->render_targets.push_back(created);
            presenter->target_bytes += bytes;
            entry = &presenter->render_targets.back();
            // X8R8G8B8 samples alpha as 1, even before the guest's first clear.
            if (desc.format_byte == 0x07u) {
                const SDL_FColor opaque = {0.0f, 0.0f, 0.0f, 1.0f};
                queueColorClear(presenter, entry->render, opaque);
            }
            std::fprintf(stderr, "recomp d3d presenter: render target data=0x%08X fmt=0x%02X size=%ux%u\n",
                desc.data, desc.format_byte, desc.width, desc.height);
        } else {
            if (!target.no_depth) entry->uses_depth = true;
            if (need_msaa && !entry->multisampled && presenter->msaa != SDL_GPU_SAMPLECOUNT_1) {
                // Target started depthless at 1x and is now bound with main-sized depth: upgrade to MSAA.
                if (presenter->segment.color == entry->render) flushSegment(presenter);
                SDL_GPUTexture *render = nullptr, *resolve = nullptr;
                if (!createColorTarget(presenter, entry->host_width, entry->host_height,
                        presenter->msaa, render, resolve)) {
                    std::fprintf(stderr,
                        "recomp d3d presenter: render target msaa upgrade failed data=0x%08X: %s\n",
                        desc.data, SDL_GetError());
                    return RECOMP_D3D_PRESENTER_HOST_FAILURE;
                }
                bool had_clear = false;
                for (auto &pc : presenter->pending_color_clears) {
                    if (pc.texture == entry->render) {
                        pc.texture = render;
                        had_clear = true;
                        break;
                    }
                }
                if (!had_clear) {
                    seedMsaaTarget(presenter, entry->resolve, render, resolve,
                        entry->host_width, entry->host_height);
                }
                if (entry->resolve != nullptr && entry->resolve != entry->render) {
                    retireTexture(presenter, entry->resolve);
                }
                if (entry->render != nullptr) retireTexture(presenter, entry->render);
                entry->render = render;
                entry->resolve = resolve;
                entry->multisampled = true;
                entry->samples = presenter->msaa;
                entry->resolved = true;
                entry->draw_logged = false;
            }
        }
        bound.color = entry->render;
        bound.entry = entry;
        width = desc.width;
        height = desc.height;
        host_width = entry->host_width;
        host_height = entry->host_height;
    }
    const RecompD3dPresenterError depth = lookupDepthTarget(presenter, target, width, height,
        host_width, host_height, bound.depth);
    if (depth != RECOMP_D3D_PRESENTER_OK) return depth;
    bound.guest_width = width;
    bound.guest_height = height;
    bound.host_width = host_width;
    bound.host_height = host_height;
    bound.samples = target.offscreen ? bound.entry->samples : presenter->msaa;
    bound.scale_x = static_cast<float>(host_width) / width;
    bound.scale_y = static_cast<float>(host_height) / height;
    return RECOMP_D3D_PRESENTER_OK;
}

void markMainWritten(RecompD3dPresenter *presenter)
{
    presenter->main_resolved = presenter->main_resolve == presenter->main_color;
    presenter->back_buffer_copy_dirty = true;
}

/* Marks a bound target written, so its next sampling resolves it first. */
void markWritten(RecompD3dPresenter *presenter, const BoundTarget &bound)
{
    if (bound.entry != nullptr) bound.entry->resolved = !bound.entry->multisampled;
    else markMainWritten(presenter);
}

SDL_GPUSamplerAddressMode hostAddressMode(uint32_t mode)
{
    /* Xbox D3DTADDRESS WRAP, MIRROR, CLAMP, BORDER, CLAMPTOEDGE. SDL_GPU has no
       border color; the draw adapter stops on BORDER before it gets here. */
    switch (mode) {
    case 2u: return SDL_GPU_SAMPLERADDRESSMODE_MIRRORED_REPEAT;
    case 3u:
    case 4u:
    case 5u: return SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE;
    default: return SDL_GPU_SAMPLERADDRESSMODE_REPEAT;
    }
}

SDL_GPUSampler *createSampler(RecompD3dPresenter *presenter, SDL_GPUSamplerAddressMode u,
    SDL_GPUSamplerAddressMode v, SDL_GPUSamplerAddressMode w, bool point_min_filter,
    bool point_mag_filter, bool point_mip_filter, float bias,
    SDL_GPUFilter filter = SDL_GPU_FILTER_LINEAR)
{
    SDL_GPUSamplerCreateInfo info{};
    info.min_filter = point_min_filter ? SDL_GPU_FILTER_NEAREST : filter;
    info.mag_filter = point_mag_filter ? SDL_GPU_FILTER_NEAREST : filter;
    info.mipmap_mode = point_mip_filter ? SDL_GPU_SAMPLERMIPMAPMODE_NEAREST : SDL_GPU_SAMPLERMIPMAPMODE_LINEAR;
    info.address_mode_u = u;
    info.address_mode_v = v;
    info.address_mode_w = w;
    info.mip_lod_bias = bias;
    info.max_lod = 1000.0f;  // the zero default would sample only the base mip level
    return SDL_CreateGPUSampler(presenter->device, &info);
}

uint64_t samplerKey(SDL_GPUSamplerAddressMode u, SDL_GPUSamplerAddressMode v,
    SDL_GPUSamplerAddressMode w, bool point_min_filter, bool point_mag_filter,
    bool point_mip_filter, int32_t bias_q8)
{
    const uint32_t lo = static_cast<uint32_t>(u) | (static_cast<uint32_t>(v) << 4u) |
        (static_cast<uint32_t>(w) << 8u) | (point_min_filter ? 0x1000u : 0u) |
        (point_mag_filter ? 0x2000u : 0u) | (point_mip_filter ? 0x4000u : 0u);
    return (static_cast<uint64_t>(static_cast<uint32_t>(bias_q8)) << 32u) | lo;
}

/* Zero-initialized draw commands keep the linear/wrap sampler. Bias is quantized
   to 1/256 steps (matching Xbox 4.8 encoding) and stored in a bounded 128-slot
   FIFO + hash map with deferred retirement so animated bias stays below Vulkan's
   sampler limit. */
SDL_GPUSampler *lookupDrawSampler(RecompD3dPresenter *presenter, uint32_t address_u, uint32_t address_v,
    bool point_min_filter, bool point_mag_filter, bool point_mip_filter, float bias,
    uint32_t address_w = 1u)
{
    const SDL_GPUSamplerAddressMode u = hostAddressMode(address_u), v = hostAddressMode(address_v),
        w = hostAddressMode(address_w);
    const int32_t bias_q8 = static_cast<int32_t>(std::lround(bias * 256.0f));
    const float quantized_bias = static_cast<float>(bias_q8) / 256.0f;
    if (u == SDL_GPU_SAMPLERADDRESSMODE_REPEAT && v == SDL_GPU_SAMPLERADDRESSMODE_REPEAT &&
        w == SDL_GPU_SAMPLERADDRESSMODE_REPEAT && !point_min_filter && !point_mag_filter &&
        !point_mip_filter && bias_q8 == 0) {
        return presenter->draw_sampler;
    }
    const uint64_t key = samplerKey(u, v, w, point_min_filter, point_mag_filter, point_mip_filter, bias_q8);
    const auto found = presenter->sampler_index.find(key);
    if (found != presenter->sampler_index.end()) {
        return presenter->samplers[found->second].sampler;
    }
    SDL_GPUSampler *sampler = createSampler(presenter, u, v, w, point_min_filter, point_mag_filter,
        point_mip_filter, quantized_bias);
    if (sampler == nullptr) return nullptr;
    const uint32_t slot = presenter->next_sampler_slot;
    presenter->next_sampler_slot = (slot + 1u) % kSamplerSlots;
    SamplerSlot &entry = presenter->samplers[slot];
    if (entry.used) {
        presenter->sampler_index.erase(entry.key);
        if (entry.sampler != nullptr) presenter->retired_samplers.push_back(entry.sampler);
    }
    entry = {true, key, sampler};
    presenter->sampler_index[key] = slot;
    return sampler;
}

/* Xbox block-compressed formats map straight onto the host equivalents. A8
   becomes white BGRA, as NV2A supplies white RGB with it. */
SDL_GPUTextureFormat hostTextureFormat(uint32_t format_byte)
{
    switch (format_byte) {
    case RECOMP_D3D_TEXTURE_FORMAT_DXT1: return SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_DXT3: return SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_DXT5: return SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_P8:
    case RECOMP_D3D_TEXTURE_FORMAT_A8: return SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    case 0x28u:
        /* V8U8: U in the low byte, V in the high byte, read signed.
           shortcut: SNORM scale is unverified against NV2A, as on D3D11. */
        return SDL_GPU_TEXTUREFORMAT_R8G8_SNORM;
    default: return SDL_GPU_TEXTUREFORMAT_INVALID;
    }
}

/* Uploads one region of bytes, rows packed at pixels_per_row texels. They stage
   in one transfer buffer, cycled when it is full: a stage change uploads
   hundreds of mip levels in one frame, and a transfer buffer for each took
   0.1 ms to make and, two presents later, a long submit to free. */
bool uploadTexture(RecompD3dPresenter *presenter, SDL_GPUTexture *texture, const void *bytes,
    uint32_t size, uint32_t level, uint32_t width, uint32_t height, uint32_t depth = 1u,
    uint32_t pixels_per_row = 0u)
{
    const bool staged = size <= kTextureStagingBytes;
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, staged ? kTextureStagingBytes : size, 0};
    SDL_GPUTransferBuffer *&staging = presenter->texture_transfer;
    if (staged && staging == nullptr) staging = SDL_CreateGPUTransferBuffer(presenter->device, &info);
    SDL_GPUTransferBuffer *transfer = staged ? staging : SDL_CreateGPUTransferBuffer(presenter->device, &info);
    if (transfer == nullptr) return false;
    // D3D12 copies texels from 512-byte offsets; SDL moves any other upload to a temporary buffer.
    uint32_t offset = staged ? (presenter->texture_used + 511u) & ~511u : 0u;
    if (offset + size > info.size) offset = 0u;
    // Offset 0 starts the staging buffer again; cycling it keeps the bytes that recorded uploads still read.
    auto *mapped = static_cast<uint8_t *>(SDL_MapGPUTransferBuffer(presenter->device, transfer, staged && offset == 0u));
    SDL_GPUCopyPass *pass = nullptr;
    if (mapped != nullptr) {
        std::memcpy(mapped + offset, bytes, size);
        SDL_UnmapGPUTransferBuffer(presenter->device, transfer);
        pass = SDL_BeginGPUCopyPass(commandBuffer(presenter));
    }
    if (pass != nullptr) {
        SDL_GPUTextureTransferInfo source{transfer, offset, pixels_per_row, depth > 1u ? height : 0u};
        SDL_GPUTextureRegion region{texture, level, 0u, 0u, 0u, 0u, width, height, depth};
        SDL_UploadToGPUTexture(pass, &source, &region, false);
        SDL_EndGPUCopyPass(pass);
    }
    // A failed map at offset 0 did not cycle, so the next upload must start again too.
    if (staged && mapped != nullptr) presenter->texture_used = offset + size;
    else if (!staged) SDL_ReleaseGPUTransferBuffer(presenter->device, transfer);
    return pass != nullptr;
}

/* Copies the guest back buffer (resolving it) into a snapshot texture. */
void copyGuestBuffer(RecompD3dPresenter *presenter, SDL_GPUTexture *target, bool mips = true)
{
    resolveMain(presenter);
    if (SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commandBuffer(presenter))) {
        SDL_GPUTextureLocation source{presenter->main_resolve, 0u, 0u, 0u, 0u, 0u};
        SDL_GPUTextureLocation destination{target, 0u, 0u, 0u, 0u, 0u};
        SDL_CopyGPUTextureToTexture(pass, &source, &destination,
            mainWidth(presenter), mainHeight(presenter), 1u, false);
        SDL_EndGPUCopyPass(pass);
    }
    if (mips && presenter->copy_mips) SDL_GenerateMipmapsForGPUTexture(commandBuffer(presenter), target);
}

/* A main-sized offscreen target has the main target's host size, so the
   resolved frame copies whole into the view that draws sample. */
RecompD3dPresenterError submitCopyMainColor(RecompD3dPresenter *presenter, const RecompD3dTextureDesc &destination)
{
    if (destination.width != presenter->config.width || destination.height != presenter->config.height)
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    // The snapshot keeps what the frame shows, so the scene is occluded first.
    if (presenter->ao && presenter->ao_scene && !presenter->ao_done) runAo(presenter);
    if (presenter->motion.vectors && presenter->motion_scene && !presenter->motion_done) runMotion(presenter);
    RecompD3dPresenterTarget target{};
    target.offscreen = true;
    target.no_depth = true;
    target.color = destination;
    BoundTarget bound;
    const RecompD3dPresenterError error = bindTarget(presenter, target, bound);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    // The snapshot must hold every queued draw to the back buffer.
    flushSegment(presenter);
    copyGuestBuffer(presenter, bound.entry->resolve, false);
    /* shortcut: with MSAA only the resolved view holds the copy, so a later draw
       into this target would resolve over it; copy the samples if a game does. */
    bound.entry->resolved = true;
    return RECOMP_D3D_PRESENTER_OK;
}

SDL_GPUTexture *lookupBackBufferTexture(RecompD3dPresenter *presenter,
    const RecompD3dTextureDesc &desc, bool previous_frame, bool want_mips = true)
{
    /* 3D scenes use a horizontally supersampled guest back buffer (1440x480
       for 720x480 output). The host keeps one resolved buffer, and linear
       UVs are normalised by the guest size, so whole multiples map onto it. */
    if (desc.format_byte != 0x12u || !desc.linear || desc.depth ||
        desc.width == 0u || desc.height == 0u ||
        desc.width % presenter->config.width != 0u ||
        desc.height % presenter->config.height != 0u) return nullptr;
    SDL_GPUTexture *&copy = previous_frame ? presenter->previous_frame : presenter->back_buffer_copy;
    bool &mips_valid = previous_frame ? presenter->previous_frame_mips_valid : presenter->back_buffer_mips_valid;
    const bool created = copy == nullptr;
    if (created) {
        /* An upscaled copy keeps mips so a guest downsample (the 256x256
           depth-of-field source) averages its footprint like the Xbox did. */
        const uint32_t levels = presenter->copy_mips
            ? mipLevels(mainWidth(presenter), mainHeight(presenter)) : 1u;
        copy = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM,
            SDL_GPU_TEXTUREUSAGE_SAMPLER | (levels > 1u ? SDL_GPU_TEXTUREUSAGE_COLOR_TARGET : 0u),
            mainWidth(presenter), mainHeight(presenter), 1u, levels);
        if (copy == nullptr) return nullptr;
        mips_valid = false;
    }
    /* Present refreshes the previous frame; until the first one, use this frame. */
    if (previous_frame && !created) {
        if (presenter->copy_mips && want_mips && !mips_valid) {
            SDL_GenerateMipmapsForGPUTexture(commandBuffer(presenter), copy);
            mips_valid = true;
        }
        return copy;
    }
    // The snapshot must hold every queued draw to the back buffer.
    if (presenter->segment.color == presenter->main_color && !presenter->segment.draws.empty())
        flushSegment(presenter);
    if (!previous_frame && !created && !presenter->back_buffer_copy_dirty) {
        if (presenter->copy_mips && want_mips && !mips_valid) {
            SDL_GenerateMipmapsForGPUTexture(commandBuffer(presenter), copy);
            mips_valid = true;
        }
        return copy;
    }
    copyGuestBuffer(presenter, copy, want_mips);
    if (!previous_frame) presenter->back_buffer_copy_dirty = false;
    mips_valid = want_mips && presenter->copy_mips;
    return copy;
}

RecompD3dDrawTextureTally draw_texture_tally;

#include "d3d_upscale_sdl.h"

/* 2D draws (pretransformed vertices: menus, fonts, the HUD) may take a copy
   of their texture redrawn larger by texture_upscale.cpp; only 32-bit
   swizzled art qualifies (A8R8G8B8, P8 and A8 unpack to BGRA). */
SDL_GPUTexture *lookupTexture(RecompD3dPresenter *presenter, const RecompD3dTextureSample &sample)
{
    const RecompD3dTextureDesc &desc = sample.desc;
    RecompD3dTextureLookupInfo info{};
    if (!recompD3dPrepareTextureLookup(sample, kMaxTextureSize, kMaxVolumeSize, info)) return nullptr;
    const bool volume = info.volume, palettized = info.palettized;
    const bool linear_bgra = info.linear_bgra, compressed = info.compressed;
    const uint32_t levels = info.levels;

    if (sample.is_backbuffer) {
        SDL_GPUTexture *texture = lookupBackBufferTexture(presenter, desc, sample.is_front_buffer);
        static bool reported;
        if (texture == nullptr && !reported) {
            reported = true;
            std::fprintf(stderr, "recomp d3d: frame-buffer texture %ux%u format=0x%x has no host view;"
                " the draw samples nothing\n", desc.width, desc.height, desc.format_byte);
        }
        return texture;
    }
    if (palettized && (sample.palette_bytes == nullptr || sample.palette_byte_count != kPaletteBytes)) {
        return nullptr;
    }
    if (RenderTargetEntry *entry = findRenderTarget(presenter, desc)) {
        // Full-frame effects sample one target many times per frame; resolve after writes only.
        if (presenter->segment.color == entry->render) flushSegment(presenter);
        if (entry->multisampled && !entry->resolved) {
            resolveTarget(presenter, entry->render, entry->resolve);
            entry->resolved = true;
        } else {
            flushPendingClearFor(presenter, entry->render);
        }
        return entry->resolve;
    }
    if (linear_bgra && !recompD3dValidateLinearBgra(desc, sample.bytes, sample.byte_count,
            kMaxTextureSize)) {
        return nullptr;
    }
    const uint32_t scale = sample.pretransformed && !volume && !compressed && !linear_bgra && !desc.linear &&
            hostTextureFormat(desc.format_byte) == SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM &&
            desc.width * 4u <= kMaxTextureSize && desc.height * 4u <= kMaxTextureSize
        ? recomp_texture_upscale_factor(desc.width, desc.height) : 1u;
    const auto cached = presenter->texture_index.equal_range(desc.data);
    const bool fingerprinted = !linear_bgra && sample.bytes != nullptr;
    const uint64_t fingerprint = sample.bytes != nullptr
        ? (linear_bgra ? recompD3dTextureFingerprint(sample.bytes, sample.byte_count)
                       : presenter->fingerprint_memo.lookup(sample.bytes, sample.byte_count))
        : 0u;
    for (auto it = cached.first; it != cached.second; ++it) {
        TextureEntry &entry = presenter->textures[it->second];
        if (entry.format_byte == desc.format_byte && entry.width == desc.width &&
            entry.height == desc.height && entry.volume_depth == desc.volume_depth &&
            entry.mip_levels == levels && entry.scale == scale &&
            (!palettized || std::memcmp(entry.palette, sample.palette_bytes, kPaletteBytes) == 0)) {
            if (fingerprinted && entry.fingerprint != fingerprint) {
                static unsigned reported;
                if (reported < 32u) {
                    ++reported;
                    std::fprintf(stderr, "recomp d3d presenter: texels changed data=0x%08X "
                        "fmt=0x%02X size=%ux%u\n", desc.data, desc.format_byte, desc.width, desc.height);
                }
                unindexTexture(presenter, it->second);
                retireTexture(presenter, entry.texture);
                entry.used = false;
                break;
            }
            if (linear_bgra && entry.fingerprint != fingerprint) {
                // Queued draws sampled the old pixels; record them before this upload.
                flushAllSegments(presenter);
                bool updated = false;
                if (desc.pitch == desc.width * 4u) {
                    updated = uploadTexture(presenter, entry.texture, sample.bytes,
                        desc.width * desc.height * 4u, 0u, desc.width, desc.height);
                } else {
                    std::vector<uint8_t> packed(static_cast<size_t>(desc.width) * desc.height * 4u);
                    for (uint32_t y = 0u; y < desc.height; ++y) {
                        std::memcpy(packed.data() + static_cast<size_t>(y) * desc.width * 4u,
                            static_cast<const uint8_t *>(sample.bytes) + static_cast<size_t>(y) * desc.pitch,
                            desc.width * 4u);
                    }
                    updated = uploadTexture(presenter, entry.texture, packed.data(),
                        static_cast<uint32_t>(packed.size()), 0u, desc.width, desc.height);
                }
                if (updated) entry.fingerprint = fingerprint;
            }
            if (entry.upscale_job != 0u) swapUpscaled(presenter, entry);
            return entry.texture;
        }
    }
    const SDL_GPUTextureFormat format = volume ? SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM
        : linear_bgra ? SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM : hostTextureFormat(desc.format_byte);
    if (format == SDL_GPU_TEXTUREFORMAT_INVALID || sample.bytes == nullptr ||
        sample.byte_count == 0u || (desc.linear && !linear_bgra)) {
        return nullptr;
    }

    const uint64_t pack_key = recompD3dTexturePackKey(sample, info);

    uint64_t upscale_job = 0u;
    bool upscale_inline = false;
    const auto storeTexture = [&](SDL_GPUTexture *created) -> SDL_GPUTexture * {
        const uint32_t slot = presenter->next_texture_slot;
        TextureEntry &entry = presenter->textures[slot];
        if (entry.used) unindexTexture(presenter, slot);
        retireTexture(presenter, entry.texture);
        entry.used = false;
        try {
            presenter->texture_index.emplace(desc.data, slot);
        } catch (const std::bad_alloc &) {
            presenter->upscaler.cancel(upscale_job);
            SDL_ReleaseGPUTexture(presenter->device, created);
            return nullptr;
        }
        presenter->next_texture_slot = (slot + 1u) % kTextureSlots;
        if (presenter->texture_count < kTextureSlots) ++presenter->texture_count;
        entry.used = true;
        entry.data = desc.data;
        entry.format_byte = desc.format_byte;
        entry.width = desc.width;
        entry.height = desc.height;
        entry.volume_depth = desc.volume_depth;
        entry.mip_levels = levels;
        if (palettized) std::memcpy(entry.palette, sample.palette_bytes, kPaletteBytes);
        entry.fingerprint = fingerprint;
        entry.scale = scale;
        entry.upscale_job = upscale_job;
        entry.texture = created;
        // Without an upscaler thread the copy is already done; a queued one waits for a later draw.
        if (upscale_inline && entry.upscale_job != 0u) swapUpscaled(presenter, entry);
        return entry.texture;
    };

    /* A replacement image wins over the guest copy and over xBRZ. A PNG gets
       a generated host mip chain; a DDS keeps the levels it carries. A
       PlayStation pad's built-in button art stands in when there is no pack
       image, or when the pack image fails to upload. A dump
       records the guest texture, so it skips the art. */
    for (const bool from_pack : {true, false}) {
        if (pack_key == 0u || (!from_pack && recomp_texture_pack_dumping())) break;
        RecompTexturePackImage replacement;
        bool found = false;
        try {
            found = from_pack ? recomp_texture_pack_find(pack_key, replacement)
                              : recomp_playstation_buttons_image(pack_key, desc.width, desc.height, replacement);
        } catch (const std::bad_alloc &) {
            found = false;
        }
        if (!found) continue;
        if (!replacement.levels.empty() && replacement.width != 0u && replacement.height != 0u) {
            SDL_GPUTextureFormat replacement_format = SDL_GPU_TEXTUREFORMAT_INVALID;
            switch (replacement.format) {
            case RECOMP_TEXTURE_PACK_BGRA8: replacement_format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM; break;
            case RECOMP_TEXTURE_PACK_BC1: replacement_format = SDL_GPU_TEXTUREFORMAT_BC1_RGBA_UNORM; break;
            case RECOMP_TEXTURE_PACK_BC2: replacement_format = SDL_GPU_TEXTUREFORMAT_BC2_RGBA_UNORM; break;
            case RECOMP_TEXTURE_PACK_BC3: replacement_format = SDL_GPU_TEXTUREFORMAT_BC3_RGBA_UNORM; break;
            }
            if (replacement_format != SDL_GPU_TEXTUREFORMAT_INVALID &&
                replacement.width <= kMaxTextureSize && replacement.height <= kMaxTextureSize) {
                uint32_t pack_levels = static_cast<uint32_t>(replacement.levels.size());
                if (replacement.generate_mips) {
                    pack_levels = 1u;
                    while ((std::max(replacement.width, replacement.height) >> pack_levels) != 0u)
                        ++pack_levels;
                }
                SDL_GPUTexture *pack_texture = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D,
                    replacement_format, replacement.generate_mips
                        ? SDL_GPU_TEXTUREUSAGE_SAMPLER | SDL_GPU_TEXTUREUSAGE_COLOR_TARGET
                        : SDL_GPU_TEXTUREUSAGE_SAMPLER,
                    replacement.width, replacement.height, 1u, pack_levels);
                if (pack_texture != nullptr) {
                    bool uploaded = true;
                    if (replacement.generate_mips) {
                        uploaded = uploadTexture(presenter, pack_texture,
                            replacement.levels[0].bytes.data(),
                            static_cast<uint32_t>(replacement.levels[0].bytes.size()), 0u,
                            replacement.width, replacement.height);
                        if (uploaded && pack_levels > 1u)
                            SDL_GenerateMipmapsForGPUTexture(commandBuffer(presenter), pack_texture);
                    } else {
                        for (uint32_t level = 0u; level < pack_levels && uploaded; ++level) {
                            const uint32_t width = std::max(replacement.width >> level, 1u);
                            const uint32_t height = std::max(replacement.height >> level, 1u);
                            uploaded = uploadTexture(presenter, pack_texture,
                                replacement.levels[level].bytes.data(),
                                static_cast<uint32_t>(replacement.levels[level].bytes.size()),
                                level, width, height);
                        }
                    }
                    if (uploaded) return storeTexture(pack_texture);
                    SDL_ReleaseGPUTexture(presenter->device, pack_texture);
                }
            }
            if (from_pack) recomp_texture_pack_reject(pack_key);
            else recompD3dReportPlayStationButtonFailure(pack_key);
        }
    }

    if (pack_key != 0u && recomp_texture_pack_dumping())
        recomp_texture_pack_dump(pack_key, desc.format_byte, desc.width, desc.height, levels,
            sample.bytes, sample.byte_count, palettized ? sample.palette_bytes : nullptr);

    std::vector<uint8_t> unpacked;
    /* Decodes one guest level into host order: its texels, rows packed. */
    const auto decodeLevel = [&](uint32_t level, std::vector<uint8_t> &texels,
                                 uint32_t &width, uint32_t &height) {
        RecompD3dTextureLevel guest{};
        if (!recomp_d3d_texture_uncompressed_level(&desc, level, &guest) ||
            static_cast<uint64_t>(guest.offset) + guest.bytes > sample.byte_count) return false;
        width = guest.width;
        height = guest.height;
        const auto *source = static_cast<const uint8_t *>(sample.bytes) + guest.offset;
        if (palettized) {
            std::vector<uint8_t> indices(static_cast<size_t>(width) * height);
            if (!recomp_d3d_texture_unswizzle(source, indices.data(), width, height, 1u)) return false;
            texels.resize(indices.size() * 4u);
            const auto *palette = static_cast<const uint8_t *>(sample.palette_bytes);
            for (size_t i = 0u; i < indices.size(); ++i) {
                /* Little-endian ARGB palette words are already BGRA bytes. */
                std::memcpy(texels.data() + i * 4u, palette + indices[i] * 4u, 4u);
            }
            return true;
        }
        const uint32_t texel_bytes = desc.bits_per_pixel / 8u;
        if (texel_bytes == 0u) return false;
        texels.resize(static_cast<size_t>(width) * height * texel_bytes);
        if (!recomp_d3d_texture_unswizzle(source, texels.data(), width, height, texel_bytes)) return false;
        if (desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8) {
            std::vector<uint8_t> white(texels.size() * 4u, 0xffu);
            for (size_t i = 0u; i < texels.size(); ++i) white[i * 4u + 3u] = texels[i];
            texels.swap(white);
        }
        return true;
    };

    if (volume) {
        if (!recompD3dUnswizzleVolumeRgba(sample.bytes, desc, unpacked)) return nullptr;
    } else if (linear_bgra) {
        if (desc.pitch != desc.width * 4u) {
            unpacked.resize(static_cast<size_t>(desc.width) * desc.height * 4u);
            for (uint32_t y = 0u; y < desc.height; ++y) {
                std::memcpy(unpacked.data() + static_cast<size_t>(y) * desc.width * 4u,
                    static_cast<const uint8_t *>(sample.bytes) + static_cast<size_t>(y) * desc.pitch,
                    desc.width * 4u);
            }
        }
    } else if (!compressed) {
        if (desc.width == 0u || desc.height == 0u ||
            desc.width > kMaxTextureSize || desc.height > kMaxTextureSize) return nullptr;
        uint32_t level_width = 0u, level_height = 0u;
        if (!decodeLevel(0u, unpacked, level_width, level_height)) return nullptr;
    }

    SDL_GPUTexture *texture = createTexture(presenter, volume ? SDL_GPU_TEXTURETYPE_3D : SDL_GPU_TEXTURETYPE_2D,
        format, SDL_GPU_TEXTUREUSAGE_SAMPLER, desc.width, desc.height, volume ? desc.volume_depth : 1u, levels);
    if (texture == nullptr) return nullptr;
    bool uploaded = true;
    if (compressed) {
        const uint32_t block_bytes = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1 ? 8u : 16u;
        uint32_t width = desc.width, height = desc.height, offset = 0u;
        for (uint32_t level = 0u; level < levels && uploaded; ++level) {
            const uint32_t size = ((width + 3u) / 4u) * block_bytes * ((height + 3u) / 4u);
            uploaded = uploadTexture(presenter, texture,
                static_cast<const uint8_t *>(sample.bytes) + offset, size, level, width, height);
            offset += size;
            width = width > 1u ? width / 2u : 1u;
            height = height > 1u ? height / 2u : 1u;
        }
    } else if (levels > 1u) {
        for (uint32_t level = 0u; level < levels && uploaded; ++level) {
            std::vector<uint8_t> level_texels;
            uint32_t width = 0u, height = 0u;
            uploaded = decodeLevel(level, level_texels, width, height) &&
                uploadTexture(presenter, texture, level_texels.data(),
                    static_cast<uint32_t>(level_texels.size()), level, width, height);
        }
    } else if (linear_bgra && unpacked.empty()) {
        uploaded = uploadTexture(presenter, texture, sample.bytes,
            desc.width * desc.height * 4u, 0u, desc.width, desc.height);
    } else {
        uploaded = uploadTexture(presenter, texture, unpacked.data(), static_cast<uint32_t>(unpacked.size()),
            0u, desc.width, desc.height, volume ? desc.volume_depth : 1u);
    }
    if (!uploaded) {
        SDL_ReleaseGPUTexture(presenter->device, texture);
        return nullptr;
    }
    if (levels == 1u && scale > 1u && unpacked.size() == static_cast<size_t>(desc.width) * desc.height * 4u) {
        try {
            upscale_job = presenter->upscaler.submit(std::move(unpacked), desc.width, desc.height, scale,
                &upscale_inline);
        } catch (const std::bad_alloc &) {
            upscale_job = 0u;
            upscale_inline = false;
        }
    }
    return storeTexture(texture);
}

/* ---- Shaders and pipelines ------------------------------------------------ */

SDL_GPUShader *createShader(RecompD3dPresenter *presenter, const std::string &hlsl, bool vertex,
    const std::vector<std::string> &defines, uint32_t samplers, uint32_t uniform_buffers,
    const char *entry = nullptr)
{
    const char *const entrypoint = entry != nullptr ? entry : (vertex ? "vs_main" : "ps_main");
    RecompCompiledShader compiled;
    std::string error;
    if (!recomp_shader_compile(hlsl, entrypoint, vertex, presenter->shader_target,
            defines, compiled, error)) {
        std::fprintf(stderr, "recomp d3d presenter: draw shader %s failed: %s\n",
            entrypoint, error.c_str());
        return nullptr;
    }
    SDL_GPUShaderCreateInfo info{};
    info.code = compiled.code.data();
    info.code_size = compiled.code.size();
    info.entrypoint = compiled.entry_point.c_str();
    info.format = presenter->shader_format;
    info.stage = vertex ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
    info.num_samplers = samplers;
    info.num_uniform_buffers = uniform_buffers;
    SDL_GPUShader *shader = SDL_CreateGPUShader(presenter->device, &info);
    if (shader == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: SDL rejected the %s shader: %s\n",
            vertex ? "vertex" : "fragment", SDL_GetError());
    }
    return shader;
}

/* Compiles a fullscreen-triangle VS+FS pair, builds one graphics pipeline for
   a single colour target, and releases the temporary shader objects. */
SDL_GPUGraphicsPipeline *createFullscreenPipeline(RecompD3dPresenter *presenter, const std::string &source,
    uint32_t samplers, uint32_t uniform_buffers, SDL_GPUTextureFormat format,
    const SDL_GPUColorTargetBlendState *blend = nullptr,
    SDL_GPUSampleCount samples = SDL_GPU_SAMPLECOUNT_1,
    const std::vector<std::string> &defines = {},
    const char *vs_entry = nullptr, const char *ps_entry = nullptr,
    SDL_GPUTextureFormat depth_stencil_format = SDL_GPU_TEXTUREFORMAT_INVALID,
    const SDL_GPUDepthStencilState *depth_stencil = nullptr)
{
    SDL_GPUShader *vertex = createShader(presenter, source, true, defines, 0u, 0u, vs_entry);
    SDL_GPUShader *fragment = vertex != nullptr
        ? createShader(presenter, source, false, defines, samplers, uniform_buffers, ps_entry) : nullptr;
    SDL_GPUGraphicsPipeline *pipeline = nullptr;
    if (fragment != nullptr) {
        SDL_GPUColorTargetDescription color{};
        color.format = format;
        if (blend != nullptr) color.blend_state = *blend;
        SDL_GPUGraphicsPipelineCreateInfo info{};
        info.vertex_shader = vertex;
        info.fragment_shader = fragment;
        info.primitive_type = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        info.multisample_state.sample_count = samples;
        info.target_info.color_target_descriptions = &color;
        info.target_info.num_color_targets = 1u;
        if (depth_stencil_format != SDL_GPU_TEXTUREFORMAT_INVALID) {
            info.target_info.has_depth_stencil_target = true;
            info.target_info.depth_stencil_format = depth_stencil_format;
            if (depth_stencil != nullptr) info.depth_stencil_state = *depth_stencil;
        }
        pipeline = SDL_CreateGPUGraphicsPipeline(presenter->device, &info);
    }
    if (vertex != nullptr) SDL_ReleaseGPUShader(presenter->device, vertex);
    if (fragment != nullptr) SDL_ReleaseGPUShader(presenter->device, fragment);
    return pipeline;
}

/* What a draw shader returns: its color, or for occlusion counting one per
   fragment that survives its discards, or its color with the depth it writes
   in a second target (aoDepthCopy: raw R32F or reversed 1-z R16F), or
   nothing but its discards (aoReplayDepth's depth-only pass). */
enum DrawOutput : uint8_t { kOutputShaded, kOutputOne, kOutputDepthCopy, kOutputDepthCopyR16, kOutputDepthOnly };

/* The key of a draw's depth-only shader: the depth it rasterizes, without
   the scaled bias's SV_Depth (a few ulps at the occlusion size) or lighting. */
RecompD3dDrawShaderKey depthOnlyKey(RecompD3dDrawShaderKey key)
{
    key.scaled_depth_bias = key.sample_depth_bias = false;
    key.per_pixel_lighting = false;
    return key;
}

void drawShaderUniformCounts(const RecompD3dDrawShaderKey &key, const RecompD3dVertexLayout &layout,
    bool msl, uint32_t &vs_buffers, uint32_t &ps_buffers)
{
    const bool lit_fvf = !key.coverage_only && !key.program_count && !layout.pretransformed &&
        layout.normal_offset != RECOMP_D3D_FVF_ABSENT && layout.diffuse_offset == RECOMP_D3D_FVF_ABSENT;
    if (!key.coverage_only && !key.program_count && layout.texcoord_offset != RECOMP_D3D_FVF_ABSENT) {
        vs_buffers = 4u;
    } else if (lit_fvf) {
        vs_buffers = 3u;
    } else if (key.program_count != 0u) {
        vs_buffers = 2u;
    } else {
        vs_buffers = 1u;
    }
    /* Only per-pixel lighting reads the lighting block in the fragment shader. */
    if (key.projected_stages) {
        ps_buffers = 4u;
    } else if (lit_fvf && key.per_pixel_lighting) {
        ps_buffers = 3u;
    } else {
        ps_buffers = msl ? 2u : 1u;
    }
}

/* The draw shader's HLSL for one key and output, with SDL_GPU's bindings and
   the defines the host compile needs. A GPU device is not needed to build it,
   so the build's precompile pass uses this too. Failures are cached by callers. */
bool drawShaderSource(const RecompD3dDrawShaderKey &draw_key, uint8_t output, uint32_t samples,
    RecompShaderTarget target, RecompD3dVertexLayout &layout, std::string &hlsl,
    std::vector<std::string> &defines)
{
    if (!recomp_d3d_draw_shader_source(draw_key, layout, hlsl)) {
        if (draw_key.program_count) {
            std::fprintf(stderr, "recomp d3d presenter: vertex program untranslated fvf=%03x count=%u\n",
                draw_key.fvf, draw_key.program_count);
        }
        return false;
    }
    hlsl = recomp_shader_draw_bindings(hlsl);
    if (target == RecompShaderTarget::Msl) hlsl = recomp_shader_emulate_sampler_bias(hlsl);
    if (target == RecompShaderTarget::Dxil) hlsl = recomp_shader_keep_interpolants(hlsl);
    if (output == kOutputOne) {
        static const std::string result = "    return shaded;\n";
        const size_t at = hlsl.rfind(result);
        if (at == std::string::npos) return false;
        hlsl.replace(at, result.size(), "    return float4(1, 1, 1, 1);\n");
    }
    if ((output == kOutputDepthCopy || output == kOutputDepthCopyR16) &&
        !aoDepthCopySource(hlsl, output == kOutputDepthCopyR16)) return false;
    if (output == kOutputDepthOnly) {
        const size_t entry = hlsl.find("float4 ps_main(");
        if (entry == std::string::npos) return false;
        hlsl.replace(entry, 15u, "float4 ps_color(");
        /* Without discards the fragment does nothing. With them, the colour is
           read behind a test the constants never pass: the compiler keeps the
           discards and every interpolant (Direct3D 12 links them by register)
           but runs only what the discards read. */
        hlsl += draw_key.alpha_discard
            ? "\nvoid ps_main(VSOut input) {\n"
              "    float4 color = ps_color(input);\n"
              "    if (filter_flags.w < -1.0e30f && any(color != 0.0f)) discard;\n}\n"
            : "\nvoid ps_main(VSOut input) {}\n";
    }
    if (draw_key.sample_depth_bias) defines.push_back("RECOMP_SAMPLE_COUNT=" + std::to_string(samples));
    return true;
}

/* The draw shader for one key and output, with samples as the MSAA count of
   a depth-bias key. Failures are cached too, so a shader that cannot build is
   not retried every draw. In-flight keys are deduplicated across the render
   and precompile threads so the same key is never compiled twice. */
ShaderPair lookupShaders(RecompD3dPresenter *presenter, const RecompD3dDrawShaderKey &draw_key,
    uint8_t output, uint32_t samples)
{
    ShaderKey key;
    std::memset(static_cast<void *>(&key), 0, sizeof key);  // hashed and compared as bytes, padding included
    key.fvf = draw_key.fvf;
    key.program_count = draw_key.program_count;
    key.program_hash = draw_key.program_count ? hashBytes(draw_key.program, draw_key.program_count * 16u) : 0u;
    key.scaled_depth_bias = draw_key.scaled_depth_bias;
    key.sample_depth_bias = draw_key.sample_depth_bias;
    key.output = output;
    key.projected_stages = draw_key.projected_stages;
    key.alpha_discard = draw_key.alpha_discard;
    key.per_pixel_lighting = draw_key.per_pixel_lighting;
    key.samples = draw_key.sample_depth_bias ? samples : 0u;
    {
        std::unique_lock<std::mutex> lock(presenter->shader_lock);
        for (;;) {
            const auto found = presenter->shaders.find(key);
            if (found != presenter->shaders.end()) return found->second;
            if (presenter->shaders_in_flight.find(key) == presenter->shaders_in_flight.end()) {
                presenter->shaders_in_flight.insert(key);
                break;
            }
            presenter->shader_ready.wait(lock);
        }
    }
    struct InFlightGuard {
        RecompD3dPresenter *presenter;
        const ShaderKey &key;
        bool active = true;
        ~InFlightGuard()
        {
            if (!active) return;
            std::lock_guard<std::mutex> lock(presenter->shader_lock);
            presenter->shaders_in_flight.erase(key);
            presenter->shader_ready.notify_all();
        }
    } guard{presenter, key};
    const auto start = std::chrono::steady_clock::now();
    ShaderPair pair;
    std::string hlsl;
    std::vector<std::string> defines;
    if (drawShaderSource(draw_key, output, samples, presenter->shader_target, pair.layout, hlsl, defines)) {
        uint32_t vs_buffers = 1u, ps_buffers = 1u;
        drawShaderUniformCounts(draw_key, pair.layout, presenter->shader_target == RecompShaderTarget::Msl,
            vs_buffers, ps_buffers);
        pair.ps_buffers = ps_buffers;
        pair.vertex = createShader(presenter, hlsl, true, defines, 0u, vs_buffers);
        pair.fragment = pair.vertex ? createShader(presenter, hlsl, false, defines, 4u, ps_buffers) : nullptr;
        if (pair.fragment == nullptr && pair.vertex != nullptr) {
            SDL_ReleaseGPUShader(presenter->device, pair.vertex);
            pair.vertex = nullptr;
        }
    }
    std::fprintf(stderr, "recomp d3d presenter: draw shader fvf=0x%03X program=%u%s%s in %lld ms\n",
        draw_key.fvf, draw_key.program_count, output == kOutputOne ? " count"
            : output == kOutputDepthCopy ? " depth copy"
            : output == kOutputDepthCopyR16 ? " depth copy r16"
            : output == kOutputDepthOnly ? " depth only" : "",
        pair.vertex != nullptr ? "" : " failed",
        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count()));
    std::lock_guard<std::mutex> lock(presenter->shader_lock);
    presenter->shaders_in_flight.erase(key);
    guard.active = false;
    const auto inserted = presenter->shaders.emplace(key, pair);
    if (!inserted.second) {
        if (pair.vertex) SDL_ReleaseGPUShader(presenter->device, pair.vertex);
        if (pair.fragment) SDL_ReleaseGPUShader(presenter->device, pair.fragment);
    }
    presenter->shader_ready.notify_all();
    return inserted.first->second;
}

/* ponytail: unlisted FVFs still compile on first use.
   The quality arguments are a snapshot from creation: applyQuality changes the live ones. */
void precompileDrawShaders(RecompD3dPresenter *presenter, bool scaled, uint32_t samples, bool depth_copy)
{
    const auto start = std::chrono::steady_clock::now();
    unsigned compiled = 0u;
    // aoDepthReplay for the snapshot (depth_copy already means MSAA).
    const bool replay = presenter->ao_depth_replay && !presenter->motion.vectors;
    const uint8_t copy_output = presenter->motion.vectors ? kOutputDepthCopy : kOutputDepthCopyR16;
    recomp_d3d_for_each_boot_shader(&presenter->config, scaled, samples,
        [&](const RecompD3dDrawShaderKey &key, uint8_t output) {
            if (presenter->precompile_stop.load()) return false;
            compiled += lookupShaders(presenter, key, output, samples).vertex != nullptr;
            if (depth_copy && output == kOutputShaded) {
                compiled += (replay ? lookupShaders(presenter, depthOnlyKey(key), kOutputDepthOnly, 1u)
                    : lookupShaders(presenter, key, copy_output, samples)).vertex != nullptr;
            }
            return true;
        });
    std::fprintf(stderr, "recomp d3d presenter: precompiled %u draw shaders in %lld ms\n", compiled,
        static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count()));
}

/* Vertex inputs in the shader's VSIn order, which recomp_shader_draw_bindings
   numbers from zero. */
uint32_t vertexAttributes(const RecompD3dVertexLayout &layout,
    SDL_GPUVertexAttribute (&attributes)[8])
{
    uint32_t count = 0u;
    const auto add = [&](SDL_GPUVertexElementFormat format, uint32_t offset) {
        attributes[count] = {count, 0u, format, offset};
        ++count;
    };
    add(layout.pretransformed ? SDL_GPU_VERTEXELEMENTFORMAT_FLOAT4 : SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3,
        layout.position_offset);
    if (layout.blend_weight_count != 0u) {
        const SDL_GPUVertexElementFormat formats[] = {SDL_GPU_VERTEXELEMENTFORMAT_FLOAT,
            SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3};
        add(formats[layout.blend_weight_count - 1u], 12u);
    }
    if (layout.normal_offset != RECOMP_D3D_FVF_ABSENT) add(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT3, layout.normal_offset);
    if (layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT) add(SDL_GPU_VERTEXELEMENTFORMAT_UBYTE4_NORM, layout.diffuse_offset);
    const uint32_t texture_coords = layout.texcoord_count == 4u ? 4u
        : layout.texcoord_count == 2u ? 2u : (layout.texcoord_count != 0u ? 1u : 0u);
    for (uint32_t i = 0u; i < texture_coords; ++i) {
        add(SDL_GPU_VERTEXELEMENTFORMAT_FLOAT2, layout.texcoord_offset + i * 8u);
    }
    return count;
}

struct PipelineState {
    const RecompD3dPresenterDrawCommand *draw;
    ShaderPair shaders;
    uint32_t fvf;
    uint32_t stride;
    SDL_GPUPrimitiveType primitive;
    RecompD3dCullMode cull;
    SDL_GPUTextureFormat color_format;
    SDL_GPUTextureFormat depth_format;  // INVALID without depth
    SDL_GPUSampleCount samples;
    float slope_bias;
    bool count_pass;
    bool depth_copy;  // a second R32_FLOAT target takes the depth the draw writes (aoDepthCopy)
    bool depth_only;  // no color target and no stencil (aoReplayDepth); color_format is INVALID
};

SDL_GPUGraphicsPipeline *lookupPipeline(RecompD3dPresenter *presenter, const PipelineState &state)
{
    const RecompD3dPresenterDrawCommand &draw = *state.draw;
    PipelineKey key;
    std::memset(static_cast<void *>(&key), 0, sizeof key);
    key.vertex = state.shaders.vertex;
    key.fragment = state.shaders.fragment;
    key.stride = state.stride;
    key.primitive = state.primitive;
    key.cull = state.cull;
    key.color_format = state.color_format;
    key.depth_format = state.depth_format;
    key.samples = state.samples;
    key.depth_bias = draw.depth_bias;
    key.slope_bias = state.slope_bias;
    key.count_pass = state.count_pass;
    key.depth_copy = state.depth_copy;
    key.depth_copy_format = state.depth_copy ? static_cast<uint8_t>(presenter->ao_copy_format) : 0u;
    key.depth_test = draw.depth.depth_test_enable;
    key.depth_write = draw.depth.depth_write_enable && !state.count_pass;
    key.depth_func = static_cast<uint8_t>(draw.depth.depth_func);
    key.stencil_enable = draw.depth.stencil_enable && !state.depth_only;
    if (key.stencil_enable) {
        key.stencil_read = static_cast<uint8_t>(draw.depth.stencil_read_mask);
        key.stencil_write = state.count_pass ? 0u : static_cast<uint8_t>(draw.depth.stencil_write_mask);
        key.stencil_func = static_cast<uint8_t>(draw.depth.stencil_func);
        key.stencil_fail = static_cast<uint8_t>(draw.depth.stencil_fail);
        key.stencil_zfail = static_cast<uint8_t>(draw.depth.stencil_zfail);
        key.stencil_pass = static_cast<uint8_t>(draw.depth.stencil_pass);
    }
    if (state.count_pass) {
        key.blend_enable = 1u;
        key.write_mask = 0x1u;
    } else if (!state.depth_only) {
        key.blend_enable = draw.blend.blend_enable;
        key.write_mask = draw.blend.color_write_mask;
        if (key.blend_enable) {
            key.src_factor = static_cast<uint8_t>(draw.blend.src_factor);
            key.dst_factor = static_cast<uint8_t>(draw.blend.dst_factor);
            key.blend_op = static_cast<uint8_t>(draw.blend.op);
        }
    }
    const auto found = presenter->pipelines.find(key);
    if (found != presenter->pipelines.end()) return found->second;

    SDL_GPUGraphicsPipelineCreateInfo info{};
    info.vertex_shader = state.shaders.vertex;
    info.fragment_shader = state.shaders.fragment;
    info.primitive_type = state.primitive;
    info.multisample_state.sample_count = state.samples;
    info.rasterizer_state.fill_mode = SDL_GPU_FILLMODE_FILL;
    /* D3D11's BACK culling with FrontCounterClockwise for CULL_CLOCKWISE. */
    info.rasterizer_state.cull_mode = state.cull == RECOMP_D3D_CULL_NONE
        ? SDL_GPU_CULLMODE_NONE : SDL_GPU_CULLMODE_BACK;
    info.rasterizer_state.front_face = state.cull == RECOMP_D3D_CULL_CLOCKWISE
        ? SDL_GPU_FRONTFACE_COUNTER_CLOCKWISE : SDL_GPU_FRONTFACE_CLOCKWISE;
    info.rasterizer_state.enable_depth_clip = true;
    if (draw.depth_bias != 0 || state.slope_bias != 0.0f) {
        info.rasterizer_state.enable_depth_bias = true;
        info.rasterizer_state.depth_bias_constant_factor = static_cast<float>(draw.depth_bias);
        info.rasterizer_state.depth_bias_slope_factor = state.slope_bias;
    }
    info.depth_stencil_state.enable_depth_test = key.depth_test;
    info.depth_stencil_state.enable_depth_write = key.depth_write;
    info.depth_stencil_state.compare_op = hostCompareOp(draw.depth.depth_func);
    info.depth_stencil_state.enable_stencil_test = key.stencil_enable;
    if (key.stencil_enable) {
        info.depth_stencil_state.compare_mask = key.stencil_read;
        info.depth_stencil_state.write_mask = key.stencil_write;
        SDL_GPUStencilOpState &face = info.depth_stencil_state.front_stencil_state;
        face.fail_op = hostStencilOp(draw.depth.stencil_fail);
        face.pass_op = hostStencilOp(draw.depth.stencil_pass);
        face.depth_fail_op = hostStencilOp(draw.depth.stencil_zfail);
        face.compare_op = hostCompareOp(draw.depth.stencil_func);
        info.depth_stencil_state.back_stencil_state = face;
    }
    SDL_GPUColorTargetDescription color{};
    color.format = state.color_format;
    color.blend_state.enable_color_write_mask = true;
    color.blend_state.color_write_mask = key.write_mask;
    if (state.count_pass) {
        color.blend_state.enable_blend = true;
        color.blend_state.src_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.dst_color_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.color_blend_op = SDL_GPU_BLENDOP_ADD;
        color.blend_state.src_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.dst_alpha_blendfactor = SDL_GPU_BLENDFACTOR_ONE;
        color.blend_state.alpha_blend_op = SDL_GPU_BLENDOP_ADD;
    } else if (key.blend_enable) {
        color.blend_state.enable_blend = true;
        color.blend_state.src_color_blendfactor = hostBlendFactor(draw.blend.src_factor, false);
        color.blend_state.dst_color_blendfactor = hostBlendFactor(draw.blend.dst_factor, false);
        color.blend_state.color_blend_op = hostBlendOp(draw.blend.op);
        color.blend_state.src_alpha_blendfactor = hostBlendFactor(draw.blend.src_factor, true);
        color.blend_state.dst_alpha_blendfactor = hostBlendFactor(draw.blend.dst_factor, true);
        color.blend_state.alpha_blend_op = hostBlendOp(draw.blend.op);
    }
    SDL_GPUColorTargetDescription colors[2] = {color, {}};
    if (state.depth_copy) {
        // Only a fragment that writes the depth target writes the copy.
        colors[1].format = presenter->ao_copy_format;
        colors[1].blend_state.enable_color_write_mask = true;
        colors[1].blend_state.color_write_mask = key.depth_test && key.depth_write ? SDL_GPU_COLORCOMPONENT_R : 0u;
    }
    info.target_info.color_target_descriptions = colors;
    info.target_info.num_color_targets = state.depth_only ? 0u : state.depth_copy ? 2u : 1u;
    info.target_info.has_depth_stencil_target = state.depth_format != SDL_GPU_TEXTUREFORMAT_INVALID;
    info.target_info.depth_stencil_format = state.depth_format;

    SDL_GPUVertexBufferDescription buffer{};
    buffer.slot = 0u;
    buffer.pitch = state.stride;
    buffer.input_rate = SDL_GPU_VERTEXINPUTRATE_VERTEX;
    SDL_GPUVertexAttribute attributes[8]{};
    info.vertex_input_state.vertex_buffer_descriptions = &buffer;
    info.vertex_input_state.num_vertex_buffers = 1u;
    info.vertex_input_state.vertex_attributes = attributes;
    info.vertex_input_state.num_vertex_attributes =
        vertexAttributes(state.shaders.layout, attributes);

    const auto start = std::chrono::steady_clock::now();
    SDL_GPUGraphicsPipeline *pipeline = SDL_CreateGPUGraphicsPipeline(presenter->device, &info);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    if (ms >= 20) {
        std::fprintf(stderr, "recomp d3d presenter: slow pipeline fvf=0x%03X in %lld ms (%zu cached)\n",
            state.fvf, static_cast<long long>(ms), presenter->pipelines.size());
    }
    if (pipeline == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: draw pipeline fvf=0x%08X failed: %s\n",
            state.fvf, SDL_GetError());
    }
    // Like the D3D11 backend, a failed state is not retried every draw.
    presenter->pipelines.emplace(key, pipeline);
    return pipeline;
}

/* ---- Recording ------------------------------------------------------------ */

uint32_t appendAligned(std::vector<uint8_t> &data, const void *bytes, size_t size)
{
    const size_t offset = (data.size() + 15u) & ~size_t{15u};
    data.resize(offset + size);
    std::memcpy(data.data() + offset, bytes, size);
    return static_cast<uint32_t>(offset);
}

bool ensureRingCapacity(RecompD3dPresenter *presenter, SDL_GPUBuffer *&buffer,
    SDL_GPUTransferBuffer *&transfer, uint32_t &capacity, uint32_t &used, uint32_t required,
    SDL_GPUBufferUsageFlags usage)
{
    if (buffer != nullptr && required <= capacity) return true;
    // The command buffer may still read the old buffer; submit it first.
    submitCommands(presenter);
    uint32_t size = std::max(capacity, usage == SDL_GPU_BUFFERUSAGE_VERTEX
        ? kInitialVertexCapacity : kInitialIndexCapacity);
    while (size < required) size *= 2u;
    if (buffer != nullptr) SDL_ReleaseGPUBuffer(presenter->device, buffer);
    if (transfer != nullptr) SDL_ReleaseGPUTransferBuffer(presenter->device, transfer);
    SDL_GPUBufferCreateInfo buffer_info{usage, size, 0};
    buffer = SDL_CreateGPUBuffer(presenter->device, &buffer_info);
    SDL_GPUTransferBufferCreateInfo transfer_info{SDL_GPU_TRANSFERBUFFERUSAGE_UPLOAD, size, 0};
    transfer = SDL_CreateGPUTransferBuffer(presenter->device, &transfer_info);
    capacity = buffer != nullptr && transfer != nullptr ? size : 0u;
    used = 0u;
    return capacity != 0u;
}

/* Uploads one ring's segment bytes, cycling the ring when it wraps. */
bool uploadRing(RecompD3dPresenter *presenter, SDL_GPUCopyPass *pass, SDL_GPUBuffer *buffer,
    SDL_GPUTransferBuffer *transfer, uint32_t capacity, uint32_t &used, const std::vector<uint8_t> &bytes,
    uint32_t &base)
{
    const uint32_t size = static_cast<uint32_t>(bytes.size());
    base = (used + 255u) & ~255u;
    const bool wrap = base + size > capacity;
    if (wrap) base = 0u;
    void *mapped = SDL_MapGPUTransferBuffer(presenter->device, transfer, wrap);
    if (mapped == nullptr) return false;
    std::memcpy(static_cast<uint8_t *>(mapped) + base, bytes.data(), size);
    SDL_UnmapGPUTransferBuffer(presenter->device, transfer);
    SDL_GPUTransferBufferLocation source{transfer, base};
    SDL_GPUBufferRegion destination{buffer, base, size};
    SDL_UploadToGPUBuffer(pass, &source, &destination, wrap);
    used = base + size;
    return true;
}

void flushSegment(RecompD3dPresenter *presenter, Segment &segment)
{
    if (segment.draws.empty()) {
        if (presenter->segment.draws.empty() && presenter->count_segment.draws.empty())
            releaseRetiredResources(presenter);
        return;
    }
    const uint32_t vertex_bytes = static_cast<uint32_t>(segment.vertex_data.size());
    const uint32_t index_bytes = static_cast<uint32_t>(segment.index_data.size());
    bool ready = ensureRingCapacity(presenter, presenter->vertex_buffer, presenter->vertex_transfer,
            presenter->vertex_capacity, presenter->vertex_used, vertex_bytes, SDL_GPU_BUFFERUSAGE_VERTEX) &&
        ensureRingCapacity(presenter, presenter->index_buffer, presenter->index_transfer,
            presenter->index_capacity, presenter->index_used, index_bytes, SDL_GPU_BUFFERUSAGE_INDEX);
    SDL_GPUCommandBuffer *commands = ready ? commandBuffer(presenter) : nullptr;
    uint32_t vertex_base = 0u, index_base = 0u;
    if (commands != nullptr) {
        SDL_GPUCopyPass *copy = SDL_BeginGPUCopyPass(commands);
        ready = copy != nullptr &&
            uploadRing(presenter, copy, presenter->vertex_buffer, presenter->vertex_transfer,
                presenter->vertex_capacity, presenter->vertex_used, segment.vertex_data, vertex_base) &&
            uploadRing(presenter, copy, presenter->index_buffer, presenter->index_transfer,
                presenter->index_capacity, presenter->index_used, segment.index_data, index_base);
        if (copy != nullptr) SDL_EndGPUCopyPass(copy);
    }
    SDL_GPURenderPass *pass = nullptr;
    if (ready && commands != nullptr) {
        SDL_GPUColorTargetInfo color[2]{};
        color[0].texture = segment.color;
        color[1].texture = segment.depth_copy;
        for (SDL_GPUColorTargetInfo &target : color) {
            SDL_FColor pending{};
            if (takeColorClear(presenter, target.texture, pending)) {
                target.load_op = SDL_GPU_LOADOP_CLEAR;
                target.clear_color = pending;
            } else {
                target.load_op = SDL_GPU_LOADOP_LOAD;
            }
            target.store_op = SDL_GPU_STOREOP_STORE;
        }
        SDL_GPUDepthStencilTargetInfo depth{};
        depth.texture = segment.depth;
        RecompD3dPresenter::PendingDepthClear pending_depth{};
        if (takeDepthClear(presenter, segment.depth, pending_depth)) {
            depth.load_op = pending_depth.clear_depth ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
            depth.clear_depth = pending_depth.z;
            depth.stencil_load_op = pending_depth.clear_stencil ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
            depth.clear_stencil = pending_depth.stencil;
        } else {
            depth.load_op = SDL_GPU_LOADOP_LOAD;
            depth.stencil_load_op = SDL_GPU_LOADOP_LOAD;
        }
        depth.store_op = SDL_GPU_STOREOP_STORE;
        depth.stencil_store_op = SDL_GPU_STOREOP_STORE;
        pass = SDL_BeginGPURenderPass(commands, color, segment.depth_copy != nullptr ? 2u : 1u,
            segment.depth != nullptr ? &depth : nullptr);
    }
    /* Records the segment's draws or, for replay, those that write ambient
       occlusion's depth, depth only and mapped onto ao_replay_depth. */
    const auto record = [&](SDL_GPURenderPass *render, bool replay) {
        const float sx = replay ? static_cast<float>(presenter->ao_replay_width) / mainWidth(presenter) : 1.0f;
        const float sy = replay ? static_cast<float>(presenter->ao_replay_height) / mainHeight(presenter) : 1.0f;
        SDL_GPUGraphicsPipeline *pipeline = nullptr;
        uint32_t uniforms = UINT32_MAX, program = UINT32_MAX;
        uint32_t lighting_vs = UINT32_MAX, lighting_ps = UINT32_MAX;
        uint32_t extra_vs = UINT32_MAX, extra_ps = UINT32_MAX;
        SDL_GPUTextureSamplerBinding bound[4]{};
        SDL_FColor constants{-1.0f, -1.0f, -1.0f, -1.0f};
        float sampler_bias[4] = {NAN, NAN, NAN, NAN};
        const bool push_bias = presenter->shader_target == RecompShaderTarget::Msl;
        int stencil = -1;
        SDL_GPUViewport viewport{};
        SDL_Rect scissor{-1, -1, -1, -1};
        uint32_t vertex_offset = UINT32_MAX, index_offset = UINT32_MAX;
        for (const QueuedDraw &draw : segment.draws) {
            SDL_GPUGraphicsPipeline *const next = replay ? draw.replay_pipeline : draw.pipeline;
            if (next == nullptr) continue;
            SDL_GPUViewport draw_viewport = draw.viewport;
            SDL_Rect draw_scissor = draw.scissor;
            if (replay) {
                draw_viewport = {draw.viewport.x * sx, draw.viewport.y * sy, draw.viewport.w * sx,
                    draw.viewport.h * sy, draw.viewport.min_depth, draw.viewport.max_depth};
                // A replay texel is covered when its centre, in main pixels, is inside the scissor.
                const auto edge = [](int at, float scale, uint32_t size) {
                    return std::clamp(static_cast<int>(std::ceil(at * scale - 0.5f)), 0, static_cast<int>(size));
                };
                const int left = edge(draw.scissor.x, sx, presenter->ao_replay_width);
                const int top = edge(draw.scissor.y, sy, presenter->ao_replay_height);
                const int right = edge(draw.scissor.x + draw.scissor.w, sx, presenter->ao_replay_width);
                const int bottom = edge(draw.scissor.y + draw.scissor.h, sy, presenter->ao_replay_height);
                if (right <= left || bottom <= top) continue;
                draw_scissor = {left, top, right - left, bottom - top};
            }
            if (next != pipeline) {
                SDL_BindGPUGraphicsPipeline(render, next);
                pipeline = next;
            }
            if (vertex_base + draw.vertex_offset != vertex_offset) {
                vertex_offset = vertex_base + draw.vertex_offset;
                const SDL_GPUBufferBinding binding{presenter->vertex_buffer, vertex_offset};
                SDL_BindGPUVertexBuffers(render, 0u, &binding, 1u);
            }
            if (index_base + draw.index_offset != index_offset) {
                index_offset = index_base + draw.index_offset;
                const SDL_GPUBufferBinding binding{presenter->index_buffer, index_offset};
                SDL_BindGPUIndexBuffer(render, &binding, SDL_GPU_INDEXELEMENTSIZE_16BIT);
            }
            if (draw.uniform_offset != uniforms) {
                uniforms = draw.uniform_offset;
                const float *data = segment.uniform_data.data() + uniforms;
                SDL_PushGPUVertexUniformData(commands, 0u, data, kCoreFloats * sizeof(float));
                SDL_PushGPUFragmentUniformData(commands, 0u, data, kCoreFloats * sizeof(float));
            }
            if (draw.program_offset != UINT32_MAX && draw.program_offset != program) {
                program = draw.program_offset;
                SDL_PushGPUVertexUniformData(commands, 1u, segment.uniform_data.data() + program,
                    kProgramFloats * sizeof(float));
            }
            if (draw.lighting_offset != UINT32_MAX) {
                if (draw.lighting_offset != lighting_vs) {
                    lighting_vs = draw.lighting_offset;
                    SDL_PushGPUVertexUniformData(commands, 2u, segment.uniform_data.data() + lighting_vs,
                        kLightingFloats * sizeof(float));
                }
                if (!replay && draw.pixel_lighting && draw.lighting_offset != lighting_ps) {
                    lighting_ps = draw.lighting_offset;
                    SDL_PushGPUFragmentUniformData(commands, 2u, segment.uniform_data.data() + lighting_ps,
                        kLightingFloats * sizeof(float));
                }
            }
            if (draw.extra_offset != UINT32_MAX) {
                if (draw.extra_vs && draw.extra_offset != extra_vs) {
                    extra_vs = draw.extra_offset;
                    SDL_PushGPUVertexUniformData(commands, 3u, segment.uniform_data.data() + extra_vs,
                        kExtraFloats * sizeof(float));
                }
                if (draw.extra_ps && draw.extra_offset != extra_ps) {
                    extra_ps = draw.extra_offset;
                    SDL_PushGPUFragmentUniformData(commands, 3u, segment.uniform_data.data() + extra_ps,
                        kExtraFloats * sizeof(float));
                }
            }
            bool rebind = false;
            for (unsigned slot = 0u; slot < 4u; ++slot) {
                rebind |= bound[slot].texture != draw.textures[slot] || bound[slot].sampler != draw.samplers[slot];
                bound[slot] = {draw.textures[slot], draw.samplers[slot]};
            }
            if (rebind) SDL_BindGPUFragmentSamplers(render, 0u, bound, 4u);
            if (push_bias && std::memcmp(draw.sampler_bias, sampler_bias, sizeof sampler_bias) != 0) {
                std::memcpy(sampler_bias, draw.sampler_bias, sizeof sampler_bias);
                SDL_PushGPUFragmentUniformData(commands, 1u, sampler_bias, sizeof sampler_bias);
            }
            if (!replay && std::memcmp(&draw.blend_constants, &constants, sizeof constants) != 0) {
                constants = draw.blend_constants;
                SDL_SetGPUBlendConstants(render, constants);
            }
            if (!replay && draw.stencil_ref != stencil) {
                stencil = draw.stencil_ref;
                SDL_SetGPUStencilReference(render, draw.stencil_ref);
            }
            if (std::memcmp(&draw_viewport, &viewport, sizeof viewport) != 0) {
                viewport = draw_viewport;
                SDL_SetGPUViewport(render, &viewport);
            }
            if (std::memcmp(&draw_scissor, &scissor, sizeof scissor) != 0) {
                scissor = draw_scissor;
                SDL_SetGPUScissor(render, &scissor);
            }
            SDL_DrawGPUIndexedPrimitives(render, draw.index_count, 1u, 0u, 0, 0u);
        }
    };
    if (pass != nullptr) {
        record(pass, false);
        SDL_EndGPURenderPass(pass);
        if (segment.replay_depth != nullptr && std::any_of(segment.draws.begin(), segment.draws.end(),
                [](const QueuedDraw &draw) { return draw.replay_pipeline != nullptr; })) {
            SDL_GPUDepthStencilTargetInfo replay{};
            replay.texture = segment.replay_depth;
            RecompD3dPresenter::PendingDepthClear clear{};
            replay.load_op = takeDepthClear(presenter, segment.replay_depth, clear) && clear.clear_depth
                ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
            replay.clear_depth = clear.z;
            replay.store_op = SDL_GPU_STOREOP_STORE;
            replay.stencil_load_op = SDL_GPU_LOADOP_DONT_CARE;
            replay.stencil_store_op = SDL_GPU_STOREOP_DONT_CARE;
            if (SDL_GPURenderPass *depth_pass = SDL_BeginGPURenderPass(commands, nullptr, 0u, &replay)) {
                record(depth_pass, true);
                SDL_EndGPURenderPass(depth_pass);
            }
        }
    } else {
        std::fprintf(stderr, "recomp d3d presenter: dropped %zu draws: %s\n",
            segment.draws.size(), SDL_GetError());
    }
    segment.draws.clear();
    segment.vertex_data.clear();
    segment.index_data.clear();
    segment.uniform_data.clear();
    if (presenter->segment.draws.empty() && presenter->count_segment.draws.empty())
        releaseRetiredResources(presenter);
}

void flushSegment(RecompD3dPresenter *presenter)
{
    flushSegment(presenter, presenter->segment);
}

void flushAllSegments(RecompD3dPresenter *presenter)
{
    flushSegment(presenter, presenter->segment);
    flushSegment(presenter, presenter->count_segment);
}

/* Switches the segment to a target, flushing draws queued for another. */
void useTarget(RecompD3dPresenter *presenter, SDL_GPUTexture *color, SDL_GPUTexture *depth)
{
    Segment &segment = presenter->segment;
    SDL_GPUTexture *const copy = aoDepthCopy(presenter, color, depth);
    SDL_GPUTexture *const replay = aoReplayDepth(presenter, color, depth);
    if (segment.color != color || segment.depth != depth || segment.depth_copy != copy ||
        segment.replay_depth != replay) {
        flushSegment(presenter);
        segment.color = color;
        segment.depth = depth;
        segment.depth_copy = copy;
        segment.replay_depth = replay;
    }
}

/* Records a clear of a whole target. */
void clearTexture(RecompD3dPresenter *presenter, SDL_GPUTexture *color, const SDL_FColor *clear_color,
    SDL_GPUTexture *depth, const float *clear_depth, const uint8_t *clear_stencil)
{
    SDL_GPUColorTargetInfo color_info{};
    if (color != nullptr) {
        color_info.texture = color;
        color_info.load_op = clear_color != nullptr ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        if (clear_color != nullptr) color_info.clear_color = *clear_color;
        color_info.store_op = SDL_GPU_STOREOP_STORE;
    }
    SDL_GPUDepthStencilTargetInfo depth_info{};
    if (depth != nullptr) {
        depth_info.texture = depth;
        depth_info.load_op = clear_depth != nullptr ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth_info.clear_depth = clear_depth != nullptr ? *clear_depth : 0.0f;
        depth_info.store_op = SDL_GPU_STOREOP_STORE;
        depth_info.stencil_load_op = clear_stencil != nullptr ? SDL_GPU_LOADOP_CLEAR : SDL_GPU_LOADOP_LOAD;
        depth_info.clear_stencil = clear_stencil != nullptr ? *clear_stencil : 0u;
        depth_info.stencil_store_op = SDL_GPU_STOREOP_STORE;
    }
    if (color == nullptr && depth == nullptr) return;
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commandBuffer(presenter),
            color != nullptr ? &color_info : nullptr, color != nullptr ? 1u : 0u,
            depth != nullptr ? &depth_info : nullptr)) {
        SDL_EndGPURenderPass(pass);
    }
}

RecompD3dPresenterError submitClear(RecompD3dPresenter *presenter, const RecompD3dPresenterClearCommand &clear)
{
    if ((clear.clear_depth && (!std::isfinite(clear.z) || clear.z < 0.0f || clear.z > 1.0f)) ||
        (clear.clear_stencil && clear.stencil > 0xffu)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    // A main-target clear starts the frame's scene again.
    if (clear.clear_color && !clear.target.offscreen) {
        presenter->ao_scene = presenter->ao_done = false;
        presenter->ao_fog = {};
        presenter->motion_scene = presenter->motion_done = false;
        presenter->motion_camera = {};
    }
    BoundTarget bound;
    const RecompD3dPresenterError error = bindTarget(presenter, clear.target, bound);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    flushAllSegments(presenter);
    constexpr float byte_to_float = 1.0f / 255.0f;
    const SDL_FColor color = {
        static_cast<float>((clear.color >> 16u) & 0xffu) * byte_to_float,
        static_cast<float>((clear.color >> 8u) & 0xffu) * byte_to_float,
        static_cast<float>(clear.color & 0xffu) * byte_to_float,
        static_cast<float>((clear.color >> 24u) & 0xffu) * byte_to_float,
    };
    const float z = clear.z;
    const uint8_t stencil = static_cast<uint8_t>(clear.stencil);
    /* The guest ignores depth/stencil clear bits when no depth is attached.
       Defer clears so the next draw pass folds them into LOADOP_CLEAR instead
       of paying an empty MSAA store/load round-trip. */
    SDL_GPUTexture *depth = (clear.clear_depth || clear.clear_stencil) ? bound.depth : nullptr;
    if (clear.clear_color) queueColorClear(presenter, bound.color, color);
    if (depth != nullptr) queueDepthClear(presenter, depth, clear.clear_depth, z, clear.clear_stencil, stencil);
    // Ambient occlusion's depth copy follows the main depth.
    if (clear.clear_depth && depth != nullptr && depth == presenter->main_depth) {
        presenter->last_depth_clear = z;
        if (presenter->ao_copy != nullptr) {
            const float copy_val = presenter->ao_copy_reversed ? (1.0f - z) : z;
            const SDL_FColor copy = {copy_val, copy_val, copy_val, copy_val};
            queueColorClear(presenter, presenter->ao_copy, copy);
            presenter->depth_copy_state = DepthCopyState::Dirty;
        }
        if (presenter->ao_replay_depth != nullptr) {
            queueDepthClear(presenter, presenter->ao_replay_depth, true, z, false, 0u);
            presenter->depth_copy_state = DepthCopyState::Dirty;
        }
    }
    if (clear.clear_color) markWritten(presenter, bound);
    presenter->last_bound = {bound.host_width, bound.scale_x, bound.scale_y};
    return RECOMP_D3D_PRESENTER_OK;
}

/* Visibility counts use R16_FLOAT, which blends everywhere SDL_GPU runs, and
   are summed in R32_FLOAT mips: a 2:1 level is an exact box average. */
constexpr SDL_GPUTextureFormat kCountFormat = SDL_GPU_TEXTUREFORMAT_R16_FLOAT;
constexpr SDL_GPUTextureFormat kReduceFormat = SDL_GPU_TEXTUREFORMAT_R32_FLOAT;

void releaseQuery(RecompD3dPresenter *presenter, VisibilityQuery &query)
{
    dropPendingClearFor(presenter, query.count);
    dropPendingClearFor(presenter, query.resolved);
    if (query.count != nullptr) SDL_ReleaseGPUTexture(presenter->device, query.count);
    if (query.resolved != nullptr) SDL_ReleaseGPUTexture(presenter->device, query.resolved);
    if (query.reduce != nullptr) SDL_ReleaseGPUTexture(presenter->device, query.reduce);
    if (query.download != nullptr) SDL_ReleaseGPUTransferBuffer(presenter->device, query.download);
    if (query.fence != nullptr) SDL_ReleaseGPUFence(presenter->device, query.fence);
    query = {};
}

/* Gives the open query a counting target of the draw target's size and
   samples, cleared to zero. */
bool prepareCount(RecompD3dPresenter *presenter, const BoundTarget &bound)
{
    VisibilityQuery &query = presenter->visibility_active;
    if (query.count != nullptr) {
        if (query.width == bound.host_width && query.height == bound.host_height && query.samples == bound.samples)
            return true;
        static bool reported;
        if (!reported) {
            reported = true;
            std::fprintf(stderr, "recomp d3d presenter: one visibility test spans two target sizes;"
                " later draws are not counted\n");
        }
        return false;
    }
    query.width = bound.host_width;
    query.height = bound.host_height;
    query.samples = bound.samples;
    std::vector<VisibilityQuery> &free = presenter->visibility_free;
    const auto reuse = std::find_if(free.begin(), free.end(), [&](const VisibilityQuery &done) {
        return done.width == query.width && done.height == query.height && done.samples == query.samples;
    });
    if (reuse != free.end()) {
        query.count = reuse->count;
        query.resolved = reuse->resolved;
        query.reduce = reuse->reduce;
        query.download = reuse->download;
        free.erase(reuse);
    } else {
        query.count = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, kCountFormat,
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | (bound.samples == SDL_GPU_SAMPLECOUNT_1 ? SDL_GPU_TEXTUREUSAGE_SAMPLER : 0u),
            query.width, query.height, 1u, 1u, query.samples);
        if (query.samples != SDL_GPU_SAMPLECOUNT_1) {
            query.resolved = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, kCountFormat,
                SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, query.width, query.height);
        }
        uint32_t levels = 1u;
        while ((std::max(query.width, query.height) >> levels) != 0u) ++levels;
        query.reduce = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D, kReduceFormat,
            SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER, query.width, query.height, 1u, levels);
    }
    if (query.count == nullptr || query.reduce == nullptr ||
        (query.samples != SDL_GPU_SAMPLECOUNT_1 && query.resolved == nullptr)) {
        std::fprintf(stderr, "recomp d3d presenter: visibility target failed: %s\n", SDL_GetError());
        const uint32_t index = query.index;
        releaseQuery(presenter, query);
        query.index = index;
        return false;
    }
    const SDL_FColor zero{};
    queueColorClear(presenter, query.count, zero);
    return true;
}

/* Everything a queued draw needs beyond its pipeline. */
struct DrawBindings {
    SDL_GPUTexture *textures[4];
    SDL_GPUSampler *samplers[4];
    float sampler_bias[4];
    SDL_FColor blend_constants;
    SDL_GPUViewport viewport;
    SDL_Rect scissor;
};

void queueDraw(Segment &segment, SDL_GPUGraphicsPipeline *pipeline, uint8_t merge_mode, uint32_t stride,
    const void *vertices, uint32_t vertex_bytes, const void *indices, uint32_t index_count,
    const RecompD3dDrawConstants &constants, const DrawBindings &bindings, uint8_t stencil_ref,
    uint32_t ps_buffers, SDL_GPUGraphicsPipeline *replay_pipeline = nullptr)
{
    /* Deduplicate each split constant block independently against the previous
       draw: consecutive meshes frequently share lighting or program constants
       even when their per-draw WVP or flags change. */
    std::vector<float> &uniforms = segment.uniform_data;
    const auto intern = [&](const float *src, uint32_t count, uint32_t prev_offset) -> uint32_t {
        if (prev_offset != UINT32_MAX && prev_offset + count <= uniforms.size() &&
            std::memcmp(uniforms.data() + prev_offset, src, count * sizeof(float)) == 0) {
            return prev_offset;
        }
        const uint32_t offset = static_cast<uint32_t>(uniforms.size());
        uniforms.insert(uniforms.end(), src, src + count);
        return offset;
    };
    const uint32_t prev_core = segment.draws.empty() ? UINT32_MAX : segment.draws.back().uniform_offset;
    const uint32_t prev_program = segment.draws.empty() ? UINT32_MAX : segment.draws.back().program_offset;
    const uint32_t prev_lighting = segment.draws.empty() ? UINT32_MAX : segment.draws.back().lighting_offset;
    const uint32_t prev_extra = segment.draws.empty() ? UINT32_MAX : segment.draws.back().extra_offset;
    const uint32_t uniform_offset = intern(constants.core, kCoreFloats, prev_core);
    const uint32_t program_offset = constants.has_program
        ? intern(constants.program, kProgramFloats, prev_program) : UINT32_MAX;
    const uint32_t lighting_offset = constants.has_lighting
        ? intern(constants.lighting, kLightingFloats, prev_lighting) : UINT32_MAX;
    const uint32_t extra_offset = (constants.has_extra_vs || constants.has_extra_ps)
        ? intern(constants.extra, kExtraFloats, prev_extra) : UINT32_MAX;
    // Only a fragment shader that declares the lighting buffer reads it per pixel.
    const bool pixel_lighting = constants.has_pixel_lighting && ps_buffers >= 3u;
    const uint32_t vertex_count = stride != 0u ? vertex_bytes / stride : 0u;
    /* Merge consecutive indexed TRIANGLELIST and TRIANGLESTRIP draws with identical state by
       appending vertices directly and rebasing the new indices into the
       previous draw's span (keeps exact triangle order, big win on HUD/text). */
    if (merge_mode != 0u && stride != 0u && vertex_count * stride == vertex_bytes && !segment.draws.empty()) {
        QueuedDraw &prev = segment.draws.back();
        const bool strip = merge_mode == 2u;
        if (prev.merge_mode == merge_mode && prev.pipeline == pipeline && prev.replay_pipeline == replay_pipeline &&
            prev.vertex_stride == stride &&
            prev.uniform_offset == uniform_offset && prev.program_offset == program_offset &&
            prev.lighting_offset == lighting_offset && prev.extra_offset == extra_offset &&
            prev.pixel_lighting == pixel_lighting &&
            prev.extra_vs == constants.has_extra_vs && prev.extra_ps == constants.has_extra_ps &&
            prev.stencil_ref == stencil_ref &&
            prev.vertex_offset + prev.vertex_count * prev.vertex_stride == segment.vertex_data.size() &&
            prev.index_offset + prev.index_count * sizeof(uint16_t) == segment.index_data.size() &&
            prev.vertex_count + vertex_count <= (strip ? 65535u : 65536u) &&
            (!strip || (prev.index_count >= 3u && index_count >= 3u)) &&
            std::memcmp(prev.textures, bindings.textures, sizeof prev.textures) == 0 &&
            std::memcmp(prev.samplers, bindings.samplers, sizeof prev.samplers) == 0 &&
            std::memcmp(prev.sampler_bias, bindings.sampler_bias, sizeof prev.sampler_bias) == 0 &&
            std::memcmp(&prev.blend_constants, &bindings.blend_constants, sizeof prev.blend_constants) == 0 &&
            std::memcmp(&prev.viewport, &bindings.viewport, sizeof prev.viewport) == 0 &&
            std::memcmp(&prev.scissor, &bindings.scissor, sizeof prev.scissor) == 0) {
            const uint32_t base_vertex = prev.vertex_count;
            const auto *src_idx = static_cast<const uint16_t *>(indices);
            // A strip's rebased indices stay below 0xFFFF, the strip-cut value in D3D12.
            const uint32_t index_limit = strip ? 65534u : 65535u;
            bool indices_fit = true;
            for (uint32_t i = 0u; i < index_count; ++i) {
                if (static_cast<uint32_t>(src_idx[i]) + base_vertex > index_limit) {
                    indices_fit = false;
                    break;
                }
            }
            if (indices_fit) {
                const size_t v_at = segment.vertex_data.size();
                segment.vertex_data.resize(v_at + vertex_bytes);
                std::memcpy(segment.vertex_data.data() + v_at, vertices, vertex_bytes);
                const size_t i_at = segment.index_data.size();
                /* Degenerate joins before a strip's indices. The strip starts at an even index of the
                   merged draw, as it does alone, so its triangles keep their winding. */
                uint16_t joins[3] = {};
                uint32_t pad = 0u;
                if (strip) {
                    uint16_t last_idx = 0u;
                    std::memcpy(&last_idx, segment.index_data.data() + i_at - sizeof last_idx, sizeof last_idx);
                    const uint16_t first_idx = static_cast<uint16_t>(src_idx[0] + base_vertex);
                    const bool odd = (prev.index_count & 1u) != 0u;
                    pad = odd ? 3u : 2u;
                    joins[0] = last_idx;
                    joins[1] = odd ? last_idx : first_idx;
                    joins[2] = first_idx;
                }
                segment.index_data.resize(i_at + (pad + index_count) * sizeof(uint16_t));
                auto *dst_idx = reinterpret_cast<uint16_t *>(segment.index_data.data() + i_at);
                for (uint32_t i = 0u; i < pad; ++i) dst_idx[i] = joins[i];
                for (uint32_t i = 0u; i < index_count; ++i) {
                    dst_idx[pad + i] = static_cast<uint16_t>(src_idx[i] + base_vertex);
                }
                prev.vertex_count += vertex_count;
                prev.index_count += pad + index_count;
                return;
            }
        }
    }
    QueuedDraw queued;
    queued.pipeline = pipeline;
    queued.replay_pipeline = replay_pipeline;
    queued.vertex_offset = appendAligned(segment.vertex_data, vertices, vertex_bytes);
    queued.vertex_count = vertex_count;
    queued.vertex_stride = stride;
    queued.index_offset = appendAligned(segment.index_data, indices, index_count * sizeof(uint16_t));
    queued.index_count = index_count;
    queued.uniform_offset = uniform_offset;
    queued.program_offset = program_offset;
    queued.lighting_offset = lighting_offset;
    queued.extra_offset = extra_offset;
    queued.pixel_lighting = pixel_lighting;
    queued.extra_vs = constants.has_extra_vs;
    queued.extra_ps = constants.has_extra_ps;
    std::copy(std::begin(bindings.textures), std::end(bindings.textures), queued.textures);
    std::copy(std::begin(bindings.samplers), std::end(bindings.samplers), queued.samplers);
    std::copy(std::begin(bindings.sampler_bias), std::end(bindings.sampler_bias), queued.sampler_bias);
    queued.blend_constants = bindings.blend_constants;
    queued.stencil_ref = stencil_ref;
    queued.merge_mode = merge_mode;
    queued.viewport = bindings.viewport;
    queued.scissor = bindings.scissor;
    segment.draws.push_back(queued);
}

/* The D3D11 backend widens XYZ|DIFFUSE lines in a geometry shader (gs_main
   in d3d_draw_shader.cpp), which SDL_GPU lacks. This is that shader on the
   CPU: it clips each transformed segment, then emits a strip of quads, which
   are drawn as pretransformed XYZRHW|DIFFUSE triangles. */
struct LineVertex {
    float clip[4];
    float color[4];
};

struct WideVertex {
    float x, y, z, rhw;
    uint32_t diffuse;
};

uint32_t packColor(const float (&color)[4])
{
    const auto byte = [](float value) {
        return static_cast<uint32_t>(std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
    };
    // Memory order B, G, R, A, as the guest stream stores A8R8G8B8.
    return byte(color[2]) | byte(color[1]) << 8u | byte(color[0]) << 16u | byte(color[3]) << 24u;
}

void expandLine(LineVertex a, LineVertex b, const float *style, std::vector<WideVertex> &out)
{
    if (style[0] <= 0.0f) return;
    for (unsigned plane = 0u; plane < 3u; ++plane) {
        const auto distance = [plane](const LineVertex &v) {
            return plane == 0u ? v.clip[2] : plane == 1u ? v.clip[3] - v.clip[2] : v.clip[3] - 1e-6f;
        };
        const float da = distance(a), db = distance(b);
        if (da < 0.0f && db < 0.0f) return;
        if (da < 0.0f || db < 0.0f) {
            const float t = da / (da - db);
            LineVertex c{};
            for (unsigned i = 0u; i < 4u; ++i) {
                c.clip[i] = a.clip[i] + (b.clip[i] - a.clip[i]) * t;
                c.color[i] = a.color[i] + (b.color[i] - a.color[i]) * t;
            }
            (da < 0.0f ? a : b) = c;
        }
    }
    const float dx = (b.clip[0] / b.clip[3] - a.clip[0] / a.clip[3]) / style[2];
    const float dy = (b.clip[1] / b.clip[3] - a.clip[1] / a.clip[3]) / style[3];
    const float length = std::sqrt(dx * dx + dy * dy);
    if (length < 1e-6f) return;
    float side[2];
    if (style[1] > 0.0f) {
        side[0] = -dy / length;
        side[1] = dx / length;
    } else if (std::fabs(dx) >= std::fabs(dy)) {
        side[0] = 0.0f;
        side[1] = 1.0f;
    } else {
        side[0] = 1.0f;
        side[1] = 0.0f;
    }
    const unsigned layers = style[1] > 0.0f ? 4u : 2u;
    WideVertex strip[8];
    unsigned count = 0u;
    for (unsigned i = 0u; i < layers; ++i) {
        const float offset = style[1] > 0.0f
            ? (i == 0u ? -(style[0] + 1.0f) * 0.5f : i == 1u ? -std::fabs(style[0] - 1.0f) * 0.5f
                : i == 2u ? std::fabs(style[0] - 1.0f) * 0.5f : (style[0] + 1.0f) * 0.5f)
            : (i == 0u ? -style[0] * 0.5f : style[0] * 0.5f);
        const float coverage = style[1] > 0.0f ? (i == 0u || i == 3u ? 0.0f : std::min(style[0], 1.0f)) : 1.0f;
        for (const LineVertex *end : {&a, &b}) {
            float clip[4] = {end->clip[0], end->clip[1], end->clip[2], end->clip[3]};
            clip[0] += side[0] * offset * style[2] * clip[3];
            clip[1] += side[1] * offset * style[3] * clip[3];
            float color[4] = {end->color[0], end->color[1], end->color[2], end->color[3] * coverage};
            strip[count++] = {clip[0] / clip[3], clip[1] / clip[3], clip[2] / clip[3], 1.0f / clip[3],
                packColor(color)};
        }
    }
    for (unsigned i = 2u; i < count; ++i) {
        out.push_back(strip[i - 2u]);
        out.push_back(strip[i - 1u]);
        out.push_back(strip[i]);
    }
}

RecompD3dPresenterError submitDraw(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw)
{
    RetireGuard retire_guard(presenter);
    const bool geometry_line = recomp_d3d_draw_geometry_line(draw);
    RecompD3dVertexLayout layout{};
    const RecompD3dPresenterError valid = recompD3dValidateDrawCommon(
        draw, kMipLodBiasMin, kMipLodBiasMax, layout);
    if (valid != RECOMP_D3D_PRESENTER_OK) return valid;
    const bool sub_viewport = draw.has_transform && !draw.program_count && draw.viewport[2] > 0.0f;
    // Before the layer this draw starts, so ambient occlusion cannot touch it.
    aoDrawBoundary(presenter, draw, layout);
    motionDrawBoundary(presenter, draw, layout);
    SDL_GPUPrimitiveType primitive;
    switch (draw.primitive_type) {
    case 2u:
        if (draw.index_count < 2u || draw.index_count % 2u != 0u) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        primitive = geometry_line ? SDL_GPU_PRIMITIVETYPE_TRIANGLELIST : SDL_GPU_PRIMITIVETYPE_LINELIST;
        break;
    case 6u:
        primitive = SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP;
        break;
    default:
        /* SDL_GPU has no triangle fan; fans become a list below. */
        primitive = SDL_GPU_PRIMITIVETYPE_TRIANGLELIST;
        break;
    }

    const bool scaled_slope = presenter->scale != 1.0f &&
        (!draw.target.offscreen || (draw.target.color.width == presenter->config.width &&
            draw.target.color.height == presenter->config.height)) &&
        draw.slope_scaled_depth_bias != 0.0f;
    // Native bias keeps pixel-rate shading and early-Z; the shader path is exact per guest pixel.
    const bool scaled_bias = scaled_slope && !presenter->native_depth_bias;
    // Widened lines draw as the pretransformed XYZRHW|DIFFUSE triangles they expand to.
    const uint32_t shader_fvf = geometry_line ? 0x44u : draw.fvf;
    /* Opaque draws take the discard-free shader so the GPU keeps early-Z/Hi-Z. */
    const RecompD3dDrawShaderKey shader_key{shader_fvf, draw.program_count,
        draw.program_count != 0u && draw.program != nullptr ? draw.program->tokens : nullptr, false, scaled_bias,
        scaled_bias && presenter->msaa_count > 1u, draw.projected_stage_count != 0u,
        recomp_d3d_draw_uses_discard(draw), recomp_d3d_draw_per_pixel_lighting()};
    const ShaderPair shaders = lookupShaders(presenter, shader_key, kOutputShaded, presenter->msaa_count);
    if (shaders.vertex == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;

    BoundTarget bound;
    const RecompD3dPresenterError target_error = bindTarget(presenter, draw.target, bound);
    if (target_error != RECOMP_D3D_PRESENTER_OK) return target_error;
    SDL_Rect scissor{0, 0, static_cast<int>(bound.host_width), static_cast<int>(bound.host_height)};
    if (draw.has_scissor) {
        if (draw.scissor[0] < 0 || draw.scissor[1] < 0 ||
            draw.scissor[2] < draw.scissor[0] || draw.scissor[3] < draw.scissor[1])
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        double edges[4];
        for (unsigned i = 0u; i < 4u; ++i) {
            edges[i] = draw.scissor[i] * static_cast<double>(i % 2u == 0u ? bound.scale_x : bound.scale_y);
            if (!std::isfinite(edges[i]) || edges[i] > 32767.0) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
            edges[i] = std::floor(edges[i] + 0.5);
        }
        // Metal requires the scissor inside the target.
        const int left = static_cast<int>(std::min<double>(edges[0], bound.host_width));
        const int top = static_cast<int>(std::min<double>(edges[1], bound.host_height));
        const int right = static_cast<int>(std::min<double>(edges[2], bound.host_width));
        const int bottom = static_cast<int>(std::min<double>(edges[3], bound.host_height));
        scissor = {left, top, right - left, bottom - top};
    }
    if (draw.has_texture) {
        const RenderTargetEntry *sampled = findRenderTarget(presenter, draw.texture);
        if (sampled != nullptr && sampled->render == bound.color) {
            std::fprintf(stderr, "recomp d3d presenter: cannot sample active render target data=0x%08X\n",
                draw.texture.data);
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }
    useTarget(presenter, bound.color, bound.depth);
    ShaderPair drawn = shaders;
    if (presenter->segment.depth_copy != nullptr) {
        const uint8_t copy_output = presenter->ao_copy_reversed ? kOutputDepthCopyR16 : kOutputDepthCopy;
        drawn = lookupShaders(presenter, shader_key, copy_output, presenter->msaa_count);
        if (drawn.vertex == nullptr) {
            dropAoCopy(presenter, bound.color, bound.depth);
            drawn = shaders;
        }
    }

    SDL_GPUTexture *texture = nullptr, *mask = nullptr, *bump = nullptr;
    const RecompD3dPresenterError texture_error = recompD3dResolveDrawTextures(
        draw, layout,
        [presenter](const RecompD3dTextureSample &sample) {
            return lookupTexture(presenter, sample);
        },
        [](SDL_GPUTexture *) {}, [](SDL_GPUTexture *) {},
        texture, mask, bump);
    if (texture_error != RECOMP_D3D_PRESENTER_OK) return texture_error;
    recompD3dCountDrawTexture(draw_texture_tally, draw, texture != nullptr);

    RecompD3dDrawTargetState target_state{};
    target_state.viewport[2] = static_cast<float>(bound.host_width);
    target_state.viewport[3] = static_cast<float>(bound.host_height);
    target_state.viewport[5] = 1.0f;
    target_state.scale_x = bound.scale_x;
    target_state.scale_y = bound.scale_y;
    if (motionJitters(presenter, draw, layout)) {
        target_state.jitter[0] = presenter->motion_jitter[0];
        target_state.jitter[1] = presenter->motion_jitter[1];
    }
    RecompD3dDrawConstants constants;
    if (!recomp_d3d_draw_constants(draw, layout, target_state, texture != nullptr, scaled_bias, constants)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }

    const auto *source_indices = static_cast<const uint16_t *>(draw.index_bytes);
    const void *vertices = draw.vertex_bytes;
    uint32_t vertex_bytes = draw.vertex_stride * draw.vertex_count;
    uint32_t stride = draw.vertex_stride;
    // Reused across draws (rain sends thousands of line draws); queueDraw copies both.
    static thread_local std::vector<uint16_t> expanded_indices;
    static thread_local std::vector<WideVertex> wide;
    wide.clear();
    const void *indices = draw.index_bytes;
    uint32_t index_count = draw.index_count;
    if (draw.primitive_type == 7u) {
        if (draw.triangle_count > kRecompD3dMaxFanTriangles || draw.triangle_count + 2u > draw.index_count)
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        expanded_indices.resize(draw.triangle_count * 3u);
        if (!recompD3dExpandFanIndices(source_indices, draw.index_count, draw.triangle_count,
                expanded_indices.data())) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        indices = expanded_indices.data();
        index_count = draw.triangle_count * 3u;
    }
    if (geometry_line) {
        const float *style = constants.core + kRecompD3dDrawStyleOffset;
        const auto fetch = [&](uint16_t index, LineVertex &vertex) {
            if (index >= draw.vertex_count) return false;
            const auto *bytes = static_cast<const uint8_t *>(draw.vertex_bytes) +
                static_cast<size_t>(index) * draw.vertex_stride;
            float position[3];
            uint32_t diffuse;
            std::memcpy(position, bytes + layout.position_offset, sizeof position);
            std::memcpy(&diffuse, bytes + layout.diffuse_offset, sizeof diffuse);
            for (unsigned column = 0u; column < 4u; ++column) {
                vertex.clip[column] = position[0] * constants.core[column] + position[1] * constants.core[4u + column] +
                    position[2] * constants.core[8u + column] + constants.core[12u + column];
            }
            vertex.color[0] = ((diffuse >> 16u) & 0xffu) / 255.0f;
            vertex.color[1] = ((diffuse >> 8u) & 0xffu) / 255.0f;
            vertex.color[2] = (diffuse & 0xffu) / 255.0f;
            vertex.color[3] = (diffuse >> 24u) / 255.0f;
            return true;
        };
        for (uint32_t i = 0u; i + 1u < draw.index_count; i += 2u) {
            LineVertex a{}, b{};
            if (!fetch(source_indices[i], a) || !fetch(source_indices[i + 1u], b)) {
                return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
            }
            expandLine(a, b, style, wide);
            if (wide.size() > 65535u) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        if (wide.empty() || wide.size() > 65535u) return wide.empty() ? RECOMP_D3D_PRESENTER_OK
            : RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        // The expanded vertices are clip space already.
        std::fill(constants.core, constants.core + 16, 0.0f);
        constants.core[0] = constants.core[5] = constants.core[10] = constants.core[15] = 1.0f;
        expanded_indices.resize(wide.size());
        for (size_t i = 0u; i < wide.size(); ++i) expanded_indices[i] = static_cast<uint16_t>(i);
        vertices = wide.data();
        vertex_bytes = static_cast<uint32_t>(wide.size() * sizeof(WideVertex));
        stride = sizeof(WideVertex);
        indices = expanded_indices.data();
        index_count = static_cast<uint32_t>(wide.size());
    }

    PipelineState state{};
    state.draw = &draw;
    state.shaders = drawn;
    state.depth_copy = presenter->segment.depth_copy != nullptr;
    state.fvf = shader_fvf;
    state.stride = stride;
    state.primitive = primitive;
    state.cull = geometry_line ? RECOMP_D3D_CULL_NONE : draw.cull_mode;
    state.color_format = SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM;
    state.depth_format = bound.depth != nullptr ? presenter->depth_format : SDL_GPU_TEXTUREFORMAT_INVALID;
    state.samples = bound.samples;
    state.slope_bias = scaled_bias ? 0.0f
        : scaled_slope ? recomp_d3d_native_slope_bias(draw.slope_scaled_depth_bias, bound.scale_x, bound.scale_y)
        : draw.slope_scaled_depth_bias;
    SDL_GPUGraphicsPipeline *pipeline = lookupPipeline(presenter, state);
    if (pipeline == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    // Only depth-writing draws without stencil tests write ambient occlusion's depth.
    SDL_GPUGraphicsPipeline *replay_pipeline = nullptr;
    const bool stencil_tested = draw.depth.stencil_enable && draw.depth.stencil_func != RECOMP_D3D_COMPARE_ALWAYS;
    if (presenter->segment.replay_depth != nullptr && draw.depth.depth_test_enable &&
        draw.depth.depth_write_enable && !stencil_tested) {
        PipelineState replay_state = state;
        replay_state.shaders = lookupShaders(presenter, depthOnlyKey(shader_key), kOutputDepthOnly, 1u);
        replay_state.depth_only = true;
        replay_state.color_format = SDL_GPU_TEXTUREFORMAT_INVALID;
        replay_state.depth_format = presenter->ao_replay_format;
        replay_state.samples = SDL_GPU_SAMPLECOUNT_1;
        if (replay_state.shaders.vertex != nullptr) replay_pipeline = lookupPipeline(presenter, replay_state);
        if (replay_pipeline == nullptr) dropAoCopy(presenter, bound.color, bound.depth);
    }

    const bool volume = draw.texture.volume_depth != 0u;
    DrawBindings bindings{};
    bindings.textures[0] = !volume && texture != nullptr ? texture : presenter->white_texture;
    bindings.textures[1] = mask != nullptr ? mask : presenter->white_texture;
    bindings.textures[2] = bump != nullptr ? bump : presenter->white_texture;
    bindings.textures[3] = volume && texture != nullptr ? texture : presenter->white_volume;
    bindings.samplers[0] = draw.four_tap_filter || draw.has_alpha_mask ||
            (draw.program_count && (!draw.address_u || !draw.address_v))
        ? presenter->filter_sampler
        : lookupDrawSampler(presenter, draw.address_u, draw.address_v, draw.point_min_filter,
            draw.point_mag_filter, draw.point_mip_filter, draw.mip_lod_bias,
            volume ? draw.address_w : 1u);
    bindings.samplers[1] = draw.program_alpha_mask ? presenter->program_mask_sampler
        : draw.has_reflection || draw.distortion || draw.stage1_alpha_mask || draw.bump_env ||
            draw.projected_stage_count != 0u
        ? lookupDrawSampler(presenter, draw.reflection_address_u, draw.reflection_address_v,
            false, false, draw.reflection_point_mip_filter, draw.reflection_mip_lod_bias)
        : presenter->filter_sampler;
    bindings.samplers[2] = draw.reflection_stage2 || draw.projected_stage_count != 0u
        ? lookupDrawSampler(presenter, draw.reflection_stage2_address_u, draw.reflection_stage2_address_v,
            false, false, draw.reflection_stage2_point_mip_filter, draw.reflection_stage2_mip_lod_bias)
        : draw.bump_env ? lookupDrawSampler(presenter, draw.bump_address_u, draw.bump_address_v,
            false, false, false, 0.0f)
        : presenter->filter_sampler;
    // The volume samples with the stage-0 sampler, as guest_sampler on D3D11.
    bindings.samplers[3] = bindings.samplers[0];
    // The LOD bias each chosen sampler carries; Metal applies it in the shader.
    const auto biasOf = [&](unsigned slot, float bias) {
        bindings.sampler_bias[slot] = bindings.samplers[slot] == presenter->filter_sampler ||
            bindings.samplers[slot] == presenter->program_mask_sampler ? 0.0f : bias;
    };
    biasOf(0u, draw.mip_lod_bias);
    biasOf(1u, draw.has_reflection || draw.distortion || draw.stage1_alpha_mask || draw.bump_env ||
        draw.projected_stage_count != 0u ? draw.reflection_mip_lod_bias : 0.0f);
    biasOf(2u, draw.reflection_stage2 || draw.projected_stage_count != 0u
        ? draw.reflection_stage2_mip_lod_bias : 0.0f);
    bindings.sampler_bias[3] = bindings.sampler_bias[0];
    for (SDL_GPUSampler *sampler : bindings.samplers) {
        if (sampler == nullptr) {
            // Each later draw repeats it; the worker's decline line counts them.
            static bool logged = false;
            if (!logged) std::fprintf(stderr, "recomp d3d presenter: sampler create failed: %s\n", SDL_GetError());
            logged = true;
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
    }
    {
        float blend_factor[4];
        recompD3dBlendConstant(draw.blend, blend_factor);
        bindings.blend_constants = {blend_factor[0], blend_factor[1], blend_factor[2], blend_factor[3]};
    }
    /* D3D8 maps clip space onto the viewport and clips there, so a sub-rect
       viewport (the select-screen portrait) must not reach the full target. */
    bindings.viewport = sub_viewport
        ? SDL_GPUViewport{draw.viewport[0] * bound.scale_x, draw.viewport[1] * bound.scale_y,
            draw.viewport[2] * bound.scale_x, draw.viewport[3] * bound.scale_y, draw.viewport[4], draw.viewport[5]}
        : SDL_GPUViewport{0.0f, 0.0f, static_cast<float>(bound.host_width),
            static_cast<float>(bound.host_height), 0.0f, 1.0f};
    bindings.scissor = scissor;

    const uint8_t merge_mode = primitive == SDL_GPU_PRIMITIVETYPE_TRIANGLELIST ? 1u
        : primitive == SDL_GPU_PRIMITIVETYPE_TRIANGLESTRIP ? 2u : 0u;
    const bool writes_ds = bound.depth != nullptr &&
        (draw.depth.depth_write_enable || (draw.depth.stencil_enable && draw.depth.stencil_write_mask != 0u));
    /* An open visibility test batches counted draws into count_segment so the
       render pass does not flip twice per draw. Depth/stencil writes flush
       before taking effect so depth/stencil-test semantics stay exact. */
    if (presenter->visibility_open && prepareCount(presenter, bound)) {
        const ShaderPair counting = lookupShaders(presenter, shader_key, kOutputOne, presenter->msaa_count);
        PipelineState count_state = state;
        count_state.shaders = counting;
        count_state.color_format = kCountFormat;
        count_state.count_pass = true;
        count_state.depth_copy = false;
        SDL_GPUGraphicsPipeline *count_pipeline =
            counting.vertex != nullptr ? lookupPipeline(presenter, count_state) : nullptr;
        if (count_pipeline != nullptr) {
            Segment &count_seg = presenter->count_segment;
            if (!count_seg.draws.empty() &&
                (count_seg.color != presenter->visibility_active.count || count_seg.depth != bound.depth)) {
                flushAllSegments(presenter);
            }
            count_seg.color = presenter->visibility_active.count;
            count_seg.depth = bound.depth;
            count_seg.depth_copy = nullptr;
            queueDraw(count_seg, count_pipeline, merge_mode, stride, vertices, vertex_bytes, indices, index_count,
                constants, bindings, static_cast<uint8_t>(draw.depth.stencil_ref), counting.ps_buffers);
        }
    }
    if (writes_ds && !presenter->count_segment.draws.empty()) {
        flushAllSegments(presenter);
    }
    queueDraw(presenter->segment, pipeline, merge_mode, stride, vertices, vertex_bytes, indices, index_count,
        constants, bindings, static_cast<uint8_t>(draw.depth.stencil_ref), drawn.ps_buffers, replay_pipeline);
    if (presenter->segment.depth_copy != nullptr && draw.depth.depth_test_enable && draw.depth.depth_write_enable) {
        presenter->depth_copy_state = DepthCopyState::Dirty;
    }
    markWritten(presenter, bound);
    presenter->last_bound = {bound.host_width, bound.scale_x, bound.scale_y};
    ++presenter->draw_count;
    if (scaled_slope) {
        ++presenter->scaled_bias_draws;
        presenter->scaled_bias_indices += index_count;
    }
    return RECOMP_D3D_PRESENTER_OK;
}

/* ---- Visibility ----------------------------------------------------------- */

/* A repeated BEGIN restarts counting, as the SDK's CLEAR_REPORT_VALUE does. */
RecompD3dPresenterError beginVisibility(RecompD3dPresenter *presenter)
{
    if (presenter->visibility_open) {
        // Discard unsubmitted counts for the restarted query before clearing count.
        presenter->count_segment.draws.clear();
        presenter->count_segment.vertex_data.clear();
        presenter->count_segment.index_data.clear();
        presenter->count_segment.uniform_data.clear();
        if (presenter->visibility_active.count != nullptr) {
            flushSegment(presenter);
            const SDL_FColor zero{};
            queueColorClear(presenter, presenter->visibility_active.count, zero);
        }
        return RECOMP_D3D_PRESENTER_OK;
    }
    presenter->visibility_active = {};
    presenter->visibility_open = true;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError endVisibility(RecompD3dPresenter *presenter, uint32_t index, const LastBoundScale &last)
{
    if (!presenter->visibility_open) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    presenter->visibility_open = false;
    VisibilityQuery query = presenter->visibility_active;
    presenter->visibility_active = {};
    query.index = index;
    // Host pixels per guest pixel of the target bound when counting ends.
    query.host_pixels_per_guest_pixel = last.scale_x * last.scale_y;
    if (query.count != nullptr) {
        flushAllSegments(presenter);
        flushPendingClearFor(presenter, query.count);
        SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
        SDL_GPUTexture *counts = query.count;
        if (query.samples != SDL_GPU_SAMPLECOUNT_1) {
            resolveTarget(presenter, query.count, query.resolved, true);
            counts = query.resolved;
        }
        SDL_GPUBlitInfo widen{};
        widen.source.texture = counts;
        widen.source.w = query.width;
        widen.source.h = query.height;
        widen.destination.texture = query.reduce;
        widen.destination.w = query.width;
        widen.destination.h = query.height;
        widen.load_op = SDL_GPU_LOADOP_DONT_CARE;
        widen.filter = SDL_GPU_FILTER_NEAREST;
        SDL_BlitGPUTexture(commands, &widen);
        /* Averaging mip levels sums the counts without a compute pass. Read
           the deepest level each halving of which stays even, so every texel
           is an exact box average, or one of at most 16x16 texels. */
        SDL_GenerateMipmapsForGPUTexture(commands, query.reduce);
        query.level = 0u;
        while (((query.width >> query.level) & 1u) == 0u && ((query.height >> query.level) & 1u) == 0u &&
               std::max(query.width >> query.level, query.height >> query.level) > 16u) {
            ++query.level;
        }
        query.level_width = std::max(query.width >> query.level, 1u);
        query.level_height = std::max(query.height >> query.level, 1u);
        SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD,
            query.level_width * query.level_height * 4u, 0};
        // A reused query's buffer already fits: the level size follows the count's size.
        if (query.download == nullptr) query.download = SDL_CreateGPUTransferBuffer(presenter->device, &info);
        SDL_GPUCopyPass *pass = query.download != nullptr ? SDL_BeginGPUCopyPass(commands) : nullptr;
        if (pass == nullptr) {
            std::fprintf(stderr, "recomp d3d presenter: visibility download failed: %s\n", SDL_GetError());
            releaseQuery(presenter, query);
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
        SDL_GPUTextureRegion region{query.reduce, query.level, 0u, 0u, 0u, 0u,
            query.level_width, query.level_height, 1u};
        SDL_GPUTextureTransferInfo destination{query.download, 0u, 0u, 0u};
        SDL_DownloadFromGPUTexture(pass, &region, &destination);
        SDL_EndGPUCopyPass(pass);
        /* The result is polled next frame; submitting now, as the SDK's push
           buffer kick does, lets the GPU finish it meanwhile. */
        query.fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        presenter->command_buffer = nullptr;
        if (query.fence == nullptr) {
            std::fprintf(stderr, "recomp d3d presenter: visibility submit failed: %s\n", SDL_GetError());
            releaseQuery(presenter, query);
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
    }
    presenter->visibility_pending.push_back(query);
    return RECOMP_D3D_PRESENTER_OK;
}

/* ---- Coverage --------------------------------------------------------------- */

/* The D3D11 backend draws a coverage probe under an occlusion query and waits
   for it. A synchronous GPU readback here would stall the frame, so the probe
   rasterizes on the CPU: transform, clip to 0 <= z <= w, cull, and test pixel
   centers (sample positions with MSAA) inside viewport, scissor and target. */
bool triangleCovers(const float (&clip)[3][4], RecompD3dCullMode cull, const float (&rect)[4],
    const float (&test)[4], SDL_GPUSampleCount samples)
{
    // Clip against z >= 0, z <= w and w > 0 (Sutherland-Hodgman on a small stack polygon).
    struct ClipVertex { float v[4]; };
    ClipVertex buf[2][16];
    unsigned cur = 0u, count = 3u;
    for (unsigned i = 0u; i < 3u; ++i) std::memcpy(buf[0][i].v, clip[i], sizeof clip[i]);
    for (unsigned plane = 0u; plane < 3u && count != 0u; ++plane) {
        const auto distance = [plane](const ClipVertex &c) {
            return plane == 0u ? c.v[2] : plane == 1u ? c.v[3] - c.v[2] : c.v[3] - 1e-6f;
        };
        const unsigned next = cur ^ 1u;
        unsigned kept = 0u;
        for (unsigned i = 0u; i < count; ++i) {
            const ClipVertex &a = buf[cur][i], &b = buf[cur][(i + 1u) % count];
            const float da = distance(a), db = distance(b);
            if (da >= 0.0f && kept < 16u) buf[next][kept++] = a;
            if ((da >= 0.0f) != (db >= 0.0f) && kept < 16u) {
                const float t = da / (da - db);
                ClipVertex c;
                for (unsigned k = 0u; k < 4u; ++k) c.v[k] = a.v[k] + (b.v[k] - a.v[k]) * t;
                buf[next][kept++] = c;
            }
        }
        cur = next;
        count = kept;
    }
    if (count < 3u) return false;
    /* Window space with y down: x' = left + (x/w + 1) * width/2, y' = top + (1 - y/w) * height/2.
       Rasterizers snap vertices to 1/256 pixel (8 subpixel bits), which can
       give a collinear triangle area, so the probe snaps too. */
    const auto snap = [](float value) { return std::nearbyint(value * 256.0f) / 256.0f; };
    float screen[16][2];
    for (unsigned i = 0u; i < count; ++i) {
        const float *v = buf[cur][i].v;
        screen[i][0] = snap(rect[0] + (v[0] / v[3] + 1.0f) * 0.5f * (rect[2] - rect[0]));
        screen[i][1] = snap(rect[1] + (1.0f - v[1] / v[3]) * 0.5f * (rect[3] - rect[1]));
    }
    float area = 0.0f;
    for (unsigned i = 0u; i < count; ++i) {
        const float *a = screen[i], *b = screen[(i + 1u) % count];
        area += a[0] * b[1] - b[0] * a[1];
    }
    if (area == 0.0f) return false;
    /* With y down, a positive area is clockwise on screen. D3D11 culls
       clockwise triangles for CULL_CLOCKWISE (FrontCounterClockwise) and
       counterclockwise ones otherwise. */
    if (cull == RECOMP_D3D_CULL_CLOCKWISE && area > 0.0f) return false;
    if (cull == RECOMP_D3D_CULL_COUNTER_CLOCKWISE && area < 0.0f) return false;
    float min_x = test[2], min_y = test[3], max_x = test[0], max_y = test[1];
    for (unsigned i = 0u; i < count; ++i) {
        min_x = std::min(min_x, screen[i][0]);
        min_y = std::min(min_y, screen[i][1]);
        max_x = std::max(max_x, screen[i][0]);
        max_y = std::max(max_y, screen[i][1]);
    }
    // Pixels whose samples can lie inside both the triangle and the test rectangle.
    const int x0 = static_cast<int>(std::floor(std::max(min_x, test[0])));
    const int y0 = static_cast<int>(std::floor(std::max(min_y, test[1])));
    const int x1 = static_cast<int>(std::ceil(std::min(max_x, test[2])));
    const int y1 = static_cast<int>(std::ceil(std::min(max_y, test[3])));
    static const float centers[1][2] = {{0.5f, 0.5f}};
    static const float two[2][2] = {{0.75f, 0.75f}, {0.25f, 0.25f}};
    static const float four[4][2] = {{0.375f, 0.125f}, {0.875f, 0.375f}, {0.125f, 0.625f}, {0.625f, 0.875f}};
    static const float eight[8][2] = {{0.5625f, 0.3125f}, {0.4375f, 0.6875f}, {0.8125f, 0.5625f},
        {0.3125f, 0.1875f}, {0.1875f, 0.8125f}, {0.0625f, 0.4375f}, {0.6875f, 0.9375f}, {0.9375f, 0.0625f}};
    const float (*points)[2] = centers;
    unsigned point_count = 1u;
    if (samples == SDL_GPU_SAMPLECOUNT_2) { points = two; point_count = 2u; }
    if (samples == SDL_GPU_SAMPLECOUNT_4) { points = four; point_count = 4u; }
    if (samples == SDL_GPU_SAMPLECOUNT_8) { points = eight; point_count = 8u; }
    const float sign = area > 0.0f ? 1.0f : -1.0f;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            for (unsigned s = 0u; s < point_count; ++s) {
                const float px = x + points[s][0], py = y + points[s][1];
                bool inside = px >= test[0] && px < test[2] && py >= test[1] && py < test[3];
                for (unsigned i = 0u; i < count && inside; ++i) {
                    const float *a = screen[i], *b = screen[(i + 1u) % count];
                    inside = sign * ((b[0] - a[0]) * (py - a[1]) - (b[1] - a[1]) * (px - a[0])) >= 0.0f;
                }
                if (inside) return true;
            }
        }
    }
    return false;
}

/* ---- Presentation ------------------------------------------------------------ */

/* The Windows virtual-key code of each key the input host reads; the
   keyboard model latches presses between guest samples, as on Windows. */
uint32_t virtualKey(SDL_Scancode code)
{
    if (code >= SDL_SCANCODE_A && code <= SDL_SCANCODE_Z) return 'A' + (code - SDL_SCANCODE_A);
    // Keys private/keyboard.json can bind (input_host_win32.c).
    if (code >= SDL_SCANCODE_1 && code <= SDL_SCANCODE_9) return '1' + (code - SDL_SCANCODE_1);
    if (code == SDL_SCANCODE_0) return '0';
    if (code >= SDL_SCANCODE_F1 && code <= SDL_SCANCODE_F12) return 0x70u + (code - SDL_SCANCODE_F1);
    switch (code) {
    case SDL_SCANCODE_TAB: return 0x09u;
    case SDL_SCANCODE_SPACE: return 0x20u;
    case SDL_SCANCODE_BACKSPACE: return 0x08u;
    case SDL_SCANCODE_RETURN: return 0x0du;
    case SDL_SCANCODE_ESCAPE: return 0x1bu;
    case SDL_SCANCODE_LEFT: return 0x25u;
    case SDL_SCANCODE_UP: return 0x26u;
    case SDL_SCANCODE_RIGHT: return 0x27u;
    case SDL_SCANCODE_DOWN: return 0x28u;
    // The free camera's own keys (input_host_win32.c).
    case SDL_SCANCODE_LSHIFT: case SDL_SCANCODE_RSHIFT: return 0x10u;
    case SDL_SCANCODE_LCTRL: case SDL_SCANCODE_RCTRL: return 0x11u;
    case SDL_SCANCODE_PERIOD: return 0xbeu;
    case SDL_SCANCODE_GRAVE: return 0xc0u;
    case SDL_SCANCODE_BACKSLASH: return 0xdcu;
    case SDL_SCANCODE_LEFTBRACKET: return 0xdbu;
    case SDL_SCANCODE_RIGHTBRACKET: return 0xddu;
    default: return RECOMP_INPUT_KEY_COUNT;
    }
}

void pumpEvents(RecompD3dPresenter *presenter)
{
    // Text input can show the Steam Deck's keyboard, so it is on only while a text box is open.
    const bool wanted = recomp_input_keyboard_text_wanted();
    if (wanted != SDL_TextInputActive(presenter->window))
        (void)(wanted ? SDL_StartTextInput(presenter->window) : SDL_StopTextInput(presenter->window));
    SDL_PumpEvents();
    SDL_Event event;
    while (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) > 0) {
        // F11 and Alt+Enter switch fullscreen and never reach the game.
        if (event.type == SDL_EVENT_KEY_DOWN && (event.key.key == SDLK_F11 ||
                ((event.key.mod & SDL_KMOD_ALT) != 0 && (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER)))) {
            // Not saved: the setting keeps its mode for the next launch.
            if (!event.key.repeat) setWindowMode(presenter, presenter->display_mode != 0u ? 0u : presenter->preferred_fullscreen);
            continue;
        }
        // The menus read typed text as Windows' WM_CHAR gives it, control keys included.
        if (event.type == SDL_EVENT_KEY_DOWN) {
            const SDL_Keycode key = event.key.key;
            const char control = key == SDLK_RETURN || key == SDLK_KP_ENTER ? '\r' : key == SDLK_ESCAPE ? 0x1b
                : key == SDLK_BACKSPACE ? '\b' : key == SDLK_TAB ? '\t' : 0;
            if (control != 0) recomp_input_keyboard_char(static_cast<uint32_t>(control));
        } else if (event.type == SDL_EVENT_TEXT_INPUT) {
            for (const char *at = event.text.text; *at != '\0'; ++at)
                recomp_input_keyboard_char(static_cast<unsigned char>(*at)); // takes ASCII only
        }
        if ((event.type == SDL_EVENT_KEY_DOWN || event.type == SDL_EVENT_KEY_UP) && !event.key.repeat) {
            recomp_input_keyboard_event(virtualKey(event.key.scancode), event.type == SDL_EVENT_KEY_DOWN);
        } else if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
            recomp_input_keyboard_reset();
        } else if (event.type == SDL_EVENT_WINDOW_HDR_STATE_CHANGED || event.type == SDL_EVENT_WINDOW_DISPLAY_CHANGED) {
            presenter->hdr.changed = true;
        } else if (event.type == SDL_EVENT_QUIT) {
            presenter->close_requested = true;
        } else if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
            (event.window.windowID == 0u || event.window.windowID == SDL_GetWindowID(presenter->window))) {
            presenter->close_requested = true;
        }
    }
}

/* Downloads a whole single-sample BGRA texture into a BMP and waits for it. */
void dumpTexture(RecompD3dPresenter *presenter, SDL_GPUTexture *texture, uint32_t width, uint32_t height,
    const char *path)
{
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, width * height * 4u, 0};
    SDL_GPUTransferBuffer *download = SDL_CreateGPUTransferBuffer(presenter->device, &info);
    if (download == nullptr) return;
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands)) {
        SDL_GPUTextureRegion region{texture, 0u, 0u, 0u, 0u, 0u, width, height, 1u};
        SDL_GPUTextureTransferInfo destination{download, 0u, 0u, 0u};
        SDL_DownloadFromGPUTexture(pass, &region, &destination);
        SDL_EndGPUCopyPass(pass);
    }
    SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
    presenter->command_buffer = nullptr;
    if (fence != nullptr) {
        SDL_WaitForGPUFences(presenter->device, true, &fence, 1u);
        SDL_ReleaseGPUFence(presenter->device, fence);
        if (const auto *pixels = static_cast<const uint8_t *>(
                SDL_MapGPUTransferBuffer(presenter->device, download, false))) {
            const bool wrote = recompD3dWriteBmp(
                path, pixels, width, height, static_cast<size_t>(width) * 4u);
            SDL_UnmapGPUTransferBuffer(presenter->device, download);
            if (wrote) {
                std::fprintf(stderr, "recomp d3d presenter: frame dump path=%s size=%ux%u present=%u\n",
                    path, width, height, presenter->present_count + 1u);
            }
        }
    }
    SDL_ReleaseGPUTransferBuffer(presenter->device, download);
}

/* Saves the game's frame as shown (after SMAA and gamma), without the overlay
   drawn on the window. The download waits for the GPU, so only a requested
   screenshot pays for it. */
void saveScreenshot(RecompD3dPresenter *presenter, SDL_GPUTexture *frame)
{
    const uint32_t width = mainWidth(presenter), height = mainHeight(presenter);
    SDL_GPUTransferBufferCreateInfo info{SDL_GPU_TRANSFERBUFFERUSAGE_DOWNLOAD, width * height * 4u, 0};
    SDL_GPUTransferBuffer *download = SDL_CreateGPUTransferBuffer(presenter->device, &info);
    bool saved = false;
    if (download != nullptr) {
        SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
        if (SDL_GPUCopyPass *pass = SDL_BeginGPUCopyPass(commands)) {
            SDL_GPUTextureRegion region{frame, 0u, 0u, 0u, 0u, 0u, width, height, 1u};
            SDL_GPUTextureTransferInfo destination{download, 0u, 0u, 0u};
            SDL_DownloadFromGPUTexture(pass, &region, &destination);
            SDL_EndGPUCopyPass(pass);
        }
        SDL_GPUFence *fence = SDL_SubmitGPUCommandBufferAndAcquireFence(commands);
        presenter->command_buffer = nullptr;
        if (fence != nullptr) {
            SDL_WaitForGPUFences(presenter->device, true, &fence, 1u);
            SDL_ReleaseGPUFence(presenter->device, fence);
            if (const auto *pixels = static_cast<const uint8_t *>(
                    SDL_MapGPUTransferBuffer(presenter->device, download, false))) {
                recomp_screenshot_save(pixels, width, height, width * 4u);
                saved = true;
                SDL_UnmapGPUTransferBuffer(presenter->device, download);
            }
        }
        SDL_ReleaseGPUTransferBuffer(presenter->device, download);
    }
    if (!saved) std::fprintf(stderr, "recomp screenshot: %s\n", SDL_GetError());
}

const char *frameDumpPath(RecompD3dPresenter *presenter, uint32_t present_count, char (&burst)[1024])
{
    return recompD3dFrameDumpPath(present_count, SDL_GetTicks(),
        presenter->frame_dump_count, presenter->next_frame_dump_ms, burst);
}

const char kGammaShader[] =
    "[[vk::binding(0, 2)]] Texture2D pixels : register(t0);\n"
    "[[vk::binding(0, 2)]] SamplerState pixel_sampler : register(s0);\n"
    "[[vk::binding(0, RECOMP_UNIFORM_SET)]] cbuffer Gamma : register(b0) { " RECOMP_OUTPUT_PASS_FIELDS " };\n"
    RECOMP_FULLSCREEN_TRIANGLE_VS
    RECOMP_OUTPUT_PASS_HLSL
    "float4 ps_main(float4 p : SV_Position) : SV_Target { return outputPixel(p); }\n";

#include "d3d_smaa_sdl.h"

void releaseGamma(RecompD3dPresenter *presenter)
{
    if (presenter->gamma_pipeline != nullptr) SDL_ReleaseGPUGraphicsPipeline(presenter->device, presenter->gamma_pipeline);
    if (presenter->gamma_target != nullptr) SDL_ReleaseGPUTexture(presenter->device, presenter->gamma_target);
    presenter->gamma_pipeline = nullptr;
    presenter->gamma_target = nullptr;
}

bool ensureGammaPass(RecompD3dPresenter *presenter)
{
    if (presenter->gamma_pipeline != nullptr) return true;
    presenter->gamma_target = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER,
        mainWidth(presenter), mainHeight(presenter));
    if (presenter->gamma_target != nullptr) {
        presenter->gamma_pipeline = createFullscreenPipeline(presenter, kGammaShader, 1u, 1u,
            SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM);
    }
    if (presenter->gamma_pipeline == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: gamma pass unavailable: %s\n", SDL_GetError());
        releaseGamma(presenter);
    }
    return presenter->gamma_pipeline != nullptr;
}

RecompD3dPresenterError submitGamma(RecompD3dPresenter *presenter, const uint8_t (&ramp)[3][256])
{
    bool enabled = false;
    float values[256][4]{};
    for (unsigned i = 0u; i < 256u; ++i) {
        for (unsigned channel = 0u; channel < 3u; ++channel) {
            values[i][channel] = ramp[channel][i] / 255.0f;
            enabled |= ramp[channel][i] != i;
        }
    }
    if (enabled && !ensureGammaPass(presenter)) {
        std::fprintf(stderr, "recomp d3d presenter: gamma pass create failed: %s\n", SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    std::memcpy(presenter->gamma_ramp, values, sizeof values);
    presenter->gamma_enabled = enabled;
    return RECOMP_D3D_PRESENTER_OK;
}

void reportPerformance(RecompD3dPresenter *presenter)
{
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    if (presenter->second_presents++ == 0u) {
        presenter->second_start = now;
        presenter->second_cpu_ns = presenter->second_gpu_wait_ns = presenter->second_sleep_ns = 0;
    } else presenter->second_max_ms = std::max(presenter->second_max_ms,
        std::chrono::duration<double, std::milli>(now - presenter->last_present).count());
    presenter->last_present = now;
    const double elapsed_ms = std::chrono::duration<double, std::milli>(now - presenter->second_start).count();
    if (elapsed_ms < 1000.0) return;
    const uint32_t frames = presenter->second_presents - 1u;
    const double fps = frames * 1000.0 / elapsed_ms;
    char title[96];
    std::snprintf(title, sizeof title, "DOA2U Recomp%s | %.1f FPS | %.1f ms/frame",
        recompD3dUnpacedRun() ? " (unpaced)" : "", fps, elapsed_ms / frames);
    SDL_SetWindowTitle(presenter->window, title);
    const double denom = frames ? frames * 1e6 : 1.0;
    std::fprintf(stderr, "recomp performance: present=%u fps=%.2f frame_ms=%.3f max_ms=%.1f "
        "cpu_ms=%.3f gpu_wait_ms=%.3f sleep_ms=%.3f draws=%u "
        "scaled_bias_draws=%u scaled_bias_indices=%u scaled_bias=%s\n",
        presenter->present_count, fps, elapsed_ms / frames, presenter->second_max_ms,
        presenter->second_cpu_ns / denom, presenter->second_gpu_wait_ns / denom,
        presenter->second_sleep_ns / denom,
        frames ? presenter->draw_count / frames : 0u,
        frames ? presenter->scaled_bias_draws / frames : 0u,
        frames ? presenter->scaled_bias_indices / frames : 0u,
        presenter->native_depth_bias ? "native" : "sv_depth");
    presenter->second_presents = 1u;
    presenter->second_start = now;
    presenter->second_max_ms = 0.0;
    presenter->draw_count = 0u;
    presenter->scaled_bias_draws = presenter->scaled_bias_indices = 0u;
    presenter->second_cpu_ns = presenter->second_gpu_wait_ns = presenter->second_sleep_ns = 0;
}

/* Keeps guest pixels uncorrected: gamma is display state and must not feed
   back into later draws or compound when a frame is presented twice. */
SDL_GPUTexture *applyGamma(RecompD3dPresenter *presenter, SDL_GPUCommandBuffer *commands, SDL_GPUTexture *picture)
{
    // The same pass sharpens with CAS, with or without a ramp.
    if (presenter->sharpen > 0.0f && !ensureGammaPass(presenter)) presenter->sharpen = 0.0f;
    if (presenter->gamma_enabled || presenter->sharpen > 0.0f) {
        SDL_GPUColorTargetInfo target{};
        target.texture = presenter->gamma_target;
        target.load_op = SDL_GPU_LOADOP_DONT_CARE;
        target.store_op = SDL_GPU_STOREOP_STORE;
        if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &target, 1, nullptr)) {
            SDL_BindGPUGraphicsPipeline(pass, presenter->gamma_pipeline);
            const SDL_GPUTextureSamplerBinding pixels{picture, presenter->point_sampler};
            SDL_BindGPUFragmentSamplers(pass, 0u, &pixels, 1u);
            const RecompOutputPass constants = recomp_output_pass(presenter->gamma_ramp, presenter->gamma_enabled,
                presenter->sharpen, mainWidth(presenter), mainHeight(presenter));
            SDL_PushGPUFragmentUniformData(commands, 0u, &constants, sizeof constants);
            SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
            SDL_EndGPURenderPass(pass);
            picture = presenter->gamma_target;
        }
    }
    return picture;
}

#include "d3d_ao_sdl.h"
#include "d3d_hdr_sdl.h"
#include "d3d_motion_sdl.h"

/* Blits the picture to the window's acquired image in the game's aspect and
   draws the overlay over it. */
void showPicture(RecompD3dPresenter *presenter, SDL_GPUCommandBuffer *commands, SDL_GPUTexture *shown,
    float aspect, SDL_GPUTexture *swapchain, Uint32 swap_width, Uint32 swap_height)
{
    if (swapchain != nullptr && swap_width != 0u && swap_height != 0u) {
        // The picture keeps the game's aspect, which a netplay session may set apart from the window's.
        const float source_aspect = aspect > 0.0f ? aspect
            : presenter->widescreen ? static_cast<float>(presenter->aspect_w) / presenter->aspect_h : 4.0f / 3.0f;
        int x = 0, y = 0, width = static_cast<int>(swap_width), height = static_cast<int>(swap_height);
        if (static_cast<float>(swap_width) / swap_height > source_aspect) {
            width = std::clamp(static_cast<int>(swap_height * source_aspect + 0.5f), 1, static_cast<int>(swap_width));
            x = (static_cast<int>(swap_width) - width) / 2;
        } else {
            height = std::clamp(static_cast<int>(swap_width / source_aspect + 0.5f), 1, static_cast<int>(swap_height));
            y = (static_cast<int>(swap_height) - height) / 2;
        }
        // The runtime's overlay text goes on the window, not the game's back
        // buffer, which the game reads back as its front buffer.
        RecompOverlayText overlay;
        recomp_overlay_take(&overlay);
        const SDL_GPUBlitRegion source = presentSource(presenter, commands, shown,
            static_cast<uint32_t>(width), static_cast<uint32_t>(height));
        if (hdrActive(presenter) && recomp_overlay_empty(&overlay)) {
            releaseHdrImage(presenter);
            // Fast path: decode sRGB and scale to scRGB directly from the game picture.
            hdrPresent(presenter, commands, source.texture, presenter->filter_sampler, source.mip_level,
                swapchain, x, y, width, height, swap_width, swap_height);
            return;
        }
        SDL_GPUTexture *window_image = swapchain;
        if (hdrActive(presenter) && !(window_image = hdrImage(presenter, commands, swapchain, swap_width, swap_height))) return;
        SDL_GPUBlitInfo blit{};
        blit.source = source;
        blit.destination.texture = window_image;
        blit.destination.x = static_cast<Uint32>(x);
        blit.destination.y = static_cast<Uint32>(y);
        blit.destination.w = static_cast<Uint32>(width);
        blit.destination.h = static_cast<Uint32>(height);
        blit.load_op = SDL_GPU_LOADOP_CLEAR;
        blit.clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
        blit.filter = SDL_GPU_FILTER_LINEAR;
        SDL_BlitGPUTexture(commands, &blit);
        recomp_overlay_sdl_gpu_draw(presenter->device, presenter->hdr.window_format, commands,
            window_image, swap_width, swap_height, &overlay);
        if (window_image != swapchain) {
            hdrPresent(presenter, commands, window_image, presenter->point_sampler, 0u, swapchain,
                0, 0, static_cast<int>(swap_width), static_cast<int>(swap_height), swap_width, swap_height);
        }
    }
}

void applyPresentMode(RecompD3dPresenter *presenter)
{
    const bool want = immediate_present.load(std::memory_order_relaxed);
    if (want == presenter->immediate_present_applied) return;
    presenter->immediate_present_applied = want;
    if (presenter->window == nullptr || presenter->vrr) return;
    if (!SDL_SetGPUSwapchainParameters(presenter->device, presenter->window, presenter->hdr.composition,
            presentMode(presenter))) {
        std::fprintf(stderr, "recomp d3d presenter: swapchain present mode failed: %s\n", SDL_GetError());
    }
}

RecompD3dPresenterError submitPresent(RecompD3dPresenter *presenter, const RecompD3dPresenterPresentCommand &present)
{
    if (present.effective_flags != kRecompD3dPresentDefaultFlags || present.swap_counter == 0u) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
#ifndef _WIN32
    pumpEvents(presenter);
#endif
    if (presenter->close_requested) return RECOMP_D3D_PRESENTER_CLOSED;
    flushAllSegments(presenter);
    /* A frame that never drew a 2D layer ends with the scene; occlude it now,
       before the resolve and the output read the picture. */
    if (presenter->ao && presenter->ao_scene && !presenter->ao_done) runAo(presenter);
    presenter->ao_scene = presenter->ao_done = false;
    presenter->ao_fog = {};
    if (presenter->motion.vectors && presenter->motion_scene && !presenter->motion_done) runMotion(presenter);
    if (presenter->motion.vectors && !presenter->motion_done) clearMotion(presenter);
    presenter->motion_scene = presenter->motion_done = false;
    presenter->motion_previous = presenter->motion_camera;
    presenter->motion_camera = {};
    if (presenter->motion.jitter) recomp_motion_jitter(++presenter->motion_frame, presenter->motion_jitter);
    resolveMain(presenter);
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (commands == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: present command buffer failed: %s\n", SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    SDL_GPUTexture *shown = presenter->main_resolve;
    if (presenter->smaa && presenter->smaa_pipelines[0] == nullptr && !createSmaa(presenter)) {
        presenter->smaa = false;
    }
    if (presenter->smaa) {
        const bool fuse_gamma = presenter->gamma_enabled && !(presenter->sharpen > 0.0f);
        shown = runSmaa(presenter, commands, shown, fuse_gamma);
        if (!fuse_gamma) shown = applyGamma(presenter, commands, shown);
    } else {
        shown = applyGamma(presenter, commands, shown);
    }
    int64_t sleep_ns = 0, wait_ns = 0;
    if (presenter->vrr) {
        /* VRR shows a frame the moment it is presented; present on the guest's
           1/60 s grid, as the D3D11 backend does. SDL presents when the
           swapchain's command buffer is submitted, so the frame renders during
           the sleep and only the blit to the window follows it. */
        submitCommands(presenter);
        presenter->vrr_slot_ns = recomp_d3d_vrr_slot(presenter->vrr_slot_ns, steadyNs());
        const int64_t sleep_t0 = presenter->performance_counter ? steadyNs() : 0;
        recomp_d3d_sleep_until(presenter->vrr_slot_ns);
        if (presenter->performance_counter) sleep_ns = std::max<int64_t>(0, steadyNs() - sleep_t0);
        commands = commandBuffer(presenter);
        if (commands == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    SDL_GPUTexture *swapchain = nullptr;
    Uint32 swap_width = 0u, swap_height = 0u;
    const int64_t acq_t0 = presenter->performance_counter ? steadyNs() : 0;
    const bool acquired = SDL_WaitAndAcquireGPUSwapchainTexture(commands, presenter->window, &swapchain, &swap_width, &swap_height);
    if (presenter->performance_counter) wait_ns += std::max<int64_t>(0, steadyNs() - acq_t0);
    if (acquired) {
        showPicture(presenter, commands, shown, present.aspect, swapchain, swap_width, swap_height);
    }
    if (recomp_screenshot_take_request()) saveScreenshot(presenter, shown);
    // Capture what the window shows, at the main target size, as the D3D11 backend does.
    char burst[1024];
    if (const char *path = frameDumpPath(presenter, presenter->present_count + 1u, burst)) {
        dumpTexture(presenter, shown, mainWidth(presenter), mainHeight(presenter), path);
    }
    if (presenter->draw_log_active) {
        char path[1024];
        std::snprintf(path, sizeof path, "%s-%u.bmp", presenter->draw_log_trigger, presenter->present_count + 1u);
        dumpTexture(presenter, shown, mainWidth(presenter), mainHeight(presenter), path);
        for (RenderTargetEntry &entry : presenter->render_targets) {
            if (entry.multisampled && !entry.resolved) {
                resolveTarget(presenter, entry.render, entry.resolve);
                entry.resolved = true;
            }
            std::snprintf(path, sizeof path, "%s-%u-rt%08x.bmp", presenter->draw_log_trigger,
                presenter->present_count + 1u, entry.desc.data);
            dumpTexture(presenter, entry.resolve, entry.host_width, entry.host_height, path);
        }
        std::fprintf(stderr, "recomp draw log: end present=%u draws=%u\n",
            presenter->present_count + 1u, presenter->draw_log_index);
        presenter->draw_log_active = false;
        unlink(presenter->draw_log_trigger);
    }
    /* Keep the presented guest frame for GetBackBuffer(-1) once a draw has used it.
       Mips are generated lazily when sampled. */
    if (presenter->previous_frame != nullptr) {
        copyGuestBuffer(presenter, presenter->previous_frame, false);
        presenter->previous_frame_mips_valid = false;
    }
    SDL_GPUFence *fence = presenter->command_buffer != nullptr
        ? SDL_SubmitGPUCommandBufferAndAcquireFence(presenter->command_buffer) : nullptr;
    presenter->command_buffer = nullptr;
    // SDL's Vulkan backend reuses an unshown frame's freed fence, done or not; on a lost device, leak it instead.
    SDL_GPUFence *&done = presenter->present_fences[0];
    if (done) {
        const int64_t fence_t0 = presenter->performance_counter ? steadyNs() : 0;
        const bool waited = SDL_WaitForGPUFences(presenter->device, true, &done, 1u);
        if (presenter->performance_counter) wait_ns += std::max<int64_t>(0, steadyNs() - fence_t0);
        if (waited) SDL_ReleaseGPUFence(presenter->device, done);
    }
    presenter->present_fences[0] = presenter->present_fences[1];
    presenter->present_fences[1] = fence;
    ++presenter->present_count;
    presenter->fingerprint_memo.clear();
    if (presenter->draw_log_trigger != nullptr && !presenter->draw_log_active &&
        fileExists(presenter->draw_log_trigger)) {
        presenter->draw_log_active = true;
        presenter->draw_log_index = 0u;
        std::fprintf(stderr, "recomp draw log: begin present=%u\n", presenter->present_count + 1u);
    }
    if (presenter->performance_counter) {
        const int64_t end_ns = steadyNs();
        const int64_t span_ns = presenter->subframe_start_ns != 0
            ? std::max<int64_t>(0, end_ns - presenter->subframe_start_ns) : 0;
        presenter->second_cpu_ns += std::max<int64_t>(0, span_ns - sleep_ns - wait_ns);
        presenter->second_gpu_wait_ns += wait_ns;
        presenter->second_sleep_ns += sleep_ns;
        presenter->subframe_start_ns = 0;
        reportPerformance(presenter);
    }
    applyQuality(presenter);
    applyDisplayMode(presenter);
    if (presenter->hdr.changed) updateHdr(presenter);
    applyPresentMode(presenter);
    return RECOMP_D3D_PRESENTER_OK;
}

void logDraw(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &d,
    RecompD3dPresenterError result, double us)
{
    recompD3dLogDraw(presenter->present_count, presenter->draw_log_index, d, result, us);
}

void releasePresenter(RecompD3dPresenter *presenter)
{
    if (presenter->device == nullptr) return;
    flushAllSegments(presenter);
    presenter->pending_color_clears.clear();
    presenter->pending_depth_clears.clear();
    submitCommands(presenter);
    SDL_WaitForGPUIdle(presenter->device);
    for (SDL_GPUFence *fence : presenter->present_fences) {
        if (fence != nullptr) SDL_ReleaseGPUFence(presenter->device, fence);
    }
    recomp_overlay_sdl_gpu_shutdown();
    releaseQuery(presenter, presenter->visibility_active);
    for (VisibilityQuery &query : presenter->visibility_pending) releaseQuery(presenter, query);
    for (VisibilityQuery &query : presenter->visibility_free) releaseQuery(presenter, query);
    for (TextureEntry &entry : presenter->textures) {
        if (entry.texture != nullptr) SDL_ReleaseGPUTexture(presenter->device, entry.texture);
    }
    releaseRetiredResources(presenter);
    for (RenderTargetEntry &entry : presenter->render_targets) {
        if (entry.resolve != nullptr && entry.resolve != entry.render) SDL_ReleaseGPUTexture(presenter->device, entry.resolve);
        if (entry.render != nullptr) SDL_ReleaseGPUTexture(presenter->device, entry.render);
    }
    for (DepthTargetEntry &entry : presenter->depth_targets) SDL_ReleaseGPUTexture(presenter->device, entry.texture);
    for (auto &entry : presenter->pipelines) {
        if (entry.second != nullptr) SDL_ReleaseGPUGraphicsPipeline(presenter->device, entry.second);
    }
    for (auto &entry : presenter->shaders) {
        if (entry.second.vertex != nullptr) SDL_ReleaseGPUShader(presenter->device, entry.second.vertex);
        if (entry.second.fragment != nullptr) SDL_ReleaseGPUShader(presenter->device, entry.second.fragment);
    }
    for (SamplerSlot &entry : presenter->samplers) {
        if (entry.sampler != nullptr) SDL_ReleaseGPUSampler(presenter->device, entry.sampler);
    }
    for (SDL_GPUSampler *sampler : {presenter->draw_sampler, presenter->filter_sampler,
            presenter->program_mask_sampler, presenter->point_sampler}) {
        if (sampler != nullptr) SDL_ReleaseGPUSampler(presenter->device, sampler);
    }
    releaseGamma(presenter);
    if (presenter->msaa_copy_pipeline != nullptr) {
        SDL_ReleaseGPUGraphicsPipeline(presenter->device, presenter->msaa_copy_pipeline);
        presenter->msaa_copy_pipeline = nullptr;
    }
    releaseAo(presenter);
    releaseAoCopy(presenter);
    releaseMotion(presenter);
    releaseSmaa(presenter);
    if (presenter->hdr.pipeline != nullptr) SDL_ReleaseGPUGraphicsPipeline(presenter->device, presenter->hdr.pipeline);
    for (SDL_GPUTexture *texture : {presenter->hdr.image, presenter->present_texture,
            presenter->back_buffer_copy, presenter->previous_frame, presenter->white_texture,
            presenter->white_volume, presenter->main_depth}) {
        if (texture != nullptr) SDL_ReleaseGPUTexture(presenter->device, texture);
    }
    if (presenter->main_resolve != nullptr && presenter->main_resolve != presenter->main_color)
        SDL_ReleaseGPUTexture(presenter->device, presenter->main_resolve);
    if (presenter->main_color != nullptr) SDL_ReleaseGPUTexture(presenter->device, presenter->main_color);
    for (SDL_GPUBuffer *buffer : {presenter->vertex_buffer, presenter->index_buffer}) {
        if (buffer != nullptr) SDL_ReleaseGPUBuffer(presenter->device, buffer);
    }
    for (SDL_GPUTransferBuffer *buffer : {presenter->vertex_transfer, presenter->index_transfer, presenter->texture_transfer}) {
        if (buffer != nullptr) SDL_ReleaseGPUTransferBuffer(presenter->device, buffer);
    }
    if (presenter->window != nullptr) {
        SDL_ReleaseWindowFromGPUDevice(presenter->device, presenter->window);
        SDL_DestroyWindow(presenter->window);
    }
    SDL_DestroyGPUDevice(presenter->device);
    presenter->device = nullptr;
}

SDL_GPUSampleCount supportedSamples(SDL_GPUDevice *device, SDL_GPUTextureFormat depth, uint32_t requested)
{
    const struct { uint32_t count; SDL_GPUSampleCount samples; } counts[] = {
        {8u, SDL_GPU_SAMPLECOUNT_8}, {4u, SDL_GPU_SAMPLECOUNT_4}, {2u, SDL_GPU_SAMPLECOUNT_2}};
    for (const auto &count : counts) {
        if (count.count <= requested &&
            SDL_GPUTextureSupportsSampleCount(device, SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, count.samples) &&
            SDL_GPUTextureSupportsSampleCount(device, depth, count.samples) &&
            SDL_GPUTextureSupportsSampleCount(device, kCountFormat, count.samples)) {
            return count.samples;
        }
    }
    return SDL_GPU_SAMPLECOUNT_1;
}

bool createResources(RecompD3dPresenter *presenter)
{
    if (!createMainTargets(presenter, mainWidth(presenter), mainHeight(presenter), presenter->msaa,
            presenter->main_color, presenter->main_resolve, presenter->main_depth)) return false;
    presenter->white_texture = createTexture(presenter, SDL_GPU_TEXTURETYPE_2D,
        SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER, 1u, 1u);
    presenter->white_volume = createTexture(presenter, SDL_GPU_TEXTURETYPE_3D,
        SDL_GPU_TEXTUREFORMAT_R8G8B8A8_UNORM, SDL_GPU_TEXTUREUSAGE_SAMPLER, 1u, 1u, 1u);
    if (presenter->white_texture == nullptr || presenter->white_volume == nullptr) return false;
    const uint32_t white = 0xffffffffu;
    if (!uploadTexture(presenter, presenter->white_texture, &white, 4u, 0u, 1u, 1u) ||
        !uploadTexture(presenter, presenter->white_volume, &white, 4u, 0u, 1u, 1u)) return false;
    presenter->draw_sampler = createSampler(presenter, SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
        SDL_GPU_SAMPLERADDRESSMODE_REPEAT, SDL_GPU_SAMPLERADDRESSMODE_REPEAT, false, false, false, 0.0f);
    presenter->filter_sampler = createSampler(presenter, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, false, false,
        true, 0.0f);
    presenter->program_mask_sampler = createSampler(presenter, SDL_GPU_SAMPLERADDRESSMODE_REPEAT,
        SDL_GPU_SAMPLERADDRESSMODE_REPEAT, SDL_GPU_SAMPLERADDRESSMODE_REPEAT, false, false, true, 0.0f);
    presenter->point_sampler = createSampler(presenter, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE,
        SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, SDL_GPU_SAMPLERADDRESSMODE_CLAMP_TO_EDGE, false, false,
        true, 0.0f, SDL_GPU_FILTER_NEAREST);
    if (presenter->draw_sampler == nullptr || presenter->filter_sampler == nullptr ||
        presenter->program_mask_sampler == nullptr || presenter->point_sampler == nullptr) return false;
    return ensureRingCapacity(presenter, presenter->vertex_buffer, presenter->vertex_transfer,
            presenter->vertex_capacity, presenter->vertex_used, 0u, SDL_GPU_BUFFERUSAGE_VERTEX) &&
        ensureRingCapacity(presenter, presenter->index_buffer, presenter->index_transfer,
            presenter->index_capacity, presenter->index_used, 0u, SDL_GPU_BUFFERUSAGE_INDEX);
}

/* Copies one texture's picture onto another of any size. */
void blitPicture(RecompD3dPresenter *presenter, SDL_GPUTexture *source, uint32_t source_width,
    uint32_t source_height, SDL_GPUTexture *destination, uint32_t width, uint32_t height)
{
    SDL_GPUBlitInfo blit{};
    blit.source.texture = source;
    blit.source.w = source_width;
    blit.source.h = source_height;
    blit.destination.texture = destination;
    blit.destination.w = width;
    blit.destination.h = height;
    blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
    blit.filter = SDL_GPU_FILTER_LINEAR;
    SDL_BlitGPUTexture(commandBuffer(presenter), &blit);
}

/* Copies a 1x target into all samples of a newly upgraded MSAA target and its
   resolve texture so a subsequent LOADOP_LOAD segment preserves old pixels. */
void seedMsaaTarget(RecompD3dPresenter *presenter, SDL_GPUTexture *source,
    SDL_GPUTexture *render, SDL_GPUTexture *resolve, uint32_t width, uint32_t height)
{
    if (presenter->msaa_copy_pipeline == nullptr || presenter->msaa_copy_samples != presenter->msaa) {
        if (presenter->msaa_copy_pipeline != nullptr)
            SDL_ReleaseGPUGraphicsPipeline(presenter->device, presenter->msaa_copy_pipeline);
        static const char kMsaaCopy[] =
            "[[vk::binding(0, 2)]] Texture2D<float4> src_tex : register(t0);\n"
            "[[vk::binding(0, 2)]] SamplerState src_smp : register(s0);\n"
            RECOMP_FULLSCREEN_TRIANGLE_VS
            "float4 ps_main(float4 p : SV_Position) : SV_Target { return src_tex.Load(int3(int2(p.xy), 0)); }\n";
        presenter->msaa_copy_pipeline = createFullscreenPipeline(presenter, kMsaaCopy, 1u, 0u,
            SDL_GPU_TEXTUREFORMAT_B8G8R8A8_UNORM, nullptr, presenter->msaa);
        presenter->msaa_copy_samples = presenter->msaa;
    }
    SDL_GPUCommandBuffer *commands = commandBuffer(presenter);
    if (presenter->msaa_copy_pipeline == nullptr || commands == nullptr) {
        blitPicture(presenter, source, width, height, resolve, width, height);
        return;
    }
    SDL_GPUColorTargetInfo color{};
    color.texture = render;
    color.resolve_texture = resolve;
    color.load_op = SDL_GPU_LOADOP_DONT_CARE;
    color.store_op = SDL_GPU_STOREOP_RESOLVE_AND_STORE;
    if (SDL_GPURenderPass *pass = SDL_BeginGPURenderPass(commands, &color, 1u, nullptr)) {
        SDL_BindGPUGraphicsPipeline(pass, presenter->msaa_copy_pipeline);
        const SDL_GPUTextureSamplerBinding binding{source, presenter->point_sampler};
        SDL_BindGPUFragmentSamplers(pass, 0u, &binding, 1u);
        SDL_DrawGPUPrimitives(pass, 3u, 1u, 0u, 0u);
        SDL_EndGPURenderPass(pass);
    }
}

/* The window for the picture: its size, at most the screen's, and whether it
   fills the screen instead. */
struct WindowFit {
    uint32_t width, height;
    bool fullscreen;
};

WindowFit windowFit(const RecompD3dPresenter *presenter)
{
    const uint32_t main_height = mainHeight(presenter);
    const uint32_t display_width = presentClientWidth(presenter, main_height);
    WindowFit fit{display_width, main_height, false};
    if (const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetPrimaryDisplay())) {
        // Beyond the screen the swapchain downsamples into a screen-sized window.
        const uint32_t max_width = static_cast<uint32_t>(mode->w);
        const uint32_t max_height = static_cast<uint32_t>(mode->h > 80 ? mode->h - 80 : mode->h);
        const float aspect = static_cast<float>(display_width) / main_height;
        if (fit.width > max_width) {
            fit.width = max_width;
            fit.height = static_cast<uint32_t>(fit.width / aspect + 0.5f);
        }
        if (fit.height > max_height) {
            fit.height = max_height;
            fit.width = static_cast<uint32_t>(fit.height * aspect + 0.5f);
        }
    }
    // Steam sets these in Game Mode and on the Deck, where gamescope would only letterbox a window.
    const bool steam = recompD3dEnvFlag("SteamTenfoot") || recompD3dEnvFlag("SteamDeck");
#ifdef _WIN32
    // As the D3D11 renderer, a scaled picture fills the screen borderless; 480 stays windowed.
    fit.fullscreen = steam || presenter->scale > 1.0f;
#else
    fit.fullscreen = steam;
#endif
    return fit;
}

void fitWindow(RecompD3dPresenter *presenter)
{
    if (presenter->window == nullptr || recompD3dEnvFlag("RECOMP_HEADLESS")) return;
    // F11 and Alt+Enter choose fullscreen; the swapchain follows it, so only a window is resized.
    if ((SDL_GetWindowFlags(presenter->window) & SDL_WINDOW_FULLSCREEN) != 0) return;
    const WindowFit fit = windowFit(presenter);
    SDL_SetWindowSize(presenter->window, static_cast<int>(fit.width), static_cast<int>(fit.height));
    SDL_SetWindowPosition(presenter->window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

#include "d3d_display_mode_sdl.h"

/* Applies PC Settings' quality between frames. SMAA only switches its pass.
   A new scale or MSAA rebuilds every target sized by them, carrying each
   picture over (rendered pixels have no CPU copy); depth, the back buffer
   copies and the post passes are cleared or remade by the next frame. */
void applyQuality(RecompD3dPresenter *presenter)
{
    // An open occlusion count draws into a target of the old size; ended ones own
    // their textures, resolve on their own and release them then, so only an open
    // one waits.
    if (presenter->visibility_open) {
        static bool reported;
        bool pending;
        {
            std::lock_guard<std::mutex> lock(presenter->quality_lock);
            pending = presenter->quality_request.generation != presenter->quality_applied;
        }
        if (!reported && pending) {
            std::fprintf(stderr, "recomp d3d presenter: quality waits for an open visibility test\n");
            reported = true;
        }
        return;
    }
    QualityRequest want;
    {
        std::lock_guard<std::mutex> lock(presenter->quality_lock);
        if (presenter->quality_request.generation == presenter->quality_applied) return;
        want = presenter->quality_request;
        presenter->quality_applied = want.generation;
    }
    const bool old_smaa = presenter->smaa;
    const float old_sharpen = presenter->sharpen;
    const bool old_ao = presenter->ao;
    presenter->smaa = want.smaa;
    presenter->sharpen = want.sharpen;
    presenter->ao = want.ao;
    const float scale = std::isfinite(want.scale) ? std::clamp(want.scale, 1.0f, 8.0f) : 1.0f;
    const SDL_GPUSampleCount msaa = supportedSamples(presenter->device, presenter->depth_format,
        std::clamp(want.msaa, 1u, 32u));
    if (scale == presenter->scale && msaa == presenter->msaa) {
        if (!presenter->ao && !presenter->motion.vectors) {
            flushAllSegments(presenter);
            releaseAoCopy(presenter);
        }
        if (!presenter->smaa) releaseSmaa(presenter);
        if (!presenter->ao) releaseAo(presenter);
        if (!presenter->motion.vectors) releaseMotion(presenter);
        if (!presenter->gamma_enabled && presenter->sharpen <= 0.0f) releaseGamma(presenter);
        if (scale == 1.0f && presenter->present_texture != nullptr) {
            SDL_ReleaseGPUTexture(presenter->device, presenter->present_texture);
            presenter->present_texture = nullptr;
        }
        if (presenter->ao && !old_ao && presenter->msaa_count > 1u) aoPrecompile(presenter);
        return;
    }

    flushAllSegments(presenter);
    flushAllPendingClears(presenter);
    resolveMain(presenter);
    for (RenderTargetEntry &entry : presenter->render_targets) {
        if (entry.multisampled && !entry.resolved) {
            resolveTarget(presenter, entry.render, entry.resolve);
            entry.resolved = true;
        }
    }
    const uint32_t old_width = mainWidth(presenter), old_height = mainHeight(presenter);
    const float old_scale = presenter->scale;
    const SDL_GPUSampleCount old_msaa = presenter->msaa;
    presenter->scale = scale;
    presenter->msaa = msaa;
    presenter->msaa_count = sampleCount(msaa);
    const uint32_t width = mainWidth(presenter), height = mainHeight(presenter);

    // The main target.
    SDL_GPUTexture *color, *resolve, *depth;
    if (!createMainTargets(presenter, width, height, msaa, color, resolve, depth)) {
        std::fprintf(stderr, "recomp d3d presenter: quality %ux%u msaa=%u unavailable: %s\n",
            width, height, presenter->msaa_count, SDL_GetError());
        presenter->scale = old_scale;
        presenter->msaa = old_msaa;
        presenter->msaa_count = sampleCount(old_msaa);
        presenter->smaa = old_smaa;
        presenter->sharpen = old_sharpen;
        presenter->ao = old_ao;
        submitCommands(presenter);
        return;
    }
    presenter->copy_mips = scale != 1.0f;
    // Collect every replaced target, record all blits in one batch, then wait ONCE.
    std::vector<SDL_GPUTexture *> old_textures;
    blitPicture(presenter, presenter->main_resolve, old_width, old_height, resolve, width, height);
    if (presenter->main_resolve != nullptr && presenter->main_resolve != presenter->main_color)
        old_textures.push_back(presenter->main_resolve);
    if (presenter->main_color != nullptr) old_textures.push_back(presenter->main_color);
    if (presenter->main_depth != nullptr) old_textures.push_back(presenter->main_depth);
    presenter->main_color = color;
    presenter->main_resolve = resolve;
    presenter->main_depth = depth;
    presenter->main_resolved = true;
    presenter->back_buffer_copy_dirty = true;
    presenter->back_buffer_mips_valid = false;
    presenter->previous_frame_mips_valid = false;

    // Main-sized and scaled render targets, as bindTarget sizes them.
    for (RenderTargetEntry &entry : presenter->render_targets) {
        const bool host_main = entry.desc.width == presenter->config.width &&
            entry.desc.height == presenter->config.height;
        if (!host_main && !entry.scaled) continue;
        const uint32_t host_width = host_main ? width : scaledSize(presenter, entry.desc.width);
        const uint32_t host_height = host_main ? height : scaledSize(presenter, entry.desc.height);
        const SDL_GPUSampleCount samples = (host_main && entry.uses_depth) ? msaa : SDL_GPU_SAMPLECOUNT_1;
        SDL_GPUTexture *render, *target_resolve;
        if (!createColorTarget(presenter, host_width, host_height, samples, render, target_resolve))
            continue; // keeps its old size
        blitPicture(presenter, entry.resolve, entry.host_width, entry.host_height, target_resolve,
            host_width, host_height);
        if (entry.resolve != nullptr && entry.resolve != entry.render) old_textures.push_back(entry.resolve);
        if (entry.render != nullptr) old_textures.push_back(entry.render);
        entry.render = render;
        entry.resolve = target_resolve;
        entry.multisampled = samples != SDL_GPU_SAMPLECOUNT_1;
        entry.samples = samples;
        entry.host_width = host_width;
        entry.host_height = host_height;
        entry.resolved = true;
    }
    submitCommands(presenter);
    SDL_WaitForGPUIdle(presenter->device);
    for (SDL_GPUTexture *texture : old_textures) SDL_ReleaseGPUTexture(presenter->device, texture);

    if ((scale > 1.0f) != (old_scale > 1.0f) || msaa != old_msaa) aoPrecompile(presenter);

    // Depths sized by the scale are made again when bound.
    for (auto it = presenter->depth_targets.begin(); it != presenter->depth_targets.end();) {
        if (it->host_main || it->host_width != it->desc.width) {
            SDL_ReleaseGPUTexture(presenter->device, it->texture);
            presenter->target_bytes -= it->bytes;
            it = presenter->depth_targets.erase(it);
        } else {
            ++it;
        }
    }
    for (SDL_GPUTexture **texture : {&presenter->back_buffer_copy, &presenter->previous_frame,
            &presenter->present_texture}) {
        if (*texture != nullptr) SDL_ReleaseGPUTexture(presenter->device, *texture);
        *texture = nullptr;
    }
    releaseAo(presenter);
    releaseAoCopy(presenter);
    releaseMotion(presenter);
    presenter->motion_previous = {};  // its viewport is in the old target's pixels
    releaseGamma(presenter);
    if (presenter->msaa_copy_pipeline != nullptr) {
        SDL_ReleaseGPUGraphicsPipeline(presenter->device, presenter->msaa_copy_pipeline);
        presenter->msaa_copy_pipeline = nullptr;
    }
    if (presenter->gamma_enabled && !ensureGammaPass(presenter)) presenter->gamma_enabled = false;
    releaseSmaa(presenter);
    for (VisibilityQuery &query : presenter->visibility_free) releaseQuery(presenter, query);
    presenter->visibility_free.clear();
    for (VisibilityQuery &query : presenter->visibility_pending) query.reusable = false;
    presenter->last_bound = {};
    if (scale != old_scale) fitWindow(presenter);
    std::fprintf(stderr, "recomp d3d presenter: quality target=%ux%u msaa=%u smaa=%d\n",
        width, height, presenter->msaa_count, presenter->smaa ? 1 : 0);
}

RecompD3dPresenterError checkOwner(RecompD3dPresenter *presenter)
{
    if (presenter == nullptr || presenter != active_presenter) return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    return std::this_thread::get_id() == presenter->owner_thread
        ? RECOMP_D3D_PRESENTER_OK : RECOMP_D3D_PRESENTER_WRONG_THREAD;
}

} // namespace

// The presenter's test hooks.
#include "d3d_presenter_sdl_gpu_test.h"

/* The build's precompile pass (tools/build_game.py): every boot shader any
   launch of this build may ask for, for every scale and MSAA count,
   compiled into RECOMP_SHADER_CACHE. No window, device or SDL_GPUShader is
   made, so it also runs on a host without a GPU. */
unsigned d3d_backend_precompile_boot_shaders(const RecompD3dPresenterConfig *config)
{
    if (config == nullptr) return 0u;
#ifdef __APPLE__
    std::vector<RecompShaderTarget> targets = {RecompShaderTarget::Msl};
#else
    std::vector<RecompShaderTarget> targets = {RecompShaderTarget::Spirv};
#endif
    if (!recomp_shader_compiler_available()) return 0u;
    // The Renderer setting's D3D 12 choice runs this runner on DXIL.
    if (recomp_shader_dxil_available()) targets.push_back(RecompShaderTarget::Dxil);
    unsigned compiled = precompileHdr(targets);
    for (const RecompShaderTarget target : targets)
    for (const bool scaled : {false, true}) {
        for (const uint32_t samples : {1u, 2u, 4u, 8u}) {
            recomp_d3d_for_each_boot_shader(config, scaled, samples,
                [&](const RecompD3dDrawShaderKey &key, uint8_t output) {
                    const auto build = [&](uint8_t built) {
                        RecompD3dVertexLayout layout;
                        std::string hlsl, error;
                        std::vector<std::string> defines;
                        if (!drawShaderSource(key, built, samples, target, layout, hlsl, defines)) return;
                        for (const bool vertex : {true, false}) {
                            RecompCompiledShader shader;
                            if (recomp_shader_compile(hlsl, vertex ? "vs_main" : "ps_main", vertex,
                                    target, defines, shader, error)) ++compiled;
                            else std::fprintf(stderr, "recomp d3d presenter: boot shader %s failed: %s\n",
                                vertex ? "vs_main" : "ps_main", error.c_str());
                        }
                    };
                    build(output);
                    // Ambient occlusion's MSAA depth copy (R16F reversed depth) draws each shaded key again.
                    if (samples > 1u && output == kOutputShaded) build(kOutputDepthCopyR16);
                    return true;
                });
        }
    }
    std::fprintf(stderr, "recomp d3d presenter: precompiled %u boot shaders into the shader cache\n",
        compiled);
    return compiled;
}

RecompD3dPresenterError d3d_backend_create(const RecompD3dPresenterConfig *config, RecompD3dPresenter **presenter)
{
    if (config == nullptr || presenter == nullptr || config->width == 0u || config->height == 0u ||
        config->color_format != RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM ||
        config->depth_format != RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (*presenter != nullptr || active_presenter != nullptr) return RECOMP_D3D_PRESENTER_ALREADY_INITIALIZED;
    if (!recomp_shader_compiler_available()) {
        std::fprintf(stderr, "recomp d3d presenter: the shader compiler is unavailable\n");
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "recomp d3d presenter: SDL video failed: %s\n", SDL_GetError());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    auto *created = new (std::nothrow) RecompD3dPresenter;
    if (created == nullptr) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }
    created->config = *config;
    // The caller's programs need not outlive this call; keep at most the limit.
    created->program_count = config->programs ? (std::min)(config->program_count, RECOMP_D3D_BOOT_PROGRAMS) : 0u;
    std::copy_n(config->programs, created->program_count, created->programs);
    created->config.programs = created->programs;
    created->config.program_count = created->program_count;
    created->owner_thread = std::this_thread::get_id();
    unsigned aspect_w = 16u, aspect_h = 9u;
    created->widescreen = recomp_widescreen(&aspect_w, &aspect_h);
    created->aspect_w = aspect_w;
    created->aspect_h = aspect_h;
    created->performance_counter = recompD3dEnvFlag("RECOMP_PERF_COUNTER");
    created->native_depth_bias = recompD3dEnvFlag("RECOMP_D3D_NATIVE_DEPTH_BIAS");
    created->draw_log_trigger = std::getenv("RECOMP_D3D_DRAW_LOG");
    created->smaa = recompD3dEnvFlag("RECOMP_D3D_SMAA");
    created->sharpen = recomp_cas_env_sharpness();
    created->ao = recomp_ao_env_enabled();
    created->motion = recomp_motion_env();
    created->ao_depth_replay = recompD3dEnvFlag("RECOMP_D3D_AO_DEPTH_REPLAY", true);
    if (created->motion.jitter) recomp_motion_jitter(0u, created->motion_jitter);
    if (created->motion.vectors) {
        std::fprintf(stderr, "recomp d3d presenter: motion vectors on jitter=%d debug=%d\n",
            created->motion.jitter ? 1 : 0, created->motion.debug ? 1 : 0);
    }
    if (const char *scale = std::getenv("RECOMP_D3D_SCALE")) {
        const float value = static_cast<float>(std::atof(scale));
        if (std::isfinite(value)) created->scale = std::clamp(value, 1.0f, 8.0f);
    }
    const auto fail = [&](const char *what) {
        std::fprintf(stderr, "recomp d3d presenter: %s: %s\n", what, SDL_GetError());
        releasePresenter(created);
        delete created;
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    };
    created->device = SDL_CreateGPUDevice(
        SDL_GPU_SHADERFORMAT_MSL | SDL_GPU_SHADERFORMAT_SPIRV |
            (recomp_shader_dxil_requested() ? SDL_GPU_SHADERFORMAT_DXIL : 0u), false, nullptr);
    if (created->device == nullptr) return fail("SDL_GPU device");
    const SDL_GPUShaderFormat shader_formats = SDL_GetGPUShaderFormats(created->device);
    if (shader_formats & SDL_GPU_SHADERFORMAT_SPIRV) {
        created->shader_target = RecompShaderTarget::Spirv;
        created->shader_format = SDL_GPU_SHADERFORMAT_SPIRV;
    } else if (shader_formats & SDL_GPU_SHADERFORMAT_DXIL) {
        created->shader_target = RecompShaderTarget::Dxil;
        created->shader_format = SDL_GPU_SHADERFORMAT_DXIL;
    } else {
        created->shader_target = RecompShaderTarget::Msl;
        created->shader_format = SDL_GPU_SHADERFORMAT_MSL;
    }
    /* D24S8 is missing on Apple GPUs and AMD's Vulkan drivers. Its constant
       depth bias unit matches D32F's for depths between 0.5 and 1.
       RECOMP_D3D_DEPTH_FORMAT=d24s8 prefers it, the guest's own format. */
    const char *depth_env = std::getenv("RECOMP_D3D_DEPTH_FORMAT");
    const bool prefer_d24 = depth_env != nullptr && SDL_strcasecmp(depth_env, "d24s8") == 0;
    created->depth_format = prefer_d24 ? SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT
                                       : SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT;
    if (!SDL_GPUTextureSupportsFormat(created->device, created->depth_format, SDL_GPU_TEXTURETYPE_2D,
            SDL_GPU_TEXTUREUSAGE_DEPTH_STENCIL_TARGET)) {
        created->depth_format = prefer_d24 ? SDL_GPU_TEXTUREFORMAT_D32_FLOAT_S8_UINT
                                           : SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT;
    }
    std::fprintf(stderr, "recomp d3d presenter: depth format %s\n",
        created->depth_format == SDL_GPU_TEXTUREFORMAT_D24_UNORM_S8_UINT ? "d24s8" : "d32s8");
    if (const char *msaa = std::getenv("RECOMP_D3D_MSAA")) {
        created->msaa = supportedSamples(created->device, created->depth_format,
            static_cast<uint32_t>(std::clamp(std::atoi(msaa), 1, 32)));
        created->msaa_count = sampleCount(created->msaa);
    }
    created->copy_mips = created->scale != 1.0f;

    const uint32_t main_width = mainWidth(created), main_height = mainHeight(created);
    const WindowFit fit = windowFit(created);
    // Until PC Settings asks, Steam or a scaled picture is borderless; exclusive needs the window.
    const unsigned request = mode_request, display_mode = request != 0u ? request & 3u : fit.fullscreen ? 1u : 0u;
    created->display_mode = display_mode;
    created->display_mode_applied = request;
    if (display_mode != 0u) created->preferred_fullscreen = display_mode;
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    if (recompD3dEnvFlag("RECOMP_HEADLESS")) flags |= SDL_WINDOW_HIDDEN;
    else if (display_mode != 0u) flags |= SDL_WINDOW_FULLSCREEN;
    created->window = SDL_CreateWindow(recompD3dUnpacedRun() ? "DOA2U Recomp (unpaced)" : "DOA2U Recomp",
        static_cast<int>(fit.width), static_cast<int>(fit.height), flags);
    if (created->window == nullptr) return fail("window");
    if (display_mode == 2u) setWindowMode(created, 2u);
    // Take the focus from the launcher: an unfocused window gets no pad input.
    if ((flags & SDL_WINDOW_HIDDEN) == 0) SDL_RaiseWindow(created->window);
    // Swap's guest wait already holds one frame in flight; this holds it under the frame clock too.
    SDL_SetGPUAllowedFramesInFlight(created->device, 1u);
    if (!SDL_ClaimWindowForGPUDevice(created->device, created->window)) return fail("swapchain");
    /* IMMEDIATE shows each frame when it is presented, so any VRR display paces
       60 Hz evenly. SDL cannot tell whether VRR is active; without it this tears. */
    const bool want_vrr = recompD3dEnvFlag("RECOMP_D3D_VRR", false);
    created->vrr = want_vrr && SDL_WindowSupportsGPUPresentMode(created->device, created->window,
        SDL_GPU_PRESENTMODE_IMMEDIATE);
    created->immediate_present_applied = immediate_present.load(std::memory_order_relaxed);
    if (!SDL_SetGPUSwapchainParameters(created->device, created->window, created->hdr.composition,
            presentMode(created)) && created->vrr) {
        // The VRR pacing must not run on top of a blocking present.
        created->vrr = false;
        if (!SDL_SetGPUSwapchainParameters(created->device, created->window, created->hdr.composition,
                presentMode(created))) {
            std::fprintf(stderr, "recomp d3d presenter: swapchain parameters failed: %s\n", SDL_GetError());
        }
    }
    if (want_vrr) std::fprintf(stderr, "recomp d3d presenter: vrr %s\n", created->vrr ? "on" : "unsupported");
    if (!createResources(created)) return fail("presenter resources");
    startHdr(created);
    std::fprintf(stderr, "recomp d3d presenter: %s target=%ux%u msaa=%u window=%ux%u\n",
        SDL_GetGPUDeviceDriver(created->device), main_width, main_height, created->msaa_count,
        fit.width, fit.height);
    try {
        created->precompile = std::thread(precompileDrawShaders, created,
            created->scale != 1.0f && !created->native_depth_bias, created->msaa_count,
            (created->ao || created->motion.vectors) && created->msaa_count > 1u);
    } catch (const std::system_error &) {
        // Shaders then compile on first use.
    }
    {
        std::lock_guard<std::mutex> lock(pending_quality_lock);
        if (pending_quality_set) {
            created->quality_request = pending_quality_request;
            created->quality_applied = 0u;
            pending_quality_set = false;
        }
        active_presenter = created;
    }
    *presenter = created;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError d3d_backend_submit(RecompD3dPresenter *presenter, const RecompD3dPresenterCommand *command)
{
    const RecompD3dPresenterError owner = checkOwner(presenter);
    if (owner != RECOMP_D3D_PRESENTER_OK) return owner;
    // Events are pumped at each present; a close reaches the guest there and stays.
    if (presenter->close_requested) return RECOMP_D3D_PRESENTER_CLOSED;
    if (command == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    if (presenter->performance_counter && presenter->subframe_start_ns == 0) {
        presenter->subframe_start_ns = steadyNs();
    }
    switch (command->type) {
    case RECOMP_D3D_PRESENTER_COMMAND_GAMMA:
        return submitGamma(presenter, command->data.gamma);
    case RECOMP_D3D_PRESENTER_COMMAND_CLEAR:
        return submitClear(presenter, command->data.clear);
    case RECOMP_D3D_PRESENTER_COMMAND_PRESENT:
        return submitPresent(presenter, command->data.present);
    case RECOMP_D3D_PRESENTER_COMMAND_DRAW: {
        if (!presenter->draw_log_active) return submitDraw(presenter, command->data.draw);
        const auto start = std::chrono::steady_clock::now();
        const auto error = submitDraw(presenter, command->data.draw);
        logDraw(presenter, command->data.draw, error, std::chrono::duration<double, std::micro>(
            std::chrono::steady_clock::now() - start).count());
        return error;
    }
    case RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN:
        return beginVisibility(presenter);
    case RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END: {
        LastBoundScale last = presenter->last_bound;
        if (last.host_width == 0u) {
            last.scale_x = static_cast<float>(mainWidth(presenter)) / presenter->config.width;
            last.scale_y = static_cast<float>(mainHeight(presenter)) / presenter->config.height;
        }
        return endVisibility(presenter, command->data.visibility_index, last);
    }
    case RECOMP_D3D_PRESENTER_COMMAND_COPY_MAIN_COLOR:
        return submitCopyMainColor(presenter, command->data.copy_destination);
    default:
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
}

RecompD3dPresenterError d3d_backend_draw_coverage(
    RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand *draw, bool *covered)
{
    if (covered) *covered = true;
    const RecompD3dPresenterError owner = checkOwner(presenter);
    if (owner != RECOMP_D3D_PRESENTER_OK) return owner;
    if (draw == nullptr || covered == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    RecompD3dVertexLayout layout{};
    const RecompD3dPresenterError valid = recompD3dValidateCoverageDraw(*draw, layout);
    if (valid != RECOMP_D3D_PRESENTER_OK) return valid;
    /* A nested probe would add its samples to the guest's open query. */
    if (presenter->visibility_open) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    const auto *indices = static_cast<const uint16_t *>(draw->index_bytes);

    BoundTarget bound;
    const RecompD3dPresenterError target_error = bindTarget(presenter, draw->target, bound);
    if (target_error != RECOMP_D3D_PRESENTER_OK) return target_error;
    float rect[4] = {0.0f, 0.0f, static_cast<float>(bound.host_width), static_cast<float>(bound.host_height)};
    float clip_rect[4] = {rect[0], rect[1], rect[2], rect[3]};
    if (draw->has_scissor) {
        if (draw->scissor[0] < 0 || draw->scissor[1] < 0 ||
            draw->scissor[2] < draw->scissor[0] || draw->scissor[3] < draw->scissor[1])
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        for (unsigned i = 0u; i < 4u; ++i) {
            const double edge = draw->scissor[i] * static_cast<double>(i % 2u == 0u ? bound.scale_x : bound.scale_y);
            if (!std::isfinite(edge) || edge > 32767.0) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
            const float rounded = static_cast<float>(std::floor(edge + 0.5));
            clip_rect[i] = i < 2u ? std::max(clip_rect[i], rounded) : std::min(clip_rect[i], rounded);
        }
    }
    if (draw->viewport[2] > 0.0f) {
        const float guest[4] = {draw->viewport[0] * bound.scale_x, draw->viewport[1] * bound.scale_y,
            draw->viewport[2] * bound.scale_x, draw->viewport[3] * bound.scale_y};
        if (guest[0] < -32768.0f || guest[1] < -32768.0f || guest[0] + guest[2] > 32767.0f ||
            guest[1] + guest[3] > 32767.0f) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        rect[0] = guest[0];
        rect[1] = guest[1];
        rect[2] = guest[0] + guest[2];
        rect[3] = guest[1] + guest[3];
        // The viewport clips too, as D3D8 clips to it.
        clip_rect[0] = std::max(clip_rect[0], rect[0]);
        clip_rect[1] = std::max(clip_rect[1], rect[1]);
        clip_rect[2] = std::min(clip_rect[2], rect[2]);
        clip_rect[3] = std::min(clip_rect[3], rect[3]);
    }
    // The shared constants compose the screen offset into every transform.
    RecompD3dPresenterDrawCommand geometry{};
    geometry.fvf = draw->fvf;
    geometry.has_transform = true;
    geometry.blend_weight_count = draw->blend_weight_count;
    std::memcpy(geometry.transform, draw->transform, sizeof geometry.transform);
    std::memcpy(geometry.blend_transforms, draw->blend_transforms, sizeof geometry.blend_transforms);
    std::memcpy(geometry.viewport, draw->viewport, sizeof geometry.viewport);
    std::memcpy(geometry.screen_space_offset, draw->screen_space_offset, sizeof geometry.screen_space_offset);
    RecompD3dDrawTargetState target_state{};
    target_state.viewport[2] = static_cast<float>(bound.host_width);
    target_state.viewport[3] = static_cast<float>(bound.host_height);
    target_state.viewport[5] = 1.0f;
    target_state.scale_x = bound.scale_x;
    target_state.scale_y = bound.scale_y;
    RecompD3dDrawConstants constants;
    if (!recomp_d3d_draw_constants(geometry, layout, target_state, false, false, constants))
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    const auto transform = [&](uint16_t index, float (&clip)[4]) {
        const auto *vertex = static_cast<const uint8_t *>(draw->vertex_bytes) +
            static_cast<size_t>(index) * draw->vertex_stride;
        float position[3], weights[3] = {};
        std::memcpy(position, vertex, sizeof position);
        std::memcpy(weights, vertex + 12u, draw->blend_weight_count * sizeof(float));
        const auto apply = [&](const float *matrix, float weight) {
            for (unsigned column = 0u; column < 4u; ++column) {
                clip[column] += weight * (position[0] * matrix[column] + position[1] * matrix[4u + column] +
                    position[2] * matrix[8u + column] + matrix[12u + column]);
            }
        };
        std::fill(clip, clip + 4, 0.0f);
        if (draw->blend_weight_count == 0u) {
            apply(constants.core, 1.0f);
            return;
        }
        float remainder = 1.0f;
        for (uint32_t i = 0u; i < draw->blend_weight_count; ++i) {
            apply(constants.core + 16u * i, weights[i]);
            remainder -= weights[i];
        }
        apply(constants.core + 16u * draw->blend_weight_count, remainder);
    };
    if (clip_rect[2] <= clip_rect[0] || clip_rect[3] <= clip_rect[1]) {
        *covered = false;
        return RECOMP_D3D_PRESENTER_OK;
    }
    bool hit = false;
    for (uint32_t t = 0u; t < draw->triangle_count && !hit; ++t) {
        uint16_t corner[3];
        if (draw->primitive_type == RECOMP_D3D_PT_TRIANGLELIST) {
            corner[0] = indices[t * 3u]; corner[1] = indices[t * 3u + 1u]; corner[2] = indices[t * 3u + 2u];
        } else if (draw->primitive_type == RECOMP_D3D_PT_TRIANGLESTRIP) {
            // Odd strip triangles swap two corners to keep their winding.
            corner[0] = indices[t]; corner[1] = indices[t + 1u + (t & 1u)]; corner[2] = indices[t + 2u - (t & 1u)];
        } else {
            corner[0] = indices[0]; corner[1] = indices[t + 1u]; corner[2] = indices[t + 2u];
        }
        float clip[3][4];
        for (unsigned i = 0u; i < 3u; ++i) transform(corner[i], clip[i]);
        hit = triangleCovers(clip, draw->cull_mode, rect, clip_rect, bound.samples);
    }
    *covered = hit;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError d3d_backend_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size, bool targets)
{
    const RecompD3dPresenterError owner = checkOwner(presenter);
    if (owner != RECOMP_D3D_PRESENTER_OK) return owner;
    if (base >= 0x80000000u && base < 0x84000000u) base -= 0x80000000u;
    const uint64_t end = static_cast<uint64_t>(base) + size;
    if (size == 0u || end > 0x100000000ull) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    // Queued draws may still bind what is released here.
    flushAllSegments(presenter);
    presenter->fingerprint_memo.clear();
    const auto released = [base, end](uint32_t data) { return data >= base && data < end; };
    const auto colors = presenter->render_targets.size();
    const auto depths = presenter->depth_targets.size();
    for (size_t i = 0u; targets && i < presenter->render_targets.size();) {
        RenderTargetEntry &entry = presenter->render_targets[i];
        if (!released(entry.desc.data)) { ++i; continue; }
        if (entry.resolve != entry.render) retireTexture(presenter, entry.resolve);
        retireTexture(presenter, entry.render);
        presenter->target_bytes -= entry.bytes;
        entry = presenter->render_targets.back();
        presenter->render_targets.pop_back();
    }
    for (size_t i = 0u; targets && i < presenter->depth_targets.size();) {
        DepthTargetEntry &entry = presenter->depth_targets[i];
        if (!released(entry.desc.data)) { ++i; continue; }
        retireTexture(presenter, entry.texture);
        presenter->target_bytes -= entry.bytes;
        entry = presenter->depth_targets.back();
        presenter->depth_targets.pop_back();
    }
    for (uint32_t i = 0u; i < presenter->texture_count; ++i) {
        TextureEntry &entry = presenter->textures[i];
        if (entry.used && released(entry.data)) {
            unindexTexture(presenter, i);
            retireTexture(presenter, entry.texture);
            entry.used = false;
        }
    }
    // The segments and last_bound no longer name a released target.
    presenter->segment.color = presenter->segment.depth = presenter->segment.depth_copy =
        presenter->segment.replay_depth = nullptr;
    presenter->count_segment.color = presenter->count_segment.depth = presenter->count_segment.depth_copy = nullptr;
    presenter->last_bound = {};
    releaseRetiredResources(presenter);
    if (colors != presenter->render_targets.size() || depths != presenter->depth_targets.size()) {
        std::fprintf(stderr,
            "recomp d3d presenter: released storage base=0x%08X size=%u color=%zu depth=%zu remaining=%zu/%zu\n",
            base, size, colors - presenter->render_targets.size(), depths - presenter->depth_targets.size(),
            presenter->render_targets.size(), presenter->depth_targets.size());
    }
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError d3d_backend_destroy(RecompD3dPresenter **presenter)
{
    if (presenter == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const RecompD3dPresenterError owner = checkOwner(*presenter);
    if (owner != RECOMP_D3D_PRESENTER_OK) return owner;
    RecompD3dPresenter *destroyed = *presenter;
    {
        std::lock_guard<std::mutex> lock(pending_quality_lock);
        active_presenter = nullptr;
    }
    *presenter = nullptr;
    destroyed->precompile_stop = true;
    if (destroyed->precompile.joinable()) destroyed->precompile.join();
    releasePresenter(destroyed);
    delete destroyed;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return RECOMP_D3D_PRESENTER_OK;
}

void d3d_backend_set_quality(float scale, uint32_t msaa, bool smaa, float sharpen, bool ao)
{
    std::lock_guard<std::mutex> lock(pending_quality_lock);
    if (active_presenter != nullptr) {
        std::lock_guard<std::mutex> plock(active_presenter->quality_lock);
        active_presenter->quality_request.scale = scale;
        active_presenter->quality_request.msaa = msaa;
        active_presenter->quality_request.smaa = smaa;
        active_presenter->quality_request.sharpen = sharpen;
        active_presenter->quality_request.ao = ao;
        ++active_presenter->quality_request.generation;
    } else {
        pending_quality_request.scale = scale;
        pending_quality_request.msaa = msaa;
        pending_quality_request.smaa = smaa;
        pending_quality_request.sharpen = sharpen;
        pending_quality_request.ao = ao;
        ++pending_quality_request.generation;
        pending_quality_set = true;
    }
    std::fprintf(stderr, "recomp d3d presenter: quality requested scale=%.3f msaa=%u smaa=%d sharpen=%.2f ao=%d\n",
        scale, msaa, smaa ? 1 : 0, sharpen, ao ? 1 : 0);
}

bool d3d_backend_quality_live()
{
    return true;
}

// Any thread: one request's count and mode change together. Out of range is borderless.
void d3d_backend_set_display_mode(unsigned mode)
{
    const unsigned chosen = mode > 2u ? 1u : mode;
    unsigned old = mode_request.load();
    while (!mode_request.compare_exchange_weak(old, ((old & ~3u) + 4u) | chosen)) {
    }
}

void d3d_backend_set_immediate_present(bool enabled)
{
    // Applied on the render thread at present (applyPresentMode); never call SDL_SetGPUSwapchainParameters cross-thread.
    immediate_present.store(enabled, std::memory_order_relaxed);
}

bool d3d_backend_paces_present(RecompD3dPresenter *presenter)
{
    return immediate_present.load(std::memory_order_relaxed) || presenter->vrr;
}

void d3d_backend_flush(RecompD3dPresenter *presenter)
{
    // submitPresent flushes both segments first too, so its resolve sees the same state.
    flushAllSegments(presenter);
    submitCommands(presenter);
}

RecompD3dPresenterError d3d_backend_pump(RecompD3dPresenter *presenter)
{
    const RecompD3dPresenterError owner = checkOwner(presenter);
    if (owner != RECOMP_D3D_PRESENTER_OK) return owner;
    if (presenter->window != nullptr) pumpEvents(presenter);
    return presenter->close_requested ? RECOMP_D3D_PRESENTER_CLOSED : RECOMP_D3D_PRESENTER_OK;
}

#ifdef _WIN32
void *d3d_backend_hwnd(RecompD3dPresenter *presenter)
{
    return presenter != nullptr && presenter->window != nullptr
        ? SDL_GetPointerProperty(SDL_GetWindowProperties(presenter->window),
            SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr)
        : nullptr;
}
#endif

D3dBackendVisibilityPoll d3d_backend_poll_visibility(RecompD3dPresenter *presenter, uint32_t *index, uint32_t *pixels)
{
    if (checkOwner(presenter) != RECOMP_D3D_PRESENTER_OK) return D3D_BACKEND_VISIBILITY_FAILED;
    if (presenter->visibility_pending.empty()) return D3D_BACKEND_VISIBILITY_IDLE;
    VisibilityQuery &front = presenter->visibility_pending.front();
    double sum = 0.0;
    if (front.fence != nullptr) {
        if (!SDL_QueryGPUFence(presenter->device, front.fence)) return D3D_BACKEND_VISIBILITY_PENDING;
        const auto *counts = static_cast<const float *>(
            SDL_MapGPUTransferBuffer(presenter->device, front.download, false));
        if (counts == nullptr) return D3D_BACKEND_VISIBILITY_FAILED;
        for (uint32_t i = 0u; i < front.level_width * front.level_height; ++i) sum += counts[i];
        SDL_UnmapGPUTransferBuffer(presenter->device, front.download);
        // The reduced level's mean, scaled to the counting target's area.
        sum *= static_cast<double>(front.width) * front.height / (front.level_width * front.level_height);
    }
    *index = front.index;
    // A resolved count is the per-pixel fraction of passing samples.
    *pixels = static_cast<uint32_t>(std::min(
        std::floor(sum / front.host_pixels_per_guest_pixel + 0.5), 4294967295.0));
    /* Keep the targets for the next test of this size (prepareCount). Freeing
       them cost a window present 10-17 ms at 4K with MSAA 8x; a few kept
       bound what a size no longer used holds. */
    if (front.fence != nullptr) SDL_ReleaseGPUFence(presenter->device, front.fence);
    front.fence = nullptr;
    std::vector<VisibilityQuery> &free = presenter->visibility_free;
    if (front.count != nullptr && front.reusable) free.push_back(front);
    else releaseQuery(presenter, front);
    if (free.size() > 4u) {
        releaseQuery(presenter, free.front());
        free.erase(free.begin());
    }
    presenter->visibility_pending.erase(presenter->visibility_pending.begin());
    return D3D_BACKEND_VISIBILITY_READY;
}

bool d3d_backend_present_ready(RecompD3dPresenter *presenter)
{
    /* Only the inline presenter (macOS, Linux) calls this; it runs on the guest
       thread, and submitPresent's VRR sleep stalls every guest thread, CRI's
       audio refills too (issue #69). On Windows that sleep is on the worker. The
       guest's wait for this lets them run, so VRR waits here until 2 ms before
       its slot (the scheduler polls host waits each millisecond); the frame's
       draws render meanwhile. */
    if (presenter->vrr) {
        // Queue the draws still batched, or they would wait for submitPresent.
        flushAllSegments(presenter);
        resolveMain(presenter);
        submitCommands(presenter);
        const long long now = steadyNs();
        if (recomp_d3d_vrr_slot(presenter->vrr_slot_ns, now) - now > 2000000) return false;
    }
    return presenter->present_fences[1] == nullptr ||
        SDL_QueryGPUFence(presenter->device, presenter->present_fences[1]);
}

void d3d_backend_report_draw_textures()
{
    recompD3dReportDrawTextures(draw_texture_tally,
        active_presenter != nullptr ? active_presenter->texture_count : 0u);
}
