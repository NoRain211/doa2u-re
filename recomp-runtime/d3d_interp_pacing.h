// SPDX-License-Identifier: GPL-3.0-or-later
/* Clock-free VRR sub-frame pacing policy for presenter frame interpolation
   (d3d_interp.h). D3dInterpRunner reads the clock and the presenter's slot
   sleeps and hands them in; this object only decides how many sub-frames each
   60 Hz tick presents, at what slot rate and by which deadline.

   Per tick: beginTick() picks the tier (sub-frames) for the tick, dropping one
   intermediate sub-frame to pay back guest lag, and anchors the tick's final
   present to a 60 Hz grid that stays phase locked across guest busy spikes.
   paceDeadlineNs() spreads the sub-frames' presents over what is left of the
   tick. endPass() learns each pass's measured work and sheds sub-frames
   mid-tick when the remaining ones would miss the guest's next frame.
   endTick() moves the persistent tier: sustained overruns step down and back
   off that tier's next probe; clean ticks count a hold down, then probe the
   next tier up for a short probation. A hold sized for a heavy scene ends
   early once the next tier's projected work leaves headroom; if that early
   probe fails, the full hold applies until a normal probe runs. */
#ifndef DOA2U_RECOMP_D3D_INTERP_PACING_H
#define DOA2U_RECOMP_D3D_INTERP_PACING_H

#include "d3d_interp.h"

#include <cstdint>

class D3dVrrPacer {
public:
    // DISABLED presents every tick at max_subframes (immediate present or RECOMP_UNPACED).
    enum class Mode : uint8_t { DISABLED, ADAPTIVE };

    // Returns to the top tier and clears every hold, probe, backoff, grid and work estimate.
    void reset(uint32_t max_subframes);
    void setPerfLog(bool enabled) { perf_log_ = enabled; }

    // prep_start_us and prep_end_us bracket prepare(), the tick's first host work.
    void beginTick(Mode mode, int64_t prep_start_us, int64_t prep_end_us, bool guest_lag);
    // Sub-frames this tick presents; endPass() may lower it.
    uint32_t subframes() const { return target_n_; }
    // Present slot rate for this tick's sub-frames (a lag tick keeps the full tier's rate).
    uint32_t paceFps() const { return pace_n_ * 60u; }
    // Steady-clock deadline for sub-frame `sub`'s present in nanoseconds; 0 when not adaptive.
    int64_t paceDeadlineNs(uint32_t sub) const;
    // Host time commit() took inside the final sub-frame, before its pass.
    void noteCommit(int64_t duration_us);
    // After sub-frame `sub` presents: its pass bounds and the slot sleep it took.
    void endPass(uint32_t sub, int64_t pass_start_us, int64_t pass_end_us, int64_t sleep_us);
    // After the tick's last sub-frame, unless the packet failed or the presenter stopped.
    void endTick(int64_t now_us);

    Mode mode() const { return mode_; }
    uint32_t tier() const { return active_; }

private:
    enum class Phase : uint8_t {
        HOLD,   // countdown ticks of headroom before probing the next tier up
        PROBE,  // countdown ticks of probation after stepping up
    };
    enum class EarlyProbe : uint8_t {
        None,
        Active,  // the current probe started from a headroom cutoff of its hold
        Spent,   // an early probe failed: honor full holds until a normal probe starts
    };

    // A work estimate that follows rises faster than falls: (value * keep + sample) / (keep + 1).
    struct PeakEma {
        int64_t rise_keep;
        int64_t fall_keep;
        int64_t value = 0;
        void add(int64_t sample)
        {
            const int64_t keep = sample >= value ? rise_keep : fall_keep;
            value = value == 0 ? sample : (value * keep + sample) / (keep + 1);
        }
    };

    static constexpr uint32_t kMinHoldTicks = 90u;      // 1.5 s at 60 Hz before probing higher
    static constexpr uint32_t kMaxHoldTicks = 360u;     // 6.0 s backoff cap when sustained GPU-bound
    static constexpr uint32_t kProbeTicks = 12u;        // 0.2 s probation window after stepping up
    static constexpr int64_t kTickPeriodUs = 16667;     // one 60 Hz guest tick
    static constexpr int64_t kFinishHeadroomUs = 1500;  // post-sleep submit/clear + guest-jitter margin before next vblank
    static constexpr int64_t kTickTargetUs = kTickPeriodUs - kFinishHeadroomUs;
    static constexpr int64_t kSubmitLeadUs = 350;       // post-sleep swapchain acquire+submit estimate
    static constexpr int64_t kShedWorkBudgetUs = 16200; // mid-tick non-sleep work projection ceiling
    static constexpr int64_t kShedSubMarginUs = 200;    // per-subframe safety margin on work projection
    static constexpr int64_t kHeadroomWorkUs = 12500;   // next tier's projected work that cuts a hold short
    static constexpr int32_t kHeadroomTicks = 15;       // 0.25 s of that headroom before probing

    void advanceGrid(int64_t prep_start_us);
    int64_t deadlineUs(uint32_t sub) const;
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
    int32_t streak_ = 0;  // > 0: consecutive overrun ticks; < 0: consecutive headroom ticks in a hold
    EarlyProbe early_probe_ = EarlyProbe::None;
    int64_t tick_grid_us_ = 0;     // 60 Hz target finish deadline for the current tick's final pace sleep
    PeakEma subn_work_us_{1, 3};   // later passes' non-sleep work
    PeakEma commit_work_us_{0, 7}; // commit() duration

    // Current tick.
    Mode mode_ = Mode::DISABLED;
    int64_t tick_start_us_ = 0;
    int64_t prep_us_ = 0;
    int64_t sub0_work_us_ = 0;
    int64_t last_slot_us_ = 0;     // where the previous present's slot ended (or the tick's first slot starts)
    uint32_t target_n_ = 1u;
    uint32_t pace_n_ = 1u;
    bool lag_tick_ = false;
    bool shrank_ = false;
    int64_t tick_sleep_us_ = 0;

    bool perf_log_ = false;  // RECOMP_PERF_COUNTER: tier changes and a 1 Hz shed/lag/CPU summary
    uint32_t perf_ticks_ = 0u;
    uint32_t perf_sheds_ = 0u;
    uint32_t perf_lag_drops_ = 0u;
    uint32_t perf_subn_count_ = 0u;
    int64_t perf_prep_us_ = 0;
    int64_t perf_commit_us_ = 0;
    int64_t perf_sub0_us_ = 0;
    int64_t perf_subn_us_ = 0;
};

#endif
