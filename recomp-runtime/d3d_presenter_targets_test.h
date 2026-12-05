// SPDX-License-Identifier: GPL-3.0-or-later
/* SDL_GPU offscreen MSAA upgrade tests (D3D11 creates main-sized depthless
   targets with MSAA up front). d3d_presenter_thread_test.cpp includes this
   after testResampledMsaaTarget to stay under public-export.json's size limit. */

// Upgrading a depthless 1x target to MSAA must preserve both a retargeted clear and already-flushed pixels.
static bool testUpgradedMsaaTarget()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "ug", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_SCALE", "2");
    _putenv_s("RECOMP_D3D_MSAA", "4");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create upgraded target", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto makeTarget = [](uint32_t data, bool no_depth) {
            RecompD3dPresenterTarget target{};
            target.offscreen = true;
            target.no_depth = no_depth;
            target.color.data = data;
            target.color.format_byte = 0x12u;
            target.color.bits_per_pixel = 32u;
            target.color.width = 320u; target.color.height = 240u; target.color.pitch = 1280u;
            target.color.linear = true;
            return target;
        };
        const uint16_t indices[] = {0, 1, 2, 3};
        auto drawHalf = [&](const RecompD3dTextureDesc &tex, float x0, float x1, const char *label) {
            const float quad[4][7] = {{x0, 0, 0, 1, 0, 0, 0}, {x1, 0, 0, 1, 0, 320, 0},
                {x0, 240, 0, 1, 0, 0, 240}, {x1, 240, 0, 1, 0, 320, 240}};
            RecompD3dPresenterCommand cmd{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = cmd.data.draw;
            draw.fvf = 0x144u;
            draw.vertex_stride = sizeof quad[0];
            draw.vertex_count = draw.index_count = 4u;
            draw.triangle_count = 2u;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.vertex_bytes = quad;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15u;
            draw.has_texture = true;
            draw.texture = tex;
            draw.address_u = draw.address_v = 3u;
            draw.directional.stage_mode = true;
            draw.directional.stage[0] = draw.directional.stage[3] = 1u;
            passed &= expect(label, d3d_backend_submit(presenter, &cmd));
        };
        const auto a1x = makeTarget(0x10000u, true), a_msaa = makeTarget(0x10000u, false);
        const auto b1x = makeTarget(0x20000u, true), b_msaa = makeTarget(0x20000u, false);
        // Target A: depthless clear -> depth-only upgrade (retargets pending clear) -> sample before any draw.
        auto clear = clearCommand();
        clear.data.clear.target = a1x;
        clear.data.clear.clear_depth = false;
        clear.data.clear.color = 0xff00ff00u;
        passed &= expect("upgraded A 1x clear", d3d_backend_submit(presenter, &clear));
        clear = clearCommand();
        clear.data.clear.target = a_msaa;
        clear.data.clear.clear_color = false;
        passed &= expect("upgraded A depth-only upgrade", d3d_backend_submit(presenter, &clear));
        // Target B: depthless clear -> sample to flush 1x clear -> depth-only upgrade (seeds MSAA) -> sample.
        clear = clearCommand();
        clear.data.clear.target = b1x;
        clear.data.clear.clear_depth = false;
        clear.data.clear.color = 0xff0000ffu;
        passed &= expect("upgraded B 1x clear", d3d_backend_submit(presenter, &clear));
        drawHalf(b1x.color, 160.0f, 320.0f, "upgraded B flush 1x");
        clear = clearCommand();
        clear.data.clear.target = b_msaa;
        clear.data.clear.clear_color = false;
        passed &= expect("upgraded B depth-only upgrade", d3d_backend_submit(presenter, &clear));
        // Overwrite main target red, then sample both upgraded targets without drawing into them.
        clear = clearCommand();
        clear.data.clear.color = 0xffff0000u;
        passed &= expect("upgraded main clear", d3d_backend_submit(presenter, &clear));
        drawHalf(a_msaa.color, 0.0f, 160.0f, "upgraded A sample");
        drawHalf(b_msaa.color, 160.0f, 320.0f, "upgraded B sample");
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u, 1u};
        passed &= expect("upgraded present", d3d_backend_submit(presenter, &present));
        passed &= expect("upgraded release A", d3d_backend_release_memory(presenter, 0x10000u, 4096u, true));
        passed &= expect("upgraded release B", d3d_backend_release_memory(presenter, 0x20000u, 4096u, true));
    }
    d3d_backend_destroy(&presenter);
    unsigned char left[3]{}, right[3]{};
    if (FILE *file = std::fopen(path, "rb")) {
        std::fseek(file, 54 + 239 * 1920 + 160 * 3, SEEK_SET);
        passed &= std::fread(left, 1, 3, file) == 3;
        std::fseek(file, 54 + 239 * 1920 + 480 * 3, SEEK_SET);
        passed &= std::fread(right, 1, 3, file) == 3;
        std::fclose(file);
    } else passed = false;
    passed &= left[0] < 8u && left[1] > 247u && left[2] < 8u &&
        right[0] > 247u && right[1] < 8u && right[2] < 8u;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    _putenv_s("RECOMP_D3D_MSAA", "");
    DeleteFileA(path);
    std::fprintf(passed ? stdout : stderr,
        "%s upgraded MSAA target retargeted=%u,%u,%u seeded=%u,%u,%u\n",
        passed ? "PASS" : "FAIL", left[0], left[1], left[2], right[0], right[1], right[2]);
    return passed;
}
