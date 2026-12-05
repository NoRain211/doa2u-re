// SPDX-License-Identifier: GPL-3.0-or-later
/* GPU presenter test for Phase 1 (rigid transform interpolation), Phase 2
   (CPU-deformed vertex buffer interpolation), Phase 3 (programmable vertex
   shader constants + 2D UI quad sliding), visibility-query gating, and Phase 4
   live recomp_d3d_presenter_set_fps switching. Included by
   d3d_presenter_thread_test.cpp so both Direct3D 11 and SDL_GPU (Vulkan /
   Direct3D 12 / Metal) run it. */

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
