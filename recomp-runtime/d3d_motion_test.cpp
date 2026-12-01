#include "d3d_motion.h"

#include <cmath>
#include <cstdio>

static bool expect(const char *what, bool ok)
{
    if (!ok) std::fprintf(stderr, "FAIL %s\n", what);
    return ok;
}

static bool near(float a, float b) { return std::fabs(a - b) < 1.0e-5f; }

int main()
{
    bool passed = true;
    // Halton (2, 3): the first phases temporal upscalers use.
    passed &= expect("halton 2", near(recomp_motion_halton(1u, 2u), 0.5f) &&
        near(recomp_motion_halton(2u, 2u), 0.25f) && near(recomp_motion_halton(3u, 2u), 0.75f));
    passed &= expect("halton 3", near(recomp_motion_halton(1u, 3u), 1.0f / 3.0f) &&
        near(recomp_motion_halton(2u, 3u), 2.0f / 3.0f) && near(recomp_motion_halton(4u, 3u), 4.0f / 9.0f));
    float first[2], wrapped[2];
    recomp_motion_jitter(0u, first);
    recomp_motion_jitter(kRecompMotionJitterPhases, wrapped);
    passed &= expect("jitter phase 1", near(first[0], 0.0f) && near(first[1], 1.0f / 3.0f - 0.5f));
    passed &= expect("jitter wraps", near(first[0], wrapped[0]) && near(first[1], wrapped[1]));
    for (uint32_t frame = 0u; frame < kRecompMotionJitterPhases; ++frame) {
        float jitter[2];
        recomp_motion_jitter(frame, jitter);
        passed &= expect("jitter in range", jitter[0] >= -0.5f && jitter[0] < 0.5f &&
            jitter[1] >= -0.5f && jitter[1] < 0.5f);
    }

    // A row-vector projection with a translation: its inverse undoes it.
    const float m[16] = {1.2f, 0, 0, 0, 0, 1.6f, 0, 0, 0.1f, 0.2f, 1.005f, 1, 0.3f, -0.4f, -0.5f, 0};
    float inverse[16];
    passed &= expect("invert", recomp_motion_invert(m, inverse));
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += m[r * 4 + k] * inverse[k * 4 + c];
            passed &= expect("inverse product", std::fabs(sum - (r == c ? 1.0f : 0.0f)) < 1.0e-4f);
        }
    }
    const float singular[16] = {1, 2, 3, 4, 2, 4, 6, 8, 0, 0, 1, 0, 0, 0, 0, 1};
    passed &= expect("singular", !recomp_motion_invert(singular, inverse));

    // The largest draw names the camera; zero matrices and empty viewports never do.
    RecompMotionCamera camera{};
    const float viewport[6] = {0, 0, 640, 480, 0, 1}, empty[6] = {0, 0, 0, 480, 0, 1};
    const float jitter[2] = {0.25f, -0.125f}, zero[16] = {};
    recomp_motion_offer_camera(camera, zero, viewport, jitter, 900u);
    passed &= expect("zero matrix", !camera.valid);
    recomp_motion_offer_camera(camera, m, empty, jitter, 900u);
    passed &= expect("empty viewport", !camera.valid);
    recomp_motion_offer_camera(camera, m, viewport, jitter, 300u);
    passed &= expect("first camera", camera.valid && camera.indices == 300u && camera.jitter[0] == 0.25f);
    float other[16];
    std::memcpy(other, m, sizeof other);
    other[12] = 9.0f;
    recomp_motion_offer_camera(camera, other, viewport, jitter, 200u);
    passed &= expect("smaller draw", camera.view_projection[12] == m[12]);
    recomp_motion_offer_camera(camera, other, viewport, jitter, 600u);
    passed &= expect("larger draw", camera.view_projection[12] == 9.0f && camera.indices == 600u);

    // No previous camera: the pass writes zero.
    const RecompMotionCamera none{};
    passed &= expect("no history", recomp_motion_constants(camera, none).params[0] == 0.0f);
    const RecompMotionConstants constants = recomp_motion_constants(camera, camera);
    passed &= expect("constants", constants.params[0] == 1.0f && constants.viewport[2] == 640.0f &&
        constants.depth[1] == 1.0f && constants.depth[2] == 0.25f && constants.depth[3] == -0.125f);

    passed &= expect("half", recomp_motion_half(0x3c00u) == 1.0f && recomp_motion_half(0xc500u) == -5.0f &&
        recomp_motion_half(0x0000u) == 0.0f && near(recomp_motion_half(0x3555u), 0.333251953f));
    if (passed) std::puts("PASS motion vectors");
    return passed ? 0 : 1;
}
