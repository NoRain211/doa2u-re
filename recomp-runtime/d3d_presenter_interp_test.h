// SPDX-License-Identifier: GPL-3.0-or-later
/* GPU presenter test for Phase 1 (rigid transform interpolation), Phase 2
   (CPU-deformed vertex buffer interpolation), Phase 3 (programmable vertex
   shader constants + 2D UI quad sliding), visibility-query gating, and Phase 4
   live recomp_d3d_presenter_set_fps switching, and on SDL_GPU only the replay
   cache. Included by d3d_presenter_thread_test.cpp so both Direct3D 11 and
   SDL_GPU (Vulkan / Direct3D 12 / Metal) run it. */

static bool testNativeInterpolation()
{
    char folder[MAX_PATH], base[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "int", 0, base)) return false;
    struct EnvGuard {
        const char *base_path;
        explicit EnvGuard(const char *p) : base_path(p)
        {
            recomp_d3d_presenter_set_fps(0u);
            _putenv_s("RECOMP_D3D_FPS", "120");
            _putenv_s("RECOMP_D3D_FRAME_DUMP", p);
            _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "1");
            _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "10");
        }
        ~EnvGuard()
        {
            recomp_d3d_presenter_set_fps(0u);
            _putenv_s("RECOMP_D3D_FPS", "");
            _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
            _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "");
            _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "");
            DeleteFileA(base_path);
            for (unsigned i = 0u; i < 12u; ++i) {
                char file[1024];
                std::snprintf(file, sizeof file, "%s.%03u.bmp", base_path, i);
                DeleteFileA(file);
            }
        }
    } guard(base);

    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create interp", recomp_d3d_presenter_create(&config, &presenter))) return false;
    recomp_d3d_presenter_set_immediate_present(true);

    struct Vertex { float x, y, z; uint32_t color; };
    struct UiVertex { float x, y, z, rhw; uint32_t color; };
    const uint16_t indices[] = {0u, 1u, 2u, 3u};
    const uint32_t white_texel = 0xffffffffu;

    auto submitFrame = [&](uint32_t swap, float world_tx, float vert_offset_x,
                           float prog_tx, float ui_x) -> bool {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        if (!expect("interp clear", recomp_d3d_presenter_submit(presenter, &clear))) return false;

        RecompD3dPresenterCommand vis_begin{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN};
        if (!expect("interp vis begin", recomp_d3d_presenter_submit(presenter, &vis_begin))) return false;

        // 1. Top band (y = 20..80, NDC y = +0.35..+0.85): Fixed-function 3D draw (Phase 1 + 2).
        const Vertex verts[] = {
            {-0.15f + vert_offset_x,  0.85f, 0.5f, 0xffffffffu},
            { 0.15f + vert_offset_x,  0.85f, 0.5f, 0xffffffffu},
            {-0.15f + vert_offset_x,  0.35f, 0.5f, 0xffffffffu},
            { 0.15f + vert_offset_x,  0.35f, 0.5f, 0xffffffffu},
        };
        RecompD3dPresenterCommand draw_cmd{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = draw_cmd.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4u;
        draw.triangle_count = 2u;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x042u; // XYZ | DIFFUSE
        draw.vertex_bytes = verts;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15u;
        draw.has_transform = true;
        draw.has_interp_transforms = true;
        draw.interp_source.vertex_address = 0x77771234u;
        draw.viewport[2] = 320.0f;
        draw.viewport[3] = 240.0f;
        draw.viewport[5] = 1.0f;
        for (unsigned j = 0u; j < 16u; j += 5u) {
            draw.projection[j] = draw.interp_view[j] = draw.view_projection[j] =
                draw.interp_world[0][j] = draw.transform[j] = 1.0f;
        }
        draw.interp_world[0][12] = world_tx;
        draw.transform[12] = world_tx;
        if (!expect("interp draw", recomp_d3d_presenter_submit(presenter, &draw_cmd))) return false;

        // 2. Middle band (y = 96..144, NDC y = -0.20..+0.20): Programmable vertex shader (Phase 3a, DP4 WVP vc[96..99]).
        struct ProgVertex { float x, y, z; uint32_t color; float u, v; };
        const ProgVertex pverts[] = {
            {-0.15f,  0.20f, 0.5f, 0xff00ff00u, 0.0f, 0.0f},
            { 0.15f,  0.20f, 0.5f, 0xff00ff00u, 1.0f, 0.0f},
            {-0.15f, -0.20f, 0.5f, 0xff00ff00u, 0.0f, 1.0f},
            { 0.15f, -0.20f, 0.5f, 0xff00ff00u, 1.0f, 1.0f},
        };
        RecompD3dPresenterCommand prog_cmd{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &pdraw = prog_cmd.data.draw;
        pdraw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        pdraw.index_count = pdraw.vertex_count = 4u;
        pdraw.triangle_count = 2u;
        pdraw.vertex_stride = sizeof(ProgVertex);
        pdraw.fvf = 0x142u; // XYZ | DIFFUSE | TEX1
        pdraw.vertex_bytes = pverts;
        pdraw.index_bytes = indices;
        pdraw.blend.color_write_mask = 15u;
        pdraw.has_texture = true;
        pdraw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
        pdraw.texture.bits_per_pixel = 32u;
        pdraw.texture.width = pdraw.texture.height = pdraw.texture.mip_levels = 1u;
        pdraw.texture.data = 0x12340u;
        pdraw.texture_bytes = &white_texel;
        pdraw.texture_byte_count = sizeof white_texel;
        pdraw.address_u = pdraw.address_v = 3u;
        pdraw.has_interp_transforms = true;
        pdraw.interp_source.vertex_address = 0x77775678u;
        pdraw.viewport[2] = 320.0f;
        pdraw.viewport[3] = 240.0f;
        pdraw.viewport[5] = 1.0f;
        for (unsigned j = 0u; j < 16u; j += 5u) {
            pdraw.projection[j] = pdraw.interp_view[j] = pdraw.interp_world[0][j] = 1.0f;
        }
        RecompD3dVertexProgram vprog{};
        pdraw.program_count = 6u;
        pdraw.program = &vprog;
        for (unsigned k = 0u; k < 4u; ++k) {
            vprog.tokens[k][1] = (7u << 21u) | ((96u + k) << 13u) | 0x1bu;
            vprog.tokens[k][2] = (2u << 26u) | (0x1bu << 17u) | (3u << 11u);
            vprog.tokens[k][3] = ((8u >> k) << 12u) | 2048u;
        }
        // oD0 = v3, oT0 = v9 (end bit).
        vprog.tokens[4][1] = (1u << 21u) | (3u << 9u) | 0x1bu;
        vprog.tokens[4][2] = (2u << 26u);
        vprog.tokens[4][3] = (15u << 12u) | (3u << 3u) | 2048u;
        vprog.tokens[5][1] = (1u << 21u) | (9u << 9u) | 0x1bu;
        vprog.tokens[5][2] = (2u << 26u);
        vprog.tokens[5][3] = (15u << 12u) | (9u << 3u) | 2048u | 1u;
        // Identity viewport scale c58=(1,1,1,0) so oPos stays in NDC; c96..99 = transposed WVP.
        vprog.constants[58][0] = vprog.constants[58][1] = vprog.constants[58][2] = 1.0f;
        vprog.constants[96][0] = 1.0f;
        vprog.constants[96][3] = prog_tx;
        vprog.constants[97][1] = 1.0f;
        vprog.constants[98][2] = 1.0f;
        vprog.constants[99][3] = 1.0f;
        if (!expect("interp program draw", recomp_d3d_presenter_submit(presenter, &prog_cmd))) return false;

        RecompD3dPresenterCommand vis_end{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END};
        vis_end.data.visibility_index = 1u;
        if (!expect("interp vis end", recomp_d3d_presenter_submit(presenter, &vis_end))) return false;

        // Mid-frame kick (KickPushBuffer) must stay buffered until PRESENT when interpolating.
        if (!expect("interp mid-frame kick", recomp_d3d_presenter_flush(presenter, false))) return false;

        // 3. Bottom band (y = 175..215): Pretransformed 2D UI quad (Phase 3b).
        const UiVertex uiverts[] = {
            {ui_x - 24.0f, 175.0f, 0.5f, 1.0f, 0xff0000ffu},
            {ui_x + 24.0f, 175.0f, 0.5f, 1.0f, 0xff0000ffu},
            {ui_x - 24.0f, 215.0f, 0.5f, 1.0f, 0xff0000ffu},
            {ui_x + 24.0f, 215.0f, 0.5f, 1.0f, 0xff0000ffu},
        };
        RecompD3dPresenterCommand ui_cmd{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &udraw = ui_cmd.data.draw;
        udraw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        udraw.index_count = udraw.vertex_count = 4u;
        udraw.triangle_count = 2u;
        udraw.vertex_stride = sizeof(UiVertex);
        udraw.fvf = 0x044u; // XYZRHW | DIFFUSE
        udraw.vertex_bytes = uiverts;
        udraw.index_bytes = indices;
        udraw.blend.color_write_mask = 15u;
        udraw.viewport[2] = 320.0f;
        udraw.viewport[3] = 240.0f;
        udraw.viewport[5] = 1.0f;
        if (!expect("interp ui draw", recomp_d3d_presenter_submit(presenter, &ui_cmd))) return false;

        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u, swap};
        return expect("interp present", recomp_d3d_presenter_submit(presenter, &present));
    };

    bool passed = true;
    // Frame 1 (1 present: dump 0): all three bands at left (x = 80).
    passed &= submitFrame(1u, -0.5f, 0.0f, -0.5f, 80.0f);
    // Frame 2 (2 presents: dump 1 @ alpha=0.5 -> center x = 160; dump 2 @ alpha=1.0 -> right x = 240).
    // Note: UI moves 80 -> 200 (delta = 120 px <= 160 px threshold -> midpoint = 140).
    passed &= submitFrame(2u,  0.5f, 0.0f,  0.5f, 200.0f);
    // Frame 3 (Phase 2 CPU vertex shift on top band; program & UI move back left).
    // dump 3 @ alpha=0.5 -> top=160, mid=160, ui=140; dump 4 @ alpha=1.0 -> top=80, mid=80, ui=80.
    passed &= submitFrame(3u,  0.5f, -1.0f, -0.5f, 80.0f);
    // Phase 4: live toggle to 60 fps (off) -> Frame 4 must emit ONLY 1 present (dump 5, no dump 6!).
    passed &= expect("interp flush before toggle", recomp_d3d_presenter_flush(presenter, true));
    recomp_d3d_presenter_set_fps(60u);
    passed &= submitFrame(4u, -0.5f, 0.0f, 0.5f, 200.0f);
    passed &= expect("interp flush", recomp_d3d_presenter_flush(presenter, true));

    bool vis_complete = false;
    uint32_t vis_pixels = 0u;
    passed &= expect("interp vis result",
        recomp_d3d_presenter_visibility_result(presenter, 1u, &vis_complete, &vis_pixels));
    if (!vis_complete || vis_pixels == 0u) {
        std::fprintf(stderr, "FAIL interp visibility complete=%d pixels=%u\n",
            vis_complete ? 1 : 0, vis_pixels);
        passed = false;
    }

    recomp_d3d_presenter_set_immediate_present(false);
    passed &= destroy(presenter);

    auto readPixel = [](FILE *file, unsigned x, unsigned y, unsigned char bgr[3]) -> bool {
        std::fseek(file, 54L + static_cast<long>(239u - y) * 960L + static_cast<long>(x) * 3L, SEEK_SET);
        return std::fread(bgr, 1u, 3u, file) == 3u;
    };

    // Expected bright X positions across dumps 0..5 for top (3D fixed), mid (vertex program), bottom (2D UI).
    const unsigned exp_top[6] = {80u, 160u, 240u, 160u,  80u,  80u};
    const unsigned exp_mid[6] = {80u, 160u, 240u, 160u,  80u, 240u};
    const unsigned exp_ui[6]  = {80u, 140u, 200u, 140u,  80u, 200u};
    const unsigned cols_3d[3] = {80u, 160u, 240u};
    const unsigned cols_ui[3] = {80u, 140u, 200u};

    for (unsigned d = 0u; d < 6u && passed; ++d) {
        char path[1024];
        std::snprintf(path, sizeof path, "%s.%03u.bmp", base, d);
        FILE *file = std::fopen(path, "rb");
        if (file == nullptr) {
            std::fprintf(stderr, "FAIL interp missing dump %u (%s)\n", d, path);
            passed = false;
            break;
        }
        // Top band (y = 48): white fixed-function 3D quad.
        for (unsigned sx : cols_3d) {
            unsigned char bgr[3]{};
            passed &= readPixel(file, sx, 48u, bgr);
            const bool want = sx == exp_top[d];
            const bool hit = bgr[0] > 200u && bgr[1] > 200u && bgr[2] > 200u;
            const bool dark = bgr[0] < 20u && bgr[1] < 20u && bgr[2] < 20u;
            if (want ? !hit : !dark) {
                std::fprintf(stderr, "FAIL interp top dump=%u x=%u bgr=%u,%u,%u want=%d\n",
                    d, sx, bgr[0], bgr[1], bgr[2], want ? 1 : 0);
                passed = false;
            }
        }
        // Middle band (y = 120): green programmable vertex shader quad.
        for (unsigned sx : cols_3d) {
            unsigned char bgr[3]{};
            passed &= readPixel(file, sx, 120u, bgr);
            const bool want = sx == exp_mid[d];
            const bool hit = bgr[1] > 200u && bgr[0] < 20u && bgr[2] < 20u;
            const bool dark = bgr[0] < 20u && bgr[1] < 20u && bgr[2] < 20u;
            if (want ? !hit : !dark) {
                std::fprintf(stderr, "FAIL interp program dump=%u x=%u bgr=%u,%u,%u want=%d\n",
                    d, sx, bgr[0], bgr[1], bgr[2], want ? 1 : 0);
                passed = false;
            }
        }
        // Bottom band (y = 195): blue 2D UI quad (BGR = {255, 0, 0} for ARGB 0xff0000ff).
        for (unsigned sx : cols_ui) {
            unsigned char bgr[3]{};
            passed &= readPixel(file, sx, 195u, bgr);
            const bool want = sx == exp_ui[d];
            const bool hit = bgr[0] > 200u && bgr[1] < 20u && bgr[2] < 20u;
            const bool dark = bgr[0] < 20u && bgr[1] < 20u && bgr[2] < 20u;
            if (want ? !hit : !dark) {
                std::fprintf(stderr, "FAIL interp ui dump=%u x=%u bgr=%u,%u,%u want=%d\n",
                    d, sx, bgr[0], bgr[1], bgr[2], want ? 1 : 0);
                passed = false;
            }
        }
        std::fclose(file);
    }
    // Verify live toggle to 60 fps did NOT produce dump 6.
    char extra[1024];
    std::snprintf(extra, sizeof extra, "%s.006.bmp", base);
    if (FILE *unexpected = std::fopen(extra, "rb")) {
        std::fclose(unexpected);
        std::fprintf(stderr, "FAIL interp live toggle to 60 fps still emitted extra subframe dump 6\n");
        passed = false;
    }

    if (passed) std::puts("PASS native 120 fps interpolation (3D, vertices, vertex programs, 2D UI, visibility & live toggle)");
    return passed;
}

#ifndef RECOMP_TEST_D3D11
#include "d3d_presenter_sdl_gpu_test.h"

/* Interpolation replay reuse (d3d_backend_replay_draw): the same 240 fps
   frames drawn with RECOMP_D3D_REPLAY_CACHE on and off, and with
   RECOMP_D3D_BATCH_LINES off, must dump identical pictures. They hold large
   static meshes (packet geometry, uploaded once a packet), a CPU-deformed mesh
   (interpolated vertices, uploaded every pass), merging HUD quads, a render
   target sampled on the main target, a texture released mid-packet, linear
   BGRA rewritten in place, a live MSAA and occlusion change and, on the last
   frame, 48 MB of fans that grow the vertex ring while packet draws are queued
   and a 16 MB list too large for packet geometry. Runs of
   consecutive draws in one state (rain: widened lines, merging quads, lit
   meshes, textured quads) take the previous draw's state and constants, with
   single matrix, light, blend, scissor or texel changes between them.
   SDL_GPU only: Direct3D 11 has no replay cache, and its line geometry shader
   can hit a 2s driver TDR stall after MSAA+AO devices in the same process. */
static bool testReplayCache()
{
    char folder[MAX_PATH], bases[3][MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "rpc", 0, bases[0]) ||
        !GetTempFileNameA(folder, "rpo", 0, bases[1]) || !GetTempFileNameA(folder, "rpl", 0, bases[2])) return false;
    constexpr unsigned kFrames = 4u, kDumps = 1u + 4u * (kFrames - 1u);
    struct EnvGuard {
        char (&bases)[3][MAX_PATH];
        explicit EnvGuard(char (&b)[3][MAX_PATH]) : bases(b)
        {
            recomp_d3d_presenter_set_fps(0u);
            _putenv_s("RECOMP_D3D_FPS", "240");
            _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "1");
            _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", std::to_string(kDumps).c_str());
        }
        ~EnvGuard()
        {
            for (const char *name : {"RECOMP_D3D_REPLAY_CACHE", "RECOMP_D3D_BATCH_LINES", "RECOMP_D3D_FPS",
                     "RECOMP_D3D_FRAME_DUMP", "RECOMP_D3D_FRAME_DUMP_AT", "RECOMP_D3D_FRAME_DUMP_COUNT"}) {
                _putenv_s(name, "");
            }
            recomp_d3d_presenter_set_fps(0u);
            for (const char *base : bases) {
                DeleteFileA(base);
                for (unsigned i = 0u; i < kDumps; ++i) {
                    char file[1024];
                    std::snprintf(file, sizeof file, "%s.%03u.bmp", base, i);
                    DeleteFileA(file);
                }
            }
        }
    } guard(bases);
    const auto printCounts = [](FILE *out, const char *label, const uint64_t (&counts)[5]) {
        std::fprintf(out, "%s state %llu, packet geometry %llu, geometry overflows %llu, consecutive state %llu,"
            " constants %llu\n", label, static_cast<unsigned long long>(counts[0]),
            static_cast<unsigned long long>(counts[1]), static_cast<unsigned long long>(counts[2]),
            static_cast<unsigned long long>(counts[3]), static_cast<unsigned long long>(counts[4]));
    };

    struct Vertex { float x, y, z; uint32_t color; };
    struct UiVertex { float x, y, z, rhw; uint32_t color; };
    struct TexturedVertex { float x, y, z, rhw; uint32_t color; float u, v; };
    struct FanVertex { float x, y, z; uint32_t color; uint8_t pad[240]; };
    // 65535 vertices of 256 bytes: three fans upload 48 MB, though each draws one triangle.
    std::vector<FanVertex> fan(65535u);
    fan[0] = {0.6f, 0.9f, 0.5f, 0xffff00ffu, {}};
    fan[1] = {0.9f, 0.9f, 0.5f, 0xffff00ffu, {}};
    fan[2] = {0.6f, 0.6f, 0.5f, 0xffff00ffu, {}};
    const uint16_t fan_indices[] = {0u, 1u, 2u};
    const uint16_t quad_indices[] = {0u, 1u, 2u, 3u};
    // Six quads in a row: 24 vertices (384 bytes) and 36 indices, above the ring reuse threshold.
    uint16_t row_indices[36];
    for (uint16_t q = 0u; q < 6u; ++q) {
        const uint16_t at[6] = {0u, 1u, 2u, 2u, 1u, 3u};
        for (unsigned k = 0u; k < 6u; ++k) row_indices[q * 6u + k] = static_cast<uint16_t>(q * 4u + at[k]);
    }
    const auto row = [](float y0, uint32_t color, float shift, Vertex (&out)[24]) {
        for (unsigned q = 0u; q < 6u; ++q) {
            const float x = -0.3f + 0.1f * q + shift;
            out[q * 4u + 0u] = {x, y0 + 0.3f, 0.5f, color};
            out[q * 4u + 1u] = {x + 0.1f, y0 + 0.3f, 0.5f, color};
            out[q * 4u + 2u] = {x, y0, 0.5f, color};
            out[q * 4u + 3u] = {x + 0.1f, y0, 0.5f, color};
        }
    };
    Vertex mesh_a[24], mesh_a2[24];
    row(0.5f, 0xffff0000u, 0.0f, mesh_a);
    row(0.1f, 0xff00ffffu, 0.0f, mesh_a2);
    const uint32_t white = 0xffffffffu;

    RecompD3dPresenterTarget rt{};
    rt.offscreen = true;
    rt.no_depth = true;
    rt.color.data = 0x200000u;
    rt.color.format_byte = 0x12u;
    rt.color.bits_per_pixel = 32u;
    rt.color.width = rt.color.height = 64u;
    rt.color.pitch = 256u;
    rt.color.linear = true;

    const auto mesh = [](RecompD3dPresenterCommand &command, const void *vertices, uint32_t count,
                         const uint16_t *indices, uint32_t index_count, uint32_t key, float tx) {
        command = {};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLELIST;
        draw.index_count = index_count;
        draw.triangle_count = index_count / 3u;
        draw.vertex_count = count;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x042u;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15u;
        draw.depth.depth_test_enable = draw.depth.depth_write_enable = true;
        draw.depth.depth_func = RECOMP_D3D_COMPARE_ALWAYS;
        draw.has_transform = draw.has_interp_transforms = true;
        draw.interp_source.vertex_address = key;
        draw.viewport[2] = 320.0f;
        draw.viewport[3] = 240.0f;
        draw.viewport[5] = 1.0f;
        for (unsigned j = 0u; j < 16u; j += 5u) {
            draw.projection[j] = draw.interp_view[j] = draw.view_projection[j] =
                draw.interp_world[0][j] = draw.transform[j] = 1.0f;
        }
        draw.interp_world[0][12] = draw.transform[12] = tx;
    };
    const auto pretransformed = [&](RecompD3dPresenterCommand &command, const void *vertices, uint32_t stride,
                                    uint32_t fvf) {
        command = {};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4u;
        draw.triangle_count = 2u;
        draw.vertex_stride = stride;
        draw.fvf = fvf;
        draw.vertex_bytes = vertices;
        draw.index_bytes = quad_indices;
        draw.blend.color_write_mask = 15u;
        draw.viewport[2] = 320.0f;
        draw.viewport[3] = 240.0f;
        draw.viewport[5] = 1.0f;
    };

    const auto run = [&](bool cache, bool batch, const char *base, uint64_t (&delta)[5]) -> bool {
        _putenv_s("RECOMP_D3D_REPLAY_CACHE", cache ? "" : "0");
        _putenv_s("RECOMP_D3D_BATCH_LINES", batch ? "" : "0");
        _putenv_s("RECOMP_D3D_FRAME_DUMP", base);
        uint64_t before[5]{}, after[5]{};
        d3d_backend_replay_counts(before);
        RecompD3dPresenter *presenter = nullptr;
        if (!expect("create replay cache", recomp_d3d_presenter_create(&config, &presenter))) return false;
        recomp_d3d_presenter_set_immediate_present(true);
        bool passed = true;
        const auto submit = [&](const char *label, const RecompD3dPresenterCommand &command) {
            passed &= expect(label, recomp_d3d_presenter_submit(presenter, &command));
        };
        RecompD3dPresenterCommand command{};
        for (unsigned frame = 0u; frame < kFrames && passed; ++frame) {
            if (frame == 2u) {
                // Applied at frame 2's final present, the same one in both runs.
                passed &= expect("replay cache settle", recomp_d3d_presenter_flush(presenter, true));
                recomp_d3d_presenter_set_quality(1.0f, 4u, false, 0.0f, true);
            }
            const float tx = (frame & 1u) != 0u ? 0.3f : -0.3f;
            auto clear = clearCommand();
            clear.data.clear.color = 0xff000000u;
            submit("replay clear", clear);
            mesh(command, mesh_a, 24u, row_indices, 36u, 0x51u, tx);
            submit("replay static mesh", command);
            if (frame + 1u == kFrames) {
                for (unsigned i = 0u; i < 3u; ++i) {
                    mesh(command, fan.data(), 65535u, fan_indices, 3u, 0x52u + i, 0.0f);
                    auto &draw = command.data.draw;
                    draw.primitive_type = RECOMP_D3D_PT_TRIANGLEFAN;
                    draw.triangle_count = 1u;
                    draw.vertex_stride = sizeof(FanVertex);
                    draw.has_interp_transforms = false;
                    submit("replay ring fan", command);
                }
                // 16 MB of list vertices, past packet geometry: the ring draws it on every pass.
                mesh(command, fan.data(), 65535u, fan_indices, 3u, 0x58u, -1.2f);
                command.data.draw.vertex_stride = sizeof(FanVertex);
                command.data.draw.has_interp_transforms = false;
                submit("replay overflow list", command);
            }
            mesh(command, mesh_a2, 24u, row_indices, 36u, 0x55u, -tx);
            submit("replay second static mesh", command);
            Vertex deformed[24];
            row(-0.3f, 0xff00ff00u, 0.05f * frame, deformed);
            mesh(command, deformed, 24u, row_indices, 36u, 0x56u, 0.0f);
            submit("replay deformed mesh", command);

            auto rt_clear = clearCommand();
            rt_clear.data.clear.target = rt;
            rt_clear.data.clear.clear_depth = false;
            rt_clear.data.clear.color = frame == 1u ? 0xffffff00u : 0xff8040ffu;
            submit("replay target clear", rt_clear);
            const TexturedVertex composite[] = {{260, 120, 0, 1, white, 0, 0}, {300, 120, 0, 1, white, 64, 0},
                {260, 160, 0, 1, white, 0, 64}, {300, 160, 0, 1, white, 64, 64}};
            pretransformed(command, composite, sizeof(TexturedVertex), 0x144u);
            command.data.draw.has_texture = true;
            command.data.draw.texture = rt.color;
            command.data.draw.address_u = command.data.draw.address_v = 3u;
            command.data.draw.directional.stage_mode = true;
            command.data.draw.directional.stage[0] = command.data.draw.directional.stage[3] = 1u;
            submit("replay target composite", command);

            for (unsigned t = 0u; t < 2u; ++t) {
                const float x = 260.0f + 25.0f * t;
                const uint32_t tint = t == 0u ? white : 0xff00ffffu;
                const TexturedVertex quad[] = {{x, 170, 0, 1, tint, 0, 0}, {x + 20, 170, 0, 1, tint, 1, 0},
                    {x, 190, 0, 1, tint, 0, 1}, {x + 20, 190, 0, 1, tint, 1, 1}};
                pretransformed(command, quad, sizeof(TexturedVertex), 0x144u);
                auto &draw = command.data.draw;
                draw.has_texture = true;
                draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
                draw.texture.bits_per_pixel = 32u;
                draw.texture.width = draw.texture.height = draw.texture.mip_levels = 1u;
                draw.texture.data = 0x300000u + 0x10000u * t;
                draw.texture_bytes = &white;
                draw.texture_byte_count = sizeof white;
                draw.address_u = draw.address_v = 3u;
                submit("replay texture", command);
                // Released after the first draw, so it retires in the final pass, between the two.
                if (t == 0u) passed &= expect("replay release", recomp_d3d_presenter_release_memory(presenter, 0x300000u, 4096u));
            }

            for (unsigned q = 0u; q < 4u; ++q) {
                const float x = q < 3u ? 20.0f + 30.0f * q : (frame & 1u) != 0u ? 160.0f : 120.0f;
                const UiVertex quad[] = {{x, 200, 0.5f, 1, 0xff0000ffu}, {x + 20, 200, 0.5f, 1, 0xff0000ffu},
                    {x, 230, 0.5f, 1, 0xff0000ffu}, {x + 20, 230, 0.5f, 1, 0xff0000ffu}};
                pretransformed(command, quad, sizeof(UiVertex), 0x044u);
                submit("replay hud quad", command);
            }
            // Mid-frame format 0x12 linear BGRA rewrite at the same guest address: must never reuse.
            for (unsigned s = 0u; s < 2u; ++s) {
                const float x = 200.0f + 25.0f * s;
                const uint32_t color = s == 0u ? 0xffff0000u : 0xff00ff00u;
                const uint32_t tex[4] = {color, color, color, color};
                const TexturedVertex quad[] = {{x, 200, 0.25f, 1, white, 0, 0}, {x + 20, 200, 0.25f, 1, white, 1, 0},
                    {x, 225, 0.25f, 1, white, 0, 1}, {x + 20, 225, 0.25f, 1, white, 1, 1}};
                pretransformed(command, quad, sizeof(TexturedVertex), 0x144u);
                auto &draw = command.data.draw;
                draw.has_texture = true;
                draw.address_u = draw.address_v = 3u;
                draw.texture.format_byte = 0x12u;
                draw.texture.linear = true;
                draw.texture.bits_per_pixel = 32u;
                draw.texture.width = draw.texture.height = 2u;
                draw.texture.mip_levels = 1u;
                draw.texture.pitch = 8u;
                draw.texture.data = 0x350000u;
                draw.texture_bytes = tex;
                draw.texture_byte_count = sizeof tex;
                submit("replay linear bgra", command);
            }

            /* Rain: six widened line draws in one state, the last three moved. The lines sit at
               depth 0.5 and blend, so every draw shows. */
            const float shift = 0.05f * static_cast<float>(frame + 1u);
            for (unsigned d = 0u; d < 6u; ++d) {
                Vertex rain[4];
                for (unsigned v = 0u; v < 4u; ++v) {
                    const float x = -0.9f + 0.12f * d + 0.05f * (v / 2u);
                    rain[v] = {x + 0.02f * (v & 1u), 0.9f - 0.15f * (v & 1u) - 0.2f * (v / 2u), 0.5f, 0xc0a0c0ffu};
                }
                const uint16_t rain_indices[4] = {0u, 1u, 2u, 3u};
                mesh(command, rain, 4u, rain_indices, 4u, 0x60u, d < 3u ? 0.0f : shift);
                auto &draw = command.data.draw;
                draw.primitive_type = 2u;
                draw.triangle_count = 0u;
                draw.line_width = 3.0f;
                draw.line_antialias = true;
                draw.depth.depth_write_enable = false;
                draw.blend.blend_enable = true;
                draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
                draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
                submit("replay rain line", command);
            }
            /* Rain flood: 40 falling lines in one state merge into one draw from the 33rd
               (D3dCapturePacket::kLineBatchMinDraws), drawn as with RECOMP_D3D_BATCH_LINES=0. */
            for (unsigned d = 0u; d < 40u; ++d) {
                const float x = -0.95f + 0.012f * d, y = 0.3f - 0.02f * static_cast<float>((d + frame * 3u) % 7u);
                const Vertex drop[2] = {{x, y, 0.5f, 0xc080c0ffu}, {x + 0.01f, y - 0.2f, 0.5f, 0xc080c0ffu}};
                const uint16_t drop_indices[2] = {0u, 1u};
                mesh(command, drop, 2u, drop_indices, 2u, 0x63u, 0.0f);
                auto &draw = command.data.draw;
                draw.primitive_type = 2u;
                draw.triangle_count = 1u;
                draw.line_width = 2.0f;
                draw.depth.depth_write_enable = false;
                draw.blend.blend_enable = true;
                draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
                draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
                submit("replay rain flood", command);
            }
            /* Six quads that merge, then one change each: matrix, blend, scissor. */
            const uint16_t list_indices[6] = {0u, 1u, 2u, 2u, 1u, 3u};
            for (unsigned d = 0u; d < 6u; ++d) {
                Vertex quad[4];
                const float x = -0.9f + 0.15f * d;
                quad[0] = {x, -0.45f, 0.5f, 0xffffa000u};
                quad[1] = {x + 0.1f, -0.45f, 0.5f, 0xffffa000u};
                quad[2] = {x, -0.6f, 0.5f, 0xffffa000u};
                quad[3] = {x + 0.1f, -0.6f, 0.5f, 0xffffa000u};
                mesh(command, quad, 4u, list_indices, 6u, 0x61u, d == 3u ? shift : 0.0f);
                auto &draw = command.data.draw;
                if (d == 4u) {
                    draw.blend.blend_enable = true;
                    draw.blend.src_factor = RECOMP_D3D_BLEND_ONE;
                    draw.blend.dst_factor = RECOMP_D3D_BLEND_ONE;
                }
                if (d == 5u) {
                    draw.has_scissor = true;
                    draw.scissor[0] = 0;
                    draw.scissor[1] = 0;
                    draw.scissor[2] = 140;
                    draw.scissor[3] = 240;
                }
                submit("replay merged quad", command);
            }
            /* Lit quads: two in one state, then a light colour change. */
            struct LitVertex { float x, y, z, nx, ny, nz; };
            for (unsigned d = 0u; d < 3u; ++d) {
                const float x = 0.1f + 0.2f * d;
                const LitVertex lit[4] = {{x, -0.45f, 0.5f, 0, 0, -1}, {x + 0.15f, -0.45f, 0.5f, 0, 0, -1},
                    {x, -0.6f, 0.5f, 0, 0, -1}, {x + 0.15f, -0.6f, 0.5f, 0, 0, -1}};
                mesh(command, lit, 4u, list_indices, 6u, 0x62u, 0.0f);
                auto &draw = command.data.draw;
                draw.fvf = 0x012u;
                draw.vertex_stride = sizeof(LitVertex);
                auto &light = draw.directional;
                light.enabled = true;
                light.count = 1u;
                for (unsigned j = 0u; j < 16u; j += 5u) light.normal_transforms[0][j] = light.world_transforms[0][j] = 1.0f;
                const float ambient[4] = {0.1f, 0.1f, 0.1f, 0.0f}, material[4] = {1, 1, 1, 1};
                const float direction[4] = {0, 0, 1, 0}, color[4] = {d < 2u ? 1.0f : 0.2f, 0.6f, 0.3f, 1.0f};
                std::memcpy(light.ambient_emissive, ambient, sizeof ambient);
                std::memcpy(light.material_diffuse, material, sizeof material);
                std::memcpy(light.directions[0], direction, sizeof direction);
                std::memcpy(light.colors[0], color, sizeof color);
                submit("replay lit quad", command);
            }
            /* Textured quads: one texel rewritten between two draws at one guest address and
               pointer, a repeat of the second, then another texture. Only in frame 1: the
               rewrite retires a texture every pass, which ends all reuse in its packet. */
            uint32_t texel = 0xffff00ffu;
            for (unsigned d = 0u; d < 4u && frame == 1u; ++d) {
                const float x = 20.0f + 25.0f * d;
                const TexturedVertex quad[] = {{x, 150, 0.25f, 1, white, 0, 0}, {x + 20, 150, 0.25f, 1, white, 1, 0},
                    {x, 170, 0.25f, 1, white, 0, 1}, {x + 20, 170, 0.25f, 1, white, 1, 1}};
                pretransformed(command, quad, sizeof(TexturedVertex), 0x144u);
                auto &draw = command.data.draw;
                draw.has_texture = true;
                draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
                draw.texture.bits_per_pixel = 32u;
                draw.texture.width = draw.texture.height = draw.texture.mip_levels = 1u;
                draw.texture.data = d < 3u ? 0x380000u : 0x390000u;
                if (d == 1u) texel = 0xff00ffffu;
                draw.texture_bytes = d < 3u ? &texel : &white;
                draw.texture_byte_count = sizeof texel;
                draw.address_u = draw.address_v = 3u;
                submit("replay rewritten texture", command);
            }
            /* Consecutive clamped pretransformed pieces of one 2x1 atlas with distinct UV
               halves (e.g. split HUD text): each piece must compute its own UV clamp box. */
            const uint32_t split_atlas[2] = {0xffff2020u, 0xff2060ffu};
            for (unsigned d = 0u; d < 2u; ++d) {
                const float x = 140.0f + 24.0f * d;
                const float u0 = d == 0u ? 0.0f : 0.5f, u1 = u0 + 0.5f;
                const TexturedVertex quad[] = {{x, 150, 0.25f, 1, white, u0, 0}, {x + 20, 150, 0.25f, 1, white, u1, 0},
                    {x, 170, 0.25f, 1, white, u0, 1}, {x + 20, 170, 0.25f, 1, white, u1, 1}};
                pretransformed(command, quad, sizeof(TexturedVertex), 0x144u);
                auto &draw = command.data.draw;
                draw.has_texture = true;
                draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
                draw.texture.bits_per_pixel = 32u;
                draw.texture.width = 2u;
                draw.texture.height = 1u;
                draw.texture.mip_levels = 1u;
                draw.texture.data = 0x3a0000u;
                draw.texture_bytes = split_atlas;
                draw.texture_byte_count = sizeof split_atlas;
                draw.address_u = draw.address_v = 3u;
                submit("replay split clamped atlas", command);
            }
            RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
            present.data.present = {5u, frame + 1u};
            submit("replay present", present);
        }
        passed &= expect("replay cache flush", recomp_d3d_presenter_flush(presenter, true));
        recomp_d3d_presenter_set_immediate_present(false);
        passed &= destroy(presenter);
        recomp_d3d_presenter_set_quality(1.0f, 1u, false, 0.0f, false);
        d3d_backend_replay_counts(after);
        for (unsigned i = 0u; i < 5u; ++i) delta[i] = after[i] - before[i];
        return passed;
    };

    uint64_t with_cache[5]{}, without_cache[5]{}, unbatched[5]{};
    bool passed = run(true, true, bases[0], with_cache) && run(false, true, bases[1], without_cache) &&
        run(true, false, bases[2], unbatched);

    const auto readDump = [](const char *base, unsigned index) {
        char file[1024];
        std::snprintf(file, sizeof file, "%s.%03u.bmp", base, index);
        std::ifstream stream(file, std::ios::binary);
        return std::vector<char>((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    };
    const auto pixel = [](const std::vector<char> &bmp, unsigned x, unsigned y) {
        const size_t at = 54u + static_cast<size_t>(239u - y) * 960u + x * 3u;
        return at + 3u <= bmp.size() ? (static_cast<uint32_t>(static_cast<uint8_t>(bmp[at + 2u])) << 16u) |
            (static_cast<uint32_t>(static_cast<uint8_t>(bmp[at + 1u])) << 8u) | static_cast<uint8_t>(bmp[at])
            : 0xffffffffu;
    };
    for (unsigned i = 0u; i < kDumps && passed; ++i) {
        const auto cached = readDump(bases[0], i), plain = readDump(bases[1], i), lines = readDump(bases[2], i);
        if (cached.size() < 54u || cached != plain || cached != lines) {
            std::fprintf(stderr, "FAIL replay cache dump %u differs (%zu vs %zu vs %zu bytes, unbatched lines %s)\n",
                i, cached.size(), plain.size(), lines.size(), cached == lines ? "match" : "differ");
            passed = false;
        }
    }
    if (passed) {
        // The scene drew: the static mesh in the first frame, the fans' and the list's triangles in the last.
        const auto first = readDump(bases[0], 0u), last = readDump(bases[0], kDumps - 1u);
        const uint32_t red = pixel(first, 112u, 42u), magenta = pixel(last, 272u, 24u), list = pixel(last, 72u, 18u);
        const auto isMagenta = [](uint32_t color) {
            return (color >> 16u) >= 0x80u && (color & 0xffu) >= 0x80u && (color & 0xff00u) <= 0x2000u;
        };
        if ((red >> 16u) < 0x80u || (red & 0xffffu) > 0x2020u || !isMagenta(magenta) || !isMagenta(list)) {
            std::fprintf(stderr, "FAIL replay cache scene red=%06X magenta=%06X list=%06X\n", red, magenta, list);
            passed = false;
        }
    }
    bool counted = true;
    for (unsigned i = 0u; i < 5u; ++i) counted &= with_cache[i] != 0u && without_cache[i] == 0u;
    // The flood's 40 lines batched into one draw take fewer consecutive-state hits than 40 draws.
    counted &= with_cache[3] < unbatched[3];
    if (passed && !counted) {
        printCounts(stderr, "FAIL replay cache counts on:", with_cache);
        printCounts(stderr, "FAIL replay cache counts off:", without_cache);
        printCounts(stderr, "FAIL replay cache counts unbatched lines:", unbatched);
        passed = false;
    }
    if (passed) printCounts(stdout, "PASS replay cache: identical 240 fps dumps with reuse on and off and lines unbatched;", with_cache);
    return passed;
}
#endif

#ifndef RECOMP_TEST_WORKER
static bool checkInlineVisibilityRollback(RecompD3dPresenter *presenter,
    const RecompD3dPresenterCommand &begin, const RecompD3dPresenterCommand &end)
{
    // A failed or skipped VISIBILITY_END on the inline presenter rolls back its pending count.
    bool complete = false;
    uint32_t rolled_pixels = 0u;
    bool passed = expect("rolled back existing visibility",
        recomp_d3d_presenter_visibility_result(presenter, end.data.visibility_index, &complete, &rolled_pixels));
    passed &= complete && rolled_pixels == 320u * 240u;

    RecompD3dPresenterCommand fresh_end{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END};
    fresh_end.data.visibility_index = 99u;
    passed &= expect("unbegun fresh end", recomp_d3d_presenter_submit(presenter, &fresh_end));
    passed &= expect("unbegun fresh end fails", recomp_d3d_presenter_flush(presenter, true),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    passed &= expect("rolled back fresh visibility",
        recomp_d3d_presenter_visibility_result(presenter, 99u, &complete, &rolled_pixels),
        RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);

    auto bad_clear = clearCommand();
    bad_clear.data.clear.z = 2.0f;
    fresh_end.data.visibility_index = 98u;
    passed &= expect("aborting clear", recomp_d3d_presenter_submit(presenter, &bad_clear));
    passed &= expect("skipped begin", recomp_d3d_presenter_submit(presenter, &begin));
    passed &= expect("skipped existing end", recomp_d3d_presenter_submit(presenter, &end));
    passed &= expect("skipped fresh end", recomp_d3d_presenter_submit(presenter, &fresh_end));
    passed &= expect("aborted packet fails", recomp_d3d_presenter_flush(presenter, true),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    complete = false;
    rolled_pixels = 0u;
    passed &= expect("skipped existing visibility rolled back",
        recomp_d3d_presenter_visibility_result(presenter, end.data.visibility_index, &complete, &rolled_pixels));
    passed &= complete && rolled_pixels == 320u * 240u;
    passed &= expect("skipped fresh visibility rolled back",
        recomp_d3d_presenter_visibility_result(presenter, 98u, &complete, &rolled_pixels),
        RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    return passed;
}
#endif
