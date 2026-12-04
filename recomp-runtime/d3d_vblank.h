#ifndef DOAXBV_RECOMP_D3D_VBLANK_H
#define DOAXBV_RECOMP_D3D_VBLANK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void recomp_d3d_vblank_reset(void);
// The presenter's vblank marks are guest time, so a state rewind restores them.
void recomp_d3d_vblank_state_save(uint64_t *state);
void recomp_d3d_vblank_state_restore(const uint64_t *state);
void recomp_d3d_wait_vblank(void);
void recomp_d3d_wait_present(void);
// RECOMP_PERF_COUNTER: tallies a guest BlockUntilVerticalBlank by return address and
// reports, once a second, those callers and the vblank waits Present added.
void recomp_d3d_note_block(uint32_t return_address);
// Host milliseconds the guest thread has slept in vblank waits; the pacing report resets it.
extern double recomp_d3d_vblank_wait_ms;
// RECOMP_PERF_COUNTER: per-frame breakdown appended to "recomp vblank miss" lines.
// The runner points this at the kernel's per-thread run times; submit ms is the draw-queue copy.
extern void (*recomp_d3d_frame_breakdown)(char *out, size_t size);
extern unsigned recomp_d3d_submit_count;
extern double recomp_d3d_submit_mb;
// Sleeps the calling thread until a steady_clock time, in nanoseconds since its epoch.
void recomp_d3d_sleep_until(long long steady_ns);
// Returns and resets microseconds spent sleeping in recomp_d3d_sleep_until on this thread.
int64_t recomp_d3d_take_thread_sleep_us(void);
// Under the frame clock, holds real PRESENT commands to the guest's 1/60 s grid
// on the host clock, so a display accepting presents faster than 60 Hz cannot
// run the guest fast. Offline and fast-forwarded presents return at once.
// flush, when set, runs before a hold, so the GPU renders during it.
struct RecompD3dPresenter;
void recomp_d3d_pace_present(void (*flush)(struct RecompD3dPresenter *), struct RecompD3dPresenter *presenter);
// Same pacing at an interpolated present rate (e.g. 120 or 240 fps).
void recomp_d3d_pace_present_rate(void (*flush)(struct RecompD3dPresenter *), struct RecompD3dPresenter *presenter,
    uint32_t fps);
// RECOMP_D3D_VRR: the present slot after previous_ns on the guest's exact 1/60 s
// grid; a late frame presents now and moves the grid, as the guest timer does.
long long recomp_d3d_vrr_slot(long long previous_ns, long long now_ns);
// Same VRR grid at an arbitrary integer present rate (60, 120, 180, 240).
long long recomp_d3d_vrr_slot_rate(long long previous_ns, long long now_ns, uint32_t fps);

#ifdef __cplusplus
}
#endif

#endif
