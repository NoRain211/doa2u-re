#include "d3d_presenter_backend.h"
#include "d3d_ao.h"
#include "d3d_boot_shaders.h"
#include "d3d_cas.h"
#include "d3d_draw_model.h"
#include "d3d_draw_shader.h"
#include "d3d_framegen_schedule.h"
#include "d3d_framegen_shaders.h"
#include "d3d_vblank.h"
#include "input_keyboard_win32.h"
#include "overlay_d3d11.h"
#include "screenshot.h"
#include "texture_pack.h"
#include "texture_upscale.h"
#include "widescreen.h"
#include "xapi_time_adapter.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>

#include <d3d11.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <dxgi1_5.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>

#include <cmath>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <new>
#include <memory>
#include <thread>
#include <system_error>
#include <unordered_map>
#include <vector>
#include <string>

// mingw-w64's d3d11.h omits these Windows SDK limits.
#ifndef D3D11_MIP_LOD_BIAS_MIN
#define D3D11_MIP_LOD_BIAS_MIN (-16.0f)
#define D3D11_MIP_LOD_BIAS_MAX (15.99f)
#endif

#ifdef RECOMP_SMAA
#include "AreaTex.h"
#include "SearchTex.h"
static const unsigned char kSmaaSource[] = {
#include "smaa_hlsl.inc"
};
#endif

namespace {

constexpr wchar_t kWindowClassName[] = L"DOA2URecompPresenterWindow";
constexpr wchar_t kWindowTitle[] = L"DOA2U Recomp";

// RECOMP_UNPACED=1 skips host waits, so the game runs faster than 60 Hz.
bool unpacedRun()
{
    const char *value = std::getenv("RECOMP_UNPACED");
    return value != nullptr && std::strcmp(value, "1") == 0;
}

struct FrameRateCounter {
    ULONGLONG start_ms = 0;
    uint32_t frames = 0;
    bool started = false;
};

bool sampleFrameRate(FrameRateCounter &counter, ULONGLONG now, double &fps, double &ms)
{
    if (!counter.started) {
        counter.started = true;
        counter.start_ms = now;
        return false;
    }
    ++counter.frames;
    const ULONGLONG elapsed = now - counter.start_ms;
    if (elapsed < 1000u) return false;
    fps = counter.frames * 1000.0 / elapsed;
    ms = static_cast<double>(elapsed) / counter.frames;
    counter.start_ms = now;
    counter.frames = 0;
    return true;
}



LRESULT CALLBACK presenterWindowProc(
    HWND window,
    UINT message,
    WPARAM wparam,
    LPARAM lparam);

template <typename T>
void releaseCom(T *&object)
{
    if (object != nullptr) {
        object->Release();
        object = nullptr;
    }
}

/* Compiled state for one FVF. */
/* ponytail: 16 pipelines cover the measured ten-pipeline pool working set.
   Revisit the bound if another scene exceeds it and causes compilation churn. */
constexpr uint32_t kDrawPipelineSlots = 16u;

struct DrawPipeline {
    uint32_t fvf;
    uint32_t program_count;
    uint32_t program[136][4];
    bool used;
    bool failed;
    bool scaled_depth_bias;
    bool sample_depth_bias;
    bool coverage_only;
    bool projected_stages;
    uint8_t output;  // frame generation's HUD mask variant (kFgOutputOne..), 0 shaded
    ID3D11VertexShader *vertex_shader;
    ID3D11GeometryShader *geometry_shader;
    ID3D11PixelShader *pixel_shader;
    ID3D11InputLayout *input_layout;
};

/* Depth-stencil states are few and repeat every frame, so they are cached by
   the guest state that produced them rather than rebuilt per draw. */
constexpr uint32_t kDepthStateSlots = 16u;

struct DepthStateEntry {
    bool used;
    bool test_enable;
    bool write_enable;
    RecompD3dCompareFunc func;
    bool stencil_enable;
    RecompD3dCompareFunc stencil_func;
    uint32_t stencil_read_mask;
    uint32_t stencil_write_mask;
    RecompD3dStencilOp stencil_fail;
    RecompD3dStencilOp stencil_zfail;
    RecompD3dStencilOp stencil_pass;
    ID3D11DepthStencilState *state;
};

constexpr uint32_t kRasterStateSlots = 16u;
struct RasterStateEntry {
    RecompD3dCullMode cull;
    int32_t bias;
    float slope;
    ID3D11RasterizerState *state;
};

constexpr uint32_t kBlendStateSlots = 16u;

struct BlendStateEntry {
    bool used;
    bool enable;
    RecompD3dBlendFactor src;
    RecompD3dBlendFactor dst;
    RecompD3dBlendOp op;
    uint8_t color_write_mask;
    ID3D11BlendState *state;
};

constexpr uint32_t kSamplerSlots = 64u;

struct SamplerEntry {
    D3D11_TEXTURE_ADDRESS_MODE u, v, w;
    bool point_min_filter, point_mag_filter, point_mip_filter;
    float mip_lod_bias;
    ID3D11SamplerState *state;
};

/* Guest textures are cached by address and shape. Linear movie buffers are
   rewritten in place, so their pixels are refreshed whenever sampled.
   Map and menu screens sample about 300 textures per frame; a FIFO smaller
   than one frame's set evicts each texture before its next use and rebuilds
   all of them every frame. */
constexpr uint32_t kTextureSlots = 4096u;
constexpr uint32_t kPaletteBytes = 256u * 4u;

struct TextureEntry {
    bool used;
    uint32_t data;
    uint32_t format_byte;
    uint32_t width;
    uint32_t height;
    uint32_t volume_depth;
    uint32_t mip_levels;
    uint8_t palette[kPaletteBytes];
    uint64_t fingerprint;
    uint32_t scale;  // texture_upscale.h: the 2D art's redrawn copy
    uint64_t upscale_job;  // while that copy is drawn, view is the plain texture
    ID3D11ShaderResourceView *view;
};

/* A guest buffer can be refilled with another texture of the same size and
   format without being freed (item previews reuse theirs), so a hit must also
   match the texels.
   Small spans hash every byte; repeated whole-word samples can cancel changes.
   shortcut: larger spans sample 128 words; hash all bytes if a missed rewrite is observed. */
uint64_t textureFingerprint(const void *bytes, uint32_t count)
{
    const auto *data = static_cast<const uint8_t *>(bytes);
    uint64_t hash = 0xcbf29ce484222325ull ^ count;
    if (count <= 1024u) {
        for (uint32_t i = 0u; i < count; ++i) hash = (hash ^ data[i]) * 0x100000001b3ull;
        return hash;
    }
    constexpr uint32_t kSamples = 128u;
    for (uint32_t i = 0u; i < kSamples; ++i) {
        uint64_t word;
        std::memcpy(&word, data + static_cast<uint64_t>(count - 8u) * i / (kSamples - 1u), 8u);
        hash = (hash ^ word) * 0x100000001b3ull;
    }
    return hash;
}

/* Rendered pixels have no CPU copy to re-upload after texture FIFO eviction.
   Retain targets until their guest backing storage is released.
   shortcut: retain at most 64 MiB of guest target storage; add suballocation
   retirement if scene targets exhaust this budget. Host storage scales with AA/resolution. */
constexpr uint64_t kTargetByteLimit = 64u * 1024u * 1024u;

struct RenderTargetEntry {
    RecompD3dTextureDesc desc;
    ID3D11RenderTargetView *render_view;
    ID3D11ShaderResourceView *sample_view;
    bool multisampled;
    bool resolved;  // sample_view holds every write since the last resolve
    uint64_t bytes;
    uint32_t host_width, host_height;
    bool scaled;    // sized by the render scale (it has its own depth)
};

/* Depth belongs to its guest storage, which can serve several color targets. */

struct DepthTargetEntry {
    RecompD3dTextureDesc desc;
    ID3D11DepthStencilView *view;
    bool host_main;  // created at the scaled/MSAA main target size
    uint64_t bytes;
    uint32_t host_width;
};

/* Frame generation's textures and one of its HUD mask draws
   (d3d_framegen_d3d11.h). */
struct FramegenTexture {
    ID3D11Texture2D *texture = nullptr;
    ID3D11RenderTargetView *target = nullptr;
    ID3D11ShaderResourceView *view = nullptr;
};

/* One 2D layer draw kept for the HUD mask: the state it went to the frame
   with, and copies of its vertices, indices and constants. */
struct FramegenCoverDraw {
    ID3D11PixelShader *pixel_shader = nullptr;
    ID3D11VertexShader *vertex_shader = nullptr;
    ID3D11InputLayout *input_layout = nullptr;
    ID3D11ShaderResourceView *views[4]{};
    ID3D11SamplerState *samplers[3]{};
    ID3D11RasterizerState *raster = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    D3D11_VIEWPORT viewport{};
    D3D11_RECT scissor{};
    std::vector<uint8_t> vertices;
    std::vector<uint8_t> indices;
    uint32_t vertex_stride = 0u;
    uint32_t index_count = 0u;
    float constants[kRecompD3dDrawConstantFloats]{};
};

/* What a cover draw returns, matching the output column of
   kRecompD3dBootDrawShaders: one, the draw's alpha, its brightness, or its
   brightness times alpha. */
constexpr uint8_t kFgOutputOne = 1u, kFgOutputAlpha = 2u, kFgOutputLight = 3u, kFgOutputLightAlpha = 4u;

} // namespace

struct RecompD3dPresenter {
    RecompD3dPresenterConfig config{};  // its programs point at the copies below
    RecompD3dBootProgram programs[RECOMP_D3D_BOOT_PROGRAMS] = {};
    uint32_t program_count = 0u;
    DWORD owner_thread = 0;
    HINSTANCE instance = nullptr;
    bool owns_window_class = false;
    HWND window = nullptr;
    bool close_requested = false;
    bool fullscreen = false;           // borderless over the monitor; F11 and Alt+Enter toggle it
    WINDOWPLACEMENT windowed_placement{}; // where leaving fullscreen returns; length 0 = unset
    /* PC Settings' display mode: what the window shows (0 windowed, 1 borderless,
       2 exclusive), the kind F11 returns to, and the request generation it reflects. */
    unsigned display_mode = 0u;
    unsigned preferred_fullscreen = 1u;
    bool exclusive = false;            // the swap chain is in DXGI exclusive fullscreen
    bool toggle_requested = false;     // F11 or Alt+Enter, applied after the next present
    unsigned display_mode_applied = 0u;
    bool widescreen = false;
    uint32_t aspect_w = 16u, aspect_h = 9u; // widescreen shape, from RECOMP_D3D_WIDESCREEN
    float scale = 1.0f;         // RECOMP_D3D_SCALE: main target height multiplier
    uint32_t msaa = 1u;         // RECOMP_D3D_MSAA: main target sample count
    unsigned quality_applied = 0u; // last PC Settings quality generation applied
    unsigned quality_retry_generation = 0u; // failed rebuild waiting to retry
    std::chrono::steady_clock::time_point quality_retry_at{};
    float target_scale_x = 1.0f, target_scale_y = 1.0f; // bound target / guest size
    uint32_t target_samples = 1u; // MSAA samples of the bound target
    // Occlusion queries: the open BEGIN, ended ones in submission order, reusable ones.
    struct VisibilityQuery { ID3D11Query *query; uint32_t index; float samples_per_pixel; };
    ID3D11Query *visibility_active = nullptr;
    std::vector<VisibilityQuery> visibility_pending;
    std::vector<ID3D11Query *> visibility_free;
    bool smaa = false;          // RECOMP_D3D_SMAA: post-process the output
    ID3D11VertexShader *smaa_vs[3]{};   // edges, weights, blend
    ID3D11PixelShader *smaa_ps[3]{};
    ID3D11ShaderResourceView *smaa_views[6]{}; // -, edges, area, search, weights, output
    ID3D11RenderTargetView *smaa_targets[3]{}; // edges, weights, output
    ID3D11SamplerState *smaa_samplers[2]{};   // linear, point
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    IDXGISwapChain *swap_chain = nullptr;
    ID3D11RenderTargetView *render_target_view = nullptr;
    ID3D11RenderTargetView *present_target_view = nullptr;
    // VRR only: main-sized output, downscaled into the window-sized swap chain.
    ID3D11RenderTargetView *vrr_target_view = nullptr;
    ID3D11ShaderResourceView *vrr_source = nullptr;
    ID3D11VertexShader *vrr_vs = nullptr;
    ID3D11PixelShader *vrr_ps = nullptr;
    ID3D11SamplerState *vrr_sampler = nullptr;
    ID3D11VertexShader *gamma_vertex_shader = nullptr;
    ID3D11PixelShader *gamma_pixel_shader = nullptr;
    ID3D11Buffer *gamma_buffer = nullptr;
    bool gamma_enabled = false;
    float gamma_ramp[256][4]{};
    float sharpen = 0.0f;  // RECOMP_D3D_SHARPEN: CAS sharpness in the gamma pass, 0 for off
    RecompOutputPass gamma_constants{};       // what gamma_uploaded holds
    ID3D11Buffer *gamma_uploaded = nullptr;   // gamma_buffer when gamma_constants went to it
    /* RECOMP_D3D_AO: screen-space ambient occlusion (d3d_ao.h). */
    bool ao = false;
    bool ao_scene = false;   // this frame drew depth-tested geometry into the main target
    bool ao_done = false;    // the frame's occlusion has been baked into the main target
    float ao_projection[16]{};  // the last scene draw's projection
    ID3D11ShaderResourceView *depth_sample = nullptr;  // main depth, sampleable
    ID3D11VertexShader *ao_vertex_shader = nullptr;
    ID3D11PixelShader *ao_occlusion_pixel = nullptr;
    ID3D11PixelShader *ao_blur_pixel = nullptr;
    ID3D11PixelShader *ao_apply_pixel = nullptr;
    ID3D11Buffer *ao_buffer = nullptr;
    ID3D11SamplerState *ao_sampler = nullptr;
    ID3D11RasterizerState *ao_raster = nullptr;
    ID3D11BlendState *ao_blend = nullptr;
    ID3D11DepthStencilState *ao_depth_state = nullptr;
    ID3D11Texture2D *ao_texture[2]{};        // half size: occlusion, blurred
    ID3D11RenderTargetView *ao_target[2]{};
    ID3D11ShaderResourceView *ao_view[2]{};
    uint32_t ao_width = 0u, ao_height = 0u;
    uint32_t ao_samples = 0u;  // main depth samples the occlusion shaders were built for
    ID3D11Texture2D *back_buffer_copy = nullptr;
    ID3D11ShaderResourceView *back_buffer_sample = nullptr;
    ID3D11Texture2D *previous_frame = nullptr;
    ID3D11ShaderResourceView *previous_frame_sample = nullptr;
    ID3D11Texture2D *depth_texture = nullptr;
    ID3D11DepthStencilView *depth_view = nullptr;
    ID3D11Buffer *draw_vertex_buffer = nullptr;
    ID3D11Buffer *draw_index_buffer = nullptr;
    ID3D11Buffer *draw_constant_buffer = nullptr;
    /* D3D11.1 ring of per-draw constants, bound by offset; null falls back to
       draw_constant_buffer, which renames on every draw. */
    ID3D11DeviceContext1 *context1 = nullptr;
    ID3D11Buffer *constant_ring = nullptr;
    UINT constant_ring_used = 0u;
    /* Ring slot holding the previous draw's constants and a copy of them, so an
       unchanged draw rebinds the slot instead of uploading it again. */
    UINT constant_last_offset = ~0u;
    float constant_last[kRecompD3dDrawConstantFloats];
    RasterStateEntry raster_states[kRasterStateSlots]{};
    uint32_t raster_state_count = 0u, next_raster_state_slot = 0u;
    UINT draw_vertex_capacity = 0u;
    UINT draw_index_capacity = 0u;
    UINT draw_vertex_used = 0u;
    UINT draw_index_used = 0u;
    /* One pipeline per FVF. A failure is recorded against its own FVF so a
       stream this seam cannot build never disables the ones it can. */
    DrawPipeline draw_pipelines[kDrawPipelineSlots]{};
    uint32_t draw_pipeline_count = 0u;
    uint32_t next_draw_pipeline_slot = 0u;
    std::atomic<bool> precompile_stop{false};
    std::thread precompile;
    DepthStateEntry depth_states[kDepthStateSlots]{};
    uint32_t depth_state_count = 0u;
    uint32_t next_depth_state_slot = 0u;
    BlendStateEntry blend_states[kBlendStateSlots]{};
    uint32_t blend_state_count = 0u;
    uint32_t next_blend_state_slot = 0u;
    std::vector<TextureEntry> textures = std::vector<TextureEntry>(kTextureSlots);
    std::unordered_multimap<uint32_t, uint32_t> texture_index; // guest address -> slot
    uint32_t texture_count = 0u;
    uint32_t next_texture_slot = 0u;
    RecompTextureUpscaler upscaler;
    std::vector<RenderTargetEntry> render_targets;
    std::vector<DepthTargetEntry> depth_targets;
    uint64_t target_bytes = 0u;
    ID3D11SamplerState *draw_sampler = nullptr;
    SamplerEntry samplers[kSamplerSlots]{};
    uint32_t sampler_count = 0u;
    uint32_t next_sampler_slot = 0u;
    ID3D11SamplerState *filter_sampler = nullptr;
    ID3D11SamplerState *program_mask_sampler = nullptr;
    bool draw_shared_ready = false;
    bool draw_shared_failed = false;
    uint32_t draw_count = 0u;
    bool first_draw_reported = false;
    const char *driver_name = "unknown";
    HRESULT create_result = E_FAIL;
    uint32_t present_count = 0;
    bool performance_counter = false;
    FrameRateCounter frame_rate;
    // RECOMP_PERF_COUNTER pacing: present-to-present gaps within the second.
    double last_present_ms = 0.0;
    double present_call_max_ms = 0.0;
    double texture_create_ms = 0.0;  // cache-miss texture builds within the second
    unsigned textures_created = 0u;
    std::vector<double> present_gaps;
    // Display refreshes each present stayed on screen (DXGI statistics), 1..8+.
    unsigned refresh_holds[9]{};
    UINT last_stat_present = 0u, last_stat_refresh = 0u;
    /* RECOMP_D3D_PRESENT_LOG: one CSV row of raw DXGI counters per present,
       in QPC ticks, to line up with a PresentMon --qpc_time capture. */
    FILE *present_log = nullptr;
    UINT sync_interval = 1u;
    std::chrono::steady_clock::time_point next_refresh_check{};
    /* Signaled while the swap chain has a buffer for another present; frame
       generation's slots skip one that has none instead of waiting. Fetched
       only for frame generation; releaseGraphics closes it with the chain. */
    HANDLE frame_latency = nullptr;
    bool vrr = false;           // RECOMP_D3D_VRR=1: the game's 60 Hz timer paces a VRR display
    long long vrr_slot_ns = 0;  // steady_clock time of the last VRR present slot
    bool fg_timer_raised = false;  // timeBeginPeriod(1) for frame generation's presents
    bool first_present_reported = false;
    unsigned frame_dump_count = 0u;
    ULONGLONG next_frame_dump_ms = 0u;
    /* RECOMP_D3D_DRAW_LOG names a trigger file: when it appears, the next
       frame's draws are logged, that frame is saved beside it, and it is deleted. */
    const char *draw_log_trigger = nullptr;
    bool draw_log_active = false;
    unsigned draw_log_index = 0u;
    /* RECOMP_D3D_FRAMEGEN (d3d_framegen_d3d11.h): real frames N-1 and N before
       gamma, an in-between picture and the HUD mask. fg_k is the window
       presents per guest frame, 0 when it is off. */
    unsigned fg_k = 0u;
    bool fg_timed = false;         // slots at their own time with tearing (VRR)
    long long fg_refresh_ns = 0;   // one refresh: the closest two timed presents may be
    long long fg_last_present_ns = 0; // steady time the last timed Present began, 0 before one
    unsigned fg_ready_slot = ~0u;  // the slot whose in-between is made in fg_out
    bool fg_flow_view = false;     // RECOMP_D3D_FRAMEGEN=flow
    bool fg_history = false;       // fg_prev and fg_cur hold real frames
    unsigned fg_next_slot = 0u;    // first slot of real frame N neither shown nor skipped
    long long fg_present_ns = 0;   // when N's first slot is due (its arrival, or the VRR grid's)
    long long fg_arrival_ns = 0;   // when N arrived, for the stall check
    float fg_aspect = 0.0f;
    bool fg_restarted = false;     // N started the history again
    bool fg_failed = false;        // the history cannot be made; frame generation is off
    bool fg_flow_failed = false;   // the flow cannot be made; the crossfade runs instead
    FramegenTexture fg_picture, fg_smaa;  // the frame resolved, before gamma, and SMAA's output
    FramegenTexture fg_prev, fg_cur, fg_out;  // history, and the in-between picture
    FramegenTexture fg_luma[2][recomp_framegen::kFlowLevels], fg_search[2][recomp_framegen::kFlowLevels];
    FramegenTexture fg_flow[2], fg_motion, fg_cut_blocks, fg_cut[2], fg_cover[2];
    ID3D11VertexShader *fg_vertex_shader = nullptr;   // every fullscreen pass
    ID3D11PixelShader *fg_blend_pixel_shader = nullptr;
    ID3D11PixelShader *fg_flow_pixel[9]{};  // recomp_framegen::FlowPipeline
    ID3D11Buffer *fg_flow_buffer = nullptr;
    ID3D11SamplerState *fg_point_sampler = nullptr, *fg_linear_sampler = nullptr;
    ID3D11BlendState *fg_cover_blend = nullptr;
    ID3D11DepthStencilState *fg_cover_depth = nullptr;
    std::vector<FramegenCoverDraw> fg_cover_draws;  // this frame's 2D layer draws
    // RECOMP_PERF_COUNTER: this second's window presents under frame generation.
    std::vector<double> fg_intervals;
    long long fg_last_window_ns = 0, fg_second_ns = 0;
    unsigned fg_real = 0u, fg_generated = 0u, fg_late = 0u, fg_not_ready = 0u, fg_unshown = 0u;
    double fg_window_max_ms = 0.0;
};

namespace {

RecompD3dPresenter *active_presenter;

static bool immediate_present;

/* d3d_framegen_d3d11.h: frame generation (RECOMP_D3D_FRAMEGEN), defined after
   the present helpers it reuses. */
bool framegenActive(const RecompD3dPresenter *presenter);
bool framegenRecord(RecompD3dPresenter *presenter, float aspect);
uint64_t framegenIdle(RecompD3dPresenter *presenter);
void framegenRelease(RecompD3dPresenter *presenter);
void framegenQueueCover(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout, const void *vertices, UINT vertex_bytes,
    const void *indices, UINT index_bytes, UINT index_count, const float *constants);
void framegenDiscardCover(RecompD3dPresenter *presenter);
unsigned framegenPresents(RecompD3dPresenter *presenter);
/* d3d_ao.h: runs before the frame's 2D layers and at PRESENT. */
void aoDrawBoundary(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout);
bool runAo(RecompD3dPresenter *presenter);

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
static std::mutex quality_lock;
static QualityRequest quality_request;

/* PC Settings' display mode, set from the game thread before the window exists
   or while the game runs, and applied by the presenter (applyDisplayMode). */
constexpr unsigned kDisplayModeUnset = ~0u;
static std::mutex display_mode_lock;
static unsigned display_mode_request = kDisplayModeUnset; // 0 windowed, 1 borderless, 2 exclusive
static unsigned display_mode_generation = 0u;

/* The requested mode, or kDisplayModeUnset; generation gets the request's. */
unsigned requestedDisplayMode(unsigned *generation)
{
    std::lock_guard<std::mutex> lock(display_mode_lock);
    if (generation != nullptr) *generation = display_mode_generation;
    return display_mode_request;
}

/* The display aspect: RECOMP_D3D_WIDESCREEN's shape (16:9 for 1), else 4:3.
   The game renders 4:3 or that shape anamorphic into its backbuffer; a
   netplay session takes the host's 4:3 or 16:9, and submitPresent fits it in. */
uint32_t presentClientWidth(const RecompD3dPresenter *presenter, uint64_t height)
{
    return static_cast<uint32_t>(presenter->widescreen
        ? (height * presenter->aspect_w + presenter->aspect_h - 1u) / presenter->aspect_h
        : (height * 4u + 1u) / 3u);
}

/* A scaled main target renders at the display aspect, so the anamorphic guest
   width gets full horizontal detail too. Scale 1 keeps the guest size. */
uint32_t mainHeight(const RecompD3dPresenter *presenter)
{
    return static_cast<uint32_t>(presenter->config.height * presenter->scale + 0.5f);
}

uint32_t mainWidth(const RecompD3dPresenter *presenter)
{
    return presenter->scale == 1.0f
        ? presenter->config.width : presentClientWidth(presenter, mainHeight(presenter));
}

/* Offscreen scenes with their own depth (water reflections) scale too; their samplers use
   normalized UVs. Depthless filter chains (bloom, haze) keep guest size: their taps are one
   guest texel apart, so scaling them leaves gaps between taps and a sharp halo. */
uint32_t scaledSize(const RecompD3dPresenter *presenter, uint32_t guest)
{
    return (std::min)(static_cast<uint32_t>(guest * presenter->scale + 0.5f),
        static_cast<uint32_t>(D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION));
}

/* A fullscreen window covers its monitor; a windowed one is its picture's size,
   at most the work area's, so a scaled picture still fits. (DOA3 port, issue
   #45 there.) */
RECT windowedWorkArea()
{
    RECT area{};
    if (!SystemParametersInfoW(SPI_GETWORKAREA, 0, &area, 0))
        area = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    return area;
}

uint32_t windowWidth(const RecompD3dPresenter *presenter)
{
    if (presenter->fullscreen) return static_cast<uint32_t>(GetSystemMetrics(SM_CXSCREEN));
    const uint32_t picture = presenter->scale == 1.0f
        ? presentClientWidth(presenter, presenter->config.height) : mainWidth(presenter);
    const RECT area = windowedWorkArea();
    const uint32_t work = static_cast<uint32_t>(area.right - area.left);
    return (std::min)(picture, work > 80u ? work - 80u : work); // 80 pixels stay for the decorations
}

uint32_t windowHeight(const RecompD3dPresenter *presenter)
{
    if (presenter->fullscreen) return static_cast<uint32_t>(GetSystemMetrics(SM_CYSCREEN));
    const uint32_t picture = presenter->scale == 1.0f ? presenter->config.height : mainHeight(presenter);
    const RECT area = windowedWorkArea();
    const uint32_t work = static_cast<uint32_t>(area.bottom - area.top);
    return (std::min)(picture, work > 80u ? work - 80u : work);
}

/* VRR needs direct flip. */
bool immediatePresent(const RecompD3dPresenter *presenter)
{
    return immediate_present && !presenter->vrr;
}

/* The largest rectangle of the picture's aspect centered in a width x height
   window; the rest of the screen stays black. */
D3D11_VIEWPORT fitViewport(float aspect, UINT width, UINT height)
{
    const float fitted = std::round(height * aspect);
    const float w = (std::min)(fitted, static_cast<float>(width));
    const float h = fitted <= width ? static_cast<float>(height) : std::round(width / aspect);
    return {std::floor((width - w) / 2.0f), std::floor((height - h) / 2.0f), w, h, 0.0f, 1.0f};
}

/* Borderless fullscreen over the window's monitor. The swap chain follows the
   client size on the next present. */
void fillMonitor(RecompD3dPresenter *presenter)
{
    MONITORINFO monitor{sizeof monitor};
    GetMonitorInfoW(MonitorFromWindow(presenter->window, MONITOR_DEFAULTTONEAREST), &monitor);
    SetWindowLongPtrW(presenter->window, GWL_STYLE, WS_POPUP | WS_VISIBLE);
    SetWindowPos(presenter->window, HWND_TOP, monitor.rcMonitor.left, monitor.rcMonitor.top,
        monitor.rcMonitor.right - monitor.rcMonitor.left, monitor.rcMonitor.bottom - monitor.rcMonitor.top,
        SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
}

/* Borderless true fills the window's monitor, false restores the placement it
   had. A window that started fullscreen leaves it for a centered window of its
   picture. */
void setBorderless(RecompD3dPresenter *presenter, bool on)
{
    if (presenter->fullscreen == on) return;
    HWND window = presenter->window;
    if (on) {
        GetWindowPlacement(window, &presenter->windowed_placement);
        fillMonitor(presenter);
    } else {
        // Not fullscreen any more, so windowWidth and windowHeight are the picture's.
        presenter->fullscreen = false;
        WINDOWPLACEMENT &placement = presenter->windowed_placement;
        if (placement.length == 0u) {
            MONITORINFO monitor{sizeof monitor};
            RECT origin{}; // Placement coordinates are relative to the primary monitor's work area.
            if (!GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor) ||
                !SystemParametersInfoW(SPI_GETWORKAREA, 0, &origin, 0)) {
                // Zeroed geometry would put the window off-screen; center on the primary screen instead.
                monitor.rcWork = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
                origin = {};
            }
            RECT rect = {0, 0, static_cast<LONG>(windowWidth(presenter)),
                static_cast<LONG>(windowHeight(presenter))};
            AdjustWindowRectEx(&rect, WS_OVERLAPPEDWINDOW, FALSE, 0u);
            const LONG width = rect.right - rect.left, height = rect.bottom - rect.top;
            const LONG left = (monitor.rcWork.left + monitor.rcWork.right - width) / 2 - origin.left;
            const LONG top = (monitor.rcWork.top + monitor.rcWork.bottom - height) / 2 - origin.top;
            placement.length = sizeof placement;
            placement.showCmd = SW_SHOWNORMAL;
            placement.rcNormalPosition = {left, top, left + width, top + height};
        }
        SetWindowLongPtrW(window, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        SetWindowPlacement(window, &placement);
        SetWindowPos(window, nullptr, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    }
    presenter->fullscreen = on;
}

/* Resizes the back buffers to width x height and remakes the view PRESENT draws
   into. The swap chain follows the window at each present; a mode change and a
   resized window both come through here. */
bool resizeSwapChain(RecompD3dPresenter *presenter, UINT width, UINT height)
{
    DXGI_SWAP_CHAIN_DESC chain{};
    if (FAILED(presenter->swap_chain->GetDesc(&chain))) return false;
    presenter->context->ClearState();
    releaseCom(presenter->present_target_view);
    presenter->context->Flush();
    ID3D11Texture2D *back_buffer = nullptr;
    const bool resized = SUCCEEDED(presenter->swap_chain->ResizeBuffers(0u, width, height,
            DXGI_FORMAT_UNKNOWN, chain.Flags)) &&
        SUCCEEDED(presenter->swap_chain->GetBuffer(0u, IID_PPV_ARGS(&back_buffer))) &&
        SUCCEEDED(presenter->device->CreateRenderTargetView(
            back_buffer, nullptr, &presenter->present_target_view));
    releaseCom(back_buffer);
    if (!resized) std::fprintf(stderr, "recomp d3d presenter: swap chain %ux%u failed\n", width, height);
    return resized;
}

/* The DXGI output on the window's monitor, for exclusive fullscreen. */
IDXGIOutput *outputForWindow(RecompD3dPresenter *presenter)
{
    IDXGIDevice *device = nullptr;
    IDXGIAdapter *adapter = nullptr;
    IDXGIOutput *found = nullptr;
    if (FAILED(presenter->device->QueryInterface(IID_PPV_ARGS(&device)))) return nullptr;
    if (FAILED(device->GetAdapter(&adapter))) {
        releaseCom(device);
        return nullptr;
    }
    const HMONITOR monitor = MonitorFromWindow(presenter->window, MONITOR_DEFAULTTONEAREST);
    for (UINT index = 0u; found == nullptr; ++index) {
        IDXGIOutput *output = nullptr;
        if (adapter->EnumOutputs(index, &output) == DXGI_ERROR_NOT_FOUND || output == nullptr) break;
        DXGI_OUTPUT_DESC desc{};
        if (SUCCEEDED(output->GetDesc(&desc)) && desc.AttachedToDesktop && desc.Monitor == monitor)
            found = output;
        else
            releaseCom(output);
    }
    releaseCom(adapter);
    releaseCom(device);
    return found;
}

/* Exclusive fullscreen at the output's mode, over the borderless window that
   setBorderless left covering the monitor, so leaving it has a placement to
   return to. False when DXGI refuses it (a tearing swap chain or another
   display owner), leaving the window as it was. */
bool enterExclusive(RecompD3dPresenter *presenter)
{
    IDXGIOutput *output = outputForWindow(presenter);
    if (output == nullptr) return false;
    HRESULT result = presenter->swap_chain->SetFullscreenState(TRUE, output);
    /* The chain is now the output's own mode and the window covers exactly its
       pixels, so the buffers are resized here rather than at the next present's
       window check. */
    RECT client{};
    if (SUCCEEDED(result) && GetClientRect(presenter->window, &client) &&
        client.right > 0 && client.bottom > 0 &&
        !resizeSwapChain(presenter, static_cast<UINT>(client.right), static_cast<UINT>(client.bottom)))
        result = E_FAIL;
    releaseCom(output);
    if (FAILED(result)) {
        presenter->swap_chain->SetFullscreenState(FALSE, nullptr);
        return false;
    }
    presenter->exclusive = true;
    return true;
}

/* Leaves exclusive fullscreen before anything that cannot run inside it: a
   mode change, a released swap chain, or a lost focus. */
void leaveExclusive(RecompD3dPresenter *presenter)
{
    if (!presenter->exclusive) return;
    presenter->exclusive = false;
    if (presenter->swap_chain != nullptr) presenter->swap_chain->SetFullscreenState(FALSE, nullptr);
}

/* Puts the window in mode: 0 a window, 1 borderless over its monitor, 2
   exclusive. Exclusive is entered last, over the borderless window, so leaving
   it has a placement to return to. */
void enterDisplayMode(RecompD3dPresenter *presenter, unsigned mode)
{
    leaveExclusive(presenter);
    if (mode == 2u) {
        setBorderless(presenter, true);
        if (!enterExclusive(presenter)) {
            std::fprintf(stderr, "recomp d3d presenter: exclusive fullscreen unavailable; borderless\n");
            mode = 1u;
        }
    } else {
        setBorderless(presenter, mode != 0u);
    }
    presenter->display_mode = mode;
    if (mode != 0u) presenter->preferred_fullscreen = mode;
}

/* F11 and Alt+Enter: a window, or the kind of fullscreen the player chose. A
   toggle is not saved: the setting keeps its kind for the next launch. */
void toggleDisplayMode(RecompD3dPresenter *presenter)
{
    enterDisplayMode(presenter, presenter->display_mode != 0u ? 0u : presenter->preferred_fullscreen);
}

/* Applies PC Settings' display mode between frames, as applyQuality does. A
   window that started exclusive enters it at its first present, when it is
   visible: DXGI refuses a fullscreen transition on a hidden window. */
void applyDisplayMode(RecompD3dPresenter *presenter)
{
    if (presenter->toggle_requested) {
        presenter->toggle_requested = false;
        toggleDisplayMode(presenter);
    }
    unsigned generation = 0u;
    const unsigned requested = requestedDisplayMode(&generation);
    unsigned mode;
    if (generation != presenter->display_mode_applied) {
        presenter->display_mode_applied = generation;
        mode = requested > 2u ? 1u : requested;
    } else if (presenter->display_mode == 2u && !presenter->exclusive) {
        mode = 2u;
    } else {
        return;
    }
    enterDisplayMode(presenter, mode);
}

LRESULT CALLBACK presenterWindowProc(
    HWND window,
    UINT message,
    WPARAM wparam,
    LPARAM lparam)
{
    // F11 and Alt+Enter (a WM_SYSKEYDOWN) switch fullscreen and never reach the game.
    const bool toggle = (message == WM_KEYDOWN && wparam == VK_F11) ||
        (message == WM_SYSKEYDOWN && wparam == VK_RETURN);
    if (toggle || (message == WM_KEYUP && wparam == VK_F11) || (message == WM_SYSCHAR && wparam == VK_RETURN)) {
        auto *presenter = reinterpret_cast<RecompD3dPresenter *>(GetWindowLongPtrW(window, GWLP_USERDATA));
        // Not a key repeat. Messages arrive between packets, inside a frame: applyDisplayMode toggles after the present.
        if (toggle && (lparam & (1 << 30)) == 0 && presenter != nullptr) presenter->toggle_requested = true;
        return 0;
    }
    if (message == WM_KEYDOWN || message == WM_KEYUP)
        recomp_input_keyboard_event(static_cast<uint32_t>(wparam), message == WM_KEYDOWN);
    if (message == WM_CHAR) recomp_input_keyboard_char(static_cast<uint32_t>(wparam));
    if (message == WM_KILLFOCUS || message == WM_DESTROY)
        recomp_input_keyboard_reset();
    /* A lost focus leaves exclusive fullscreen for the borderless window it was
       over: DXGI minimizes a fullscreen chain's window when it loses focus, and
       the display would stay in the game's mode behind an icon. */
    if (message == WM_KILLFOCUS) {
        auto *presenter = reinterpret_cast<RecompD3dPresenter *>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
        if (presenter != nullptr && presenter->exclusive) {
            leaveExclusive(presenter);
            presenter->display_mode = 1u;
        }
    }
    if (message == WM_NCCREATE) {
        const auto *creation = reinterpret_cast<const CREATESTRUCTW *>(lparam);
        SetWindowLongPtrW(window, GWLP_USERDATA,
            reinterpret_cast<LONG_PTR>(creation->lpCreateParams));
    }
    if (message == WM_CLOSE) {
        auto *presenter = reinterpret_cast<RecompD3dPresenter *>(
            GetWindowLongPtrW(window, GWLP_USERDATA));
        if (presenter != nullptr) {
            presenter->close_requested = true;
        }
        /* Hidden, not destroyed: the swap chain still presents to this window,
           and releasePresenter destroys it after releasing the chain. Destroying
           it here left the release to a dead window and the process hung at exit. */
        ShowWindow(window, SW_HIDE);
        return 0;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

bool configSupported(const RecompD3dPresenterConfig &config)
{
    return config.width != 0u && config.height != 0u &&
        config.color_format ==
            RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM &&
        config.depth_format == RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8;
}

void releaseSmaa(RecompD3dPresenter *presenter)
{
    for (auto &shader : presenter->smaa_vs) releaseCom(shader);
    for (auto &shader : presenter->smaa_ps) releaseCom(shader);
    for (auto &view : presenter->smaa_views) releaseCom(view);
    for (auto &view : presenter->smaa_targets) releaseCom(view);
    for (auto &sampler : presenter->smaa_samplers) releaseCom(sampler);
}

void releaseAo(RecompD3dPresenter *presenter)
{
    releaseCom(presenter->ao_vertex_shader);
    releaseCom(presenter->ao_occlusion_pixel);
    releaseCom(presenter->ao_blur_pixel);
    releaseCom(presenter->ao_apply_pixel);
    releaseCom(presenter->ao_buffer);
    releaseCom(presenter->ao_sampler);
    releaseCom(presenter->ao_raster);
    releaseCom(presenter->ao_blend);
    releaseCom(presenter->ao_depth_state);
    for (auto &texture : presenter->ao_texture) releaseCom(texture);
    for (auto &target : presenter->ao_target) releaseCom(target);
    for (auto &view : presenter->ao_view) releaseCom(view);
    presenter->ao_width = presenter->ao_height = presenter->ao_samples = 0u;
}

void releaseGraphics(RecompD3dPresenter *presenter, bool keep_device = false)
{
    releaseCom(presenter->visibility_active);
    for (auto &pending : presenter->visibility_pending) releaseCom(pending.query);
    for (auto &query : presenter->visibility_free) releaseCom(query);
    presenter->visibility_pending.clear();
    presenter->visibility_free.clear();
    if (presenter->context != nullptr) {
        presenter->context->OMSetRenderTargets(0u, nullptr, nullptr);
        presenter->context->ClearState();
        presenter->context->Flush();
    }
    recomp_overlay_d3d11_shutdown();
    framegenRelease(presenter);
    releaseCom(presenter->present_target_view);
    releaseCom(presenter->vrr_target_view);
    releaseCom(presenter->vrr_source);
    releaseCom(presenter->vrr_vs);
    releaseCom(presenter->vrr_ps);
    releaseCom(presenter->vrr_sampler);
    releaseCom(presenter->gamma_vertex_shader);
    releaseCom(presenter->gamma_pixel_shader);
    releaseCom(presenter->gamma_buffer);
    releaseSmaa(presenter);
    releaseAo(presenter);
    for (auto &entry : presenter->raster_states) releaseCom(entry.state);
    presenter->raster_state_count = presenter->next_raster_state_slot = 0u;
    releaseCom(presenter->draw_constant_buffer);
    releaseCom(presenter->constant_ring);
    presenter->constant_last_offset = ~0u;
    releaseCom(presenter->context1);
    releaseCom(presenter->draw_index_buffer);
    releaseCom(presenter->draw_vertex_buffer);
    for (uint32_t i = 0u; i < presenter->draw_pipeline_count; ++i) {
        DrawPipeline &pipeline = presenter->draw_pipelines[i];

        releaseCom(pipeline.input_layout);
        releaseCom(pipeline.pixel_shader);
        releaseCom(pipeline.vertex_shader);
        releaseCom(pipeline.geometry_shader);
        pipeline.used = false;
    }
    presenter->draw_pipeline_count = 0u;
    presenter->next_draw_pipeline_slot = 0u;
    for (uint32_t i = 0u; i < presenter->depth_state_count; ++i) {
        DepthStateEntry &entry = presenter->depth_states[i];

        releaseCom(entry.state);
        entry.used = false;
    }
    presenter->depth_state_count = 0u;
    presenter->next_depth_state_slot = 0u;
    for (uint32_t i = 0u; i < presenter->blend_state_count; ++i) {
        BlendStateEntry &entry = presenter->blend_states[i];

        releaseCom(entry.state);
        entry.used = false;
    }
    presenter->blend_state_count = 0u;
    presenter->next_blend_state_slot = 0u;
    for (uint32_t i = 0u; i < presenter->texture_count; ++i) {
        TextureEntry &entry = presenter->textures[i];

        presenter->upscaler.cancel(entry.upscale_job);
        entry.upscale_job = 0u;
        releaseCom(entry.view);
        entry.used = false;
    }
    presenter->texture_index.clear();
    presenter->texture_count = 0u;
    presenter->next_texture_slot = 0u;
    for (uint32_t i = 0u; i < presenter->render_targets.size(); ++i) {
        releaseCom(presenter->render_targets[i].sample_view);
        releaseCom(presenter->render_targets[i].render_view);
    }
    presenter->render_targets.clear();
    for (uint32_t i = 0u; i < presenter->depth_targets.size(); ++i) {
        releaseCom(presenter->depth_targets[i].view);
    }
    presenter->depth_targets.clear();
    presenter->target_bytes = 0u;
    releaseCom(presenter->draw_sampler);
    for (auto &entry : presenter->samplers) releaseCom(entry.state);
    presenter->sampler_count = 0u;
    presenter->next_sampler_slot = 0u;
    releaseCom(presenter->filter_sampler);
    releaseCom(presenter->program_mask_sampler);
    presenter->draw_vertex_capacity = 0u;
    presenter->draw_index_capacity = 0u;
    presenter->draw_vertex_used = 0u;
    presenter->draw_index_used = 0u;
    presenter->draw_shared_ready = false;
    releaseCom(presenter->depth_view);
    releaseCom(presenter->depth_sample);
    releaseCom(presenter->depth_texture);
    releaseCom(presenter->render_target_view);
    releaseCom(presenter->back_buffer_sample);
    releaseCom(presenter->back_buffer_copy);
    releaseCom(presenter->previous_frame_sample);
    releaseCom(presenter->previous_frame);
    /* Exclusive fullscreen left with the chain would leave the display in the
       game's mode with the desktop unpainted. */
    leaveExclusive(presenter);
    releaseCom(presenter->swap_chain);
    if (presenter->frame_latency != nullptr) CloseHandle(presenter->frame_latency);
    presenter->frame_latency = nullptr;
    releaseCom(presenter->context);
    if (keep_device) presenter->device = nullptr;
    else releaseCom(presenter->device);
}

void releasePresenter(RecompD3dPresenter *presenter, bool keep_device = false)
{
    releaseGraphics(presenter, keep_device);
    // Not in releaseGraphics: a failed hardware create retries on the same timer.
    if (presenter->fg_timer_raised) {
        timeEndPeriod(1u);
        presenter->fg_timer_raised = false;
    }
    if (presenter->present_log != nullptr) {
        std::fclose(presenter->present_log);
        presenter->present_log = nullptr;
    }
    if (presenter->window != nullptr && IsWindow(presenter->window)) {
        DestroyWindow(presenter->window);
    }
    presenter->window = nullptr;
    if (presenter->owns_window_class) {
        UnregisterClassW(kWindowClassName, presenter->instance);
        presenter->owns_window_class = false;
    }
}

/* Each draw's constants take one slot, a multiple of 16 constants as
   VSSetConstantBuffers1 requires. */
constexpr UINT kConstantSlotBytes = (kRecompD3dDrawConstantFloats * sizeof(float) + 255u) & ~255u;
constexpr UINT kConstantRingBytes = 1u << 24;

/* A discard per draw renames the whole constant buffer every time; AMD's D3D11
   driver stalls on that at a thousand or more draws a frame (issue #69). */
void createConstantRing(RecompD3dPresenter *presenter)
{
    D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
    if (FAILED(presenter->context->QueryInterface(IID_PPV_ARGS(&presenter->context1))) ||
        FAILED(presenter->device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof options)) ||
        !options.ConstantBufferOffsetting || !options.MapNoOverwriteOnDynamicConstantBuffer) {
        releaseCom(presenter->context1);
        return;
    }
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = kConstantRingBytes;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(presenter->device->CreateBuffer(&desc, nullptr, &presenter->constant_ring)))
        releaseCom(presenter->context1);
    presenter->constant_ring_used = kConstantRingBytes;
    presenter->constant_last_offset = ~0u;
}

/* Writes a draw's constants and binds them to the vertex, geometry and pixel stages. */
bool bindDrawConstants(RecompD3dPresenter *presenter, const float *constants)
{
    const UINT size = kRecompD3dDrawConstantFloats * sizeof(float);
    ID3D11Buffer *const ring = presenter->constant_ring;
    if (ring != nullptr && presenter->constant_last_offset != ~0u &&
        std::memcmp(presenter->constant_last, constants, size) == 0) {
        const UINT first = presenter->constant_last_offset / 16u, count = kConstantSlotBytes / 16u;
        presenter->context1->VSSetConstantBuffers1(0u, 1u, &ring, &first, &count);
        presenter->context1->GSSetConstantBuffers1(0u, 1u, &ring, &first, &count);
        presenter->context1->PSSetConstantBuffers1(0u, 1u, &ring, &first, &count);
        return true;
    }
    ID3D11Buffer *buffer = presenter->constant_ring != nullptr
        ? presenter->constant_ring : presenter->draw_constant_buffer;
    const bool wrap = presenter->constant_ring == nullptr ||
        presenter->constant_ring_used + kConstantSlotBytes > kConstantRingBytes;
    if (wrap) presenter->constant_ring_used = 0u;
    presenter->constant_last_offset = ~0u; // a discard drops the old slot
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(presenter->context->Map(buffer, 0u,
            wrap ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0u, &mapped)))
        return false;
    std::memcpy(static_cast<uint8_t *>(mapped.pData) + presenter->constant_ring_used, constants, size);
    presenter->context->Unmap(buffer, 0u);
    if (presenter->constant_ring == nullptr) {
        presenter->context->VSSetConstantBuffers(0u, 1u, &buffer);
        presenter->context->GSSetConstantBuffers(0u, 1u, &buffer);
        presenter->context->PSSetConstantBuffers(0u, 1u, &buffer);
        return true;
    }
    const UINT first = presenter->constant_ring_used / 16u, count = kConstantSlotBytes / 16u;
    presenter->constant_last_offset = presenter->constant_ring_used;
    std::memcpy(presenter->constant_last, constants, size);
    presenter->context1->VSSetConstantBuffers1(0u, 1u, &buffer, &first, &count);
    presenter->context1->GSSetConstantBuffers1(0u, 1u, &buffer, &first, &count);
    presenter->context1->PSSetConstantBuffers1(0u, 1u, &buffer, &first, &count);
    presenter->constant_ring_used += kConstantSlotBytes;
    return true;
}

bool createWindow(RecompD3dPresenter *presenter)
{
    WNDCLASSEXW window_class{};
    unsigned generation = 0u;
    const unsigned requested = requestedDisplayMode(&generation);
    presenter->display_mode_applied = generation;
    /* A requested fullscreen mode fills the monitor from the first frame; until
       one is asked for, a scaled window does, as it did before the setting. */
    presenter->display_mode = requested == kDisplayModeUnset
        ? (presenter->scale > 1.0f ? 1u : 0u) : (requested > 2u ? 1u : requested);
    presenter->fullscreen = presenter->display_mode != 0u;
    if (presenter->fullscreen) presenter->preferred_fullscreen = presenter->display_mode;
    const uint32_t client_width = windowWidth(presenter);
    RECT window_rect = {
        0,
        0,
        static_cast<LONG>(client_width),
        static_cast<LONG>(windowHeight(presenter)),
    };
    /* Decorations would not fit a window that fills the screen. */
    const DWORD style = presenter->fullscreen ? WS_POPUP : WS_OVERLAPPEDWINDOW;

    presenter->instance = GetModuleHandleW(nullptr);
    window_class.cbSize = sizeof window_class;
    window_class.lpfnWndProc = presenterWindowProc;
    window_class.hInstance = presenter->instance;
    window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
    // Resource 1 is the optional RECOMP_APP_ICON; without it Windows uses its default.
    window_class.hIcon = static_cast<HICON>(LoadImageW(presenter->instance, MAKEINTRESOURCEW(1),
        IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
    window_class.hIconSm = static_cast<HICON>(LoadImageW(presenter->instance, MAKEINTRESOURCEW(1),
        IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    window_class.lpszClassName = kWindowClassName;

    const ATOM window_class_atom = RegisterClassExW(&window_class);
    if (window_class_atom == 0u) {
        if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            return false;
        }
    } else {
        presenter->owns_window_class = true;
    }
    if (!AdjustWindowRectEx(&window_rect, style, FALSE, 0u)) {
        return false;
    }

    presenter->window = CreateWindowExW(
        0u,
        kWindowClassName,
        unpacedRun() ? L"DOA2U Recomp (unpaced)" : kWindowTitle,
        style,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        window_rect.right - window_rect.left,
        window_rect.bottom - window_rect.top,
        nullptr,
        nullptr,
        presenter->instance,
        presenter);
    if (presenter->window == nullptr) {
        return false;
    }

    RECT client_rect{};
    if (!GetClientRect(presenter->window, &client_rect) ||
        client_rect.right - client_rect.left != static_cast<LONG>(client_width) ||
        client_rect.bottom - client_rect.top != static_cast<LONG>(windowHeight(presenter))) {
        return false;
    }
    /* Fullscreen from the first frame, without keeping this default placement as
       where leaving it returns: a window that starts fullscreen leaves it for a
       centered window of its picture. */
    if (presenter->fullscreen) fillMonitor(presenter);
    return true;
}

HRESULT createDeviceWithDriver(
    RecompD3dPresenter *presenter,
    D3D_DRIVER_TYPE driver_type,
    IDXGIAdapter *adapter)
{
    const bool immediate = immediatePresent(presenter);
    DXGI_SWAP_CHAIN_DESC swap_chain_desc{};
    const D3D_FEATURE_LEVEL feature_levels[] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    D3D_FEATURE_LEVEL selected_feature_level{};

    /* The window's own client area: a fullscreen one is the monitor's. */
    RECT client{};
    if (!GetClientRect(presenter->window, &client) || client.right <= 0 || client.bottom <= 0) {
        client.right = static_cast<LONG>(windowWidth(presenter));
        client.bottom = static_cast<LONG>(windowHeight(presenter));
    }
    swap_chain_desc.BufferDesc.Width = static_cast<UINT>(client.right);
    swap_chain_desc.BufferDesc.Height = static_cast<UINT>(client.bottom);
    swap_chain_desc.BufferDesc.RefreshRate.Numerator = 0u;
    swap_chain_desc.BufferDesc.RefreshRate.Denominator = 1u;
    swap_chain_desc.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    swap_chain_desc.SampleDesc.Count = 1u;
    swap_chain_desc.SampleDesc.Quality = 0u;
    swap_chain_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    /* Frame generation presents k pictures per guest frame, one refresh
       apart. Three buffers keep an in-between from waiting for the buffer the
       real frame was drawn into, as SDL_GPU's three frames in flight do; two
       buffers and a latency of one make every second present wait a refresh. */
    const bool framegen = presenter->fg_k != 0u;
    swap_chain_desc.BufferCount = immediate ? 1u : framegen ? 3u : 2u;
    swap_chain_desc.OutputWindow = presenter->window;
    swap_chain_desc.Windowed = TRUE;
    swap_chain_desc.SwapEffect = immediate
        ? DXGI_SWAP_EFFECT_DISCARD : DXGI_SWAP_EFFECT_FLIP_DISCARD;
    swap_chain_desc.Flags = immediate ? 0u : DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;
    if (presenter->vrr) swap_chain_desc.Flags |= DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;

    HRESULT result = D3D11CreateDeviceAndSwapChain(
        adapter,
        adapter != nullptr ? D3D_DRIVER_TYPE_UNKNOWN : driver_type,
        nullptr,
        D3D11_CREATE_DEVICE_BGRA_SUPPORT,
        feature_levels,
        static_cast<UINT>(sizeof feature_levels / sizeof feature_levels[0]),
        D3D11_SDK_VERSION,
        &swap_chain_desc,
        &presenter->swap_chain,
        &presenter->device,
        &selected_feature_level,
        &presenter->context);
    // Flip chains use the per-chain limit; immediate presents retain the default.
    // The window handles Alt+Enter itself; DXGI's own switch would take exclusive fullscreen.
    if (SUCCEEDED(result)) {
        IDXGIFactory *factory = nullptr;
        if (SUCCEEDED(presenter->swap_chain->GetParent(IID_PPV_ARGS(&factory))))
            factory->MakeWindowAssociation(presenter->window, DXGI_MWA_NO_ALT_ENTER);
        releaseCom(factory);
    }
    if (SUCCEEDED(result) && !immediate) {
        IDXGISwapChain2 *chain = nullptr;
        result = presenter->swap_chain->QueryInterface(IID_PPV_ARGS(&chain));
        if (SUCCEEDED(result)) result = chain->SetMaximumFrameLatency(framegen ? 2u : 1u);
        if (SUCCEEDED(result) && framegen)
            presenter->frame_latency = chain->GetFrameLatencyWaitableObject();
        releaseCom(chain);
    }
    return result;
}

/* Hybrid laptops list the integrated GPU first, and the runner is a child of
   DOA2U.exe, so a per-app GPU setting on the launcher never reaches it. Ask
   DXGI for the fastest GPU (needs Windows 10 1803); null falls back to the default. */
IDXGIAdapter1 *highPerformanceAdapter()
{
    IDXGIFactory6 *factory = nullptr;
    IDXGIAdapter1 *adapter = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        factory->EnumAdapterByGpuPreference(
            0u, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
        releaseCom(factory);
    }
    if (adapter != nullptr) {
        DXGI_ADAPTER_DESC1 desc{};
        adapter->GetDesc1(&desc);
        if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) releaseCom(adapter);
        else std::fprintf(stderr, "recomp d3d presenter: gpu %ls\n", desc.Description);
    }
    return adapter;
}

/* The largest sample count up to requested that both the color and the
   depth format support. */
UINT supportedSamples(RecompD3dPresenter *presenter, UINT requested)
{
    static bool reported;
    UINT samples = 1u;
    for (UINT count = 2u; count <= 32u; count *= 2u) {
        UINT quality = 0u, depth_quality = 0u;
        presenter->device->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, count, &quality);
        presenter->device->CheckMultisampleQualityLevels(DXGI_FORMAT_D24_UNORM_S8_UINT, count, &depth_quality);
        if (!reported) {
            std::fprintf(stderr, "recomp d3d presenter: msaa %ux quality color=%u depth=%u\n",
                count, quality, depth_quality);
        }
        if (count <= requested && quality != 0u && depth_quality != 0u) samples = count;
    }
    reported = true;
    return samples;
}

/* A color target of width x height with samples, its render view and a
   single-sample view to sample (the same texture when samples is 1). A
   single-sample target can carry a mip chain to generate; the render view
   writes mip 0. */
HRESULT createColorTarget(RecompD3dPresenter *presenter, UINT width, UINT height, UINT samples,
    ID3D11RenderTargetView *&render, ID3D11ShaderResourceView *&sample, bool mips = false)
{
    render = nullptr;
    sample = nullptr;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = mips && samples == 1u ? 0u : 1u;
    desc.ArraySize = 1u;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = samples;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_RENDER_TARGET | (samples == 1u ? static_cast<UINT>(D3D11_BIND_SHADER_RESOURCE) : 0u);
    desc.MiscFlags = desc.MipLevels == 0u ? static_cast<UINT>(D3D11_RESOURCE_MISC_GENERATE_MIPS) : 0u;
    ID3D11Texture2D *texture = nullptr;
    HRESULT result = presenter->device->CreateTexture2D(&desc, nullptr, &texture);
    if (SUCCEEDED(result)) result = presenter->device->CreateRenderTargetView(texture, nullptr, &render);
    if (SUCCEEDED(result) && samples > 1u) {
        releaseCom(texture);
        desc.SampleDesc.Count = 1u;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        result = presenter->device->CreateTexture2D(&desc, nullptr, &texture);
    }
    if (SUCCEEDED(result)) result = presenter->device->CreateShaderResourceView(texture, nullptr, &sample);
    releaseCom(texture);
    if (FAILED(result)) {
        releaseCom(render);
        releaseCom(sample);
    }
    return result;
}

/* The main target at the current scale and MSAA, its single-sample output and
   its depth. They replace the presenter's only once all of them exist. The
   window blit picks the output's mip by its own scale, so a CRT mode below the
   render resolution averages the pixels it drops. The depth is typeless so
   ambient occlusion can sample the values it holds. */
HRESULT createMainTargets(RecompD3dPresenter *presenter)
{
    const UINT width = mainWidth(presenter), height = mainHeight(presenter);
    ID3D11RenderTargetView *main = nullptr, *output = nullptr;
    ID3D11ShaderResourceView *main_sample = nullptr, *output_sample = nullptr;
    ID3D11Texture2D *depth_texture = nullptr;
    ID3D11DepthStencilView *depth_view = nullptr;
    ID3D11ShaderResourceView *depth_sample = nullptr;
    HRESULT result = createColorTarget(presenter, width, height, presenter->msaa, main, main_sample);
    releaseCom(main_sample); // the main target is sampled through its copies
    if (SUCCEEDED(result)) result = createColorTarget(presenter, width, height, 1u, output, output_sample, true);
    if (SUCCEEDED(result)) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1u;
        desc.Format = DXGI_FORMAT_R24G8_TYPELESS;
        desc.SampleDesc.Count = presenter->msaa;
        desc.Usage = D3D11_USAGE_DEFAULT;
        // Feature level 10.0 cannot read multisampled depth; ambient occlusion then stays off.
        const bool readable = presenter->msaa == 1u ||
            presenter->device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_10_1;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL | (readable ? D3D11_BIND_SHADER_RESOURCE : 0u);
        result = presenter->device->CreateTexture2D(&desc, nullptr, &depth_texture);
        if (SUCCEEDED(result)) {
            // A typeless resource needs explicit views; null would name no format.
            D3D11_DEPTH_STENCIL_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
            view.ViewDimension = presenter->msaa > 1u
                ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
            result = presenter->device->CreateDepthStencilView(depth_texture, &view, &depth_view);
        }
        if (SUCCEEDED(result) && readable) {
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            view.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
            view.ViewDimension = presenter->msaa > 1u
                ? D3D11_SRV_DIMENSION_TEXTURE2DMS : D3D11_SRV_DIMENSION_TEXTURE2D;
            view.Texture2D.MostDetailedMip = 0u;
            view.Texture2D.MipLevels = 0xffffffffu;
            // Without the view the renderer draws on; only ambient occlusion needs it.
            if (FAILED(presenter->device->CreateShaderResourceView(depth_texture, &view, &depth_sample)))
                depth_sample = nullptr;
        }
    }
    if (FAILED(result)) {
        releaseCom(main);
        releaseCom(output);
        releaseCom(output_sample);
        releaseCom(depth_sample);
        releaseCom(depth_view);
        releaseCom(depth_texture);
        return result;
    }
    releaseCom(presenter->render_target_view);
    releaseCom(presenter->vrr_target_view);
    releaseCom(presenter->vrr_source);
    releaseCom(presenter->depth_sample);
    releaseCom(presenter->depth_view);
    releaseCom(presenter->depth_texture);
    presenter->render_target_view = main;
    presenter->vrr_target_view = output;
    presenter->vrr_source = output_sample;
    presenter->depth_texture = depth_texture;
    presenter->depth_view = depth_view;
    presenter->depth_sample = depth_sample;
    return S_OK;
}

D3D11_VIEWPORT fullViewport(UINT width, UINT height)
{
    return {0.0f, 0.0f, static_cast<float>(width), static_cast<float>(height), 0.0f, 1.0f};
}

/* Binds the main target and its depth over all of it. */
void bindMainTarget(RecompD3dPresenter *presenter)
{
    const D3D11_VIEWPORT viewport = fullViewport(mainWidth(presenter), mainHeight(presenter));
    presenter->context->OMSetRenderTargets(1u, &presenter->render_target_view, presenter->depth_view);
    presenter->context->RSSetViewports(1u, &viewport);
    presenter->target_scale_x = viewport.Width / presenter->config.width;
    presenter->target_scale_y = viewport.Height / presenter->config.height;
    presenter->target_samples = presenter->msaa;
}

/* Draws source, filtered, over viewport of target with the output's
   full-screen shader. */
void blitPicture(RecompD3dPresenter *presenter, ID3D11ShaderResourceView *source,
    ID3D11RenderTargetView *target, const D3D11_VIEWPORT &viewport)
{
    auto *context = presenter->context;
    context->ClearState();
    context->RSSetViewports(1u, &viewport);
    context->OMSetRenderTargets(1u, &target, nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(presenter->vrr_vs, nullptr, 0u);
    context->PSSetShader(presenter->vrr_ps, nullptr, 0u);
    context->PSSetSamplers(0u, 1u, &presenter->vrr_sampler);
    context->PSSetShaderResources(0u, 1u, &source);
    context->Draw(3u, 0u);
    context->ClearState();
}

HRESULT createGraphics(RecompD3dPresenter *presenter)
{
    IDXGIAdapter1 *adapter = highPerformanceAdapter();
    HRESULT hardware_result = createDeviceWithDriver(
        presenter, D3D_DRIVER_TYPE_HARDWARE, adapter);
    releaseCom(adapter);
    if (FAILED(hardware_result)) {
        releaseGraphics(presenter);
        hardware_result = createDeviceWithDriver(
            presenter, D3D_DRIVER_TYPE_HARDWARE, nullptr);
    }

    if (SUCCEEDED(hardware_result)) {
        presenter->driver_name = "hardware";
        presenter->create_result = hardware_result;
    } else {
        std::fprintf(
            stderr,
            "recomp d3d presenter: hardware create failed hr=0x%08lX; "
            "trying WARP\n",
            static_cast<unsigned long>(hardware_result));
        releaseGraphics(presenter);
        const HRESULT warp_result = createDeviceWithDriver(
            presenter, D3D_DRIVER_TYPE_WARP, nullptr);
        if (FAILED(warp_result)) {
            std::fprintf(
                stderr,
                "recomp d3d presenter: WARP create failed hr=0x%08lX\n",
                static_cast<unsigned long>(warp_result));
            return warp_result;
        }
        presenter->driver_name = "warp";
        presenter->create_result = warp_result;
        std::fprintf(stderr, "recomp d3d presenter: using WARP driver\n");
    }
    ID3D11Texture2D *back_buffer = nullptr;
    HRESULT result = presenter->swap_chain->GetBuffer(
        0u,
        __uuidof(ID3D11Texture2D),
        reinterpret_cast<void **>(&back_buffer));
    presenter->msaa = supportedSamples(presenter, presenter->msaa);
    std::fprintf(stderr, "recomp d3d presenter: target=%ux%u msaa=%u\n",
        mainWidth(presenter), mainHeight(presenter), presenter->msaa);
    if (SUCCEEDED(result)) {
        result = presenter->device->CreateRenderTargetView(
            back_buffer, nullptr, &presenter->present_target_view);
    }
    releaseCom(back_buffer);
    /* Keep guest pixels uncorrected: gamma is display state and must not feed
       back into later draws or compound when a frame is presented twice. The
       output is also the source of a picture whose aspect differs from the window's. */
    if (SUCCEEDED(result)) result = createMainTargets(presenter);
    if (SUCCEEDED(result)) {
        static const char shader[] =
            "Texture2D pixels : register(t0);\n"
            "SamplerState bilinear : register(s0);\n"
            "float4 vs(uint id : SV_VertexID, out float2 uv : TEXCOORD0) : SV_Position {\n"
            " uv = float2((id << 1) & 2, id & 2);\n"
            " return float4(uv * float2(2,-2) + float2(-1,1), 0, 1); }\n"
            "float4 ps(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
            " return pixels.Sample(bilinear, uv); }\n";
        ID3DBlob *vertex = nullptr, *pixel = nullptr;
        if (SUCCEEDED(result)) result = D3DCompile(shader, sizeof shader - 1u, nullptr,
            nullptr, nullptr, "vs", "vs_4_0", 0u, 0u, &vertex, nullptr);
        if (SUCCEEDED(result)) result = D3DCompile(shader, sizeof shader - 1u, nullptr,
            nullptr, nullptr, "ps", "ps_4_0", 0u, 0u, &pixel, nullptr);
        if (SUCCEEDED(result)) result = presenter->device->CreateVertexShader(
            vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &presenter->vrr_vs);
        if (SUCCEEDED(result)) result = presenter->device->CreatePixelShader(
            pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr, &presenter->vrr_ps);
        releaseCom(vertex);
        releaseCom(pixel);
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        if (SUCCEEDED(result)) result = presenter->device->CreateSamplerState(
            &sampler, &presenter->vrr_sampler);
    }
    if (FAILED(result)) {
        return result;
    }
    bindMainTarget(presenter);
    return S_OK;
}

RenderTargetEntry *findRenderTarget(
    RecompD3dPresenter *presenter,
    const RecompD3dTextureDesc &desc)
{
    if (desc.volume_depth != 0u) return nullptr;
    for (uint32_t i = 0u; i < presenter->render_targets.size(); ++i) {
        RenderTargetEntry &entry = presenter->render_targets[i];

        if (entry.desc.data == desc.data &&
            entry.desc.format_byte == desc.format_byte &&
            entry.desc.width == desc.width && entry.desc.height == desc.height) {
            return &entry;
        }
    }
    return nullptr;
}

RecompD3dPresenterError lookupDepthTarget(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterTarget &target,
    uint32_t color_width,
    uint32_t color_height,
    uint32_t host_width,
    uint32_t host_height,
    ID3D11DepthStencilView *&view)
{
    view = nullptr;
    if (target.no_depth) {
        return RECOMP_D3D_PRESENTER_OK;
    }
    const RecompD3dTextureDesc &desc = target.depth;
    const uint32_t width = target.custom_depth
        ? desc.width : presenter->config.width;
    const uint32_t height = target.custom_depth
        ? desc.height : presenter->config.height;
    if (width != color_width || height != color_height) {
        std::fprintf(stderr,
            "recomp d3d presenter: target size mismatch "
            "color=0x%08X fmt=0x%02X size=%ux%u "
            "depth=0x%08X fmt=0x%02X size=%ux%u custom_depth=%d\n",
            target.color.data, target.color.format_byte, color_width, color_height,
            desc.data, desc.format_byte, width, height,
            target.custom_depth ? 1 : 0);
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (!target.custom_depth) {
        view = presenter->depth_view;
        return RECOMP_D3D_PRESENTER_OK;
    }
    if (!desc.depth || desc.data == 0u || width == 0u || height == 0u ||
        width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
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
        (presenter->scale != 1.0f || presenter->msaa > 1u);
    const uint32_t samples = host_main ? presenter->msaa : 1u;
    for (uint32_t i = 0u; i < presenter->depth_targets.size(); ++i) {
        const DepthTargetEntry &entry = presenter->depth_targets[i];
        if (entry.desc.data == desc.data &&
            entry.desc.format_byte == desc.format_byte &&
            entry.desc.width == width && entry.desc.height == height &&
            entry.host_main == host_main && entry.host_width == host_width) {
            view = entry.view;
            return RECOMP_D3D_PRESENTER_OK;
        }
    }
    // Like the main color target, a main-sized depth is outside the offscreen budget.
    const uint64_t bytes = host_main
        ? 0u : static_cast<uint64_t>(width) * height * 4u * samples;
    if (bytes > kTargetByteLimit - presenter->target_bytes) {
        std::fprintf(stderr, "recomp d3d presenter: target memory budget exhausted\n");
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }

    D3D11_TEXTURE2D_DESC texture_desc{};
    texture_desc.Width = host_width;
    texture_desc.Height = host_height;
    texture_desc.MipLevels = 1u;
    texture_desc.ArraySize = 1u;
    texture_desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    texture_desc.SampleDesc.Count = samples;
    texture_desc.Usage = D3D11_USAGE_DEFAULT;
    texture_desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ID3D11Texture2D *texture = nullptr;
    HRESULT result = presenter->device->CreateTexture2D(
        &texture_desc, nullptr, &texture);
    if (SUCCEEDED(result)) {
        result = presenter->device->CreateDepthStencilView(
            texture, nullptr, &view);
    }
    releaseCom(texture);
    if (FAILED(result)) {
        releaseCom(view);
        std::fprintf(stderr,
            "recomp d3d presenter: depth target create failed "
            "data=0x%08X fmt=0x%02X size=%ux%u hr=0x%08lX\n",
            desc.data, desc.format_byte, width, height,
            static_cast<unsigned long>(result));
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    try {
        presenter->depth_targets.push_back({desc, view, host_main, bytes, host_width});
    } catch (const std::bad_alloc &) {
        releaseCom(view);
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }
    presenter->target_bytes += bytes;
    std::fprintf(stderr,
        "recomp d3d presenter: depth target data=0x%08X fmt=0x%02X size=%ux%u\n",
        desc.data, desc.format_byte, host_width, host_height);
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError bindTarget(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterTarget &target,
    ID3D11RenderTargetView *&color_view,
    ID3D11DepthStencilView *&depth_view)
{
    color_view = presenter->render_target_view;
    uint32_t width = presenter->config.width;
    uint32_t height = presenter->config.height;
    uint32_t host_width = mainWidth(presenter);
    uint32_t host_height = mainHeight(presenter);

    // Full-frame effects must keep the main depth's dimensions and samples.
    const bool host_main = !target.offscreen ||
        (target.color.width == width && target.color.height == height);
    const uint32_t samples = host_main ? presenter->msaa : 1u;

    if (target.offscreen) {
        const RecompD3dTextureDesc &desc = target.color;
        if (desc.depth || desc.data == 0u ||
            desc.width == 0u || desc.height == 0u ||
            desc.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            desc.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            (desc.format_byte != RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8 &&
             desc.format_byte != 0x07u && desc.format_byte != 0x12u)) {
            std::fprintf(stderr,
                "recomp d3d presenter: unsupported target data=0x%08X "
                "fmt=0x%02X size=%ux%u no_depth=%d\n",
                desc.data, desc.format_byte, desc.width, desc.height,
                target.no_depth ? 1 : 0);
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
            const HRESULT result = createColorTarget(presenter, host_width, host_height, samples,
                created.render_view, created.sample_view);
            if (FAILED(result)) {
                std::fprintf(stderr,
                    "recomp d3d presenter: render target create failed "
                    "data=0x%08X fmt=0x%02X size=%ux%u hr=0x%08lX\n",
                    desc.data, desc.format_byte, desc.width, desc.height,
                    static_cast<unsigned long>(result));
                return RECOMP_D3D_PRESENTER_HOST_FAILURE;
            }
            created.desc = desc;
            created.multisampled = samples > 1u;
            created.bytes = bytes;
            created.host_width = host_width;
            created.host_height = host_height;
            created.scaled = scaled;
            try {
                presenter->render_targets.push_back(created);
            } catch (const std::bad_alloc &) {
                releaseCom(created.sample_view);
                releaseCom(created.render_view);
                return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
            }
            presenter->target_bytes += bytes;
            entry = &presenter->render_targets.back();
            // X8R8G8B8 samples alpha as 1, even before the guest's first clear.
            if (desc.format_byte == 0x07u) {
                const float opaque[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                presenter->context->ClearRenderTargetView(entry->render_view, opaque);
            }
            std::fprintf(stderr,
                "recomp d3d presenter: render target data=0x%08X "
                "fmt=0x%02X size=%ux%u\n",
                desc.data, desc.format_byte, desc.width, desc.height);
        }
        color_view = entry->render_view;
        entry->resolved = false;
        width = desc.width;
        height = desc.height;
        host_width = entry->host_width;
        host_height = entry->host_height;
    }

    const RecompD3dPresenterError depth_result =
        lookupDepthTarget(presenter, target, width, height, host_width, host_height, depth_view);
    if (depth_result != RECOMP_D3D_PRESENTER_OK) {
        return depth_result;
    }
    presenter->target_scale_x = static_cast<float>(host_width) / width;
    presenter->target_scale_y = static_cast<float>(host_height) / height;
    presenter->target_samples = samples;

    /* Clear can write a previously sampled target too. Switch the output
       before rebinding t0 so sampling the previous output remains valid. */
    ID3D11ShaderResourceView *no_texture = nullptr;
    presenter->context->PSSetShaderResources(0u, 1u, &no_texture);
    presenter->context->OMSetRenderTargets(1u, &color_view, depth_view);
    const D3D11_VIEWPORT viewport = {
        0.0f, 0.0f, static_cast<float>(host_width), static_cast<float>(host_height),
        0.0f, 1.0f,
    };
    presenter->context->RSSetViewports(1u, &viewport);
    return RECOMP_D3D_PRESENTER_OK;
}

/* A main-sized offscreen target has the main target's host size, samples and
   format, so the frame copies whole; sampling it later resolves the copy. */
RecompD3dPresenterError submitCopyMainColor(
    RecompD3dPresenter *presenter,
    const RecompD3dTextureDesc &destination)
{
    if (destination.width != presenter->config.width ||
        destination.height != presenter->config.height) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    // The snapshot keeps what the frame shows, so the scene is occluded first.
    if (presenter->ao && presenter->ao_scene && !presenter->ao_done) runAo(presenter);
    RecompD3dPresenterTarget target{};
    target.offscreen = true;
    target.no_depth = true;
    target.color = destination;
    ID3D11RenderTargetView *color_view = nullptr;
    ID3D11DepthStencilView *depth_view = nullptr;
    const RecompD3dPresenterError error = bindTarget(presenter, target, color_view, depth_view);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    ID3D11Resource *source = nullptr, *copy = nullptr;
    presenter->render_target_view->GetResource(&source);
    color_view->GetResource(&copy);
    presenter->context->CopyResource(copy, source);
    releaseCom(copy);
    releaseCom(source);
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError submitClear(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterClearCommand &clear)
{
    if ((clear.clear_depth &&
         (!std::isfinite(clear.z) || clear.z < 0.0f || clear.z > 1.0f)) ||
        (clear.clear_stencil && clear.stencil > 0xffu)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    // A main-target clear starts the frame's scene again.
    if (clear.clear_color && !clear.target.offscreen) presenter->ao_scene = presenter->ao_done = false;

    ID3D11RenderTargetView *color_view;
    ID3D11DepthStencilView *depth_view;
    const RecompD3dPresenterError target_result =
        bindTarget(presenter, clear.target, color_view, depth_view);
    if (target_result != RECOMP_D3D_PRESENTER_OK) {
        return target_result;
    }

    constexpr float byte_to_float = 1.0f / 255.0f;
    const float color[] = {
        static_cast<float>((clear.color >> 16u) & 0xffu) * byte_to_float,
        static_cast<float>((clear.color >> 8u) & 0xffu) * byte_to_float,
        static_cast<float>(clear.color & 0xffu) * byte_to_float,
        static_cast<float>((clear.color >> 24u) & 0xffu) * byte_to_float,
    };
    if (clear.clear_color) {
        presenter->context->ClearRenderTargetView(
            color_view, color);
    }
    UINT depth_stencil_flags = 0u;
    if (clear.clear_depth) {
        depth_stencil_flags |= D3D11_CLEAR_DEPTH;
    }
    if (clear.clear_stencil) {
        depth_stencil_flags |= D3D11_CLEAR_STENCIL;
    }
    /* The guest ignores depth/stencil clear bits when no depth is attached. */
    if (depth_stencil_flags != 0u && depth_view != nullptr) {
        presenter->context->ClearDepthStencilView(
            depth_view,
            depth_stencil_flags,
            clear.z,
            static_cast<UINT8>(clear.stencil));
    }
    const HRESULT removed = presenter->device->GetDeviceRemovedReason();
    if (FAILED(removed)) {
        std::fprintf(stderr, "recomp d3d presenter: device removed hr=0x%08lX\n",
            static_cast<unsigned long>(removed));
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    return RECOMP_D3D_PRESENTER_OK;
}

/* Compiled draw shaders, keyed by a hash of target, entry point and source. Shared
   by the boot precompile thread and the render worker; blobs live until exit. */
std::mutex compiled_shaders_lock;
thread_local bool precompiling; // the boot precompile thread, whose compiles hold up no frame
std::unordered_map<uint64_t, ID3DBlob *> compiled_shaders;

/* RECOMP_SHADER_CACHE keeps compiled draw shaders as <hash>.dxbc, so a later launch
   loads them at boot instead of compiling them in the middle of a fight. */
std::filesystem::path shaderCachePath(uint64_t hash)
{
    const wchar_t *folder = _wgetenv(L"RECOMP_SHADER_CACHE");
    if (folder == nullptr || folder[0] == L'\0') return {};
    char name[24];
    std::snprintf(name, sizeof name, "%016llx.dxbc", static_cast<unsigned long long>(hash));
    return std::filesystem::path(folder) / name;
}

ID3DBlob *readShaderCache(const std::filesystem::path &path)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = file ? static_cast<std::streamoff>(file.tellg()) : 0;
    ID3DBlob *blob = nullptr;
    if (size < 32 || FAILED(D3DCreateBlob(static_cast<SIZE_T>(size), &blob))) return nullptr;
    file.seekg(0);
    const char *bytes = static_cast<const char *>(blob->GetBufferPointer());
    uint32_t total = 0u;
    // A DXBC container starts with its magic and states its own size at byte 24.
    if (!file.read(static_cast<char *>(blob->GetBufferPointer()), size) ||
        std::memcmp(bytes, "DXBC", 4u) != 0 ||
        (std::memcpy(&total, bytes + 24, sizeof total), total != static_cast<uint32_t>(size)))
        releaseCom(blob);
    return blob;
}

void writeShaderCache(const std::filesystem::path &path, ID3DBlob *blob)
{
    // A runner started without tools/run_game.py names a folder nobody made.
    std::error_code ignored;
    std::filesystem::create_directories(path.parent_path(), ignored);
    // Written beside the entry and renamed, so a reader never sees half of one.
    std::filesystem::path partial = path;
    partial += L".tmp" + std::to_wstring(GetCurrentThreadId());
    {
        std::ofstream file(partial, std::ios::binary | std::ios::trunc);
        file.write(static_cast<const char *>(blob->GetBufferPointer()),
            static_cast<std::streamsize>(blob->GetBufferSize()));
        file.close();
        if (!file) {
            std::error_code ignored;
            std::filesystem::remove(partial, ignored);
            return;
        }
    }
    std::error_code error;
    std::filesystem::rename(partial, path, error);
    if (error) std::filesystem::remove(partial, error);
}

/* Keeps a blob for later lookups; the caller keeps its own reference. */
void rememberShader(uint64_t hash, ID3DBlob *blob)
{
    std::lock_guard<std::mutex> lock(compiled_shaders_lock);
    if (compiled_shaders.emplace(hash, blob).second) blob->AddRef();
}

/* Entries from older runtimes stay until the folder passes kShaderCacheLimit,
   which clears it; a version uses about 40, so that is many updates. */
constexpr unsigned kShaderCacheLimit = 1024u;

unsigned loadCachedDrawShaders(const std::atomic<bool> *stop)
{
    const std::filesystem::path any = shaderCachePath(0u);
    if (any.empty()) return 0u;
    std::vector<std::filesystem::path> entries;
    std::error_code error;
    for (std::filesystem::directory_iterator it(any.parent_path(), error), end;
         !error && it != end; it.increment(error)) {
        // Only names shaderCachePath writes: 16 hex digits and .dxbc.
        const std::wstring stem = it->path().stem().wstring();
        if (it->path().extension() == L".dxbc" && stem.size() == 16u &&
            stem.find_first_not_of(L"0123456789abcdef") == std::wstring::npos)
            entries.push_back(it->path());
    }
    if (entries.size() > kShaderCacheLimit) {
        for (const std::filesystem::path &path : entries) std::filesystem::remove(path, error);
        return 0u;
    }
    unsigned loaded = 0u;
    for (const std::filesystem::path &path : entries) {
        if (stop->load()) break;
        const uint64_t hash = std::wcstoull(path.stem().c_str(), nullptr, 16);
        ID3DBlob *blob = readShaderCache(path);
        if (blob == nullptr) continue;
        rememberShader(hash, blob);
        releaseCom(blob);
        ++loaded;
    }
    return loaded;
}

bool compileDrawShader(
    const char *source,
    const char *entry_point,
    const char *target,
    ID3DBlob **blob)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    for (const char *text : {"doa2u-d3d11-shader-1", target, entry_point, source}) {
        for (const unsigned char *c = reinterpret_cast<const unsigned char *>(text); *c; ++c)
            hash = (hash ^ *c) * 0x100000001b3ull;
        hash = (hash ^ 0xffu) * 0x100000001b3ull;
    }
    {
        std::lock_guard<std::mutex> lock(compiled_shaders_lock);
        const auto found = compiled_shaders.find(hash);
        if (found != compiled_shaders.end()) {
            *blob = found->second;
            (*blob)->AddRef();
            return true;
        }
    }
    const std::filesystem::path cached = shaderCachePath(hash);
    if (!cached.empty() && (*blob = readShaderCache(cached)) != nullptr) {
        rememberShader(hash, *blob);
        return true;
    }

    ID3DBlob *errors = nullptr;
    const auto compile_start = std::chrono::steady_clock::now();
    const HRESULT result = D3DCompile(
        source,
        std::strlen(source),
        nullptr,
        nullptr,
        nullptr,
        entry_point,
        target,
        0u,
        0u,
        blob,
        &errors);
    // A compile on the render worker holds up the frame that needed it; the hash names its cache file.
    if (!precompiling) {
        std::fprintf(stderr, "recomp d3d presenter: %s draw shader %s %016llx in %.1f ms\n",
            FAILED(result) ? "failed to compile" : "compiled", target, static_cast<unsigned long long>(hash),
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compile_start).count());
    }
    if (FAILED(result)) {
        std::fprintf(
            stderr,
            "recomp d3d presenter: draw shader %s failed hr=0x%08lX %s\n",
            entry_point,
            static_cast<unsigned long>(result),
            errors != nullptr
                ? static_cast<const char *>(errors->GetBufferPointer())
                : "");
    }
    releaseCom(errors);
    if (SUCCEEDED(result)) {
        rememberShader(hash, *blob);
        if (!cached.empty()) writeShaderCache(cached, *blob);
    }
    return SUCCEEDED(result);
}

/* Frame generation's HUD mask wants the fragment's coverage, not its color:
   the same shader returns one, its alpha, its brightness, or its brightness
   times alpha instead of the shaded color. False when the shader has no
   shaded result to replace. */
bool applyDrawOutput(std::string &source, uint8_t output)
{
    if (output == 0u) return true;
    static const std::string result = "    return shaded;\n";
    static const char *const outputs[] = {"", "    return float4(1, 1, 1, 1);\n", "    return shaded.aaaa;\n",
        "    return max(shaded.r, max(shaded.g, shaded.b)).xxxx;\n",
        "    return (max(shaded.r, max(shaded.g, shaded.b)) * shaded.a).xxxx;\n"};
    if (output >= sizeof outputs / sizeof outputs[0]) return false;
    const size_t at = source.rfind(result);
    if (at == std::string::npos) return false;
    source.replace(at, result.size(), outputs[output]);
    return true;
}

/* Builds one boot key's exported shader, or its fragment variant for frame
   generation's HUD mask, into the shader cache. */
bool precompileBootShader(const RecompD3dDrawShaderKey &key, uint8_t output)
{
    RecompD3dVertexLayout layout;
    std::string source;
    if (!recomp_d3d_draw_shader_source(key, layout, source) || !applyDrawOutput(source, output)) return false;
    // createDrawPipeline's shaders: the sample-depth-bias variant needs ps_4_1, and XYZ|DIFFUSE lines gs_main.
    ID3DBlob *blob = nullptr;
    const bool vertex = compileDrawShader(source.c_str(), "vs_main", "vs_4_0", &blob);
    releaseCom(blob);
    blob = nullptr;
    const bool fragment = compileDrawShader(source.c_str(), "ps_main",
        key.sample_depth_bias ? "ps_4_1" : "ps_4_0", &blob);
    releaseCom(blob);
    blob = nullptr;
    bool geometry = true;
    if (key.fvf == 0x42u && key.program_count == 0u && !key.coverage_only) {
        geometry = compileDrawShader(source.c_str(), "gs_main", "gs_4_0", &blob);
        releaseCom(blob);
    }
    return vertex && fragment && geometry;
}

/* Loads every shader an earlier launch compiled, including vertex-program ones,
   then compiles the fixed FVF list and the guest vertex programs for this run's
   settings; anything else still compiles on first use. */
void precompileDrawShaders(const std::atomic<bool> *stop, const RecompD3dPresenterConfig *config,
    bool scaled, uint32_t samples)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
    precompiling = true;
    const ULONGLONG start = GetTickCount64();
    uint32_t compiled = 0u;
    unsigned loaded = 0u;
    try {
        loaded = loadCachedDrawShaders(stop);
        const char *framegen = std::getenv("RECOMP_D3D_FRAMEGEN");
        const bool cover = framegen != nullptr && std::strcmp(framegen, "0") != 0 && framegen[0] != '\0';
        recomp_d3d_for_each_boot_shader(config, scaled, samples, cover,
            [&](const RecompD3dDrawShaderKey &key, uint8_t output) {
                if (stop->load()) return false;
                compiled += precompileBootShader(key, output);
                return true;
            });
    } catch (const std::exception &) {
        return;  // Remaining shaders compile on first use.
    }
    std::fprintf(stderr, "recomp d3d presenter: precompiled %u draw shaders (%u cached) in %llu ms\n",
        compiled, loaded, static_cast<unsigned long long>(GetTickCount64() - start));
}

/* Builds the shader pair and input layout for one FVF from its decoded
   component offsets. */
bool createDrawPipeline(
    RecompD3dPresenter *presenter,
    uint32_t fvf,
    DrawPipeline &pipeline)
{
    RecompD3dVertexLayout layout;
    std::string compiled_source;
    const RecompD3dDrawShaderKey key{fvf, pipeline.program_count, pipeline.program,
        pipeline.coverage_only, pipeline.scaled_depth_bias, pipeline.sample_depth_bias,
        pipeline.projected_stages};
    if (!recomp_d3d_draw_shader_source(key, layout, compiled_source)) {
        return false;
    }
    /* Frame generation's HUD mask wants the fragment's coverage, not its
       color: the same shader returns one, its alpha, its brightness, or its
       brightness times alpha instead of the shaded color. */
    if (!applyDrawOutput(compiled_source, pipeline.output)) return false;

    ID3DBlob *vertex_blob = nullptr;
    ID3DBlob *pixel_blob = nullptr;
    if (pipeline.sample_depth_bias && presenter->device->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_1) {
        std::fprintf(stderr, "recomp d3d presenter: scaled MSAA depth bias requires feature level 10.1\n");
        return false;
    }
    if (!compileDrawShader(compiled_source.c_str(), "vs_main", "vs_4_0", &vertex_blob) ||
        !compileDrawShader(compiled_source.c_str(), "ps_main",
            pipeline.sample_depth_bias ? "ps_4_1" : "ps_4_0", &pixel_blob)) {
        releaseCom(vertex_blob);
        releaseCom(pixel_blob);
        return false;
    }

    HRESULT result = presenter->device->CreateVertexShader(
        vertex_blob->GetBufferPointer(),
        vertex_blob->GetBufferSize(),
        nullptr,
        &pipeline.vertex_shader);
    if (SUCCEEDED(result)) {
        result = presenter->device->CreatePixelShader(
            pixel_blob->GetBufferPointer(),
            pixel_blob->GetBufferSize(),
            nullptr,
            &pipeline.pixel_shader);
    }
    if (SUCCEEDED(result) && fvf == 0x42u && pipeline.program_count == 0u && !pipeline.coverage_only) {
        ID3DBlob *geometry_blob = nullptr;
        if (!compileDrawShader(compiled_source.c_str(), "gs_main", "gs_4_0", &geometry_blob)) result = E_FAIL;
        else result = presenter->device->CreateGeometryShader(geometry_blob->GetBufferPointer(),
            geometry_blob->GetBufferSize(), nullptr, &pipeline.geometry_shader);
        releaseCom(geometry_blob);
    }
    if (SUCCEEDED(result)) {
        D3D11_INPUT_ELEMENT_DESC elements[8]{};
        UINT count = 0u;

        elements[count++] = {
            "POSITION", 0u, layout.pretransformed
                ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R32G32B32_FLOAT, 0u,
            layout.position_offset, D3D11_INPUT_PER_VERTEX_DATA, 0u};
        if (layout.blend_weight_count != 0u) {
            const DXGI_FORMAT formats[] = {
                DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT,
                DXGI_FORMAT_R32G32B32_FLOAT};
            elements[count++] = {
                "BLENDWEIGHT", 0u, formats[layout.blend_weight_count - 1u], 0u,
                12u, D3D11_INPUT_PER_VERTEX_DATA, 0u};
        }
        if (!pipeline.coverage_only && layout.normal_offset != RECOMP_D3D_FVF_ABSENT) {
            elements[count++] = {
                "NORMAL", 0u, DXGI_FORMAT_R32G32B32_FLOAT, 0u,
                layout.normal_offset, D3D11_INPUT_PER_VERTEX_DATA, 0u};
        }
        if (!pipeline.coverage_only && layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT) {
            /* Xbox diffuse is packed A8R8G8B8, so the BGRA host format
               delivers the channels in the order the shader expects. */
            elements[count++] = {
                "COLOR", 0u, DXGI_FORMAT_B8G8R8A8_UNORM, 0u,
                layout.diffuse_offset, D3D11_INPUT_PER_VERTEX_DATA, 0u};
        }
        const uint32_t texture_coords = layout.texcoord_count == 4u ? 4u
            : layout.texcoord_count == 2u ? 2u
            : (layout.texcoord_count != 0u ? 1u : 0u);
        for (uint32_t i = 0u; !pipeline.coverage_only && i < texture_coords; ++i) {
            elements[count++] = {
                "TEXCOORD", i, DXGI_FORMAT_R32G32_FLOAT, 0u,
                layout.texcoord_offset + i * 8u, D3D11_INPUT_PER_VERTEX_DATA, 0u};
        }
        result = presenter->device->CreateInputLayout(
            elements,
            count,
            vertex_blob->GetBufferPointer(),
            vertex_blob->GetBufferSize(),
            &pipeline.input_layout);
    }
    releaseCom(vertex_blob);
    releaseCom(pixel_blob);
    if (FAILED(result)) {
        std::fprintf(
            stderr,
            "recomp d3d presenter: draw pipeline fvf=0x%08X failed "
            "hr=0x%08lX\n",
            static_cast<unsigned>(fvf),
            static_cast<unsigned long>(result));
        releaseCom(pipeline.input_layout);
        releaseCom(pipeline.pixel_shader);
        releaseCom(pipeline.vertex_shader);
        releaseCom(pipeline.geometry_shader);
        return false;
    }
    std::fprintf(
        stderr,
        "recomp d3d presenter: draw pipeline fvf=0x%08X stride=%u "
        "normal=%d diffuse=%d texcoord=%d program=%u\n",
        static_cast<unsigned>(fvf),
        static_cast<unsigned>(layout.stride),
        layout.normal_offset != RECOMP_D3D_FVF_ABSENT
            ? static_cast<int>(layout.normal_offset) : -1,
        layout.diffuse_offset != RECOMP_D3D_FVF_ABSENT
            ? static_cast<int>(layout.diffuse_offset) : -1,
        layout.texcoord_offset != RECOMP_D3D_FVF_ABSENT
            ? static_cast<int>(layout.texcoord_offset) : -1,
        static_cast<unsigned>(pipeline.program_count));
    return true;
}

/* Device state every draw shares, independent of vertex format. */
bool ensureSharedDrawState(RecompD3dPresenter *presenter)
{
    if (presenter->draw_shared_ready) {
        return true;
    }
    if (presenter->draw_shared_failed) {
        return false;
    }
    presenter->draw_shared_failed = true;

    HRESULT result;
    D3D11_BUFFER_DESC constant_desc{};
    /* WVP/blend transforms and draw flags (140 floats), vc[192], then lighting:
       normal transforms, material/base, directions/colors/flags, world transforms,
       point positions, attenuation/range and material-scaled ambient, then specular, view and stage (340 floats),
       then post-filter flags, texel size and four constants (24 floats), the
       stage-1 texture matrix (16), bump matrices, bump fog and fog color (16),
       the extra reflection world-view/normal transforms (96), and the stage-2
       texture matrix and flags (20), then scaled receiver depth bias (4), then the
       projected stage 1-3 matrices, count and slots (56), then table fog (8). */
    constant_desc.ByteWidth = kRecompD3dDrawConstantFloats * sizeof(float);
    constant_desc.Usage = D3D11_USAGE_DYNAMIC;
    constant_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    constant_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    result = presenter->device->CreateBuffer(
        &constant_desc, nullptr, &presenter->draw_constant_buffer);
    if (FAILED(result)) {
        return false;
    }
    createConstantRing(presenter);

    /* Zero-initialized draw commands keep the original linear/wrap sampler. */
    D3D11_SAMPLER_DESC sampler_desc{};
    sampler_desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampler_desc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    sampler_desc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    sampler_desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sampler_desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampler_desc.MaxLOD = D3D11_FLOAT32_MAX;
    result = presenter->device->CreateSamplerState(
        &sampler_desc, &presenter->draw_sampler);
    if (FAILED(result)) {
        return false;
    }
    sampler_desc.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler_desc.AddressU = sampler_desc.AddressV = sampler_desc.AddressW =
        D3D11_TEXTURE_ADDRESS_CLAMP;
    result = presenter->device->CreateSamplerState(
        &sampler_desc, &presenter->filter_sampler);
    if (FAILED(result)) return false;

    sampler_desc.AddressU = sampler_desc.AddressV = sampler_desc.AddressW =
        D3D11_TEXTURE_ADDRESS_WRAP;
    result = presenter->device->CreateSamplerState(
        &sampler_desc, &presenter->program_mask_sampler);
    if (FAILED(result)) return false;

    presenter->draw_shared_failed = false;
    presenter->draw_shared_ready = true;
    return true;
}

/* Returns the pipeline for one FVF, building it on first use. A pipeline that
   fails to build is remembered against its own FVF so it is not retried every
   draw and does not affect any other FVF. */
const DrawPipeline *lookupDrawPipeline(
    RecompD3dPresenter *presenter,
    uint32_t fvf, const RecompD3dPresenterDrawCommand *draw = nullptr, bool coverage_only = false,
    uint8_t output = 0u)
{
    const uint32_t count = draw ? draw->program_count : 0u;
    const bool scaled_bias = draw && presenter->scale != 1.0f &&
        (!draw->target.offscreen || (draw->target.color.width == presenter->config.width &&
            draw->target.color.height == presenter->config.height)) &&
        draw->slope_scaled_depth_bias != 0.0f;
    const bool projected = draw && draw->projected_stage_count != 0u;
    if (count > 136u) return nullptr;
    for (uint32_t i = 0u; i < presenter->draw_pipeline_count; ++i) {
        DrawPipeline &pipeline = presenter->draw_pipelines[i];

        if (pipeline.used && pipeline.fvf == fvf && pipeline.program_count == count &&
            pipeline.coverage_only == coverage_only &&
            pipeline.output == output &&
            pipeline.scaled_depth_bias == scaled_bias &&
            pipeline.projected_stages == projected &&
            (!count || std::memcmp(pipeline.program, draw->program, count * 16u) == 0)) {
            return pipeline.failed ? nullptr : &pipeline;
        }
    }
    /* The portrait addition pushed distinct FVFs past the fixed slot count,
       which used to reject every later FVF for the whole run. Evict the
       oldest slot FIFO, matching the blend-state cache, and rebuild it. */
    DrawPipeline &pipeline =
        presenter->draw_pipelines[presenter->next_draw_pipeline_slot];
    releaseCom(pipeline.input_layout);
    releaseCom(pipeline.pixel_shader);
    releaseCom(pipeline.vertex_shader);
    releaseCom(pipeline.geometry_shader);
    presenter->next_draw_pipeline_slot =
        (presenter->next_draw_pipeline_slot + 1u) % kDrawPipelineSlots;
    if (presenter->draw_pipeline_count < kDrawPipelineSlots) {
        ++presenter->draw_pipeline_count;
    }
    pipeline.fvf = fvf;
    pipeline.coverage_only = coverage_only;
    pipeline.output = output;
    pipeline.scaled_depth_bias = scaled_bias;
    pipeline.sample_depth_bias = scaled_bias && presenter->msaa > 1u;
    pipeline.projected_stages = projected;
    pipeline.program_count = count;
    if (count) std::memcpy(pipeline.program, draw->program, count * 16u);
    pipeline.used = true;
    pipeline.failed = !createDrawPipeline(presenter, fvf, pipeline);
    return pipeline.failed ? nullptr : &pipeline;
}

bool ensureDynamicBuffer(
    RecompD3dPresenter *presenter,
    ID3D11Buffer **buffer,
    UINT &capacity,
    UINT required,
    UINT bind_flags)
{
    if (*buffer != nullptr && capacity >= required) {
        return true;
    }

    UINT size = capacity != 0u ? capacity : 4096u;
    while (size < required) {
        size *= 2u;
    }

    releaseCom(*buffer);
    capacity = 0u;

    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = size;
    desc.Usage = D3D11_USAGE_DYNAMIC;
    desc.BindFlags = bind_flags;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(presenter->device->CreateBuffer(&desc, nullptr, buffer))) {
        return false;
    }
    capacity = size;
    return true;
}

/* Appends each draw's vertices or indices and discards only when the ring
   wraps. A discard per draw made the driver block for up to ~150 ms per tick
   right after a buffer grew (island map). */
bool uploadRing(
    RecompD3dPresenter *presenter,
    ID3D11Buffer **buffer,
    UINT &capacity,
    UINT &used,
    const void *source,
    UINT size,
    UINT bind_flags,
    UINT &offset)
{
    ID3D11Buffer *const previous = *buffer;
    if (!ensureDynamicBuffer(presenter, buffer, capacity,
            (std::max)(size * 4u, 1u << 20), bind_flags)) {
        return false;
    }
    const bool wrap = *buffer != previous || used + size > capacity;
    if (wrap) used = 0u;
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(presenter->context->Map(*buffer, 0u,
            wrap ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0u, &mapped))) {
        return false;
    }
    std::memcpy(static_cast<uint8_t *>(mapped.pData) + used, source, size);
    presenter->context->Unmap(*buffer, 0u);
    offset = used;
    used += (size + 15u) & ~15u;
    return true;
}

D3D11_COMPARISON_FUNC hostCompareFunc(RecompD3dCompareFunc func)
{
    switch (func) {
    case RECOMP_D3D_COMPARE_NEVER:
        return D3D11_COMPARISON_NEVER;
    case RECOMP_D3D_COMPARE_LESS:
        return D3D11_COMPARISON_LESS;
    case RECOMP_D3D_COMPARE_EQUAL:
        return D3D11_COMPARISON_EQUAL;
    case RECOMP_D3D_COMPARE_GREATER:
        return D3D11_COMPARISON_GREATER;
    case RECOMP_D3D_COMPARE_NOT_EQUAL:
        return D3D11_COMPARISON_NOT_EQUAL;
    case RECOMP_D3D_COMPARE_GREATER_EQUAL:
        return D3D11_COMPARISON_GREATER_EQUAL;
    case RECOMP_D3D_COMPARE_ALWAYS:
        return D3D11_COMPARISON_ALWAYS;
    case RECOMP_D3D_COMPARE_LESS_EQUAL:
    default:
        return D3D11_COMPARISON_LESS_EQUAL;
    }
}

D3D11_STENCIL_OP hostStencilOp(RecompD3dStencilOp op)
{
    switch (op) {
    case RECOMP_D3D_STENCIL_ZERO:
        return D3D11_STENCIL_OP_ZERO;
    case RECOMP_D3D_STENCIL_REPLACE:
        return D3D11_STENCIL_OP_REPLACE;
    case RECOMP_D3D_STENCIL_INCRSAT:
        return D3D11_STENCIL_OP_INCR_SAT;
    case RECOMP_D3D_STENCIL_DECRSAT:
        return D3D11_STENCIL_OP_DECR_SAT;
    case RECOMP_D3D_STENCIL_INVERT:
        return D3D11_STENCIL_OP_INVERT;
    case RECOMP_D3D_STENCIL_INCRWRAP:
        return D3D11_STENCIL_OP_INCR;
    case RECOMP_D3D_STENCIL_DECRWRAP:
        return D3D11_STENCIL_OP_DECR;
    case RECOMP_D3D_STENCIL_KEEP:
    default:
        return D3D11_STENCIL_OP_KEEP;
    }
}

ID3D11DepthStencilState *lookupDepthState(
    RecompD3dPresenter *presenter,
    const RecompD3dDepthState &depth)
{
    for (uint32_t i = 0u; i < presenter->depth_state_count; ++i) {
        DepthStateEntry &entry = presenter->depth_states[i];

        if (entry.used && entry.test_enable == depth.depth_test_enable &&
            entry.write_enable == depth.depth_write_enable &&
            entry.func == depth.depth_func &&
            entry.stencil_enable == depth.stencil_enable &&
            entry.stencil_func == depth.stencil_func &&
            entry.stencil_read_mask == depth.stencil_read_mask &&
            entry.stencil_write_mask == depth.stencil_write_mask &&
            entry.stencil_fail == depth.stencil_fail &&
            entry.stencil_zfail == depth.stencil_zfail &&
            entry.stencil_pass == depth.stencil_pass) {
            return entry.state;
        }
    }

    D3D11_DEPTH_STENCIL_DESC desc{};
    desc.DepthEnable = depth.depth_test_enable ? TRUE : FALSE;
    desc.DepthWriteMask = depth.depth_write_enable
        ? D3D11_DEPTH_WRITE_MASK_ALL
        : D3D11_DEPTH_WRITE_MASK_ZERO;
    desc.DepthFunc = hostCompareFunc(depth.depth_func);
    desc.StencilEnable = depth.stencil_enable ? TRUE : FALSE;
    desc.StencilReadMask = static_cast<UINT8>(depth.stencil_read_mask);
    desc.StencilWriteMask = static_cast<UINT8>(depth.stencil_write_mask);
    desc.FrontFace.StencilFunc = hostCompareFunc(depth.stencil_func);
    desc.FrontFace.StencilFailOp = hostStencilOp(depth.stencil_fail);
    desc.FrontFace.StencilDepthFailOp = hostStencilOp(depth.stencil_zfail);
    desc.FrontFace.StencilPassOp = hostStencilOp(depth.stencil_pass);
    desc.BackFace = desc.FrontFace;

    ID3D11DepthStencilState *state = nullptr;
    if (FAILED(presenter->device->CreateDepthStencilState(&desc, &state))) {
        return nullptr;
    }

    // ponytail: FIFO eviction; track recent use if state creation churn is costly.
    DepthStateEntry &entry =
        presenter->depth_states[presenter->next_depth_state_slot];
    releaseCom(entry.state);
    presenter->next_depth_state_slot =
        (presenter->next_depth_state_slot + 1u) % kDepthStateSlots;
    if (presenter->depth_state_count < kDepthStateSlots) {
        ++presenter->depth_state_count;
    }
    entry.used = true;
    entry.test_enable = depth.depth_test_enable;
    entry.write_enable = depth.depth_write_enable;
    entry.func = depth.depth_func;
    entry.stencil_enable = depth.stencil_enable;
    entry.stencil_func = depth.stencil_func;
    entry.stencil_read_mask = depth.stencil_read_mask;
    entry.stencil_write_mask = depth.stencil_write_mask;
    entry.stencil_fail = depth.stencil_fail;
    entry.stencil_zfail = depth.stencil_zfail;
    entry.stencil_pass = depth.stencil_pass;
    entry.state = state;
    static unsigned depth_state_lines;
    if (depth_state_lines < kDepthStateSlots) {
        ++depth_state_lines;
        std::fprintf(
            stderr,
            "recomp d3d presenter: depth state test=%d write=%d func=%d stencil=%d\n",
            depth.depth_test_enable ? 1 : 0,
            depth.depth_write_enable ? 1 : 0,
            static_cast<int>(depth.depth_func),
            depth.stencil_enable ? 1 : 0);
    }
    return state;
}

D3D11_BLEND hostBlendFactor(RecompD3dBlendFactor factor, bool alpha_channel)
{
    switch (factor) {
    case RECOMP_D3D_BLEND_ZERO:
        return D3D11_BLEND_ZERO;
    case RECOMP_D3D_BLEND_CONSTANT_COLOR:
    case RECOMP_D3D_BLEND_CONSTANT_ALPHA:
        return D3D11_BLEND_BLEND_FACTOR;
    case RECOMP_D3D_BLEND_INV_CONSTANT_COLOR:
    case RECOMP_D3D_BLEND_INV_CONSTANT_ALPHA:
        return D3D11_BLEND_INV_BLEND_FACTOR;
    case RECOMP_D3D_BLEND_SRC_COLOR:
        /* The alpha blend equation may only name alpha operands. */
        return alpha_channel ? D3D11_BLEND_SRC_ALPHA : D3D11_BLEND_SRC_COLOR;
    case RECOMP_D3D_BLEND_INV_SRC_COLOR:
        return alpha_channel ? D3D11_BLEND_INV_SRC_ALPHA
                             : D3D11_BLEND_INV_SRC_COLOR;
    case RECOMP_D3D_BLEND_SRC_ALPHA:
        return D3D11_BLEND_SRC_ALPHA;
    case RECOMP_D3D_BLEND_INV_SRC_ALPHA:
        return D3D11_BLEND_INV_SRC_ALPHA;
    case RECOMP_D3D_BLEND_DST_ALPHA:
        return D3D11_BLEND_DEST_ALPHA;
    case RECOMP_D3D_BLEND_INV_DST_ALPHA:
        return D3D11_BLEND_INV_DEST_ALPHA;
    case RECOMP_D3D_BLEND_DST_COLOR:
        return alpha_channel ? D3D11_BLEND_DEST_ALPHA : D3D11_BLEND_DEST_COLOR;
    case RECOMP_D3D_BLEND_INV_DST_COLOR:
        return alpha_channel ? D3D11_BLEND_INV_DEST_ALPHA
                             : D3D11_BLEND_INV_DEST_COLOR;
    case RECOMP_D3D_BLEND_SRC_ALPHA_SATURATE:
        return D3D11_BLEND_SRC_ALPHA_SAT;
    case RECOMP_D3D_BLEND_ONE:
    default:
        return D3D11_BLEND_ONE;
    }
}

D3D11_BLEND_OP hostBlendOp(RecompD3dBlendOp op)
{
    switch (op) {
    case RECOMP_D3D_BLEND_OP_MIN:
        return D3D11_BLEND_OP_MIN;
    case RECOMP_D3D_BLEND_OP_MAX:
        return D3D11_BLEND_OP_MAX;
    case RECOMP_D3D_BLEND_OP_SUBTRACT:
        return D3D11_BLEND_OP_SUBTRACT;
    case RECOMP_D3D_BLEND_OP_REVERSE_SUBTRACT:
        return D3D11_BLEND_OP_REV_SUBTRACT;
    case RECOMP_D3D_BLEND_OP_ADD:
    default:
        return D3D11_BLEND_OP_ADD;
    }
}

/* Xbox block-compressed formats map straight onto the host equivalents, and
   both store 4x4 blocks in the same order, so the guest bytes upload as-is.
   The uncompressed formats need unswizzling first. */
DXGI_FORMAT hostTextureFormat(uint32_t format_byte)
{
    switch (format_byte) {
    case RECOMP_D3D_TEXTURE_FORMAT_DXT1:
        return DXGI_FORMAT_BC1_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_DXT3:
        return DXGI_FORMAT_BC2_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_DXT5:
        return DXGI_FORMAT_BC3_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8:
    case RECOMP_D3D_TEXTURE_FORMAT_P8:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case RECOMP_D3D_TEXTURE_FORMAT_A8:
        return DXGI_FORMAT_A8_UNORM;
    case 0x28u:
        /* V8U8 (G8B8): U in the low byte, V in the high byte, read signed.
           shortcut: SNORM scales by 1/127 and clamps -128 to -1; NV2A's signed
           scale is unverified, so check bump offsets against a capture. */
        return DXGI_FORMAT_R8G8_SNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

bool isSwizzledTextureFormat(uint32_t format_byte)
{
    return format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8 ||
        format_byte == RECOMP_D3D_TEXTURE_FORMAT_A8 || format_byte == 0x28u;
}

/* Draw-time tally of the formats a draw actually sampled, keyed by format
   byte, plus how many draws wanted a texture and got none. */
struct DrawTextureTally {
    uint32_t textured[256];
    uint32_t rejected[256];
    uint32_t untextured;
};

DrawTextureTally draw_texture_tally;

void recompD3dPresenterCountDrawTexture(
    const RecompD3dPresenterDrawCommand &draw,
    bool sampled)
{
    if (!draw.has_texture) {
        ++draw_texture_tally.untextured;
        return;
    }
    if (sampled) {
        ++draw_texture_tally.textured[draw.texture.format_byte & 0xffu];
    } else {
        ++draw_texture_tally.rejected[draw.texture.format_byte & 0xffu];
    }
}

/* Opt-in, one pair of water input readbacks after the draw-capture trigger. */
void dumpProgramTexture(RecompD3dPresenter *presenter,
    ID3D11ShaderResourceView *view, unsigned index)
{
    static const char *prefix = std::getenv("RECOMP_D3D_PROGRAM_TEXTURE_DUMP");
    static const char *trigger = std::getenv("RECOMP_D3D_DRAW_CAPTURE_TRIGGER");
    static unsigned captured = 0;
    const unsigned bit = 1u << index;
    if (!prefix || !trigger || (captured & bit) ||
        GetFileAttributesA(trigger) == INVALID_FILE_ATTRIBUTES || !view) return;
    captured |= bit;
    ID3D11Resource *resource = nullptr;
    ID3D11Texture2D *texture = nullptr, *staging = nullptr;
    view->GetResource(&resource);
    HRESULT result = resource->QueryInterface(__uuidof(ID3D11Texture2D),
        reinterpret_cast<void **>(&texture));
    releaseCom(resource);
    if (FAILED(result)) return;
    D3D11_TEXTURE2D_DESC desc{};
    texture->GetDesc(&desc);
    if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
        desc.Width <= 720 && desc.Height <= 512 && desc.MipLevels == 1) {
        desc.Usage = D3D11_USAGE_STAGING;
        desc.BindFlags = 0;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        desc.MiscFlags = 0;
        result = presenter->device->CreateTexture2D(&desc, nullptr, &staging);
        if (SUCCEEDED(result)) {
            presenter->context->CopyResource(staging, texture);
            D3D11_MAPPED_SUBRESOURCE mapped{};
            result = presenter->context->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
            if (SUCCEEDED(result)) {
                char path[1024];
                std::snprintf(path, sizeof path, "%s.%u.%ux%u.bgra", prefix,
                    index, desc.Width, desc.Height);
                if (FILE *file = std::fopen(path, "wb")) {
                    for (unsigned y = 0; y < desc.Height; ++y)
                        std::fwrite(static_cast<const unsigned char *>(mapped.pData) +
                            size_t(y) * mapped.RowPitch, 4, desc.Width, file);
                    std::fclose(file);
                    std::fprintf(stderr, "recomp program input: %s present=%u\n",
                        path, presenter->present_count);
                }
                presenter->context->Unmap(staging, 0);
            }
        }
    }
    releaseCom(staging);
    releaseCom(texture);
}

void copyGuestBuffer(RecompD3dPresenter *presenter, ID3D11Resource *target)
{
    ID3D11Resource *source = nullptr;
    presenter->render_target_view->GetResource(&source);
    if (presenter->msaa > 1u) presenter->context->ResolveSubresource(
        target, 0u, source, 0u, DXGI_FORMAT_B8G8R8A8_UNORM);
    else presenter->context->CopySubresourceRegion(target, 0u, 0u, 0u, 0u, source, 0u, nullptr);
    releaseCom(source);
}

ID3D11ShaderResourceView *lookupBackBufferTexture(
    RecompD3dPresenter *presenter,
    const RecompD3dTextureDesc &desc,
    bool previous_frame = false)
{
    /* 3D scenes use a horizontally supersampled guest back buffer (1440x480
       for 720x480 output). The host keeps one resolved buffer, and linear
       UVs are normalised by the guest size, so whole multiples map onto it. */
    if (desc.format_byte != 0x12u || !desc.linear || desc.depth ||
        desc.width == 0u || desc.height == 0u ||
        desc.width % presenter->config.width != 0u ||
        desc.height % presenter->config.height != 0u ||
        presenter->render_target_view == nullptr) return nullptr;

    ID3D11Texture2D *&copy = previous_frame ? presenter->previous_frame : presenter->back_buffer_copy;
    ID3D11ShaderResourceView *&sample =
        previous_frame ? presenter->previous_frame_sample : presenter->back_buffer_sample;
    /* An upscaled copy keeps mips so a guest downsample (the 256x256
       depth-of-field source) averages its footprint like the Xbox did. */
    const bool mips = presenter->scale != 1.0f;
    const bool created = copy == nullptr;
    if (created) {
        D3D11_TEXTURE2D_DESC texture_desc{};
        texture_desc.Width = mainWidth(presenter);
        texture_desc.Height = mainHeight(presenter);
        texture_desc.MipLevels = mips ? 0u : 1u;
        texture_desc.ArraySize = 1u;
        texture_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        texture_desc.SampleDesc.Count = 1u;
        texture_desc.Usage = D3D11_USAGE_DEFAULT;
        texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE |
            (mips ? D3D11_BIND_RENDER_TARGET : 0u);
        texture_desc.MiscFlags = mips ? D3D11_RESOURCE_MISC_GENERATE_MIPS : 0u;
        HRESULT result = presenter->device->CreateTexture2D(
            &texture_desc, nullptr, &copy);
        if (SUCCEEDED(result)) {
            result = presenter->device->CreateShaderResourceView(copy, nullptr, &sample);
        }
        if (FAILED(result)) {
            releaseCom(sample);
            releaseCom(copy);
            return nullptr;
        }
    }
    /* Present refreshes the previous frame; until the first one, use this frame. */
    if (previous_frame && !created) return sample;
    /* Sampling observes the current render buffer at this draw, even if the
       preceding draw sampled an older copy. Keep the copy outside the FIFO. */
    ID3D11ShaderResourceView *none = nullptr;
    presenter->context->PSSetShaderResources(0u, 1u, &none);
    copyGuestBuffer(presenter, copy);
    /* Every view exposes the chain; refresh it with each new snapshot. */
    if (mips) presenter->context->GenerateMips(sample);
    return sample;
}

/* Xbox D3DTADDRESS WRAP..BORDER (1..4) share D3D11's values and CLAMPTOEDGE
   clamps. The casino Zack sprite draws V 0..2 with CLAMP; wrap shows it twice. */
ID3D11SamplerState *lookupDrawSampler(RecompD3dPresenter *presenter,
    uint32_t address_u, uint32_t address_v, bool point_min_filter, bool point_mag_filter,
    bool point_mip_filter, float bias, uint32_t address_w = 1u)
{
    const auto host = [](uint32_t mode) {
        return mode == 5u ? D3D11_TEXTURE_ADDRESS_CLAMP : mode >= 1u && mode <= 4u
            ? static_cast<D3D11_TEXTURE_ADDRESS_MODE>(mode) : D3D11_TEXTURE_ADDRESS_WRAP;
    };
    if (presenter->draw_sampler == nullptr) return nullptr;
    const D3D11_TEXTURE_ADDRESS_MODE u = host(address_u), v = host(address_v), w = host(address_w);
    if (u == D3D11_TEXTURE_ADDRESS_WRAP && v == D3D11_TEXTURE_ADDRESS_WRAP &&
        w == D3D11_TEXTURE_ADDRESS_WRAP && !point_min_filter && !point_mag_filter &&
        !point_mip_filter && bias == 0.0f) return presenter->draw_sampler;
    for (uint32_t i = 0u; i < presenter->sampler_count; ++i) {
        const SamplerEntry &entry = presenter->samplers[i];
        if (entry.u == u && entry.v == v && entry.w == w && entry.point_min_filter == point_min_filter &&
            entry.point_mag_filter == point_mag_filter && entry.point_mip_filter == point_mip_filter &&
            entry.mip_lod_bias == bias) {
            return entry.state;
        }
    }
    D3D11_SAMPLER_DESC desc{};
    presenter->draw_sampler->GetDesc(&desc);
    desc.AddressU = u;
    desc.AddressV = v;
    desc.AddressW = w;
    /* D3D11 filter bits: 0x10 linear min, 0x4 linear mag, 0x1 linear mip; a
       clear bit is point. */
    desc.Filter = static_cast<D3D11_FILTER>((point_min_filter ? 0u : 0x10u) |
        (point_mag_filter ? 0u : 0x4u) | (point_mip_filter ? 0u : 0x1u));
    desc.MipLODBias = bias;
    ID3D11SamplerState *state = nullptr;
    if (FAILED(presenter->device->CreateSamplerState(&desc, &state))) return nullptr;
    SamplerEntry &entry = presenter->samplers[presenter->next_sampler_slot];
    releaseCom(entry.state);
    entry = {u, v, w, point_min_filter, point_mag_filter, point_mip_filter, bias, state};
    presenter->next_sampler_slot = (presenter->next_sampler_slot + 1u) % kSamplerSlots;
    if (presenter->sampler_count < kSamplerSlots) ++presenter->sampler_count;
    return state;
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


/* Swaps in a texture's xBRZ copy once the upscaler has drawn it. The copy keeps
   a mip chain, so art drawn smaller than it stays smooth; its mips are
   generated, so it is a render target too. */
void swapUpscaled(RecompD3dPresenter *presenter, TextureEntry &entry)
{
    std::vector<uint8_t> larger;
    if (!presenter->upscaler.take(entry.upscale_job, larger)) return;
    entry.upscale_job = 0u;
    if (larger.empty()) return;
    D3D11_TEXTURE2D_DESC texture_desc{};
    texture_desc.Width = entry.width * entry.scale;
    texture_desc.Height = entry.height * entry.scale;
    texture_desc.ArraySize = 1u;
    texture_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    texture_desc.SampleDesc.Count = 1u;
    texture_desc.Usage = D3D11_USAGE_DEFAULT;
    texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    texture_desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ID3D11Texture2D *created = nullptr;
    if (FAILED(presenter->device->CreateTexture2D(&texture_desc, nullptr, &created))) return;
    presenter->context->UpdateSubresource(created, 0u, nullptr, larger.data(), texture_desc.Width * 4u, 0u);
    ID3D11ShaderResourceView *view = nullptr;
    const HRESULT view_result = presenter->device->CreateShaderResourceView(created, nullptr, &view);
    releaseCom(created);
    if (FAILED(view_result) || view == nullptr) return;
    presenter->context->GenerateMips(view);
    releaseCom(entry.view);
    entry.view = view;
}

/* 2D draws (pretransformed vertices: menus, fonts, the HUD) may take a copy
   of their texture redrawn larger by texture_upscale.cpp, as the Vulkan
   renderer does; only 32-bit swizzled art qualifies (A8R8G8B8 and P8). */
ID3D11ShaderResourceView *lookupTexture(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterDrawCommand &draw,
    bool two_d = false)
{
    const RecompD3dTextureDesc &desc = draw.texture;
    const bool volume = desc.volume_depth != 0u;
    if (volume && (desc.linear || desc.depth || desc.format_byte != 6u ||
        desc.bits_per_pixel != 32u || desc.mip_levels > 1u ||
        desc.width == 0u || desc.height == 0u ||
        desc.width > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
        desc.height > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
        desc.volume_depth > D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION ||
        static_cast<uint64_t>(desc.width) * desc.height * desc.volume_depth * 4u > draw.texture_byte_count))
        return nullptr;
    // Only the bump pass reads 0x28, with COLORSIGN; its unsigned uses stay unsampled.
    if (desc.format_byte == 0x28u && !draw.bump_env) return nullptr;
    const bool palettized = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_P8;
    const bool linear_bgra = desc.format_byte == 0x12u;
    const bool compressed = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1 ||
        desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT3 || desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT5;
    uint32_t levels = compressed && desc.mip_levels ? desc.mip_levels : 1u;
    if (compressed) {
        const uint32_t span = recomp_d3d_texture_compressed_mip_span(&desc);
        if (span == 0u || span > draw.texture_byte_count ||
            desc.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            desc.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) return nullptr;
    }
    /* Uncompressed levels sit in one guest span, each swizzled on its own. Keep
       them all when that span holds the chain; otherwise sample level 0 alone. */
    if (!compressed && !volume && !linear_bgra && desc.mip_levels > 1u &&
        (palettized || isSwizzledTextureFormat(desc.format_byte))) {
        const uint32_t span = recomp_d3d_texture_uncompressed_mip_span(&desc);
        if (span != 0u && span <= draw.texture_byte_count) levels = desc.mip_levels;
    }

    if (draw.texture_is_backbuffer) {
        ID3D11ShaderResourceView *view =
            lookupBackBufferTexture(presenter, desc, draw.texture_is_front_buffer);
        static bool reported;
        if (view == nullptr && !reported) {
            reported = true;
            std::fprintf(stderr, "recomp d3d: frame-buffer texture %ux%u format=0x%x has no host view;"
                " the draw samples nothing\n", desc.width, desc.height, desc.format_byte);
        }
        return view;
    }

    if (palettized && (draw.palette_bytes == nullptr ||
        draw.palette_byte_count != kPaletteBytes)) {
        return nullptr;
    }

    if (RenderTargetEntry *entry = findRenderTarget(presenter, desc)) {
        // Full-frame effects sample one target many times per frame; resolve after writes only.
        if (entry->multisampled && !entry->resolved) {
            ID3D11Resource *source = nullptr, *resolved = nullptr;
            entry->render_view->GetResource(&source);
            entry->sample_view->GetResource(&resolved);
            presenter->context->ResolveSubresource(resolved, 0u, source, 0u,
                DXGI_FORMAT_B8G8R8A8_UNORM);
            releaseCom(source);
            releaseCom(resolved);
            entry->resolved = true;
        }
        return entry->sample_view;
    }
    if (linear_bgra && (!desc.linear || desc.depth ||
        desc.bits_per_pixel != 32u || desc.width == 0u || desc.height == 0u ||
        desc.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
        desc.pitch < desc.width * 4u || draw.texture_bytes == nullptr ||
        static_cast<uint64_t>(desc.height - 1u) * desc.pitch + desc.width * 4u >
            draw.texture_byte_count)) {
        return nullptr;
    }
    const uint32_t scale = two_d && !volume && !compressed && !linear_bgra && !desc.linear &&
            hostTextureFormat(desc.format_byte) == DXGI_FORMAT_B8G8R8A8_UNORM &&
            desc.width * 4u <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
            desc.height * 4u <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
        ? recomp_texture_upscale_factor(desc.width, desc.height) : 1u;
    const auto cached = presenter->texture_index.equal_range(desc.data);
    const bool fingerprinted = !linear_bgra && draw.texture_bytes != nullptr;
    const uint64_t fingerprint = fingerprinted
        ? textureFingerprint(draw.texture_bytes, draw.texture_byte_count) : 0u;
    for (auto it = cached.first; it != cached.second; ++it) {
        TextureEntry &entry = presenter->textures[it->second];

        if (entry.format_byte == desc.format_byte &&
            entry.width == desc.width && entry.height == desc.height && entry.volume_depth == desc.volume_depth &&
            entry.mip_levels == levels && entry.scale == scale &&
            (!palettized || std::memcmp(entry.palette, draw.palette_bytes, kPaletteBytes) == 0)) {
            if (fingerprinted && entry.fingerprint != fingerprint) {
                static unsigned reported;
                if (reported < 32u) {
                    ++reported;
                    std::fprintf(stderr, "recomp d3d presenter: texels changed data=0x%08X "
                        "fmt=0x%02X size=%ux%u\n", desc.data, desc.format_byte, desc.width, desc.height);
                }
                unindexTexture(presenter, it->second);
                releaseCom(entry.view);
                entry.used = false;
                break;
            }
            if (linear_bgra) {
                ID3D11Resource *resource = nullptr;
                entry.view->GetResource(&resource);
                presenter->context->UpdateSubresource(
                    resource, 0u, nullptr, draw.texture_bytes, desc.pitch, 0u);
                releaseCom(resource);
            }
            if (entry.upscale_job != 0u) swapUpscaled(presenter, entry);
            return entry.view;
        }
    }
    const DXGI_FORMAT format = linear_bgra
        ? DXGI_FORMAT_B8G8R8A8_UNORM : hostTextureFormat(desc.format_byte);
    struct CreateTimer {
        RecompD3dPresenter *presenter;
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~CreateTimer()
        {
            presenter->texture_create_ms += std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - start).count();
            ++presenter->textures_created;
        }
    } create_timer{presenter};
    if (format == DXGI_FORMAT_UNKNOWN || draw.texture_bytes == nullptr ||
        draw.texture_byte_count == 0u || (desc.linear && !linear_bgra)) {
        return nullptr;
    }

    /* The key is only worth hashing when a pack can change the result. */
    uint64_t pack_key = 0u;
    if ((recomp_texture_pack_replacing() || recomp_texture_pack_dumping()) &&
        !volume && !desc.linear && !desc.depth &&
        !desc.render_target && (!palettized || draw.palette_bytes != nullptr)) {
        const uint32_t level0 =
            recomp_texture_pack_level0_bytes(desc.format_byte, desc.width, desc.height);
        if (level0 != 0u && level0 <= draw.texture_byte_count)
            pack_key = recomp_texture_pack_key(desc.format_byte, desc.width, desc.height,
                draw.texture_bytes, level0, palettized ? draw.palette_bytes : nullptr);
    }

    uint64_t upscale_job = 0u;
    bool upscale_inline = false;
    const auto storeTexture = [&](ID3D11ShaderResourceView *view) -> ID3D11ShaderResourceView * {
        // ponytail: FIFO eviction; track recent use if upload churn is costly.
        const uint32_t slot = presenter->next_texture_slot;
        TextureEntry &entry = presenter->textures[slot];
        if (entry.used) unindexTexture(presenter, slot);
        releaseCom(entry.view);
        presenter->next_texture_slot =
            (presenter->next_texture_slot + 1u) % kTextureSlots;
        if (presenter->texture_count < kTextureSlots) {
            ++presenter->texture_count;
        }
        entry.used = true;
        entry.data = desc.data;
        entry.format_byte = desc.format_byte;
        entry.width = desc.width;
        entry.height = desc.height;
        entry.volume_depth = desc.volume_depth;
        entry.mip_levels = levels;
        if (palettized) std::memcpy(entry.palette, draw.palette_bytes, kPaletteBytes);
        entry.fingerprint = fingerprint;
        entry.scale = scale;
        entry.upscale_job = upscale_job;
        entry.view = view;
        try {
            presenter->texture_index.emplace(desc.data, slot);
        } catch (const std::bad_alloc &) {
            presenter->upscaler.cancel(entry.upscale_job);
            entry.upscale_job = 0u;
            releaseCom(entry.view);
            entry.used = false;
            return nullptr;
        }
        // Without an upscaler thread the copy is already done; a queued one waits for a later draw.
        if (upscale_inline && entry.upscale_job != 0u) swapUpscaled(presenter, entry);
        return entry.view;
    };

    /* A replacement image wins over the guest copy and over xBRZ. A PNG gets
       a generated host mip chain; a DDS keeps the levels it carries. */
    if (pack_key != 0u) {
        RecompTexturePackImage replacement;
        if (recomp_texture_pack_find(pack_key, replacement) && !replacement.levels.empty() &&
            replacement.width != 0u && replacement.height != 0u) {
            DXGI_FORMAT replacement_format = DXGI_FORMAT_UNKNOWN;
            switch (replacement.format) {
            case RECOMP_TEXTURE_PACK_BGRA8: replacement_format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
            case RECOMP_TEXTURE_PACK_BC1: replacement_format = DXGI_FORMAT_BC1_UNORM; break;
            case RECOMP_TEXTURE_PACK_BC2: replacement_format = DXGI_FORMAT_BC2_UNORM; break;
            case RECOMP_TEXTURE_PACK_BC3: replacement_format = DXGI_FORMAT_BC3_UNORM; break;
            }
            if (replacement_format != DXGI_FORMAT_UNKNOWN &&
                replacement.width <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
                replacement.height <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
                D3D11_TEXTURE2D_DESC pack_desc{};
                pack_desc.Width = replacement.width;
                pack_desc.Height = replacement.height;
                pack_desc.MipLevels = static_cast<UINT>(replacement.levels.size());
                pack_desc.ArraySize = 1u;
                pack_desc.Format = replacement_format;
                pack_desc.SampleDesc.Count = 1u;
                pack_desc.Usage = D3D11_USAGE_IMMUTABLE;
                pack_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                std::vector<D3D11_SUBRESOURCE_DATA> pack_data(replacement.levels.size());
                for (size_t i = 0u; i < replacement.levels.size(); ++i) {
                    pack_data[i].pSysMem = replacement.levels[i].bytes.data();
                    pack_data[i].SysMemPitch = replacement.levels[i].pitch;
                }
                const bool generated = replacement.generate_mips;
                if (generated) {
                    pack_desc.MipLevels = 0u;
                    pack_desc.Usage = D3D11_USAGE_DEFAULT;
                    pack_desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
                    pack_desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
                }
                ID3D11Texture2D *created = nullptr;
                if (SUCCEEDED(presenter->device->CreateTexture2D(&pack_desc,
                        generated ? nullptr : pack_data.data(), &created))) {
                    if (generated) presenter->context->UpdateSubresource(created, 0u, nullptr,
                        replacement.levels[0].bytes.data(), replacement.levels[0].pitch, 0u);
                    ID3D11ShaderResourceView *pack_view = nullptr;
                    const HRESULT view_result =
                        presenter->device->CreateShaderResourceView(created, nullptr, &pack_view);
                    releaseCom(created);
                    if (SUCCEEDED(view_result) && pack_view != nullptr) {
                        if (generated) presenter->context->GenerateMips(pack_view);
                        return storeTexture(pack_view);
                    }
                    releaseCom(pack_view);
                }
            }
            recomp_texture_pack_reject(pack_key);
        }
    }

    if (pack_key != 0u && recomp_texture_pack_dumping())
        recomp_texture_pack_dump(pack_key, desc.format_byte, desc.width, desc.height, levels,
            draw.texture_bytes, draw.texture_byte_count, palettized ? draw.palette_bytes : nullptr);

    D3D11_TEXTURE2D_DESC texture_desc{};
    texture_desc.Width = desc.width;
    texture_desc.Height = desc.height;
    texture_desc.MipLevels = levels;
    texture_desc.ArraySize = 1u;
    texture_desc.Format = format;
    texture_desc.SampleDesc.Count = 1u;
    texture_desc.Usage = linear_bgra ? D3D11_USAGE_DEFAULT : D3D11_USAGE_IMMUTABLE;
    texture_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    std::vector<D3D11_SUBRESOURCE_DATA> subresources(levels);
    D3D11_SUBRESOURCE_DATA &initial = subresources[0];
    std::vector<uint8_t> unswizzled;

    if (volume) {
        unswizzled.resize(static_cast<size_t>(desc.width) * desc.height * desc.volume_depth * 4u);
        if (!recomp_d3d_texture_unswizzle_volume(static_cast<const uint8_t *>(draw.texture_bytes),
            unswizzled.data(), desc.width, desc.height, desc.volume_depth, 4u)) return nullptr;
        /* RGBA8 is supported for native 3D textures; guest words are BGRA. */
        for (size_t i = 0u; i < unswizzled.size(); i += 4u) std::swap(unswizzled[i], unswizzled[i + 2u]);
        initial.pSysMem = unswizzled.data();
        initial.SysMemPitch = desc.width * 4u;
        initial.SysMemSlicePitch = desc.width * desc.height * 4u;
    } else if (linear_bgra) {
        initial.pSysMem = draw.texture_bytes;
        initial.SysMemPitch = desc.pitch;
    } else if (palettized || isSwizzledTextureFormat(desc.format_byte)) {
        /* One host slice per guest level, decoded from that level's own swizzled
           surface: P8 expands through the palette and A8 stays single-channel. */
        const uint32_t guest_texel = palettized ? 1u : desc.bits_per_pixel / 8u;
        const uint32_t host_texel = palettized ? 4u : guest_texel;
        if (desc.width == 0u || desc.height == 0u || guest_texel == 0u ||
            desc.width > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            desc.height > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
            return nullptr;
        }
        uint64_t total = 0u;
        for (uint32_t level = 0u; level < levels; ++level) {
            RecompD3dTextureLevel guest{};
            if (!recomp_d3d_texture_uncompressed_level(&desc, level, &guest) ||
                static_cast<uint64_t>(guest.offset) + guest.bytes > draw.texture_byte_count) {
                return nullptr;
            }
            total += static_cast<uint64_t>(guest.width) * guest.height * host_texel;
        }
        unswizzled.resize(static_cast<size_t>(total));
        size_t at = 0u;
        for (uint32_t level = 0u; level < levels; ++level) {
            RecompD3dTextureLevel guest{};
            if (!recomp_d3d_texture_uncompressed_level(&desc, level, &guest)) return nullptr;
            const auto *source = static_cast<const uint8_t *>(draw.texture_bytes) + guest.offset;
            uint8_t *destination = unswizzled.data() + at;
            const size_t texels = static_cast<size_t>(guest.width) * guest.height;
            if (palettized) {
                std::vector<uint8_t> indices(texels);
                if (!recomp_d3d_texture_unswizzle(source, indices.data(), guest.width, guest.height, 1u)) {
                    return nullptr;
                }
                const auto *palette = static_cast<const uint8_t *>(draw.palette_bytes);
                for (size_t i = 0u; i < texels; ++i) {
                    /* Little-endian ARGB palette words are already BGRA bytes. */
                    std::memcpy(destination + i * 4u, palette + indices[i] * 4u, 4u);
                }
            } else if (!recomp_d3d_texture_unswizzle(source, destination, guest.width, guest.height,
                           guest_texel)) {
                return nullptr;
            }
            subresources[level].pSysMem = destination;
            subresources[level].SysMemPitch = guest.width * host_texel;
            at += texels * host_texel;
        }
    } else {
        const uint32_t block_bytes = desc.format_byte == RECOMP_D3D_TEXTURE_FORMAT_DXT1 ? 8u : 16u;
        uint32_t width = desc.width, height = desc.height, offset = 0u;
        for (uint32_t level = 0; level < levels; ++level) {
            subresources[level].pSysMem = static_cast<const uint8_t *>(draw.texture_bytes) + offset;
            subresources[level].SysMemPitch = ((width + 3u) / 4u) * block_bytes;
            offset += subresources[level].SysMemPitch * ((height + 3u) / 4u);
            width = width > 1u ? width / 2u : 1u;
            height = height > 1u ? height / 2u : 1u;
        }
    }

    /* The 2D art's larger copy is drawn on the upscaler's thread; this plain
       texture stands in for it until swapUpscaled. */
    const bool larger = scale > 1u && !volume && initial.pSysMem == unswizzled.data() &&
        unswizzled.size() == static_cast<size_t>(desc.width) * desc.height * 4u;
    ID3D11Resource *texture = nullptr;
    if (volume) {
        D3D11_TEXTURE3D_DESC volume_desc{};
        volume_desc.Width = desc.width;
        volume_desc.Height = desc.height;
        volume_desc.Depth = desc.volume_depth;
        volume_desc.MipLevels = 1u;
        volume_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        volume_desc.Usage = D3D11_USAGE_IMMUTABLE;
        volume_desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ID3D11Texture3D *created = nullptr;
        if (FAILED(presenter->device->CreateTexture3D(&volume_desc, &initial, &created))) return nullptr;
        texture = created;
    } else {
        ID3D11Texture2D *created = nullptr;
        if (FAILED(presenter->device->CreateTexture2D(&texture_desc, subresources.data(), &created))) return nullptr;
        texture = created;
    }

    ID3D11ShaderResourceView *view = nullptr;
    const HRESULT view_result =
        presenter->device->CreateShaderResourceView(texture, nullptr, &view);
    releaseCom(texture);
    if (FAILED(view_result)) {
        return nullptr;
    }
    if (larger) upscale_job = presenter->upscaler.submit(std::move(unswizzled), desc.width, desc.height, scale, &upscale_inline);

    return storeTexture(view);
}

ID3D11BlendState *lookupBlendState(
    RecompD3dPresenter *presenter,
    const RecompD3dBlendState &blend)
{
    for (uint32_t i = 0u; i < presenter->blend_state_count; ++i) {
        BlendStateEntry &entry = presenter->blend_states[i];

        if (entry.used && entry.enable == blend.blend_enable &&
            entry.src == blend.src_factor && entry.dst == blend.dst_factor &&
            entry.op == blend.op &&
            entry.color_write_mask == blend.color_write_mask) {
            return entry.state;
        }
    }

    D3D11_BLEND_DESC desc{};
    D3D11_RENDER_TARGET_BLEND_DESC &target = desc.RenderTarget[0];
    target.BlendEnable = blend.blend_enable ? TRUE : FALSE;
    target.SrcBlend = hostBlendFactor(blend.src_factor, false);
    target.DestBlend = hostBlendFactor(blend.dst_factor, false);
    target.BlendOp = hostBlendOp(blend.op);
    target.SrcBlendAlpha = hostBlendFactor(blend.src_factor, true);
    target.DestBlendAlpha = hostBlendFactor(blend.dst_factor, true);
    target.BlendOpAlpha = hostBlendOp(blend.op);
    target.RenderTargetWriteMask = blend.color_write_mask;

    ID3D11BlendState *state = nullptr;
    if (FAILED(presenter->device->CreateBlendState(&desc, &state))) {
        return nullptr;
    }

    // ponytail: FIFO eviction; track recent use if state creation churn is costly.
    BlendStateEntry &entry =
        presenter->blend_states[presenter->next_blend_state_slot];
    releaseCom(entry.state);
    presenter->next_blend_state_slot =
        (presenter->next_blend_state_slot + 1u) % kBlendStateSlots;
    if (presenter->blend_state_count < kBlendStateSlots) {
        ++presenter->blend_state_count;
    }
    entry.used = true;
    entry.enable = blend.blend_enable;
    entry.src = blend.src_factor;
    entry.dst = blend.dst_factor;
    entry.op = blend.op;
    entry.color_write_mask = blend.color_write_mask;
    entry.state = state;
    static unsigned blend_state_lines;
    if (blend_state_lines < kBlendStateSlots) {
        ++blend_state_lines;
        std::fprintf(
            stderr,
            "recomp d3d presenter: blend state enable=%d src=%d dst=%d op=%d mask=0x%02X\n",
            blend.blend_enable ? 1 : 0,
            static_cast<int>(blend.src_factor),
            static_cast<int>(blend.dst_factor),
            static_cast<int>(blend.op),
            static_cast<unsigned>(blend.color_write_mask));
    }
    return state;
}

ID3D11RasterizerState *lookupRasterState(
    RecompD3dPresenter *presenter, RecompD3dCullMode cull, int32_t bias, float slope)
{
    for (uint32_t i = 0; i < presenter->raster_state_count; ++i) {
        const auto &entry = presenter->raster_states[i];
        if (entry.cull == cull && entry.bias == bias && entry.slope == slope) return entry.state;
    }
    D3D11_RASTERIZER_DESC desc{};
    desc.FillMode = D3D11_FILL_SOLID;
    desc.CullMode = cull == RECOMP_D3D_CULL_NONE ? D3D11_CULL_NONE : D3D11_CULL_BACK;
    desc.FrontCounterClockwise = cull == RECOMP_D3D_CULL_CLOCKWISE;
    desc.DepthClipEnable = TRUE;
    desc.ScissorEnable = TRUE;
    desc.DepthBias = bias;
    desc.SlopeScaledDepthBias = slope;
    ID3D11RasterizerState *state = nullptr;
    if (FAILED(presenter->device->CreateRasterizerState(&desc, &state))) return nullptr;
    auto &entry = presenter->raster_states[presenter->next_raster_state_slot];
    releaseCom(entry.state);
    entry = {cull, bias, slope, state};
    presenter->next_raster_state_slot = (presenter->next_raster_state_slot + 1u) % kRasterStateSlots;
    if (presenter->raster_state_count < kRasterStateSlots) ++presenter->raster_state_count;
    return state;
}

RecompD3dPresenterError submitDraw(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterDrawCommand &draw, bool coverage_only = false)
{
    const bool screen_offset = draw.screen_space_offset[0] != 0.0f || draw.screen_space_offset[1] != 0.0f;
    const bool geometry_line = recomp_d3d_draw_geometry_line(draw);
    // shortcut: programmable offsets are unsupported, add their viewport contract when needed.
    if (draw.vertex_bytes == nullptr || draw.index_bytes == nullptr ||
        (draw.texture_factor_color_scale != 0u && draw.texture_factor_color_scale != 2u &&
         draw.texture_factor_color_scale != 4u) ||
        draw.vertex_stride == 0u || draw.vertex_count == 0u ||
        draw.index_count == 0u || !std::isfinite(draw.line_width) || draw.line_width < 0.0f ||
        (geometry_line && (draw.fvf != 0x42u || draw.program_count || draw.primitive_type != 2u ||
            draw.has_texture || draw.directional.enabled)) ||
        static_cast<unsigned>(draw.cull_mode) > RECOMP_D3D_CULL_COUNTER_CLOCKWISE ||
        !std::isfinite(draw.slope_scaled_depth_bias) ||
        !std::isfinite(draw.screen_space_offset[0]) || !std::isfinite(draw.screen_space_offset[1]) ||
        (screen_offset && draw.program_count) ||
        !std::isfinite(draw.mip_lod_bias) ||
        draw.mip_lod_bias < D3D11_MIP_LOD_BIAS_MIN ||
        draw.mip_lod_bias > D3D11_MIP_LOD_BIAS_MAX ||
        !std::isfinite(draw.reflection_mip_lod_bias) ||
        draw.reflection_mip_lod_bias < D3D11_MIP_LOD_BIAS_MIN ||
        draw.reflection_mip_lod_bias > D3D11_MIP_LOD_BIAS_MAX) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    const bool sub_viewport = draw.has_transform && !draw.program_count && draw.viewport[2] > 0.0f;

    RecompD3dVertexLayout layout;
    if (!recomp_d3d_fvf_layout(draw.fvf, &layout) ||
        layout.stride > draw.vertex_stride ||
        (!layout.pretransformed && !draw.has_transform && !draw.program_count) ||
        (draw.blend_weight_count != 0u &&
         layout.blend_weight_count != draw.blend_weight_count)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }

    // Before the layer this draw starts, so ambient occlusion cannot touch it.
    // A coverage probe writes nothing and runs inside an occlusion query.
    if (!coverage_only) aoDrawBoundary(presenter, draw, layout);

    D3D11_PRIMITIVE_TOPOLOGY topology;
    switch (draw.primitive_type) {
    case 2u:
        if (draw.index_count < 2u || draw.index_count % 2u != 0u)
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        topology = D3D11_PRIMITIVE_TOPOLOGY_LINELIST;
        break;
    case 5u:
        topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        break;
    case 6u:
        topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        break;
    default:
        /* D3D11 has no triangle fan. Fans are converted to a list by the
           caller-side index expansion below. */
        topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        break;
    }

    if (!ensureSharedDrawState(presenter)) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }

    const DrawPipeline *pipeline = lookupDrawPipeline(presenter, draw.fvf, &draw, coverage_only);
    if (pipeline == nullptr) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }

    ID3D11RenderTargetView *color_view;
    ID3D11DepthStencilView *depth_view;
    const RecompD3dPresenterError target_result =
        bindTarget(presenter, draw.target, color_view, depth_view);
    if (target_result != RECOMP_D3D_PRESENTER_OK) {
        return target_result;
    }
    D3D11_RECT scissor = {0, 0, 32767, 32767};
    if (draw.has_scissor) {
        if (draw.scissor[0] < 0 || draw.scissor[1] < 0 ||
            draw.scissor[2] < draw.scissor[0] || draw.scissor[3] < draw.scissor[1])
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        LONG *edges[] = {&scissor.left, &scissor.top, &scissor.right, &scissor.bottom};
        for (unsigned i = 0u; i < 4u; ++i) {
            const double edge = draw.scissor[i] * (i % 2u == 0u ?
                presenter->target_scale_x : presenter->target_scale_y);
            if (!std::isfinite(edge) || edge > D3D11_VIEWPORT_BOUNDS_MAX)
                return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
            *edges[i] = static_cast<LONG>(edge + 0.5);
        }
    }
    if (draw.has_texture) {
        const RenderTargetEntry *sampled = findRenderTarget(presenter, draw.texture);
        if (sampled != nullptr && sampled->render_view == color_view) {
            std::fprintf(stderr,
                "recomp d3d presenter: cannot sample active render target "
                "data=0x%08X\n", draw.texture.data);
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }

    const UINT vertex_size = draw.vertex_stride * draw.vertex_count;
    UINT vertex_offset = 0u;
    if (!uploadRing(presenter, &presenter->draw_vertex_buffer,
            presenter->draw_vertex_capacity, presenter->draw_vertex_used,
            draw.vertex_bytes, vertex_size, D3D11_BIND_VERTEX_BUFFER, vertex_offset)) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }

    /* Triangle fans are expanded into a triangle list here because D3D11
       dropped fan topology; every other supported primitive passes through
       with its indices unchanged. */
    const auto *source_indices =
        static_cast<const uint16_t *>(draw.index_bytes);
    UINT draw_index_count = draw.index_count;
    static uint16_t fan_indices[3u * 4096u];
    const void *upload_indices = draw.index_bytes;

    if (draw.primitive_type == 7u) {
        if (draw.triangle_count > 4096u) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        for (uint32_t i = 0u; i < draw.triangle_count; ++i) {
            fan_indices[i * 3u + 0u] = source_indices[0];
            fan_indices[i * 3u + 1u] = source_indices[i + 1u];
            fan_indices[i * 3u + 2u] = source_indices[i + 2u];
        }
        draw_index_count = draw.triangle_count * 3u;
        upload_indices = fan_indices;
    }

    const UINT index_size = draw_index_count * 2u;
    ID3D11ShaderResourceView *texture_view =
        draw.has_texture ? lookupTexture(presenter, draw, layout.pretransformed) : nullptr;
    /* A second cache lookup can evict the first entry. Keep its view alive
       until the context takes its own reference. */
    const bool has_second_texture = draw.has_alpha_mask || draw.has_reflection ||
        draw.program_alpha_mask || draw.distortion || draw.stage1_alpha_mask || draw.bump_env ||
        draw.projected_stage_count != 0u;
    if (has_second_texture && texture_view != nullptr) texture_view->AddRef();
    const auto release_view = [](ID3D11ShaderResourceView *view) { if (view) view->Release(); };
    std::unique_ptr<ID3D11ShaderResourceView, decltype(release_view)> retained(
        has_second_texture ? texture_view : nullptr, release_view);
    ID3D11ShaderResourceView *mask_view = nullptr;
    if (draw.has_alpha_mask) {
        if (layout.texcoord_count != 2u) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        RecompD3dPresenterDrawCommand mask{};
        mask.texture = draw.alpha_mask;
        mask.texture_bytes = draw.alpha_mask_bytes;
        mask.texture_byte_count = draw.alpha_mask_byte_count;
        mask.palette_bytes = draw.alpha_mask_palette;
        mask.palette_byte_count = draw.alpha_mask_palette_byte_count;
        mask_view = lookupTexture(presenter, mask);
        if (mask_view == nullptr || texture_view == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.has_reflection || draw.program_alpha_mask) {
        if (draw.has_alpha_mask || draw.four_tap_filter || layout.pretransformed ||
            (draw.has_reflection && draw.program_alpha_mask) ||
            (draw.program_alpha_mask && layout.normal_offset == RECOMP_D3D_FVF_ABSENT) ||
            layout.texcoord_count == 0u) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        RecompD3dPresenterDrawCommand reflection{};
        reflection.texture = draw.reflection_texture;
        reflection.texture_bytes = draw.reflection_bytes;
        reflection.texture_byte_count = draw.reflection_byte_count;
        mask_view = lookupTexture(presenter, reflection);
        if (mask_view == nullptr || texture_view == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.distortion) {
        if (draw.has_alpha_mask || draw.has_reflection || draw.program_alpha_mask ||
            draw.four_tap_filter || layout.texcoord_count != 4u) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        RecompD3dPresenterDrawCommand normal{};
        normal.texture = draw.reflection_texture;
        normal.texture_bytes = draw.reflection_bytes;
        normal.texture_byte_count = draw.reflection_byte_count;
        mask_view = lookupTexture(presenter, normal);
        if (mask_view == nullptr || texture_view == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.stage1_alpha_mask) {
        if (draw.has_alpha_mask || draw.has_reflection || draw.program_count || draw.distortion ||
            draw.four_tap_filter || (draw.stage1_kill_only || draw.stage1_mask_transform
                ? layout.texcoord_count == 0u : layout.texcoord_count != 2u))
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        RecompD3dPresenterDrawCommand mask{};
        mask.texture = draw.reflection_texture;
        mask.texture_bytes = draw.reflection_bytes;
        mask.texture_byte_count = draw.reflection_byte_count;
        mask_view = lookupTexture(presenter, mask);
        if (mask_view == nullptr || texture_view == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    std::unique_ptr<ID3D11ShaderResourceView, decltype(release_view)> retained_mask(nullptr, release_view);
    ID3D11ShaderResourceView *bump_view = nullptr;
    if (draw.reflection_stage2) {
        if (!draw.has_reflection || draw.program_count || draw.bump_env || draw.distortion ||
            draw.reflection_premultiplied || draw.reflection_skip_diffuse)
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        if (mask_view != nullptr) mask_view->AddRef();
        retained_mask.reset(mask_view);
        RecompD3dPresenterDrawCommand third{};
        third.texture = draw.reflection_stage2_texture;
        third.texture_bytes = draw.reflection_stage2_bytes;
        third.texture_byte_count = draw.reflection_stage2_byte_count;
        bump_view = lookupTexture(presenter, third);
        if (bump_view == nullptr || mask_view == nullptr || texture_view == nullptr)
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.projected_stage_count != 0u) {
        if (!draw.texgen_projected || draw.projected_stage_count > 3u || texture_view == nullptr ||
            draw.has_alpha_mask || draw.has_reflection || draw.program_count || draw.distortion ||
            draw.stage1_alpha_mask || draw.bump_env || draw.reflection_stage2)
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        bool slots[3]{};
        for (uint32_t i = 0u; i < draw.projected_stage_count; ++i)
            if (draw.projected_slots[i] >= 0 && draw.projected_slots[i] < 3) slots[draw.projected_slots[i]] = true;
        if (slots[1]) {
            RecompD3dPresenterDrawCommand second{};
            second.texture = draw.reflection_texture;
            second.texture_bytes = draw.reflection_bytes;
            second.texture_byte_count = draw.reflection_byte_count;
            mask_view = lookupTexture(presenter, second);
            if (mask_view == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
        if (slots[2]) {
            if (mask_view != nullptr) mask_view->AddRef();
            retained_mask.reset(mask_view);
            RecompD3dPresenterDrawCommand third{};
            third.texture = draw.reflection_stage2_texture;
            third.texture_bytes = draw.reflection_stage2_bytes;
            third.texture_byte_count = draw.reflection_stage2_byte_count;
            bump_view = lookupTexture(presenter, third);
            if (bump_view == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }
    if (draw.bump_env) {
        if (!draw.program_count || draw.has_alpha_mask || draw.has_reflection || draw.program_alpha_mask ||
            draw.distortion || draw.stage1_alpha_mask || draw.four_tap_filter || draw.bright_pass)
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        RecompD3dPresenterDrawCommand mask{};
        mask.texture = draw.reflection_texture;
        mask.texture_bytes = draw.reflection_bytes;
        mask.texture_byte_count = draw.reflection_byte_count;
        mask_view = lookupTexture(presenter, mask);
        if (mask_view != nullptr) mask_view->AddRef();
        retained_mask.reset(mask_view);
        RecompD3dPresenterDrawCommand map{};
        map.bump_env = true;
        map.texture = draw.alpha_mask;
        map.texture_bytes = draw.alpha_mask_bytes;
        map.texture_byte_count = draw.alpha_mask_byte_count;
        bump_view = lookupTexture(presenter, map);
        if (bump_view == nullptr || mask_view == nullptr || texture_view == nullptr)
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.four_tap_filter && (texture_view == nullptr ||
            !std::isfinite(draw.four_tap_scale) || !std::isfinite(draw.four_tap_sum_scale))) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.bright_pass && (texture_view == nullptr || draw.four_tap_filter ||
            draw.has_alpha_mask || draw.has_reflection || draw.program_count ||
            layout.texcoord_count != 1u || draw.texture.width == 0u || draw.texture.height == 0u)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.luminance_tint && (texture_view == nullptr || draw.four_tap_filter || draw.bright_pass ||
            draw.has_alpha_mask || draw.has_reflection || draw.program_count || layout.texcoord_count != 1u)) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    if (draw.program_count) dumpProgramTexture(presenter, texture_view, draw.program_alpha_mask);
    /* Observation only: bind counts say what the guest selected, not what a
       draw actually consumed, and only the latter can explain the frame. */
    if (!coverage_only) recompD3dPresenterCountDrawTexture(draw, texture_view != nullptr);
    float draw_constants[kRecompD3dDrawConstantFloats];
    {
        D3D11_VIEWPORT viewport{};
        UINT count = 1u;
        presenter->context->RSGetViewports(&count, &viewport);
        RecompD3dDrawTargetState target{};
        if (count == 1u) {
            target.viewport[0] = viewport.TopLeftX;
            target.viewport[1] = viewport.TopLeftY;
            target.viewport[2] = viewport.Width;
            target.viewport[3] = viewport.Height;
            target.viewport[4] = viewport.MinDepth;
            target.viewport[5] = viewport.MaxDepth;
        }
        target.scale_x = presenter->target_scale_x;
        target.scale_y = presenter->target_scale_y;
        if (!recomp_d3d_draw_constants(draw, layout, target, texture_view != nullptr,
                pipeline->scaled_depth_bias, draw_constants)) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }
    UINT index_offset = 0u;
    if (!uploadRing(presenter, &presenter->draw_index_buffer,
            presenter->draw_index_capacity, presenter->draw_index_used,
            upload_indices, index_size, D3D11_BIND_INDEX_BUFFER, index_offset) ||
        !bindDrawConstants(presenter, draw_constants)) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }

    const UINT stride = draw.vertex_stride;
    presenter->context->IASetInputLayout(pipeline->input_layout);
    presenter->context->IASetVertexBuffers(
        0u, 1u, &presenter->draw_vertex_buffer, &stride, &vertex_offset);
    presenter->context->IASetIndexBuffer(
        presenter->draw_index_buffer, DXGI_FORMAT_R16_UINT, index_offset);
    presenter->context->IASetPrimitiveTopology(topology);
    presenter->context->VSSetShader(pipeline->vertex_shader, nullptr, 0u);
    presenter->context->GSSetShader(geometry_line ? pipeline->geometry_shader : nullptr, nullptr, 0u);
    presenter->context->PSSetShader(pipeline->pixel_shader, nullptr, 0u);
    const bool volume = draw.texture.volume_depth != 0u;
    ID3D11ShaderResourceView *views[] = {volume ? nullptr : texture_view, mask_view, bump_view,
        volume ? texture_view : nullptr};
    presenter->context->PSSetShaderResources(0u, 4u, views);
    ID3D11SamplerState *sampler =
        draw.four_tap_filter || draw.has_alpha_mask ||
                (draw.program_count && (!draw.address_u || !draw.address_v))
            ? presenter->filter_sampler
            : lookupDrawSampler(presenter, draw.address_u, draw.address_v,
                draw.point_min_filter, draw.point_mag_filter, draw.point_mip_filter,
                draw.mip_lod_bias, volume ? draw.address_w : 1u);
    if (sampler == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    // Bind before the next lookup, which may evict this cache entry.
    presenter->context->PSSetSamplers(0u, 1u, &sampler);
    sampler = draw.program_alpha_mask ? presenter->program_mask_sampler
            : draw.has_reflection || draw.distortion || draw.stage1_alpha_mask || draw.bump_env
                || draw.projected_stage_count != 0u
            ? lookupDrawSampler(presenter, draw.reflection_address_u,
                draw.reflection_address_v, false, false, draw.reflection_point_mip_filter,
                draw.reflection_mip_lod_bias)
            : presenter->filter_sampler;
    if (sampler == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    presenter->context->PSSetSamplers(1u, 1u, &sampler);
    if (draw.bump_env || draw.reflection_stage2 || draw.projected_stage_count != 0u) {
        sampler = draw.reflection_stage2 || draw.projected_stage_count != 0u
            ? lookupDrawSampler(presenter, draw.reflection_stage2_address_u, draw.reflection_stage2_address_v,
                false, false, draw.reflection_stage2_point_mip_filter, draw.reflection_stage2_mip_lod_bias)
            : lookupDrawSampler(presenter, draw.bump_address_u, draw.bump_address_v, false, false, false, 0.0f);
        if (sampler == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        presenter->context->PSSetSamplers(2u, 1u, &sampler);
    }
    ID3D11RasterizerState *raster = lookupRasterState(presenter,
        geometry_line ? RECOMP_D3D_CULL_NONE : draw.cull_mode, draw.depth_bias, pipeline->scaled_depth_bias ? 0.0f : draw.slope_scaled_depth_bias);
    if (raster == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    presenter->context->RSSetState(raster);
    presenter->context->RSSetScissorRects(1u, &scissor);
    ID3D11DepthStencilState *depth_state = lookupDepthState(presenter, draw.depth);
    if (depth_state == nullptr) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    presenter->context->OMSetDepthStencilState(depth_state, draw.depth.stencil_ref);
    {
        const uint32_t color = draw.blend.constant_color;
        const float alpha = ((color >> 24u) & 255u) / 255.0f;
        /* D3D11 has one blend factor, so constant alpha replicates A.
           shortcut: mixing constant color and constant alpha in one draw is
           unsupported; split the factor if a game uses both. */
        const auto alpha_factor = [](RecompD3dBlendFactor factor) {
            return factor == RECOMP_D3D_BLEND_CONSTANT_ALPHA ||
                factor == RECOMP_D3D_BLEND_INV_CONSTANT_ALPHA;
        };
        const bool constant_alpha =
            alpha_factor(draw.blend.src_factor) || alpha_factor(draw.blend.dst_factor);
        const float blend_factor[4] = {
            constant_alpha ? alpha : ((color >> 16u) & 255u) / 255.0f,
            constant_alpha ? alpha : ((color >> 8u) & 255u) / 255.0f,
            constant_alpha ? alpha : (color & 255u) / 255.0f,
            alpha};
        ID3D11BlendState *blend_state = lookupBlendState(presenter, draw.blend);
        if (blend_state == nullptr) {
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }

        presenter->context->OMSetBlendState(
            blend_state,
            blend_factor,
            0xffffffffu);
    }
    /* D3D8 maps clip space onto the viewport and clips there, so a sub-rect
       viewport (the select-screen portrait) must not reach the full target. */
    D3D11_VIEWPORT whole{};
    UINT viewport_count = 1u;
    if (sub_viewport) {
        presenter->context->RSGetViewports(&viewport_count, &whole);
        const D3D11_VIEWPORT guest = {
            draw.viewport[0] * presenter->target_scale_x, draw.viewport[1] * presenter->target_scale_y,
            draw.viewport[2] * presenter->target_scale_x, draw.viewport[3] * presenter->target_scale_y,
            draw.viewport[4], draw.viewport[5]};
        if (coverage_only && (guest.TopLeftX < D3D11_VIEWPORT_BOUNDS_MIN ||
            guest.TopLeftY < D3D11_VIEWPORT_BOUNDS_MIN ||
            guest.TopLeftX + guest.Width > D3D11_VIEWPORT_BOUNDS_MAX ||
            guest.TopLeftY + guest.Height > D3D11_VIEWPORT_BOUNDS_MAX ||
            !std::isfinite(guest.TopLeftX + guest.Width) ||
            !std::isfinite(guest.TopLeftY + guest.Height)))
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        /* 3925 SetViewport clamps to the bound target, and SetRenderTarget
           resets it to the full target, so the guest rect always fits. */
        presenter->context->RSSetViewports(1u, &guest);
    }
    presenter->context->DrawIndexed(draw_index_count, 0u, 0);
    presenter->context->GSSetShader(nullptr, nullptr, 0u);
    if (sub_viewport) presenter->context->RSSetViewports(1u, &whole);
    if (coverage_only) return RECOMP_D3D_PRESENTER_OK;
    /* Frame generation's HUD mask keeps this 2D layer draw's coverage, as the
       SDL_GPU presenter queues it for framegenCover. */
    framegenQueueCover(presenter, draw, layout, draw.vertex_bytes, vertex_size,
        upload_indices, index_size, draw_index_count, draw_constants);
    static const char *program_dump = std::getenv("RECOMP_D3D_PROGRAM_TEXTURE_DUMP");
    static unsigned program_dump_count = 0;
    if (draw.program_count && program_dump && program_dump_count < 2 &&
        std::getenv("RECOMP_D3D_DRAW_CAPTURE_TRIGGER") &&
        GetFileAttributesA(std::getenv("RECOMP_D3D_DRAW_CAPTURE_TRIGGER")) != INVALID_FILE_ATTRIBUTES) {
        ++program_dump_count;
        std::fprintf(stderr, "recomp program viewport: mask=%u c58=%g,%g,%g c59=%g,%g,%g\n",
            draw.program_alpha_mask ? 1u:0u, draw.program_constants[58][0],
            draw.program_constants[58][1], draw.program_constants[58][2],
            draw.program_constants[59][0],draw.program_constants[59][1],draw.program_constants[59][2]);
        RecompD3dTextureDesc output{};
        output.format_byte=0x12u; output.linear=true;
        output.width=presenter->config.width; output.height=presenter->config.height;
        dumpProgramTexture(presenter,lookupBackBufferTexture(presenter,output),
            draw.program_alpha_mask ? 3u:2u);
    }

    ++presenter->draw_count;

    /* Back-buffer dumps proved the rendered content alternates vertically by
       about 32 rows every other frame, and nothing in this file derives a
       coordinate from a frame counter. So the offset must arrive inside the
       guest transform. Log the translation row per draw for a bounded window
       so the alternation can be attributed to guest state rather than the
       host. Opt-in and off by default. */
    {
        static const char *ytrace = std::getenv("RECOMP_D3D_YTRACE");
        static unsigned ytrace_lines;

        /* One line per draw drowns in a single frame: a frame issues hundreds
           of draws, so a flat budget never reaches a second frame. The
           question is how one draw differs ACROSS frames, so sample the same
           ordinal draw of each present instead. */
        static unsigned ytrace_last_present = 0xffffffffu;
        static unsigned ytrace_ordinal;
        static const char *ord_text = std::getenv("RECOMP_D3D_YTRACE_DRAW");
        const unsigned want_ordinal = ord_text != nullptr
            ? static_cast<unsigned>(std::strtoul(ord_text, nullptr, 10))
            : 1u;

        if (presenter->present_count != ytrace_last_present) {
            ytrace_last_present = presenter->present_count;
            ytrace_ordinal = 0u;
        }
        ++ytrace_ordinal;

        if (ytrace != nullptr && ytrace_lines < 400u &&
            ytrace_ordinal == want_ordinal) {
            const float *m = draw.transform;
            float p[3] = {0.0f, 0.0f, 0.0f};

            if (draw.vertex_stride >= sizeof p) {
                std::memcpy(p, draw.vertex_bytes, sizeof p);
            }
            ++ytrace_lines;
            std::fprintf(
                stderr,
                "recomp d3d ytrace: present=%u draw=%u fvf=0x%08X "
                "m13=%g m5=%g m1=%g m9=%g v0=(%g %g %g) idx=%u\n",
                static_cast<unsigned>(presenter->present_count),
                static_cast<unsigned>(presenter->draw_count),
                static_cast<unsigned>(draw.fvf),
                m[13], m[5], m[1], m[9], p[0], p[1], p[2],
                static_cast<unsigned>(draw_index_count));
        }
    }

    if (!presenter->first_draw_reported) {
        presenter->first_draw_reported = true;
        std::fprintf(
            stderr,
            "recomp d3d presenter: first draw prim=%u indices=%u "
            "triangles=%u vertices=%u stride=%u fvf=0x%08X\n",
            static_cast<unsigned>(draw.primitive_type),
            static_cast<unsigned>(draw_index_count),
            static_cast<unsigned>(draw.triangle_count),
            static_cast<unsigned>(draw.vertex_count),
            static_cast<unsigned>(draw.vertex_stride),
            static_cast<unsigned>(draw.fvf));
        /* The draw submits but the frame stays black, so report where these
           vertices actually land in clip space. Anything outside |x|,|y| <= w
           or w <= 0 is clipped away and explains a black frame without any
           API error. */
        const float *m = draw.transform;
        std::fprintf(
            stderr,
            "recomp d3d presenter: wvp [%g %g %g %g][%g %g %g %g]"
            "[%g %g %g %g][%g %g %g %g]\n",
            m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
            m[8], m[9], m[10], m[11], m[12], m[13], m[14], m[15]);
        const unsigned probe = draw.vertex_count < 3u ? draw.vertex_count : 3u;
        for (unsigned v = 0u; v < probe; ++v) {
            float p[3];
            std::memcpy(
                p,
                static_cast<const unsigned char *>(draw.vertex_bytes) +
                    static_cast<size_t>(v) * draw.vertex_stride,
                sizeof p);
            const float cx = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12];
            const float cy = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
            const float cz = p[0] * m[2] + p[1] * m[6] + p[2] * m[10] + m[14];
            const float cw = p[0] * m[3] + p[1] * m[7] + p[2] * m[11] + m[15];
            std::fprintf(
                stderr,
                "recomp d3d presenter: v%u obj=(%g %g %g) clip=(%g %g %g %g)%s\n",
                v, p[0], p[1], p[2], cx, cy, cz, cw,
                (cw > 0.0f && cz >= 0.0f && cz <= cw &&
                 cx >= -cw && cx <= cw && cy >= -cw && cy <= cw)
                    ? " inside" : " OUTSIDE");
        }
    }
    // Present reports device removal; checking per draw costs a kernel call each.
    return RECOMP_D3D_PRESENTER_OK;
}

/* The presenter thread pumps between packets. Dispatching here could start
   a window drag's modal loop in the middle of a frame, which nothing can
   draw through. */
bool quitPending()
{
    MSG message{};
    return PeekMessageW(&message, nullptr, WM_QUIT, WM_QUIT, PM_NOREMOVE) != 0;
}

bool frameDumpDue(ULONGLONG now, unsigned interval_ms, ULONGLONG &next)
{
    if (interval_ms != 0u && now < next) {
        return false;
    }
    /* Missed captures are skipped, never replayed in a catch-up burst. */
    next = now + interval_ms;
    return true;
}

void writeBackBufferBmp(
    RecompD3dPresenter *presenter, const char *path, uint32_t present_count,
    ID3D11Texture2D *source = nullptr);

/* How many dumps a run takes: RECOMP_D3D_FRAME_DUMP_COUNT, default 1. */
unsigned frameDumpCount()
{
    const char *text = std::getenv("RECOMP_D3D_FRAME_DUMP_COUNT");
    const unsigned count = text != nullptr ? static_cast<unsigned>(std::strtoul(text, nullptr, 10)) : 1u;
    return count == 0u ? 1u : count;
}

/* RECOMP_D3D_FRAME_DUMP names the BMP path; AT and COUNT select presents.
   INTERVAL_MS optionally spaces captures in host time. Capture stays inside
   the renderer, without cross-process window painting or missed-frame bursts. */
void dumpBackBufferOnce(RecompD3dPresenter *presenter, uint32_t present_count,
    ID3D11Texture2D *source)
{
    const char *path = std::getenv("RECOMP_D3D_FRAME_DUMP");
    if (path == nullptr) {
        return;
    }
    /* A single dump cannot answer whether content moves between frames, only
       whether one frame is correct. RECOMP_D3D_FRAME_DUMP_COUNT captures a
       burst of consecutive presents so successive back buffers can be
       compared against each other. Default 1 keeps existing gates identical. */
    const unsigned count = frameDumpCount();
    if (presenter->frame_dump_count >= count) {
        return;
    }
    const char *at_text = std::getenv("RECOMP_D3D_FRAME_DUMP_AT");
    const unsigned at = at_text != nullptr
        ? static_cast<unsigned>(std::strtoul(at_text, nullptr, 10))
        : 1u;
    if (present_count < at) {
        return;
    }
    const char *interval_text =
        std::getenv("RECOMP_D3D_FRAME_DUMP_INTERVAL_MS");
    const unsigned interval_ms = interval_text != nullptr
        ? static_cast<unsigned>(std::strtoul(interval_text, nullptr, 10))
        : 0u;
    if (!frameDumpDue(GetTickCount64(), interval_ms,
            presenter->next_frame_dump_ms)) {
        return;
    }
    const unsigned dump_index = presenter->frame_dump_count++;

    /* One name per frame in a burst; the single-dump case keeps the exact
       path it always used so existing gates and receipts still match. */
    char burst_path[1024];
    if (count > 1u) {
        std::snprintf(
            burst_path, sizeof burst_path, "%s.%03u.bmp", path, dump_index);
        path = burst_path;
    }

    writeBackBufferBmp(presenter, path, present_count, source);
    presenter->next_frame_dump_ms = GetTickCount64() + interval_ms;
}

void writeBackBufferBmp(
    RecompD3dPresenter *presenter, const char *path, uint32_t present_count,
    ID3D11Texture2D *source)
{
    ID3D11Texture2D *back_buffer = nullptr;
    if (source != nullptr) {
        back_buffer = source;
        back_buffer->AddRef();
    } else if (FAILED(presenter->swap_chain->GetBuffer(
            0u, __uuidof(ID3D11Texture2D),
            reinterpret_cast<void **>(&back_buffer)))) {
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    back_buffer->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0u;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0u;

    ID3D11Texture2D *staging = nullptr;
    if (FAILED(presenter->device->CreateTexture2D(&desc, nullptr, &staging))) {
        back_buffer->Release();
        return;
    }
    presenter->context->CopyResource(staging, back_buffer);

    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (SUCCEEDED(presenter->context->Map(
            staging, 0u, D3D11_MAP_READ, 0u, &mapped))) {
        const unsigned width = desc.Width;
        const unsigned height = desc.Height;
        const unsigned row_bytes = width * 3u;
        const unsigned padded = (row_bytes + 3u) & ~3u;
        const unsigned image_bytes = padded * height;

        if (FILE *file = std::fopen(path, "wb")) {
            unsigned char header[54] = {0};
            const unsigned total = 54u + image_bytes;

            header[0] = 'B'; header[1] = 'M';
            std::memcpy(header + 2, &total, 4);
            const unsigned offset = 54u;
            std::memcpy(header + 10, &offset, 4);
            const unsigned info_size = 40u;
            std::memcpy(header + 14, &info_size, 4);
            std::memcpy(header + 18, &width, 4);
            std::memcpy(header + 22, &height, 4);
            const unsigned short planes = 1u;
            std::memcpy(header + 26, &planes, 2);
            const unsigned short bpp = 24u;
            std::memcpy(header + 28, &bpp, 2);
            std::memcpy(header + 34, &image_bytes, 4);
            std::fwrite(header, 1, sizeof header, file);

            /* BMP rows run bottom-up. */
            for (unsigned y = 0u; y < height; ++y) {
                const unsigned char *row =
                    static_cast<const unsigned char *>(mapped.pData) +
                    static_cast<size_t>(height - 1u - y) * mapped.RowPitch;
                unsigned written = 0u;

                for (unsigned x = 0u; x < width; ++x) {
                    /* Back buffer is B8G8R8A8, which already matches BMP order. */
                    std::fwrite(row + x * 4u, 1, 3, file);
                    written += 3u;
                }
                const unsigned char pad[3] = {0, 0, 0};
                if (padded > written) {
                    std::fwrite(pad, 1, padded - written, file);
                }
            }
            std::fclose(file);
            std::fprintf(
                stderr,
                "recomp d3d presenter: frame dump path=%s size=%ux%u present=%u tick=%llu\n",
                path, width, height,
                static_cast<unsigned>(present_count),
                static_cast<unsigned long long>(GetTickCount64()));
        }
        presenter->context->Unmap(staging, 0u);
    }
    staging->Release();
    back_buffer->Release();
}

// The output pass: CAS sharpening (d3d_cas.h), then the game's gamma ramp.
bool ensureGammaPass(RecompD3dPresenter *presenter)
{
    if (presenter->gamma_buffer != nullptr) return true;
    presenter->gamma_uploaded = nullptr;  // a new buffer may reuse the old one's address
    static const char shader[] =
        "Texture2D pixels : register(t0);\n"
        "cbuffer Gamma : register(b0) { " RECOMP_OUTPUT_PASS_FIELDS " };\n"
        "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
        " float2 p = float2((id << 1) & 2, id & 2);\n"
        " return float4(p * float2(2,-2) + float2(-1,1), 0, 1); }\n"
        RECOMP_OUTPUT_PASS_HLSL
        "float4 ps(float4 p : SV_Position) : SV_Target { return outputPixel(p); }\n";
    ID3DBlob *vertex = nullptr, *pixel = nullptr, *errors = nullptr;
    HRESULT result = D3DCompile(shader, sizeof shader - 1u, nullptr,
        nullptr, nullptr, "vs", "vs_4_0", 0u, 0u, &vertex, nullptr);
    if (SUCCEEDED(result)) result = D3DCompile(shader, sizeof shader - 1u,
        nullptr, nullptr, nullptr, "ps", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, &pixel, &errors);
    if (FAILED(result) && errors != nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: gamma pass compile: %s\n",
            static_cast<const char *>(errors->GetBufferPointer()));
    }
    if (SUCCEEDED(result)) result = presenter->device->CreateVertexShader(
        vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr,
        &presenter->gamma_vertex_shader);
    if (SUCCEEDED(result)) result = presenter->device->CreatePixelShader(
        pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr,
        &presenter->gamma_pixel_shader);
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(RecompOutputPass);
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (SUCCEEDED(result)) result = presenter->device->CreateBuffer(
        &desc, nullptr, &presenter->gamma_buffer);
    releaseCom(vertex);
    releaseCom(pixel);
    releaseCom(errors);
    if (FAILED(result)) {
        std::fprintf(stderr, "recomp d3d presenter: gamma pass unavailable hr=0x%08lX\n",
            static_cast<unsigned long>(result));
        releaseCom(presenter->gamma_vertex_shader);
        releaseCom(presenter->gamma_pixel_shader);
        releaseCom(presenter->gamma_buffer);
        return false;
    }
    return true;
}

RecompD3dPresenterError submitGamma(
    RecompD3dPresenter *presenter, const uint8_t (&ramp)[3][256])
{
    float values[256][4]{};
    bool enabled = false;
    for (unsigned i = 0u; i < 256u; ++i) {
        for (unsigned channel = 0u; channel < 3u; ++channel) {
            values[i][channel] = ramp[channel][i] / 255.0f;
            enabled |= ramp[channel][i] != i;
        }
    }
    if (enabled && !ensureGammaPass(presenter)) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    std::memcpy(presenter->gamma_ramp, values, sizeof values);
    presenter->gamma_enabled = enabled;
    return RECOMP_D3D_PRESENTER_OK;
}

/* True when the gamma pass runs this frame, for the ramp or CAS sharpening,
   with its constants written. */
bool gammaPassOn(RecompD3dPresenter *presenter)
{
    if (!presenter->gamma_enabled && !(presenter->sharpen > 0.0f)) return false;
    if (!ensureGammaPass(presenter)) {
        presenter->sharpen = 0.0f;
        return false;
    }
    const RecompOutputPass constants = recomp_output_pass(presenter->gamma_ramp, presenter->gamma_enabled,
        presenter->sharpen, mainWidth(presenter), mainHeight(presenter));
    // Frame generation presents each real frame several times; upload only a change.
    if (presenter->gamma_uploaded != presenter->gamma_buffer ||
        std::memcmp(&presenter->gamma_constants, &constants, sizeof constants) != 0) {
        presenter->context->UpdateSubresource(presenter->gamma_buffer, 0u, nullptr, &constants, 0u, 0u);
        presenter->gamma_constants = constants;
        presenter->gamma_uploaded = presenter->gamma_buffer;
    }
    return true;
}

/* Ambient occlusion (d3d_ao.h): builds the half-resolution targets, shaders
   and states for the current main target size and sample count. */
bool ensureAo(RecompD3dPresenter *presenter)
{
    const uint32_t width = (mainWidth(presenter) + 1u) / 2u;
    const uint32_t height = (mainHeight(presenter) + 1u) / 2u;
    if (presenter->ao_occlusion_pixel != nullptr && presenter->ao_width == width &&
        presenter->ao_height == height && presenter->ao_samples == presenter->msaa) return true;
    releaseAo(presenter);
#define RECOMP_AO_DEPTH_DECLARATION "#ifdef RECOMP_AO_MSAA\nTexture2DMS<float4> ao_depth : register(t0);\n" \
    "#else\nTexture2D<float4> ao_depth : register(t0);\n#endif\n"
    static const char vertex_source[] =
        "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
        " float2 p = float2((id << 1) & 2, id & 2);\n"
        " return float4(p * float2(2,-2) + float2(-1,1), 0, 1); }\n";
    static const char occlusion_source[] =
        RECOMP_AO_DEPTH_DECLARATION
        "cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        RECOMP_AO_COMMON_HLSL
        RECOMP_AO_OCCLUSION_HLSL
        "float4 ps(float4 p : SV_Position) : SV_Target { return recompAoOcclusion(p); }\n";
    static const char blur_source[] =
        RECOMP_AO_DEPTH_DECLARATION
        "Texture2D<float4> ao_value : register(t1);\n"
        "cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        "float recompAoAt(int2 p) { return ao_value.Load(int3(p, 0)).x; }\n"
        RECOMP_AO_COMMON_HLSL
        RECOMP_AO_BLUR_HLSL
        "float4 ps(float4 p : SV_Position) : SV_Target { return recompAoBlur(p); }\n";
    static const char apply_source[] =
        "Texture2D<float4> ao_value : register(t0);\n"
        "SamplerState ao_sampler : register(s0);\n"
        "cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        RECOMP_AO_APPLY_HLSL
        "float4 ps(float4 p : SV_Position) : SV_Target { return recompAoApply(p.xy / ao_screen.xy); }\n";
    const D3D_SHADER_MACRO msaa_macro[] = {{"RECOMP_AO_MSAA", "1"}, {nullptr, nullptr}};
    const D3D_SHADER_MACRO *macros = presenter->msaa > 1u ? msaa_macro : nullptr;
    // An unsized Texture2DMS needs shader model 4.1, as does sampling a multisampled depth.
    const char *const depth_profile = presenter->msaa > 1u ? "ps_4_1" : "ps_4_0";
    const auto compile = [&](const char *source, size_t size, const char *entry, const char *profile,
        const D3D_SHADER_MACRO *defines, ID3DBlob **blob) {
        ID3DBlob *errors = nullptr;
        const HRESULT result = D3DCompile(source, size, nullptr, defines, nullptr, entry, profile,
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, blob, &errors);
        if (FAILED(result) && errors != nullptr) {
            std::fprintf(stderr, "recomp d3d presenter: ambient occlusion %s: %s\n", entry,
                static_cast<const char *>(errors->GetBufferPointer()));
        }
        releaseCom(errors);
        return SUCCEEDED(result);
    };
    ID3DBlob *vertex = nullptr, *occlusion = nullptr, *blur = nullptr, *apply = nullptr;
    HRESULT result = E_FAIL;
    if (compile(vertex_source, sizeof vertex_source - 1u, "vs", "vs_4_0", nullptr, &vertex)) {
        result = presenter->device->CreateVertexShader(
            vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr, &presenter->ao_vertex_shader);
    }
    if (SUCCEEDED(result)) result = compile(occlusion_source, sizeof occlusion_source - 1u, "ps", depth_profile, macros, &occlusion)
        ? S_OK : E_FAIL;
    if (SUCCEEDED(result)) {
        result = presenter->device->CreatePixelShader(
            occlusion->GetBufferPointer(), occlusion->GetBufferSize(), nullptr, &presenter->ao_occlusion_pixel);
    }
    if (SUCCEEDED(result)) result = compile(blur_source, sizeof blur_source - 1u, "ps", depth_profile, macros, &blur)
        ? S_OK : E_FAIL;
    if (SUCCEEDED(result)) {
        result = presenter->device->CreatePixelShader(
            blur->GetBufferPointer(), blur->GetBufferSize(), nullptr, &presenter->ao_blur_pixel);
    }
    if (SUCCEEDED(result)) result = compile(apply_source, sizeof apply_source - 1u, "ps", "ps_4_0", nullptr, &apply)
        ? S_OK : E_FAIL;
    if (SUCCEEDED(result)) {
        result = presenter->device->CreatePixelShader(
            apply->GetBufferPointer(), apply->GetBufferSize(), nullptr, &presenter->ao_apply_pixel);
    }
    releaseCom(vertex);
    releaseCom(occlusion);
    releaseCom(blur);
    releaseCom(apply);
    if (SUCCEEDED(result)) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1u;
        desc.Format = DXGI_FORMAT_R8_UNORM;
        desc.SampleDesc.Count = 1u;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        for (unsigned i = 0u; i < 2u && SUCCEEDED(result); ++i) {
            result = presenter->device->CreateTexture2D(&desc, nullptr, &presenter->ao_texture[i]);
            if (SUCCEEDED(result)) result = presenter->device->CreateRenderTargetView(
                presenter->ao_texture[i], nullptr, &presenter->ao_target[i]);
            if (SUCCEEDED(result)) result = presenter->device->CreateShaderResourceView(
                presenter->ao_texture[i], nullptr, &presenter->ao_view[i]);
        }
    }
    if (SUCCEEDED(result)) {
        D3D11_BUFFER_DESC buffer{};
        buffer.ByteWidth = sizeof(RecompAoConstants);
        buffer.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        result = presenter->device->CreateBuffer(&buffer, nullptr, &presenter->ao_buffer);
    }
    if (SUCCEEDED(result)) {
        D3D11_SAMPLER_DESC sampler{};
        sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        sampler.MaxLOD = D3D11_FLOAT32_MAX;
        result = presenter->device->CreateSamplerState(&sampler, &presenter->ao_sampler);
    }
    if (SUCCEEDED(result)) {
        D3D11_RASTERIZER_DESC raster{};
        raster.FillMode = D3D11_FILL_SOLID;
        raster.CullMode = D3D11_CULL_NONE;
        raster.ScissorEnable = TRUE;
        result = presenter->device->CreateRasterizerState(&raster, &presenter->ao_raster);
    }
    if (SUCCEEDED(result)) {
        D3D11_BLEND_DESC blend{};
        D3D11_RENDER_TARGET_BLEND_DESC &target = blend.RenderTarget[0];
        target.BlendEnable = TRUE;
        target.SrcBlend = D3D11_BLEND_ZERO;
        target.DestBlend = D3D11_BLEND_SRC_COLOR;  // dst * occlusion
        target.BlendOp = D3D11_BLEND_OP_ADD;
        target.SrcBlendAlpha = D3D11_BLEND_ZERO;
        target.DestBlendAlpha = D3D11_BLEND_ONE;
        target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
        target.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
        result = presenter->device->CreateBlendState(&blend, &presenter->ao_blend);
    }
    if (SUCCEEDED(result)) {
        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = FALSE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        depth.StencilEnable = FALSE;
        result = presenter->device->CreateDepthStencilState(&depth, &presenter->ao_depth_state);
    }
    if (FAILED(result)) {
        std::fprintf(stderr, "recomp d3d presenter: ambient occlusion unavailable hr=0x%08lX\n",
            static_cast<unsigned long>(result));
        releaseAo(presenter);
        return false;
    }
    presenter->ao_width = width;
    presenter->ao_height = height;
    presenter->ao_samples = presenter->msaa;
    std::fprintf(stderr, "recomp d3d presenter: ambient occlusion %ux%u\n", width, height);
    return true;
}

/* Applies one frame's occlusion to the main target's RGB. The main depth is
   read with sample 0, so MSAA edges stay as the scene drew them. */
bool runAo(RecompD3dPresenter *presenter)
{
    presenter->ao_done = true;
    if (!recomp_ao_projection(presenter->ao_projection)) {
        static bool reported;
        if (!reported) {
            reported = true;
            std::fprintf(stderr, "recomp d3d presenter: ambient occlusion needs the scene's projection;"
                " this frame's draws carried none\n");
        }
        return false;
    }
    if (presenter->depth_sample == nullptr) {
        std::fprintf(stderr, "recomp d3d presenter: ambient occlusion cannot read this depth buffer;"
            " it stays off\n");
        presenter->ao = false;
        return false;
    }
    if (!ensureAo(presenter)) {
        presenter->ao = false;
        return false;
    }
    auto *context = presenter->context;
    const RecompAoConstants constants = recomp_ao_constants(presenter->ao_projection,
        mainWidth(presenter), mainHeight(presenter), presenter->ao_width, presenter->ao_height);
    context->UpdateSubresource(presenter->ao_buffer, 0u, nullptr, &constants, 0u, 0u);
    const D3D11_VIEWPORT half = {
        0.0f, 0.0f, static_cast<float>(presenter->ao_width), static_cast<float>(presenter->ao_height),
        0.0f, 1.0f};
    const D3D11_RECT whole = {0, 0,
        static_cast<LONG>(presenter->ao_width), static_cast<LONG>(presenter->ao_height)};
    const D3D11_VIEWPORT full = fullViewport(mainWidth(presenter), mainHeight(presenter));
    // The depth view doubles as a texture, so it must leave the output merger first.
    context->OMSetRenderTargets(0u, nullptr, nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(nullptr);
    context->VSSetShader(presenter->ao_vertex_shader, nullptr, 0u);
    context->PSSetConstantBuffers(0u, 1u, &presenter->ao_buffer);
    context->OMSetDepthStencilState(presenter->ao_depth_state, 0u);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    context->RSSetState(presenter->ao_raster);
    context->RSSetScissorRects(1u, &whole);
    context->RSSetViewports(1u, &half);
    ID3D11ShaderResourceView *depth = presenter->depth_sample;
    context->OMSetRenderTargets(1u, &presenter->ao_target[0], nullptr);
    context->PSSetShader(presenter->ao_occlusion_pixel, nullptr, 0u);
    context->PSSetShaderResources(0u, 1u, &depth);
    context->Draw(3u, 0u);
    context->OMSetRenderTargets(1u, &presenter->ao_target[1], nullptr);
    context->PSSetShader(presenter->ao_blur_pixel, nullptr, 0u);
    ID3D11ShaderResourceView *views[2] = {presenter->depth_sample, presenter->ao_view[0]};
    context->PSSetShaderResources(0u, 2u, views);
    context->Draw(3u, 0u);
    // Multiply the scene: dst * occlusion, alpha untouched.
    ID3D11ShaderResourceView *occlusion = presenter->ao_view[1];
    context->OMSetRenderTargets(1u, &presenter->render_target_view, nullptr);
    context->RSSetViewports(1u, &full);
    const D3D11_RECT whole_full = {0, 0, static_cast<LONG>(mainWidth(presenter)),
        static_cast<LONG>(mainHeight(presenter))};
    context->RSSetScissorRects(1u, &whole_full);
    context->PSSetShader(presenter->ao_apply_pixel, nullptr, 0u);
    context->PSSetSamplers(0u, 1u, &presenter->ao_sampler);
    context->PSSetShaderResources(0u, 1u, &occlusion);
    context->OMSetBlendState(presenter->ao_blend, nullptr, 0xffffffffu);
    context->Draw(3u, 0u);
    return true;
}

/* A draw that writes the scene's depth into the main target is the scene the
   occlusion covers. Everything else that follows one, before the frame ends,
   is a layer the game drew on top: run the pass before it so the HUD, menus,
   fonts and full-screen effects keep their pixels. */
bool aoSceneDraw(const RecompD3dPresenterDrawCommand &draw, const RecompD3dVertexLayout &layout)
{
    return !draw.target.offscreen && !draw.target.no_depth && !draw.target.custom_depth &&
        !layout.pretransformed &&
        (draw.has_transform || draw.program_count != 0u) &&
        draw.depth.depth_test_enable && draw.depth.depth_write_enable;
}

void aoDrawBoundary(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout)
{
    if (!presenter->ao) return;
    if (aoSceneDraw(draw, layout)) {
        presenter->ao_scene = true;
        std::memcpy(presenter->ao_projection, draw.projection, sizeof presenter->ao_projection);
    } else if (presenter->ao_scene && !presenter->ao_done && !draw.target.offscreen) {
        runAo(presenter);
    }
}

/* SMAA 1x (iryoku/smaa, ultra preset) on the final resolved image. */
bool createSmaa(RecompD3dPresenter *presenter)
{
#ifdef RECOMP_SMAA
    static const char prefix[] =
        "#define SMAA_CUSTOM_SL\n#define SMAA_PRESET_ULTRA\n"
        "SamplerState LinearSampler : register(s0);\n"
        "SamplerState PointSampler : register(s1);\n"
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
        "\nTexture2D colorTex : register(t0); Texture2D edgesTex : register(t1);\n"
        "Texture2D areaTex : register(t2); Texture2D searchTex : register(t3);\n"
        "Texture2D blendTex : register(t4);\n"
        "void fullscreen(uint id, out float4 pos, out float2 uv) {\n"
        " uv = float2((id << 1) & 2, id & 2); pos = float4(uv * float2(2,-2) + float2(-1,1), 0, 1); }\n"
        "void edgeVS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float4 offset[3] : TEXCOORD1) { fullscreen(id, pos, uv); SMAAEdgeDetectionVS(uv, offset); }\n"
        "float2 edgePS(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 offset[3] : TEXCOORD1)\n"
        " : SV_Target { return SMAALumaEdgeDetectionPS(uv, offset, colorTex); }\n"
        "void weightVS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float2 pix : TEXCOORD1, out float4 offset[3] : TEXCOORD2) {\n"
        " fullscreen(id, pos, uv); SMAABlendingWeightCalculationVS(uv, pix, offset); }\n"
        "float4 weightPS(float4 pos : SV_Position, float2 uv : TEXCOORD0, float2 pix : TEXCOORD1,\n"
        " float4 offset[3] : TEXCOORD2) : SV_Target {\n"
        " return SMAABlendingWeightCalculationPS(uv, pix, offset, edgesTex, areaTex, searchTex, 0); }\n"
        "void blendVS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float4 offset : TEXCOORD1) { fullscreen(id, pos, uv); SMAANeighborhoodBlendingVS(uv, offset); }\n"
        "float4 blendPS(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 offset : TEXCOORD1)\n"
        " : SV_Target { return SMAANeighborhoodBlendingPS(uv, offset, colorTex, blendTex); }\n";
    const uint32_t width = mainWidth(presenter), height = mainHeight(presenter);
    char metrics[128];
    std::snprintf(metrics, sizeof metrics, "float4(1.0/%u.0,1.0/%u.0,%u.0,%u.0)",
        width, height, width, height);
    const D3D_SHADER_MACRO macros[] = {{"SMAA_RT_METRICS", metrics}, {nullptr, nullptr}};
    std::string source = prefix;
    source.append(reinterpret_cast<const char *>(kSmaaSource), sizeof kSmaaSource);
    source += suffix;
    static const char *const entries[3][2] = {
        {"edgeVS", "edgePS"}, {"weightVS", "weightPS"}, {"blendVS", "blendPS"}};
    HRESULT result = S_OK;
    for (unsigned pass = 0u; pass < 3u && SUCCEEDED(result); ++pass) {
        ID3DBlob *vertex = nullptr, *pixel = nullptr, *errors = nullptr;
        result = D3DCompile(source.data(), source.size(), "SMAA.hlsl", macros, nullptr,
            entries[pass][0], "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, &vertex, &errors);
        if (SUCCEEDED(result)) {
            releaseCom(errors);
            result = D3DCompile(source.data(), source.size(), "SMAA.hlsl", macros, nullptr,
                entries[pass][1], "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0u, &pixel, &errors);
        }
        if (FAILED(result) && errors != nullptr) {
            std::fprintf(stderr, "recomp d3d presenter: smaa compile: %s\n",
                static_cast<const char *>(errors->GetBufferPointer()));
        }
        if (SUCCEEDED(result)) result = presenter->device->CreateVertexShader(
            vertex->GetBufferPointer(), vertex->GetBufferSize(), nullptr,
            &presenter->smaa_vs[pass]);
        if (SUCCEEDED(result)) result = presenter->device->CreatePixelShader(
            pixel->GetBufferPointer(), pixel->GetBufferSize(), nullptr,
            &presenter->smaa_ps[pass]);
        releaseCom(vertex);
        releaseCom(pixel);
        releaseCom(errors);
    }
    const struct { UINT width, height; DXGI_FORMAT format; const void *data; UINT pitch; }
        textures[5] = {
            {width, height, DXGI_FORMAT_R8G8_UNORM, nullptr, 0u},
            {AREATEX_WIDTH, AREATEX_HEIGHT, DXGI_FORMAT_R8G8_UNORM, areaTexBytes, AREATEX_PITCH},
            {SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, DXGI_FORMAT_R8_UNORM, searchTexBytes,
             SEARCHTEX_PITCH},
            {width, height, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0u},
            {width, height, DXGI_FORMAT_B8G8R8A8_UNORM, nullptr, 0u},
        };
    unsigned target = 0u;
    for (unsigned i = 0u; i < 5u && SUCCEEDED(result); ++i) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = textures[i].width;
        desc.Height = textures[i].height;
        desc.MipLevels = desc.ArraySize = 1u;
        desc.Format = textures[i].format;
        desc.SampleDesc.Count = 1u;
        desc.Usage = textures[i].data ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE |
            (textures[i].data ? 0u : D3D11_BIND_RENDER_TARGET);
        const D3D11_SUBRESOURCE_DATA data = {textures[i].data, textures[i].pitch, 0u};
        ID3D11Texture2D *texture = nullptr;
        result = presenter->device->CreateTexture2D(
            &desc, textures[i].data ? &data : nullptr, &texture);
        if (SUCCEEDED(result)) result = presenter->device->CreateShaderResourceView(
            texture, nullptr, &presenter->smaa_views[i + 1u]);
        if (SUCCEEDED(result) && textures[i].data == nullptr) {
            result = presenter->device->CreateRenderTargetView(
                texture, nullptr, &presenter->smaa_targets[target++]);
        }
        releaseCom(texture);
    }
    for (unsigned i = 0u; i < 2u && SUCCEEDED(result); ++i) {
        D3D11_SAMPLER_DESC desc{};
        desc.Filter = i == 0u
            ? D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D11_FILTER_MIN_MAG_MIP_POINT;
        desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
        desc.MaxLOD = D3D11_FLOAT32_MAX;
        result = presenter->device->CreateSamplerState(&desc, &presenter->smaa_samplers[i]);
    }
    if (FAILED(result)) {
        std::fprintf(stderr, "recomp d3d presenter: smaa create failed hr=0x%08lX\n",
            static_cast<unsigned long>(result));
        releaseSmaa(presenter);
        return false;
    }
    std::fprintf(stderr, "recomp d3d presenter: smaa ultra %ux%u\n", width, height);
    return true;
#else
    (void)presenter;
    return false;
#endif
}

void runSmaa(RecompD3dPresenter *presenter, ID3D11ShaderResourceView *color,
    ID3D11RenderTargetView *output)
{
    auto *context = presenter->context;
    const float zero[4]{};
    context->ClearRenderTargetView(presenter->smaa_targets[0], zero);
    context->ClearRenderTargetView(presenter->smaa_targets[1], zero);
    const D3D11_VIEWPORT viewport = {0.0f, 0.0f,
        static_cast<float>(mainWidth(presenter)),
        static_cast<float>(mainHeight(presenter)), 0.0f, 1.0f};
    context->RSSetViewports(1u, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->PSSetSamplers(0u, 2u, presenter->smaa_samplers);
    ID3D11RenderTargetView *targets[3] = {
        presenter->smaa_targets[0], presenter->smaa_targets[1], output};
    for (unsigned pass = 0u; pass < 3u; ++pass) {
        ID3D11ShaderResourceView *views[5] = {color, presenter->smaa_views[1],
            presenter->smaa_views[2], presenter->smaa_views[3], presenter->smaa_views[4]};
        if (pass == 0u) views[1] = nullptr;
        if (pass < 2u) views[4] = nullptr; // never sample the target being drawn
        ID3D11ShaderResourceView *none[5]{};
        context->PSSetShaderResources(0u, 5u, none);
        context->OMSetRenderTargets(1u, &targets[pass], nullptr);
        context->PSSetShaderResources(0u, 5u, views);
        context->VSSetShader(presenter->smaa_vs[pass], nullptr, 0u);
        context->PSSetShader(presenter->smaa_ps[pass], nullptr, 0u);
        context->Draw(3u, 0u);
    }
}

bool renderOutput(RecompD3dPresenter *presenter, ID3D11RenderTargetView *output)
{
    if (output == nullptr) return false;
    auto *context = presenter->context;
    context->ClearState();
    if (presenter->smaa && presenter->smaa_vs[0] == nullptr && !createSmaa(presenter)) {
        std::fprintf(stderr, "recomp d3d presenter: smaa unavailable\n");
        presenter->smaa = false;
    }
    const bool gamma = gammaPassOn(presenter);
    if (!gamma && !presenter->smaa) {
        ID3D11Resource *target = nullptr;
        output->GetResource(&target);
        copyGuestBuffer(presenter, target);
        releaseCom(target);
        return true;
    }
    RecompD3dTextureDesc desc{};
    desc.format_byte = 0x12u;
    desc.linear = true;
    desc.width = presenter->config.width;
    desc.height = presenter->config.height;
    ID3D11ShaderResourceView *source = lookupBackBufferTexture(presenter, desc);
    if (source == nullptr) return false;
    if (presenter->smaa) {
        runSmaa(presenter, source,
            gamma ? presenter->smaa_targets[2] : output);
        if (!gamma) {
            context->ClearState();
            return true;
        }
        source = presenter->smaa_views[5];
    }
    const D3D11_VIEWPORT viewport = {0.0f, 0.0f,
        static_cast<float>(mainWidth(presenter)),
        static_cast<float>(mainHeight(presenter)), 0.0f, 1.0f};
    context->RSSetViewports(1u, &viewport);
    context->OMSetRenderTargets(1u, &output, nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(presenter->gamma_vertex_shader, nullptr, 0u);
    context->PSSetShader(presenter->gamma_pixel_shader, nullptr, 0u);
    context->PSSetConstantBuffers(0u, 1u, &presenter->gamma_buffer);
    context->PSSetShaderResources(0u, 1u, &source);
    context->Draw(3u, 0u);
    context->ClearState();
    return true;
}

/* The guest runs at 60 Hz. On a 120 or 240 Hz display, interval 1 shows its
   frames for an uneven 1-3 or 3-5 refreshes (judder); hold each for exactly
   refresh/60. Rechecked each second, as the window can change monitors.
   ponytail: other rates keep interval 1; only VRR can pace 60 Hz evenly there. */
UINT fixedRefreshInterval(UINT hz)
{
    // Rates below the multiple cannot retire sixty frames per second.
    const UINT k = (hz + 30u) / 60u;
    return (k == 2u || k == 4u) && hz >= 60u * k && hz <= 60u * k + 1u ? k : 1u;
}

UINT syncInterval(RecompD3dPresenter *presenter)
{
    const auto now = std::chrono::steady_clock::now();
    if (now >= presenter->next_refresh_check) {
        presenter->next_refresh_check = now + std::chrono::seconds(1);
        MONITORINFOEXW monitor{};
        monitor.cbSize = sizeof monitor;
        DEVMODEW mode{};
        mode.dmSize = sizeof mode;
        UINT interval = 1u;
        if (GetMonitorInfoW(MonitorFromWindow(presenter->window, MONITOR_DEFAULTTONEAREST), &monitor) &&
            EnumDisplaySettingsW(monitor.szDevice, ENUM_CURRENT_SETTINGS, &mode)) {
            interval = fixedRefreshInterval(mode.dmDisplayFrequency);
        }
        presenter->sync_interval = interval;
    }
    return presenter->sync_interval;
}

void recordFrameStatistics(RecompD3dPresenter *presenter,
    HRESULT result, const DXGI_FRAME_STATISTICS &stats)
{
    if (FAILED(result)) {
        presenter->last_stat_present = presenter->last_stat_refresh = 0u;
        return;
    }
    if (presenter->last_stat_present != 0u &&
        stats.PresentCount == presenter->last_stat_present + 1u) {
        const UINT hold = stats.PresentRefreshCount - presenter->last_stat_refresh;
        ++presenter->refresh_holds[(std::min)(hold, 8u)];
    }
    presenter->last_stat_present = stats.PresentCount;
    presenter->last_stat_refresh = stats.PresentRefreshCount;
}

// Saves the game's frame before the overlay (source, or the window's back
// buffer), through a CPU-readable copy. Only a requested screenshot pays for the wait.
void saveScreenshot(RecompD3dPresenter *presenter, ID3D11Texture2D *source)
{
    ID3D11Texture2D *back_buffer = nullptr;
    if (source != nullptr) {
        back_buffer = source;
        back_buffer->AddRef();
    } else {
        presenter->swap_chain->GetBuffer(0u, IID_PPV_ARGS(&back_buffer));
    }
    bool saved = false;
    if (back_buffer == nullptr) {
        std::fprintf(stderr, "recomp screenshot: could not read the back buffer\n");
        return;
    }
    D3D11_TEXTURE2D_DESC desc{};
    back_buffer->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0u;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    desc.MiscFlags = 0u;
    ID3D11Texture2D *staging = nullptr;
    if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM && desc.SampleDesc.Count == 1u &&
        SUCCEEDED(presenter->device->CreateTexture2D(&desc, nullptr, &staging))) {
        presenter->context->CopyResource(staging, back_buffer);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (SUCCEEDED(presenter->context->Map(staging, 0u, D3D11_MAP_READ, 0u, &mapped))) {
            recomp_screenshot_save(static_cast<const uint8_t *>(mapped.pData),
                desc.Width, desc.Height, mapped.RowPitch);
            saved = true;
            presenter->context->Unmap(staging, 0u);
        }
    }
    if (!saved) std::fprintf(stderr, "recomp screenshot: could not read the back buffer\n");
    releaseCom(staging);
    releaseCom(back_buffer);
}

/* Applies PC Settings' quality between frames, as the Vulkan renderer does.
   SMAA only switches its pass. A new scale or MSAA rebuilds the main target,
   its depth and output, and every offscreen target sized by them, carrying
   each picture over (rendered pixels have no CPU copy); the back buffer
   copies and SMAA's buffers are made again at the new size when next used,
   and scaled depth targets when next bound. */
void applyQuality(RecompD3dPresenter *presenter)
{
    // An open occlusion count draws into a target of the old size.
    if (presenter->visibility_active != nullptr) return;
    QualityRequest want;
    {
        std::lock_guard<std::mutex> lock(quality_lock);
        if (quality_request.generation == presenter->quality_applied) return;
        want = quality_request;
    }
    const auto now = std::chrono::steady_clock::now();
    if (want.generation == presenter->quality_retry_generation && now < presenter->quality_retry_at) return;
    const bool old_smaa = presenter->smaa;
    presenter->smaa = want.smaa;
    presenter->sharpen = want.sharpen;
    presenter->ao = want.ao;
    const float scale = std::isfinite(want.scale) ? std::clamp(want.scale, 1.0f, 8.0f) : 1.0f;
    const UINT msaa = supportedSamples(presenter, std::clamp(want.msaa, 1u, 32u));
    if (scale == presenter->scale && msaa == presenter->msaa) {
        presenter->quality_applied = want.generation;
        return;
    }

    auto *context = presenter->context;
    context->ClearState();
    // The current picture, single-sampled, in the old output texture, kept until drawn into the new target.
    ID3D11ShaderResourceView *picture = presenter->vrr_source;
    picture->AddRef();
    {
        ID3D11Resource *rendered = nullptr, *output = nullptr;
        presenter->render_target_view->GetResource(&rendered);
        picture->GetResource(&output);
        if (presenter->msaa > 1u) context->ResolveSubresource(output, 0u, rendered, 0u, DXGI_FORMAT_B8G8R8A8_UNORM);
        else context->CopySubresourceRegion(output, 0u, 0u, 0u, 0u, rendered, 0u, nullptr);
        releaseCom(output);
        releaseCom(rendered);
    }
    context->GenerateMips(picture); // a smaller new target samples the averaged levels
    const float old_scale = presenter->scale;
    const UINT old_msaa = presenter->msaa;
    presenter->scale = scale;
    presenter->msaa = msaa;
    const UINT width = mainWidth(presenter), height = mainHeight(presenter);
    if (FAILED(createMainTargets(presenter))) {
        std::fprintf(stderr, "recomp d3d presenter: quality %ux%u msaa=%u unavailable\n", width, height, msaa);
        presenter->scale = old_scale;
        presenter->msaa = old_msaa;
        presenter->smaa = old_smaa;
        presenter->quality_retry_generation = want.generation;
        presenter->quality_retry_at = now + std::chrono::seconds(1);
    } else {
        blitPicture(presenter, picture, presenter->render_target_view, fullViewport(width, height));
        context->ClearDepthStencilView(presenter->depth_view, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0u);

        // Main-sized and scaled offscreen targets, as bindTarget sizes them.
        for (RenderTargetEntry &entry : presenter->render_targets) {
            const bool host_main = entry.desc.width == presenter->config.width &&
                entry.desc.height == presenter->config.height;
            if (!host_main && !entry.scaled) continue;
            if (entry.multisampled && !entry.resolved) {
                ID3D11Resource *rendered = nullptr, *resolved = nullptr;
                entry.render_view->GetResource(&rendered);
                entry.sample_view->GetResource(&resolved);
                context->ResolveSubresource(resolved, 0u, rendered, 0u, DXGI_FORMAT_B8G8R8A8_UNORM);
                releaseCom(rendered);
                releaseCom(resolved);
            }
            const UINT host_width = host_main ? width : scaledSize(presenter, entry.desc.width);
            const UINT host_height = host_main ? height : scaledSize(presenter, entry.desc.height);
            const UINT samples = host_main ? msaa : 1u;
            ID3D11RenderTargetView *render = nullptr;
            ID3D11ShaderResourceView *sample = nullptr;
            if (FAILED(createColorTarget(presenter, host_width, host_height, samples, render, sample)))
                continue; // keeps its old size
            blitPicture(presenter, entry.sample_view, render, fullViewport(host_width, host_height));
            releaseCom(entry.render_view);
            releaseCom(entry.sample_view);
            entry.render_view = render;
            entry.sample_view = sample;
            entry.multisampled = samples > 1u;
            entry.resolved = false;
            entry.host_width = host_width;
            entry.host_height = host_height;
        }
        // Every custom depth pairs with a main-sized or scaled target; each is made again when bound.
        for (DepthTargetEntry &entry : presenter->depth_targets) {
            releaseCom(entry.view);
            presenter->target_bytes -= entry.bytes;
        }
        presenter->depth_targets.clear();
        releaseCom(presenter->back_buffer_sample);
        releaseCom(presenter->back_buffer_copy);
        const bool had_previous = presenter->previous_frame != nullptr;
        releaseCom(presenter->previous_frame_sample);
        releaseCom(presenter->previous_frame);
        if (had_previous) {
            RecompD3dTextureDesc desc{};
            desc.format_byte = 0x12u;
            desc.linear = true;
            desc.width = presenter->config.width;
            desc.height = presenter->config.height;
            lookupBackBufferTexture(presenter, desc, true); // remade from this picture
        }
        // Frame generation's history and HUD mask are main-sized; the next frame starts them again.
        framegenRelease(presenter);
        releaseSmaa(presenter);
        releaseAo(presenter);  // it pairs with the rebuilt depth
        presenter->quality_applied = want.generation;
    }
    releaseCom(picture);
    context->ClearState();
    bindMainTarget(presenter);
    std::fprintf(stderr, "recomp d3d presenter: quality target=%ux%u msaa=%u smaa=%d\n",
        mainWidth(presenter), mainHeight(presenter), presenter->msaa, presenter->smaa ? 1 : 0);
}

/* The frame dump of the picture the window shows, taken before the overlay and
   Present so it reads what this program rendered. Frame generation takes it as
   each real frame arrives, from its main-sized picture. */
void dumpPresentedFrame(RecompD3dPresenter *presenter, ID3D11Texture2D *frame, uint32_t frame_index)
{
    dumpBackBufferOnce(presenter, frame_index, frame);
}

/* The draw log of that picture and of its offscreen targets. */
void captureDrawLog(RecompD3dPresenter *presenter, ID3D11Texture2D *frame, uint32_t frame_index)
{
    if (presenter->draw_log_active) {
        char path[1024];
        std::snprintf(path, sizeof path, "%s-%u.bmp", presenter->draw_log_trigger, frame_index);
        writeBackBufferBmp(presenter, path, frame_index, frame);
        // Offscreen targets too (reflections, glow), as their single-sample views hold them.
        for (RenderTargetEntry &entry : presenter->render_targets) {
            ID3D11Resource *resource = nullptr;
            entry.sample_view->GetResource(&resource);
            if (entry.multisampled && !entry.resolved) {
                ID3D11Resource *rendered = nullptr;
                entry.render_view->GetResource(&rendered);
                presenter->context->ResolveSubresource(resource, 0u, rendered, 0u, DXGI_FORMAT_B8G8R8A8_UNORM);
                releaseCom(rendered);
                entry.resolved = true;
            }
            std::snprintf(path, sizeof path, "%s-%u-rt%08x.bmp", presenter->draw_log_trigger,
                frame_index, entry.desc.data);
            writeBackBufferBmp(presenter, path, frame_index,
                static_cast<ID3D11Texture2D *>(resource));
            releaseCom(resource);
        }
        std::fprintf(stderr, "recomp draw log: end present=%u draws=%u\n",
            frame_index, presenter->draw_log_index);
        presenter->draw_log_active = false;
        DeleteFileA(presenter->draw_log_trigger);
    }
}

/* Both of the above, for the direct present path. */
void capturePresentedFrame(RecompD3dPresenter *presenter, ID3D11Texture2D *frame, uint32_t frame_index)
{
    dumpPresentedFrame(presenter, frame, frame_index);
    captureDrawLog(presenter, frame, frame_index);
}

// Starts the draw log when its trigger file appears, for the frame about to be drawn.
void beginDrawLogIfRequested(RecompD3dPresenter *presenter)
{
    if (presenter->draw_log_trigger != nullptr && !presenter->draw_log_active &&
        GetFileAttributesA(presenter->draw_log_trigger) != INVALID_FILE_ATTRIBUTES) {
        presenter->draw_log_active = true;
        presenter->draw_log_index = 0u;
        std::fprintf(stderr, "recomp draw log: begin present=%u\n", presenter->present_count + 1u);
    }
}

// Frame generation's resources, passes and presents (RECOMP_D3D_FRAMEGEN).
#include "d3d_framegen_d3d11.h"

// Once, at the first present: the window takes the focus and is checked.
RecompD3dPresenterError reportFirstPresent(RecompD3dPresenter *presenter, HRESULT present_result)
{
    if (presenter->first_present_reported) return RECOMP_D3D_PRESENTER_OK;
    ShowWindow(presenter->window, SW_SHOW);
    SetForegroundWindow(presenter->window); // take the focus from the launcher
    UpdateWindow(presenter->window);
    if (quitPending()) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    if (presenter->close_requested) {
        return RECOMP_D3D_PRESENTER_CLOSED;
    }
    if (!IsWindow(presenter->window)) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    RECT client_rect{};
    if (!GetClientRect(presenter->window, &client_rect) ||
        !IsWindowVisible(presenter->window)) {
        std::fprintf(stderr,
            "recomp d3d presenter: first present window not visible\n");
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    std::fprintf(
        stderr,
        "recomp d3d presenter: creation/first-present hwnd=%p "
        "client=%ldx%ld visible=1 driver=%s create_hr=0x%08lX "
        "present_hr=0x%08lX count=%u\n",
        static_cast<void *>(presenter->window),
        client_rect.right - client_rect.left,
        client_rect.bottom - client_rect.top,
        presenter->driver_name,
        static_cast<unsigned long>(presenter->create_result),
        static_cast<unsigned long>(present_result),
        static_cast<unsigned>(presenter->present_count));
    presenter->first_present_reported = true;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError submitPresent(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterPresentCommand &present)
{
    if (present.effective_flags != 5u || present.swap_counter == 0u) {
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    }
    /* Three distinct conditions used to collapse into one HOST_FAILURE code,
       so a stop here named the symptom and not the cause. Name each one. */
    {
        const bool pumped = !quitPending();
        if (pumped && presenter->close_requested) {
            return RECOMP_D3D_PRESENTER_CLOSED;
        }
        if (!pumped || !IsWindow(presenter->window)) {
            std::fprintf(
                stderr,
                "recomp d3d presenter: present precondition failed "
                "wm_quit=%d is_window=%d present_count=%u swap=%u "
                "last_error=%lu\n",
                pumped ? 0 : 1,
                IsWindow(presenter->window) ? 1 : 0,
                static_cast<unsigned>(presenter->present_count),
                static_cast<unsigned>(present.swap_counter),
                GetLastError());
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
    }

    /* SyncInterval, not the flag, is what paces a present. Passing 0 here
       unconditionally meant the throttled path was never actually throttled:
       every frame was retired immediately and only the blocking behaviour
       changed. Pace to one refresh unless immediate presenting is asked for. */
    /* The swap chain follows the window, also a maximized or resized 480 one,
       so DWM never stretches it out of shape. */
    DXGI_SWAP_CHAIN_DESC chain{};
    RECT client{};
    presenter->swap_chain->GetDesc(&chain);
    // A failed resize (enterExclusive's) leaves no view to draw into: remake it here.
    if (GetClientRect(presenter->window, &client) && client.right > 0 && client.bottom > 0 &&
        (static_cast<UINT>(client.right) != chain.BufferDesc.Width ||
            static_cast<UINT>(client.bottom) != chain.BufferDesc.Height || presenter->present_target_view == nullptr)) {
        chain.BufferDesc.Width = static_cast<UINT>(client.right);
        chain.BufferDesc.Height = static_cast<UINT>(client.bottom);
        if (!resizeSwapChain(presenter, chain.BufferDesc.Width, chain.BufferDesc.Height))
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    // A picture of another size or aspect than the window is drawn into it, with black bars.
    const float window_aspect = presenter->widescreen
        ? static_cast<float>(presenter->aspect_w) / presenter->aspect_h : 4.0f / 3.0f;
    const float shown = present.aspect > 0.0f ? present.aspect : window_aspect;
    const bool drawn = chain.BufferDesc.Width != mainWidth(presenter) ||
        chain.BufferDesc.Height != mainHeight(presenter) || std::fabs(shown - window_aspect) > 0.001f;
    const D3D11_VIEWPORT viewport = drawn
        ? fitViewport(shown, chain.BufferDesc.Width, chain.BufferDesc.Height)
        : D3D11_VIEWPORT{};
    /* Frame generation keeps this real frame's picture now and shows it at its
       last slot, after the generated ones: (k - 1) / (60 k) s after it arrives.
       The window becomes visible before this decision (the first present's
       diagnostic block shows it later, which would leave the first frame out
       of the history). */
    if (!presenter->first_present_reported) ShowWindow(presenter->window, SW_SHOW);
    /* A frame that never drew a 2D layer ends with the scene; occlude it now,
       before frame generation and the output read the picture. */
    if (presenter->ao && presenter->ao_scene && !presenter->ao_done) runAo(presenter);
    presenter->ao_scene = presenter->ao_done = false;
    const bool generated = framegenRecord(presenter, shown);
    if (generated) {
        /* The window, its overlay and the frame dumps belong to the slots. */
        if (presenter->previous_frame != nullptr) {
            ID3D11ShaderResourceView *none = nullptr;
            presenter->context->PSSetShaderResources(0u, 1u, &none);
            copyGuestBuffer(presenter, presenter->previous_frame);
            if (presenter->scale != 1.0f) presenter->context->GenerateMips(presenter->previous_frame_sample);
        }
        ++presenter->present_count;
        beginDrawLogIfRequested(presenter);
        /* Slot 0 is due now; the worker's d3d_backend_idle presents it as soon
           as this packet's records are done, outside the guest's present, so
           the first present's report has no Present result yet. */
        const RecompD3dPresenterError first = reportFirstPresent(presenter, S_OK);
        if (first != RECOMP_D3D_PRESENTER_OK) return first;
        applyQuality(presenter);
        applyDisplayMode(presenter);
        return RECOMP_D3D_PRESENTER_OK;
    }
    framegenDiscardCover(presenter);
    if (!renderOutput(presenter, drawn ? presenter->vrr_target_view : presenter->present_target_view)) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    if (drawn) {
        /* The implicit-LOD window sample only leaves mip 0 when the fitted
           picture is smaller than the render target. */
        if (viewport.Width < mainWidth(presenter) || viewport.Height < mainHeight(presenter))
            presenter->context->GenerateMips(presenter->vrr_source);
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        presenter->context->ClearState();
        presenter->context->ClearRenderTargetView(presenter->present_target_view, black);
        blitPicture(presenter, presenter->vrr_source, presenter->present_target_view, viewport);
    }
    // Capture the rendered buffer before flip presentation releases it, at the
    // main target's size: a frame drawn into the window is dumped before fitting.
    ID3D11Texture2D *frame = nullptr;
    if (drawn) {
        ID3D11Resource *output = nullptr;
        presenter->vrr_source->GetResource(&output);
        output->QueryInterface(IID_PPV_ARGS(&frame));
        releaseCom(output);
    }
    capturePresentedFrame(presenter, frame, presenter->present_count + 1u);
    /* Keep the presented guest frame for GetBackBuffer(-1) once a draw has used it. */
    if (presenter->previous_frame != nullptr) {
        ID3D11ShaderResourceView *none = nullptr;
        presenter->context->PSSetShaderResources(0u, 1u, &none);
        copyGuestBuffer(presenter, presenter->previous_frame);
        if (presenter->scale != 1.0f) presenter->context->GenerateMips(presenter->previous_frame_sample);
    }

    // The runtime's overlay text goes on the window, not the game's back
    // buffer, which the game reads back as its front buffer.
    {
        if (recomp_screenshot_take_request()) saveScreenshot(presenter, frame);
        releaseCom(frame);
        DXGI_SWAP_CHAIN_DESC window{};
        presenter->swap_chain->GetDesc(&window);
        RecompOverlayText overlay;
        recomp_overlay_take(&overlay);
        recomp_overlay_d3d11_draw(presenter->device, presenter->context, presenter->present_target_view,
            window.BufferDesc.Width, window.BufferDesc.Height, &overlay);
    }

    const auto clock_ms = [] {
        return std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const double present_start_ms = presenter->performance_counter ? clock_ms() : 0.0;
    const bool immediate = immediatePresent(presenter);
    const UINT sync_interval = immediate || presenter->vrr ? 0u : syncInterval(presenter);
    const UINT present_flags = immediate ? DXGI_PRESENT_DO_NOT_WAIT
        : presenter->vrr ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    if (presenter->vrr) {
        /* VRR shows a frame the moment it is presented, so render-time jitter
           became 12-23 ms frames. Present on the guest's exact 1/60 s grid. */
        const long long now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        presenter->vrr_slot_ns = recomp_d3d_vrr_slot(presenter->vrr_slot_ns, now);
        // Submit the frame's last commands now, so the GPU finishes them before the flip.
        presenter->context->Flush();
        recomp_d3d_sleep_until(presenter->vrr_slot_ns);
    }
    LARGE_INTEGER qpc_before{}, qpc_after{};
    QueryPerformanceCounter(&qpc_before);
    const HRESULT present_result = presenter->swap_chain->Present(sync_interval, present_flags);
    QueryPerformanceCounter(&qpc_after);
    if (FAILED(present_result)) {
        std::fprintf(
            stderr,
            "recomp d3d presenter: Present failed hr=0x%08lX "
            "removed_reason=0x%08lX present_count=%u swap=%u\n",
            static_cast<unsigned long>(present_result),
            static_cast<unsigned long>(
                presenter->device->GetDeviceRemovedReason()),
            static_cast<unsigned>(presenter->present_count),
            static_cast<unsigned>(present.swap_counter));
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    ++presenter->present_count;
    beginDrawLogIfRequested(presenter);
    DXGI_FRAME_STATISTICS stats{};
    const HRESULT stats_result = presenter->present_log != nullptr || presenter->performance_counter
        ? presenter->swap_chain->GetFrameStatistics(&stats) : E_FAIL;
    if (presenter->present_log != nullptr) {
        UINT last_present = 0u;
        presenter->swap_chain->GetLastPresentCount(&last_present);
        std::fprintf(presenter->present_log,
            "%u,%lld,%lld,%u,0x%X,0x%08lX,%u,0x%08lX,%u,%u,%u,%lld\n",
            presenter->present_count, qpc_before.QuadPart, qpc_after.QuadPart,
            sync_interval, present_flags, static_cast<unsigned long>(present_result),
            last_present, static_cast<unsigned long>(stats_result), stats.PresentCount,
            stats.PresentRefreshCount, stats.SyncRefreshCount, stats.SyncQPCTime.QuadPart);
        std::fflush(presenter->present_log);
    }
    if (presenter->performance_counter) {
        const double present_end_ms = clock_ms();
        // The first Present lands before the sampled window opens.
        if (presenter->frame_rate.started) {
            presenter->present_call_max_ms = (std::max)(
                presenter->present_call_max_ms, present_end_ms - present_start_ms);
        }
        if (presenter->last_present_ms != 0.0) {
            presenter->present_gaps.push_back(present_end_ms - presenter->last_present_ms);
        }
        presenter->last_present_ms = present_end_ms;
        recordFrameStatistics(presenter, stats_result, stats);
        double fps, frame_ms;
        const ULONGLONG now = GetTickCount64();
        if (sampleFrameRate(presenter->frame_rate, now, fps, frame_ms)) {
            char title[96];
            std::snprintf(title, sizeof title, "DOA2U Recomp%s | %.1f FPS | %.1f ms/frame",
                unpacedRun() ? " (unpaced)" : "", fps, frame_ms);
            SetWindowTextA(presenter->window, title);
            // A late frame took over 1.5x this second's average: visible judder.
            double max_ms = 0.0;
            unsigned late = 0u;
            for (const double gap : presenter->present_gaps) {
                max_ms = (std::max)(max_ms, gap);
                late += gap > frame_ms * 1.5;
            }
            std::fprintf(stderr, "recomp performance: tick_ms=%llu present=%u fps=%.2f frame_ms=%.3f "
                "max_ms=%.1f late=%u present_max_ms=%.1f holds=%u,%u,%u,%u,%u,%u,%u,%u,%u "
                "tex_new=%u tex_ms=%.1f\n",
                static_cast<unsigned long long>(now), presenter->present_count, fps, frame_ms,
                max_ms, late, presenter->present_call_max_ms,
                presenter->refresh_holds[0], presenter->refresh_holds[1], presenter->refresh_holds[2],
                presenter->refresh_holds[3], presenter->refresh_holds[4], presenter->refresh_holds[5],
                presenter->refresh_holds[6], presenter->refresh_holds[7], presenter->refresh_holds[8],
                presenter->textures_created, presenter->texture_create_ms);
            std::fill(std::begin(presenter->refresh_holds), std::end(presenter->refresh_holds), 0u);
            presenter->present_gaps.clear();
            presenter->present_call_max_ms = 0.0;
            presenter->texture_create_ms = 0.0;
            presenter->textures_created = 0u;
        }
    }


    /* Screen-scraping the presenter window proved unreliable as a gate: the
       captured rectangle is whatever is topmost at that screen position, so a
       run can "pass" on desktop pixels. Reading the back buffer here measures
       what this program actually rendered. Opt-in, and off by default. */

    const RecompD3dPresenterError first = reportFirstPresent(presenter, present_result);
    if (first != RECOMP_D3D_PRESENTER_OK) return first;
    applyQuality(presenter);
    applyDisplayMode(presenter);
    return RECOMP_D3D_PRESENTER_OK;
}

/* A repeated BEGIN restarts counting, as the SDK's CLEAR_REPORT_VALUE does. */
RecompD3dPresenterError beginVisibility(RecompD3dPresenter *presenter)
{
    if (presenter->visibility_active != nullptr) {
        presenter->context->End(presenter->visibility_active);
    } else if (!presenter->visibility_free.empty()) {
        presenter->visibility_active = presenter->visibility_free.back();
        presenter->visibility_free.pop_back();
    } else {
        const D3D11_QUERY_DESC desc = {D3D11_QUERY_OCCLUSION, 0u};
        if (FAILED(presenter->device->CreateQuery(&desc, &presenter->visibility_active))) {
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
    }
    presenter->context->Begin(presenter->visibility_active);
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError endVisibility(RecompD3dPresenter *presenter, uint32_t index)
{
    if (presenter->visibility_active == nullptr) return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    presenter->visibility_pending.reserve(presenter->visibility_pending.size() + 1u);
    // Polling returns every query to the free list without allocating.
    presenter->visibility_free.reserve(
        presenter->visibility_free.size() + presenter->visibility_pending.size() + 1u);
    presenter->context->End(presenter->visibility_active);
    // Host samples per guest pixel of the target bound when counting ends.
    presenter->visibility_pending.push_back({presenter->visibility_active, index,
        presenter->target_scale_x * presenter->target_scale_y * presenter->target_samples});
    presenter->visibility_active = nullptr;
    return RECOMP_D3D_PRESENTER_OK;
}

} // namespace

/* The build's precompile pass (tools/build_game.py): every boot shader any
   launch of this build may ask for, for every scale, MSAA count and frame
   generation choice, compiled into RECOMP_SHADER_CACHE without a device. */
unsigned d3d_backend_precompile_boot_shaders(const RecompD3dPresenterConfig *config)
{
    if (config == nullptr) return 0u;
    unsigned compiled = 0u;
    try {
        for (const bool scaled : {false, true}) {
            for (const bool framegen : {false, true}) {
                // ps_4_1's sample-depth-bias shader serves every count; repeats hit the cache.
                for (const uint32_t samples : {1u, 2u, 4u, 8u, 16u, 32u}) {
                    recomp_d3d_for_each_boot_shader(config, scaled, samples, framegen,
                        [&](const RecompD3dDrawShaderKey &key, uint8_t output) {
                            compiled += precompileBootShader(key, output);
                            return true;
                        });
                }
            }
        }
    } catch (const std::exception &) {
        return compiled;  // What the game misses compiles at boot.
    }
    std::fprintf(stderr, "recomp d3d presenter: precompiled %u boot shaders into the shader cache\n",
        compiled);
    return compiled;
}

RecompD3dPresenterError d3d_backend_create(
    const RecompD3dPresenterConfig *config,
    RecompD3dPresenter **presenter)
{
    if (config == nullptr || presenter == nullptr || !configSupported(*config)) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (*presenter != nullptr || active_presenter != nullptr) {
        return RECOMP_D3D_PRESENTER_ALREADY_INITIALIZED;
    }

    RecompD3dPresenter *created = nullptr;
    try {
        created = new RecompD3dPresenter{};
    } catch (const std::bad_alloc &) {
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    }
    created->config = *config;
    // The caller's programs need not outlive this call; keep at most the limit.
    created->program_count = config->programs ? (std::min)(config->program_count, RECOMP_D3D_BOOT_PROGRAMS) : 0u;
    std::copy_n(config->programs, created->program_count, created->programs);
    created->config.programs = created->programs;
    created->config.program_count = created->program_count;
    unsigned aspect_w = 16u, aspect_h = 9u;
    created->widescreen = recomp_widescreen(&aspect_w, &aspect_h);
    created->aspect_w = aspect_w;
    created->aspect_h = aspect_h;
    const char *performance = std::getenv("RECOMP_PERF_COUNTER");
    created->performance_counter = performance != nullptr && std::strcmp(performance, "1") == 0;
    created->draw_log_trigger = std::getenv("RECOMP_D3D_DRAW_LOG");
    if (const char *scale = std::getenv("RECOMP_D3D_SCALE")) {
        const float value = static_cast<float>(std::atof(scale));
        if (std::isfinite(value)) created->scale = std::clamp(value, 1.0f, 8.0f);
    }
    if (const char *msaa = std::getenv("RECOMP_D3D_MSAA")) {
        created->msaa = std::clamp(std::atoi(msaa), 1, 32);
    }
    const char *smaa = std::getenv("RECOMP_D3D_SMAA");
    created->smaa = smaa != nullptr && std::strcmp(smaa, "0") != 0;
    created->sharpen = recomp_cas_env_sharpness();
    created->ao = recomp_ao_env_enabled();
    /* VRR shows each frame when it is presented, so any VRR display paces 60 Hz
       evenly. DXGI cannot tell whether VRR is active; without it this tears. */
    const char *vrr = std::getenv("RECOMP_D3D_VRR");
    if (vrr != nullptr && std::strcmp(vrr, "1") == 0) {
        IDXGIFactory5 *factory = nullptr;
        BOOL tearing = FALSE;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            factory->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof tearing);
            factory->Release();
        }
        created->vrr = tearing != FALSE;
        std::fprintf(stderr, "recomp d3d presenter: vrr %s\n", created->vrr ? "on" : "unsupported");
    }
    if (const char *log = std::getenv("RECOMP_D3D_PRESENT_LOG")) {
        created->present_log = std::fopen(log, "w");
        if (created->present_log != nullptr) {
            LARGE_INTEGER frequency{};
            QueryPerformanceFrequency(&frequency);
            std::fprintf(created->present_log, "# qpc_frequency=%lld\n"
                "present,qpc_before,qpc_after,sync_interval,flags,present_hr,last_present_count,"
                "stats_hr,stats_present_count,present_refresh_count,sync_refresh_count,sync_qpc\n",
                frequency.QuadPart);
        }
    }
    created->owner_thread = GetCurrentThreadId();
    if (!createWindow(created)) {
        releasePresenter(created);
        delete created;
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    // Frame generation's presents also size the swap chain, so it is decided before it.
    created->fg_k = framegenPresents(created);
    created->fg_flow_view = created->fg_k != 0u &&
        std::strcmp(std::getenv("RECOMP_D3D_FRAMEGEN"), "flow") == 0;
    if (created->fg_k != 0u && std::getenv("RECOMP_D3D_FRAMEGEN_CAPTURE") != nullptr) {
        // shortcut: capture reads back the history with fences; the SDL_GPU presenter owns it.
        std::fprintf(stderr, "recomp d3d presenter: framegen capture is unsupported on Direct3D 11\n");
    }
    // Frame generation's presents are due 1/k of a guest frame apart, so the
    // host's own sleeps must be finer than the default 15.6 ms timer.
    if (created->fg_k != 0u && timeBeginPeriod(1u) == TIMERR_NOERROR) created->fg_timer_raised = true;
    const HRESULT create_result = createGraphics(created);
    if (FAILED(create_result)) {
        releasePresenter(created);
        delete created;
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    try {
        created->precompile = std::thread(precompileDrawShaders, &created->precompile_stop, &created->config,
            created->scale != 1.0f, created->msaa);
    } catch (const std::system_error &) {
        // Shaders then compile on first use, as before.
    }

    active_presenter = created;
    *presenter = created;
    return RECOMP_D3D_PRESENTER_OK;
}

static void logDraw(RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand &d,
    RecompD3dPresenterError result, double us)
{
    const auto describe = [](bool on, const RecompD3dTextureDesc &t, char (&out)[48]) {
        if (on) std::snprintf(out, sizeof out, "%02x:%ux%u@%08x%s", t.format_byte,
            t.width, t.height, t.data, t.render_target ? "rt" : "");
    };
    char tex[48] = "-", mask[48] = "-", refl[48] = "-", refl2[48] = "-", target[48] = "back";
    describe(d.has_texture, d.texture, tex);
    describe(d.has_alpha_mask, d.alpha_mask, mask);
    describe(d.has_reflection || d.bump_env || d.bump_water || d.distortion, d.reflection_texture, refl);
    describe(d.reflection_stage2, d.reflection_stage2_texture, refl2);
    describe(d.target.offscreen, d.target.color, target);
    const struct { bool on; const char *name; } features[] = {
        {d.directional.enabled, "light"}, {d.blend_weight_count != 0u, "skin"},
        {d.texgen_reflection, "texgen"}, {d.texgen_projected, "proj"},
        {d.texture_transform_uv, "uvxf"}, {d.reflection_mesh_uv, "reflmesh"},
        {d.distortion, "distort"}, {d.bump_env, "bump"}, {d.bump_water, "water"},
        {d.four_tap_filter, "4tap"}, {d.bright_pass, "bright"}, {d.luminance_tint, "lumtint"},
        {d.alpha_kill, "akill"}, {d.stage1_alpha_mask, "s1mask"},
        {d.texture_is_backbuffer, "fromback"}, {d.texture_is_front_buffer, "fromfront"},
        {d.has_scissor, "scissor"}, {d.target.no_depth, "nodepth"}};
    char flags[192] = "";
    size_t used = 0u;
    for (const auto &feature : features) {
        if (feature.on && used < sizeof flags)
            used += std::snprintf(flags + used, sizeof flags - used, "%s%s", used ? "," : "", feature.name);
    }
    std::fprintf(stderr,
        "recomp draw: present=%u n=%u us=%.1f err=%d prim=%u idx=%u tri=%u vtx=%u stride=%u "
        "fvf=%08x prog=%u tex=%s mask=%s refl=%s refl2=%s target=%s blend=%d:%d/%d/%d "
        "depth=%d%d:%d atest=%d:%d:%u cull=%d vp=%g,%g,%g,%g flags=%s\n",
        presenter->present_count + 1u, presenter->draw_log_index, us, static_cast<int>(result),
        d.primitive_type, d.index_count, d.triangle_count, d.vertex_count, d.vertex_stride,
        d.fvf, d.program_count, tex, mask, refl, refl2, target,
        d.blend.blend_enable ? 1 : 0, static_cast<int>(d.blend.src_factor),
        static_cast<int>(d.blend.dst_factor), static_cast<int>(d.blend.op),
        d.depth.depth_test_enable ? 1 : 0, d.depth.depth_write_enable ? 1 : 0,
        static_cast<int>(d.depth.depth_func), d.depth.alpha_test_enable ? 1 : 0,
        static_cast<int>(d.depth.alpha_func), d.depth.alpha_ref, static_cast<int>(d.cull_mode),
        d.viewport[0], d.viewport[1], d.viewport[2], d.viewport[3], flags[0] ? flags : "-");
    ++presenter->draw_log_index;
}

RecompD3dPresenterError d3d_backend_submit(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterCommand *command)
{
    if (presenter == nullptr || presenter != active_presenter) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    if (GetCurrentThreadId() != presenter->owner_thread) {
        return RECOMP_D3D_PRESENTER_WRONG_THREAD;
    }
    if (command == nullptr) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }

    switch (command->type) {
    case RECOMP_D3D_PRESENTER_COMMAND_GAMMA:
        return submitGamma(presenter, command->data.gamma);
    case RECOMP_D3D_PRESENTER_COMMAND_CLEAR:
        return submitClear(presenter, command->data.clear);
    case RECOMP_D3D_PRESENTER_COMMAND_PRESENT:
        return submitPresent(presenter, command->data.present);
    case RECOMP_D3D_PRESENTER_COMMAND_DRAW:
        if (presenter->draw_log_active) {
            LARGE_INTEGER frequency{}, start{}, end{};
            QueryPerformanceFrequency(&frequency);
            QueryPerformanceCounter(&start);
            const RecompD3dPresenterError result = submitDraw(presenter, command->data.draw);
            QueryPerformanceCounter(&end);
            logDraw(presenter, command->data.draw, result,
                1e6 * static_cast<double>(end.QuadPart - start.QuadPart) / frequency.QuadPart);
            return result;
        }
        return submitDraw(presenter, command->data.draw);
    case RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN:
        return beginVisibility(presenter);
    case RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END:
        return endVisibility(presenter, command->data.visibility_index);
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
    if (presenter == nullptr || presenter != active_presenter)
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    if (GetCurrentThreadId() != presenter->owner_thread)
        return RECOMP_D3D_PRESENTER_WRONG_THREAD;
    if (draw == nullptr || covered == nullptr)
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    RecompD3dVertexLayout layout;
    if (draw->program_count != 0u || !recomp_d3d_fvf_layout(draw->fvf, &layout) ||
        layout.pretransformed || draw->primitive_type < 5u || draw->primitive_type > 7u ||
        !draw->has_transform || draw->blend_weight_count > 3u ||
        (draw->blend_weight_count != 0u && draw->blend_weight_count != layout.blend_weight_count))
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
    if (draw->vertex_bytes == nullptr || draw->index_bytes == nullptr ||
        draw->vertex_count == 0u || draw->vertex_count > 65536u ||
        draw->index_count < 3u ||
        // Match capture span limits and keep the upload ring's fourfold growth safe.
        static_cast<uint64_t>(draw->index_count) * sizeof(uint16_t) > 64u * 1024u * 1024u ||
        draw->vertex_stride < layout.stride ||
        static_cast<uint64_t>(draw->vertex_stride) * draw->vertex_count > 64u * 1024u * 1024u ||
        draw->triangle_count != recomp_d3d_draw_triangle_count(draw->primitive_type, draw->index_count))
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    for (uint32_t i = 0u; i < draw->index_count; ++i) {
        const uint16_t index = static_cast<const uint16_t *>(draw->index_bytes)[i];
        if (index >= draw->vertex_count)
            return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        const auto *vertex = static_cast<const uint8_t *>(draw->vertex_bytes) +
            static_cast<size_t>(index) * draw->vertex_stride;
        for (uint32_t j = 0u; j < 3u + draw->blend_weight_count; ++j) {
            float value;
            std::memcpy(&value, vertex + j * sizeof value, sizeof value);
            if (!std::isfinite(value)) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        }
    }
    for (uint32_t i = 0u; i <= draw->blend_weight_count; ++i) {
        const float *matrix = i == 0u ? draw->transform : draw->blend_transforms[i - 1u];
        for (uint32_t j = 0u; j < 16u; ++j)
            if (!std::isfinite(matrix[j])) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    for (float value : draw->viewport)
        if (!std::isfinite(value)) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    if (draw->viewport[2] < 0.0f || (draw->viewport[2] > 0.0f &&
        (draw->viewport[3] <= 0.0f || draw->viewport[4] < 0.0f || draw->viewport[5] > 1.0f ||
         draw->viewport[4] > draw->viewport[5])))
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    /* A nested probe would add its samples to the guest's open query. */
    if (presenter->visibility_active != nullptr)
        return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;

    RecompD3dPresenterDrawCommand geometry{};
    geometry.fvf = draw->fvf;
    geometry.primitive_type = draw->primitive_type;
    geometry.vertex_bytes = draw->vertex_bytes;
    geometry.index_bytes = draw->index_bytes;
    geometry.vertex_count = draw->vertex_count;
    geometry.vertex_stride = draw->vertex_stride;
    geometry.index_count = draw->index_count;
    geometry.triangle_count = draw->triangle_count;
    geometry.has_transform = draw->has_transform;
    geometry.blend_weight_count = draw->blend_weight_count;
    std::memcpy(geometry.transform, draw->transform, sizeof geometry.transform);
    std::memcpy(geometry.blend_transforms, draw->blend_transforms, sizeof geometry.blend_transforms);
    std::memcpy(geometry.viewport, draw->viewport, sizeof geometry.viewport);
    std::memcpy(geometry.screen_space_offset, draw->screen_space_offset, sizeof geometry.screen_space_offset);
    geometry.has_scissor = draw->has_scissor;
    std::memcpy(geometry.scissor, draw->scissor, sizeof geometry.scissor);
    geometry.cull_mode = draw->cull_mode;
    geometry.target = draw->target;

    ID3D11Query *query = nullptr;
    const D3D11_QUERY_DESC desc = {D3D11_QUERY_OCCLUSION, 0u};
    if (FAILED(presenter->device->CreateQuery(&desc, &query))) {
        releaseCom(query);
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    presenter->context->Begin(query);
    RecompD3dPresenterError error;
    try {
        error = submitDraw(presenter, geometry, true);
    } catch (const std::bad_alloc &) {
        error = RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    } catch (const std::exception &) {
        error = RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    presenter->context->End(query);
    if (error == RECOMP_D3D_PRESENTER_OK) {
        presenter->context->Flush();
        const ULONGLONG start = GetTickCount64();
        UINT64 samples = 0u;
        for (;;) {
            const HRESULT result = presenter->context->GetData(
                query, &samples, sizeof samples, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (result == S_OK && SUCCEEDED(presenter->device->GetDeviceRemovedReason())) {
                *covered = samples != 0u;
                break;
            }
            if (result != S_FALSE || FAILED(presenter->device->GetDeviceRemovedReason()) ||
                GetTickCount64() - start >= 2000u) {
                error = RECOMP_D3D_PRESENTER_HOST_FAILURE;
                break;
            }
            Sleep(1u);
        }
    }
    releaseCom(query);
    return error;
}

RecompD3dPresenterError d3d_backend_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size, bool targets)
{
    if (presenter == nullptr || presenter != active_presenter) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    if (GetCurrentThreadId() != presenter->owner_thread) {
        return RECOMP_D3D_PRESENTER_WRONG_THREAD;
    }
    if (base >= 0x80000000u && base < 0x84000000u) base -= 0x80000000u;
    const uint64_t end = static_cast<uint64_t>(base) + size;
    if (size == 0u || end > 0x100000000ull) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    const auto released = [base, end](uint32_t data) {
        return data >= base && data < end;
    };
    const auto colors = presenter->render_targets.size();
    const auto depths = presenter->depth_targets.size();
    bool changed = false;
    for (uint32_t i = 0u; targets && i < presenter->render_targets.size();) {
        RenderTargetEntry &entry = presenter->render_targets[i];
        if (!released(entry.desc.data)) { ++i; continue; }
        releaseCom(entry.sample_view);
        releaseCom(entry.render_view);
        presenter->target_bytes -= entry.bytes;
        entry = presenter->render_targets.back();
        presenter->render_targets.pop_back();
        changed = true;
    }
    for (uint32_t i = 0u; targets && i < presenter->depth_targets.size();) {
        DepthTargetEntry &entry = presenter->depth_targets[i];
        if (!released(entry.desc.data)) { ++i; continue; }
        releaseCom(entry.view);
        presenter->target_bytes -= entry.bytes;
        entry = presenter->depth_targets.back();
        presenter->depth_targets.pop_back();
        changed = true;
    }
    for (uint32_t i = 0u; i < presenter->texture_count; ++i) {
        TextureEntry &entry = presenter->textures[i];
        if (entry.used && released(entry.data)) {
            unindexTexture(presenter, i);
            releaseCom(entry.view);
            entry.used = false;
            changed = true;
        }
    }
    if (changed) {
        // The context also owns bound views. Every subsequent draw rebinds them.
        ID3D11ShaderResourceView *none[4]{};
        presenter->context->PSSetShaderResources(0u, 4u, none);
        presenter->context->OMSetRenderTargets(0u, nullptr, nullptr);
    }
    if (colors != presenter->render_targets.size() || depths != presenter->depth_targets.size()) {
        std::fprintf(stderr,
            "recomp d3d presenter: released storage base=0x%08X size=%u "
            "color=%zu depth=%zu remaining=%zu/%zu\n", base, size,
            colors - presenter->render_targets.size(), depths - presenter->depth_targets.size(),
            presenter->render_targets.size(), presenter->depth_targets.size());
    }
    return RECOMP_D3D_PRESENTER_OK;
}

void d3d_backend_join_precompile(RecompD3dPresenter *presenter)
{
    if (presenter->precompile.joinable()) presenter->precompile.join();
}

void d3d_backend_wait_upscales(RecompD3dPresenter *presenter)
{
    presenter->upscaler.wait();
}

RecompD3dPresenterError d3d_backend_destroy(
    RecompD3dPresenter **presenter)
{
    if (presenter == nullptr) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (*presenter == nullptr || *presenter != active_presenter) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    if (GetCurrentThreadId() != (*presenter)->owner_thread) {
        return RECOMP_D3D_PRESENTER_WRONG_THREAD;
    }

    RecompD3dPresenter *destroyed = *presenter;
    active_presenter = nullptr;
    *presenter = nullptr;
    destroyed->precompile_stop = true;
    if (destroyed->precompile.joinable()) destroyed->precompile.join();
    /* Destroy runs at process exit (the d3d8 atexit handler). Releasing the
       device there never returned on AMD's D3D11 driver (Radeon 8060S), and
       the process stayed alive after the game quit; the exit frees it. */
    releasePresenter(destroyed, true);
    delete destroyed;
    return RECOMP_D3D_PRESENTER_OK;
}

uint64_t d3d_backend_idle(RecompD3dPresenter *presenter)
{
    if (presenter == nullptr || presenter != active_presenter ||
        GetCurrentThreadId() != presenter->owner_thread) return UINT64_MAX;
    return framegenIdle(presenter);
}

unsigned d3d_backend_framegen_probe(RecompD3dPresenter *presenter, unsigned slot, uint32_t pixels[3])
{
    if (presenter == nullptr || presenter != active_presenter ||
        GetCurrentThreadId() != presenter->owner_thread) return 0u;
    return framegenProbe(presenter, slot, pixels);
}

double d3d_backend_framegen_flow(RecompD3dPresenter *presenter, unsigned repeat, unsigned size[2],
    float *fields, size_t capacity)
{
    if (presenter == nullptr || presenter != active_presenter ||
        GetCurrentThreadId() != presenter->owner_thread) return -1.0;
    return framegenFlowBench(presenter, repeat, size, fields, capacity);
}

double d3d_backend_framegen_generate(RecompD3dPresenter *presenter, float t, unsigned repeat,
    unsigned size[2], uint32_t *pixels, size_t capacity)
{
    if (presenter == nullptr || presenter != active_presenter ||
        GetCurrentThreadId() != presenter->owner_thread) return -1.0;
    return framegenGenerateBench(presenter, t, repeat, size, pixels, capacity);
}

double d3d_backend_framegen_cover(RecompD3dPresenter *presenter, unsigned repeat, unsigned *draws)
{
    if (presenter == nullptr || presenter != active_presenter ||
        GetCurrentThreadId() != presenter->owner_thread) return -1.0;
    return framegenCoverBench(presenter, repeat, draws);
}

bool d3d_backend_framegen_push(RecompD3dPresenter *presenter, const uint32_t *picture,
    const uint8_t *hud, bool restart)
{
    if (presenter == nullptr || presenter != active_presenter ||
        GetCurrentThreadId() != presenter->owner_thread) return false;
    return framegenPush(presenter, picture, hud, restart);
}

void d3d_backend_framegen_crossfade(RecompD3dPresenter *presenter)
{
    if (presenter == nullptr || presenter != active_presenter ||
        GetCurrentThreadId() != presenter->owner_thread) return;
    framegenCrossfade(presenter);
}

void d3d_backend_framegen_set_late_ns(int64_t late_ns)
{
    fgStallNs = late_ns;
}

void d3d_backend_set_immediate_present(bool enabled)
{
    immediate_present = enabled;
}

bool d3d_backend_paces_present(RecompD3dPresenter *presenter)
{
    /* VRR waits for the game's 60 Hz grid, and interval 2 or 4 holds each frame
       refresh / 60, so a second pacing on top would drop frames. */
    return presenter->vrr || presenter->sync_interval != 1u || immediatePresent(presenter);
}

bool d3d_backend_framegen_on(RecompD3dPresenter *presenter)
{
    return presenter->fg_k != 0u;
}

void d3d_backend_flush(RecompD3dPresenter *presenter)
{
    presenter->context->Flush();
}

void d3d_backend_set_quality(float scale, uint32_t msaa, bool smaa, float sharpen, bool ao)
{
    std::lock_guard<std::mutex> lock(quality_lock);
    quality_request.scale = scale;
    quality_request.msaa = msaa;
    quality_request.smaa = smaa;
    quality_request.sharpen = sharpen;
    quality_request.ao = ao;
    ++quality_request.generation;
    std::fprintf(stderr, "recomp d3d presenter: quality requested scale=%.3f msaa=%u smaa=%d sharpen=%.2f ao=%d\n",
        scale, msaa, smaa ? 1 : 0, sharpen, ao ? 1 : 0);
}

bool d3d_backend_quality_live()
{
    return true;
}

void d3d_backend_set_display_mode(unsigned mode)
{
    if (mode > 2u) mode = 1u; // out of range: borderless
    std::lock_guard<std::mutex> lock(display_mode_lock);
    display_mode_request = mode;
    ++display_mode_generation;
    std::fprintf(stderr, "recomp d3d presenter: display mode %u requested\n", mode);
}

D3dBackendVisibilityPoll d3d_backend_poll_visibility(
    RecompD3dPresenter *presenter, uint32_t *index, uint32_t *pixels)
{
    if (presenter == nullptr || presenter != active_presenter ||
        GetCurrentThreadId() != presenter->owner_thread) return D3D_BACKEND_VISIBILITY_FAILED;
    if (presenter->visibility_pending.empty()) return D3D_BACKEND_VISIBILITY_IDLE;
    const auto front = presenter->visibility_pending.front();
    UINT64 samples = 0u;
    const HRESULT result = presenter->context->GetData(front.query, &samples, sizeof samples, 0u);
    if (result == S_FALSE) return D3D_BACKEND_VISIBILITY_PENDING;
    if (FAILED(result)) return D3D_BACKEND_VISIBILITY_FAILED;
    presenter->visibility_pending.erase(presenter->visibility_pending.begin());
    presenter->visibility_free.push_back(front.query);
    *index = front.index;
    *pixels = static_cast<uint32_t>((std::min)(
        std::floor(static_cast<double>(samples) / front.samples_per_pixel + 0.5), 4294967295.0));
    return D3D_BACKEND_VISIBILITY_READY;
}


void d3d_backend_report_draw_textures(void)
{
    for (uint32_t format = 0u; format < 256u; ++format) {
        const uint32_t sampled = draw_texture_tally.textured[format];
        const uint32_t rejected = draw_texture_tally.rejected[format];

        if (sampled == 0u && rejected == 0u) {
            continue;
        }
        std::fprintf(
            stderr,
            "recomp d3d presenter: draw texture fmt=0x%02x sampled=%u "
            "rejected=%u\n",
            format,
            sampled,
            rejected);
    }
    std::fprintf(
        stderr,
        "recomp d3d presenter: draw texture untextured=%u cached=%u\n",
        draw_texture_tally.untextured,
        active_presenter != nullptr ? active_presenter->texture_count : 0u);
}
