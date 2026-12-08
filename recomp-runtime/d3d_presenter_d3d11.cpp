#include "d3d_presenter_backend.h"
#include "d3d_presenter_common.h"
#include "d3d_ao.h"
#include "d3d_boot_shaders.h"
#include "d3d_cas.h"
#include "d3d_draw_model.h"
#include "d3d_draw_shader.h"
#include "d3d_motion.h"
#include "d3d_shader_cache.h"
#include "d3d_vblank.h"
#include "input_keyboard_win32.h"
#include "overlay_d3d11.h"
#include "screenshot.h"
#include "playstation_buttons.h"
#include "texture_pack.h"
#include "texture_upscale.h"
#include "widescreen.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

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
#include <mutex>
#include <new>
#include <memory>
#include <thread>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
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

constexpr auto &kFullscreenTriangleVsHlsl = kRecompD3dFullscreenTriangleVsHlsl;

constexpr char kBlitPsHlsl[] =
    "Texture2D pixels : register(t0);\n"
    "SamplerState bilinear : register(s0);\n"
    "float4 ps(float4 p : SV_Position, float2 uv : TEXCOORD0) : SV_Target {\n"
    " return pixels.Sample(bilinear, uv); }\n";

struct BoundState {
    ID3D11RenderTargetView *rtv = nullptr;
    ID3D11DepthStencilView *dsv = nullptr;
    bool has_targets = false;
    D3D11_VIEWPORT viewport{};
    bool has_viewport = false;
    D3D11_RECT scissor{};
    bool has_scissor = false;
    ID3D11InputLayout *input_layout = nullptr;
    bool has_input_layout = false;
    ID3D11Buffer *vb = nullptr;
    UINT vb_stride = 0u;
    UINT vb_offset = 0u;
    ID3D11Buffer *ib = nullptr;
    UINT ib_offset = 0u;
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11VertexShader *vs = nullptr;
    ID3D11GeometryShader *gs = nullptr;
    bool has_gs = false;
    ID3D11PixelShader *ps = nullptr;
    ID3D11ShaderResourceView *srvs[4]{};
    bool has_srvs = false;
    ID3D11SamplerState *samplers[3]{};
    ID3D11RasterizerState *raster = nullptr;
    ID3D11DepthStencilState *depth_state = nullptr;
    UINT stencil_ref = 0u;
    ID3D11BlendState *blend_state = nullptr;
    float blend_factor[4]{};
    UINT cb_vs_slot[4] = {~0u, ~0u, ~0u, ~0u};
    UINT cb_ps_slot[4] = {~0u, ~0u, ~0u, ~0u};
    UINT cb_gs_slot = ~0u;
    bool has_cb = false;
};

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

template <typename T>
void releaseCached(T *&bound_slot, T *&object, bool *has_flag = nullptr)
{
    if (object != nullptr && bound_slot == object) {
        bound_slot = nullptr;
        if (has_flag != nullptr) *has_flag = false;
    }
    releaseCom(object);
}

template <typename T, size_t N>
void releaseCachedArray(T *(&bound_slots)[N], T *&object, bool *has_flag = nullptr)
{
    if (object != nullptr) {
        for (T *&slot : bound_slots) {
            if (slot == object) {
                slot = nullptr;
                if (has_flag != nullptr) *has_flag = false;
            }
        }
    }
    releaseCom(object);
}

/* Compiled state for one FVF. 128 slots avoid FIFO shader-recreation churn on
   complex stages with opaque/discard pairs, vertex programs, and depth-bias variants. */
constexpr uint32_t kDrawPipelineSlots = 128u;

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
    bool alpha_discard;
    bool per_pixel_lighting;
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

constexpr uint32_t kTextureSlots = kRecompD3dTextureSlots;
constexpr uint32_t kPaletteBytes = kRecompD3dPaletteBytes;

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
    bool two_d;  // pretransformed 2D draw; only 2D draws apply button prompt art
    bool prompt_rule;  // texture key matched a playstation_buttons rule
    bool prompt_checked;  // whether playstation_buttons was checked for this entry
    uint32_t prompt_generation;  // button prompt art version when uploaded
    uint64_t upscale_job;  // while that copy is drawn, view is the plain texture
    const void *last_linear_bytes;
    uint32_t last_linear_byte_count;
    uint64_t last_linear_fingerprint;
    uint32_t last_linear_present;
    bool has_linear_upload;
    ID3D11ShaderResourceView *view;
};

constexpr uint64_t kTargetByteLimit = kRecompD3dTargetByteLimit;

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
    // Edges stamp stencil 1 where they pass; the weights pass draws only there.
    ID3D11DepthStencilView *smaa_dsv = nullptr;
    ID3D11DepthStencilState *smaa_ds_write = nullptr;
    ID3D11DepthStencilState *smaa_ds_test = nullptr;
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
    RecompAoFog ao_fog{};       // table fog captured from the scene's draws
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
    ID3D11PixelShader *ao_linear_z_pixel = nullptr;
    ID3D11Texture2D *ao_linear_z_texture = nullptr;  // half-res view depth, R16_FLOAT
    ID3D11RenderTargetView *ao_linear_z_target = nullptr;
    ID3D11ShaderResourceView *ao_linear_z_view = nullptr;
    uint32_t ao_width = 0u, ao_height = 0u;
    uint32_t ao_samples = 0u;  // main depth samples the occlusion shaders were built for
    /* RECOMP_D3D_MOTION_VECTORS, _JITTER and _MOTION_DEBUG (d3d_motion.h). */
    RecompMotionSettings motion;
    bool motion_scene = false;  // this frame drew a scene draw into the main target
    bool motion_done = false;   // the frame's vectors are written
    uint32_t motion_frame = 0u;  // presents so far, the jitter phase
    float motion_jitter[2]{};    // this frame's, in host pixels
    RecompMotionCamera motion_camera{}, motion_previous{};
    ID3D11Texture2D *motion_texture = nullptr;  // R16G16_FLOAT at the main size
    ID3D11RenderTargetView *motion_target = nullptr;
    ID3D11ShaderResourceView *motion_view = nullptr;
    ID3D11VertexShader *motion_vertex_shader = nullptr;
    ID3D11PixelShader *motion_pixel = nullptr;
    ID3D11PixelShader *motion_debug_pixel = nullptr;
    ID3D11Buffer *motion_buffer = nullptr;
    ID3D11RasterizerState *motion_raster = nullptr;
    ID3D11BlendState *motion_blend = nullptr;
    ID3D11DepthStencilState *motion_depth_state = nullptr;
    uint32_t motion_width = 0u, motion_height = 0u, motion_samples = 0u;
    ID3D11Texture2D *back_buffer_copy = nullptr;
    ID3D11ShaderResourceView *back_buffer_sample = nullptr;
    ID3D11Texture2D *previous_frame = nullptr;
    ID3D11ShaderResourceView *previous_frame_sample = nullptr;
    bool main_dirty = true;
    bool back_buffer_mips_valid = false;
    bool previous_frame_mips_valid = false;
    BoundState bound{};
    RecompD3dFingerprintMemo fingerprint_memo{};
    ID3D11Texture2D *depth_texture = nullptr;
    ID3D11DepthStencilView *depth_view = nullptr;
    ID3D11Buffer *draw_vertex_buffer = nullptr;
    ID3D11Buffer *draw_index_buffer = nullptr;
    ID3D11Buffer *draw_constant_buffers[4]{};
    /* D3D11.1 ring of per-draw constants, bound by offset; null falls back to
       draw_constant_buffers, which rename on every draw. */
    ID3D11DeviceContext1 *context1 = nullptr;
    ID3D11Buffer *constant_ring = nullptr;
    UINT constant_ring_used = 0u;
    /* Ring slots holding the previous draw's split constant blocks and copies
       of them, so unchanged blocks rebind their slot instead of re-uploading. */
    UINT constant_last_offset[4] = {~0u, ~0u, ~0u, ~0u};
    float constant_last_core[kRecompD3dDrawCoreFloats]{};
    float constant_last_program[kRecompD3dDrawProgramFloats]{};
    float constant_last_lighting[kRecompD3dDrawLightingFloats]{};
    float constant_last_extra[kRecompD3dDrawExtraFloats]{};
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
    bool vrr = false;           // RECOMP_D3D_VRR=1: the game's 60 Hz timer paces a VRR display
    long long vrr_slot_ns = 0;  // steady_clock time of the last VRR present slot
    uint32_t target_fps = 60u;  // RECOMP_D3D_FPS: 60, 120, 180 or 240
    bool first_present_reported = false;
    unsigned frame_dump_count = 0u;
    uint64_t next_frame_dump_ms = 0u;
    /* RECOMP_D3D_DRAW_LOG names a trigger file: when it appears, the next
       frame's draws are logged, that frame is saved beside it, and it is deleted. */
    const char *draw_log_trigger = nullptr;
    bool draw_log_active = false;
    unsigned draw_log_index = 0u;
};

namespace {

RecompD3dPresenter *active_presenter;

static bool immediate_present;

/* d3d_ao.h: runs before the frame's 2D layers and at PRESENT. */
bool runAo(RecompD3dPresenter *presenter);
/* d3d_motion.h: writes the vectors at the first 2D draw and at PRESENT. */
bool runMotion(RecompD3dPresenter *presenter);
void clearMotion(RecompD3dPresenter *presenter);

void invalidateBoundState(RecompD3dPresenter *presenter)
{
    presenter->bound = {};
}

bool viewportsEqual(const D3D11_VIEWPORT &a, const D3D11_VIEWPORT &b)
{
    return a.TopLeftX == b.TopLeftX && a.TopLeftY == b.TopLeftY &&
        a.Width == b.Width && a.Height == b.Height &&
        a.MinDepth == b.MinDepth && a.MaxDepth == b.MaxDepth;
}

void setViewport(RecompD3dPresenter *presenter, const D3D11_VIEWPORT &viewport)
{
    if (presenter->bound.has_viewport && viewportsEqual(presenter->bound.viewport, viewport)) return;
    presenter->context->RSSetViewports(1u, &viewport);
    presenter->bound.viewport = viewport;
    presenter->bound.has_viewport = true;
}

void unbindSrv(RecompD3dPresenter *presenter, ID3D11ShaderResourceView *view)
{
    bool bound = !presenter->bound.has_srvs;
    for (ID3D11ShaderResourceView *srv : presenter->bound.srvs) {
        if (srv == view) {
            bound = true;
            break;
        }
    }
    if (!bound) return;
    ID3D11ShaderResourceView *none[4]{};
    presenter->context->PSSetShaderResources(0u, 4u, none);
    std::memset(presenter->bound.srvs, 0, sizeof presenter->bound.srvs);
    presenter->bound.has_srvs = true;
}

bool compileCachedShader(
    const char *source, size_t size, const char *entry_point, const char *target,
    const D3D_SHADER_MACRO *defines, UINT flags, const char *label,
    ID3DBlob **blob, bool *from_cache = nullptr, bool bypass_cache = false);
template <typename Shader>
HRESULT createCachedShader(
    ID3D11Device *device,
    const char *source, size_t size, const char *entry_point, const char *target,
    const D3D_SHADER_MACRO *defines, UINT flags, const char *label,
    Shader **shader, ID3DBlob **out_blob = nullptr);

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
    return recompD3dScaledSize(guest, presenter->scale,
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
        ? recompD3dPresentClientWidth(presenter->widescreen, presenter->aspect_w, presenter->aspect_h,
            presenter->config.height)
        : mainWidth(presenter);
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
    invalidateBoundState(presenter);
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
    try {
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
    } catch (...) {
        return 0;
    }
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
    releaseCom(presenter->smaa_dsv);
    releaseCom(presenter->smaa_ds_write);
    releaseCom(presenter->smaa_ds_test);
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
    releaseCom(presenter->ao_linear_z_pixel);
    releaseCom(presenter->ao_linear_z_view);
    releaseCom(presenter->ao_linear_z_target);
    releaseCom(presenter->ao_linear_z_texture);
    presenter->ao_width = presenter->ao_height = presenter->ao_samples = 0u;
}

void releaseMotion(RecompD3dPresenter *presenter)
{
    releaseCom(presenter->motion_texture);
    releaseCom(presenter->motion_target);
    releaseCom(presenter->motion_view);
    releaseCom(presenter->motion_vertex_shader);
    releaseCom(presenter->motion_pixel);
    releaseCom(presenter->motion_debug_pixel);
    releaseCom(presenter->motion_buffer);
    releaseCom(presenter->motion_raster);
    releaseCom(presenter->motion_blend);
    releaseCom(presenter->motion_depth_state);
    presenter->motion_width = presenter->motion_height = presenter->motion_samples = 0u;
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
    invalidateBoundState(presenter);
    presenter->main_dirty = true;
    presenter->back_buffer_mips_valid = false;
    presenter->previous_frame_mips_valid = false;
    presenter->fingerprint_memo.clear();
    recomp_overlay_d3d11_shutdown();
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
    releaseMotion(presenter);
    for (auto &entry : presenter->raster_states) releaseCom(entry.state);
    presenter->raster_state_count = presenter->next_raster_state_slot = 0u;
    for (ID3D11Buffer *&cb : presenter->draw_constant_buffers) releaseCom(cb);
    releaseCom(presenter->constant_ring);
    for (UINT &slot : presenter->constant_last_offset) slot = ~0u;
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
        entry.has_linear_upload = false;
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
    releaseCom(presenter->context);
    if (keep_device) presenter->device = nullptr;
    else releaseCom(presenter->device);
}

void releasePresenter(RecompD3dPresenter *presenter, bool keep_device = false)
{
    releaseGraphics(presenter, keep_device);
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

/* Split draw constant blocks, each rounded to a 256-byte (16-constant) multiple
   for VSSetConstantBuffers1 / PSSetConstantBuffers1 offsetting. */
constexpr UINT kConstantRawBytes[4] = {
    kRecompD3dDrawCoreFloats * sizeof(float),
    kRecompD3dDrawProgramFloats * sizeof(float),
    kRecompD3dDrawLightingFloats * sizeof(float),
    kRecompD3dDrawExtraFloats * sizeof(float),
};
constexpr UINT kConstantSlotBytes[4] = {
    (kConstantRawBytes[0] + 255u) & ~255u,
    (kConstantRawBytes[1] + 255u) & ~255u,
    (kConstantRawBytes[2] + 255u) & ~255u,
    (kConstantRawBytes[3] + 255u) & ~255u,
};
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
    for (UINT &slot : presenter->constant_last_offset) slot = ~0u;
}

/* Writes only the active, changed draw constant blocks and binds them to the
   vertex, geometry, and pixel stages that read them. */
bool bindDrawConstants(RecompD3dPresenter *presenter, const RecompD3dDrawConstants &constants, bool need_gs)
{
    const float *const src[4] = {constants.core, constants.program, constants.lighting, constants.extra};
    float *const last[4] = {
        presenter->constant_last_core, presenter->constant_last_program,
        presenter->constant_last_lighting, presenter->constant_last_extra};
    const bool need_vs[4] = {true, constants.has_program, constants.has_lighting, constants.has_extra_vs};
    const bool need_ps[4] = {true, false, constants.has_pixel_lighting, constants.has_extra_ps};
    bool active[4]{};
    for (unsigned i = 0u; i < 4u; ++i) active[i] = need_vs[i] || need_ps[i];

    ID3D11Buffer *const ring = presenter->constant_ring;
    if (ring == nullptr) {
        for (unsigned i = 0u; i < 4u; ++i) {
            if (!active[i]) continue;
            ID3D11Buffer *const buffer = presenter->draw_constant_buffers[i];
            if (presenter->constant_last_offset[i] == ~0u ||
                std::memcmp(last[i], src[i], kConstantRawBytes[i]) != 0) {
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (FAILED(presenter->context->Map(buffer, 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)))
                    return false;
                std::memcpy(mapped.pData, src[i], kConstantRawBytes[i]);
                presenter->context->Unmap(buffer, 0u);
                std::memcpy(last[i], src[i], kConstantRawBytes[i]);
                presenter->constant_last_offset[i] = 0u;
            }
            if (need_vs[i] && (!presenter->bound.has_cb || presenter->bound.cb_vs_slot[i] != 0u)) {
                presenter->context->VSSetConstantBuffers(i, 1u, &buffer);
                presenter->bound.cb_vs_slot[i] = 0u;
            }
            if (need_ps[i] && (!presenter->bound.has_cb || presenter->bound.cb_ps_slot[i] != 0u)) {
                presenter->context->PSSetConstantBuffers(i, 1u, &buffer);
                presenter->bound.cb_ps_slot[i] = 0u;
            }
            if (i == 0u && need_gs && (!presenter->bound.has_cb || presenter->bound.cb_gs_slot != 0u)) {
                presenter->context->GSSetConstantBuffers(0u, 1u, &buffer);
                presenter->bound.cb_gs_slot = 0u;
            }
        }
        presenter->bound.has_cb = true;
        return true;
    }

    bool upload[4]{};
    UINT upload_bytes = 0u;
    for (unsigned i = 0u; i < 4u; ++i) {
        if (!active[i]) continue;
        if (presenter->constant_last_offset[i] == ~0u ||
            std::memcmp(last[i], src[i], kConstantRawBytes[i]) != 0) {
            upload[i] = true;
            upload_bytes += kConstantSlotBytes[i];
        }
    }
    const bool wrap = upload_bytes != 0u &&
        presenter->constant_ring_used + upload_bytes > kConstantRingBytes;
    if (wrap) {
        presenter->constant_ring_used = 0u;
        for (unsigned i = 0u; i < 4u; ++i) {
            presenter->constant_last_offset[i] = ~0u;
            presenter->bound.cb_vs_slot[i] = ~0u;
            presenter->bound.cb_ps_slot[i] = ~0u;
            upload[i] = active[i];
        }
        presenter->bound.cb_gs_slot = ~0u;
        presenter->bound.has_cb = false;
    }
    if (upload_bytes != 0u) {
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(presenter->context->Map(ring, 0u,
                wrap ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE, 0u, &mapped)))
            return false;
        auto *const dst_base = static_cast<uint8_t *>(mapped.pData);
        for (unsigned i = 0u; i < 4u; ++i) {
            if (!upload[i]) continue;
            const UINT offset = presenter->constant_ring_used;
            std::memcpy(dst_base + offset, src[i], kConstantRawBytes[i]);
            std::memcpy(last[i], src[i], kConstantRawBytes[i]);
            presenter->constant_last_offset[i] = offset;
            presenter->constant_ring_used += kConstantSlotBytes[i];
        }
        presenter->context->Unmap(ring, 0u);
    }
    for (unsigned i = 0u; i < 4u; ++i) {
        if (!active[i]) continue;
        const UINT slot = presenter->constant_last_offset[i];
        const UINT first = slot / 16u, count = kConstantSlotBytes[i] / 16u;
        if (need_vs[i] && (!presenter->bound.has_cb || presenter->bound.cb_vs_slot[i] != slot)) {
            presenter->context1->VSSetConstantBuffers1(i, 1u, &ring, &first, &count);
            presenter->bound.cb_vs_slot[i] = slot;
        }
        if (need_ps[i] && (!presenter->bound.has_cb || presenter->bound.cb_ps_slot[i] != slot)) {
            presenter->context1->PSSetConstantBuffers1(i, 1u, &ring, &first, &count);
            presenter->bound.cb_ps_slot[i] = slot;
        }
        if (i == 0u && need_gs && (!presenter->bound.has_cb || presenter->bound.cb_gs_slot != slot)) {
            presenter->context1->GSSetConstantBuffers1(0u, 1u, &ring, &first, &count);
            presenter->bound.cb_gs_slot = slot;
        }
    }
    presenter->bound.has_cb = true;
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
        recompD3dUnpacedRun() ? L"DOA2U Recomp (unpaced)" : kWindowTitle,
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
    swap_chain_desc.BufferCount = immediate ? 1u : 2u;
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
        if (SUCCEEDED(result)) result = chain->SetMaximumFrameLatency(1u);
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
    invalidateBoundState(presenter);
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
    presenter->main_dirty = true;
    presenter->back_buffer_mips_valid = false;
    presenter->previous_frame_mips_valid = false;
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
    presenter->bound.rtv = presenter->render_target_view;
    presenter->bound.dsv = presenter->depth_view;
    presenter->bound.has_targets = true;
    presenter->bound.viewport = viewport;
    presenter->bound.has_viewport = true;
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
    ID3D11ShaderResourceView *none = nullptr;
    context->OMSetRenderTargets(0u, nullptr, nullptr);
    context->IASetInputLayout(nullptr);
    context->GSSetShader(nullptr, nullptr, 0u);
    context->RSSetState(nullptr);
    context->OMSetDepthStencilState(nullptr, 0u);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    context->RSSetViewports(1u, &viewport);
    context->OMSetRenderTargets(1u, &target, nullptr);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->VSSetShader(presenter->vrr_vs, nullptr, 0u);
    context->PSSetShader(presenter->vrr_ps, nullptr, 0u);
    context->PSSetSamplers(0u, 1u, &presenter->vrr_sampler);
    context->PSSetShaderResources(0u, 1u, &source);
    context->Draw(3u, 0u);
    context->PSSetShaderResources(0u, 1u, &none);
    context->OMSetRenderTargets(0u, nullptr, nullptr);
    invalidateBoundState(presenter);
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
        result = createCachedShader(presenter->device,
            kFullscreenTriangleVsHlsl, sizeof kFullscreenTriangleVsHlsl - 1u,
            "vs", "vs_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "blit",
            &presenter->vrr_vs);
        if (SUCCEEDED(result)) {
            result = createCachedShader(presenter->device,
                kBlitPsHlsl, sizeof kBlitPsHlsl - 1u,
                "ps", "ps_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "blit",
                &presenter->vrr_ps);
        }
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

    if (!presenter->bound.has_targets ||
        presenter->bound.rtv != color_view ||
        presenter->bound.dsv != depth_view) {
        /* Clear can write a previously sampled target too. Switch the output
           before rebinding SRVs so sampling the previous output remains valid. */
        bool any_srv = !presenter->bound.has_srvs;
        for (ID3D11ShaderResourceView *srv : presenter->bound.srvs) {
            if (srv != nullptr) {
                any_srv = true;
                break;
            }
        }
        if (any_srv) {
            ID3D11ShaderResourceView *none[4]{};
            presenter->context->PSSetShaderResources(0u, 4u, none);
            std::memset(presenter->bound.srvs, 0, sizeof presenter->bound.srvs);
            presenter->bound.has_srvs = true;
        }
        presenter->context->OMSetRenderTargets(1u, &color_view, depth_view);
        presenter->bound.rtv = color_view;
        presenter->bound.dsv = depth_view;
        presenter->bound.has_targets = true;
    }
    const D3D11_VIEWPORT viewport = {
        0.0f, 0.0f, static_cast<float>(host_width), static_cast<float>(host_height),
        0.0f, 1.0f,
    };
    setViewport(presenter, viewport);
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
    if (presenter->motion.vectors && presenter->motion_scene && !presenter->motion_done) runMotion(presenter);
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
    if (clear.clear_color && !clear.target.offscreen) {
        presenter->ao_scene = presenter->ao_done = false;
        presenter->ao_fog = {};
        presenter->motion_scene = presenter->motion_done = false;
        presenter->motion_camera = {};
    }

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
        if (!clear.target.offscreen) presenter->main_dirty = true;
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
    // Present reports device removal; checking per clear costs a kernel call each.
    return RECOMP_D3D_PRESENTER_OK;
}

/* Compiled draw shaders, keyed by a hash of target, entry point and source. Shared
   by the boot precompile thread and the render worker; blobs live until exit. */
std::mutex compiled_shaders_lock;
thread_local bool precompiling; // the boot precompile thread, whose compiles hold up no frame
std::unordered_map<uint64_t, ID3DBlob *> compiled_shaders;

/* RECOMP_SHADER_CACHE keeps compiled draw shaders as <hash>.dxbc, so a later launch
   loads them at boot instead of compiling them in the middle of a fight. */
ID3DBlob *readCachedDxbc(const char *key_hex)
{
    std::vector<uint8_t> bytes;
    if (!recompD3dShaderCacheRead("dxbc", key_hex, bytes) || bytes.size() < 32u) return nullptr;
    uint32_t total = 0u;
    std::memcpy(&total, bytes.data() + 24u, sizeof total);
    // A DXBC container starts with its magic and states its own size at byte 24.
    if (std::memcmp(bytes.data(), "DXBC", 4u) != 0 || total != bytes.size()) return nullptr;
    ID3DBlob *blob = nullptr;
    if (FAILED(D3DCreateBlob(bytes.size(), &blob))) return nullptr;
    std::memcpy(blob->GetBufferPointer(), bytes.data(), bytes.size());
    return blob;
}

/* Keeps a blob for later lookups; the caller keeps its own reference. */
void rememberShader(uint64_t hash, ID3DBlob *blob)
{
    std::lock_guard<std::mutex> lock(compiled_shaders_lock);
    if (compiled_shaders.emplace(hash, blob).second) blob->AddRef();
}

unsigned loadCachedDrawShaders(const std::atomic<bool> *stop)
{
    if (!recompD3dShaderCacheEnabled()) return 0u;
    const std::vector<std::string> entries = recompD3dShaderCacheList("dxbc");
    unsigned loaded = 0u;
    for (const std::string &key : entries) {
        if (stop->load()) break;
        if (key.size() != 16u) continue;
        char *end = nullptr;
        const uint64_t hash = std::strtoull(key.c_str(), &end, 16);
        if (end != key.c_str() + key.size()) continue;
        ID3DBlob *blob = readCachedDxbc(key.c_str());
        if (blob == nullptr) continue;
        rememberShader(hash, blob);
        releaseCom(blob);
        ++loaded;
    }
    return loaded;
}

uint64_t shaderCacheHash(
    const char *source, size_t size, const char *entry_point, const char *target,
    const D3D_SHADER_MACRO *defines, UINT flags)
{
    uint64_t hash = 0xcbf29ce484222325ull;
    const auto mix = [&](const void *data, size_t len) {
        const auto *bytes = static_cast<const unsigned char *>(data);
        for (size_t i = 0u; i < len; ++i)
            hash = (hash ^ bytes[i]) * 0x100000001b3ull;
        hash = (hash ^ 0xffu) * 0x100000001b3ull;
    };
    const auto mixStr = [&](const char *text) {
        mix(text, std::strlen(text));
    };
    mixStr("doa2u-d3d11-shader-2");
    mixStr(target);
    mixStr(entry_point);
    mix(source, size);
    mix(&flags, sizeof flags);
    if (defines != nullptr) {
        for (const D3D_SHADER_MACRO *m = defines; m->Name != nullptr; ++m) {
            mixStr(m->Name);
            mixStr(m->Definition != nullptr ? m->Definition : "");
        }
    }
    return hash;
}

bool compileCachedShader(
    const char *source,
    size_t size,
    const char *entry_point,
    const char *target,
    const D3D_SHADER_MACRO *defines,
    UINT flags,
    const char *label,
    ID3DBlob **blob,
    bool *from_cache,
    bool bypass_cache)
{
    if (from_cache != nullptr) *from_cache = false;
    const uint64_t hash = shaderCacheHash(source, size, entry_point, target, defines, flags);
    const bool cache_enabled = recompD3dShaderCacheEnabled();
    const std::string key_hex = cache_enabled ? recompD3dShaderCacheHexKey(hash) : std::string{};
    if (!bypass_cache) {
        {
            std::lock_guard<std::mutex> lock(compiled_shaders_lock);
            const auto found = compiled_shaders.find(hash);
            if (found != compiled_shaders.end()) {
                *blob = found->second;
                (*blob)->AddRef();
                if (from_cache != nullptr) *from_cache = true;
                return true;
            }
        }
        if (cache_enabled && (*blob = readCachedDxbc(key_hex.c_str())) != nullptr) {
            rememberShader(hash, *blob);
            if (from_cache != nullptr) *from_cache = true;
            return true;
        }
    }

    ID3DBlob *errors = nullptr;
    const auto compile_start = std::chrono::steady_clock::now();
    const HRESULT result = D3DCompile(
        source,
        size,
        nullptr,
        defines,
        nullptr,
        entry_point,
        target,
        flags,
        0u,
        blob,
        &errors);
    // A compile on the render worker holds up the frame that needed it; the hash names its cache file.
    if (!precompiling && std::strcmp(label, "draw") == 0) {
        std::fprintf(stderr, "recomp d3d presenter: %s draw shader %s %016llx in %.1f ms\n",
            FAILED(result) ? "failed to compile" : "compiled", target, static_cast<unsigned long long>(hash),
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - compile_start).count());
    }
    if (FAILED(result)) {
        std::fprintf(
            stderr,
            "recomp d3d presenter: %s shader %s failed hr=0x%08lX %s\n",
            label,
            entry_point,
            static_cast<unsigned long>(result),
            errors != nullptr
                ? static_cast<const char *>(errors->GetBufferPointer())
                : "");
    }
    releaseCom(errors);
    if (SUCCEEDED(result)) {
        {
            std::lock_guard<std::mutex> lock(compiled_shaders_lock);
            auto it = compiled_shaders.find(hash);
            if (it != compiled_shaders.end()) {
                releaseCom(it->second);
                it->second = *blob;
                (*blob)->AddRef();
            } else {
                compiled_shaders.emplace(hash, *blob);
                (*blob)->AddRef();
            }
        }
        if (cache_enabled) {
            recompD3dShaderCacheWrite("dxbc", key_hex.c_str(),
                (*blob)->GetBufferPointer(), (*blob)->GetBufferSize());
        }
    }
    return SUCCEEDED(result);
}

template <typename Shader>
HRESULT createCachedShader(
    ID3D11Device *device,
    const char *source, size_t size, const char *entry_point, const char *target,
    const D3D_SHADER_MACRO *defines, UINT flags, const char *label,
    Shader **shader, ID3DBlob **out_blob)
{
    const auto create = [device, shader](ID3DBlob *blob) -> HRESULT {
        if constexpr (std::is_same_v<Shader, ID3D11VertexShader>) {
            return device->CreateVertexShader(
                blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, shader);
        } else if constexpr (std::is_same_v<Shader, ID3D11PixelShader>) {
            return device->CreatePixelShader(
                blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, shader);
        } else {
            return device->CreateGeometryShader(
                blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, shader);
        }
    };
    bool from_cache = false;
    ID3DBlob *blob = nullptr;
    if (!compileCachedShader(source, size, entry_point, target, defines, flags, label, &blob, &from_cache))
        return E_FAIL;
    HRESULT result = create(blob);
    if (FAILED(result) && from_cache) {
        releaseCom(blob);
        if (!compileCachedShader(source, size, entry_point, target, defines, flags, label, &blob, nullptr, true))
            return E_FAIL;
        result = create(blob);
    }
    if (SUCCEEDED(result) && out_blob != nullptr) *out_blob = blob;
    else releaseCom(blob);
    return result;
}

bool compileDrawShader(
    const char *source,
    const char *entry_point,
    const char *target,
    ID3DBlob **blob)
{
    return compileCachedShader(source, std::strlen(source), entry_point, target,
        nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "draw", blob);
}

/* Builds one boot key's exported shader into the shader cache. */
bool precompileBootShader(const RecompD3dDrawShaderKey &key)
{
    RecompD3dVertexLayout layout;
    std::string source;
    if (!recomp_d3d_draw_shader_source(key, layout, source)) return false;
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
        recomp_d3d_for_each_boot_shader(config, scaled, samples,
            [&](const RecompD3dDrawShaderKey &key, uint8_t output) {
                if (stop->load()) return false;
                // Output 1 is SDL_GPU's occlusion count; Direct3D 11 draws it with the plain shader.
                if (output == 0u) compiled += precompileBootShader(key);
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
        pipeline.projected_stages, pipeline.alpha_discard, pipeline.per_pixel_lighting};
    if (!recomp_d3d_draw_shader_source(key, layout, compiled_source)) {
        return false;
    }

    ID3DBlob *vertex_blob = nullptr;
    if (pipeline.sample_depth_bias && presenter->device->GetFeatureLevel() < D3D_FEATURE_LEVEL_10_1) {
        std::fprintf(stderr, "recomp d3d presenter: scaled MSAA depth bias requires feature level 10.1\n");
        return false;
    }
    HRESULT result = createCachedShader(
        presenter->device,
        compiled_source.data(),
        compiled_source.size(),
        "vs_main",
        "vs_4_0",
        nullptr,
        D3DCOMPILE_OPTIMIZATION_LEVEL3,
        "draw",
        &pipeline.vertex_shader,
        &vertex_blob);
    if (SUCCEEDED(result)) {
        result = createCachedShader(
            presenter->device,
            compiled_source.data(),
            compiled_source.size(),
            "ps_main",
            pipeline.sample_depth_bias ? "ps_4_1" : "ps_4_0",
            nullptr,
            D3DCOMPILE_OPTIMIZATION_LEVEL3,
            "draw",
            &pipeline.pixel_shader);
    }
    if (SUCCEEDED(result) && fvf == 0x42u && pipeline.program_count == 0u && !pipeline.coverage_only) {
        result = createCachedShader(
            presenter->device,
            compiled_source.data(),
            compiled_source.size(),
            "gs_main",
            "gs_4_0",
            nullptr,
            D3DCOMPILE_OPTIMIZATION_LEVEL3,
            "draw",
            &pipeline.geometry_shader);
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
    constant_desc.Usage = D3D11_USAGE_DYNAMIC;
    constant_desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    constant_desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    for (unsigned i = 0u; i < 4u; ++i) {
        constant_desc.ByteWidth = kConstantRawBytes[i];
        result = presenter->device->CreateBuffer(
            &constant_desc, nullptr, &presenter->draw_constant_buffers[i]);
        if (FAILED(result)) {
            return false;
        }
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
    bool alpha_discard = true, bool per_pixel_lighting = true)
{
    const uint32_t count = draw ? draw->program_count : 0u;
    const bool scaled_bias = draw && presenter->scale != 1.0f &&
        (!draw->target.offscreen || (draw->target.color.width == presenter->config.width &&
            draw->target.color.height == presenter->config.height)) &&
        draw->slope_scaled_depth_bias != 0.0f;
    const bool projected = draw && draw->projected_stage_count != 0u;
    if (count > RECOMP_D3D_BOOT_PROGRAM_TOKENS || (count != 0u && draw->program == nullptr)) return nullptr;
    for (uint32_t i = 0u; i < presenter->draw_pipeline_count; ++i) {
        DrawPipeline &pipeline = presenter->draw_pipelines[i];

        if (pipeline.used && pipeline.fvf == fvf && pipeline.program_count == count &&
            pipeline.coverage_only == coverage_only &&
            pipeline.scaled_depth_bias == scaled_bias &&
            pipeline.projected_stages == projected &&
            pipeline.alpha_discard == alpha_discard &&
            pipeline.per_pixel_lighting == per_pixel_lighting &&
            (!count || std::memcmp(pipeline.program, draw->program->tokens, count * 16u) == 0)) {
            return pipeline.failed ? nullptr : &pipeline;
        }
    }
    /* The portrait addition pushed distinct FVFs past the fixed slot count,
       which used to reject every later FVF for the whole run. Evict the
       oldest slot FIFO, matching the blend-state cache, and rebuild it. */
    DrawPipeline &pipeline =
        presenter->draw_pipelines[presenter->next_draw_pipeline_slot];
    releaseCached(presenter->bound.input_layout, pipeline.input_layout, &presenter->bound.has_input_layout);
    releaseCached(presenter->bound.vs, pipeline.vertex_shader);
    releaseCached(presenter->bound.ps, pipeline.pixel_shader);
    releaseCached(presenter->bound.gs, pipeline.geometry_shader, &presenter->bound.has_gs);
    presenter->next_draw_pipeline_slot =
        (presenter->next_draw_pipeline_slot + 1u) % kDrawPipelineSlots;
    if (presenter->draw_pipeline_count < kDrawPipelineSlots) {
        ++presenter->draw_pipeline_count;
    }
    pipeline.fvf = fvf;
    pipeline.coverage_only = coverage_only;
    pipeline.scaled_depth_bias = scaled_bias;
    pipeline.sample_depth_bias = scaled_bias && presenter->msaa > 1u;
    pipeline.projected_stages = projected;
    pipeline.alpha_discard = alpha_discard;
    pipeline.per_pixel_lighting = per_pixel_lighting;
    pipeline.program_count = count;
    if (count) std::memcpy(pipeline.program, draw->program->tokens, count * 16u);
    pipeline.used = true;
    pipeline.failed = !createDrawPipeline(presenter, fvf, pipeline);
    return pipeline.failed ? nullptr : &pipeline;
}

constexpr UINT kDynamicBufferMinBytes = 4u * 1024u * 1024u;
constexpr UINT kDynamicBufferMaxBytes = 64u * 1024u * 1024u;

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
    if (required > kDynamicBufferMaxBytes) {
        return false;
    }

    UINT size = capacity != 0u ? capacity : 4096u;
    while (size < required) {
        if (size >= kDynamicBufferMaxBytes / 2u) {
            size = kDynamicBufferMaxBytes;
            break;
        }
        size *= 2u;
    }

    if (*buffer != nullptr && presenter->bound.vb == *buffer) presenter->bound.vb = nullptr;
    releaseCached(presenter->bound.ib, *buffer);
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
    const uint64_t grown = static_cast<uint64_t>(size) * 4u;
    const uint64_t capped = grown > kDynamicBufferMaxBytes ? kDynamicBufferMaxBytes : grown;
    const uint64_t target = (std::max)(static_cast<uint64_t>(size),
        (std::max)(capped, static_cast<uint64_t>(kDynamicBufferMinBytes)));
    if (target > kDynamicBufferMaxBytes ||
        !ensureDynamicBuffer(presenter, buffer, capacity, static_cast<UINT>(target), bind_flags)) {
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
        return D3D11_COMPARISON_LESS_EQUAL;
    default: {
        static bool warned;
        if (!warned) {
            warned = true;
            std::fprintf(stderr, "recomp d3d presenter: unknown compare func %d; using LESS_EQUAL\n",
                static_cast<int>(func));
        }
        return D3D11_COMPARISON_LESS_EQUAL;
    }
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
        return D3D11_STENCIL_OP_KEEP;
    default: {
        static bool warned;
        if (!warned) {
            warned = true;
            std::fprintf(stderr, "recomp d3d presenter: unknown stencil op %d; using KEEP\n",
                static_cast<int>(op));
        }
        return D3D11_STENCIL_OP_KEEP;
    }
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
    releaseCached(presenter->bound.depth_state, entry.state);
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
        return D3D11_BLEND_ONE;
    default: {
        static bool warned;
        if (!warned) {
            warned = true;
            std::fprintf(stderr, "recomp d3d presenter: unknown blend factor %d; using ONE\n",
                static_cast<int>(factor));
        }
        return D3D11_BLEND_ONE;
    }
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
        return D3D11_BLEND_OP_ADD;
    default: {
        static bool warned;
        if (!warned) {
            warned = true;
            std::fprintf(stderr, "recomp d3d presenter: unknown blend op %d; using ADD\n",
                static_cast<int>(op));
        }
        return D3D11_BLEND_OP_ADD;
    }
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

RecompD3dDrawTextureTally draw_texture_tally;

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
    bool previous_frame = false,
    bool want_mips = true)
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
    bool &mips_valid =
        previous_frame ? presenter->previous_frame_mips_valid : presenter->back_buffer_mips_valid;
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
        mips_valid = false;
    }
    /* Present refreshes the previous frame; until the first one, use this frame. */
    if (previous_frame && !created) {
        if (mips && want_mips && !mips_valid) {
            unbindSrv(presenter, sample);
            presenter->context->GenerateMips(sample);
            mips_valid = true;
        }
        return sample;
    }
    if (!previous_frame && !created && !presenter->main_dirty) {
        if (mips && want_mips && !mips_valid) {
            unbindSrv(presenter, sample);
            presenter->context->GenerateMips(sample);
            mips_valid = true;
        }
        return sample;
    }
    /* Sampling observes the current render buffer at this draw, even if the
       preceding draw sampled an older copy. Keep the copy outside the FIFO. */
    unbindSrv(presenter, sample);
    copyGuestBuffer(presenter, copy);
    if (!previous_frame) presenter->main_dirty = false;
    if (mips && want_mips) {
        presenter->context->GenerateMips(sample);
        mips_valid = true;
    } else {
        mips_valid = false;
    }
    return sample;
}

/* Xbox D3DTADDRESS WRAP..BORDER (1..4) share D3D11's values and CLAMPTOEDGE
   clamps. The casino Zack sprite draws V 0..2 with CLAMP; wrap shows it twice. */
ID3D11SamplerState *lookupDrawSampler(RecompD3dPresenter *presenter,
    uint32_t address_u, uint32_t address_v, bool point_min_filter, bool point_mag_filter,
    bool point_mip_filter, float bias, uint32_t address_w = 1u)
{
    const auto host = [](uint32_t mode) {
        if (mode == 5u) return D3D11_TEXTURE_ADDRESS_CLAMP;
        if (mode >= 1u && mode <= 4u) return static_cast<D3D11_TEXTURE_ADDRESS_MODE>(mode);
        if (mode != 0u) {
            static bool warned;
            if (!warned) {
                warned = true;
                std::fprintf(stderr, "recomp d3d presenter: unknown texture address mode %u; using WRAP\n",
                    mode);
            }
        }
        return D3D11_TEXTURE_ADDRESS_WRAP;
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
    releaseCachedArray(presenter->bound.samplers, entry.state);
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
    releaseCachedArray(presenter->bound.srvs, entry.view, &presenter->bound.has_srvs);
    entry.view = view;
}

/* 2D draws (pretransformed vertices: menus, fonts, the HUD) may take a copy
   of their texture redrawn larger by texture_upscale.cpp, as the Vulkan
   renderer does; only 32-bit swizzled art qualifies (A8R8G8B8 and P8). */
ID3D11ShaderResourceView *lookupTexture(
    RecompD3dPresenter *presenter,
    const RecompD3dTextureSample &sample)
{
    const RecompD3dTextureDesc &desc = sample.desc;
    RecompD3dTextureLookupInfo info{};
    if (!recompD3dPrepareTextureLookup(sample, D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION,
            D3D11_REQ_TEXTURE3D_U_V_OR_W_DIMENSION, info)) {
        return nullptr;
    }
    const bool volume = info.volume, palettized = info.palettized;
    const bool linear_bgra = info.linear_bgra, compressed = info.compressed;
    const uint32_t levels = info.levels;

    if (sample.is_backbuffer) {
        ID3D11ShaderResourceView *view =
            lookupBackBufferTexture(presenter, desc, sample.is_front_buffer);
        static bool reported;
        if (view == nullptr && !reported) {
            reported = true;
            std::fprintf(stderr, "recomp d3d: frame-buffer texture %ux%u format=0x%x has no host view;"
                " the draw samples nothing\n", desc.width, desc.height, desc.format_byte);
        }
        return view;
    }

    if (palettized && (sample.palette_bytes == nullptr || sample.palette_byte_count != kPaletteBytes)) {
        return nullptr;
    }

    if (RenderTargetEntry *entry = findRenderTarget(presenter, desc)) {
        // Full-frame effects sample one target many times per frame; resolve after writes only.
        if (entry->multisampled && !entry->resolved) {
            unbindSrv(presenter, entry->sample_view);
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
    if (linear_bgra && !recompD3dValidateLinearBgra(desc, sample.bytes, sample.byte_count,
            D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)) {
        return nullptr;
    }
    const uint32_t scale = sample.pretransformed && !volume && !compressed && !linear_bgra && !desc.linear &&
            !recomp_texture_upscale_excluded(desc.data) &&
            hostTextureFormat(desc.format_byte) == DXGI_FORMAT_B8G8R8A8_UNORM &&
            desc.width * 4u <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
            desc.height * 4u <= D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION
        ? recomp_texture_upscale_factor(desc.width, desc.height) : 1u;
    const auto cached = presenter->texture_index.equal_range(desc.data);
    const bool two_d = sample.pretransformed;
    const uint32_t prompt_gen = recomp_playstation_buttons_generation();
    const bool fingerprinted = !linear_bgra && sample.bytes != nullptr;
    const uint64_t fingerprint = sample.bytes != nullptr
        ? (linear_bgra ? recompD3dTextureFingerprint(sample.bytes, sample.byte_count)
                       : presenter->fingerprint_memo.lookup(sample.bytes, sample.byte_count))
        : 0u;
    const bool can_pack_key = !volume && !desc.linear && !desc.depth &&
        !desc.render_target && (!palettized || sample.palette_bytes != nullptr) &&
        sample.bytes != nullptr && sample.byte_count != 0u;
    const auto computePackKey = [&]() -> uint64_t {
        if (!can_pack_key) return 0u;
        const uint32_t level0 =
            recomp_texture_pack_level0_bytes(desc.format_byte, desc.width, desc.height);
        if (level0 == 0u || level0 > sample.byte_count) return 0u;
        return recomp_texture_pack_key(desc.format_byte, desc.width, desc.height,
            sample.bytes, level0, palettized ? sample.palette_bytes : nullptr);
    };
    bool reused_prompt_rule = false;
    uint64_t cached_pack_key = 0u;
    for (auto it = cached.first; it != cached.second; ++it) {
        TextureEntry &entry = presenter->textures[it->second];

        if (entry.format_byte == desc.format_byte &&
            entry.width == desc.width && entry.height == desc.height && entry.volume_depth == desc.volume_depth &&
            entry.mip_levels == levels && entry.scale == scale && entry.two_d == two_d &&
            (!palettized || std::memcmp(entry.palette, sample.palette_bytes, kPaletteBytes) == 0)) {
            if (fingerprinted && entry.fingerprint != fingerprint) {
                static unsigned reported;
                if (reported < 32u) {
                    ++reported;
                    std::fprintf(stderr, "recomp d3d presenter: texels changed data=0x%08X "
                        "fmt=0x%02X size=%ux%u\n", desc.data, desc.format_byte, desc.width, desc.height);
                }
                unindexTexture(presenter, it->second);
                releaseCachedArray(presenter->bound.srvs, entry.view, &presenter->bound.has_srvs);
                entry.has_linear_upload = false;
                entry.used = false;
                break;
            }
            if (two_d && entry.prompt_generation != prompt_gen) {
                if (!entry.prompt_checked && can_pack_key &&
                    !recomp_texture_pack_dumping() && recomp_playstation_buttons_replacing()) {
                    cached_pack_key = computePackKey();
                    entry.prompt_checked = true;
                    entry.prompt_rule = cached_pack_key != 0u &&
                        recomp_playstation_buttons_has_rule(cached_pack_key);
                    if (!entry.prompt_rule) entry.prompt_generation = prompt_gen;
                }
                if (entry.prompt_rule) {
                    reused_prompt_rule = true;
                    unindexTexture(presenter, it->second);
                    releaseCachedArray(presenter->bound.srvs, entry.view, &presenter->bound.has_srvs);
                    entry.has_linear_upload = false;
                    entry.used = false;
                    break;
                }
            }
            if (linear_bgra) {
                if (!entry.has_linear_upload ||
                    entry.last_linear_bytes != sample.bytes ||
                    entry.last_linear_byte_count != sample.byte_count ||
                    entry.last_linear_fingerprint != fingerprint ||
                    entry.last_linear_present != presenter->present_count) {
                    ID3D11Resource *resource = nullptr;
                    entry.view->GetResource(&resource);
                    presenter->context->UpdateSubresource(
                        resource, 0u, nullptr, sample.bytes, desc.pitch, 0u);
                    releaseCom(resource);
                    entry.last_linear_bytes = sample.bytes;
                    entry.last_linear_byte_count = sample.byte_count;
                    entry.last_linear_fingerprint = fingerprint;
                    entry.last_linear_present = presenter->present_count;
                    entry.has_linear_upload = true;
                }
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
    if (format == DXGI_FORMAT_UNKNOWN || sample.bytes == nullptr ||
        sample.byte_count == 0u || (desc.linear && !linear_bgra)) {
        return nullptr;
    }

    /* The key is only worth hashing when a pack or 2D button prompt can change the result. */
    uint64_t pack_key = cached_pack_key;
    if (pack_key == 0u && can_pack_key &&
        (recomp_texture_pack_replacing() || recomp_texture_pack_dumping() ||
            (two_d && recomp_playstation_buttons_replacing()))) {
        pack_key = computePackKey();
    }

    uint64_t upscale_job = 0u;
    bool upscale_inline = false;
    const auto storeTexture = [&](ID3D11ShaderResourceView *view, bool prompt_rule, bool prompt_checked) -> ID3D11ShaderResourceView * {
        // ponytail: FIFO eviction; track recent use if upload churn is costly.
        const uint32_t slot = presenter->next_texture_slot;
        TextureEntry &entry = presenter->textures[slot];
        if (entry.used) unindexTexture(presenter, slot);
        releaseCachedArray(presenter->bound.srvs, entry.view, &presenter->bound.has_srvs);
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
        if (palettized) std::memcpy(entry.palette, sample.palette_bytes, kPaletteBytes);
        entry.fingerprint = fingerprint;
        entry.scale = scale;
        entry.two_d = two_d;
        entry.prompt_rule = prompt_rule;
        entry.prompt_checked = prompt_checked;
        entry.prompt_generation = prompt_gen;
        entry.upscale_job = upscale_job;
        entry.last_linear_bytes = linear_bgra ? sample.bytes : nullptr;
        entry.last_linear_byte_count = linear_bgra ? sample.byte_count : 0u;
        entry.last_linear_fingerprint = linear_bgra ? fingerprint : 0u;
        entry.last_linear_present = presenter->present_count;
        entry.has_linear_upload = linear_bgra;
        entry.view = view;
        try {
            presenter->texture_index.emplace(desc.data, slot);
        } catch (const std::bad_alloc &) {
            presenter->upscaler.cancel(entry.upscale_job);
            entry.upscale_job = 0u;
            releaseCachedArray(presenter->bound.srvs, entry.view, &presenter->bound.has_srvs);
            entry.has_linear_upload = false;
            entry.used = false;
            return nullptr;
        }
        // Without an upscaler thread the copy is already done; a queued one waits for a later draw.
        if (upscale_inline && entry.upscale_job != 0u) swapUpscaled(presenter, entry);
        return entry.view;
    };

    /* A replacement image wins over the guest copy and over xBRZ. A PNG gets
       a generated host mip chain; a DDS keeps the levels it carries. A
       PlayStation pad's built-in button art stands in when there is no pack
       image, or when the pack image fails to upload. A dump
       records the guest texture, so it skips the art. */
    for (const bool from_pack : {true, false}) {
        if (pack_key == 0u || (!from_pack && (!two_d || recomp_texture_pack_dumping()))) break;
        RecompTexturePackImage replacement;
        if (from_pack ? !recomp_texture_pack_find(pack_key, replacement)
                      : !recomp_playstation_buttons_image(pack_key, desc.width, desc.height, replacement))
            continue;
        if (!replacement.levels.empty() && replacement.width != 0u && replacement.height != 0u) {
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
                        return storeTexture(pack_view, !from_pack, true);
                    }
                    releaseCom(pack_view);
                }
            }
            if (from_pack) recomp_texture_pack_reject(pack_key);
            else recompD3dReportPlayStationButtonFailure(pack_key);
        }
    }

    if (pack_key != 0u && recomp_texture_pack_dumping())
        recomp_texture_pack_dump(pack_key, desc.format_byte, desc.width, desc.height, levels,
            sample.bytes, sample.byte_count, palettized ? sample.palette_bytes : nullptr);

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
        if (!recompD3dUnswizzleVolumeRgba(sample.bytes, desc, unswizzled)) return nullptr;
        initial.pSysMem = unswizzled.data();
        initial.SysMemPitch = desc.width * 4u;
        initial.SysMemSlicePitch = desc.width * desc.height * 4u;
    } else if (linear_bgra) {
        initial.pSysMem = sample.bytes;
        initial.SysMemPitch = desc.pitch;
    } else if (palettized || recompD3dIsSwizzledTextureFormat(desc.format_byte)) {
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
                static_cast<uint64_t>(guest.offset) + guest.bytes > sample.byte_count) {
                return nullptr;
            }
            total += static_cast<uint64_t>(guest.width) * guest.height * host_texel;
        }
        unswizzled.resize(static_cast<size_t>(total));
        size_t at = 0u;
        for (uint32_t level = 0u; level < levels; ++level) {
            RecompD3dTextureLevel guest{};
            if (!recomp_d3d_texture_uncompressed_level(&desc, level, &guest)) return nullptr;
            const auto *source = static_cast<const uint8_t *>(sample.bytes) + guest.offset;
            uint8_t *destination = unswizzled.data() + at;
            const size_t texels = static_cast<size_t>(guest.width) * guest.height;
            if (palettized) {
                std::vector<uint8_t> indices(texels);
                if (!recomp_d3d_texture_unswizzle(source, indices.data(), guest.width, guest.height, 1u)) {
                    return nullptr;
                }
                const auto *palette = static_cast<const uint8_t *>(sample.palette_bytes);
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
            subresources[level].pSysMem = static_cast<const uint8_t *>(sample.bytes) + offset;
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

    const bool guest_prompt_checked = reused_prompt_rule || !two_d || !can_pack_key ||
        (pack_key != 0u && !recomp_texture_pack_dumping());
    const bool guest_prompt_rule = reused_prompt_rule ||
        (pack_key != 0u && two_d && !recomp_texture_pack_dumping() &&
            recomp_playstation_buttons_has_rule(pack_key));
    return storeTexture(view, guest_prompt_rule, guest_prompt_checked);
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
    releaseCached(presenter->bound.blend_state, entry.state);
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
    releaseCached(presenter->bound.raster, entry.state);
    entry = {cull, bias, slope, state};
    presenter->next_raster_state_slot = (presenter->next_raster_state_slot + 1u) % kRasterStateSlots;
    if (presenter->raster_state_count < kRasterStateSlots) ++presenter->raster_state_count;
    return state;
}

struct DrawTextureReleaser {
    void operator()(ID3D11ShaderResourceView *view) const
    {
        if (view != nullptr) view->Release();
    }
};

struct ResolvedDrawTextures {
    ID3D11ShaderResourceView *texture = nullptr;
    ID3D11ShaderResourceView *mask = nullptr;
    ID3D11ShaderResourceView *bump = nullptr;
    std::unique_ptr<ID3D11ShaderResourceView, DrawTextureReleaser> retained_texture;
    std::unique_ptr<ID3D11ShaderResourceView, DrawTextureReleaser> retained_mask;
};

RecompD3dPresenterError validateDraw(
    const RecompD3dPresenterDrawCommand &draw,
    RecompD3dVertexLayout &layout,
    D3D11_PRIMITIVE_TOPOLOGY &topology)
{
    const RecompD3dPresenterError common = recompD3dValidateDrawCommon(
        draw, D3D11_MIP_LOD_BIAS_MIN, D3D11_MIP_LOD_BIAS_MAX, layout);
    if (common != RECOMP_D3D_PRESENTER_OK) return common;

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
    case 7u:
        if (draw.triangle_count > kRecompD3dMaxFanTriangles || draw.triangle_count + 2u > draw.index_count)
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        /* D3D11 has no triangle fan; expanded to a list in submitDraw. */
        topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        break;
    default:
        topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        break;
    }
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError resolveDrawTextures(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterDrawCommand &draw,
    const RecompD3dVertexLayout &layout,
    ResolvedDrawTextures &resolved)
{
    return recompD3dResolveDrawTextures(
        draw, layout,
        [presenter](const RecompD3dTextureSample &sample) {
            return lookupTexture(presenter, sample);
        },
        [&resolved](ID3D11ShaderResourceView *view) {
            view->AddRef();
            resolved.retained_texture.reset(view);
        },
        [&resolved](ID3D11ShaderResourceView *view) {
            view->AddRef();
            resolved.retained_mask.reset(view);
        },
        resolved.texture, resolved.mask, resolved.bump);
}

RecompD3dPresenterError bindDrawState(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterDrawCommand &draw,
    const DrawPipeline *pipeline,
    D3D11_PRIMITIVE_TOPOLOGY topology,
    UINT vertex_offset,
    UINT index_offset,
    bool geometry_line,
    const ResolvedDrawTextures &textures,
    const D3D11_RECT &scissor)
{
    auto *const context = presenter->context;
    BoundState &bound = presenter->bound;
    const UINT stride = draw.vertex_stride;

    if (!bound.has_input_layout || bound.input_layout != pipeline->input_layout) {
        context->IASetInputLayout(pipeline->input_layout);
        bound.input_layout = pipeline->input_layout;
        bound.has_input_layout = true;
    }
    if (bound.vb != presenter->draw_vertex_buffer || bound.vb_stride != stride ||
        bound.vb_offset != vertex_offset) {
        context->IASetVertexBuffers(
            0u, 1u, &presenter->draw_vertex_buffer, &stride, &vertex_offset);
        bound.vb = presenter->draw_vertex_buffer;
        bound.vb_stride = stride;
        bound.vb_offset = vertex_offset;
    }
    if (bound.ib != presenter->draw_index_buffer || bound.ib_offset != index_offset) {
        context->IASetIndexBuffer(
            presenter->draw_index_buffer, DXGI_FORMAT_R16_UINT, index_offset);
        bound.ib = presenter->draw_index_buffer;
        bound.ib_offset = index_offset;
    }
    if (bound.topology != topology) {
        context->IASetPrimitiveTopology(topology);
        bound.topology = topology;
    }
    if (bound.vs != pipeline->vertex_shader) {
        context->VSSetShader(pipeline->vertex_shader, nullptr, 0u);
        bound.vs = pipeline->vertex_shader;
    }
    ID3D11GeometryShader *const gs = geometry_line ? pipeline->geometry_shader : nullptr;
    if (!bound.has_gs || bound.gs != gs) {
        context->GSSetShader(gs, nullptr, 0u);
        bound.gs = gs;
        bound.has_gs = true;
    }
    if (bound.ps != pipeline->pixel_shader) {
        context->PSSetShader(pipeline->pixel_shader, nullptr, 0u);
        bound.ps = pipeline->pixel_shader;
    }

    const bool volume = draw.texture.volume_depth != 0u;
    ID3D11ShaderResourceView *views[4] = {
        volume ? nullptr : textures.texture, textures.mask, textures.bump,
        volume ? textures.texture : nullptr};
    if (!bound.has_srvs || std::memcmp(bound.srvs, views, sizeof views) != 0) {
        context->PSSetShaderResources(0u, 4u, views);
        std::memcpy(bound.srvs, views, sizeof views);
        bound.has_srvs = true;
    }

    ID3D11SamplerState *sampler =
        draw.four_tap_filter || draw.has_alpha_mask ||
                (draw.program_count && (!draw.address_u || !draw.address_v))
            ? presenter->filter_sampler
            : lookupDrawSampler(presenter, draw.address_u, draw.address_v,
                draw.point_min_filter, draw.point_mag_filter, draw.point_mip_filter,
                draw.mip_lod_bias, volume ? draw.address_w : 1u);
    if (sampler == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    // Bind before the next lookup, which may evict this cache entry.
    if (bound.samplers[0] != sampler) {
        context->PSSetSamplers(0u, 1u, &sampler);
        bound.samplers[0] = sampler;
    }
    sampler = draw.program_alpha_mask ? presenter->program_mask_sampler
            : draw.has_reflection || draw.distortion || draw.stage1_alpha_mask || draw.bump_env
                || draw.projected_stage_count != 0u
            ? lookupDrawSampler(presenter, draw.reflection_address_u,
                draw.reflection_address_v, false, false, draw.reflection_point_mip_filter,
                draw.reflection_mip_lod_bias)
            : presenter->filter_sampler;
    if (sampler == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    if (bound.samplers[1] != sampler) {
        context->PSSetSamplers(1u, 1u, &sampler);
        bound.samplers[1] = sampler;
    }
    if (draw.bump_env || draw.reflection_stage2 || draw.projected_stage_count != 0u) {
        sampler = draw.reflection_stage2 || draw.projected_stage_count != 0u
            ? lookupDrawSampler(presenter, draw.reflection_stage2_address_u, draw.reflection_stage2_address_v,
                false, false, draw.reflection_stage2_point_mip_filter, draw.reflection_stage2_mip_lod_bias)
            : lookupDrawSampler(presenter, draw.bump_address_u, draw.bump_address_v, false, false, false, 0.0f);
        if (sampler == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        if (bound.samplers[2] != sampler) {
            context->PSSetSamplers(2u, 1u, &sampler);
            bound.samplers[2] = sampler;
        }
    }

    ID3D11RasterizerState *raster = lookupRasterState(presenter,
        geometry_line ? RECOMP_D3D_CULL_NONE : draw.cull_mode, draw.depth_bias,
        pipeline->scaled_depth_bias ? 0.0f : draw.slope_scaled_depth_bias);
    if (raster == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    if (bound.raster != raster) {
        context->RSSetState(raster);
        bound.raster = raster;
    }
    if (!bound.has_scissor ||
        bound.scissor.left != scissor.left || bound.scissor.top != scissor.top ||
        bound.scissor.right != scissor.right || bound.scissor.bottom != scissor.bottom) {
        context->RSSetScissorRects(1u, &scissor);
        bound.scissor = scissor;
        bound.has_scissor = true;
    }

    ID3D11DepthStencilState *depth_state = lookupDepthState(presenter, draw.depth);
    if (depth_state == nullptr) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    if (bound.depth_state != depth_state || bound.stencil_ref != draw.depth.stencil_ref) {
        context->OMSetDepthStencilState(depth_state, draw.depth.stencil_ref);
        bound.depth_state = depth_state;
        bound.stencil_ref = draw.depth.stencil_ref;
    }

    float blend_factor[4];
    recompD3dBlendConstant(draw.blend, blend_factor);
    ID3D11BlendState *blend_state = lookupBlendState(presenter, draw.blend);
    if (blend_state == nullptr) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    if (bound.blend_state != blend_state ||
        std::memcmp(bound.blend_factor, blend_factor, sizeof blend_factor) != 0) {
        context->OMSetBlendState(blend_state, blend_factor, 0xffffffffu);
        bound.blend_state = blend_state;
        std::memcpy(bound.blend_factor, blend_factor, sizeof blend_factor);
    }
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError submitDraw(
    RecompD3dPresenter *presenter,
    const RecompD3dPresenterDrawCommand &draw, bool coverage_only = false)
{
    const bool geometry_line = recomp_d3d_draw_geometry_line(draw);
    RecompD3dVertexLayout layout{};
    D3D11_PRIMITIVE_TOPOLOGY topology = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
    const RecompD3dPresenterError valid = validateDraw(draw, layout, topology);
    if (valid != RECOMP_D3D_PRESENTER_OK) return valid;

    const bool sub_viewport = draw.has_transform && !draw.program_count && draw.viewport[2] > 0.0f;

    // Before the layer this draw starts, so ambient occlusion cannot touch it.
    // A coverage probe writes nothing and runs inside an occlusion query.
    if (!coverage_only) {
        recompD3dAoDrawBoundary(presenter->ao, presenter->ao_scene, presenter->ao_done,
            presenter->ao_projection, presenter->ao_fog, draw, layout, [presenter] { runAo(presenter); });
        recompD3dMotionDrawBoundary(presenter->motion.vectors, presenter->motion_scene,
            presenter->motion_done, presenter->motion_camera, presenter->motion_jitter,
            mainWidth(presenter), mainHeight(presenter), presenter->config.width,
            presenter->config.height, draw, layout, [presenter] { runMotion(presenter); });
    }

    if (!ensureSharedDrawState(presenter)) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }

    const bool alpha_discard = recomp_d3d_draw_uses_discard(draw);
    const bool per_pixel_lighting = recomp_d3d_draw_uses_per_pixel_lighting(draw);
    const DrawPipeline *pipeline = lookupDrawPipeline(presenter, draw.fvf, &draw, coverage_only,
        alpha_discard, per_pixel_lighting);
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

    const auto *source_indices =
        static_cast<const uint16_t *>(draw.index_bytes);
    UINT draw_index_count = draw.index_count;
    static uint16_t fan_indices[3u * kRecompD3dMaxFanTriangles];
    const void *upload_indices = draw.index_bytes;

    if (draw.primitive_type == 7u) {
        if (!recompD3dExpandFanIndices(source_indices, draw.index_count, draw.triangle_count, fan_indices))
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        draw_index_count = draw.triangle_count * 3u;
        upload_indices = fan_indices;
    }

    ResolvedDrawTextures textures;
    const RecompD3dPresenterError texture_result =
        resolveDrawTextures(presenter, draw, layout, textures);
    if (texture_result != RECOMP_D3D_PRESENTER_OK) {
        return texture_result;
    }
    /* Observation only: bind counts say what the guest selected, not what a
       draw actually consumed, and only the latter can explain the frame. */
    if (!coverage_only) recompD3dCountDrawTexture(draw_texture_tally, draw, textures.texture != nullptr);

    const D3D11_VIEWPORT whole = presenter->bound.viewport;
    RecompD3dDrawConstants draw_constants;
    {
        RecompD3dDrawTargetState target{};
        if (presenter->bound.has_viewport) {
            target.viewport[0] = whole.TopLeftX;
            target.viewport[1] = whole.TopLeftY;
            target.viewport[2] = whole.Width;
            target.viewport[3] = whole.Height;
            target.viewport[4] = whole.MinDepth;
            target.viewport[5] = whole.MaxDepth;
        }
        target.scale_x = presenter->target_scale_x;
        target.scale_y = presenter->target_scale_y;
        if (recompD3dMotionJitters(presenter->motion.jitter,
                presenter->visibility_active != nullptr, draw, layout)) {
            target.jitter[0] = presenter->motion_jitter[0];
            target.jitter[1] = presenter->motion_jitter[1];
        }
        if (!recomp_d3d_draw_constants(draw, layout, target, textures.texture != nullptr,
                pipeline->scaled_depth_bias, draw_constants)) {
            return RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND;
        }
    }

    const UINT index_size = draw_index_count * 2u;
    UINT index_offset = 0u;
    if (!uploadRing(presenter, &presenter->draw_index_buffer,
            presenter->draw_index_capacity, presenter->draw_index_used,
            upload_indices, index_size, D3D11_BIND_INDEX_BUFFER, index_offset) ||
        !bindDrawConstants(presenter, draw_constants, geometry_line)) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }

    const RecompD3dPresenterError bind_result = bindDrawState(
        presenter, draw, pipeline, topology, vertex_offset, index_offset,
        geometry_line, textures, scissor);
    if (bind_result != RECOMP_D3D_PRESENTER_OK) {
        return bind_result;
    }

    /* D3D8 maps clip space onto the viewport and clips there, so a sub-rect
       viewport (the select-screen portrait) must not reach the full target. */
    if (sub_viewport) {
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
        setViewport(presenter, guest);
    }
    presenter->context->DrawIndexed(draw_index_count, 0u, 0);
    if (geometry_line) {
        presenter->context->GSSetShader(nullptr, nullptr, 0u);
        presenter->bound.gs = nullptr;
        presenter->bound.has_gs = true;
    }
    if (sub_viewport) setViewport(presenter, whole);
    if (coverage_only) return RECOMP_D3D_PRESENTER_OK;
    if (!draw.target.offscreen) presenter->main_dirty = true;
    ++presenter->draw_count;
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

void writeBackBufferBmp(
    RecompD3dPresenter *presenter, const char *path, uint32_t present_count,
    ID3D11Texture2D *source = nullptr);

void dumpBackBufferOnce(RecompD3dPresenter *presenter, uint32_t present_count,
    ID3D11Texture2D *source)
{
    char burst_path[1024];
    uint64_t interval_ms = 0u;
    const char *path = recompD3dFrameDumpPath(present_count, GetTickCount64(),
        presenter->frame_dump_count, presenter->next_frame_dump_ms, burst_path, &interval_ms);
    if (path == nullptr) return;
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
        if (recompD3dWriteBmp(path, static_cast<const uint8_t *>(mapped.pData),
                desc.Width, desc.Height, mapped.RowPitch)) {
            std::fprintf(stderr,
                "recomp d3d presenter: frame dump path=%s size=%ux%u present=%u tick=%llu\n",
                path, desc.Width, desc.Height, static_cast<unsigned>(present_count),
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
    static const char pixel_source[] =
        "Texture2D pixels : register(t0);\n"
        "cbuffer Gamma : register(b0) { " RECOMP_OUTPUT_PASS_FIELDS " };\n"
        RECOMP_OUTPUT_PASS_HLSL
        "float4 ps(float4 p : SV_Position) : SV_Target { return outputPixel(p); }\n";
    HRESULT result = createCachedShader(presenter->device,
        kFullscreenTriangleVsHlsl, sizeof kFullscreenTriangleVsHlsl - 1u,
        "vs", "vs_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "gamma",
        &presenter->gamma_vertex_shader);
    if (SUCCEEDED(result)) {
        result = createCachedShader(presenter->device,
            pixel_source, sizeof pixel_source - 1u,
            "ps", "ps_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "gamma",
            &presenter->gamma_pixel_shader);
    }
    D3D11_BUFFER_DESC desc{};
    desc.ByteWidth = sizeof(RecompOutputPass);
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    if (SUCCEEDED(result)) result = presenter->device->CreateBuffer(
        &desc, nullptr, &presenter->gamma_buffer);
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

bool uploadGammaConstants(RecompD3dPresenter *presenter, bool enable_gamma, float sharpen)
{
    if (!ensureGammaPass(presenter)) return false;
    const RecompOutputPass constants = recomp_output_pass(presenter->gamma_ramp, enable_gamma,
        sharpen, mainWidth(presenter), mainHeight(presenter));
    // Upload only a change.
    if (presenter->gamma_uploaded != presenter->gamma_buffer ||
        std::memcmp(&presenter->gamma_constants, &constants, sizeof constants) != 0) {
        presenter->context->UpdateSubresource(presenter->gamma_buffer, 0u, nullptr, &constants, 0u, 0u);
        presenter->gamma_constants = constants;
        presenter->gamma_uploaded = presenter->gamma_buffer;
    }
    return true;
}

/* True when the gamma pass runs this frame, for the ramp or CAS sharpening,
   with its constants written. */
bool gammaPassOn(RecompD3dPresenter *presenter)
{
    if (!presenter->gamma_enabled && !(presenter->sharpen > 0.0f)) return false;
    if (!uploadGammaConstants(presenter, presenter->gamma_enabled, presenter->sharpen)) {
        presenter->sharpen = 0.0f;
        return false;
    }
    return true;
}

/* Ambient occlusion (d3d_ao.h): builds the half-resolution targets, shaders
   and states for the current main target size and sample count. */
bool ensureAo(RecompD3dPresenter *presenter)
{
    uint32_t width = 0u, height = 0u;
    recomp_ao_target_size(mainWidth(presenter), mainHeight(presenter), width, height);
    if (presenter->ao_occlusion_pixel != nullptr && presenter->ao_width == width &&
        presenter->ao_height == height && presenter->ao_samples == presenter->msaa) return true;
    releaseAo(presenter);
#define RECOMP_AO_DEPTH_DECLARATION "#ifdef RECOMP_AO_MSAA\nTexture2DMS<float4> ao_depth : register(t0);\n" \
    "#else\nTexture2D<float4> ao_depth : register(t0);\n#endif\n"
    static const char linear_z_source[] =
        RECOMP_AO_DEPTH_DECLARATION
        "cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        RECOMP_AO_DEPTH_HLSL
        RECOMP_AO_LINEAR_Z_HLSL
        "float ps(float4 p : SV_Position) : SV_Target { return recompAoLinearZ(p); }\n";
    // Occlusion reads the half-res linear depth from its own R16_FLOAT texture.
    static const char occlusion_source[] =
        "Texture2D<float4> ao_linear_z : register(t0);\n"
        "cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        "float recompAoLinearZAt(int2 p) { return ao_linear_z.Load(int3(p, 0)).x; }\n"
        RECOMP_AO_KERNEL_HLSL
        RECOMP_AO_HALF_OCCLUSION_HLSL
        "float4 ps(float4 p : SV_Position) : SV_Target { return recompAoHalfOcclusion(p); }\n";
    static const char blur_source[] =
        "Texture2D<float4> ao_value : register(t0);\n"
        "cbuffer Ao : register(b0) { " RECOMP_AO_FIELDS " };\n"
        "float2 recompAoSampleAt(int2 p) { return ao_value.Load(int3(p, 0)).xy; }\n"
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
    HRESULT result = createCachedShader(presenter->device,
        kFullscreenTriangleVsHlsl, sizeof kFullscreenTriangleVsHlsl - 1u,
        "vs", "vs_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "ambient occlusion",
        &presenter->ao_vertex_shader);
    if (SUCCEEDED(result)) {
        result = createCachedShader(presenter->device,
            linear_z_source, sizeof linear_z_source - 1u,
            "ps", depth_profile, macros, D3DCOMPILE_OPTIMIZATION_LEVEL3, "ambient occlusion",
            &presenter->ao_linear_z_pixel);
    }
    if (SUCCEEDED(result)) {
        result = createCachedShader(presenter->device,
            occlusion_source, sizeof occlusion_source - 1u,
            "ps", "ps_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "ambient occlusion",
            &presenter->ao_occlusion_pixel);
    }
    if (SUCCEEDED(result)) {
        result = createCachedShader(presenter->device,
            blur_source, sizeof blur_source - 1u,
            "ps", "ps_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "ambient occlusion",
            &presenter->ao_blur_pixel);
    }
    if (SUCCEEDED(result)) {
        result = createCachedShader(presenter->device,
            apply_source, sizeof apply_source - 1u,
            "ps", "ps_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "ambient occlusion",
            &presenter->ao_apply_pixel);
    }
    if (SUCCEEDED(result)) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1u;
        desc.Format = DXGI_FORMAT_R16G16_FLOAT;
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
        // The half-res linear depth the occlusion pass samples.
        desc.Format = DXGI_FORMAT_R16_FLOAT;
        if (SUCCEEDED(result)) result = presenter->device->CreateTexture2D(
            &desc, nullptr, &presenter->ao_linear_z_texture);
        if (SUCCEEDED(result)) result = presenter->device->CreateRenderTargetView(
            presenter->ao_linear_z_texture, nullptr, &presenter->ao_linear_z_target);
        if (SUCCEEDED(result)) result = presenter->device->CreateShaderResourceView(
            presenter->ao_linear_z_texture, nullptr, &presenter->ao_linear_z_view);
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
    RecompAoConstants constants = recomp_ao_constants(presenter->ao_projection,
        mainWidth(presenter), mainHeight(presenter), presenter->ao_width, presenter->ao_height, presenter->ao_fog);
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
    context->GSSetShader(nullptr, nullptr, 0u);
    context->PSSetConstantBuffers(0u, 1u, &presenter->ao_buffer);
    context->OMSetDepthStencilState(presenter->ao_depth_state, 0u);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    context->RSSetState(presenter->ao_raster);
    context->RSSetScissorRects(1u, &whole);
    context->RSSetViewports(1u, &half);
    ID3D11ShaderResourceView *null_srv = nullptr;
    ID3D11ShaderResourceView *depth = presenter->depth_sample;
    // Pass 0: half-res linear view depth into ao_linear_z_target. Its RTV is unbound
    // before pass 1 reads it as an SRV.
    context->OMSetRenderTargets(1u, &presenter->ao_linear_z_target, nullptr);
    context->PSSetShader(presenter->ao_linear_z_pixel, nullptr, 0u);
    context->PSSetShaderResources(0u, 1u, &depth);
    context->Draw(3u, 0u);
    // Pass 1: occlusion over that linear depth into ao_target[0].
    context->OMSetRenderTargets(1u, &presenter->ao_target[0], nullptr);
    context->PSSetShader(presenter->ao_occlusion_pixel, nullptr, 0u);
    context->PSSetShaderResources(0u, 1u, &presenter->ao_linear_z_view);
    context->Draw(3u, 0u);
    // Pass 2: horizontal bilateral blur, ao_view[0] -> ao_target[1].
    constants.blur_step[0] = 1.0f;
    constants.blur_step[1] = 0.0f;
    context->UpdateSubresource(presenter->ao_buffer, 0u, nullptr, &constants, 0u, 0u);
    context->OMSetRenderTargets(1u, &presenter->ao_target[1], nullptr);
    context->PSSetShader(presenter->ao_blur_pixel, nullptr, 0u);
    context->PSSetShaderResources(0u, 1u, &presenter->ao_view[0]);
    context->Draw(3u, 0u);
    // Pass 3: vertical bilateral blur, ao_view[1] -> ao_target[0] (unbind SRV[0] before RTV switch).
    constants.blur_step[0] = 0.0f;
    constants.blur_step[1] = 1.0f;
    context->UpdateSubresource(presenter->ao_buffer, 0u, nullptr, &constants, 0u, 0u);
    context->PSSetShaderResources(0u, 1u, &null_srv);
    context->OMSetRenderTargets(1u, &presenter->ao_target[0], nullptr);
    context->PSSetShaderResources(0u, 1u, &presenter->ao_view[1]);
    context->Draw(3u, 0u);
    // Pass 4: multiply the scene: dst * occlusion, alpha untouched.
    ID3D11ShaderResourceView *occlusion = presenter->ao_view[0];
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
    context->PSSetShaderResources(0u, 1u, &null_srv);
    presenter->main_dirty = true;
    invalidateBoundState(presenter);
    return true;
}

// Compatibility aliases for d3d_motion_d3d11.h (included below).
constexpr auto &aoSceneDraw = recompD3dAoSceneDraw;
template <typename... Args>
HRESULT createCachedVertexShader(Args &&...args) { return createCachedShader(std::forward<Args>(args)...); }
template <typename... Args>
HRESULT createCachedPixelShader(Args &&...args) { return createCachedShader(std::forward<Args>(args)...); }

#include "d3d_motion_d3d11.h"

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
        "cbuffer Gamma : register(b0) { " RECOMP_OUTPUT_PASS_FIELDS " };\n"
        RECOMP_FULLSCREEN_TRIANGLE_FN_HLSL
        RECOMP_GAMMA_RAMP_HLSL
        "void edgeVS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float4 offset[3] : TEXCOORD1) { recompFullscreenTriangle(id, pos, uv); SMAAEdgeDetectionVS(uv, offset); }\n"
        "float2 edgePS(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 offset[3] : TEXCOORD1)\n"
        " : SV_Target { float2 e = SMAALumaEdgeDetectionPS(uv, offset, colorTex);\n"
        " if (dot(e, float2(1.0, 1.0)) == 0.0) discard; return e; }\n"
        "void weightVS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float2 pix : TEXCOORD1, out float4 offset[3] : TEXCOORD2) {\n"
        " recompFullscreenTriangle(id, pos, uv); SMAABlendingWeightCalculationVS(uv, pix, offset); }\n"
        "float4 weightPS(float4 pos : SV_Position, float2 uv : TEXCOORD0, float2 pix : TEXCOORD1,\n"
        " float4 offset[3] : TEXCOORD2) : SV_Target {\n"
        " return SMAABlendingWeightCalculationPS(uv, pix, offset, edgesTex, areaTex, searchTex, 0); }\n"
        "void blendVS(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0,\n"
        " out float4 offset : TEXCOORD1) { recompFullscreenTriangle(id, pos, uv); SMAANeighborhoodBlendingVS(uv, offset); }\n"
        "float4 blendPS(float4 pos : SV_Position, float2 uv : TEXCOORD0, float4 offset : TEXCOORD1)\n"
        " : SV_Target { return applyGammaRamp(SMAANeighborhoodBlendingPS(uv, offset, colorTex, blendTex)); }\n";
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
        result = createCachedShader(presenter->device,
            source.data(), source.size(), entries[pass][0], "vs_4_0",
            macros, D3DCOMPILE_OPTIMIZATION_LEVEL3, "smaa", &presenter->smaa_vs[pass]);
        if (SUCCEEDED(result)) {
            result = createCachedShader(presenter->device,
                source.data(), source.size(), entries[pass][1], "ps_4_0",
                macros, D3DCOMPILE_OPTIMIZATION_LEVEL3, "smaa", &presenter->smaa_ps[pass]);
        }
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
    if (SUCCEEDED(result)) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = 1u;
        desc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        desc.SampleDesc.Count = 1u;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ID3D11Texture2D *stencil_texture = nullptr;
        result = presenter->device->CreateTexture2D(&desc, nullptr, &stencil_texture);
        if (SUCCEEDED(result)) result = presenter->device->CreateDepthStencilView(
            stencil_texture, nullptr, &presenter->smaa_dsv);
        releaseCom(stencil_texture);
    }
    if (SUCCEEDED(result)) {
        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = FALSE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        depth.StencilEnable = TRUE;
        depth.StencilReadMask = 0xFFu;
        depth.StencilWriteMask = 0xFFu;
        depth.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP,
            D3D11_STENCIL_OP_REPLACE, D3D11_COMPARISON_ALWAYS};
        depth.BackFace = depth.FrontFace;
        result = presenter->device->CreateDepthStencilState(&depth, &presenter->smaa_ds_write);
    }
    if (SUCCEEDED(result)) {
        D3D11_DEPTH_STENCIL_DESC depth{};
        depth.DepthEnable = FALSE;
        depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
        depth.StencilEnable = TRUE;
        depth.StencilReadMask = 0xFFu;
        depth.StencilWriteMask = 0u;
        depth.FrontFace = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP,
            D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_EQUAL};
        depth.BackFace = depth.FrontFace;
        result = presenter->device->CreateDepthStencilState(&depth, &presenter->smaa_ds_test);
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
    ID3D11RenderTargetView *output, bool apply_gamma)
{
    auto *context = presenter->context;
    const float zero[4]{};
    context->ClearRenderTargetView(presenter->smaa_targets[0], zero);
    context->ClearRenderTargetView(presenter->smaa_targets[1], zero);
    context->ClearDepthStencilView(presenter->smaa_dsv, D3D11_CLEAR_STENCIL, 1.0f, 0u);
    const D3D11_VIEWPORT viewport = {0.0f, 0.0f,
        static_cast<float>(mainWidth(presenter)),
        static_cast<float>(mainHeight(presenter)), 0.0f, 1.0f};
    context->RSSetViewports(1u, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->PSSetSamplers(0u, 2u, presenter->smaa_samplers);
    ID3D11RenderTargetView *targets[3] = {
        presenter->smaa_targets[0], presenter->smaa_targets[1], output};
    ID3D11ShaderResourceView *none[5]{};
    for (unsigned pass = 0u; pass < 3u; ++pass) {
        ID3D11ShaderResourceView *views[5] = {color, presenter->smaa_views[1],
            presenter->smaa_views[2], presenter->smaa_views[3], presenter->smaa_views[4]};
        if (pass == 0u) views[1] = nullptr;
        if (pass < 2u) views[4] = nullptr; // never sample the target being drawn
        context->PSSetShaderResources(0u, 5u, none);
        // Edges and weights stamp and test stencil 1; the blend pass has no depth-stencil at all.
        if (pass < 2u) {
            context->OMSetRenderTargets(1u, &targets[pass], presenter->smaa_dsv);
            context->OMSetDepthStencilState(pass == 0u ? presenter->smaa_ds_write : presenter->smaa_ds_test, 1u);
        } else {
            context->OMSetRenderTargets(1u, &targets[pass], nullptr);
            context->OMSetDepthStencilState(nullptr, 0u);
        }
        context->PSSetShaderResources(0u, 5u, views);
        context->VSSetShader(presenter->smaa_vs[pass], nullptr, 0u);
        context->PSSetShader(presenter->smaa_ps[pass], nullptr, 0u);
        if (pass == 2u) {
            uploadGammaConstants(presenter, apply_gamma, 0.0f);
            context->PSSetConstantBuffers(0u, 1u, &presenter->gamma_buffer);
        }
        context->Draw(3u, 0u);
    }
    context->PSSetShaderResources(0u, 5u, none);
}

bool renderOutput(RecompD3dPresenter *presenter, ID3D11RenderTargetView *output)
{
    if (output == nullptr) return false;
    auto *context = presenter->context;
    if (presenter->smaa && presenter->smaa_vs[0] == nullptr && !createSmaa(presenter)) {
        std::fprintf(stderr, "recomp d3d presenter: smaa unavailable\n");
        presenter->smaa = false;
    }
    const bool sharpen_on = presenter->sharpen > 0.0f;
    const bool fuse_gamma = presenter->smaa && presenter->gamma_enabled && !sharpen_on;
    const bool gamma_pass = !fuse_gamma && gammaPassOn(presenter);
    if (!gamma_pass && !presenter->smaa) {
        ID3D11Resource *target = nullptr;
        output->GetResource(&target);
        copyGuestBuffer(presenter, target);
        releaseCom(target);
        return true;
    }
    if (presenter->smaa && !ensureGammaPass(presenter)) {
        presenter->smaa = false;
        if (!gammaPassOn(presenter)) {
            ID3D11Resource *target = nullptr;
            output->GetResource(&target);
            copyGuestBuffer(presenter, target);
            releaseCom(target);
            return true;
        }
    }
    RecompD3dTextureDesc desc{};
    desc.format_byte = 0x12u;
    desc.linear = true;
    desc.width = presenter->config.width;
    desc.height = presenter->config.height;
    ID3D11ShaderResourceView *source = lookupBackBufferTexture(presenter, desc, false, false);
    if (source == nullptr) return false;
    // Reset only the pipeline stages fullscreen post-processing depends on (avoids ClearState churn).
    ID3D11ShaderResourceView *none[5]{};
    context->OMSetRenderTargets(0u, nullptr, nullptr);
    context->PSSetShaderResources(0u, 5u, none);
    context->IASetInputLayout(nullptr);
    context->GSSetShader(nullptr, nullptr, 0u);
    context->RSSetState(nullptr);
    context->OMSetDepthStencilState(nullptr, 0u);
    context->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    if (presenter->smaa) {
        runSmaa(presenter, source,
            gamma_pass ? presenter->smaa_targets[2] : output, fuse_gamma);
        if (!gamma_pass) {
            context->OMSetRenderTargets(0u, nullptr, nullptr);
            invalidateBoundState(presenter);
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
    context->PSSetShaderResources(0u, 1u, none);
    context->OMSetRenderTargets(0u, nullptr, nullptr);
    invalidateBoundState(presenter);
    return true;
}

/* On a display running at an exact 2x or 4x multiple of target_fps, interval 1
   shows frames for uneven refreshes (judder); hold each for refresh/target_fps.
   Rechecked each second, as the window can change monitors.
   ponytail: other rates keep interval 1; only VRR can pace evenly there. */
UINT fixedRefreshInterval(UINT hz, UINT target_fps)
{
    // Rates below the multiple cannot retire target_fps frames per second.
    const UINT k = (hz + target_fps / 2u) / target_fps;
    return (k == 2u || k == 4u) && hz >= target_fps * k && hz <= target_fps * k + 1u ? k : 1u;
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
            interval = fixedRefreshInterval(mode.dmDisplayFrequency, presenter->target_fps);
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
    const float old_sharpen = presenter->sharpen;
    const bool old_ao = presenter->ao;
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
    invalidateBoundState(presenter);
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
        presenter->sharpen = old_sharpen;
        presenter->ao = old_ao;
        if (presenter->quality_retry_generation == want.generation) {
            presenter->quality_applied = want.generation;
        } else {
            presenter->quality_retry_generation = want.generation;
            presenter->quality_retry_at = now + std::chrono::seconds(1);
        }
    } else {
        blitPicture(presenter, picture, presenter->render_target_view, fullViewport(width, height));
        presenter->main_dirty = true;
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
        presenter->back_buffer_mips_valid = false;
        const bool had_previous = presenter->previous_frame != nullptr;
        releaseCom(presenter->previous_frame_sample);
        releaseCom(presenter->previous_frame);
        presenter->previous_frame_mips_valid = false;
        if (had_previous) {
            RecompD3dTextureDesc desc{};
            desc.format_byte = 0x12u;
            desc.linear = true;
            desc.width = presenter->config.width;
            desc.height = presenter->config.height;
            lookupBackBufferTexture(presenter, desc, true, false); // remade from this picture
        }
        releaseSmaa(presenter);
        releaseAo(presenter);  // it pairs with the rebuilt depth
        releaseMotion(presenter);
        presenter->motion_previous = {};  // its viewport is in the old target's pixels
        presenter->quality_applied = want.generation;
    }
    releaseCom(picture);
    context->ClearState();
    invalidateBoundState(presenter);
    bindMainTarget(presenter);
    std::fprintf(stderr, "recomp d3d presenter: quality target=%ux%u msaa=%u smaa=%d\n",
        mainWidth(presenter), mainHeight(presenter), presenter->msaa, presenter->smaa ? 1 : 0);
}

/* The frame dump and the draw log of the picture the window shows, taken
   before the overlay and Present so both read what this program rendered. */
void capturePresentedFrame(RecompD3dPresenter *presenter, ID3D11Texture2D *frame, uint32_t frame_index)
{
    dumpBackBufferOnce(presenter, frame_index, frame);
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
    if (present.effective_flags != kRecompD3dPresentDefaultFlags || present.swap_counter == 0u) {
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
    /* A frame that never drew a 2D layer ends with the scene; occlude it now,
       before the output reads the picture. */
    if (presenter->ao && presenter->ao_scene && !presenter->ao_done) runAo(presenter);
    presenter->ao_scene = presenter->ao_done = false;
    presenter->ao_fog = {};
    if (presenter->motion.vectors && presenter->motion_scene && !presenter->motion_done) runMotion(presenter);
    if (presenter->motion.vectors && !presenter->motion_done) clearMotion(presenter);
    presenter->motion_scene = presenter->motion_done = false;
    // This frame's camera is the next one's previous; a frame without one breaks the history.
    if (!present.pacing.intermediate) {
        presenter->motion_previous = presenter->motion_camera;
        if (presenter->motion.jitter) recomp_motion_jitter(++presenter->motion_frame, presenter->motion_jitter);
    }
    presenter->motion_camera = {};
    if (!renderOutput(presenter, drawn ? presenter->vrr_target_view : presenter->present_target_view)) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    if (drawn) {
        /* The implicit-LOD window sample only leaves mip 0 when the fitted
           picture is smaller than the render target. */
        if (viewport.Width < mainWidth(presenter) || viewport.Height < mainHeight(presenter))
            presenter->context->GenerateMips(presenter->vrr_source);
        const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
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
    /* Keep the presented guest frame for GetBackBuffer(-1) once a draw has used it.
       Mips are generated lazily when sampled with mips. */
    if (!present.pacing.intermediate && presenter->previous_frame != nullptr) {
        unbindSrv(presenter, presenter->previous_frame_sample);
        copyGuestBuffer(presenter, presenter->previous_frame);
        presenter->previous_frame_mips_valid = false;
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
            window.BufferDesc.Width, window.BufferDesc.Height, shown, &overlay);
        invalidateBoundState(presenter);
    }

    const auto clock_ms = [] {
        return std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    const double present_start_ms = presenter->performance_counter ? clock_ms() : 0.0;
    const uint32_t desired_fps = present.pacing.pace_fps != 0u ? present.pacing.pace_fps : 60u;
    if (desired_fps != presenter->target_fps) {
        presenter->target_fps = desired_fps;
        presenter->next_refresh_check = {};
    }
    const bool immediate = immediatePresent(presenter);
    const UINT sync_interval = immediate || presenter->vrr ? 0u : syncInterval(presenter);
    const UINT present_flags = immediate ? DXGI_PRESENT_DO_NOT_WAIT
        : presenter->vrr ? DXGI_PRESENT_ALLOW_TEARING : 0u;
    if (presenter->vrr) {
        /* VRR shows a frame the moment it is presented, so render-time jitter
           became 12-23 ms frames. Present on the target_fps grid. */
        const long long now = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        presenter->vrr_slot_ns = present.pacing.pace_deadline_ns > 0
            ? (std::max)(static_cast<long long>(present.pacing.pace_deadline_ns), now)
            : recomp_d3d_vrr_slot(presenter->vrr_slot_ns, now, presenter->target_fps);
        // Submit the frame's last commands now, so the GPU finishes them before the flip.
        presenter->context->Flush();
        recomp_d3d_sleep_until(presenter->vrr_slot_ns);
    }
    LARGE_INTEGER qpc_before{}, qpc_after{};
    QueryPerformanceCounter(&qpc_before);
    const HRESULT present_result = presenter->swap_chain->Present(sync_interval, present_flags);
    QueryPerformanceCounter(&qpc_after);
    if (FAILED(present_result) &&
        !((present_flags & DXGI_PRESENT_DO_NOT_WAIT) != 0u &&
            present_result == DXGI_ERROR_WAS_STILL_DRAWING)) {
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
    presenter->fingerprint_memo.clear();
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
                recompD3dUnpacedRun() ? " (unpaced)" : "", fps, frame_ms);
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
    if (!present.pacing.intermediate) {
        applyQuality(presenter);
        applyDisplayMode(presenter);
    }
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
   launch of this build may ask for, for every scale and MSAA count,
   compiled into RECOMP_SHADER_CACHE without a device. */
unsigned d3d_backend_precompile_boot_shaders(const RecompD3dPresenterConfig *config)
{
    if (config == nullptr) return 0u;
    std::vector<RecompD3dDrawShaderKey> keys;
    std::atomic<unsigned> compiled{0u};
    try {
        ID3DBlob *blob = nullptr;
        if (compileCachedShader(kFullscreenTriangleVsHlsl, sizeof kFullscreenTriangleVsHlsl - 1u,
                "vs", "vs_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "blit", &blob)) {
            releaseCom(blob);
            ++compiled;
        }
        if (compileCachedShader(kBlitPsHlsl, sizeof kBlitPsHlsl - 1u,
                "ps", "ps_4_0", nullptr, D3DCOMPILE_OPTIMIZATION_LEVEL3, "blit", &blob)) {
            releaseCom(blob);
            ++compiled;
        }
        for (const bool scaled : {false, true}) {
            // ps_4_1's sample-depth-bias shader serves every MSAA count > 1.
            for (const uint32_t samples : {1u, 2u}) {
                recomp_d3d_for_each_boot_shader(config, scaled, samples,
                    [&](const RecompD3dDrawShaderKey &key, uint8_t output) {
                        if (output != 0u) return true;
                        const bool seen = std::any_of(keys.begin(), keys.end(),
                            [&](const RecompD3dDrawShaderKey &other) {
                                return other.fvf == key.fvf &&
                                    other.program_count == key.program_count &&
                                    other.program == key.program &&
                                    other.coverage_only == key.coverage_only &&
                                    other.alpha_discard == key.alpha_discard &&
                                    other.scaled_depth_bias == key.scaled_depth_bias &&
                                    other.sample_depth_bias == key.sample_depth_bias &&
                                    other.projected_stages == key.projected_stages;
                            });
                        if (!seen) keys.push_back(key);
                        return true;
                    });
            }
        }
        std::atomic<size_t> next{0u};
        const unsigned hw = std::thread::hardware_concurrency();
        const size_t workers = keys.size() < (hw ? hw : 1u) ? keys.size() : (hw ? hw : 1u);
        const auto run = [&]() {
            precompiling = true;
            for (;;) {
                const size_t i = next.fetch_add(1u, std::memory_order_relaxed);
                if (i >= keys.size()) break;
                try {
                    if (precompileBootShader(keys[i]))
                        compiled.fetch_add(1u, std::memory_order_relaxed);
                } catch (const std::exception &) {
                    // What the game misses compiles at boot.
                }
            }
        };
        if (workers <= 1u) {
            run();
        } else {
            struct JoinGuard {
                std::vector<std::thread> &threads;
                ~JoinGuard() {
                    for (std::thread &worker : threads) {
                        if (worker.joinable()) worker.join();
                    }
                }
            };
            std::vector<std::thread> pool;
            pool.reserve(workers);
            JoinGuard guard{pool};
            try {
                for (size_t i = 0u; i < workers; ++i) pool.emplace_back(run);
            } catch (...) {
                // Finish remaining jobs on the calling thread; guard joins all started workers.
                run();
            }
        }
        const unsigned total = compiled.load(std::memory_order_relaxed);
        std::fprintf(stderr, "recomp d3d presenter: precompiled %u boot shaders into the shader cache\n",
            total);
        return total;
    } catch (const std::exception &) {
        return 0u;  // What the game misses compiles at boot.
    }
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
    created->performance_counter = recompD3dEnvFlag("RECOMP_PERF_COUNTER", false);
    created->draw_log_trigger = std::getenv("RECOMP_D3D_DRAW_LOG");
    if (const char *scale = std::getenv("RECOMP_D3D_SCALE")) {
        const float value = static_cast<float>(std::atof(scale));
        if (std::isfinite(value)) created->scale = std::clamp(value, 1.0f, 8.0f);
    }
    if (const char *msaa = std::getenv("RECOMP_D3D_MSAA")) {
        created->msaa = std::clamp(std::atoi(msaa), 1, 32);
    }
    created->smaa = recompD3dEnvFlag("RECOMP_D3D_SMAA", false);
    created->sharpen = recomp_cas_env_sharpness();
    created->ao = recomp_ao_env_enabled();
    created->motion = recomp_motion_env();
    if (created->motion.jitter) recomp_motion_jitter(0u, created->motion_jitter);
    if (created->motion.vectors) {
        std::fprintf(stderr, "recomp d3d presenter: motion vectors on jitter=%d debug=%d\n",
            created->motion.jitter ? 1 : 0, created->motion.debug ? 1 : 0);
    }
    /* VRR shows each frame when it is presented, so any VRR display paces 60 Hz
       evenly. DXGI cannot tell whether VRR is active; without it this tears. */
    if (recompD3dEnvFlag("RECOMP_D3D_VRR", false)) {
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
            recompD3dLogDraw(presenter->present_count, presenter->draw_log_index, command->data.draw, result,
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
    RecompD3dVertexLayout layout{};
    const RecompD3dPresenterError valid = recompD3dValidateCoverageDraw(*draw, layout);
    if (valid != RECOMP_D3D_PRESENTER_OK) return valid;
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
            entry.has_linear_upload = false;
            entry.used = false;
            changed = true;
        }
    }
    presenter->fingerprint_memo.clear();
    if (changed) {
        // The context also owns bound views. Every subsequent draw rebinds them.
        ID3D11ShaderResourceView *none[4]{};
        presenter->context->PSSetShaderResources(0u, 4u, none);
        presenter->context->OMSetRenderTargets(0u, nullptr, nullptr);
        invalidateBoundState(presenter);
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

uint32_t d3d_backend_texture_scale(const RecompD3dPresenter *presenter, uint32_t data)
{
    const auto range = presenter->texture_index.equal_range(data);
    return range.first != range.second ? presenter->textures[range.first->second].scale : 0u;
}

uint64_t d3d_backend_upscale_jobs(const RecompD3dPresenter *presenter)
{
    return presenter->upscaler.submitted();
}

bool d3d_backend_motion_probe(RecompD3dPresenter *presenter, uint32_t x, uint32_t y, float vector[2])
{
    if (presenter == nullptr || presenter->motion_texture == nullptr ||
        x >= presenter->motion_width || y >= presenter->motion_height) return false;
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = desc.Height = desc.MipLevels = desc.ArraySize = 1u;
    desc.Format = DXGI_FORMAT_R16G16_FLOAT;
    desc.SampleDesc.Count = 1u;
    desc.Usage = D3D11_USAGE_STAGING;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = nullptr;
    if (FAILED(presenter->device->CreateTexture2D(&desc, nullptr, &staging))) return false;
    const D3D11_BOX box = {x, y, 0u, x + 1u, y + 1u, 1u};
    presenter->context->CopySubresourceRegion(staging, 0u, 0u, 0u, 0u, presenter->motion_texture, 0u, &box);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    const bool read = SUCCEEDED(presenter->context->Map(staging, 0u, D3D11_MAP_READ, 0u, &mapped));
    if (read) {
        uint16_t halves[2];
        std::memcpy(halves, mapped.pData, sizeof halves);
        vector[0] = recomp_motion_half(halves[0]);
        vector[1] = recomp_motion_half(halves[1]);
        presenter->context->Unmap(staging, 0u);
    }
    releaseCom(staging);
    return read;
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


RecompD3dPresenterError d3d_backend_pump(RecompD3dPresenter *presenter)
{
    if (presenter == nullptr || presenter != active_presenter) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    if (GetCurrentThreadId() != presenter->owner_thread) {
        return RECOMP_D3D_PRESENTER_WRONG_THREAD;
    }
    MSG message{};
    while (PeekMessageW(&message, nullptr, 0u, 0u, PM_REMOVE)) {
        if (message.message == WM_QUIT) {
            presenter->close_requested = true;
            continue;
        }
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return presenter->close_requested ? RECOMP_D3D_PRESENTER_CLOSED : RECOMP_D3D_PRESENTER_OK;
}

void *d3d_backend_hwnd(RecompD3dPresenter *presenter)
{
    return presenter != nullptr ? static_cast<void *>(presenter->window) : nullptr;
}

void d3d_backend_report_draw_textures(void)
{
    recompD3dReportDrawTextures(draw_texture_tally,
        active_presenter != nullptr ? active_presenter->texture_count : 0u);
}
