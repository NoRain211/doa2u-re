// SPDX-License-Identifier: GPL-3.0-or-later
/* d3d_presenter_thread_test.cpp's xBRZ test, included after its helpers. It
   sits in its own file to keep that one under public-export.json's file size
   limit. */
#include "playstation_buttons.h"
#include "texture_pack.h"
#include "texture_upscale.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

// 2D art's xBRZ copy is drawn off the presenter's thread (#305): the first
// frame draws the plain texture, and a draw after the copy is ready swaps it in.
static bool testUpscaleSwap()
{
    if (recomp_texture_upscale_factor(16u, 16u) == 1u) {
        std::puts("SKIP upscale swap: RECOMP_UI_UPSCALE=0");
        return true;
    }
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "xbrz", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "3");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "0");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create upscale", d3d_backend_create(&config, &presenter));
    if (passed) {
        // 16x16 noise, drawn 160 pixels square: xBRZ redraws it at 64x64.
        std::vector<uint32_t> texels(16u * 16u);
        uint32_t seed = 305u;
        for (uint32_t &texel : texels) {
            seed = seed * 1103515245u + 12345u;
            texel = 0xff000000u | (seed >> 8);
        }
        struct Vertex { float x, y, z, rhw; uint32_t diffuse; float u, v; };
        const Vertex vertices[4] = {{0.0f, 0.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
            {160.0f, 0.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 0.0f},
            {0.0f, 160.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 1.0f},
            {160.0f, 160.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 1.0f}};
        const uint16_t indices[] = {0, 1, 2, 3};
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4u;
        draw.triangle_count = 2u;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x144u;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15u;
        draw.has_texture = true;
        draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
        draw.texture.bits_per_pixel = 32u;
        draw.texture.width = draw.texture.height = 16u;
        draw.texture.mip_levels = 1u;
        draw.texture.data = 0x10000u;
        draw.texture_bytes = texels.data();
        draw.texture_byte_count = static_cast<uint32_t>(texels.size() * 4u);
        RecompD3dPresenterCommand present{};
        present.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        present.data.present = {5u, 1u};
        for (unsigned frame = 0u; frame < 3u && passed; ++frame) {
            auto clear = clearCommand();
            clear.data.clear.color = 0xff000000u;
            passed &= expect("upscale clear", d3d_backend_submit(presenter, &clear));
            passed &= expect("upscale draw", d3d_backend_submit(presenter, &command));
            passed &= expect("upscale present", d3d_backend_submit(presenter, &present));
            if (frame == 0u) d3d_backend_wait_upscales(presenter);
        }
        passed &= expect("destroy upscale", d3d_backend_destroy(&presenter));
    }
    // The quad's pixels in each dump (24-bit BMP, rows bottom up).
    std::vector<unsigned char> frames[3];
    for (unsigned i = 0u; i < 3u && passed; ++i) {
        const std::string dump = std::string(path) + "." + "00" + std::to_string(i) + ".bmp";
        if (FILE *file = std::fopen(dump.c_str(), "rb")) {
            frames[i].resize(160u * 160u * 3u);
            for (unsigned y = 0u; y < 160u && passed; ++y) {
                std::fseek(file, 54 + static_cast<long>(240u - 1u - y) * 320 * 3, SEEK_SET);
                passed &= std::fread(frames[i].data() + y * 160u * 3u, 1, 160u * 3u, file) == 160u * 3u;
            }
            std::fclose(file);
        } else {
            std::fprintf(stderr, "FAIL upscale dump %u is missing\n", i);
            passed = false;
        }
        DeleteFileA(dump.c_str());
    }
    if (passed && frames[0] == frames[1]) {
        std::fprintf(stderr, "FAIL upscale: the frame after the redraw still shows the plain texture\n");
        passed = false;
    }
    if (passed && frames[1] != frames[2]) {
        std::fprintf(stderr, "FAIL upscale: the larger copy changed between frames\n");
        passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS 2D art draws plain until its xBRZ copy is ready, then the copy");
    return passed;
}

// An excluded 2D texture (such as the frame meter's bars) stays at scale 1 and
// submits no xBRZ job, so every frame keeps the plain texels.
static bool testUpscaleExcluded()
{
    if (recomp_texture_upscale_factor(16u, 16u) == 1u) {
        std::puts("SKIP upscale excluded: RECOMP_UI_UPSCALE=0");
        return true;
    }
    constexpr uint32_t kExcluded = 0x20000u;
    if (!recomp_texture_upscale_exclude(kExcluded)) {
        std::fprintf(stderr, "FAIL upscale excluded: could not exclude 0x%08x\n", kExcluded);
        return false;
    }
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "xbrx", 0, path)) {
        recomp_texture_upscale_include(kExcluded);
        return false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "2");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "0");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create upscale excluded", d3d_backend_create(&config, &presenter));
    if (passed) {
        std::vector<uint32_t> texels(16u * 16u);
        uint32_t seed = 305u;
        for (uint32_t &texel : texels) {
            seed = seed * 1103515245u + 12345u;
            texel = 0xff000000u | (seed >> 8);
        }
        struct Vertex { float x, y, z, rhw; uint32_t diffuse; float u, v; };
        const Vertex vertices[4] = {{0.0f, 0.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
            {160.0f, 0.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 0.0f},
            {0.0f, 160.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 1.0f},
            {160.0f, 160.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 1.0f}};
        const uint16_t indices[] = {0, 1, 2, 3};
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4u;
        draw.triangle_count = 2u;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x144u;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15u;
        draw.has_texture = true;
        draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
        draw.texture.bits_per_pixel = 32u;
        draw.texture.width = draw.texture.height = 16u;
        draw.texture.mip_levels = 1u;
        draw.texture.data = kExcluded;
        draw.texture_bytes = texels.data();
        draw.texture_byte_count = static_cast<uint32_t>(texels.size() * 4u);
        RecompD3dPresenterCommand present{};
        present.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        present.data.present = {5u, 1u};
        for (unsigned frame = 0u; frame < 2u && passed; ++frame) {
            auto clear = clearCommand();
            clear.data.clear.color = 0xff000000u;
            passed &= expect("upscale excluded clear", d3d_backend_submit(presenter, &clear));
            passed &= expect("upscale excluded draw", d3d_backend_submit(presenter, &command));
            passed &= expect("upscale excluded present", d3d_backend_submit(presenter, &present));
            if (frame == 0u) d3d_backend_wait_upscales(presenter);
        }
        if (passed && d3d_backend_texture_scale(presenter, kExcluded) != 1u) {
            std::fprintf(stderr, "FAIL upscale excluded: cached texture scale=%u, expected 1\n",
                d3d_backend_texture_scale(presenter, kExcluded));
            passed = false;
        }
        if (passed && d3d_backend_upscale_jobs(presenter) != 0u) {
            std::fprintf(stderr, "FAIL upscale excluded: submitted %llu xBRZ jobs, expected 0\n",
                static_cast<unsigned long long>(d3d_backend_upscale_jobs(presenter)));
            passed = false;
        }
        passed &= expect("destroy upscale excluded", d3d_backend_destroy(&presenter));
    }
    std::vector<unsigned char> frames[2];
    for (unsigned i = 0u; i < 2u && passed; ++i) {
        const std::string dump = std::string(path) + "." + "00" + std::to_string(i) + ".bmp";
        if (FILE *file = std::fopen(dump.c_str(), "rb")) {
            frames[i].resize(160u * 160u * 3u);
            for (unsigned y = 0u; y < 160u && passed; ++y) {
                std::fseek(file, 54 + static_cast<long>(240u - 1u - y) * 320 * 3, SEEK_SET);
                passed &= std::fread(frames[i].data() + y * 160u * 3u, 1, 160u * 3u, file) == 160u * 3u;
            }
            std::fclose(file);
        } else {
            std::fprintf(stderr, "FAIL upscale excluded dump %u is missing\n", i);
            passed = false;
        }
        DeleteFileA(dump.c_str());
    }
    if (passed && frames[0] != frames[1]) {
        std::fprintf(stderr, "FAIL upscale excluded: frames differed even though xBRZ was skipped\n");
        passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "");
    DeleteFileA(path);
    recomp_texture_upscale_include(kExcluded);
    if (passed) std::puts("PASS excluded 2D texture stays at scale 1 with no xBRZ job");
    return passed;
}

// Prompt-generation invalidation tracks prompt-matched entries regardless of size
// (>128x128 included) across rebinds and Xbox/keyboard switches, and keeps 2D
// prompt art isolated from non-2D (3D) draws of the same guest texture.
static bool testPromptInvalidation()
{
    namespace fs = std::filesystem;
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "prmp", 0, path)) return false;
    const fs::path root = fs::temp_directory_path() /
        fs::path("recomp_presenter_prompt_test_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path textures_dir = root / "textures";
    const fs::path art_dir = root / "art";
    fs::create_directories(textures_dir, ec);
    fs::create_directories(art_dir, ec);

    // 256x128 solid green DXT1 guest texture (>128 wide, scale==1 for both 2D
    // and 3D draws regardless of RECOMP_UI_UPSCALE) registered as a prompt rule.
    constexpr uint32_t kPromptW = 256u, kPromptH = 128u;
    constexpr uint32_t kPromptBlocks = (kPromptW / 4u) * (kPromptH / 4u);
    std::vector<uint8_t> prompt_texels(kPromptBlocks * 8u, 0u);
    for (uint32_t i = 0u; i < kPromptBlocks; ++i) {
        prompt_texels[i * 8u + 0u] = 0xe0u;
        prompt_texels[i * 8u + 1u] = 0x07u;
        prompt_texels[i * 8u + 2u] = 0xe0u;
        prompt_texels[i * 8u + 3u] = 0x07u;
    }
    const uint64_t prompt_key = recomp_texture_pack_key(
        RECOMP_D3D_TEXTURE_FORMAT_DXT1, kPromptW, kPromptH,
        prompt_texels.data(), static_cast<uint32_t>(prompt_texels.size()), nullptr);
    {
        std::ostringstream hex;
        hex << std::hex << std::setfill('0') << std::setw(16) << prompt_key;
        std::ofstream cfg(textures_dir / "playstation-buttons.txt", std::ios::binary);
        cfg << hex.str() << " = cross,circle\n";
    }
    recomp_playstation_buttons_configure(textures_dir.u8string(), art_dir.u8string());
    recomp_playstation_buttons_set_active(false);
    recomp_playstation_buttons_set_keyboard_active(true);
    const char *labels_a[RECOMP_BUTTON_PROMPT_KEYBOARD_COUNT] = {"Z", "X", "A", "S", "E", "R"};
    const char *labels_b[RECOMP_BUTTON_PROMPT_KEYBOARD_COUNT] = {"M", "N", "A", "S", "E", "R"};
    recomp_playstation_buttons_set_keyboard_labels(labels_a);

    constexpr unsigned kFrameCount = 7u;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "7");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "0");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create prompt invalidation", d3d_backend_create(&config, &presenter));
    if (passed) {
        struct Vertex2d { float x, y, z, rhw; uint32_t diffuse; float u, v; };
        const Vertex2d vertices2d[4] = {{0.0f, 0.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
            {128.0f, 0.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 0.0f},
            {0.0f, 64.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 1.0f},
            {128.0f, 64.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 1.0f}};
        struct Vertex3d { float x, y, z; uint32_t diffuse; float u, v; };
        const Vertex3d vertices3d[4] = {{-1.0f, 1.0f, 0.25f, 0xffffffffu, 0.0f, 0.0f},
            {1.0f, 1.0f, 0.25f, 0xffffffffu, 1.0f, 0.0f},
            {-1.0f, -1.0f, 0.25f, 0xffffffffu, 0.0f, 1.0f},
            {1.0f, -1.0f, 0.25f, 0xffffffffu, 1.0f, 1.0f}};
        const uint16_t indices[] = {0, 1, 2, 3};
        const auto makeCommand = [&](bool two_d, uint32_t guest_data) {
            RecompD3dPresenterCommand command{};
            command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4u;
            draw.triangle_count = 2u;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15u;
            if (two_d) {
                draw.vertex_stride = sizeof(Vertex2d);
                draw.fvf = 0x144u;
                draw.vertex_bytes = vertices2d;
            } else {
                draw.vertex_stride = sizeof(Vertex3d);
                draw.fvf = 0x142u;
                draw.vertex_bytes = vertices3d;
                draw.has_transform = true;
                draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1.0f;
            }
            draw.has_texture = true;
            draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_DXT1;
            draw.texture.bits_per_pixel = 4u;
            draw.texture.width = kPromptW;
            draw.texture.height = kPromptH;
            draw.texture.mip_levels = 1u;
            draw.texture.data = guest_data;
            draw.texture_bytes = prompt_texels.data();
            draw.texture_byte_count = static_cast<uint32_t>(prompt_texels.size());
            return command;
        };
        const RecompD3dPresenterCommand draw3d_a = makeCommand(false, 0x20000u);
        const RecompD3dPresenterCommand draw2d_a = makeCommand(true, 0x20000u);
        const RecompD3dPresenterCommand draw2d_b = makeCommand(true, 0x21000u);
        const RecompD3dPresenterCommand draw3d_b = makeCommand(false, 0x21000u);
        RecompD3dPresenterCommand present{};
        present.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        present.data.present = {5u, 1u};
        const auto submitFrame = [&](const RecompD3dPresenterCommand &cmd) {
            auto clear = clearCommand();
            clear.data.clear.color = 0xff000000u;
            passed &= expect("prompt clear", d3d_backend_submit(presenter, &clear));
            passed &= expect("prompt draw", d3d_backend_submit(presenter, &cmd));
            passed &= expect("prompt present", d3d_backend_submit(presenter, &present));
        };
        submitFrame(draw3d_a);  // Frame 0: non-2D draw first -> guest green art
        submitFrame(draw2d_a);  // Frame 1: 2D draw same generation -> keyboard labels_a
        recomp_playstation_buttons_set_keyboard_labels(labels_b);
        submitFrame(draw2d_a);  // Frame 2: keyboard labels_b (must invalidate >128x128 prompt)
        recomp_playstation_buttons_set_keyboard_active(false);
        submitFrame(draw2d_a);  // Frame 3: Xbox mode (must restore original green guest art)
        recomp_playstation_buttons_set_keyboard_active(true);
        submitFrame(draw2d_a);  // Frame 4: back to keyboard labels_b (must re-replace)
        submitFrame(draw2d_b);  // Frame 5: 2D draw first on fresh address -> keyboard labels_b
        submitFrame(draw3d_b);  // Frame 6: non-2D draw of same address -> guest green art
        passed &= expect("destroy prompt invalidation", d3d_backend_destroy(&presenter));
    }
    std::vector<unsigned char> frames[kFrameCount];
    for (unsigned i = 0u; i < kFrameCount && passed; ++i) {
        const std::string dump = std::string(path) + ".00" + std::to_string(i) + ".bmp";
        if (FILE *file = std::fopen(dump.c_str(), "rb")) {
            frames[i].resize(128u * 64u * 3u);
            for (unsigned y = 0u; y < 64u && passed; ++y) {
                std::fseek(file, 54 + static_cast<long>(240u - 1u - y) * 320 * 3, SEEK_SET);
                passed &= std::fread(frames[i].data() + y * 128u * 3u, 1, 128u * 3u, file) == 128u * 3u;
            }
            std::fclose(file);
        } else {
            std::fprintf(stderr, "FAIL prompt dump %u is missing\n", i);
            passed = false;
        }
        DeleteFileA(dump.c_str());
    }
    if (passed && frames[0] == frames[1]) {
        std::fprintf(stderr, "FAIL prompt invalidation: non-2D draw blocked later 2D prompt replacement\n");
        passed = false;
    }
    if (passed && frames[1] == frames[2]) {
        std::fprintf(stderr, "FAIL prompt invalidation: >128x128 prompt stayed stale after rebind\n");
        passed = false;
    }
    if (passed && frames[2] == frames[3]) {
        std::fprintf(stderr, "FAIL prompt invalidation: switching to Xbox mode kept keycap prompt\n");
        passed = false;
    }
    if (passed && frames[0] != frames[3]) {
        std::fprintf(stderr, "FAIL prompt invalidation: non-2D draw did not match guest art\n");
        passed = false;
    }
    if (passed && frames[3] == frames[4]) {
        std::fprintf(stderr, "FAIL prompt invalidation: switching back to keyboard mode stayed on Xbox prompt\n");
        passed = false;
    }
    if (passed && frames[2] != frames[4]) {
        std::fprintf(stderr, "FAIL prompt invalidation: keyboard prompt did not match after Xbox round-trip\n");
        passed = false;
    }
    if (passed && frames[2] != frames[5]) {
        std::fprintf(stderr, "FAIL prompt invalidation: 2D draw on fresh address did not get keycap prompt\n");
        passed = false;
    }
    if (passed && frames[0] != frames[6]) {
        std::fprintf(stderr, "FAIL prompt invalidation: 2D keycap entry leaked onto later non-2D draw\n");
        passed = false;
    }
    recomp_playstation_buttons_set_keyboard_active(false);
    recomp_playstation_buttons_set_active(false);
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "");
    DeleteFileA(path);
    fs::remove_all(root, ec);
    if (passed) std::puts("PASS prompt invalidation refreshes >128x128 prompts across rebinds, mode switches, and 2D/3D draws");
    return passed;
}
