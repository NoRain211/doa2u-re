// SPDX-License-Identifier: GPL-3.0-or-later
/* The single packet replay loop shared by the threaded and inline presenters:
   replays each captured 60 Hz packet once per interpolated sub-frame
   (d3d_interp.h), paced by D3dVrrPacer (d3d_interp_pacing.h). */
#ifndef DOA2U_RECOMP_D3D_INTERP_RUNNER_H
#define DOA2U_RECOMP_D3D_INTERP_RUNNER_H

#include "d3d_interp.h"
#include "d3d_interp_pacing.h"
#include "d3d_presenter_capture.h"

#include <chrono>
#include <cstddef>
#include <cstdint>

/* Backend callbacks supplied by the threaded or inline presenter to execute a
   captured packet through D3dInterpRunner. Only submit and release_memory are
   required. */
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
    /* Observes a failed record. The runner then aborts the packet unless the
       record is a draw the backend declined (any error but CLOSED). */
    void (*on_error)(void *ctx, const D3dCapturePacket::Record &record,
        const RecompD3dPresenterCommand *command, RecompD3dPresenterError error) = nullptr;
    /* Names the next DRAW submit as record `index` of the packet replayed over
       several passes as `serial`, so a backend can reuse what its first pass
       resolved. packet_geometry is false when the submit's vertices are an
       interpolated copy. Optional; RECOMP_D3D_REPLAY_CACHE=0 stops the calls. */
    void (*replay_draw)(void *ctx, uint64_t serial, uint32_t index, bool packet_geometry) = nullptr;
};

/* Owns live interpolation mode state, D3dFrameInterpolator, D3dVrrPacer,
   output-FPS metering and the sub-frame packet replay / drop-guard loop. */
class D3dInterpRunner {
public:
    D3dInterpRunner() = default;
    ~D3dInterpRunner();

    void init();
    bool modeChanged() const { return recomp_interp_current().subframes != settings_.subframes; }
    void syncMode();
    void reset();

    RecompD3dPresenterError executePacket(const D3dCapturePacket &packet,
        bool immediate_present, const D3dInterpReplayHost &host);

    RecompInterpSettings settings() const { return settings_; }
    bool active() const { return settings_.subframes > 1u; }

private:
    // One replay of a packet: sub-frame `sub` at `alpha`; the defaults replay it once, uninterpolated.
    struct PassPlan {
        uint32_t sub = 0u;
        bool final_sub = true;
        float alpha = 1.0f;
        uint32_t pace_fps = 60u;
        size_t first_draw = SIZE_MAX;  // SIZE_MAX: no draw splits the packet's invalidates/releases
        int64_t pace_deadline_ns = 0;  // RecompD3dPresentPacing::pace_deadline_ns
        uint64_t replay_serial = 0u;   // 0: no host.replay_draw calls

        // Whether a record other than a draw or PRESENT replays on this pass.
        bool runsOnPass(const D3dCapturePacket::Record &record,
            const RecompD3dPresenterCommand *command, size_t index) const;
    };

    RecompD3dPresenterError executeDirect(const D3dCapturePacket &packet, const D3dInterpReplayHost &host);
    RecompD3dPresenterError executeInterpolated(const D3dCapturePacket &packet, size_t first_draw,
        bool immediate_present, const D3dInterpReplayHost &host);
    RecompD3dPresenterError executePass(const D3dCapturePacket &packet, const PassPlan &plan,
        const D3dInterpReplayHost &host);
    RecompD3dPresenterError executeRecord(const D3dCapturePacket &packet, size_t index,
        const PassPlan &plan, const D3dInterpReplayHost &host, RecompD3dPresenterCommand &scratch);
    void notePresent(bool interpolating);

    RecompInterpSettings settings_{};
    D3dFrameInterpolator interpolator_{};
    D3dVrrPacer pacer_{};
    std::chrono::steady_clock::time_point present_window_start_{};
    uint32_t present_count_ = 0u;
    bool unpaced_ = false;
    bool replay_cache_ = true;  // RECOMP_D3D_REPLAY_CACHE=0: no host.replay_draw calls
    uint64_t replay_serial_ = 0u;
    bool split_frame_ = false;
};

#endif
