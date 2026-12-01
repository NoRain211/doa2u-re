// SPDX-License-Identifier: GPL-3.0-or-later
/* d3d_presenter_thread_test.cpp includes this after its helpers (config,
   expect, clearCommand); it sits in its own file to keep that one under
   public-export.json's file size limit. */

/* A point light over the middle of a quad, out of range of its corners: per vertex the
   middle keeps only the emissive base; per pixel it lights up. Left is Original, right Per-pixel. */
static bool testPerPixelLighting()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "ppl", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create per-pixel lighting", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("per-pixel lighting clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, nx, ny, nz, u, v; };
        const Vertex vertices[] = {
            {-0.4f, 0.4f, 0.5f, 0, 0, 1, 0, 0}, {0.4f, 0.4f, 0.5f, 0, 0, 1, 1, 0},
            {-0.4f, -0.4f, 0.5f, 0, 0, 1, 0, 1}, {0.4f, -0.4f, 0.5f, 0, 0, 1, 1, 1}};
        const uint16_t indices[] = {0, 1, 2, 3};
        for (unsigned i = 0; i < 2 && passed; ++i) {
            recomp_d3d_presenter_set_per_pixel_lighting(i == 1);
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4;
            draw.triangle_count = 2;
            draw.vertex_stride = sizeof(Vertex);
            draw.fvf = 0x112u;
            draw.vertex_bytes = vertices;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15;
            draw.has_transform = true;
            draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1;
            draw.transform[12] = i == 0 ? -0.5f : 0.5f;
            auto &light = draw.directional;
            light.enabled = light.normalize = true;
            light.count = 1;
            for (unsigned j = 0; j < 16; j += 5)
                light.normal_transforms[0][j] = light.world_transforms[0][j] = 1;
            const float base[] = {0.1f, 0.1f, 0.1f, 0};
            const float material[] = {1, 1, 1, 1};
            const float color[] = {0.8f, 0.8f, 0.8f, 0};
            std::memcpy(light.ambient_emissive, base, sizeof base);
            std::memcpy(light.material_diffuse, material, sizeof material);
            std::memcpy(light.colors[0], color, sizeof color);
            light.positions[0][2] = 0.7f;
            light.positions[0][3] = 1;
            light.attenuation[0][0] = 1;
            light.attenuation[0][3] = 0.3f;
            passed &= expect("per-pixel lighting draw", d3d_backend_submit(presenter, &command));
        }
        recomp_d3d_presenter_set_per_pixel_lighting(false);
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("per-pixel lighting present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy per-pixel lighting", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            const int expected[] = {26, 230};
            for (unsigned i = 0; i < 2; ++i) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - 120) * 960 + (i == 0 ? 80 : 240) * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                for (unsigned c = 0; c < 3; ++c) {
                    const bool pixel_ok = std::abs(int(bgr[c]) - expected[i]) <= 2;
                    if (!pixel_ok) std::fprintf(stderr, "FAIL per-pixel lighting %u channel=%u actual=%u expected=%d\n",
                        i, c, bgr[c], expected[i]);
                    passed &= pixel_ok;
                }
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS per-pixel lighting lights a point light between out-of-range vertices");
    return passed;
}
