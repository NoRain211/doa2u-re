// SPDX-License-Identifier: GPL-3.0-or-later
// D3dFrameInterpolator matching and interpolation, line batches included.
// D3dVrrPacer and D3dInterpRunner replay live in d3d_interp_pacing_test.cpp.
#include "d3d_interp_test_support.h"

#include <array>

using namespace interp_test;

namespace {

// Settings parsing.
bool settingsParseFps()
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
    return true;
}

// TRS round-trip & 90-degree rotation slerp (must keep unit length, no matrix-lerp shrink).
bool worldSlerpKeepsUnitScale()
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
    return true;
}

// World teleport detection snaps to curr instead of smearing across the arena.
bool worldTeleportSnaps()
{
    float w0[16], w1[16], wmid[16];
    makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, w0);
    makeRotYTrans(0.0f, 5.0f, 0.0f, 0.0f, w1);
    CHECK(!recomp_interp_world_matrix(w0, w1, 0.5f, 2.0f, wmid));
    CHECK(approx(wmid[12], 5.0f));
    return true;
}

// Mirrored (negative-determinant) matrix round-trip and reflection-flip snap.
bool worldMirroredAndFlipSnap()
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
    return true;
}

// Camera world-space orbit interpolation and camera cut snapping.
bool cameraOrbitAndCuts()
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
    CHECK(recomp_motion_invert(vmid, cam_mid));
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
    return true;
}

// CPU-deformed vertex interpolation (positions + renormalized normals + jump guard).
bool verticesLerpAndWrapGuard()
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
    return true;
}

// End-to-end D3dFrameInterpolator: reordered draws, skinned bone matrices, lighting normals & CPU-deformed cloth.
bool frameReorderedSkinnedCloth()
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
    Expected e;
    CHECK(expectedAt(body0, body1, view0, view1, proj, 0.5f, e));
    for (int k = 0; k < 16; ++k) CHECK(approx(outA.transform[k], e.wvp[k], 1e-3f));
    return true;
}

// Xbox double-buffered main backbuffer flips target.color.data each frame (offscreen=false);
// draws and cameras MUST still match across alternating surface addresses.
bool frameFlippedBackbuffer()
{
    float view0[16], view1[16], proj[16], body0[16], body1[16];
    const float eye0[3] = {0.0f, 1.0f, -5.0f};
    const float eye1[3] = {0.0f, 1.0f, -4.0f};
    makeLookAtView(eye0, 0.0f, view0);
    makeLookAtView(eye1, 0.0f, view1);
    makePerspective(0.5f, 4.0f / 3.0f, 0.1f, 50.0f, proj);
    makeRotYTrans(0.0f, 0.0f, 0.0f, 0.0f, body0);
    makeRotYTrans(0.4f, 0.6f, 0.0f, 0.0f, body1);

    D3dCapturePacket db0, db1;
    auto m0 = make3dDraw(0u, body0, view0, proj, kTriangle, 3u, kTriangleIndices, 3u);
    m0.data.draw.target.offscreen = false;
    m0.data.draw.target.color.data = 0x01070000u;
    auto m1 = make3dDraw(0u, body1, view1, proj, kTriangle, 3u, kTriangleIndices, 3u);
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
    Expected e;
    CHECK(expectedAt(body0, body1, view0, view1, proj, 0.5f, e));
    for (int k = 0; k < 16; ++k) CHECK(approx(db_out.transform[k], e.wvp[k], 1e-3f));
    return true;
}

// Programmable vertex shader constant interpolation (all 3 boot shader patterns + cuts).
bool programConstants()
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
        d.interp_source.vertex_address = 0x55AA0001u;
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
        d.interp_source.vertex_address = 0x55AA0002u;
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
        d.interp_source.vertex_address = 0x55AA0003u;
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

    Expected e;
    CHECK(expectedAt(w0, w1, view0, view1, proj, 0.5f, e));

    RecompD3dPresenterDrawCommand outWater{}, outMirror{}, outProj{};
    pinterp.interpolateDraw(0u, pp1.command(0u).data.draw, 0.5f, outWater);
    CHECK(outWater.program != nullptr);
    float got_vp[16], got_w[16];
    loadT4(outWater.program->constants, 96u, got_vp);
    loadT4(outWater.program->constants, 100u, got_w);
    for (int k = 0; k < 16; ++k) CHECK(approx(got_vp[k], e.vp[k], 1e-3f));
    for (int k = 0; k < 16; ++k) CHECK(approx(got_w[k], e.world[k], 1e-3f));
    CHECK(approx(outWater.program->constants[113][2], -5.0f, 1e-3f));
    CHECK(approx(outWater.program->constants[113][3], 0.5f, 1e-3f));

    pinterp.interpolateDraw(1u, pp1.command(1u).data.draw, 0.5f, outMirror);
    CHECK(outMirror.program != nullptr);
    float got_wvp[16];
    loadT4(outMirror.program->constants, 96u, got_wvp);
    for (int k = 0; k < 16; ++k) CHECK(approx(got_wvp[k], e.wvp[k], 1e-3f));
    CHECK(approx(outMirror.program->constants[100][3], 0.4f, 1e-3f));

    pinterp.interpolateDraw(2u, pp1.command(2u).data.draw, 0.5f, outProj);
    CHECK(outProj.program != nullptr);
    loadT4(outProj.program->constants, 100u, got_vp);
    for (int k = 0; k < 16; ++k) CHECK(approx(got_vp[k], e.vp[k], 1e-3f));
    CHECK(approx(outProj.program->constants[96][3], e.world[12], 1e-3f));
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
    return true;
}

// 2D UI sprite interpolation, glyph-UV mismatch protection & post-process exclusion.
bool uiSprites()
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
    return true;
}

// Live runtime FPS override API.
bool liveFpsOverride()
{
    FpsOverride fps(120u);
    CHECK(recomp_interp_current().target_fps == 120u && recomp_interp_current().subframes == 2u);
    recomp_d3d_presenter_set_fps(180u);
    CHECK(recomp_interp_current().target_fps == 180u && recomp_interp_current().subframes == 3u);
    recomp_d3d_presenter_set_fps(240u);
    CHECK(recomp_interp_current().target_fps == 240u && recomp_interp_current().subframes == 4u);
    recomp_d3d_presenter_set_fps(60u);
    CHECK(recomp_interp_current().target_fps == 60u && recomp_interp_current().subframes == 1u);
    return true;
}

// Large (>1 KiB) CPU-deformed mesh: per-frame dynamic_vb propagation across pause & resume.
bool dynamicVbAcrossPause()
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
    const Scene scene;
    float w[16];
    identity4(w);

    auto makePkt = [&](const std::array<Vertex3D, 64> &v) {
        D3dCapturePacket p;
        p.add(make3dDraw(0xfeed1234ull, w, scene.view, scene.proj, v.data(), 64u, idx.data(), 66u));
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
    return true;
}

// Particle / rain flood (4,000 identical-key LINELIST draws): must stay O(N) and still interpolate camera.
bool rainFloodLines()
{
    const LineVertex lv0[2] = {{0.0f, 1.0f, 0.0f, 0xffffffffu}, {0.0f, 0.5f, 0.0f, 0xffffffffu}};
    const LineVertex lv1[2] = {{0.0f, 0.6f, 0.0f, 0xffffffffu}, {0.0f, 0.1f, 0.0f, 0xffffffffu}};
    const uint16_t lidx[2] = {0u, 1u};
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
        p.add(make3dDraw(0x70001u, fw, v, proj, kTriangle, 3u, kTriangleIndices, 3u));
        // An identical key for all 4,000 raindrops.
        const auto rain = makeLineDraw(0x99999999u, id, v, proj, lv, 2u, lidx, 2u);
        for (int r = 0; r < 4000; ++r) p.add(rain);
        p.seal();
        return p;
    };

    const auto rp0 = makeRainPacket(lv0, fw0, view0);
    const auto rp1 = makeRainPacket(lv1, fw1, view1);
    D3dFrameInterpolator rinterp;
    rinterp.commit(rp0);
    rinterp.prepare(rp1);
    RecompD3dPresenterDrawCommand outFighter{}, outRain{};
    CHECK(rinterp.tryInterpolateDraw(0u, rp1.command(0u).data.draw, 0.5f, outFighter));
    CHECK(rinterp.tryInterpolateDraw(2500u, rp1.command(2500u).data.draw, 0.5f, outRain));

    Expected e;
    CHECK(expectedAt(fw0, fw1, view0, view1, proj, 0.5f, e));
    for (int k = 0; k < 16; ++k) {
        CHECK(approx(outFighter.transform[k], e.wvp[k], 1e-3f));
        CHECK(approx(outRain.transform[k], e.vp[k], 1e-3f));
    }

    // Verify tryInterpolateDraw skips copying when a draw is ineligible/out-of-range.
    RecompD3dPresenterDrawCommand untouched{};
    untouched.fvf = 0xDEADBEEFu;
    CHECK(!rinterp.tryInterpolateDraw(99999u, rp1.command(0u).data.draw, 0.5f, untouched));
    CHECK(untouched.fvf == 0xDEADBEEFu);
    CHECK(rinterp.tryInterpolateDraw(2500u, rp1.command(2500u).data.draw, 0.5f, untouched));
    CHECK(untouched.fvf == 0x42u);
    return true;
}

// commit() reuses prepare()'s index and vertex hashes. A large static mesh must stay static (a
// wrong vertex hash would mark it dynamic and interpolate its first mutation), and small meshes
// and UI sprites must interpolate exactly as with freshly hashed history.
bool commitReusesPrepareHashes()
{
    struct UiVertex { float x, y, z, rhw; uint32_t color; float u, v; };
    const uint16_t quad_idx[6] = {0u, 1u, 2u, 0u, 2u, 3u};
    std::array<UiVertex, 4> ui[4];
    std::array<Vertex3D, 3> small[4];
    for (int f = 0; f < 4; ++f) {
        const float x = 100.0f + 10.0f * f, y = 50.0f + 5.0f * f;
        ui[f] = {{{x, y, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
            {x + 40.0f, y, 0.5f, 1.0f, 0xffffffffu, 0.25f, 0.0f},
            {x + 40.0f, y + 40.0f, 0.5f, 1.0f, 0xffffffffu, 0.25f, 0.25f},
            {x, y + 40.0f, 0.5f, 1.0f, 0xffffffffu, 0.0f, 0.25f}}};
        for (int k = 0; k < 3; ++k) {
            small[f][k] = kTriangle[k];
            small[f][k].y += 0.1f * f;
        }
    }
    std::array<Vertex3D, 64> big_still{}, big_moved{};
    std::array<uint16_t, 66> big_idx{};
    for (uint32_t k = 0u; k < 64u; ++k) {
        big_still[k] = {static_cast<float>(k), 0.0f, 0.0f, 0.0f, 0.0f, -1.0f, 0.0f, 0.0f};
        big_moved[k] = big_still[k];
        big_moved[k].y = 0.2f;
    }
    for (uint32_t k = 0u; k < 66u; ++k) big_idx[k] = static_cast<uint16_t>(k % 64u);
    const Scene scene;
    float w0[16];
    identity4(w0);
    auto frame = [&](int f, bool big_mutated) {
        D3dCapturePacket p;
        p.add(make3dDraw(0x5001u, w0, scene.view, scene.proj, small[f].data(), 3u, kTriangleIndices, 3u));
        p.add(make3dDraw(0x5002u, w0, scene.view, scene.proj, (big_mutated ? big_moved : big_still).data(), 64u,
            big_idx.data(), 66u));
        RecompD3dPresenterCommand cmd{};
        cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &d = cmd.data.draw;
        d.fvf = 0x144u;
        d.primitive_type = RECOMP_D3D_PT_TRIANGLELIST;
        d.vertex_count = 4u;
        d.index_count = 6u;
        d.triangle_count = 2u;
        d.vertex_stride = sizeof(UiVertex);
        d.vertex_bytes = ui[f].data();
        d.index_bytes = quad_idx;
        d.has_texture = true;
        d.texture.data = 0x8000u;
        p.add(cmd);
        p.seal();
        return p;
    };
    const auto k0 = frame(0, false), k1 = frame(1, false), k2 = frame(2, false), k3 = frame(3, true);

    D3dFrameInterpolator reused, fresh;
    reused.commit(k0);
    reused.prepare(k1);
    reused.commit(k1);
    reused.prepare(k2);
    reused.commit(k2);
    reused.prepare(k3);
    fresh.commit(k1);  // commit() without prepare() hashes every draw itself
    fresh.commit(k2);
    fresh.prepare(k3);
    for (size_t i = 0u; i < k3.count(); ++i) {
        const auto &curr = k3.command(i).data.draw;
        RecompD3dPresenterDrawCommand a{}, b{};
        reused.interpolateDraw(i, curr, 0.5f, a);
        fresh.interpolateDraw(i, curr, 0.5f, b);
        const size_t vb_len = static_cast<size_t>(curr.vertex_count) * curr.vertex_stride;
        CHECK(std::memcmp(a.transform, b.transform, sizeof a.transform) == 0);
        CHECK(std::memcmp(a.vertex_bytes, b.vertex_bytes, vb_len) == 0);
        CHECK((a.vertex_bytes == curr.vertex_bytes) == (i == 1u));
    }
    return true;
}

// Consecutive draws sharing world[0] reuse the cached world * vp product, and the submit copy
// leaves only interp_view/interp_world out: each output matches a fresh interpolator's for that
// draw alone, byte for byte.
bool transformCacheAndSubmitCopy()
{
    float view0[16], view1[16], proj[16], id[16], moved0[16], moved1[16], bone0[16], bone1[16];
    const float eye0[3] = {0.0f, 1.0f, -5.0f};
    const float eye1[3] = {0.3f, 1.0f, -4.5f};
    makeLookAtView(eye0, 0.0f, view0);
    makeLookAtView(eye1, 0.1f, view1);
    makePerspective(0.5f, 4.0f / 3.0f, 0.1f, 50.0f, proj);
    identity4(id);
    makeRotYTrans(0.0f, 1.0f, 0.0f, 0.0f, moved0);
    makeRotYTrans(0.3f, 1.4f, 0.0f, 0.0f, moved1);
    makeRotYTrans(0.0f, 0.0f, 1.0f, 0.0f, bone0);
    makeRotYTrans(0.2f, 0.4f, 1.0f, 0.0f, bone1);
    // Rain (identity) x3, a moved world, rain x2, then a skinned draw whose world[0] is identity.
    const float *worlds0[] = {id, id, id, moved0, id, id, id};
    const float *worlds1[] = {id, id, id, moved1, id, id, id};
    constexpr size_t kDraws = sizeof worlds0 / sizeof worlds0[0];
    D3dCapturePacket c0, c1;
    for (size_t i = 0u; i < kDraws; ++i) {
        auto d0 = make3dDraw(0x7000ull + i, worlds0[i], view0, proj, kTriangle, 3u, kTriangleIndices, 3u);
        auto d1 = make3dDraw(0x7000ull + i, worlds1[i], view1, proj, kTriangle, 3u, kTriangleIndices, 3u);
        if (i + 1u == kDraws) {
            for (auto *d : {&d0.data.draw, &d1.data.draw}) {
                d->blend_weight_count = 1u;
                d->directional.enabled = true;
                d->directional.view[3] = 16.0f;
            }
            std::memcpy(d0.data.draw.interp_world[1], bone0, 64u);
            std::memcpy(d1.data.draw.interp_world[1], bone1, 64u);
        }
        CHECK(c0.add(d0) == RECOMP_D3D_PRESENTER_OK);
        CHECK(c1.add(d1) == RECOMP_D3D_PRESENTER_OK);
    }
    c0.seal();
    c1.seal();
    const float zero[64] = {};
    D3dFrameInterpolator chained;
    chained.commit(c0);
    for (float alpha : {0.25f, 0.5f, 0.75f}) {
        chained.prepare(c1);
        for (size_t i = 0u; i < kDraws; ++i) {
            const auto &curr = c1.command(i).data.draw;
            RecompD3dPresenterDrawCommand got{}, want{};
            CHECK(chained.tryInterpolateDraw(i, curr, alpha, got));
            D3dFrameInterpolator fresh;
            fresh.commit(c0);
            fresh.prepare(c1);
            CHECK(fresh.tryInterpolateDraw(i, curr, alpha, want));
            CHECK(std::memcmp(&got, &want, sizeof got) == 0);
            // Only the interp slices are left out of the copy.
            CHECK(std::memcmp(curr.interp_view, zero, 64u) != 0);
            CHECK(std::memcmp(got.interp_view, zero, 64u) == 0 && std::memcmp(got.interp_world[0], zero, 64u) == 0);
        }
    }
    // The submit copy equals the full copy outside interp_view/interp_world.
    RecompD3dPresenterDrawCommand full{}, submit{};
    const auto &skinned = c1.command(kDraws - 1u).data.draw;
    recompD3dCopyDrawCommand(full, skinned);
    recompD3dCopyDrawCommandForSubmit(submit, skinned);
    CHECK(std::memcmp(&full, &submit, offsetof(RecompD3dPresenterDrawCommand, interp_view)) == 0);
    CHECK(std::memcmp(full.interp_world[1], bone1, 64u) == 0);
    CHECK(std::memcmp(submit.interp_view, zero, sizeof submit.interp_view) == 0);
    CHECK(std::memcmp(submit.interp_world, zero, sizeof submit.interp_world) == 0);
    return true;
}

// A line batch (D3dCapturePacket::setLineBatchMin) interpolates exactly like its lines: runs
// longer than kMaxBucketMatch take the fallback camera, picked by per-line index count, and
// shorter runs stay unbatched.
bool lineBatchInterpolatesLikeLines()
{
    constexpr uint32_t kMin = D3dFrameInterpolator::kMaxBucketMatch + 1u;
    const LineVertex lv0[2] = {{0.0f, 1.0f, 0.0f, 0xffffffffu}, {0.0f, 0.5f, 0.0f, 0xffffffffu}};
    const LineVertex lv1[2] = {{0.1f, 0.6f, 0.0f, 0xffffffffu}, {0.1f, 0.1f, 0.0f, 0xffffffffu}};
    const uint16_t lidx[2] = {0u, 1u};
    float id[16], proj[16], fview[2][16], rview[2][16], rworld[2][16];
    identity4(id);
    makePerspective(kPi * 0.3f, 4.0f / 3.0f, 0.1f, 100.0f, proj);
    const float feye[2][3] = {{0.0f, 1.0f, -5.0f}, {0.4f, 1.0f, -5.0f}};
    const float reye[2][3] = {{0.0f, 2.0f, -6.0f}, {-0.3f, 2.0f, -6.0f}};
    for (int f = 0; f < 2; ++f) {
        makeLookAtView(feye[f], 0.0f, fview[f]);
        makeLookAtView(reye[f], 0.1f * f, rview[f]);
        makeRotYTrans(0.0f, 0.2f * f, 0.0f, 0.0f, rworld[f]);
    }
    // The fighter's 3 indices outrank a line's 2 for the viewport's fallback camera.
    auto makePacket = [&](int f, unsigned lines, bool batch, const LineVertex *lv) {
        D3dCapturePacket p;
        p.setLineBatchMin(batch ? kMin : 0u);
        p.add(make3dDraw(0x70002u, id, fview[f], proj, kTriangle, 3u, kTriangleIndices, 3u));
        for (unsigned r = 0u; r < lines; ++r) {
            p.add(makeLineDraw(0x99999998u, r < lines / 2u ? id : rworld[f], rview[f], proj, lv, 2u, lidx, 2u));
        }
        p.seal();
        return p;
    };
    const auto shorter = makePacket(0, 2u * (kMin - 1u), true, lv0);
    CHECK(shorter.count() == 2u * kMin - 1u);
    for (unsigned lines : {80u, 2u * kMin}) {
        const auto plain0 = makePacket(0, lines, false, lv0), plain1 = makePacket(1, lines, false, lv1);
        const auto batch0 = makePacket(0, lines, true, lv0), batch1 = makePacket(1, lines, true, lv1);
        CHECK(batch1.count() == 3u && batch1.mergedDraws(1u) == lines / 2u && batch1.mergedDraws(2u) == lines / 2u);
        D3dFrameInterpolator plain, batched;
        plain.commit(plain0);
        batched.commit(batch0);
        plain.prepare(plain1);
        batched.prepare(batch1);
        for (float alpha : {0.25f, 0.5f}) {
            for (size_t b = 1u; b < 3u; ++b) {
                const size_t line = 1u + (b - 1u) * (lines / 2u) + (lines / 2u - 1u);
                RecompD3dPresenterDrawCommand want{}, got{};
                CHECK(plain.tryInterpolateDraw(line, plain1.command(line).data.draw, alpha, want));
                CHECK(batched.tryInterpolateDraw(b, batch1.command(b).data.draw, alpha, got));
                CHECK(std::memcmp(want.transform, got.transform, 3u * sizeof want.transform) == 0);
                CHECK(std::memcmp(want.transform, plain1.command(line).data.draw.transform, 64u) != 0);
                CHECK(want.vertex_bytes == plain1.command(line).data.draw.vertex_bytes);
                CHECK(got.vertex_bytes == batch1.command(b).data.draw.vertex_bytes);
            }
        }
    }
    return true;
}

// Miyama's background canopies: one mesh drawn several times at one pivot, differing only in
// rotation. Permuting p1's emission order guarantees FIFO alone cannot pass; each instance must
// match its own rotation rather than swapping with a sibling.
bool sharedPivotInstancesMatchByRotation()
{
    const Scene s;
    constexpr int kInstances = 7;
    float worlds[kInstances][16];
    for (int k = 0; k < kInstances; ++k) makeRotYTrans(kPi * 2.0f * k / kInstances, -1.77f, 1.0f, 6.0f, worlds[k]);
    const int p1_order[kInstances] = {3, 6, 1, 4, 0, 5, 2};
    D3dCapturePacket p0, p1;
    for (int k = 0; k < kInstances; ++k) {
        CHECK(p0.add(make3dDraw(0x7007ull, worlds[k], s.view, s.proj, kTriangle, 3u, kTriangleIndices, 3u)) ==
            RECOMP_D3D_PRESENTER_OK);
        CHECK(p1.add(make3dDraw(0x7007ull, worlds[p1_order[k]], s.view, s.proj, kTriangle, 3u, kTriangleIndices, 3u)) ==
            RECOMP_D3D_PRESENTER_OK);
    }
    p0.seal();
    p1.seal();
    CHECK(p1.count() == static_cast<size_t>(kInstances));
    D3dFrameInterpolator interp;
    interp.commit(p0);
    interp.prepare(p1);
    for (size_t k = 0u; k < p1.count(); ++k) {
        RecompD3dPresenterDrawCommand out{};
        interp.interpolateDraw(k, p1.command(k).data.draw, 0.5f, out);
        for (int j = 0; j < 16; ++j) CHECK(approx(out.transform[j], p1.command(k).data.draw.transform[j], 1e-4f));
    }
    return true;
}

// Growing past 32 current draws for a key must still match the up-to-32 previous instances.
bool bucketExceeds32CurrDrawsStillMatches()
{
    const Scene s;
    constexpr int kPrev = 32;
    constexpr int kCurr = 35;
    D3dCapturePacket p0, p1;
    for (int k = 0; k < kPrev; ++k) {
        float w[16];
        makeRotYTrans(0.0f, static_cast<float>(k) * 5.0f, 0.0f, 6.0f, w);
        CHECK(p0.add(make3dDraw(0x7008ull, w, s.view, s.proj, kTriangle, 3u, kTriangleIndices, 3u)) ==
            RECOMP_D3D_PRESENTER_OK);
    }
    for (int k = 0; k < kCurr; ++k) {
        float w[16];
        makeRotYTrans(0.0f, static_cast<float>(k) * 5.0f + 0.4f, 0.0f, 6.0f, w);
        CHECK(p1.add(make3dDraw(0x7008ull, w, s.view, s.proj, kTriangle, 3u, kTriangleIndices, 3u)) ==
            RECOMP_D3D_PRESENTER_OK);
    }
    p0.seal();
    p1.seal();
    D3dFrameInterpolator interp;
    interp.commit(p0);
    interp.prepare(p1);
    for (int k = 0; k < kPrev; ++k) {
        RecompD3dPresenterDrawCommand out{};
        CHECK(interp.tryInterpolateDraw(static_cast<size_t>(k), p1.command(static_cast<size_t>(k)).data.draw, 0.5f, out));
        float want_world[16], want_vp[16], want_wvp[16];
        makeRotYTrans(0.0f, static_cast<float>(k) * 5.0f + 0.2f, 0.0f, 6.0f, want_world);
        recomp_interp_mul4(s.view, s.proj, want_vp);
        recomp_interp_mul4(want_world, want_vp, want_wvp);
        for (int j = 0; j < 16; ++j) CHECK(approx(out.transform[j], want_wvp[j], 1e-3f));
    }
    return true;
}

// Minimum-cost bipartite assignment beats greedy edge selection: greedy commits (prev1=1.0 -> curr0=0.9)
// at cost 0.01 and forces (prev0=0.0 -> curr1=1.8) at cost 3.24 (total 3.25), whereas optimal assignment
// pairs (prev0 -> curr0) and (prev1 -> curr1) at total cost 0.81 + 0.64 = 1.45.
bool bucketUsesMinimumCostAssignment()
{
    const Scene s;
    float wp0[16], wp1[16], wc0[16], wc1[16];
    makeRotYTrans(0.0f, 0.0f, 0.0f, 6.0f, wp0);
    makeRotYTrans(0.0f, 1.0f, 0.0f, 6.0f, wp1);
    makeRotYTrans(0.0f, 0.9f, 0.0f, 6.0f, wc0);
    makeRotYTrans(0.0f, 1.8f, 0.0f, 6.0f, wc1);
    D3dCapturePacket p0, p1;
    CHECK(p0.add(make3dDraw(0x7009ull, wp0, s.view, s.proj, kTriangle, 3u, kTriangleIndices, 3u)) == RECOMP_D3D_PRESENTER_OK);
    CHECK(p0.add(make3dDraw(0x7009ull, wp1, s.view, s.proj, kTriangle, 3u, kTriangleIndices, 3u)) == RECOMP_D3D_PRESENTER_OK);
    CHECK(p1.add(make3dDraw(0x7009ull, wc0, s.view, s.proj, kTriangle, 3u, kTriangleIndices, 3u)) == RECOMP_D3D_PRESENTER_OK);
    CHECK(p1.add(make3dDraw(0x7009ull, wc1, s.view, s.proj, kTriangle, 3u, kTriangleIndices, 3u)) == RECOMP_D3D_PRESENTER_OK);
    p0.seal();
    p1.seal();
    D3dFrameInterpolator interp;
    interp.commit(p0);
    interp.prepare(p1);
    const float expected_x[2] = {0.45f, 1.40f};
    float want_vp[16];
    recomp_interp_mul4(s.view, s.proj, want_vp);
    for (size_t k = 0u; k < 2u; ++k) {
        RecompD3dPresenterDrawCommand out{};
        CHECK(interp.tryInterpolateDraw(k, p1.command(k).data.draw, 0.5f, out));
        float want_world[16], want_wvp[16];
        makeRotYTrans(0.0f, expected_x[k], 0.0f, 6.0f, want_world);
        recomp_interp_mul4(want_world, want_vp, want_wvp);
        for (int j = 0; j < 16; ++j) CHECK(approx(out.transform[j], want_wvp[j], 1e-3f));
    }
    return true;
}

} // namespace

int main(int argc, char **argv)
{
    static const TestCase tests[] = {
        {"settings_parse_fps", settingsParseFps},
        {"world_slerp_keeps_unit_scale", worldSlerpKeepsUnitScale},
        {"world_teleport_snaps", worldTeleportSnaps},
        {"world_mirrored_and_flip_snap", worldMirroredAndFlipSnap},
        {"camera_orbit_and_cuts", cameraOrbitAndCuts},
        {"vertices_lerp_and_wrap_guard", verticesLerpAndWrapGuard},
        {"frame_reordered_skinned_cloth", frameReorderedSkinnedCloth},
        {"frame_flipped_backbuffer", frameFlippedBackbuffer},
        {"program_constants", programConstants},
        {"ui_sprites", uiSprites},
        {"live_fps_override", liveFpsOverride},
        {"dynamic_vb_across_pause", dynamicVbAcrossPause},
        {"rain_flood_lines", rainFloodLines},
        {"commit_reuses_prepare_hashes", commitReusesPrepareHashes},
        {"transform_cache_and_submit_copy", transformCacheAndSubmitCopy},
        {"line_batch_interpolates_like_lines", lineBatchInterpolatesLikeLines},
        {"shared_pivot_instances_match_by_rotation", sharedPivotInstancesMatchByRotation},
        {"bucket_exceeds_32_curr_draws_still_matches", bucketExceeds32CurrDrawsStillMatches},
        {"bucket_uses_minimum_cost_assignment", bucketUsesMinimumCostAssignment},
    };
    return runTests("d3d frame interpolation", tests, argc, argv);
}
