// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's once-a-second performance report, included inside
   its anonymous namespace. */
#ifndef DOA2U_RECOMP_D3D_PERF_SDL_H
#define DOA2U_RECOMP_D3D_PERF_SDL_H

void reportPerformance(RecompD3dPresenter *presenter)
{
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    if (presenter->second_presents++ == 0u) {
        presenter->second_start = now;
        presenter->draw_count = presenter->scaled_bias_draws = presenter->scaled_bias_indices = 0u;
        presenter->second_cpu_ns = presenter->second_gpu_wait_ns = presenter->second_sleep_ns = 0;
    } else presenter->second_max_ms = std::max(presenter->second_max_ms,
        std::chrono::duration<double, std::milli>(now - presenter->last_present).count());
    presenter->last_present = now;
    const double elapsed_ms = std::chrono::duration<double, std::milli>(now - presenter->second_start).count();
    if (elapsed_ms < 1000.0) return;
    const uint32_t frames = presenter->second_presents - 1u;
    const double fps = frames * 1000.0 / elapsed_ms;
    char title[96];
    std::snprintf(title, sizeof title, "DOA2U Recomp%s | %.1f FPS | %.1f ms/frame",
        recompD3dUnpacedRun() ? " (unpaced)" : "", fps, elapsed_ms / frames);
    SDL_SetWindowTitle(presenter->window, title);
    const double denom = frames ? frames * 1e6 : 1.0;
    const auto perFrame = [frames](uint32_t count) { return frames ? count / frames : 0u; };
    std::fprintf(stderr, "recomp performance: present=%u fps=%.2f frame_ms=%.3f max_ms=%.1f "
        "cpu_ms=%.3f gpu_wait_ms=%.3f sleep_ms=%.3f draws=%u "
        "scaled_bias_draws=%u scaled_bias_indices=%u scaled_bias=%s\n",
        presenter->present_count, fps, elapsed_ms / frames, presenter->second_max_ms,
        presenter->second_cpu_ns / denom, presenter->second_gpu_wait_ns / denom,
        presenter->second_sleep_ns / denom,
        perFrame(presenter->draw_count), perFrame(presenter->scaled_bias_draws),
        perFrame(presenter->scaled_bias_indices),
        presenter->native_depth_bias ? "native" : "sv_depth");
    presenter->second_presents = 1u;
    presenter->second_start = now;
    presenter->second_max_ms = 0.0;
    presenter->draw_count = 0u;
    presenter->scaled_bias_draws = presenter->scaled_bias_indices = 0u;
    presenter->second_cpu_ns = presenter->second_gpu_wait_ns = presenter->second_sleep_ns = 0;
}

#endif
