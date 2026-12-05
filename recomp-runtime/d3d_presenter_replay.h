// SPDX-License-Identifier: GPL-3.0-or-later
/* Glue shared by the threaded (d3d_presenter_thread.cpp) and inline
   (d3d_presenter_inline.cpp) presenters: the backend callbacks both hand
   D3dInterpRunner, and the immediate-present setting it reads. */
#ifndef DOA2U_RECOMP_D3D_PRESENTER_REPLAY_H
#define DOA2U_RECOMP_D3D_PRESENTER_REPLAY_H

#include "d3d_interp_runner.h"
#include "d3d_presenter_backend.h"
#include "d3d_vblank.h"

#include <atomic>

// recomp_d3d_presenter_set_immediate_present; adaptive interpolation pacing is off while it is set.
inline std::atomic<bool> recomp_d3d_replay_immediate_present{false};

/* D3dCapturePacket::setLineBatchMin for presenter packets: line runs merge past
   the interpolator's bucket cap. RECOMP_D3D_BATCH_LINES=0 keeps one command per
   line draw for A/B checks. */
inline uint32_t recompD3dReplayLineBatchMin()
{
    return recompD3dEnvFlag("RECOMP_D3D_BATCH_LINES", true) ? D3dFrameInterpolator::kMaxBucketMatch + 1u : 0u;
}

// host.context of backendReplayHost(); owner is the presenter's own state for its extra callbacks.
struct BackendReplayContext {
    RecompD3dPresenter *backend = nullptr;
    void *owner = nullptr;
};

inline RecompD3dPresenter *replayBackend(void *context)
{
    return static_cast<BackendReplayContext *>(context)->backend;
}

/* Submits, releases, paces PRESENT (unless the backend paces it), reports
   textures and, on SDL_GPU, names replayed draws on the backend. The threaded presenter adds coverage, guest lag,
   stop and error callbacks. */
inline D3dInterpReplayHost backendReplayHost(BackendReplayContext &context)
{
    D3dInterpReplayHost host{};
    host.context = &context;
    host.submit = [](void *p, const RecompD3dPresenterCommand *cmd) {
        return d3d_backend_submit(replayBackend(p), cmd);
    };
    host.release_memory = [](void *p, uint32_t base, uint32_t size, bool release_heap) {
        return d3d_backend_release_memory(replayBackend(p), base, size, release_heap);
    };
    host.pace_present = [](void *p, uint32_t target_fps) {
        RecompD3dPresenter *backend = replayBackend(p);
        if (!d3d_backend_paces_present(backend)) recomp_d3d_pace_present(d3d_backend_flush, backend, target_fps);
    };
    host.take_pace_sleep_us = [](void *) { return recomp_d3d_take_thread_sleep_us(); };
    host.report_textures = [](void *) { d3d_backend_report_draw_textures(); };
#ifdef RECOMP_PRESENTER_SDL_GPU
    host.replay_draw = [](void *p, uint64_t serial, uint32_t index, bool packet_geometry) {
        d3d_backend_replay_draw(replayBackend(p), serial, index, packet_geometry);
    };
#endif
    return host;
}

#endif
