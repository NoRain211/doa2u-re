// SPDX-License-Identifier: GPL-3.0-or-later
// D3dVrrPacer policy driven with plain numbers, then end-to-end pacing through
// D3dInterpRunner::executePacket on a simulated presenter clock.
#include "d3d_interp_pacing.h"
#include "d3d_interp_test_support.h"

#include <vector>

using namespace interp_test;

namespace {

using Mode = D3dVrrPacer::Mode;

// Drives D3dVrrPacer the way D3dInterpRunner does, on a simulated clock.
struct PacerSim {
    D3dVrrPacer pacer;
    int64_t clock_us = 1000000;
    std::vector<uint32_t> rates;  // the slot rate each presented sub-frame paced at

    explicit PacerSim(uint32_t max_subframes) { pacer.reset(max_subframes); }

    /* One tick: each sub-frame takes work_us then a sleep_us slot sleep, and the
       final one tail_us more. Returns the sub-frames presented. */
    uint32_t tick(int64_t work_us, int64_t sleep_us, bool lag = false, Mode mode = Mode::ADAPTIVE,
        int64_t tail_us = 0)
    {
        rates.clear();
        pacer.beginTick(mode, clock_us, lag);
        for (uint32_t sub = 0u; sub < pacer.subframes(); ++sub) {
            rates.push_back(pacer.paceFps());
            clock_us += work_us + sleep_us + (sub + 1u == pacer.subframes() ? tail_us : 0);
            pacer.endPass(sub, clock_us, sleep_us);
        }
        pacer.endTick(clock_us);
        return static_cast<uint32_t>(rates.size());
    }

    // Ticks at one load until the tier becomes `tier`; returns how many it took (limit + 1 if never).
    uint32_t ticksUntilTier(uint32_t tier, int64_t work_us, int64_t sleep_us, uint32_t limit = 1000u)
    {
        for (uint32_t ticks = 1u; ticks <= limit; ++ticks) {
            tick(work_us, sleep_us);
            if (pacer.tier() == tier) return ticks;
        }
        return limit + 1u;
    }

    bool ratesAre(std::initializer_list<uint32_t> expected) const
    {
        return std::vector<uint32_t>(expected) == rates;
    }
};

// 5.0 ms GPU-bound sub-frames fit 180 fps (15 ms) but not 240 fps (20 ms).
constexpr int64_t kFits180Us = 5000;

// --- D3dVrrPacer policy ---

bool pacerResetStartsAtTopTier()
{
    PacerSim sim(4u);
    CHECK(sim.pacer.tier() == 4u);
    CHECK(sim.tick(3000, 1000) == 4u && sim.ratesAre({240u, 240u, 240u, 240u}));
    PacerSim off(0u);  // 60 fps clamps to a single sub-frame
    CHECK(off.pacer.tier() == 1u);
    CHECK(off.tick(20000, 0) == 1u && off.ratesAre({60u}));
    CHECK(off.tick(3000, 0, true) == 1u);  // nothing to drop for guest lag at 60
    return true;
}

bool pacerDisabledPresentsEverySubframe()
{
    PacerSim sim(4u);
    for (int t = 0; t < 3; ++t) sim.tick(kFits180Us, 0);
    CHECK(sim.pacer.tier() == 3u);
    // Immediate present or RECOMP_UNPACED: every sub-frame at the full rate, tier state untouched.
    for (int t = 0; t < 10; ++t) {
        CHECK(sim.tick(20000, 0, true, Mode::DISABLED) == 4u && sim.ratesAre({240u, 240u, 240u, 240u}));
        CHECK(sim.pacer.mode() == Mode::DISABLED && sim.pacer.tier() == 3u);
    }
    return true;
}

bool pacerShedsWhenProjectionMissesTick()
{
    PacerSim sim(4u);
    // After 5 ms, three more 4.17 ms slots end at 17.5 ms; two 5.56 ms slots end at 16.1 ms.
    CHECK(sim.tick(kFits180Us, 0) == 3u && sim.ratesAre({240u, 180u, 180u}));
    CHECK(sim.pacer.tier() == 4u);  // one shed tick is not yet a tier drop
    return true;
}

bool pacerProjectsAtSlotRate()
{
    PacerSim sim(4u);
    // A 7.5 ms first sub-frame sheds to 2 (7.5 + 8.33 ms), not 3 (7.5 + 2 x 5.56 = 18.6 ms).
    CHECK(sim.tick(7500, 0) == 2u && sim.ratesAre({240u, 120u}));
    return true;
}

bool pacerOneOffHitchKeepsTier()
{
    PacerSim sim(4u);
    for (int t = 0; t < 10; ++t) CHECK(sim.tick(3000, 1250) == 4u);
    CHECK(sim.tick(45000, 0) == 2u);  // a shader compile sheds its own tick
    CHECK(sim.tick(3000, 1200) == 4u && sim.pacer.tier() == 4u);
    return true;
}

bool pacerOverrunNeedsLowSleepAndThreeTicks()
{
    PacerSim sim(4u);
    // An 18 ms tick that slept 4 ms in its slots is VRR wake jitter, not an overrun.
    for (int t = 0; t < 10; ++t) CHECK(sim.tick(3000, 1000, false, Mode::ADAPTIVE, 2000) == 4u);
    CHECK(sim.pacer.tier() == 4u);
    // The same 18 ms without sleep is; the third such tick steps down.
    CHECK(sim.tick(4000, 0, false, Mode::ADAPTIVE, 2000) == 4u && sim.pacer.tier() == 4u);
    CHECK(sim.tick(4000, 0, false, Mode::ADAPTIVE, 2000) == 4u && sim.pacer.tier() == 4u);
    CHECK(sim.tick(4000, 0, false, Mode::ADAPTIVE, 2000) == 4u && sim.pacer.tier() == 3u);
    return true;
}

bool pacerHoldThenProbeWithBackoff()
{
    PacerSim sim(4u);
    for (int t = 0; t < 3; ++t) sim.tick(kFits180Us, 0);
    CHECK(sim.pacer.tier() == 3u);
    CHECK(sim.tick(kFits180Us, 0) == 3u && sim.ratesAre({180u, 180u, 180u}));
    // Hold 90 ticks (1.5 s), probe 240, fail in 2 overrun ticks; each failure doubles the hold to a 6 s cap.
    CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == 89u);  // one hold tick ran just above
    for (uint32_t hold : {180u, 360u, 360u}) {
        CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 2u);
        CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == hold);
    }
    return true;
}

bool pacerProbeSuccessClearsBackoff()
{
    PacerSim sim(4u);
    for (int t = 0; t < 3; ++t) sim.tick(kFits180Us, 0);
    CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == 90u);
    CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 2u);  // failed probe: 240 now holds 180 ticks
    CHECK(sim.ticksUntilTier(4u, 3000, 1000) == 180u);
    for (int t = 0; t < 12; ++t) CHECK(sim.tick(3000, 1000) == 4u);  // probation passes
    // A later drop holds the minimum again.
    CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 3u);
    CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == 90u);
    return true;
}

bool pacerBackoffIsPerTier()
{
    PacerSim sim(4u);
    for (int t = 0; t < 3; ++t) sim.tick(kFits180Us, 0);
    CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == 90u);
    for (uint32_t hold : {180u, 360u}) {
        CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 2u);
        CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == hold);
    }
    CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 2u);
    // 240's hold is at its 6 s cap; a brief overload at 180 drops to 120 ...
    CHECK(sim.ticksUntilTier(2u, 6500, 0) == 3u);
    // ... and 180 re-probes after the minimum hold, its own, then passes probation.
    CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 90u);
    for (int t = 0; t < 12; ++t) CHECK(sim.tick(kFits180Us, 0) == 3u);
    CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == 360u);
    return true;
}

bool pacerLagTickDropsOneSubframeAtFullRate()
{
    PacerSim sim(4u);
    CHECK(sim.tick(3000, 1167, true) == 3u && sim.ratesAre({240u, 240u, 240u}));
    CHECK(sim.tick(3000, 1167) == 4u && sim.pacer.tier() == 4u);
    // Lag ticks count neither as overruns nor as hold progress.
    for (int t = 0; t < 3; ++t) sim.tick(kFits180Us, 0);
    CHECK(sim.pacer.tier() == 3u);
    for (int t = 0; t < 50; ++t) CHECK(sim.tick(kFits180Us, 0, true) == 2u && sim.ratesAre({180u, 180u}));
    CHECK(sim.pacer.tier() == 3u);
    CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == 90u);
    return true;
}

bool pacerLagShedKeepsSlotOneTierUp()
{
    PacerSim sim(4u);
    // Lag drops 4 -> 3 at 240; 9 ms + 2 x 4.17 ms misses the tick, so shed to 2 at the 180 slot.
    CHECK(sim.tick(9000, 0, true) == 2u && sim.ratesAre({240u, 180u}));
    return true;
}

bool pacerCommitTimeCountsAgainstTick()
{
    PacerSim sim(4u);
    CHECK(sim.tick(3000, 1000) == 4u);
    sim.pacer.noteCommit(2000);  // 2 ms of commit() before this tick's clock read
    CHECK(sim.tick(3000, 1000) == 2u);
    sim.pacer.noteCommit(-500);  // a clock step back counts as none
    CHECK(sim.tick(3000, 1000) == 4u);
    return true;
}

// --- D3dInterpRunner::executePacket end to end ---

// A 240 fps runner on a SimHost replaying one triangle that moves 0 -> 1 between frames.
struct RunnerFixture {
    Scene scene;
    D3dCapturePacket still = scene.frame(0x8888u, 0.0f);
    D3dCapturePacket moved = scene.frame(0x8888u, 1.0f);
    FpsOverride fps{240u};
    D3dInterpRunner runner;
    SimHost sim;

    RunnerFixture() { runner.init(); }
    bool tick(bool is_moved) { return sim.tick(runner, is_moved ? moved : still); }
    // The first frame has no previous one and replays once.
    bool prime() { return tick(false) && sim.pace_rates.size() == 1u; }
    bool alphasAre(std::initializer_list<float> alphas) const
    {
        if (sim.draw_tx.size() != alphas.size()) return false;
        size_t i = 0u;
        for (float alpha : alphas)
            if (!approx(sim.draw_tx[i++], scene.transformX(alpha), 1e-3f)) return false;
        return true;
    }
};

// 6.5 ms GPU-bound: 3 shed ticks at 240, 3 at 180, then a clean one at 120; ends on `still`.
bool dropTo120(RunnerFixture &f)
{
    f.sim.work_us = 6500;
    f.sim.sleep_us = 0;
    for (int t = 0; t < 7; ++t) CHECK(f.tick(t & 1));
    return true;
}

bool runnerHitchAndSlotOvershootKeep240()
{
    RunnerFixture f;
    f.sim.work_us = 3000;
    f.sim.sleep_us = 1250;  // VRR slot overshoot: 4.25 ms per sub-frame
    CHECK(f.prime());
    for (int t = 0; t < 10; ++t) {
        CHECK(f.tick(t & 1));
        CHECK(f.sim.pace_rates.size() == 4u && f.sim.pace_rates.back() == 240u);
    }
    f.sim.work_us = 45000;  // one-off shader compile
    f.sim.sleep_us = 0;
    CHECK(f.tick(false));
    CHECK(f.sim.pace_rates.size() == 2u);
    f.sim.work_us = 3000;
    f.sim.sleep_us = 1200;
    CHECK(f.tick(true));
    CHECK(f.sim.pace_rates.size() == 4u && f.sim.pace_rates.back() == 240u);
    return true;
}

bool runnerSteps240To180WithEvenAlphas()
{
    RunnerFixture f;
    f.sim.work_us = kFits180Us;
    f.sim.sleep_us = 0;
    CHECK(f.prime());
    // The old guard failed to shed here and ran at 50 Hz; now each tick sheds to 3 (15 ms).
    for (int t = 0; t < 3; ++t) {
        const int64_t before = f.sim.clock_us;
        CHECK(f.tick(t & 1));
        CHECK(f.sim.pace_rates.size() == 3u);
        CHECK(f.sim.clock_us - before == 15000);
    }
    CHECK(f.tick(true));
    CHECK(f.sim.pace_rates == std::vector<uint32_t>({180u, 180u, 180u}));
    CHECK(f.alphasAre({1.0f / 3.0f, 2.0f / 3.0f, 1.0f}));
    return true;
}

bool runnerSteps180To120WithEvenAlphas()
{
    RunnerFixture f;
    CHECK(f.prime());
    CHECK(dropTo120(f));
    CHECK(f.tick(true));
    CHECK(f.sim.pace_rates == std::vector<uint32_t>({120u, 120u}));
    CHECK(f.alphasAre({0.5f, 1.0f}));
    return true;
}

bool runnerRecovers120To240()
{
    RunnerFixture f;
    CHECK(f.prime());
    CHECK(dropTo120(f));
    f.sim.work_us = 2500;
    f.sim.sleep_us = 1500;
    for (int t = 0; t < 250; ++t) CHECK(f.tick(t & 1));
    CHECK(f.sim.pace_rates.size() == 4u && f.sim.pace_rates[0] == 240u);
    return true;
}

bool runnerBorderlineLoadSteps240To180()
{
    RunnerFixture f;
    f.sim.work_us = 4350;  // the 4th sub-frame would end at 17.4 ms, so every tick sheds
    f.sim.sleep_us = 0;
    CHECK(f.prime());
    for (int t = 0; t < 4; ++t) CHECK(f.tick(t & 1));
    CHECK(f.sim.pace_rates.size() == 3u && f.sim.pace_rates[0] == 180u);
    return true;
}

bool runnerGuestLagDropsOneSubframe()
{
    RunnerFixture f;
    f.sim.work_us = 3000;
    f.sim.sleep_us = 1167;
    CHECK(f.prime());
    // 3 x 4.17 ms at the 240 Hz slot, alphas 1/3, 2/3, 1, and never an overrun.
    for (int t = 1; t <= 5; ++t) {
        f.sim.guest_lag = true;
        const int64_t before = f.sim.clock_us;
        CHECK(f.tick(t & 1));
        CHECK(f.sim.pace_rates == std::vector<uint32_t>({240u, 240u, 240u}));
        CHECK(f.sim.clock_us - before == 3 * 4167);
        CHECK(f.sim.draw_tx.size() == 3u);
    }
    CHECK(f.alphasAre({1.0f / 3.0f, 2.0f / 3.0f, 1.0f}));
    CHECK(f.tick(false));
    CHECK(f.sim.pace_rates.size() == 4u && f.sim.pace_rates[0] == 240u);
    return true;
}

bool runnerProjectsAtSlotRate()
{
    RunnerFixture f;
    f.sim.work_us = 7500;
    f.sim.sleep_us = 0;
    CHECK(f.prime());
    const int64_t before = f.sim.clock_us;
    CHECK(f.tick(true));
    CHECK(f.sim.pace_rates == std::vector<uint32_t>({240u, 120u}));
    CHECK(f.sim.clock_us - before == 15000);
    return true;
}

bool runnerBackoffIsPerTier()
{
    RunnerFixture f;
    f.sim.work_us = kFits180Us;
    f.sim.sleep_us = 0;
    CHECK(f.prime());
    for (int t = 1; t < 1200; ++t) CHECK(f.tick(t & 1));  // 240 probes fail -> 240 backoff reaches 6 s
    f.sim.work_us = 6500;                                  // brief overload at 180
    int t = 0;
    for (; t < 20 && !(f.sim.pace_rates.size() == 2u && f.sim.pace_rates[0] == 120u); ++t) CHECK(f.tick(t & 1));
    CHECK(f.sim.pace_rates.size() == 2u && f.sim.pace_rates[0] == 120u);
    f.sim.work_us = kFits180Us;
    int ticks_at_120 = 0;
    for (t = 0; t < 400; ++t) {
        CHECK(f.tick(t & 1));
        if (f.sim.pace_rates[0] != 120u) break;
        ++ticks_at_120;
    }
    CHECK(ticks_at_120 >= 85 && ticks_at_120 <= 92);  // 180's own minimum hold, not 240's 6 s
    CHECK(f.sim.pace_rates.size() == 3u && f.sim.pace_rates[0] == 180u);
    return true;
}

bool runnerHostOverheadCountsAgainstTick()
{
    RunnerFixture f;
    f.sim.work_us = 3000;
    f.sim.sleep_us = 1000;  // 4.0 ms sub-frames fit 240 alone
    CHECK(f.prime());
    CHECK(f.tick(true));
    CHECK(f.sim.pace_rates.size() == 4u);
    f.sim.now_step_us = 300;  // prepare()/commit() between clock reads push the projection over
    CHECK(f.tick(false));
    CHECK(f.tick(true));
    CHECK(f.sim.pace_rates.size() < 4u);
    return true;
}

bool runnerPartialPacketKeepsPacerTier()
{
    RunnerFixture f;
    CHECK(f.prime());
    CHECK(dropTo120(f));
    D3dCapturePacket coverage_pkt;
    RecompD3dPresenterCommand cov = f.scene.triangle(0x8888u, 0.0f);
    cov.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE;
    coverage_pkt.add(cov);
    coverage_pkt.seal();
    // A coverage probe between frames must keep both the stepped-down 120 Hz tier and previous frame.
    CHECK(f.sim.tick(f.runner, coverage_pkt));
    CHECK(f.sim.pace_rates.empty());
    CHECK(f.tick(true));
    CHECK(f.sim.pace_rates == std::vector<uint32_t>({120u, 120u}));
    CHECK(f.alphasAre({0.5f, 1.0f}));
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    static const TestCase tests[] = {
        {"pacer_reset_starts_at_top_tier", pacerResetStartsAtTopTier},
        {"pacer_disabled_presents_every_subframe", pacerDisabledPresentsEverySubframe},
        {"pacer_sheds_when_projection_misses_tick", pacerShedsWhenProjectionMissesTick},
        {"pacer_projects_at_slot_rate", pacerProjectsAtSlotRate},
        {"pacer_one_off_hitch_keeps_tier", pacerOneOffHitchKeepsTier},
        {"pacer_overrun_needs_low_sleep_and_three_ticks", pacerOverrunNeedsLowSleepAndThreeTicks},
        {"pacer_hold_then_probe_with_backoff", pacerHoldThenProbeWithBackoff},
        {"pacer_probe_success_clears_backoff", pacerProbeSuccessClearsBackoff},
        {"pacer_backoff_is_per_tier", pacerBackoffIsPerTier},
        {"pacer_lag_tick_drops_one_subframe_at_full_rate", pacerLagTickDropsOneSubframeAtFullRate},
        {"pacer_lag_shed_keeps_slot_one_tier_up", pacerLagShedKeepsSlotOneTierUp},
        {"pacer_commit_time_counts_against_tick", pacerCommitTimeCountsAgainstTick},
        {"runner_hitch_and_slot_overshoot_keep_240", runnerHitchAndSlotOvershootKeep240},
        {"runner_steps_240_to_180_with_even_alphas", runnerSteps240To180WithEvenAlphas},
        {"runner_steps_180_to_120_with_even_alphas", runnerSteps180To120WithEvenAlphas},
        {"runner_recovers_120_to_240", runnerRecovers120To240},
        {"runner_borderline_load_steps_240_to_180", runnerBorderlineLoadSteps240To180},
        {"runner_guest_lag_drops_one_subframe", runnerGuestLagDropsOneSubframe},
        {"runner_projects_at_slot_rate", runnerProjectsAtSlotRate},
        {"runner_backoff_is_per_tier", runnerBackoffIsPerTier},
        {"runner_host_overhead_counts_against_tick", runnerHostOverheadCountsAgainstTick},
        {"runner_partial_packet_keeps_pacer_tier", runnerPartialPacketKeepsPacerTier},
    };
    return runTests("d3d interpolation pacing", tests, argc, argv);
}
