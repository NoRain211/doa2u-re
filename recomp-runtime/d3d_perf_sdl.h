// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's performance counters (PresenterPerf), its stage
   timer and its once-a-second performance report, included inside its
   anonymous namespace. */
#ifndef DOA2U_RECOMP_D3D_PERF_SDL_H
#define DOA2U_RECOMP_D3D_PERF_SDL_H

// d3d_backend_replay_counts: the first kReplayCounts counters of every presenter so far.
std::atomic<uint64_t> replay_totals[kReplayCounts]{};

/* Adds the time from its construction to its destruction (or stop) to one
   stage, under RECOMP_PERF_COUNTER. Time spent in a nested stage, such as a
   flush inside a draw, is left out. */
class PerfTimer {
public:
    explicit PerfTimer(PresenterPerf &perf, PerfStage stage, PerfStage nested = kPerfStages)
        : perf_(perf.enabled ? &perf : nullptr), stage_(stage), nested_(nested)
    {
        if (perf_ == nullptr) return;
        start_ns_ = steadyNs();
        if (nested_ != kPerfStages) nested_start_ns_ = perf_->ns[nested_];
    }
    ~PerfTimer() { stop(); }
    PerfTimer(const PerfTimer &) = delete;
    PerfTimer &operator=(const PerfTimer &) = delete;

    // The stage the time goes to once it stops, for a caller that learns it late.
    void setStage(PerfStage stage) { stage_ = stage; }
    void stop()
    {
        if (perf_ == nullptr) return;
        const int64_t nested_ns = nested_ != kPerfStages ? perf_->ns[nested_] - nested_start_ns_ : 0;
        perf_->ns[stage_] += std::max<int64_t>(0, steadyNs() - start_ns_ - nested_ns);
        perf_ = nullptr;
    }

private:
    PresenterPerf *perf_;
    PerfStage stage_, nested_;
    int64_t start_ns_ = 0, nested_start_ns_ = 0;
};

/* Moves the replay counters into replay_totals, which outlive the presenter. */
void foldReplayCounts(PresenterPerf &perf)
{
    for (unsigned i = 0u; i < kReplayCounts; ++i) {
        replay_totals[i].fetch_add(perf.counts[i], std::memory_order_relaxed);
        perf.counts[i] = 0u;
    }
}

void resetPerfSecond(PresenterPerf &perf)
{
    foldReplayCounts(perf);
    std::fill(std::begin(perf.counts), std::end(perf.counts), 0u);
    std::fill(std::begin(perf.ns), std::end(perf.ns), 0);
}

void reportPerformance(RecompD3dPresenter *presenter)
{
    using Clock = std::chrono::steady_clock;
    PresenterPerf &perf = presenter->perf;
    const auto now = Clock::now();
    if (perf.second_presents++ == 0u) {
        perf.second_start = now;
        resetPerfSecond(perf);
    } else perf.second_max_ms = std::max(perf.second_max_ms,
        std::chrono::duration<double, std::milli>(now - perf.last_present).count());
    perf.last_present = now;
    const double elapsed_ms = std::chrono::duration<double, std::milli>(now - perf.second_start).count();
    if (elapsed_ms < 1000.0) return;
    const uint32_t frames = perf.second_presents - 1u;
    const double fps = frames * 1000.0 / elapsed_ms;
    char title[96];
    std::snprintf(title, sizeof title, "DOA2U Recomp%s | %.1f FPS | %.1f ms/frame",
        recompD3dUnpacedRun() ? " (unpaced)" : "", fps, elapsed_ms / frames);
    SDL_SetWindowTitle(presenter->window, title);
    const double denom = frames ? frames * 1e6 : 1.0;
    const auto ms = [&](PerfStage stage) { return perf.ns[stage] / denom; };
    const auto perFrame = [&](PerfCount count) {
        return static_cast<unsigned>(frames ? perf.counts[count] / frames : 0u);
    };
    std::fprintf(stderr, "recomp performance: present=%u fps=%.2f frame_ms=%.3f max_ms=%.1f "
        "cpu_ms=%.3f present_ms=%.3f gpu_wait_ms=%.3f sleep_ms=%.3f draws=%u "
        "scaled_bias_draws=%u scaled_bias_indices=%u scaled_bias=%s\n",
        presenter->present_count, fps, elapsed_ms / frames, perf.second_max_ms,
        ms(kCpuNs), ms(kPresentSubmitNs), ms(kGpuWaitNs), ms(kSleepNs),
        perFrame(kDraws), perFrame(kScaledBiasDraws), perFrame(kScaledBiasIndices),
        presenter->native_depth_bias ? "native" : "sv_depth");
    // hit counts both caches' draws (consec is LastDraw's); geo_* is packet geometry.
    std::fprintf(stderr, "recomp cpu_split: hit_ms=%.3f miss_ms=%.3f copy_ms=%.3f main_ms=%.3f "
        "ao_ms=%.3f post_ms=%.3f cmd_ms=%.3f | seg=%.1f qdraws=%u hit=%u miss=%u "
        "geo_hit=%u geo_overflow=%u geo_kb=%.0f ao_draws=%u vs_push=%u fs_push=%u samp=%u interp_vb=%u "
        "consec=%u cbuf=%u\n",
        ms(kSubmitHitNs), ms(kSubmitMissNs), ms(kCopyNs), ms(kMainPassNs), ms(kAoReplayNs), ms(kPostNs),
        ms(kCommandSubmitNs), frames ? static_cast<double>(perf.counts[kSegments]) / frames : 0.0,
        perFrame(kQueuedDraws), perFrame(kReplayHits) + perFrame(kConsecutiveHits), perFrame(kResolves),
        perFrame(kGeometryHits), perFrame(kGeometryOverflows),
        frames ? perf.counts[kGeometryBytes] / (frames * 1024.0) : 0.0, perFrame(kAoDraws),
        perFrame(kVertexPushes), perFrame(kFragmentPushes), perFrame(kSamplerBinds),
        perFrame(kInterpolatedVertices), perFrame(kConsecutiveHits), perFrame(kConstantsHits));
    perf.second_presents = 1u;
    perf.second_start = now;
    perf.second_max_ms = 0.0;
    resetPerfSecond(perf);
}

#endif
