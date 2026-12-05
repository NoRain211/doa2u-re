// SPDX-License-Identifier: GPL-3.0-or-later
// D3dVrrPacer policy driven with plain numbers, then D3dInterpRunner::executePacket end to
// end: command gating and replay naming, commit placement, and pacing on a simulated clock.
#include "d3d_interp_pacing.h"
#include "d3d_interp_test_support.h"

#include <algorithm>
#include <vector>

using namespace interp_test;

namespace {

using Mode = D3dVrrPacer::Mode;

// Drives D3dVrrPacer the way D3dInterpRunner does, on a simulated clock.
struct PacerSim {
    D3dVrrPacer pacer;
    int64_t clock_us = 1000000;
    int64_t sub0_work_us = 0;  // a tick's first pass, when set; later passes take work_us
    int64_t commit_us = 0;     // commit() inside the final sub-frame
    std::vector<uint32_t> rates;  // the slot rate each presented sub-frame paced at

    explicit PacerSim(uint32_t max_subframes) { pacer.reset(max_subframes); }

    /* One tick: each sub-frame takes work_us then a sleep_us slot sleep, and the
       final one tail_us more. Returns the sub-frames presented. */
    uint32_t tick(int64_t work_us, int64_t sleep_us, bool lag = false, Mode mode = Mode::ADAPTIVE,
        int64_t tail_us = 0)
    {
        rates.clear();
        pacer.beginTick(mode, clock_us, clock_us, lag);
        for (uint32_t sub = 0u; sub < pacer.subframes(); ++sub) {
            const bool final_sub = sub + 1u == pacer.subframes();
            if (final_sub) {
                pacer.noteCommit(commit_us);
                clock_us += (std::max)(int64_t{0}, commit_us);
            }
            rates.push_back(pacer.paceFps());
            const int64_t pass_start_us = clock_us;
            clock_us += (sub == 0u && sub0_work_us > 0 ? sub0_work_us : work_us) + sleep_us +
                (final_sub ? tail_us : 0);
            pacer.endPass(sub, pass_start_us, clock_us, sleep_us);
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
    // After 5 ms, three more 5 ms passes (+0.2 ms margin each) pass 16.2 ms of work; two do not.
    CHECK(sim.tick(kFits180Us, 0) == 3u && sim.ratesAre({240u, 180u, 180u}));
    CHECK(sim.pacer.tier() == 4u);  // one shed tick is not yet a tier drop
    return true;
}

bool pacerProjectsMeasuredWork()
{
    PacerSim sim(4u);
    // A 7.5 ms first sub-frame sheds to 2 (7.5 + 7.7 ms), not 3 (7.5 + 2 x 7.7 ms).
    CHECK(sim.tick(7500, 0) == 2u && sim.ratesAre({240u, 120u}));
    /* A 6 ms first pass with 2 ms later ones: the first tick only knows the
       first pass and sheds; once the later passes are measured they absorb it
       (6 + 3 x 2.2 = 12.6 ms) where 4.17 ms slots would miss the tick. */
    PacerSim asym(4u);
    asym.sub0_work_us = 6000;
    CHECK(asym.tick(2000, 0) == 2u);
    CHECK(asym.tick(2000, 0) == 4u && asym.ratesAre({240u, 240u, 240u, 240u}));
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
    // 17.5 ms without sleep is; the third such tick steps down.
    CHECK(sim.tick(3500, 0, false, Mode::ADAPTIVE, 3500) == 4u && sim.pacer.tier() == 4u);
    CHECK(sim.tick(3500, 0, false, Mode::ADAPTIVE, 3500) == 4u && sim.pacer.tier() == 4u);
    CHECK(sim.tick(3500, 0, false, Mode::ADAPTIVE, 3500) == 4u && sim.pacer.tier() == 3u);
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
    CHECK(sim.tick(3000, 0) == 4u);
    // 4 ms of commit() is learned in the final sub-frame, then projected: 3 + 3 x 3.2 + 4 > 16.2 ms.
    sim.commit_us = 4000;
    CHECK(sim.tick(3000, 0) == 4u);
    CHECK(sim.tick(3000, 0) == 3u);
    // A clock step back counts as none; the estimate follows a fall slowly (4 -> 3.5 ms).
    sim.commit_us = -500;
    CHECK(sim.tick(3000, 0) == 3u);
    CHECK(sim.tick(3000, 0) == 4u && sim.pacer.tier() == 4u);
    return true;
}

bool pacerAnchorsDeadlinesToTickGrid()
{
    constexpr int64_t t = 1000000;
    D3dVrrPacer pacer;
    pacer.reset(4u);
    // The final present lands 1.5 ms before the next guest tick; earlier ones keep 4.17 ms slots.
    pacer.beginTick(Mode::ADAPTIVE, t, t + 300, false);
    CHECK(pacer.paceDeadlineNs(3u) == (t + 15167) * 1000);
    CHECK(pacer.paceDeadlineNs(0u) == (t + 15167 - 3 * 4166) * 1000);
    // A first pass that never slept ends late, at 6.3 ms; the rest spread over what remains.
    pacer.endPass(0u, t + 3300, t + 6300, 0);
    CHECK(pacer.subframes() == 4u);
    const int64_t sub1_us = t + 5950 + (15167 - 5950) / 3;
    CHECK(pacer.paceDeadlineNs(1u) == sub1_us * 1000);
    CHECK(pacer.paceDeadlineNs(3u) == (t + 15167) * 1000);
    // A pass that slept ended on its deadline, and the next spreads from there.
    pacer.endPass(1u, t + 6300, t + 9000, 1000);
    CHECK(pacer.paceDeadlineNs(2u) == (sub1_us + (t + 15167 - sub1_us) / 2) * 1000);
    // A lag tick finishes its remaining slots, less the headroom, from prepare().
    pacer.beginTick(Mode::ADAPTIVE, t + 30000, t + 30000, true);
    CHECK(pacer.subframes() == 3u && pacer.paceDeadlineNs(2u) == (t + 30000 + 3 * 4166 - 1500) * 1000);
    // Disabled pacing names no deadline.
    pacer.beginTick(Mode::DISABLED, t + 60000, t + 60000, false);
    CHECK(pacer.paceDeadlineNs(0u) == 0 && pacer.paceDeadlineNs(3u) == 0);
    return true;
}

bool pacerGridLocksPhaseAcrossBusySpikes()
{
    constexpr int64_t t = 1000000;
    D3dVrrPacer pacer;
    pacer.reset(4u);
    const auto grid = [&](int64_t prep_us) {
        pacer.beginTick(Mode::ADAPTIVE, prep_us, prep_us, false);
        return pacer.paceDeadlineNs(3u) / 1000;
    };
    CHECK(grid(t) == t + 15167);
    // A 5 ms guest busy spike keeps the 60 Hz phase instead of re-anchoring late.
    CHECK(grid(t + 16667 + 5000) == t + 15167 + 16667);
    // A spike that leaves under 6 ms to the next grid point re-anchors to prepare().
    CHECK(grid(t + 2 * 16667 + 11000) == t + 2 * 16667 + 11000 + 15167);
    // So does a tick starting over 0.4 ms early, past which the grid would land after its target ...
    const int64_t early = t + 3 * 16667 + 11000 - 1000;
    CHECK(grid(early) == early + 15167);
    // ... and a locked grid drifts at most 0.25 ms past its tick target.
    const int64_t prep = early + 16667 - 300;
    CHECK(grid(prep) == prep + 15167 + 250);
    return true;
}

bool pacerEarlyProbeCutsBackoffShort()
{
    PacerSim sim(4u);
    for (int t = 0; t < 3; ++t) sim.tick(kFits180Us, 0);
    CHECK(sim.pacer.tier() == 3u);
    // Failed 240 probes back off to the 6 s cap.
    CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == 90u);
    for (uint32_t hold : {180u, 360u}) {
        CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 2u);
        CHECK(sim.ticksUntilTier(4u, kFits180Us, 0) == hold);
    }
    CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 2u);
    // A light scene (1 ms passes) leaves the next tier 4 ms spare: probe after 15 ticks.
    CHECK(sim.ticksUntilTier(4u, 1000, 3000) == 15u);
    // That early probe fails: the full 6 s hold applies, light or not ...
    CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 2u);
    CHECK(sim.ticksUntilTier(4u, 1000, 3000) == 360u);
    // ... until a probe passes, which clears the backoff and allows early probes again.
    for (int t = 0; t < 12; ++t) CHECK(sim.tick(1000, 3000) == 4u);
    CHECK(sim.ticksUntilTier(3u, kFits180Us, 0) == 3u);
    CHECK(sim.ticksUntilTier(4u, 1000, 3000) == 15u);
    return true;
}

// --- D3dInterpRunner::executePacket end to end ---

// D3dInterpRunner command gating across 240 fps (4 subframes) and mode toggle reset.
bool runnerGatesCommands()
{
    struct MockHost {
        uint32_t draws = 0u, gammas = 0u, vis_begin = 0u, vis_end = 0u;
        uint32_t intermediate_presents = 0u, final_presents = 0u;
        uint32_t invalidates = 0u, pre_releases = 0u, post_releases = 0u, reports = 0u;
        uint32_t replay_draws = 0u, replay_index = 0u;
        uint64_t replay_serial = 0u;
        bool replay_mixed = false, replay_interpolated = false;
    } mock{};

    D3dInterpReplayHost host{};
    host.context = &mock;
    host.submit = [](void *p, const RecompD3dPresenterCommand *cmd) {
        auto &m = *static_cast<MockHost *>(p);
        switch (cmd->type) {
        case RECOMP_D3D_PRESENTER_COMMAND_DRAW: ++m.draws; break;
        case RECOMP_D3D_PRESENTER_COMMAND_GAMMA: ++m.gammas; break;
        case RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN: ++m.vis_begin; break;
        case RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END: ++m.vis_end; break;
        case RECOMP_D3D_PRESENTER_COMMAND_PRESENT:
            if (cmd->data.present.pacing.intermediate) ++m.intermediate_presents;
            else ++m.final_presents;
            break;
        default: break;
        }
        return RECOMP_D3D_PRESENTER_OK;
    };
    host.release_memory = [](void *p, uint32_t base, uint32_t, bool release_heap) {
        auto &m = *static_cast<MockHost *>(p);
        if (!release_heap) ++m.invalidates;
        else if (base == 0x1000u) ++m.pre_releases;
        else ++m.post_releases;
        return RECOMP_D3D_PRESENTER_OK;
    };
    host.report_textures = [](void *p) { ++static_cast<MockHost *>(p)->reports; };
    // Every pass of one packet names its draw with one serial; a new packet takes a new one.
    host.replay_draw = [](void *p, uint64_t serial, uint32_t index, bool packet_geometry) {
        auto &m = *static_cast<MockHost *>(p);
        if (m.replay_draws != 0u && serial != m.replay_serial) m.replay_mixed = true;
        ++m.replay_draws;
        m.replay_serial = serial;
        m.replay_index = index;
        m.replay_interpolated |= !packet_geometry;
    };

    const Scene scene;
    auto buildFrame = [&](float tx) {
        D3dCapturePacket p;
        p.addInvalidate(0x500u, 64u);
        p.addRelease(0x1000u, 64u); // before first draw -> sub == 0 only
        RecompD3dPresenterCommand gamma{}; gamma.type = RECOMP_D3D_PRESENTER_COMMAND_GAMMA;
        p.add(gamma);
        RecompD3dPresenterCommand vb{}; vb.type = RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN;
        p.add(vb);
        p.add(scene.triangle(0xabcdu, tx));
        RecompD3dPresenterCommand ve{}; ve.type = RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END;
        p.add(ve);
        p.addRelease(0x2000u, 64u); // after first draw -> final_sub only
        p.addReport();
        RecompD3dPresenterCommand pres{}; pres.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        p.add(pres);
        p.seal();
        return p;
    };

    FpsOverride fps(240u);
    D3dInterpRunner runner;
    runner.init();
    CHECK(runner.active() && runner.settings().subframes == 4u);

    const auto f0 = buildFrame(0.0f);
    const auto f1 = buildFrame(1.0f);
    // Frame 0: no previous frame -> 1 pass (final only).
    CHECK(runner.executePacket(f0, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.draws == 1u && mock.intermediate_presents == 0u && mock.final_presents == 1u);
    CHECK(mock.replay_draws == 0u);  // one pass replays nothing

    mock = {};
    // Frame 1: 4 subframes -> 4 draws, 3 intermediate + 1 final present, gated side-effects once.
    CHECK(runner.executePacket(f1, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.draws == 4u);
    CHECK(mock.intermediate_presents == 3u && mock.final_presents == 1u);
    CHECK(mock.gammas == 1u && mock.vis_begin == 1u && mock.vis_end == 1u);
    CHECK(mock.invalidates == 1u && mock.pre_releases == 1u && mock.post_releases == 1u && mock.reports == 1u);
    // The draw is record 4 (after invalidate, release, gamma and visibility begin); only its world moves.
    CHECK(mock.replay_draws == 4u && mock.replay_index == 4u);
    CHECK(mock.replay_serial != 0u && !mock.replay_mixed && !mock.replay_interpolated);
    const uint64_t first_serial = mock.replay_serial;
    mock = {};
    CHECK(runner.executePacket(f0, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.replay_draws == 4u && !mock.replay_mixed && mock.replay_serial != first_serial);

    recomp_interp_publish_output_fps(240u);
    CHECK(recomp_d3d_presenter_output_fps() == 240u);
    recomp_d3d_presenter_set_fps(60u);
    CHECK(runner.modeChanged());
    runner.syncMode();
    CHECK(!runner.active() && recomp_d3d_presenter_output_fps() == 0u);
    return true;
}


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

bool runnerProjectsMeasuredWork()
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
    // 0.4 ms of host work between clock reads (prepare(), commit()) pushes the projection over.
    f.sim.now_step_us = 400;
    CHECK(f.tick(false));
    CHECK(f.tick(true));
    CHECK(f.sim.pace_rates.size() < 4u);
    return true;
}

bool runnerEarlyProbeCutsBackoffShort()
{
    for (bool fail_early_probe : {false, true}) {
        RunnerFixture f;
        f.sim.work_us = kFits180Us;
        f.sim.sleep_us = 0;
        CHECK(f.prime());
        for (int t = 1; t < 1200; ++t) CHECK(f.tick(t & 1));  // 240 probes fail -> 240 backoff reaches 6 s
        CHECK(f.sim.pace_rates.size() == 3u && f.sim.pace_rates[0] == 180u);
        f.sim.work_us = 1000;
        f.sim.sleep_us = 3000;
        int ticks_at_180 = 0;
        for (int t = 0; t < 400; ++t) {
            CHECK(f.tick(t & 1));
            if (f.sim.pace_rates[0] != 180u) break;
            ++ticks_at_180;
        }
        CHECK(ticks_at_180 >= 14 && ticks_at_180 <= 20);
        CHECK(f.sim.pace_rates.size() == 4u && f.sim.pace_rates[0] == 240u);
        if (!fail_early_probe) {
            for (int t = 0; t < 30; ++t) CHECK(f.tick(t & 1));  // the probe holds
            CHECK(f.sim.pace_rates.size() == 4u && f.sim.pace_rates[0] == 240u);
            continue;
        }
        // Rate-dependent GPU back-pressure that 180 fps never shows fails the early probe ...
        f.sim.work_us = kFits180Us;
        f.sim.sleep_us = 0;
        CHECK(f.tick(true));
        CHECK(f.tick(false));
        // ... so even a light 180 honors the full 360-tick hold instead of looping.
        f.sim.work_us = 1000;
        f.sim.sleep_us = 3000;
        int held_at_180 = 0;
        for (int t = 0; t < 400; ++t) {
            CHECK(f.tick(t & 1));
            if (f.sim.pace_rates[0] != 180u) break;
            ++held_at_180;
        }
        CHECK(held_at_180 >= 355 && held_at_180 <= 362);
        CHECK(f.sim.pace_rates.size() == 4u && f.sim.pace_rates[0] == 240u);
    }
    return true;
}

/* commit() runs before the final pass, which never reads the interpolator: the
   next tick interpolates from the committed packet, and a tick aborted before
   its final pass (error or stop) leaves the previous frame untouched. */
bool runnerCommitsInsideFinalSubframe()
{
    RunnerFixture f;
    const D3dCapturePacket f2 = f.scene.frame(0x8888u, 2.0f);
    const D3dCapturePacket f15 = f.scene.frame(0x8888u, 1.5f);
    const auto moved = [&](float from, float to) {
        if (f.sim.draw_tx.size() != 4u) return false;
        for (uint32_t k = 0u; k < 4u; ++k) {
            const float alpha = static_cast<float>(k + 1u) / 4.0f;
            if (!approx(f.sim.draw_tx[k], f.scene.transformX(from + (to - from) * alpha), 1e-3f)) return false;
        }
        return true;
    };
    f.sim.work_us = 3000;
    f.sim.sleep_us = 1000;
    CHECK(f.prime());
    CHECK(f.tick(true) && moved(0.0f, 1.0f));
    CHECK(f.sim.tick(f.runner, f2) && moved(1.0f, 2.0f));

    f.sim.fail_present = 2u;  // an intermediate present fails before the final pass
    CHECK(f.sim.run(f.runner, f.moved) == RECOMP_D3D_PRESENTER_HOST_FAILURE && f.sim.draw_tx.size() == 2u);
    f.sim.fail_present = 0u;
    CHECK(f.sim.tick(f.runner, f15) && moved(2.0f, 1.5f));

    f.sim.stop_present = 3u;  // stop requested before the final pass
    CHECK(f.tick(false) && f.sim.draw_tx.size() == 3u);
    f.sim.stop_present = 0u;
    CHECK(f.tick(true) && moved(1.5f, 1.0f));

    f.sim.fail_present = 4u;  // the final present fails after commit(): its packet is complete
    CHECK(f.sim.run(f.runner, f2) == RECOMP_D3D_PRESENTER_HOST_FAILURE && f.sim.draw_tx.size() == 4u);
    f.sim.fail_present = 0u;
    CHECK(f.tick(true) && moved(2.0f, 1.0f));
    return true;
}

/* An asymmetric 4.6 ms first pass and three 2.75 ms later ones (12.85 ms of
   work) stay locked at 240 fps on tick-anchored deadlines, the later passes
   absorbing the first one's overrun before the 16.67 ms boundary, while a
   genuinely overloaded 5.5 ms + 3 x 4.2 ms scene still sheds 4 -> 3 cleanly. */
bool runnerAsymmetricSubframesHold240()
{
    RunnerFixture f;
    f.sim.pace_to_deadline = true;
    f.sim.sub0_work_us = 4600;
    f.sim.work_us = 2750;
    f.sim.submit_us = 350;
    CHECK(f.prime());
    int64_t vblank_us = f.sim.clock_us;
    for (int t = 1; t <= 60; ++t) {
        f.sim.waitVblank(vblank_us);
        const int64_t tick_start = f.sim.clock_us;
        CHECK(f.tick(t & 1));
        if (t < 2) continue;  // tick 1 learns the later passes' work
        CHECK(f.sim.pace_rates.size() == 4u && f.sim.pace_rates.back() == 240u);
        CHECK(f.sim.clock_us - tick_start <= 16667);
        // The later deadlines compress below 4.17 ms slots to keep the last inside the tick.
        CHECK(f.sim.deadlines_us.size() == 4u);
        CHECK(f.sim.deadlines_us[3] - f.sim.deadlines_us[2] < 4166);
        CHECK(f.sim.deadlines_us[3] - tick_start <= 16350);
    }
    // Genuine overload (5.5 ms + 3 x 4.2 ms = 18.1 ms) still sheds 4 -> 3, then steps to 180.
    f.sim.sub0_work_us = 5500;
    f.sim.work_us = 4200;
    for (int t = 0; t < 4; ++t) {
        f.sim.waitVblank(vblank_us);
        CHECK(f.tick(!(t & 1)));
        CHECK(f.sim.pace_rates.size() == 3u);
    }
    CHECK(f.sim.pace_rates[0] == 180u);
    return true;
}

// Partial packets (coverage probes, 0-present flushes) must not wipe interpolation history.
bool runnerPartialPacketKeepsHistory()
{
    struct MockHost {
        uint32_t coverage = 0u;
        uint32_t intermediate_presents = 0u, final_presents = 0u;
        std::vector<float> draw_tx;
    } mock{};

    D3dInterpReplayHost host{};
    host.context = &mock;
    host.submit = [](void *p, const RecompD3dPresenterCommand *cmd) {
        auto &m = *static_cast<MockHost *>(p);
        if (cmd->type == RECOMP_D3D_PRESENTER_COMMAND_DRAW) {
            m.draw_tx.push_back(cmd->data.draw.transform[12]);
        } else if (cmd->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT) {
            if (cmd->data.present.pacing.intermediate) ++m.intermediate_presents;
            else ++m.final_presents;
        }
        return RECOMP_D3D_PRESENTER_OK;
    };
    host.release_memory = [](void *, uint32_t, uint32_t, bool) { return RECOMP_D3D_PRESENTER_OK; };
    host.draw_coverage = [](void *p, const RecompD3dPresenterDrawCommand *) {
        ++static_cast<MockHost *>(p)->coverage;
        return RECOMP_D3D_PRESENTER_OK;
    };

    const Scene scene;
    D3dCapturePacket coverage_pkt;
    RecompD3dPresenterCommand cov = scene.triangle(0xabcdu, 0.0f);
    cov.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE;
    coverage_pkt.add(cov);
    coverage_pkt.seal();

    D3dCapturePacket flush_pkt;
    flush_pkt.addInvalidate(0x500u, 64u);
    flush_pkt.seal();

    D3dCapturePacket split_head;
    RecompD3dPresenterCommand clear{};
    clear.type = RECOMP_D3D_PRESENTER_COMMAND_CLEAR;
    split_head.add(clear);
    split_head.add(scene.triangle(0xabcdu, 3.0f));
    split_head.seal();

    D3dCapturePacket split_tail;
    split_tail.add(scene.triangle(0xabcdu, 3.0f));
    RecompD3dPresenterCommand pres{};
    pres.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
    split_tail.add(pres);
    split_tail.seal();

    const auto f0 = scene.frame(0xabcdu, 0.0f);
    const auto f1 = scene.frame(0xabcdu, 1.0f);
    const auto f2 = scene.frame(0xabcdu, 2.0f);
    const auto f4 = scene.frame(0xabcdu, 4.0f);

    FpsOverride fps(120u);
    D3dInterpRunner runner;
    runner.init();
    CHECK(runner.executePacket(f0, true, host) == RECOMP_D3D_PRESENTER_OK);

    // Coverage probe before frame 1 must keep frame 0's history so frame 1 interpolates.
    mock = {};
    CHECK(runner.executePacket(coverage_pkt, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.coverage == 1u && mock.intermediate_presents == 0u && mock.final_presents == 0u);
    CHECK(runner.executePacket(f1, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.intermediate_presents == 1u && mock.final_presents == 1u);
    CHECK(mock.draw_tx.size() == 2u);
    CHECK(approx(mock.draw_tx[0], scene.transformX(0.5f), 1e-3f));
    CHECK(approx(mock.draw_tx[1], scene.transformX(1.0f), 1e-3f));

    // A non-rendering 0-present flush before frame 2 must also preserve frame 1's history.
    mock = {};
    CHECK(runner.executePacket(flush_pkt, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(runner.executePacket(f2, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.intermediate_presents == 1u && mock.final_presents == 1u);
    CHECK(mock.draw_tx.size() == 2u);
    CHECK(approx(mock.draw_tx[0], scene.transformX(1.5f), 1e-3f));
    CHECK(approx(mock.draw_tx[1], scene.transformX(2.0f), 1e-3f));

    // A mid-frame drain (CLEAR + draws with 0 presents) splits the frame: its PRESENT tail
    // must replay directly rather than interpolating on top of the already-rendered head,
    // while still committing so the next full frame interpolates.
    mock = {};
    CHECK(runner.executePacket(split_head, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.intermediate_presents == 0u && mock.final_presents == 0u && mock.draw_tx.size() == 1u);
    mock = {};
    CHECK(runner.executePacket(split_tail, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.intermediate_presents == 0u && mock.final_presents == 1u && mock.draw_tx.size() == 1u);
    CHECK(approx(mock.draw_tx[0], scene.transformX(3.0f), 1e-3f));

    mock = {};
    CHECK(runner.executePacket(f4, true, host) == RECOMP_D3D_PRESENTER_OK);
    CHECK(mock.intermediate_presents == 1u && mock.final_presents == 1u && mock.draw_tx.size() == 2u);
    CHECK(approx(mock.draw_tx[0], scene.transformX(3.5f), 1e-3f));
    CHECK(approx(mock.draw_tx[1], scene.transformX(4.0f), 1e-3f));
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
        {"pacer_projects_measured_work", pacerProjectsMeasuredWork},
        {"pacer_one_off_hitch_keeps_tier", pacerOneOffHitchKeepsTier},
        {"pacer_overrun_needs_low_sleep_and_three_ticks", pacerOverrunNeedsLowSleepAndThreeTicks},
        {"pacer_hold_then_probe_with_backoff", pacerHoldThenProbeWithBackoff},
        {"pacer_probe_success_clears_backoff", pacerProbeSuccessClearsBackoff},
        {"pacer_backoff_is_per_tier", pacerBackoffIsPerTier},
        {"pacer_lag_tick_drops_one_subframe_at_full_rate", pacerLagTickDropsOneSubframeAtFullRate},
        {"pacer_lag_shed_keeps_slot_one_tier_up", pacerLagShedKeepsSlotOneTierUp},
        {"pacer_commit_time_counts_against_tick", pacerCommitTimeCountsAgainstTick},
        {"pacer_anchors_deadlines_to_tick_grid", pacerAnchorsDeadlinesToTickGrid},
        {"pacer_grid_locks_phase_across_busy_spikes", pacerGridLocksPhaseAcrossBusySpikes},
        {"pacer_early_probe_cuts_backoff_short", pacerEarlyProbeCutsBackoffShort},
        {"runner_gates_commands", runnerGatesCommands},
        {"runner_commits_inside_final_subframe", runnerCommitsInsideFinalSubframe},
        {"runner_hitch_and_slot_overshoot_keep_240", runnerHitchAndSlotOvershootKeep240},
        {"runner_steps_240_to_180_with_even_alphas", runnerSteps240To180WithEvenAlphas},
        {"runner_steps_180_to_120_with_even_alphas", runnerSteps180To120WithEvenAlphas},
        {"runner_recovers_120_to_240", runnerRecovers120To240},
        {"runner_borderline_load_steps_240_to_180", runnerBorderlineLoadSteps240To180},
        {"runner_guest_lag_drops_one_subframe", runnerGuestLagDropsOneSubframe},
        {"runner_projects_measured_work", runnerProjectsMeasuredWork},
        {"runner_backoff_is_per_tier", runnerBackoffIsPerTier},
        {"runner_host_overhead_counts_against_tick", runnerHostOverheadCountsAgainstTick},
        {"runner_early_probe_cuts_backoff_short", runnerEarlyProbeCutsBackoffShort},
        {"runner_asymmetric_subframes_hold_240", runnerAsymmetricSubframesHold240},
        {"runner_partial_packet_keeps_history", runnerPartialPacketKeepsHistory},
        {"runner_partial_packet_keeps_pacer_tier", runnerPartialPacketKeepsPacerTier},
    };
    return runTests("d3d interpolation pacing", tests, argc, argv);
}
