// SPDX-License-Identifier: GPL-3.0-or-later
/* Presenter-side semantic frame interpolation for native 120/180/240 fps output
   without AI/optical-flow frame generation. Keeps guest simulation and draw
   submission untouched at 60 Hz (presenter-only, safe for rollback netplay,
   SyncTest and replays).

   Opt-in via RECOMP_D3D_FPS or recomp_d3d_presenter_set_fps():
     unset / 60      off (1 subframe per guest tick); set_fps(0) reverts to RECOMP_D3D_FPS
     120             2 subframes per guest tick (alpha = 0.5, 1.0)
     180             3 subframes per guest tick (alpha = 1/3, 2/3, 1.0)
     240             4 subframes per guest tick (alpha = 0.25, 0.5, 0.75, 1.0)

   Stateless TRS/camera/vertex/shader math lives in d3d_interp_math.h. This
   module owns per-frame matching (D3dFrameInterpolator) and the single packet
   replay loop shared by the threaded and inline presenters (D3dInterpRunner). */
#ifndef DOA2U_RECOMP_D3D_INTERP_H
#define DOA2U_RECOMP_D3D_INTERP_H

#include "d3d_interp_math.h"
#include "d3d_presenter_capture.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

/* Derives a fallback draw identity when the adapter did not attach interp_key
   (for example, synthetic presenter tests submitting commands directly). */
uint64_t recomp_interp_fallback_key(const RecompD3dPresenterDrawCommand &draw);

/* Holds the previous 60 Hz frame's 3D draw transforms, cameras, programmable
   vertex shader constants, CPU-deformed vertex snapshots and 2D UI sprites,
   matches them against the current packet once per tick, and materializes
   interpolated draw commands for each sub-frame alpha in (0, 1). */
class D3dFrameInterpolator {
public:
    D3dFrameInterpolator() = default;

    void reset();
    bool hasPrevious() const { return has_previous_; }

    // Matches curr_packet against the committed previous frame. Call once per 60 Hz packet.
    void prepare(const D3dCapturePacket &curr_packet);

    // Produces an interpolated copy of curr for command record `entry_index` at alpha in (0, 1).
    // Returns false without touching `out` when the draw should be submitted unchanged.
    // When vertices or program constants are interpolated, pointers in `out` alias internal
    // scratch storage valid until the next tryInterpolateDraw()/interpolateDraw()/reset() call.
    bool tryInterpolateDraw(size_t entry_index, const RecompD3dPresenterDrawCommand &curr,
        float alpha, RecompD3dPresenterDrawCommand &out);

    // Convenience wrapper that always populates `out` (falling back to copying `curr`).
    void interpolateDraw(size_t entry_index, const RecompD3dPresenterDrawCommand &curr,
        float alpha, RecompD3dPresenterDrawCommand &out);

    // Commits curr_packet as the new previous frame after alpha == 1.0 finishes.
    void commit(const D3dCapturePacket &curr_packet);

private:
    enum class DrawKind : uint8_t {
        NONE = 0,
        FIXED_3D,
        PROGRAM_3D,
        UI_2D,
    };

    struct ProgramSnapshot {
        // Stores vc[96..119] (24 vec4s) used by all six DOA2U boot vertex programs.
        float c[24][4];
    };

    struct PrevDraw {
        DrawKind kind;
        uint64_t key;
        uint32_t target_data;
        uint32_t fvf;
        uint32_t primitive_type;
        uint32_t vertex_count;
        uint32_t vertex_stride;
        uint32_t index_count;
        uint32_t blend_weight_count;
        uint32_t program_count;
        bool has_interp_transforms;
        bool dynamic_vb; // true once CPU vertex mutation was seen; carried per-frame, zero unbounded set
        float world[4][16];
        float view[16];
        float projection[16];
        float centroid[2];
        size_t program_snapshot;
        uint64_t index_hash;
        uint64_t vertex_hash;
        size_t vertex_offset;
        size_t vertex_bytes_len;
        size_t next_same_key;
    };

    struct PrevCamera {
        float view[16];
        float projection[16];
        uint32_t indices;
        bool valid;
    };

    struct MatchInfo {
        DrawKind kind = DrawKind::NONE;
        size_t prev_index = SIZE_MAX;               // SIZE_MAX if draw unmatched (camera-only interp)
        const PrevCamera *fallback_camera = nullptr; // resolved once in prepare() from prev_cameras_
        RecompInterpProgramLayout program_layout{};
        bool interpolate_vertices = false;
        bool mark_dynamic_vb = false;               // propagated into PrevDraw::dynamic_vb on commit()
    };

    struct CamCache {
        bool populated = false;
        bool ok = false;
        float alpha = -1.0f;
        float prev_view[16];
        float prev_proj[16];
        float curr_view[16];
        float curr_proj[16];
        float view_interp[16];
        float proj_interp[16];
        float vp_interp[16];
    };

    struct Telemetry {
        bool enabled = false;
        uint32_t frames = 0u;
        uint32_t fixed_total = 0u, fixed_matched = 0u, fixed_cam_cut = 0u, fixed_world_cut = 0u;
        uint32_t fixed_vert_try = 0u, fixed_vert_ok = 0u, fixed_vert_cut = 0u, fixed_no_cam = 0u;
        uint32_t prog_total = 0u, prog_matched = 0u, prog_ok = 0u, prog_cut = 0u;
        uint32_t ui_total = 0u, ui_matched = 0u, ui_moved = 0u, ui_cut = 0u;
        uint32_t ineligible_draws = 0u;
        void tickAndLog();
    };

    static uint64_t cameraKey(const RecompD3dPresenterDrawCommand &draw);
    static uint64_t uiSpriteKey(const RecompD3dPresenterDrawCommand &draw, uint64_t index_hash);
    static bool uiCentroid(const RecompD3dPresenterDrawCommand &draw, float out[2]);
    static uint64_t hashBytes(const void *data, size_t size);

    bool interpCameraCached(const float prev_view[16], const float prev_proj[16],
        const float curr_view[16], const float curr_proj[16], float alpha,
        float out_view[16], float out_proj[16], float out_vp[16]);

    bool interpolateUi2d(const MatchInfo &match, const PrevDraw *prev,
        const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out);
    bool interpolateProgram3d(const MatchInfo &match, const PrevDraw *prev,
        const float *prev_view, const float *prev_proj,
        const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out);
    bool interpolateFixed3d(const MatchInfo &match, const PrevDraw *prev,
        const float *prev_view, const float *prev_proj,
        const RecompD3dPresenterDrawCommand &curr, float alpha, RecompD3dPresenterDrawCommand &out);

    bool has_previous_ = false;
    Telemetry telemetry_{};
    CamCache cam_cache_{};

    struct KeyBucket {
        size_t head = SIZE_MAX;
        uint32_t count = 0u;
    };
    // Caps per-key candidate chains so particle floods (e.g. thousands of rain lines sharing one key) stay O(1).
    static constexpr uint32_t kMaxBucketMatch = 32u;

    std::vector<PrevDraw> prev_draws_;
    std::vector<ProgramSnapshot> prev_programs_;
    std::vector<uint8_t> prev_vertices_;
    std::unordered_map<uint64_t, KeyBucket> prev_by_key_;
    std::unordered_map<uint64_t, PrevCamera> prev_cameras_;
    std::vector<uint8_t> prev_used_;
    std::vector<MatchInfo> matches_;
    std::vector<uint8_t> vertex_scratch_;
    RecompD3dVertexProgram program_scratch_{};
};

/* Backend callbacks supplied by the threaded or inline presenter to execute a
   captured packet through the single canonical D3dInterpRunner replay loop. */
struct D3dInterpReplayHost {
    void *context = nullptr;
    RecompD3dPresenterError (*submit)(void *ctx, const RecompD3dPresenterCommand *cmd) = nullptr;
    RecompD3dPresenterError (*release_memory)(void *ctx, uint32_t base, uint32_t size, bool release_heap) = nullptr;
    RecompD3dPresenterError (*draw_coverage)(void *ctx, const RecompD3dPresenterDrawCommand *draw) = nullptr;
    void (*pace_present)(void *ctx, uint32_t target_fps) = nullptr;
    int64_t (*take_pace_sleep_us)(void *ctx) = nullptr;
    int64_t (*now_us)(void *ctx) = nullptr;
    // Returns and clears whether the guest waited for the previous packet (threaded presenter only).
    bool (*consume_guest_lag)(void *ctx) = nullptr;
    void (*report_textures)(void *ctx) = nullptr;
    bool (*should_stop)(void *ctx) = nullptr;
    void (*on_exception)(void *ctx, bool is_draw, const char *what) = nullptr;
    // Returns true to abort the packet immediately, false to continue (e.g. declined draw).
    bool (*on_error)(void *ctx, const D3dCapturePacket::Record &record,
        const RecompD3dPresenterCommand *command, RecompD3dPresenterError error) = nullptr;
};

/* Owns live interpolation mode state, D3dFrameInterpolator, output-FPS metering
   and the sub-frame packet replay / drop-guard loop shared by both presenters. */
class D3dInterpRunner {
public:
    D3dInterpRunner() = default;
    ~D3dInterpRunner();

    void init();
    bool modeChanged() const { return recomp_interp_current().subframes != settings_.subframes; }
    void syncMode();
    void reset();

    RecompInterpSettings settings() const { return settings_; }
    bool active() const { return settings_.subframes > 1u; }

    RecompD3dPresenterError executePacket(const D3dCapturePacket &packet, bool allow_interp,
        bool immediate_present, const D3dInterpReplayHost &host);

private:
    RecompD3dPresenterError executePass(const D3dCapturePacket &packet, uint32_t sub,
        bool final_sub, float alpha, uint32_t pace_fps, size_t first_draw_index,
        const D3dInterpReplayHost &host);
    void notePresent(bool interpolating);
    void resetAdaptive();
    void noteTier(uint32_t from, uint32_t to, const char *why) const;

    static constexpr uint32_t kMinHoldTicks = 90u;   // 1.5 s at 60 Hz before probing higher
    static constexpr uint32_t kMaxHoldTicks = 360u;  // 6.0 s backoff cap when sustained GPU-bound
    static constexpr uint32_t kProbeTicks = 12u;     // 0.2 s probation window after stepping up
    static constexpr int64_t kShedProjectUs = 17000; // mid-tick projection limit (16.67 ms + slot jitter)

    RecompInterpSettings settings_{};
    D3dFrameInterpolator interpolator_{};
    std::chrono::steady_clock::time_point present_window_start_{};
    uint32_t present_count_ = 0u;
    bool unpaced_ = false;
    uint32_t active_subframes_ = 1u;
    uint32_t hold_ticks_ = 0u;
    uint32_t probe_ticks_ = 0u;
    uint32_t backoff_ticks_[5]{};  // indexed by tier (subframes); a failed probe backs off only its own tier
    uint32_t overrun_streak_ = 0u;
    int64_t last_commit_us_ = 0;   // previous tick's commit(), charged to the next tick's budget
    bool perf_log_ = false;        // RECOMP_PERF_COUNTER: tier changes and a 1 Hz shed/lag summary
    uint32_t perf_ticks_ = 0u;
    uint32_t perf_sheds_ = 0u;
    uint32_t perf_lag_drops_ = 0u;
};

#endif
