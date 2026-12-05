// SPDX-License-Identifier: GPL-3.0-or-later
/* Clock-free VRR sub-frame pacing policy for presenter frame interpolation
   (d3d_interp.h). D3dInterpRunner reads the clock and the presenter's slot
   sleeps and hands them in; this object only decides how many sub-frames each
   60 Hz tick presents and at what slot rate.

   Per tick: beginTick() picks the tier (sub-frames) for the tick, dropping one
   intermediate sub-frame to pay back guest lag. endPass() sheds sub-frames
   mid-tick when the remaining ones, projected at their slot rate, would miss
   the guest's next frame. endTick() moves the persistent tier: sustained
   overruns step down and back off that tier's next probe; clean ticks count a
   hold down, then probe the next tier up for a short probation. */
#ifndef DOA2U_RECOMP_D3D_INTERP_PACING_H
#define DOA2U_RECOMP_D3D_INTERP_PACING_H

#include "d3d_interp.h"

#include <cstdint>

class D3dVrrPacer {
public:
    // DISABLED presents every tick at max_subframes (immediate present or RECOMP_UNPACED).
    enum class Mode : uint8_t { DISABLED, ADAPTIVE };

    // Returns to the top tier and clears every hold, probe and backoff.
    void reset(uint32_t max_subframes);
    void setPerfLog(bool enabled) { perf_log_ = enabled; }

    // tick_now_us is read before prepare(); the previous tick's commit time is charged to it.
    void beginTick(Mode mode, int64_t tick_now_us, bool guest_lag);
    // Sub-frames this tick presents; endPass() may lower it.
    uint32_t subframes() const { return target_n_; }
    // Present slot rate for this tick's sub-frames (a lag tick keeps the full tier's rate).
    uint32_t paceFps() const { return pace_n_ * 60u; }
    // After sub-frame `sub` presents: pass_end_us and the slot sleep it took.
    void endPass(uint32_t sub, int64_t pass_end_us, int64_t sleep_us);
    // After the tick's last sub-frame, unless the packet failed or the presenter stopped.
    void endTick(int64_t now_us);
    // Host time commit() took, charged to the next tick's budget.
    void noteCommit(int64_t duration_us);

    Mode mode() const { return mode_; }
    uint32_t tier() const { return active_; }

private:
    enum class Phase : uint8_t {
        HOLD,   // countdown ticks of headroom before probing the next tier up
        PROBE,  // countdown ticks of probation after stepping up
    };

    static constexpr uint32_t kMinHoldTicks = 90u;   // 1.5 s at 60 Hz before probing higher
    static constexpr uint32_t kMaxHoldTicks = 360u;  // 6.0 s backoff cap when sustained GPU-bound
    static constexpr uint32_t kProbeTicks = 12u;     // 0.2 s probation window after stepping up
    static constexpr int64_t kShedProjectUs = 17000; // mid-tick projection limit (16.67 ms + slot jitter)

    void enterHold(uint32_t ticks);
    void stepDown();
    void noteCleanTick();
    void noteTier(uint32_t from, uint32_t to, const char *why) const;
    void logPerf();

    // Persistent tier state.
    uint32_t max_ = 1u;
    uint32_t active_ = 1u;
    Phase phase_ = Phase::HOLD;
    uint32_t countdown_ = 0u;
    uint32_t backoff_[kRecompInterpMaxSubframes + 1u]{}; // indexed by tier; a failed probe backs off only its own tier
    uint32_t overrun_streak_ = 0u;
    int64_t last_commit_us_ = 0;

    // Current tick.
    Mode mode_ = Mode::DISABLED;
    int64_t tick_start_us_ = 0;
    uint32_t target_n_ = 1u;
    uint32_t pace_n_ = 1u;
    bool lag_tick_ = false;
    bool shrank_ = false;
    int64_t tick_sleep_us_ = 0;

    bool perf_log_ = false;  // RECOMP_PERF_COUNTER: tier changes and a 1 Hz shed/lag summary
    uint32_t perf_ticks_ = 0u;
    uint32_t perf_sheds_ = 0u;
    uint32_t perf_lag_drops_ = 0u;
};

#endif
