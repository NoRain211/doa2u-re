// SPDX-License-Identifier: GPL-3.0-or-later
/* Test hooks only the SDL_GPU presenter has (d3d_test_hooks_sdl.h defines them). */
#ifndef DOA2U_RECOMP_D3D_PRESENTER_SDL_GPU_TEST_H
#define DOA2U_RECOMP_D3D_PRESENTER_SDL_GPU_TEST_H

#include <cstdint>

/* Process-wide totals over every presenter so far, as of its last performance
   line or its destruction: replayed draws that took an earlier pass's
   resolution, draws drawn from packet geometry an earlier pass uploaded, draws
   whose geometry did not fit packet geometry, draws that took the previous
   draw's resolution, and draws that took its constants. */
void d3d_backend_replay_counts(uint64_t counts[5]);

#endif
