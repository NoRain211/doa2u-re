// SPDX-License-Identifier: GPL-3.0-or-later
/* Shared fixtures for d3d_interp_test.cpp and d3d_interp_pacing_test.cpp:
   matrix and draw builders, a simulated presenter host for D3dInterpRunner,
   and a named test table with --filter. */
#ifndef DOA2U_RECOMP_D3D_INTERP_TEST_SUPPORT_H
#define DOA2U_RECOMP_D3D_INTERP_TEST_SUPPORT_H

#include "d3d_interp.h"
#include "d3d_interp_runner.h"
#include "d3d_draw_model.h"
#include "d3d_motion.h"

#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <vector>

namespace interp_test {

inline const char *current_test = "";

// Reports the test and line, then fails only the current test.
#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL %s line %d: %s\n", interp_test::current_test, __LINE__, #cond); \
        return false; \
    } \
} while (0)

constexpr float kPi = 3.14159265358979323846f;

inline bool approx(float a, float b, float eps = 1e-4f)
{
    return std::fabs(a - b) <= eps;
}

inline void identity4(float m[16])
{
    std::memset(m, 0, 16u * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

inline void makeRotYTrans(float angle_rad, float tx, float ty, float tz, float out[16])
{
    identity4(out);
    const float c = std::cos(angle_rad);
    const float s = std::sin(angle_rad);
    // Row-vector rotation around Y: (x, y, z) -> (x*c - z*s, y, x*s + z*c)
    out[0] = c;  out[2] = s;
    out[8] = -s; out[10] = c;
    out[12] = tx; out[13] = ty; out[14] = tz;
}

inline void makeLookAtView(const float eye[3], float yaw_rad, float out[16])
{
    float cam[16];
    makeRotYTrans(yaw_rad, eye[0], eye[1], eye[2], cam);
    recomp_motion_invert(cam, out);
}

inline void makePerspective(float fov_y, float aspect, float zn, float zf, float out[16])
{
    std::memset(out, 0, 16u * sizeof(float));
    const float ys = 1.0f / std::tan(fov_y * 0.5f);
    const float xs = ys / aspect;
    out[0] = xs;
    out[5] = ys;
    out[10] = zf / (zf - zn);
    out[11] = 1.0f;
    out[14] = -zn * zf / (zf - zn);
}

struct Vertex3D {
    float x, y, z;
    float nx, ny, nz;
    float u, v;
};

// A unit right triangle facing -Z, and its indices.
inline const Vertex3D kTriangle[3] = {
    {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f},
    {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 1.0f, 0.0f},
    {0.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f},
};
inline const uint16_t kTriangleIndices[3] = {0u, 1u, 2u};

// A fixed-function draw of `primitive` keyed by its guest vertex address, with interpolation transforms.
template <typename Vertex>
RecompD3dPresenterCommand makeFixedDraw(uint32_t primitive, uint32_t fvf, uint64_t key, const float world[16],
    const float view[16], const float proj[16],
    const Vertex *verts, uint32_t vcount, const uint16_t *indices, uint32_t icount)
{
    RecompD3dPresenterCommand cmd{};
    cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
    auto &d = cmd.data.draw;
    d.primitive_type = primitive;
    d.fvf = fvf;
    d.vertex_stride = sizeof(Vertex);
    d.vertex_count = vcount;
    d.vertex_bytes = verts;
    d.index_count = icount;
    d.triangle_count = icount / (primitive == RECOMP_D3D_PT_LINELIST ? 2u : 3u);
    d.index_bytes = indices;
    d.has_transform = true;
    d.has_interp_transforms = true;
    d.interp_source.vertex_address = static_cast<uint32_t>(key);
    d.viewport[2] = 720.0f;
    d.viewport[3] = 480.0f;
    d.viewport[5] = 1.0f;
    std::memcpy(d.projection, proj, 64u);
    std::memcpy(d.interp_view, view, 64u);
    std::memcpy(d.interp_world[0], world, 64u);
    float vp[16];
    recomp_interp_mul4(view, proj, vp);
    std::memcpy(d.view_projection, vp, 64u);
    recomp_interp_mul4(world, vp, d.transform);
    return cmd;
}

// A fixed-function XYZ | NORMAL | TEX1 triangle-list draw keyed by its guest vertex address.
inline RecompD3dPresenterCommand make3dDraw(uint64_t key, const float world[16],
    const float view[16], const float proj[16],
    const Vertex3D *verts, uint32_t vcount, const uint16_t *indices, uint32_t icount)
{
    return makeFixedDraw(RECOMP_D3D_PT_TRIANGLELIST, 0x112u, key, world, view, proj, verts, vcount, indices, icount);
}

// An XYZ | DIFFUSE line-list vertex (Burai Zenin's rain).
struct LineVertex {
    float x, y, z;
    uint32_t color;
};

// A fixed-function XYZ | DIFFUSE line-list draw keyed by its guest vertex address.
inline RecompD3dPresenterCommand makeLineDraw(uint64_t key, const float world[16],
    const float view[16], const float proj[16],
    const LineVertex *verts, uint32_t vcount, const uint16_t *indices, uint32_t icount)
{
    return makeFixedDraw(RECOMP_D3D_PT_LINELIST, 0x042u, key, world, view, proj, verts, vcount, indices, icount);
}

// The world, camera and composed transforms D3dFrameInterpolator should produce at alpha.
struct Expected {
    float world[16], view[16], proj[16], vp[16], wvp[16];
};

inline bool expectedAt(const float w0[16], const float w1[16], const float v0[16], const float v1[16],
    const float proj[16], float alpha, Expected &e)
{
    if (!recomp_interp_world_matrix(w0, w1, alpha, 2.0f, e.world)) return false;
    if (!recomp_interp_camera(v0, proj, v1, proj, alpha, e.view, e.proj)) return false;
    recomp_interp_mul4(e.view, e.proj, e.vp);
    recomp_interp_mul4(e.world, e.vp, e.wvp);
    return true;
}

// A fixed camera at (0, 1, -5) looking down +Z with a 4:3 perspective, viewing kTriangle moved along x.
struct Scene {
    float view[16], proj[16], vp[16];

    Scene()
    {
        const float eye[3] = {0.0f, 1.0f, -5.0f};
        makeLookAtView(eye, 0.0f, view);
        makePerspective(kPi * 0.3f, 4.0f / 3.0f, 0.1f, 100.0f, proj);
        recomp_interp_mul4(view, proj, vp);
    }

    static void world(float tx, float out[16]) { makeRotYTrans(0.0f, tx, 0.0f, 0.0f, out); }

    RecompD3dPresenterCommand triangle(uint64_t key, float tx) const
    {
        float w[16];
        world(tx, w);
        return make3dDraw(key, w, view, proj, kTriangle, 3u, kTriangleIndices, 3u);
    }

    // A whole frame: the triangle at tx, then PRESENT.
    D3dCapturePacket frame(uint64_t key, float tx) const
    {
        D3dCapturePacket p;
        p.add(triangle(key, tx));
        RecompD3dPresenterCommand present{};
        present.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        p.add(present);
        p.seal();
        return p;
    }

    // The triangle's composed transform[12] at tx.
    float transformX(float tx) const
    {
        float w[16], wvp[16];
        world(tx, w);
        recomp_interp_mul4(w, vp, wvp);
        return wvp[12];
    }
};

// Sets the live frame rate for one test and restores RECOMP_D3D_FPS after, even when a CHECK fails.
struct FpsOverride {
    explicit FpsOverride(uint32_t fps) { recomp_d3d_presenter_set_fps(fps); }
    ~FpsOverride() { recomp_d3d_presenter_set_fps(0u); }
    FpsOverride(const FpsOverride &) = delete;
    FpsOverride &operator=(const FpsOverride &) = delete;
};

/* A presenter host on a simulated clock. Each PRESENT costs work_us of GPU
   time (sub0_work_us for a tick's first, when set) plus a sleep_us slot sleep,
   which take_pace_sleep_us then reports; each clock read adds now_step_us of
   host overhead (prepare/commit). With pace_to_deadline, a PRESENT instead
   sleeps until its pace_deadline_ns and then spends submit_us of its work. */
class SimHost {
public:
    int64_t clock_us = 1000000;
    int64_t work_us = 3000;
    int64_t sub0_work_us = 0;
    int64_t sleep_us = 0;
    int64_t now_step_us = 0;
    bool pace_to_deadline = false;
    int64_t submit_us = 0;
    bool guest_lag = false;     // consumed by the next packet
    size_t fail_present = 0u;   // 1-based present in the tick that fails, 0 = none
    size_t stop_present = 0u;   // should_stop() once this many presents ran this tick, 0 = never
    std::vector<uint32_t> pace_rates;    // each PRESENT's pace_fps this tick
    std::vector<int64_t> deadlines_us;   // each PRESENT's pace deadline this tick
    std::vector<float> draw_tx;          // each draw's transform[12] this tick

    SimHost()
    {
        host_.context = this;
        host_.now_us = [](void *p) {
            auto &s = *static_cast<SimHost *>(p);
            const int64_t now = s.clock_us;
            s.clock_us += s.now_step_us;
            return now;
        };
        host_.consume_guest_lag = [](void *p) {
            auto &s = *static_cast<SimHost *>(p);
            const bool lag = s.guest_lag;
            s.guest_lag = false;
            return lag;
        };
        host_.take_pace_sleep_us = [](void *p) {
            auto &s = *static_cast<SimHost *>(p);
            const int64_t slept = s.pending_sleep_us_;
            s.pending_sleep_us_ = 0;
            return slept;
        };
        host_.should_stop = [](void *p) {
            const auto &s = *static_cast<SimHost *>(p);
            return s.stop_present != 0u && s.pace_rates.size() >= s.stop_present;
        };
        host_.submit = [](void *p, const RecompD3dPresenterCommand *cmd) {
            auto &s = *static_cast<SimHost *>(p);
            if (cmd->type == RECOMP_D3D_PRESENTER_COMMAND_DRAW) {
                s.draw_tx.push_back(cmd->data.draw.transform[12]);
            } else if (cmd->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT) {
                const int64_t work = s.pace_rates.empty() && s.sub0_work_us > 0 ? s.sub0_work_us : s.work_us;
                const int64_t deadline_us = cmd->data.present.pacing.pace_deadline_ns / 1000;
                s.deadlines_us.push_back(deadline_us);
                if (s.pace_to_deadline) {
                    s.clock_us += work - s.submit_us;
                    if (deadline_us > s.clock_us) {
                        s.pending_sleep_us_ += deadline_us - s.clock_us;
                        s.clock_us = deadline_us;
                    }
                    s.clock_us += s.submit_us;
                } else {
                    s.clock_us += work + s.sleep_us;
                    s.pending_sleep_us_ += s.sleep_us;
                }
                s.pace_rates.push_back(cmd->data.present.pacing.pace_fps);
                if (s.pace_rates.size() == s.fail_present) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
            }
            return RECOMP_D3D_PRESENTER_OK;
        };
    }
    SimHost(const SimHost &) = delete;
    SimHost &operator=(const SimHost &) = delete;

    // Replays one paced (non-immediate) packet, recording only this tick's presents and draws.
    RecompD3dPresenterError run(D3dInterpRunner &runner, const D3dCapturePacket &packet)
    {
        pace_rates.clear();
        deadlines_us.clear();
        draw_tx.clear();
        return runner.executePacket(packet, false, host_);
    }
    bool tick(D3dInterpRunner &runner, const D3dCapturePacket &packet)
    {
        return run(runner, packet) == RECOMP_D3D_PRESENTER_OK;
    }
    // Moves the clock to the guest's next 60 Hz vblank, as a guest that waits for it would.
    void waitVblank(int64_t &vblank_us)
    {
        vblank_us += 16667;
        if (clock_us < vblank_us) clock_us = vblank_us;
    }

private:
    D3dInterpReplayHost host_{};
    int64_t pending_sleep_us_ = 0;
};

struct TestCase {
    const char *name;
    bool (*fn)();
};

// Runs every test whose name contains --filter <substr>; a failure reports and moves on.
template <size_t N>
int runTests(const char *suite, const TestCase (&tests)[N], int argc, char **argv)
{
    const char *filter = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--filter") == 0 && i + 1 < argc) {
            filter = argv[++i];
        } else if (std::strncmp(argv[i], "--filter=", 9) == 0) {
            filter = argv[i] + 9;
        } else {
            std::fprintf(stderr, "Usage: %s [--filter <substr>]\n", argv[0]);
            return 2;
        }
    }
    unsigned ran = 0u, failed = 0u;
    for (const TestCase &test : tests) {
        if (filter != nullptr && std::strstr(test.name, filter) == nullptr) continue;
        ++ran;
        current_test = test.name;
        const bool ok = test.fn();
        std::fprintf(ok ? stdout : stderr, "[%s] %s\n", ok ? "PASS" : "FAIL", test.name);
        if (!ok) ++failed;
    }
    if (ran == 0u) {
        std::fprintf(stderr, "FAIL %s: no tests matched --filter '%s'\n", suite, filter);
        return 1;
    }
    if (failed != 0u) {
        std::fprintf(stderr, "FAIL %s: %u/%u failed\n", suite, failed, ran);
        return 1;
    }
    std::printf("PASS %s (%u ran)\n", suite, ran);
    return 0;
}

} // namespace interp_test

#endif
