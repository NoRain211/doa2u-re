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
    overrun_streak_ = 0u;
    last_commit_us_ = 0;
    perf_ticks_ = perf_sheds_ = perf_lag_drops_ = 0u;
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

void D3dVrrPacer::beginTick(Mode mode, int64_t tick_now_us, bool guest_lag)
{
    mode_ = mode;
    const bool adaptive = mode == Mode::ADAPTIVE;
    // prepare() and the previous commit() scale with draw count, so both count against the tick.
    tick_start_us_ = adaptive ? tick_now_us - last_commit_us_ : 0;
    target_n_ = adaptive ? (std::max)(1u, (std::min)(active_, max_)) : max_;
    /* The guest waited on the previous packet, so the present grid is behind the
       guest: drop one intermediate subframe at the same slot rate to pay it back
       (e.g. 3 x 4.17 ms) instead of letting the lag grow into a missed guest frame. */
    lag_tick_ = adaptive && guest_lag && target_n_ > 1u;
    pace_n_ = target_n_;
    if (lag_tick_) --target_n_;
    shrank_ = false;
    tick_sleep_us_ = 0;
}

void D3dVrrPacer::endPass(uint32_t sub, int64_t pass_end_us, int64_t sleep_us)
{
    if (mode_ != Mode::ADAPTIVE) return;
    tick_sleep_us_ += (std::max)(int64_t{0}, sleep_us);
    if (sub + 1u >= target_n_) return;
    const int64_t elapsed_us = (std::max)(int64_t{0}, pass_end_us - tick_start_us_);
    /* Project the remaining subframes at the slot cadence they will pace at
       rather than multiplying a single subframe's jitter across the tick. */
    while (target_n_ > sub + 2u &&
           elapsed_us + static_cast<int64_t>(target_n_ - 1u - sub) *
               static_cast<int64_t>(16667u / pace_n_) > kShedProjectUs) {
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
    if (active_ > 1u) --active_;
    enterHold(backoff_[from]);
    overrun_streak_ = 0u;
    noteTier(from, active_, probing ? "probe failed" : "overrun");
}

void D3dVrrPacer::noteCleanTick()
{
    overrun_streak_ = 0u;
    if (phase_ == Phase::PROBE) {
        if (--countdown_ == 0u) {
            backoff_[active_] = kMinHoldTicks;
            enterHold(active_ < max_ ? backoff_[active_ + 1u] : 0u);
        }
    } else if (active_ < max_) {
        if (countdown_ > 0u) --countdown_;
        if (countdown_ == 0u) {
            ++active_;
            phase_ = Phase::PROBE;
            countdown_ = kProbeTicks;
            noteTier(active_ - 1u, active_, "probe");
        }
    }
}

void D3dVrrPacer::endTick(int64_t now_us)
{
    if (mode_ != Mode::ADAPTIVE) return;
    const int64_t tick_elapsed_us = (std::max)(int64_t{0}, now_us - tick_start_us_);
    const bool overran = shrank_ || (tick_elapsed_us > 17300 && tick_sleep_us_ < 500);
    if (overran) {
        /* Require sustained overrun (3 ticks, or 2 during probation) before stepping
           down a tier so one-off shader compiles or DWM jitter never trigger a
           multi-second 120/180 fps penalty box. */
        if (++overrun_streak_ >= (phase_ == Phase::PROBE ? 2u : 3u)) stepDown();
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
    if (perf_sheds_ != 0u || perf_lag_drops_ != 0u) {
        std::fprintf(stderr, "recomp interp: 1s tier=%u sheds=%u lag_drops=%u\n",
            active_ * 60u, perf_sheds_, perf_lag_drops_);
    }
    perf_ticks_ = perf_sheds_ = perf_lag_drops_ = 0u;
}

void D3dVrrPacer::noteCommit(int64_t duration_us)
{
    last_commit_us_ = (std::max)(int64_t{0}, duration_us);
}
