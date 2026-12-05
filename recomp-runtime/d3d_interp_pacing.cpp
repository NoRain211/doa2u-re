// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_interp_pacing.h"

#include <algorithm>
#include <cstdio>

void D3dVrrPacer::reset(uint32_t max_subframes)
{
    max_ = (std::max)(1u, max_subframes);
    active_ = max_;
    enterHold(0u);
    for (uint32_t &ticks : backoff_) ticks = kMinHoldTicks;
    streak_ = 0;
    early_probe_ = EarlyProbe::None;
    tick_grid_us_ = 0;
    subn_work_us_.value = 0;
    commit_work_us_.value = 0;
    perf_ticks_ = perf_sheds_ = perf_lag_drops_ = perf_subn_count_ = 0u;
    perf_prep_us_ = perf_commit_us_ = perf_sub0_us_ = perf_subn_us_ = 0;
}

void D3dVrrPacer::enterHold(uint32_t ticks)
{
    phase_ = Phase::HOLD;
    countdown_ = ticks;
}

void D3dVrrPacer::noteTier(uint32_t from, uint32_t to, const char *why) const
{
    if (!perf_log_) return;
    std::fprintf(stderr, "recomp interp: tier %u->%u (%s, hold %u ticks)\n",
        from * 60u, to * 60u, why, phase_ == Phase::HOLD ? countdown_ : 0u);
}

void D3dVrrPacer::beginTick(Mode mode, int64_t prep_start_us, int64_t prep_end_us, bool guest_lag)
{
    mode_ = mode;
    const bool adaptive = mode == Mode::ADAPTIVE;
    // prepare() and the commit() inside the final sub-frame count against the tick.
    tick_start_us_ = adaptive ? prep_start_us : 0;
    prep_us_ = adaptive ? prep_end_us - prep_start_us : 0;
    sub0_work_us_ = 0;
    target_n_ = adaptive ? (std::max)(1u, (std::min)(active_, max_)) : max_;
    /* The guest waited on the previous packet, so the present grid is behind the
       guest: drop one intermediate subframe at the same slot rate to pay it back
       (e.g. 3 x 4.17 ms) instead of letting the lag grow into a missed guest frame. */
    lag_tick_ = adaptive && guest_lag && target_n_ > 1u;
    pace_n_ = target_n_;
    if (lag_tick_) --target_n_;
    shrank_ = false;
    tick_sleep_us_ = 0;
    if (!adaptive) return;
    advanceGrid(prep_start_us);
    if (perf_log_) perf_prep_us_ += prep_us_;
}

void D3dVrrPacer::advanceGrid(int64_t prep_start_us)
{
    const int64_t initial_slot_us = kTickPeriodUs / static_cast<int64_t>(pace_n_);
    if (lag_tick_) {
        tick_grid_us_ = prep_start_us + static_cast<int64_t>(target_n_) * initial_slot_us - kFinishHeadroomUs;
    } else {
        const int64_t raw_target = prep_start_us + kTickTargetUs;
        const int64_t next_grid = tick_grid_us_ + kTickPeriodUs;
        /* Keep the 60 Hz phase locked across 5-10 ms guest-busy spikes so the
           presenter does not sleep past the next guest vblank and trip guest_lag:
           re-anchor only when the next grid point is under 6 ms away or more
           than 0.4 ms late, and let a locked grid drift at most 0.25 ms late. */
        if (tick_grid_us_ <= 0 || next_grid < prep_start_us + 6000 || next_grid > raw_target + 400) {
            tick_grid_us_ = raw_target;
        } else {
            tick_grid_us_ = (std::min)(next_grid, raw_target + 250);
        }
    }
    last_slot_us_ = tick_grid_us_ - static_cast<int64_t>(target_n_) * initial_slot_us;
}

int64_t D3dVrrPacer::deadlineUs(uint32_t sub) const
{
    if (mode_ != Mode::ADAPTIVE) return 0;
    if (sub + 1u >= target_n_) return tick_grid_us_;
    // Spread the remaining presents over what is left of the tick, never slower than the slot rate.
    const int64_t slot_us = kTickPeriodUs / static_cast<int64_t>(pace_n_);
    const int64_t remaining = static_cast<int64_t>(target_n_ - sub);
    const int64_t window_us = (std::max)(int64_t{0}, tick_grid_us_ - last_slot_us_);
    return last_slot_us_ + (std::min)(slot_us, window_us / remaining);
}

int64_t D3dVrrPacer::paceDeadlineNs(uint32_t sub) const
{
    const int64_t deadline_us = deadlineUs(sub);
    return deadline_us > 0 ? deadline_us * 1000 : 0;
}

void D3dVrrPacer::noteCommit(int64_t duration_us)
{
    if (mode_ != Mode::ADAPTIVE) return;
    const int64_t commit_us = (std::max)(int64_t{0}, duration_us);
    commit_work_us_.add(commit_us);
    if (perf_log_) perf_commit_us_ += commit_us;
}

void D3dVrrPacer::endPass(uint32_t sub, int64_t pass_start_us, int64_t pass_end_us, int64_t sleep_us)
{
    if (mode_ != Mode::ADAPTIVE) return;
    sleep_us = (std::max)(int64_t{0}, sleep_us);
    tick_sleep_us_ += sleep_us;
    const int64_t work_us = (std::max)(int64_t{0}, pass_end_us - pass_start_us - sleep_us);
    const int64_t deadline_us = deadlineUs(sub);
    // A pass that slept ended on its deadline; one that did not ended late, less the submit it still runs.
    last_slot_us_ = sleep_us > 0 ? deadline_us : (std::max)(deadline_us, pass_end_us - kSubmitLeadUs);
    if (sub == 0u) {
        sub0_work_us_ = work_us;
        if (perf_log_) perf_sub0_us_ += work_us;
    } else {
        if (work_us <= kTickPeriodUs) subn_work_us_.add(work_us);
        if (perf_log_) {
            perf_subn_us_ += work_us;
            ++perf_subn_count_;
        }
    }
    if (sub + 1u >= target_n_) return;
    const int64_t elapsed_us = (std::max)(int64_t{0}, pass_end_us - tick_start_us_);
    const int64_t est_sub_us = sub == 0u && subn_work_us_.value > 0
        ? (std::min)(subn_work_us_.value, work_us) : work_us;
    /* Project remaining subframes using measured non-sleep work so a heavier
       first pass absorbs into sub1..subN's pace sleep instead of shedding. */
    while (target_n_ > sub + 2u &&
           elapsed_us + static_cast<int64_t>(target_n_ - 1u - sub) * (est_sub_us + kShedSubMarginUs) +
               commit_work_us_.value > kShedWorkBudgetUs) {
        --target_n_;
        pace_n_ = target_n_ + (lag_tick_ ? 1u : 0u);
        shrank_ = true;
    }
}

void D3dVrrPacer::stepDown()
{
    const uint32_t from = active_;
    const bool probing = phase_ == Phase::PROBE;
    if (probing) backoff_[from] = (std::min)(backoff_[from] * 2u, kMaxHoldTicks);
    if (early_probe_ == EarlyProbe::Active) early_probe_ = probing ? EarlyProbe::Spent : EarlyProbe::None;
    if (active_ > 1u) --active_;
    enterHold(backoff_[from]);
    streak_ = 0;
    noteTier(from, active_, probing ? "probe failed" : "overrun");
}

void D3dVrrPacer::noteCleanTick()
{
    if (streak_ > 0) streak_ = 0;
    if (phase_ == Phase::PROBE) {
        if (--countdown_ == 0u) {
            backoff_[active_] = kMinHoldTicks;
            early_probe_ = EarlyProbe::None;
            enterHold(active_ < max_ ? backoff_[active_ + 1u] : 0u);
        }
        return;
    }
    if (active_ >= max_) return;
    /* A backoff sized for a heavy scene outlasts it: once the next tier's
       projected work leaves 4 ms spare for 0.25 s, probe it once early. If
       that probe fails (e.g. rate-dependent GPU back-pressure), honor the
       full backoff until a normal hold expires or a probe succeeds. */
    const int64_t next_work_us = prep_us_ + sub0_work_us_ +
        static_cast<int64_t>(active_) * (subn_work_us_.value + kShedSubMarginUs) + commit_work_us_.value;
    if (early_probe_ != EarlyProbe::Spent && countdown_ > 1u && subn_work_us_.value > 0 &&
        next_work_us < kHeadroomWorkUs) {
        if (--streak_ <= -kHeadroomTicks) {
            countdown_ = 1u;
            early_probe_ = EarlyProbe::Active;
        }
    } else {
        streak_ = 0;
    }
    if (countdown_ > 0u) --countdown_;
    if (countdown_ == 0u) {
        if (early_probe_ != EarlyProbe::Active) early_probe_ = EarlyProbe::None;
        ++active_;
        phase_ = Phase::PROBE;
        countdown_ = kProbeTicks;
        streak_ = 0;
        noteTier(active_ - 1u, active_, "probe");
    }
}

void D3dVrrPacer::endTick(int64_t now_us)
{
    if (mode_ != Mode::ADAPTIVE) return;
    const int64_t tick_elapsed_us = (std::max)(int64_t{0}, now_us - tick_start_us_);
    const bool overran = shrank_ || (tick_elapsed_us > 17300 && tick_sleep_us_ < 500);
    if (overran) {
        streak_ = streak_ > 0 ? streak_ + 1 : 1;
        /* Require sustained overrun (3 ticks, or 2 during probation) before stepping
           down a tier so one-off shader compiles or DWM jitter never trigger a
           multi-second 120/180 fps penalty box. */
        if (streak_ >= (phase_ == Phase::PROBE ? 2 : 3)) stepDown();
    } else if (!lag_tick_) {
        // A clean lag catch-up tick neither counts as an overrun nor as headroom.
        noteCleanTick();
    }
    logPerf();
}

void D3dVrrPacer::logPerf()
{
    if (!perf_log_) return;
    perf_sheds_ += shrank_ ? 1u : 0u;
    perf_lag_drops_ += lag_tick_ ? 1u : 0u;
    if (++perf_ticks_ < 60u) return;
    const double tick_ms = perf_ticks_ * 1000.0;
    std::fprintf(stderr, "recomp interp: 1s tier=%u sheds=%u lag_drops=%u "
        "prep_ms=%.3f commit_ms=%.3f sub0_ms=%.3f subN_ms=%.3f\n",
        active_ * 60u, perf_sheds_, perf_lag_drops_,
        perf_prep_us_ / tick_ms, perf_commit_us_ / tick_ms, perf_sub0_us_ / tick_ms,
        perf_subn_count_ != 0u ? perf_subn_us_ / (perf_subn_count_ * 1000.0) : 0.0);
    perf_ticks_ = perf_sheds_ = perf_lag_drops_ = perf_subn_count_ = 0u;
    perf_prep_us_ = perf_commit_us_ = perf_sub0_us_ = perf_subn_us_ = 0;
}
