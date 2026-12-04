// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_interp.h"
#include "d3d_draw_model.h"

#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL d3d_interp line %d: %s\n", __LINE__, #cond); \
        return 1; \
    } \
} while (0)

namespace {

constexpr float kPi = 3.14159265358979323846f;

bool approx(float a, float b, float eps = 1e-4f)
{
    return std::fabs(a - b) <= eps;
}

void identity4(float m[16])
{
    std::memset(m, 0, 16u * sizeof(float));
    m[0] = m[5] = m[10] = m[15] = 1.0f;
}

void makeRotYTrans(float angle_rad, float tx, float ty, float tz, float out[16])
{
    identity4(out);
    const float c = std::cos(angle_rad);
    const float s = std::sin(angle_rad);
    // Row-vector rotation around Y: (x, y, z) -> (x*c - z*s, y, x*s + z*c)
    out[0] = c;  out[2] = s;
    out[8] = -s; out[10] = c;
    out[12] = tx; out[13] = ty; out[14] = tz;
}

void makeLookAtView(const float eye[3], float yaw_rad, float out[16])
{
    float cam[16];
    makeRotYTrans(yaw_rad, eye[0], eye[1], eye[2], cam);
    recomp_interp_invert4(cam, out);
}

void makePerspective(float fov_y, float aspect, float zn, float zf, float out[16])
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

RecompD3dPresenterCommand make3dDraw(uint64_t key, const float world[16],
    const float view[16], const float proj[16],
    const Vertex3D *verts, uint32_t vcount, const uint16_t *indices, uint32_t icount)
{
    RecompD3dPresenterCommand cmd{};
    cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
    auto &d = cmd.data.draw;
    d.primitive_type = RECOMP_D3D_PT_TRIANGLELIST;
    d.fvf = 0x112u; // XYZ | NORMAL | TEX1
    d.vertex_stride = sizeof(Vertex3D);
    d.vertex_count = vcount;
    d.vertex_bytes = verts;
    d.index_count = icount;
    d.triangle_count = icount / 3u;
    d.index_bytes = indices;
    d.has_transform = true;
    d.has_interp_transforms = true;
    d.interp_key = key;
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

} // namespace

int main()
{
    // 1. Settings parsing.
    {
        CHECK(recomp_interp_parse_fps(nullptr).subframes == 1u);
        CHECK(recomp_interp_parse_fps("").subframes == 1u);
        CHECK(recomp_interp_parse_fps("0").subframes == 1u);
        CHECK(recomp_interp_parse_fps("60").subframes == 1u);
        CHECK(recomp_interp_parse_fps("bad").subframes == 1u);
        const auto fps120 = recomp_interp_parse_fps("120");
        CHECK(fps120.subframes == 2u && fps120.target_fps == 120u);
        const auto fps180 = recomp_interp_parse_fps("180");
        CHECK(fps180.subframes == 3u && fps180.target_fps == 180u);
        const auto fps240 = recomp_interp_parse_fps("240");
        CHECK(fps240.subframes == 4u && fps240.target_fps == 240u);
        const auto fps480 = recomp_interp_parse_fps("480");
        CHECK(fps480.subframes == 4u && fps480.target_fps == 240u);
    }

    // 2. TRS round-trip & 90-degree rotation slerp (must keep unit length, no matrix-lerp shrink).
    {
        float w0[16], w1[16], wmid[16];
        makeRotYTrans(0.0f, 1.0f, 2.0f, 3.0f, w0);
        makeRotYTrans(kPi * 0.5f, 1.5f, 2.0f, 3.5f, w1);
        CHECK(recomp_interp_world_matrix(w0, w1, 0.5f, 2.0f, wmid));
        CHECK(approx(wmid[12], 1.25f) && approx(wmid[13], 2.0f) && approx(wmid[14], 3.25f));
        // At 45 degrees, cos = sin = sqrt(2)/2; raw linear lerp would give 0.5 (shrink by 29%).
        const float expected = std::sqrt(0.5f);
        CHECK(approx(wmid[0], expected) && approx(wmid[2], expected));
        CHECK(approx(wmid[8], -expected) && approx(wmid[10], expected));
    }

    // 3. World teleport detection snaps to curr instead of smearing across the arena.
    {
        float w0[16], w1[16], wmid[16];
        makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, w0);
        makeRotYTrans(0.0f, 5.0f, 0.0f, 0.0f, w1);
        CHECK(!recomp_interp_world_matrix(w0, w1, 0.5f, 2.0f, wmid));
        CHECK(approx(wmid[12], 5.0f));
    }

    // 4. Mirrored (negative-determinant) matrix round-trip and reflection-flip snap.
    {
        float w0[16], w1[16], wmid[16];
        makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, w0);
        makeRotYTrans(0.2f, 0.5f, 0.0f, 0.0f, w1);
        w0[0] = -w0[0]; w0[1] = -w0[1]; w0[2] = -w0[2];
        w1[0] = -w1[0]; w1[1] = -w1[1]; w1[2] = -w1[2];
        CHECK(recomp_interp_world_matrix(w0, w1, 0.5f, 2.0f, wmid));
        CHECK(approx(wmid[12], 0.25f));
        // Flipping handedness between frames must snap.
        w1[0] = -w1[0]; w1[1] = -w1[1]; w1[2] = -w1[2];
        CHECK(!recomp_interp_world_matrix(w0, w1, 0.5f, 2.0f, wmid));
        CHECK(approx(wmid[12], 0.5f));
    }

    // 5. Camera world-space orbit interpolation and camera cut snapping.
    {
        float v0[16], v1[16], vmid[16], p0[16], p1[16], pmid[16];
        const float eye0[3] = {0.0f, 1.5f, -10.0f};
        const float eye1[3] = {1.0f, 1.5f, -10.0f};
        makeLookAtView(eye0, 0.0f, v0);
        makeLookAtView(eye1, 0.2f, v1);
        makePerspective(0.35f, 16.0f / 9.0f, 0.1f, 100.0f, p0);
        makePerspective(0.37f, 16.0f / 9.0f, 0.1f, 100.0f, p1);
        CHECK(recomp_interp_camera(v0, p0, v1, p1, 0.5f, vmid, pmid));
        float cam_mid[16];
        CHECK(recomp_interp_invert4(vmid, cam_mid));
        CHECK(approx(cam_mid[12], 0.5f) && approx(cam_mid[13], 1.5f) && approx(cam_mid[14], -10.0f));
        CHECK(approx(pmid[5], 0.5f * (p0[5] + p1[5])));

        // Hard camera cut (position jump > 3.5u) must snap to curr.
        const float eye_cut[3] = {12.0f, 3.0f, 8.0f};
        makeLookAtView(eye_cut, 0.0f, v1);
        CHECK(!recomp_interp_camera(v0, p0, v1, p1, 0.5f, vmid, pmid));
        CHECK(std::memcmp(vmid, v1, sizeof v1) == 0);

        // Hard camera cut (rotation jump > 45 deg) must snap to curr.
        makeLookAtView(eye0, kPi * 0.5f, v1);
        CHECK(!recomp_interp_camera(v0, p0, v1, p0, 0.5f, vmid, pmid));
        CHECK(std::memcmp(vmid, v1, sizeof v1) == 0);

        // Hard camera cut (FOV jump > 25%) must snap to curr.
        makeLookAtView(eye0, 0.0f, v1);
        makePerspective(0.9f, 16.0f / 9.0f, 0.1f, 100.0f, p1);
        CHECK(!recomp_interp_camera(v0, p0, v1, p1, 0.5f, vmid, pmid));
        CHECK(std::memcmp(pmid, p1, sizeof p1) == 0);
    }

    // 6. Phase 2: CPU-deformed vertex interpolation (positions + renormalized normals + jump guard).
    {
        Vertex3D prev[3] = {
            {0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.1f, 0.2f},
            {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.3f, 0.4f},
            {0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.5f, 0.6f},
        };
        Vertex3D curr[3] = {
            {0.4f, 0.2f, 0.0f, 1.0f, 0.0f, 0.0f, 0.1f, 0.2f},
            {1.2f, 0.4f, 0.0f, 0.0f, 1.0f, 0.0f, 0.3f, 0.4f},
            {0.0f, 1.2f, 0.4f, 0.0f, 1.0f, 0.0f, 0.5f, 0.6f},
        };
        Vertex3D out[3]{};
        CHECK(recomp_interp_vertices(prev, curr, 0x112u, 3u, sizeof(Vertex3D), 0.5f, 1.0f, out));
        CHECK(approx(out[0].x, 0.2f) && approx(out[0].y, 0.1f) && approx(out[0].z, 0.0f));
        // Normal (0,1,0) -> (1,0,0) at 0.5 renormalizes to (sqrt(0.5), sqrt(0.5), 0).
        const float nexp = std::sqrt(0.5f);
        CHECK(approx(out[0].nx, nexp) && approx(out[0].ny, nexp) && approx(out[0].nz, 0.0f));
        CHECK(approx(out[0].u, 0.1f) && approx(out[0].v, 0.2f));

        // Particle ring wrap (>25% vertices jump past max_jump) rejects vertex interpolation.
        Vertex3D wrapped[3] = {
            {10.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f},
            {11.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f},
            {12.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f},
        };
        CHECK(!recomp_interp_vertices(prev, wrapped, 0x112u, 3u, sizeof(Vertex3D), 0.5f, 1.0f, out));
    }

    // 7. End-to-end D3dFrameInterpolator: reordered draws, skinned bone matrices, lighting normals & CPU-deformed cloth.
    {
        const uint16_t indices[3] = {0u, 1u, 2u};
        Vertex3D cloth0[3] = {
            {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f},
            {0.5f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 1.0f, 0.0f},
            {0.0f, 0.5f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f},
        };
        Vertex3D cloth1[3] = {
            {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f},
            {0.7f, 0.2f, 0.0f, 0.0f, 0.0f, -1.0f, 1.0f, 0.0f},
            {0.2f, 0.5f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f},
        };
        float view0[16], view1[16], proj[16];
        const float eye0[3] = {0.0f, 1.0f, -5.0f};
        const float eye1[3] = {0.0f, 1.0f, -4.0f};
        makeLookAtView(eye0, 0.0f, view0);
        makeLookAtView(eye1, 0.0f, view1);
        makePerspective(0.5f, 4.0f / 3.0f, 0.1f, 50.0f, proj);

        float body0[16], body1[16], bone0[16], bone1[16];
        makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, body0);
        makeRotYTrans(0.4f, 0.6f, 0.0f, 0.0f, body1);
        makeRotYTrans(0.0f, 0.0f, 1.0f, 0.0f, bone0);
        makeRotYTrans(0.2f, 0.4f, 1.0f, 0.0f, bone1);

        D3dCapturePacket p0, p1;
        auto drawA0 = make3dDraw(0x1001ull, body0, view0, proj, cloth0, 3u, indices, 3u);
        drawA0.data.draw.blend_weight_count = 1u;
        std::memcpy(drawA0.data.draw.interp_world[1], bone0, 64u);
        drawA0.data.draw.directional.enabled = true;
        drawA0.data.draw.directional.view[3] = 16.0f;

        auto drawB0 = make3dDraw(0x2002ull, bone0, view0, proj, cloth0, 3u, indices, 3u);
        CHECK(p0.add(drawA0) == RECOMP_D3D_PRESENTER_OK);
        CHECK(p0.add(drawB0) == RECOMP_D3D_PRESENTER_OK);
        p0.seal();

        // Reverse draw order in frame 1 (like depth-sorted transparent lists) and deform cloth vertices!
        auto drawB1 = make3dDraw(0x2002ull, bone1, view1, proj, cloth1, 3u, indices, 3u);
        auto drawA1 = make3dDraw(0x1001ull, body1, view1, proj, cloth0, 3u, indices, 3u);
        drawA1.data.draw.blend_weight_count = 1u;
        std::memcpy(drawA1.data.draw.interp_world[1], bone1, 64u);
        drawA1.data.draw.directional.enabled = true;
        drawA1.data.draw.directional.view[3] = 16.0f;
        CHECK(p1.add(drawB1) == RECOMP_D3D_PRESENTER_OK);
        CHECK(p1.add(drawA1) == RECOMP_D3D_PRESENTER_OK);
        p1.seal();

        D3dFrameInterpolator interp;
        interp.commit(p0);
        interp.prepare(p1);

        // Index 0 in p1 is drawB (cloth vertices deformed + world moved from bone0 -> bone1).
        RecompD3dPresenterDrawCommand outB{};
        interp.interpolateDraw(0u, p1.command(0u).data.draw, 0.5f, outB);
        CHECK(outB.vertex_bytes != p1.command(0u).data.draw.vertex_bytes);
        const auto *out_verts = static_cast<const Vertex3D *>(outB.vertex_bytes);
        CHECK(approx(out_verts[1].x, 0.6f) && approx(out_verts[1].y, 0.1f));
        CHECK(approx(out_verts[2].x, 0.1f) && approx(out_verts[2].y, 0.5f));

        // Index 1 in p1 is drawA (static vertices, skinned 2-bone transforms + lighting normals updated).
        RecompD3dPresenterDrawCommand outA{};
        interp.interpolateDraw(1u, p1.command(1u).data.draw, 0.5f, outA);
        CHECK(outA.vertex_bytes == p1.command(1u).data.draw.vertex_bytes);
        CHECK(approx(outA.directional.world_transforms[0][12], 0.3f));
        CHECK(approx(outA.directional.world_transforms[1][12], 0.2f));
        // Expected WVP for world_interp[0] at alpha=0.5 with view eye (0, 1, -4.5):
        float expected_w[16], expected_v[16], expected_p[16], expected_vp[16], expected_wvp[16];
        CHECK(recomp_interp_world_matrix(body0, body1, 0.5f, 2.0f, expected_w));
        CHECK(recomp_interp_camera(view0, proj, view1, proj, 0.5f, expected_v, expected_p));
        recomp_interp_mul4(expected_v, expected_p, expected_vp);
        recomp_interp_mul4(expected_w, expected_vp, expected_wvp);
        for (int k = 0; k < 16; ++k) CHECK(approx(outA.transform[k], expected_wvp[k], 1e-3f));

        // 7b. Xbox double-buffered main backbuffer flips target.color.data each frame (offscreen=false);
        // draws and cameras MUST still match across alternating surface addresses.
        D3dCapturePacket db0, db1;
        auto m0 = make3dDraw(0u, body0, view0, proj, cloth0, 3u, indices, 3u);
        m0.data.draw.target.offscreen = false;
        m0.data.draw.target.color.data = 0x01070000u;
        auto m1 = make3dDraw(0u, body1, view1, proj, cloth0, 3u, indices, 3u);
        m1.data.draw.target.offscreen = false;
        m1.data.draw.target.color.data = 0x011c0000u;
        CHECK(db0.add(m0) == RECOMP_D3D_PRESENTER_OK);
        db0.seal();
        CHECK(db1.add(m1) == RECOMP_D3D_PRESENTER_OK);
        db1.seal();
        D3dFrameInterpolator db_interp;
        db_interp.commit(db0);
        db_interp.prepare(db1);
        RecompD3dPresenterDrawCommand db_out{};
        db_interp.interpolateDraw(0u, db1.command(0u).data.draw, 0.5f, db_out);
        for (int k = 0; k < 16; ++k) CHECK(approx(db_out.transform[k], expected_wvp[k], 1e-3f));
    }

    // 8. Phase 3a: Programmable vertex shader constant interpolation (all 3 boot shader patterns + cuts).
    {
        auto encodeDp4 = [](uint32_t out_mask, uint32_t cnst, bool from_reg) {
            // x = v0 (mux 2, attr 0) or r7 (mux 1, reg 7); y = vc[cnst] (mux 3).
            uint32_t a = (7u << 21u) | (cnst << 13u) | 0x1bu;
            uint32_t b = ((from_reg ? 1u : 2u) << 26u) | ((from_reg ? 7u : 0u) << 28u) | (0x1bu << 17u) | (3u << 11u);
            uint32_t c = (out_mask << 12u) | 2048u;
            return std::array<uint32_t, 4>{0u, a, b, c};
        };
        auto storeT4 = [](const float m[16], float c[192][4], unsigned base) {
            for (unsigned r = 0u; r < 4u; ++r)
                for (unsigned col = 0u; col < 4u; ++col) c[base + col][r] = m[r * 4u + col];
        };
        auto loadT4 = [](const float c[192][4], unsigned base, float m[16]) {
            for (unsigned r = 0u; r < 4u; ++r)
                for (unsigned col = 0u; col < 4u; ++col) m[r * 4u + col] = c[base + col][r];
        };

        const uint16_t idx[3] = {0u, 1u, 2u};
        const Vertex3D vtx[3] = {{0, 0, 0, 0, 1, 0, 0, 0}, {1, 0, 0, 0, 1, 0, 1, 0}, {0, 1, 0, 0, 1, 0, 0, 1}};
        float view0[16], view1[16], proj[16], vp0[16], vp1[16];
        const float eye0[3] = {0.0f, 2.0f, -6.0f};
        const float eye1[3] = {0.0f, 2.0f, -4.0f};
        makeLookAtView(eye0, 0.0f, view0);
        makeLookAtView(eye1, 0.0f, view1);
        makePerspective(0.6f, 16.0f / 9.0f, 0.1f, 100.0f, proj);
        recomp_interp_mul4(view0, proj, vp0);
        recomp_interp_mul4(view1, proj, vp1);

        float w0[16], w1[16], wvp0[16], wvp1[16];
        makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, w0);
        makeRotYTrans(0.2f, 0.8f, 0.0f, 0.0f, w1);
        recomp_interp_mul4(w0, vp0, wvp0);
        recomp_interp_mul4(w1, vp1, wvp1);

        // 8a. Water / stage-bump shader (WORLD_100_VP_96: vc[100..103]=World^T, vc[96..99]=VP^T, vc[113].xyz=eye).
        RecompD3dVertexProgram prog_buf{};
        auto makeWaterDraw = [&](const float w[16], const float vp[16], const float v[16], const float eye[3]) {
            prog_buf = {};
            RecompD3dPresenterCommand cmd{};
            cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
            auto &d = cmd.data.draw;
            d.interp_key = 0x55AA0001ull;
            d.fvf = 0x112u;
            d.primitive_type = 5u;
            d.vertex_count = 3u;
            d.index_count = 3u;
            d.triangle_count = 1u;
            d.vertex_stride = sizeof(Vertex3D);
            d.vertex_bytes = vtx;
            d.index_bytes = idx;
            d.has_interp_transforms = true;
            d.viewport[2] = 640.0f;
            d.viewport[3] = 480.0f;
            std::memcpy(d.interp_view, v, 64u);
            std::memcpy(d.projection, proj, 64u);
            d.program_count = 9u;
            d.program = &prog_buf;
            for (unsigned k = 0u; k < 4u; ++k) {
                auto insW = encodeDp4(8u >> k, 100u + k, false);
                auto insVP = encodeDp4(8u >> k, 96u + k, true);
                std::memcpy(prog_buf.tokens[k], insW.data(), 16u);
                std::memcpy(prog_buf.tokens[4u + k], insVP.data(), 16u);
            }
            // ADD reading vc[113] (eye pos) with terminating bit.
            prog_buf.tokens[8][1] = (3u << 21u) | (113u << 13u) | 0x1bu;
            prog_buf.tokens[8][2] = (3u << 26u) | (1u << 11u);
            prog_buf.tokens[8][3] = (1u << 28u) | 1u;
            storeT4(vp, prog_buf.constants, 96u);
            storeT4(w, prog_buf.constants, 100u);
            prog_buf.constants[113][0] = eye[0];
            prog_buf.constants[113][1] = eye[1];
            prog_buf.constants[113][2] = eye[2];
            prog_buf.constants[113][3] = 0.5f;
            return cmd;
        };

        // 8b. Floor mirror / WVP shader (WVP_96 + TexProj vc[100..103]).
        auto makeMirrorDraw = [&](const float wvp[16], const float v[16], float tex_tx) {
            prog_buf = {};
            RecompD3dPresenterCommand cmd{};
            cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
            auto &d = cmd.data.draw;
            d.interp_key = 0x55AA0002ull;
            d.fvf = 0x112u;
            d.primitive_type = 5u;
            d.vertex_count = 3u;
            d.index_count = 3u;
            d.triangle_count = 1u;
            d.vertex_stride = sizeof(Vertex3D);
            d.vertex_bytes = vtx;
            d.index_bytes = idx;
            d.has_interp_transforms = true;
            d.viewport[2] = 640.0f;
            d.viewport[3] = 480.0f;
            std::memcpy(d.interp_view, v, 64u);
            std::memcpy(d.projection, proj, 64u);
            d.program_count = 8u;
            d.program = &prog_buf;
            for (unsigned k = 0u; k < 4u; ++k) {
                auto insPos = encodeDp4(8u >> k, 96u + k, false);
                auto insTex = encodeDp4(8u >> k, 100u + k, false);
                std::memcpy(prog_buf.tokens[k], insPos.data(), 16u);
                std::memcpy(prog_buf.tokens[4u + k], insTex.data(), 16u);
            }
            prog_buf.tokens[7][3] |= 1u;
            storeT4(wvp, prog_buf.constants, 96u);
            prog_buf.constants[100][3] = tex_tx;
            return cmd;
        };

        // 8c. 17-ins projected mesh shader (WORLD3X4_96_VP_100 + TexProj vc[104..107]).
        auto makeProj3x4Draw = [&](const float w[16], const float vp[16], const float v[16], float tex_ty) {
            prog_buf = {};
            RecompD3dPresenterCommand cmd{};
            cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
            auto &d = cmd.data.draw;
            d.interp_key = 0x55AA0003ull;
            d.fvf = 0x112u;
            d.primitive_type = 5u;
            d.vertex_count = 3u;
            d.index_count = 3u;
            d.triangle_count = 1u;
            d.vertex_stride = sizeof(Vertex3D);
            d.vertex_bytes = vtx;
            d.index_bytes = idx;
            d.has_interp_transforms = true;
            d.viewport[2] = 640.0f;
            d.viewport[3] = 480.0f;
            std::memcpy(d.interp_view, v, 64u);
            std::memcpy(d.projection, proj, 64u);
            d.program_count = 11u;
            d.program = &prog_buf;
            for (unsigned k = 0u; k < 3u; ++k) {
                auto insW = encodeDp4(8u >> k, 96u + k, false);
                std::memcpy(prog_buf.tokens[k], insW.data(), 16u);
            }
            for (unsigned k = 0u; k < 4u; ++k) {
                auto insVP = encodeDp4(8u >> k, 100u + k, true);
                auto insTex = encodeDp4(8u >> k, 104u + k, true);
                std::memcpy(prog_buf.tokens[3u + k], insVP.data(), 16u);
                std::memcpy(prog_buf.tokens[7u + k], insTex.data(), 16u);
            }
            prog_buf.tokens[10][3] |= 1u;
            for (unsigned r = 0u; r < 4u; ++r)
                for (unsigned col = 0u; col < 3u; ++col) prog_buf.constants[96u + col][r] = w[r * 4u + col];
            storeT4(vp, prog_buf.constants, 100u);
            prog_buf.constants[105][3] = tex_ty;
            return cmd;
        };

        D3dCapturePacket pp0, pp1;
        CHECK(pp0.add(makeWaterDraw(w0, vp0, view0, eye0)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(pp0.add(makeMirrorDraw(wvp0, view0, 0.2f)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(pp0.add(makeProj3x4Draw(w0, vp0, view0, 1.0f)) == RECOMP_D3D_PRESENTER_OK);
        pp0.seal();

        CHECK(pp1.add(makeWaterDraw(w1, vp1, view1, eye1)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(pp1.add(makeMirrorDraw(wvp1, view1, 0.6f)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(pp1.add(makeProj3x4Draw(w1, vp1, view1, 2.0f)) == RECOMP_D3D_PRESENTER_OK);
        pp1.seal();

        D3dFrameInterpolator pinterp;
        pinterp.commit(pp0);
        pinterp.prepare(pp1);

        float exp_w[16], exp_v[16], exp_p[16], exp_vp[16], exp_wvp[16];
        CHECK(recomp_interp_world_matrix(w0, w1, 0.5f, 2.0f, exp_w));
        CHECK(recomp_interp_camera(view0, proj, view1, proj, 0.5f, exp_v, exp_p));
        recomp_interp_mul4(exp_v, exp_p, exp_vp);
        recomp_interp_mul4(exp_w, exp_vp, exp_wvp);

        RecompD3dPresenterDrawCommand outWater{}, outMirror{}, outProj{};
        pinterp.interpolateDraw(0u, pp1.command(0u).data.draw, 0.5f, outWater);
        CHECK(outWater.program != nullptr);
        float got_vp[16], got_w[16];
        loadT4(outWater.program->constants, 96u, got_vp);
        loadT4(outWater.program->constants, 100u, got_w);
        for (int k = 0; k < 16; ++k) CHECK(approx(got_vp[k], exp_vp[k], 1e-3f));
        for (int k = 0; k < 16; ++k) CHECK(approx(got_w[k], exp_w[k], 1e-3f));
        CHECK(approx(outWater.program->constants[113][2], -5.0f, 1e-3f));
        CHECK(approx(outWater.program->constants[113][3], 0.5f, 1e-3f));

        pinterp.interpolateDraw(1u, pp1.command(1u).data.draw, 0.5f, outMirror);
        CHECK(outMirror.program != nullptr);
        float got_wvp[16];
        loadT4(outMirror.program->constants, 96u, got_wvp);
        for (int k = 0; k < 16; ++k) CHECK(approx(got_wvp[k], exp_wvp[k], 1e-3f));
        CHECK(approx(outMirror.program->constants[100][3], 0.4f, 1e-3f));

        pinterp.interpolateDraw(2u, pp1.command(2u).data.draw, 0.5f, outProj);
        CHECK(outProj.program != nullptr);
        loadT4(outProj.program->constants, 100u, got_vp);
        for (int k = 0; k < 16; ++k) CHECK(approx(got_vp[k], exp_vp[k], 1e-3f));
        CHECK(approx(outProj.program->constants[96][3], exp_w[12], 1e-3f));
        CHECK(approx(outProj.program->constants[105][3], 1.5f, 1e-3f));

        // Camera cut must snap program draws cleanly (including TexProj and eye pos).
        const float eye_cut[3] = {20.0f, 2.0f, -4.0f};
        float view_cut[16], vp_cut[16], wvp_cut[16];
        makeLookAtView(eye_cut, 0.0f, view_cut);
        recomp_interp_mul4(view_cut, proj, vp_cut);
        recomp_interp_mul4(w1, vp_cut, wvp_cut);
        D3dCapturePacket pp_cut;
        CHECK(pp_cut.add(makeWaterDraw(w1, vp_cut, view_cut, eye_cut)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(pp_cut.add(makeMirrorDraw(wvp_cut, view_cut, 0.9f)) == RECOMP_D3D_PRESENTER_OK);
        pp_cut.seal();
        pinterp.prepare(pp_cut);
        pinterp.interpolateDraw(0u, pp_cut.command(0u).data.draw, 0.5f, outWater);
        CHECK(outWater.program != nullptr && approx(outWater.program->constants[113][0], 20.0f, 1e-3f));
        pinterp.interpolateDraw(1u, pp_cut.command(1u).data.draw, 0.5f, outMirror);
        CHECK(outMirror.program != nullptr && approx(outMirror.program->constants[100][3], 0.9f, 1e-3f));
    }

    // 9. Phase 3b: 2D UI sprite interpolation, glyph-UV mismatch protection & post-process exclusion.
    {
        struct UiVertex { float x, y, z, rhw; uint32_t color; float u, v; };
        const uint16_t quad_idx[6] = {0u, 1u, 2u, 0u, 2u, 3u};
        const UiVertex sprite0[4] = {
            {100.0f, 50.0f, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
            {140.0f, 50.0f, 0.5f, 1.0f, 0xffffffffu, 0.25f, 0.0f},
            {140.0f, 90.0f, 0.5f, 1.0f, 0xffffffffu, 0.25f, 0.25f},
            {100.0f, 90.0f, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.25f},
        };
        const UiVertex sprite1[4] = {
            {140.0f, 70.0f, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
            {180.0f, 70.0f, 0.5f, 1.0f, 0xffffffffu, 0.25f, 0.0f},
            {180.0f, 110.0f, 0.5f, 1.0f, 0xffffffffu, 0.25f, 0.25f},
            {140.0f, 110.0f, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.25f},
        };
        // Different glyph (digit '8' -> '9'): same screen rect as sprite1, different UVs!
        const UiVertex glyph_other[4] = {
            {140.0f, 70.0f, 0.5f, 1.0f, 0xffffffffu, 0.5f, 0.0f},
            {180.0f, 70.0f, 0.5f, 1.0f, 0xffffffffu, 0.75f, 0.0f},
            {180.0f, 110.0f, 0.5f, 1.0f, 0xffffffffu, 0.75f, 0.25f},
            {140.0f, 110.0f, 0.5f, 1.0f, 0xffffffffu, 0.5f, 0.25f},
        };
        // Screen-space jump > 160 px (menu page switch) must snap.
        const UiVertex jumped[4] = {
            {400.0f, 50.0f, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
            {440.0f, 50.0f, 0.5f, 1.0f, 0xffffffffu, 0.25f, 0.0f},
            {440.0f, 90.0f, 0.5f, 1.0f, 0xffffffffu, 0.25f, 0.25f},
            {400.0f, 90.0f, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.25f},
        };

        UiVertex out_ui[4]{};
        CHECK(recomp_interp_ui_vertices(sprite0, sprite1, 0x144u, 4u, sizeof(UiVertex), 0.5f, 160.0f, out_ui));
        CHECK(approx(out_ui[0].x, 120.0f) && approx(out_ui[0].y, 60.0f));
        CHECK(approx(out_ui[0].u, 0.0f) && approx(out_ui[1].u, 0.25f));
        CHECK(!recomp_interp_ui_vertices(sprite0, jumped, 0x144u, 4u, sizeof(UiVertex), 0.5f, 160.0f, out_ui));

        auto makeUiDraw = [&](const UiVertex *v, uint32_t tex_addr, bool render_target) {
            RecompD3dPresenterCommand cmd{};
            cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
            auto &d = cmd.data.draw;
            d.fvf = 0x144u;
            d.primitive_type = 5u;
            d.vertex_count = 4u;
            d.index_count = 6u;
            d.triangle_count = 2u;
            d.vertex_stride = sizeof(UiVertex);
            d.vertex_bytes = v;
            d.index_bytes = quad_idx;
            d.has_texture = true;
            d.texture.data = tex_addr;
            d.texture.render_target = render_target;
            return cmd;
        };

        D3dCapturePacket up0, up1;
        CHECK(up0.add(makeUiDraw(sprite0, 0x8000u, false)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(up0.add(makeUiDraw(sprite0, 0x9000u, false)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(up0.add(makeUiDraw(sprite0, 0xa000u, true)) == RECOMP_D3D_PRESENTER_OK);
        up0.seal();

        CHECK(up1.add(makeUiDraw(sprite1, 0x8000u, false)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(up1.add(makeUiDraw(glyph_other, 0x9000u, false)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(up1.add(makeUiDraw(sprite1, 0xa000u, true)) == RECOMP_D3D_PRESENTER_OK);
        up1.seal();

        D3dFrameInterpolator uinterp;
        uinterp.commit(up0);
        uinterp.prepare(up1);

        RecompD3dPresenterDrawCommand uout{};
        // Index 0: matching sprite slid smoothly -> midpoint (120, 60).
        uinterp.interpolateDraw(0u, up1.command(0u).data.draw, 0.5f, uout);
        CHECK(uout.vertex_bytes != up1.command(0u).data.draw.vertex_bytes);
        const auto *uv0 = static_cast<const UiVertex *>(uout.vertex_bytes);
        CHECK(approx(uv0[0].x, 120.0f) && approx(uv0[0].y, 60.0f));

        // Index 1: changed glyph UVs -> untouched (no cross-glyph morphing).
        uinterp.interpolateDraw(1u, up1.command(1u).data.draw, 0.5f, uout);
        CHECK(uout.vertex_bytes == up1.command(1u).data.draw.vertex_bytes);

        // Index 2: render-target post-process quad -> excluded.
        uinterp.interpolateDraw(2u, up1.command(2u).data.draw, 0.5f, uout);
        CHECK(uout.vertex_bytes == up1.command(2u).data.draw.vertex_bytes);
    }

    // 10. Phase 4: Live runtime FPS override API.
    {
        recomp_d3d_presenter_set_fps(120u);
        CHECK(recomp_interp_current().target_fps == 120u && recomp_interp_current().subframes == 2u);
        recomp_d3d_presenter_set_fps(180u);
        CHECK(recomp_interp_current().target_fps == 180u && recomp_interp_current().subframes == 3u);
        recomp_d3d_presenter_set_fps(240u);
        CHECK(recomp_interp_current().target_fps == 240u && recomp_interp_current().subframes == 4u);
        recomp_d3d_presenter_set_fps(60u);
        CHECK(recomp_interp_current().target_fps == 60u && recomp_interp_current().subframes == 1u);
        recomp_d3d_presenter_set_fps(0u);
    }

    // 11. Large (>1 KiB) CPU-deformed mesh: per-frame dynamic_vb propagation across pause & resume.
    {
        std::array<Vertex3D, 64> v0{}, v1{}, v2{}, v3{};
        std::array<uint16_t, 66> idx{};
        for (size_t i = 0; i < idx.size(); ++i) idx[i] = static_cast<uint16_t>(i % 64u);
        for (size_t i = 0; i < 64; ++i) {
            v0[i] = {static_cast<float>(i) * 0.01f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
            v1[i] = v0[i]; v1[i].y = 0.2f;
            v2[i] = v0[i]; v2[i].y = 0.4f;
            v3[i] = v0[i]; v3[i].y = 0.6f;
        }
        float w[16], view[16], proj[16];
        identity4(w);
        const float eye[3] = {0.0f, 1.0f, -5.0f};
        makeLookAtView(eye, 0.0f, view);
        makePerspective(kPi * 0.3f, 4.0f / 3.0f, 0.1f, 100.0f, proj);

        auto makePkt = [&](const std::array<Vertex3D, 64> &v) {
            D3dCapturePacket p;
            p.add(make3dDraw(0xfeed1234ull, w, view, proj, v.data(), 64u, idx.data(), 66u));
            p.seal();
            return p;
        };
        const auto p0 = makePkt(v0), p1 = makePkt(v1), p2 = makePkt(v2), p2_still = makePkt(v2), p3 = makePkt(v3);

        D3dFrameInterpolator di;
        RecompD3dPresenterDrawCommand out{};
        // Frame 0: initial commit (large static buffer, only hash stored).
        di.commit(p0);
        // Frame 1: first mutation marks draw dynamic for commit.
        di.prepare(p1);
        di.commit(p1);
        // Frame 2: second mutation interpolates vertices at midpoint 0.3.
        di.prepare(p2);
        di.interpolateDraw(0u, p2.command(0u).data.draw, 0.5f, out);
        CHECK(out.vertex_bytes != p2.command(0u).data.draw.vertex_bytes);
        CHECK(approx(static_cast<const Vertex3D *>(out.vertex_bytes)[0].y, 0.3f));
        di.commit(p2);
        // Frame 3: mesh pauses (identical to Frame 2) -> must retain dynamic_vb across pause.
        di.prepare(p2_still);
        di.commit(p2_still);
        // Frame 4: mesh resumes moving -> immediately interpolates at midpoint 0.5.
        di.prepare(p3);
        di.interpolateDraw(0u, p3.command(0u).data.draw, 0.5f, out);
        CHECK(out.vertex_bytes != p3.command(0u).data.draw.vertex_bytes);
        CHECK(approx(static_cast<const Vertex3D *>(out.vertex_bytes)[0].y, 0.5f));
    }

    // 12. D3dInterpRunner command gating across 240 fps (4 subframes) and mode toggle reset.
    {
        struct MockHost {
            uint32_t draws = 0u, gammas = 0u, vis_begin = 0u, vis_end = 0u;
            uint32_t intermediate_presents = 0u, final_presents = 0u;
            uint32_t invalidates = 0u, pre_releases = 0u, post_releases = 0u, reports = 0u;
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
                if (cmd->data.present.intermediate) ++m.intermediate_presents;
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

        const Vertex3D verts[3] = {
            {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f},
            {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 1.0f, 0.0f},
            {0.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f},
        };
        const uint16_t indices[3] = {0u, 1u, 2u};
        float w0[16], w1[16], view[16], proj[16];
        makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, w0);
        makeRotYTrans(0.0f, 1.0f, 0.0f, 0.0f, w1);
        const float eye[3] = {0.0f, 1.0f, -5.0f};
        makeLookAtView(eye, 0.0f, view);
        makePerspective(kPi * 0.3f, 4.0f / 3.0f, 0.1f, 100.0f, proj);

        auto buildFrame = [&](const float world[16]) {
            D3dCapturePacket p;
            p.addInvalidate(0x500u, 64u);
            p.addRelease(0x1000u, 64u); // before first draw -> sub == 0 only
            RecompD3dPresenterCommand gamma{}; gamma.type = RECOMP_D3D_PRESENTER_COMMAND_GAMMA;
            p.add(gamma);
            RecompD3dPresenterCommand vb{}; vb.type = RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN;
            p.add(vb);
            p.add(make3dDraw(0xabcdu, world, view, proj, verts, 3u, indices, 3u));
            RecompD3dPresenterCommand ve{}; ve.type = RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END;
            p.add(ve);
            p.addRelease(0x2000u, 64u); // after first draw -> final_sub only
            p.addReport();
            RecompD3dPresenterCommand pres{}; pres.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
            p.add(pres);
            p.seal();
            return p;
        };

        recomp_d3d_presenter_set_fps(240u);
        D3dInterpRunner runner;
        runner.init();
        CHECK(runner.active() && runner.settings().subframes == 4u);

        const auto f0 = buildFrame(w0);
        const auto f1 = buildFrame(w1);
        // Frame 0: no previous frame -> 1 pass (final only).
        CHECK(runner.executePacket(f0, true, true, host) == RECOMP_D3D_PRESENTER_OK);
        CHECK(mock.draws == 1u && mock.intermediate_presents == 0u && mock.final_presents == 1u);

        mock = {};
        // Frame 1: 4 subframes -> 4 draws, 3 intermediate + 1 final present, gated side-effects once.
        CHECK(runner.executePacket(f1, true, true, host) == RECOMP_D3D_PRESENTER_OK);
        CHECK(mock.draws == 4u);
        CHECK(mock.intermediate_presents == 3u && mock.final_presents == 1u);
        CHECK(mock.gammas == 1u && mock.vis_begin == 1u && mock.vis_end == 1u);
        CHECK(mock.invalidates == 1u && mock.pre_releases == 1u && mock.post_releases == 1u && mock.reports == 1u);

        recomp_interp_publish_output_fps(240u);
        CHECK(recomp_d3d_presenter_output_fps() == 240u);
        recomp_d3d_presenter_set_fps(60u);
        CHECK(runner.modeChanged());
        runner.syncMode();
        CHECK(!runner.active() && recomp_d3d_presenter_output_fps() == 0u);
        recomp_d3d_presenter_set_fps(0u);
    }

    // 13. Particle / rain flood (4,000 identical-key draws): must stay O(N) and still interpolate camera.
    {
        struct LineVertex { float x, y, z; uint32_t color; };
        const LineVertex lv0[2] = {{0.0f, 1.0f, 0.0f, 0xffffffffu}, {0.0f, 0.5f, 0.0f, 0xffffffffu}};
        const LineVertex lv1[2] = {{0.0f, 0.6f, 0.0f, 0xffffffffu}, {0.0f, 0.1f, 0.0f, 0xffffffffu}};
        const uint16_t lidx[2] = {0u, 1u};
        const Vertex3D fverts[3] = {
            {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f},
            {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 1.0f, 0.0f},
            {0.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f},
        };
        const uint16_t fidx[3] = {0u, 1u, 2u};
        float id[16], fw0[16], fw1[16], view0[16], view1[16], proj[16];
        identity4(id);
        makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, fw0);
        makeRotYTrans(0.0f, 1.0f, 0.0f, 0.0f, fw1);
        const float eye0[3] = {0.0f, 1.0f, -5.0f};
        const float eye1[3] = {1.0f, 1.0f, -5.0f};
        makeLookAtView(eye0, 0.0f, view0);
        makeLookAtView(eye1, 0.0f, view1);
        makePerspective(kPi * 0.3f, 4.0f / 3.0f, 0.1f, 100.0f, proj);

        auto makeRainPacket = [&](const LineVertex *lv, const float fw[16], const float v[16]) {
            D3dCapturePacket p;
            p.add(make3dDraw(0x70001u, fw, v, proj, fverts, 3u, fidx, 3u));
            RecompD3dPresenterCommand lcmd{};
            lcmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
            auto &d = lcmd.data.draw;
            d.primitive_type = 2u; // LINELIST (Burai Zenin rain)
            d.fvf = 0x42u;
            d.vertex_stride = sizeof(LineVertex);
            d.vertex_count = 2u;
            d.index_count = 2u;
            d.triangle_count = 1u;
            d.vertex_bytes = lv;
            d.index_bytes = lidx;
            d.has_transform = true;
            d.has_interp_transforms = true;
            d.interp_key = 0x99999999ull; // identical key for all 4,000 raindrops
            d.viewport[2] = 720.0f;
            d.viewport[3] = 480.0f;
            d.viewport[5] = 1.0f;
            std::memcpy(d.projection, proj, 64u);
            std::memcpy(d.interp_view, v, 64u);
            std::memcpy(d.interp_world[0], id, 64u);
            recomp_interp_mul4(v, proj, d.view_projection);
            std::memcpy(d.transform, d.view_projection, 64u);
            for (int r = 0; r < 4000; ++r) p.add(lcmd);
            p.seal();
            return p;
        };

        const auto rp0 = makeRainPacket(lv0, fw0, view0);
        const auto rp1 = makeRainPacket(lv1, fw1, view1);
        D3dFrameInterpolator rinterp;
        const auto t0 = std::chrono::steady_clock::now();
        rinterp.commit(rp0);
        rinterp.prepare(rp1);
        RecompD3dPresenterDrawCommand outFighter{}, outRain{};
        rinterp.interpolateDraw(0u, rp1.command(0u).data.draw, 0.5f, outFighter);
        rinterp.interpolateDraw(2500u, rp1.command(2500u).data.draw, 0.5f, outRain);
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        // O(N) completes in a few milliseconds even in Debug; O(N^2) took hundreds of milliseconds.
        CHECK(elapsed_ms < 250);

        float exp_v[16], exp_p[16], exp_vp[16], exp_fw[16], exp_wvp[16];
        CHECK(recomp_interp_camera(view0, proj, view1, proj, 0.5f, exp_v, exp_p));
        recomp_interp_mul4(exp_v, exp_p, exp_vp);
        makeRotYTrans(0.0f, 0.5f, 0.0f, 0.0f, exp_fw);
        recomp_interp_mul4(exp_fw, exp_vp, exp_wvp);
        for (int k = 0; k < 16; ++k) {
            CHECK(approx(outFighter.transform[k], exp_wvp[k], 1e-3f));
            CHECK(approx(outRain.transform[k], exp_vp[k], 1e-3f));
        }

        // Verify tryInterpolateDraw skips copying when a draw is ineligible/out-of-range.
        RecompD3dPresenterDrawCommand untouched{};
        untouched.fvf = 0xDEADBEEFu;
        CHECK(!rinterp.tryInterpolateDraw(99999u, rp1.command(0u).data.draw, 0.5f, untouched));
        CHECK(untouched.fvf == 0xDEADBEEFu);
        CHECK(rinterp.tryInterpolateDraw(2500u, rp1.command(2500u).data.draw, 0.5f, untouched));
        CHECK(untouched.fvf == 0x42u);
    }

    // 14. Adaptive subframe pacing: eliminates the 4.17-5.17 ms slow-motion trap,
    //     ignores VRR sleep wake jitter, spaces shed ticks evenly, and recovers cleanly.
    {
        float id[16], view[16], proj[16], w0[16], w1[16];
        identity4(id);
        const float eye[3] = {0.0f, 1.0f, -5.0f};
        makeLookAtView(eye, 0.0f, view);
        makePerspective(kPi * 0.3f, 4.0f / 3.0f, 0.1f, 100.0f, proj);
        makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, w0);
        makeRotYTrans(0.0f, 1.0f, 0.0f, 0.0f, w1);
        const Vertex3D v[3] = {
            {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f},
            {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 1.0f, 0.0f},
            {0.0f, 1.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 1.0f},
        };
        const uint16_t idx[3] = {0u, 1u, 2u};
        auto makePkt = [&](const float w[16]) {
            D3dCapturePacket p;
            p.add(make3dDraw(0x8888u, w, view, proj, v, 3u, idx, 3u));
            RecompD3dPresenterCommand pres{};
            pres.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
            p.add(pres);
            p.seal();
            return p;
        };
        const auto f0 = makePkt(w0);
        const auto f1 = makePkt(w1);

        struct SimHost {
            int64_t clock_us = 1000000;
            int64_t work_us = 3000;
            int64_t sleep_us = 1400;
            int64_t pending_sleep_us = 0;
            int64_t now_step_us = 0;  // host overhead between clock reads (prepare/commit)
            bool guest_lag = false;
            std::vector<uint32_t> pace_rates;
            std::vector<float> draw_tx;
        } sim;

        D3dInterpReplayHost host{};
        host.context = &sim;
        host.now_us = [](void *p) {
            auto &s = *static_cast<SimHost *>(p);
            const int64_t v = s.clock_us;
            s.clock_us += s.now_step_us;
            return v;
        };
        host.consume_guest_lag = [](void *p) {
            auto &s = *static_cast<SimHost *>(p);
            const bool lag = s.guest_lag;
            s.guest_lag = false;
            return lag;
        };
        host.take_pace_sleep_us = [](void *p) {
            auto &s = *static_cast<SimHost *>(p);
            const int64_t v = s.pending_sleep_us;
            s.pending_sleep_us = 0;
            return v;
        };
        host.submit = [](void *p, const RecompD3dPresenterCommand *cmd) {
            auto &s = *static_cast<SimHost *>(p);
            if (cmd->type == RECOMP_D3D_PRESENTER_COMMAND_DRAW) {
                s.draw_tx.push_back(cmd->data.draw.transform[12]);
            } else if (cmd->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT) {
                s.pace_rates.push_back(cmd->data.present.pace_fps);
                s.clock_us += s.work_us + s.sleep_us;
                s.pending_sleep_us += s.sleep_us;
            }
            return RECOMP_D3D_PRESENTER_OK;
        };

        recomp_d3d_presenter_set_fps(240u);
        D3dInterpRunner runner;
        runner.init();
        // Prime previous frame.
        CHECK(runner.executePacket(f0, true, false, host) == RECOMP_D3D_PRESENTER_OK);

        // (a) Locked 240 fps with VRR slot overshoot (3.0 ms work + 1.25 ms sleep = 4.25 ms/sub),
        //     plus a one-off 45 ms shader compile hitch: must stay at 4 subframes (240 fps)
        //     without entering a multi-second 120/180 fps penalty box.
        sim.sleep_us = 1250;
        for (int t = 0; t < 10; ++t) {
            sim.pace_rates.clear();
            CHECK(runner.executePacket((t & 1) ? f0 : f1, true, false, host) == RECOMP_D3D_PRESENTER_OK);
            CHECK(sim.pace_rates.size() == 4u && sim.pace_rates.back() == 240u);
        }
        sim.work_us = 45000;
        sim.sleep_us = 0;
        sim.pace_rates.clear();
        CHECK(runner.executePacket(f0, true, false, host) == RECOMP_D3D_PRESENTER_OK);
        CHECK(sim.pace_rates.size() == 2u); // mid-tick shed protected the hitch tick
        sim.work_us = 3000;
        sim.sleep_us = 1200;
        sim.pace_rates.clear();
        CHECK(runner.executePacket(f1, true, false, host) == RECOMP_D3D_PRESENTER_OK);
        CHECK(sim.pace_rates.size() == 4u && sim.pace_rates.back() == 240u); // immediately back to 240

        // (b) 5.0 ms GPU-bound (0 sleep): the old guard failed to shed here and ran at 50 Hz.
        //     Mid-tick guard must shed to 3 subframes immediately (15 ms <= 16.67 ms), and
        //     after 3 sustained ticks step persistently to even 180 fps (tx = 1/3, 2/3, 1.0).
        sim.work_us = 5000;
        sim.sleep_us = 0;
        for (int t = 0; t < 3; ++t) {
            sim.pace_rates.clear();
            const int64_t t_before = sim.clock_us;
            CHECK(runner.executePacket((t & 1) ? f1 : f0, true, false, host) == RECOMP_D3D_PRESENTER_OK);
            CHECK(sim.pace_rates.size() == 3u);
            CHECK(sim.clock_us - t_before == 15000);
        }

        float vp[16];
        recomp_interp_mul4(view, proj, vp);
        auto expectedTx = [&](float alpha) {
            float mw[16], wvp[16];
            makeRotYTrans(0.0f, alpha, 0.0f, 0.0f, mw);
            recomp_interp_mul4(mw, vp, wvp);
            return wvp[12];
        };

        sim.pace_rates.clear();
        sim.draw_tx.clear();
        CHECK(runner.executePacket(f1, true, false, host) == RECOMP_D3D_PRESENTER_OK);
        CHECK(sim.pace_rates.size() == 3u);
        for (uint32_t rate : sim.pace_rates) CHECK(rate == 180u);
        CHECK(sim.draw_tx.size() == 3u);
        CHECK(approx(sim.draw_tx[0], expectedTx(1.0f / 3.0f), 1e-3f));
        CHECK(approx(sim.draw_tx[1], expectedTx(2.0f / 3.0f), 1e-3f));
        CHECK(approx(sim.draw_tx[2], expectedTx(1.0f), 1e-3f));

        // (c) 6.5 ms GPU-bound (0 sleep): 3 sustained ticks drop 3 -> 2 (120 fps, tx = 0.5, 1.0).
        sim.work_us = 6500;
        sim.sleep_us = 0;
        for (int t = 0; t < 3; ++t) {
            sim.pace_rates.clear();
            CHECK(runner.executePacket((t & 1) ? f1 : f0, true, false, host) == RECOMP_D3D_PRESENTER_OK);
            CHECK(sim.pace_rates.size() <= 3u);
        }
        sim.pace_rates.clear();
        sim.draw_tx.clear();
        CHECK(runner.executePacket(f1, true, false, host) == RECOMP_D3D_PRESENTER_OK);
        CHECK(sim.pace_rates.size() == 2u && sim.pace_rates[0] == 120u && sim.pace_rates[1] == 120u);
        CHECK(sim.draw_tx.size() == 2u && approx(sim.draw_tx[0], expectedTx(0.5f), 1e-3f) &&
            approx(sim.draw_tx[1], expectedTx(1.0f), 1e-3f));

        // (d) Load eases back to 2.5 ms + slot sleep: recovers cleanly 2 -> 3 -> 4 (240 fps).
        sim.work_us = 2500;
        sim.sleep_us = 1500;
        for (int t = 0; t < 250; ++t) {
            sim.pace_rates.clear();
            CHECK(runner.executePacket((t & 1) ? f1 : f0, true, false, host) == RECOMP_D3D_PRESENTER_OK);
        }
        CHECK(sim.pace_rates.size() == 4u && sim.pace_rates[0] == 240u);

        // (e) Borderline 4.35 ms GPU-bound (0 sleep): 3 consecutive >17.3 ms ticks step 4 -> 3.
        sim.work_us = 4350;
        sim.sleep_us = 0;
        for (int t = 0; t < 4; ++t) {
            sim.pace_rates.clear();
            CHECK(runner.executePacket((t & 1) ? f0 : f1, true, false, host) == RECOMP_D3D_PRESENTER_OK);
        }
        CHECK(sim.pace_rates.size() == 3u && sim.pace_rates[0] == 180u);

        auto runTick = [&](D3dInterpRunner &r, int t) {
            sim.pace_rates.clear();
            sim.draw_tx.clear();
            return r.executePacket((t & 1) ? f1 : f0, true, false, host) == RECOMP_D3D_PRESENTER_OK;
        };

        // (f) Guest lag: the next tick drops one intermediate subframe but keeps the 240 Hz slot
        //     rate (3 x 4.17 ms = 12.5 ms), alphas 1/3, 2/3, 1, and never counts as an overrun.
        {
            D3dInterpRunner r;
            r.init();
            sim.work_us = 3000;
            sim.sleep_us = 1167;
            CHECK(runTick(r, 0));
            for (int t = 1; t <= 5; ++t) {
                sim.guest_lag = true;
                const int64_t t_before = sim.clock_us;
                CHECK(runTick(r, t));
                CHECK(sim.pace_rates.size() == 3u);
                for (uint32_t rate : sim.pace_rates) CHECK(rate == 240u);
                CHECK(sim.clock_us - t_before == 3 * 4167);
                CHECK(sim.draw_tx.size() == 3u);
            }
            CHECK(approx(sim.draw_tx[0], expectedTx(1.0f / 3.0f), 1e-3f));
            CHECK(runTick(r, 6));
            CHECK(sim.pace_rates.size() == 4u && sim.pace_rates[0] == 240u);
        }

        // (g) Remaining subframes are projected at the slot they will pace at: a 7.5 ms first
        //     subframe sheds 4 -> 2 (7.5 + 8.33 ms), not 3 (7.5 + 2 x 5.56 = 18.6 ms).
        {
            D3dInterpRunner r;
            r.init();
            sim.work_us = 7500;
            sim.sleep_us = 0;
            CHECK(runTick(r, 0));
            const int64_t t_before = sim.clock_us;
            CHECK(runTick(r, 1));
            CHECK(sim.pace_rates.size() == 2u && sim.pace_rates[0] == 240u && sim.pace_rates[1] == 120u);
            CHECK(sim.clock_us - t_before == 15000);
        }

        // (h) Each tier backs off on its own: failed 240 probes (5 ms GPU-bound) inflate only the
        //     240 hold, so a later short 180 -> 120 drop re-probes 180 after kMinHoldTicks (90).
        {
            D3dInterpRunner r;
            r.init();
            sim.work_us = 5000;
            sim.sleep_us = 0;
            CHECK(runTick(r, 0));
            for (int t = 1; t < 1200; ++t) CHECK(runTick(r, t)); // 240 probes fail -> 240 backoff reaches 6 s
            sim.work_us = 6500;                            // brief overload at 180
            int t = 0;
            for (; t < 20 && !(sim.pace_rates.size() == 2u && sim.pace_rates[0] == 120u); ++t) CHECK(runTick(r, t));
            CHECK(sim.pace_rates.size() == 2u && sim.pace_rates[0] == 120u);
            sim.work_us = 5000;
            int ticks_at_120 = 0;
            for (t = 0; t < 400; ++t) {
                CHECK(runTick(r, t));
                if (sim.pace_rates[0] != 120u) break;
                ++ticks_at_120;
            }
            CHECK(ticks_at_120 >= 85 && ticks_at_120 <= 92);
            CHECK(sim.pace_rates.size() == 3u && sim.pace_rates[0] == 180u);
        }

        // (i) prepare()/commit() overhead counts against the tick: 4.0 ms subframes fit 240 alone,
        //     but 0.3 ms of host work between clock reads pushes the projection over and sheds.
        {
            D3dInterpRunner r;
            r.init();
            sim.work_us = 3000;
            sim.sleep_us = 1000;
            CHECK(runTick(r, 0));
            CHECK(runTick(r, 1));
            CHECK(sim.pace_rates.size() == 4u);
            sim.now_step_us = 300;
            CHECK(runTick(r, 2));
            CHECK(runTick(r, 3));
            CHECK(sim.pace_rates.size() < 4u);
            sim.now_step_us = 0;
        }
        recomp_d3d_presenter_set_fps(0u);
    }

    std::puts("PASS d3d frame interpolation");
    return 0;
}
