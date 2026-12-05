#include "d3d_presenter.h"
#include "d3d_presenter_backend.h"
#include "d3d_presenter_common.h"
#include "d3d_shader_cache.h"
#include "d3d_card_model.h"
#include "d3d_draw_model.h"
#include "xapi_time_adapter.h"
#include "d3d_draw_shader.h"
#include "d3d_shader_compiler.h"

/* Both Windows presenters, Direct3D 11 and Vulkan, run on their own window
   thread; SDL_GPU on macOS and Linux runs inline on the caller's. */
#if defined(_WIN32) && !defined(RECOMP_PRESENTER_SDL_GPU)
#define RECOMP_TEST_D3D11
#else
#include <SDL3/SDL.h>
#endif
#ifdef _WIN32
#define RECOMP_TEST_WORKER
#endif

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include "win32_compat.h"
#include <stdlib.h>

/* The SDL_GPU backend: _putenv_s with an empty value removes the variable. */
static int _putenv_s(const char *name, const char *value)
{
    return value[0] != '\0' ? setenv(name, value, 1) : unsetenv(name);
}

static unsigned long GetCurrentProcessId()
{
    return (unsigned long)getpid();
}

static ULONGLONG GetTickCount64()
{
    return SDL_GetTicks();
}
#endif

#include <cmath>
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <string>
#include <vector>

// d3d_vblank.cpp's guest pacing reaches the kernel; these tests use only its host sleep.
extern "C" void recomp_kernel_wait_for_vblank(uint64_t) {}
extern "C" uint32_t recomp_kernel_current_thread_id(void) { return 1u; }

static const RecompD3dPresenterConfig config = {
    320u, 240u, RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM,
    RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8};
static unsigned skipped_tests = 0u;

static bool expect(const char *label, RecompD3dPresenterError actual,
    RecompD3dPresenterError expected = RECOMP_D3D_PRESENTER_OK)
{
    if (actual == expected) return true;
    std::fprintf(stderr, "FAIL %s actual=%u expected=%u\n", label,
        static_cast<unsigned>(actual), static_cast<unsigned>(expected));
    return false;
}

static RecompD3dPresenterCommand clearCommand()
{
    RecompD3dPresenterCommand command{};
    command.type = RECOMP_D3D_PRESENTER_COMMAND_CLEAR;
    command.data.clear = {true, true, false, 0xff204060u, 1.0f, 0u};
    return command;
}

static RecompD3dPresenterError tick(RecompD3dPresenter *presenter, uint32_t swap)
{
    auto command = clearCommand();
    const auto error = recomp_d3d_presenter_submit(presenter, &command);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    command = {};
    command.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
    command.data.present = {5u, swap};
    return recomp_d3d_presenter_submit(presenter, &command);
}

static bool destroy(RecompD3dPresenter *&presenter)
{
    const bool passed = expect("destroy", recomp_d3d_presenter_destroy(&presenter));
    if (presenter != nullptr) std::fprintf(stderr, "FAIL destroy retained handle\n");
    return passed && presenter == nullptr;
}

#ifdef RECOMP_TEST_D3D11
static HWND presenterWindow()
{
    HWND window = nullptr;
    while ((window = FindWindowExW(nullptr, window,
            L"DOA2URecompPresenterWindow", nullptr)) != nullptr) {
        DWORD process = 0;
        GetWindowThreadProcessId(window, &process);
        if (process == GetCurrentProcessId()) return window;
    }
    return nullptr;
}

// F11 and Alt+Enter switch the window between a captioned window and a borderless one over its monitor.
// A scaled presenter starts fullscreen and leaves it for a window centered in the monitor's work area.
static bool testFullscreenKeys(bool start_fullscreen = false)
{
    struct ScaleEnv { // cleared on every return, so a failure here leaves later tests unscaled
        explicit ScaleEnv(const char *value) { _putenv_s("RECOMP_D3D_SCALE", value); }
        ~ScaleEnv() { _putenv_s("RECOMP_D3D_SCALE", ""); }
    } scale_env(start_fullscreen ? "2" : "1");
    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create fullscreen", recomp_d3d_presenter_create(&config, &presenter))) return false;
    uint32_t swap = 1;
    bool passed = expect("show window", tick(presenter, swap++));
    const HWND window = presenterWindow();
    if (window == nullptr) passed = false;
    const auto fullscreen = [&] {
        RECT rect{}, screen{};
        GetWindowRect(window, &rect);
        MONITORINFO monitor{sizeof monitor};
        GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
        screen = monitor.rcMonitor;
        return (GetWindowLongW(window, GWL_STYLE) & WS_CAPTION) == 0 && EqualRect(&rect, &screen);
    };
    // The presenter thread dispatches posted keys between packets, so keep ticking until it has.
    const auto press = [&](UINT message, WPARAM key, bool expected) {
        PostMessageW(window, message, key, message == WM_SYSKEYDOWN ? (1 << 29) : 0);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (fullscreen() != expected && std::chrono::steady_clock::now() < until)
            passed &= expect("tick", tick(presenter, swap++));
        if (fullscreen() != expected) std::fprintf(stderr, "FAIL fullscreen key %u\n", message);
        passed &= fullscreen() == expected;
    };
    if (passed) {
        passed &= fullscreen() == start_fullscreen;
        press(WM_KEYDOWN, VK_F11, !start_fullscreen);
        if (start_fullscreen) {
            RECT rect{};
            GetWindowRect(window, &rect);
            MONITORINFO monitor{sizeof monitor};
            GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &monitor);
            const auto centered = [&](const RECT &area) {
                const LONG dx = (rect.left + rect.right) - (area.left + area.right);
                const LONG dy = (rect.top + rect.bottom) - (area.top + area.bottom);
                return std::abs(dx) <= 1 && std::abs(dy) <= 1;
            };
            // A CI desktop's taskbar can come back after the placement was computed, so the window
            // may be centered on the whole monitor rather than on the work area it has now.
            const bool ok = centered(monitor.rcWork) || centered(monitor.rcMonitor);
            if (!ok) std::fprintf(stderr,
                "FAIL not centered window=%ld,%ld,%ld,%ld work=%ld,%ld,%ld,%ld monitor=%ld,%ld,%ld,%ld\n",
                rect.left, rect.top, rect.right, rect.bottom,
                monitor.rcWork.left, monitor.rcWork.top, monitor.rcWork.right, monitor.rcWork.bottom,
                monitor.rcMonitor.left, monitor.rcMonitor.top, monitor.rcMonitor.right, monitor.rcMonitor.bottom);
            passed &= ok;
        }
        press(WM_SYSKEYDOWN, VK_RETURN, start_fullscreen);
        press(WM_SYSKEYDOWN, VK_RETURN, !start_fullscreen);
        press(WM_KEYDOWN, VK_F11, start_fullscreen);
    }
    passed &= destroy(presenter);
    if (passed) std::puts(start_fullscreen ? "PASS F11 leaves fullscreen centered" : "PASS F11 and Alt+Enter toggle fullscreen");
    return passed;
}
#endif

#ifdef RECOMP_TEST_WORKER
// Swap's guest wait ends only once the worker has run the last frame: the error
// that frame's bad CLEAR raises is already visible when it does. Runs on both
// threaded Windows presenters (D3D11 and SDL_GPU); the inline macOS/Linux
// presenter submits synchronously with no worker queue.
static bool testOneFrameInFlight()
{
    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create in flight", recomp_d3d_presenter_create(&config, &presenter))) return false;
    bool passed = expect("in-flight tick", tick(presenter, 1));
    auto clear = clearCommand();
    clear.data.clear.z = 2.0f;
    passed &= expect("bad clear", recomp_d3d_presenter_submit(presenter, &clear));
    RecompD3dPresenterCommand present{};
    present.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
    present.data.present = {5u, 2u};
    passed &= expect("bad clear present", recomp_d3d_presenter_submit(presenter, &present));
    const auto ready_by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!recomp_d3d_presenter_present_ready(presenter) && std::chrono::steady_clock::now() < ready_by) {
        std::this_thread::yield();
    }
    clear = clearCommand();
    passed &= expect("frame ran before ready", recomp_d3d_presenter_submit(presenter, &clear),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    passed &= expect("destroy in flight", recomp_d3d_presenter_destroy(&presenter),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    if (passed) std::puts("PASS present ready waits for the last frame");
    return passed;
}
#endif

static bool testTicks()
{
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("null config", recomp_d3d_presenter_create(nullptr, &presenter),
        RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    if (!expect("create ticks", recomp_d3d_presenter_create(&config, &presenter))) return false;
    RecompD3dPresenter *second = nullptr;
    passed &= expect("singleton", recomp_d3d_presenter_create(&config, &second),
        RECOMP_D3D_PRESENTER_ALREADY_INITIALIZED);
    std::thread other([&] {
        passed &= expect("owner thread", tick(presenter, 1), RECOMP_D3D_PRESENTER_WRONG_THREAD);
        passed &= expect("flush owner", recomp_d3d_presenter_flush(presenter, true),
            RECOMP_D3D_PRESENTER_WRONG_THREAD);
    });
    other.join();
    for (uint32_t i = 1; i <= 5 && passed; ++i) passed &= expect("tick", tick(presenter, i));
    auto clear = clearCommand();
    passed &= expect("partial clear", recomp_d3d_presenter_submit(presenter, &clear));
    passed &= expect("partial release", recomp_d3d_presenter_release_memory(
        presenter, 0x00200000u, 4096u));
    passed &= expect("partial texture invalidation", recomp_d3d_presenter_invalidate_textures(
        presenter, 0x00200000u, 4096u));
    passed &= expect("publish without present", recomp_d3d_presenter_flush(presenter, false));
    passed &= expect("wait idle", recomp_d3d_presenter_flush(presenter, true));
    passed &= expect("empty wait idle", recomp_d3d_presenter_flush(presenter, true));
    // Once the host catches up, Swap's guest wait for the presenter ends.
    const auto ready_by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!recomp_d3d_presenter_present_ready(presenter) && std::chrono::steady_clock::now() < ready_by) {
        std::this_thread::yield();
    }
    if (!recomp_d3d_presenter_present_ready(presenter)) {
        std::fprintf(stderr, "FAIL present ready after idle\n");
        passed = false;
    }
    recomp_d3d_presenter_report_draw_textures();
    passed &= destroy(presenter);
    if (passed) std::puts("PASS five CLEAR/PRESENT ticks and partial shutdown");
    return passed;
}

#include "d3d_presenter_pacing_test.h"

static bool testCapturedDraw()
{
    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create draw", recomp_d3d_presenter_create(&config, &presenter))) return false;
    struct Vertex { float x, y, z, rhw; uint32_t diffuse; float u, v; };
    Vertex vertices[] = {
        {20, 20, 0.25f, 1, 0xffff8040u, 0, 0},
        {200, 20, 0.25f, 1, 0xffff8040u, 1, 0},
        {20, 200, 0.25f, 1, 0xffff8040u, 0, 1},
        {200, 200, 0.25f, 1, 0xffff8040u, 1, 1},
    };
    uint16_t indices[] = {0, 1, 2, 3};
    auto clear = clearCommand();
    bool passed = expect("draw clear", recomp_d3d_presenter_submit(presenter, &clear));
    RecompD3dPresenterCommand command{};
    command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
    auto &draw = command.data.draw;
    draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
    draw.index_count = draw.vertex_count = 4;
    draw.triangle_count = 2;
    draw.vertex_stride = sizeof(Vertex);
    draw.fvf = 0x144u;
    draw.vertex_bytes = vertices;
    draw.index_bytes = indices;
    draw.blend.color_write_mask = 15;
    passed &= expect("capture draw", recomp_d3d_presenter_submit(presenter, &command));
    // No PRESENT has published this packet, so these writes precede execution.
    std::memset(static_cast<void *>(vertices), 0xff, sizeof vertices);
    std::memset(indices, 0xff, sizeof indices);
    command = {};
    command.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
    command.data.present = {5, 1};
    passed &= expect("draw present", recomp_d3d_presenter_submit(presenter, &command));
    recomp_d3d_presenter_report_draw_textures();
    passed &= destroy(presenter);
    if (passed) std::puts("PASS captured draw survives source overwrite");
    return passed;
}

/* A cold RECOMP_SHADER_CACHE folder that nobody created yet: verifies directory
   creation, atomic disk write, extension-scoped listing and disk read-back
   without touching or deleting the warm shared cache used by other tests. */
static bool testShaderCacheIsolation()
{
    char temp[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, temp)) return false;
    const std::filesystem::path root =
        std::filesystem::path(temp) / ("recomp-shader-cache-" + std::to_string(GetCurrentProcessId()) + "-" +
            std::to_string(GetTickCount64()));
    const char *previous = std::getenv("RECOMP_SHADER_CACHE");
    const std::string saved_env = previous != nullptr ? previous : "";
    const char *previous_limit = std::getenv("RECOMP_SHADER_CACHE_LIMIT");
    const std::string saved_limit = previous_limit != nullptr ? previous_limit : "";
    struct CacheGuard {
        std::string saved;
        std::string saved_limit;
        std::filesystem::path dir;
        ~CacheGuard()
        {
            _putenv_s("RECOMP_SHADER_CACHE", saved.c_str());
            _putenv_s("RECOMP_SHADER_CACHE_LIMIT", saved_limit.c_str());
            std::error_code error;
            std::filesystem::remove_all(dir, error);
        }
    } guard{saved_env, saved_limit, root};

    const std::filesystem::path folder = root / "cache";
    _putenv_s("RECOMP_SHADER_CACHE", folder.string().c_str());
    bool passed = recompD3dShaderCacheEnabled() && recompD3dShaderCacheDir() == folder;
    const std::string key = recompD3dShaderCacheHexKey(0x123456789abcdef0ull);
    std::vector<uint8_t> out = {0xaa, 0xbb};
    if (recompD3dShaderCacheRead("spv", key.c_str(), out) || out.size() != 2u || out[0] != 0xaa) {
        std::fprintf(stderr, "FAIL cold shader cache read should miss without modifying out\n");
        passed = false;
    }
    const uint32_t payload[] = {0x07230203u, 0x44332211u};
    recompD3dShaderCacheWrite("spv", key.c_str(), payload, sizeof payload);
    std::error_code error;
    if (!std::filesystem::is_directory(folder, error)) {
        std::fprintf(stderr, "FAIL shader cache did not create its cold folder\n");
        passed = false;
    }
    std::vector<uint8_t> read_back;
    if (!recompD3dShaderCacheRead("spv", key.c_str(), read_back) ||
        read_back.size() != sizeof payload ||
        std::memcmp(read_back.data(), payload, sizeof payload) != 0) {
        std::fprintf(stderr, "FAIL shader cache read-back mismatch\n");
        passed = false;
    }
    const auto spv_keys = recompD3dShaderCacheList("spv");
    const auto dxbc_keys = recompD3dShaderCacheList("dxbc");
    if (spv_keys.size() != 1u || spv_keys[0] != key || !dxbc_keys.empty()) {
        std::fprintf(stderr, "FAIL shader cache list mismatch spv=%zu dxbc=%zu\n",
            spv_keys.size(), dxbc_keys.size());
        passed = false;
    }
    /* Pruning paths: orphan .tmp. reaping, non-hex stem preservation, and
       per-extension 64-write prune cadence. */
    {
        const std::filesystem::path prune_folder = root / "prune";
        _putenv_s("RECOMP_SHADER_CACHE", prune_folder.string().c_str());
        _putenv_s("RECOMP_SHADER_CACHE_LIMIT", "8");
        std::filesystem::create_directories(prune_folder, error);

        const std::filesystem::path stale_tmp = prune_folder / "deadbeef.spv.tmp.1.2.3";
        const std::filesystem::path fresh_tmp = prune_folder / "cafebabe.spv.tmp.1.2.4";
        const std::filesystem::path non_hex = prune_folder / "not-hex-name.spv";
        const auto writeRaw = [](const std::filesystem::path &p) {
            std::ofstream f(p, std::ios::binary | std::ios::trunc);
            const char b = 'x';
            f.write(&b, 1);
        };
        writeRaw(stale_tmp);
        writeRaw(fresh_tmp);
        writeRaw(non_hex);
        const auto now = std::filesystem::file_time_type::clock::now();
        std::filesystem::last_write_time(stale_tmp, now - std::chrono::hours(2), error);

        for (uint64_t i = 0u; i < 10u; ++i) {
            const std::string k = recompD3dShaderCacheHexKey(0x2000u + i);
            recompD3dShaderCacheWrite("dxbc", k.c_str(), payload, sizeof payload);
        }
        for (uint64_t i = 0u; i < 63u; ++i) {
            const std::string k = recompD3dShaderCacheHexKey(0x1000u + i);
            recompD3dShaderCacheWrite("spv", k.c_str(), payload, sizeof payload);
        }
        if (recompD3dShaderCacheList("spv").size() != 63u || !std::filesystem::exists(stale_tmp, error)) {
            std::fprintf(stderr, "FAIL shader cache pruned before 64th write\n");
            passed = false;
        }
        const std::string k64 = recompD3dShaderCacheHexKey(0x1000u + 63u);
        recompD3dShaderCacheWrite("spv", k64.c_str(), payload, sizeof payload);
        const auto spv_after = recompD3dShaderCacheList("spv");
        const auto dxbc_after = recompD3dShaderCacheList("dxbc");
        if (spv_after.size() != 6u || dxbc_after.size() != 10u ||
            std::filesystem::exists(stale_tmp, error) ||
            !std::filesystem::exists(fresh_tmp, error) ||
            !std::filesystem::exists(non_hex, error)) {
            std::fprintf(stderr,
                "FAIL shader cache prune spv=%zu dxbc=%zu stale_tmp=%d fresh_tmp=%d non_hex=%d\n",
                spv_after.size(), dxbc_after.size(),
                static_cast<int>(std::filesystem::exists(stale_tmp, error)),
                static_cast<int>(std::filesystem::exists(fresh_tmp, error)),
                static_cast<int>(std::filesystem::exists(non_hex, error)));
            passed = false;
        }
        _putenv_s("RECOMP_SHADER_CACHE", folder.string().c_str());
        _putenv_s("RECOMP_SHADER_CACHE_LIMIT", saved_limit.c_str());
    }
#ifndef RECOMP_TEST_D3D11
    if (recomp_shader_compiler_available()) {
        const std::filesystem::path compile_folder = root / "compile";
        _putenv_s("RECOMP_SHADER_CACHE", compile_folder.string().c_str());
#ifdef __APPLE__
        const RecompShaderTarget target = RecompShaderTarget::Msl;
        const char *ext = "msl";
#else
        const RecompShaderTarget target = RecompShaderTarget::Spirv;
        const char *ext = "spv";
#endif
        const std::string tiny_vs =
            "float4 vs_main(uint id : SV_VertexID) : SV_Position {\n"
            "  return float4(float(id & 1u), float(id >> 1u), 0.0, 1.0);\n"
            "}\n";
        RecompCompiledShader first, second;
        std::string compile_error;
        if (!recomp_shader_compile(tiny_vs, "vs_main", true, target, {}, first, compile_error) ||
            first.code.empty()) {
            std::fprintf(stderr, "FAIL isolated shader compile 1: %s\n", compile_error.c_str());
            passed = false;
        }
        const auto after_first = recompD3dShaderCacheList(ext);
        if (!std::filesystem::is_directory(compile_folder, error) || after_first.size() != 1u) {
            std::fprintf(stderr, "FAIL isolated shader compile wrote %zu entries\n", after_first.size());
            passed = false;
        }
        if (!recomp_shader_compile(tiny_vs, "vs_main", true, target, {}, second, compile_error) ||
            second.code != first.code) {
            std::fprintf(stderr, "FAIL isolated shader cache hit mismatch: %s\n", compile_error.c_str());
            passed = false;
        }
        const auto after_second = recompD3dShaderCacheList(ext);
        if (after_second != after_first) {
            std::fprintf(stderr, "FAIL isolated shader cache hit wrote extra entries\n");
            passed = false;
        }
    }
#endif
    if (passed) std::puts("PASS isolated shader cache creates folder and round-trips entries");
    return passed;
}

/* The build's precompile pass fills the cache with every boot shader a launch
   may ask for, so the boot precompile that launch runs compiles nothing new.
   A scaled 4x MSAA run picks the depth-bias variants, and one synthetic guest
   vertex program covers the program walk. Runs into the active shared cache
   so every subsequent presenter test reuses the warm shaders on disk. */
static bool testPrecompileBootShaders()
{
    std::filesystem::path fallback_root;
    std::filesystem::path folder = recompD3dShaderCacheDir();
    const bool owns_folder = folder.empty();
    if (owns_folder) {
        char temp[MAX_PATH];
        if (!GetTempPathA(MAX_PATH, temp)) return false;
        fallback_root = std::filesystem::path(temp) /
            ("recomp-precompile-" + std::to_string(GetCurrentProcessId()) + "-" +
                std::to_string(GetTickCount64()));
        folder = fallback_root / "cache";
        _putenv_s("RECOMP_SHADER_CACHE", folder.string().c_str());
    }
    struct EnvGuard {
        bool clear_cache;
        std::filesystem::path temp_dir;
        ~EnvGuard()
        {
            if (clear_cache) _putenv_s("RECOMP_SHADER_CACHE", "");
            _putenv_s("RECOMP_D3D_SCALE", "");
            _putenv_s("RECOMP_D3D_MSAA", "");
            _putenv_s("RECOMP_D3D_WIDESCREEN", "");
            if (!temp_dir.empty()) {
                std::error_code error;
                std::filesystem::remove_all(temp_dir, error);
            }
        }
    } env_guard{owns_folder, fallback_root};

    _putenv_s("RECOMP_D3D_SCALE", "2");
    _putenv_s("RECOMP_D3D_MSAA", "4");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "0");
    // One instruction writing o9, encoded as testBootProgramShaders does.
    RecompD3dBootProgram programs[1] = {};
    programs[0].fvf = 0x012u;
    programs[0].count = 1u;
    programs[0].tokens[0][1] = (11u << 21) | (2u << 9) | (2u << 13) | 0x1bu;
    programs[0].tokens[0][2] = (2u << 26) | (3u << 11) | (0x1bu << 17);
    programs[0].tokens[0][3] = (15u << 12) | (9u << 3) | 2048u | 1u;
    RecompD3dPresenterConfig boot_config = config;
    boot_config.programs = programs;
    boot_config.program_count = 1u;
    const auto entries = [&folder] {
        std::map<std::string, std::filesystem::file_time_type> found;
        std::error_code error;
        for (const auto &entry : std::filesystem::directory_iterator(folder, error))
            found.emplace(entry.path().filename().string(), entry.last_write_time());
        return found;
    };
    const unsigned compiled = d3d_backend_precompile_boot_shaders(&boot_config);
    if (compiled == 0u) std::fprintf(stderr, "FAIL the precompile compiled no boot shaders\n");
    bool passed = compiled != 0u;
    const auto before = entries();
    if (before.empty()) {
        std::fprintf(stderr, "FAIL the precompile wrote no cache entries\n");
        passed = false;
    }
    RecompD3dPresenter *presenter = nullptr;
    passed &= expect("create precompiled", d3d_backend_create(&boot_config, &presenter));
    if (presenter != nullptr) {
        // Destroy would stop the boot precompile; it must finish to prove it finds every entry.
        d3d_backend_join_precompile(presenter);
        passed &= expect("destroy precompiled", d3d_backend_destroy(&presenter));
    }
    const auto after = entries();
    if (after != before) {
        std::fprintf(stderr, "FAIL the boot precompile wrote %d new cache entries\n",
            static_cast<int>(after.size()) - static_cast<int>(before.size()));
        passed = false;
    }
    if (passed) std::puts("PASS the precompile fills the cache the boot precompile reads");
    return passed;
}

static bool testMipSampler()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "mip", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create mip sampler", d3d_backend_create(&config, &presenter));
    if (passed) {
        struct Vertex { float x, y, z, rhw; uint32_t diffuse; float u, v; };
        Vertex vertices[] = {
            {20, 20, 0.25f, 1, 0xffffffffu, 0, 0},
            {84, 20, 0.25f, 1, 0xffffffffu, 16, 0},
            {20, 84, 0.25f, 1, 0xffffffffu, 0, 16},
            {84, 84, 0.25f, 1, 0xffffffffu, 16, 16},
        };
        uint16_t indices[] = {0, 1, 2, 3};
        // One solid BC1 block per mip: red 4x4, green 2x2, blue 1x1.
        const uint32_t mips[] = {0xf800f800u, 0u, 0x07e007e0u, 0u, 0x001f001fu, 0u};
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("mip clear", d3d_backend_submit(presenter, &clear));
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x144u;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.has_texture = true;
        draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_DXT1;
        draw.texture.bits_per_pixel = 4;
        draw.texture.width = draw.texture.height = 4;
        draw.texture.mip_levels = 3;
        draw.texture.data = 0x1000u;
        draw.texture_bytes = mips;
        draw.texture_byte_count = sizeof mips;
        // Texture alpha must survive a zero material alpha and pass the test.
        draw.material_alpha_mode = RECOMP_D3D_MATERIAL_ALPHA_SELECT_TEXTURE;
        draw.depth.alpha_test_enable = true;
        draw.depth.alpha_func = RECOMP_D3D_COMPARE_GREATER;
        draw.depth.alpha_ref = 128;
        // Exceed the cache once, then revisit the four samplers below.
        for (unsigned i = 0; i < 65 && passed; ++i) {
            draw.mip_lod_bias = -8.0f + i * 0.25f;
            passed &= expect("mip cache eviction", d3d_backend_submit(presenter, &command));
        }
        const float biases[] = {0.0f, 1.25f, 1.25f, -2.0f};
        for (unsigned i = 0; i < 4 && passed; ++i) {
            draw.point_mip_filter = i == 1 || i == 3;
            draw.mip_lod_bias = biases[i];
            passed &= expect("mip draw", d3d_backend_submit(presenter, &command));
            for (auto &vertex : vertices) vertex.x += 64.0f;
        }
        for (auto &vertex : vertices) {
            vertex.x -= 256.0f;
            vertex.y += 64.0f;
            vertex.diffuse = 0x00ffffffu;
        }
        draw.material_alpha_mode = RECOMP_D3D_MATERIAL_ALPHA_SELECT_VERTEX_DIFFUSE;
        draw.material_alpha = 1.0f;
        draw.depth.alpha_func = RECOMP_D3D_COMPARE_GREATER_EQUAL;
        draw.mip_lod_bias = 0.0f;
        passed &= expect("vertex alpha discard", d3d_backend_submit(presenter, &command));
        // Lit sprites use material alpha once, with white expanded vertex alpha.
        for (auto &vertex : vertices) {
            vertex.x += 64.0f;
            vertex.u = vertex.v = 0.5f;
            vertex.diffuse = 0xffffffffu;
        }
        const uint32_t sprite_texel = 0x80ff0000u;
        draw.texture.format_byte = 0x12u;
        draw.texture.linear = true;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = draw.texture.height = draw.texture.mip_levels = 1;
        draw.texture.pitch = 4;
        draw.texture.data = 0x2000u;
        draw.texture_bytes = &sprite_texel;
        draw.texture_byte_count = sizeof sprite_texel;
        draw.material_alpha_mode = RECOMP_D3D_MATERIAL_ALPHA_MODULATE_TEXTURE;
        draw.material_alpha = 0.25f;
        draw.depth.alpha_test_enable = false;
        draw.blend.blend_enable = true;
        draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
        draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
        passed &= expect("lit sprite alpha", d3d_backend_submit(presenter, &command));
        for (auto &vertex : vertices) { vertex.x += 64.0f; vertex.diffuse = 0x00123456u; }
        draw.material_alpha_mode = RECOMP_D3D_MATERIAL_ALPHA_NONE;
        draw.texture_factor = 0x40804020u;
        draw.directional.stage_mode = true;
        draw.directional.stage[0] = draw.directional.stage[2] = 1;
        draw.directional.stage[1] = draw.directional.stage[3] = 2;
        passed &= expect("sprite texture factor", d3d_backend_submit(presenter, &command));
        for (float bias : {-16.01f, 16.0f, INFINITY, NAN}) {
            draw.mip_lod_bias = bias;
            passed &= expect("invalid mip bias", d3d_backend_submit(presenter, &command),
                RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
        }
        command = {};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        command.data.present = {5, 1};
        passed &= expect("mip present", d3d_backend_submit(presenter, &command));
        passed &= expect("destroy mip sampler", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            for (unsigned i = 0; i < 7; ++i) {
                unsigned char bgr[3]{};
                const unsigned x = i >= 4 ? 52 + 64 * (i - 4) : 52 + 64 * i;
                const unsigned y = i >= 4 ? 116 : 52;
                std::fseek(file, 54 + (240 - 1 - y) * 320 * 3 + x * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool red = bgr[2] > 245 && bgr[1] < 10 && bgr[0] < 10;
                const bool green = bgr[1] > 245 && bgr[0] < 10 && bgr[2] < 10;
                const bool blended = bgr[1] > 170 && bgr[1] < 210 &&
                    bgr[0] > 45 && bgr[0] < 85 && bgr[2] < 10;
                const bool black = bgr[0] == 0 && bgr[1] == 0 && bgr[2] == 0;
                const bool sprite = std::abs(static_cast<int>(bgr[2]) - 32) <= 1 && bgr[0] == 0 && bgr[1] == 0;
                const bool factor_sprite = std::abs(static_cast<int>(bgr[2]) - 16) <= 1 && bgr[0] == 0 && bgr[1] == 0;
                const bool pixel_ok = i == 6 ? factor_sprite : i == 5 ? sprite : i == 4 ? black : i == 1 ? green : i == 2 ? blended : red;
                if (!pixel_ok) std::fprintf(stderr, "FAIL mip pixel %u BGR=%u,%u,%u\n",
                    i, bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS mip selection, interpolation, bias, sampler cache eviction, texture alpha and vertex alpha");
    return passed;
}

/* The guest stores one swizzled surface per uncompressed mip level. A minified
   sample must read the guest's own smaller level, not a host-generated one. */
static bool testUncompressedMipChain()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "chain", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create mip chain", d3d_backend_create(&config, &presenter));
    if (passed) {
        struct Vertex { float x, y, z, rhw; uint32_t diffuse; float u, v; };
        Vertex vertices[4] = {};
        uint16_t indices[] = {0, 1, 2, 3};
        // Three guest levels, a distinct solid colour each, swizzled per level
        // and laid end to end: 16x16 red, 8x8 green, 4x4 blue.
        std::vector<uint32_t> storage(16u * 16u + 8u * 8u + 4u * 4u);
        const uint32_t colors[] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu};
        const uint32_t dims[] = {16u, 8u, 4u};
        size_t at = 0u;
        for (unsigned i = 0u; i < 3u; ++i) {
            uint32_t mask_x = 0u, mask_y = 0u;
            recomp_d3d_texture_swizzle_masks(dims[i], dims[i], &mask_x, &mask_y);
            for (uint32_t y = 0u; y < dims[i]; ++y) {
                for (uint32_t x = 0u; x < dims[i]; ++x) {
                    storage[at + recomp_d3d_texture_swizzle_offset(x, y, mask_x, mask_y)] = colors[i];
                }
            }
            at += static_cast<size_t>(dims[i]) * dims[i];
        }
        const auto quad = [&](float left, float top, float size, uint32_t byte_count, float bias) {
            const float corner[4][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
            for (unsigned i = 0u; i < 4u; ++i) {
                vertices[i] = {left + corner[i][0] * size, top + corner[i][1] * size,
                    0.25f, 1.0f, 0xffffffffu, corner[i][0], corner[i][1]};
            }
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
            draw.texture.mip_levels = 3u;
            draw.texture.data = 0x3000u;
            draw.texture_bytes = storage.data();
            draw.texture_byte_count = byte_count;
            draw.point_mip_filter = true;
            draw.mip_lod_bias = bias;
            return expect("mip chain draw", d3d_backend_submit(presenter, &command));
        };
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("mip chain clear", d3d_backend_submit(presenter, &clear));
        const uint32_t chain = static_cast<uint32_t>(storage.size() * 4u);
        // One texel per pixel red, 2.67 per pixel green and 4 per pixel blue.
        passed &= quad(20.0f, 20.0f, 16.0f, chain, 0.0f);
        passed &= quad(52.0f, 20.0f, 6.0f, chain, 0.0f);
        passed &= quad(76.0f, 20.0f, 4.0f, chain, 0.25f);
        // A span that holds only level 0 keeps the old single-level sample.
        passed &= quad(100.0f, 20.0f, 6.0f, 1024u, 0.0f);
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        command.data.present = {5u, 1u};
        passed &= expect("mip chain present", d3d_backend_submit(presenter, &command));
        passed &= expect("destroy mip chain", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            struct Sample { unsigned x, y, channel; const char *name; };
            const Sample samples[] = {
                {28u, 28u, 2u, "level 0"}, {55u, 23u, 1u, "level 1"},
                {78u, 22u, 0u, "level 2"}, {103u, 23u, 2u, "level 0 span"},
            };
            for (const Sample &sample : samples) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (240 - 1 - sample.y) * 320 * 3 + sample.x * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = bgr[sample.channel] > 245 && bgr[(sample.channel + 1u) % 3u] < 10 &&
                    bgr[(sample.channel + 2u) % 3u] < 10;
                if (!pixel_ok) std::fprintf(stderr, "FAIL mip chain %s BGR=%u,%u,%u\n",
                    sample.name, bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS uncompressed guest mip levels at minifying scales");
    return passed;
}

/* A stage change uploads more texels in one frame than the SDL_GPU backend's
   staging buffer holds, so the buffer starts again before the frame's uploads
   run. Each texture must still get its own texels. */
static bool testTextureBurst()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "burst", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create texture burst", d3d_backend_create(&config, &presenter));
    // Five 4 MiB textures, a solid colour each (BGR below), drawn 16 pixels square in a row.
    const uint32_t colors[] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, 0xffffff00u, 0xffff00ffu};
    const unsigned char bgr[][3] = {{0, 0, 255}, {0, 255, 0}, {255, 0, 0}, {0, 255, 255}, {255, 0, 255}};
    if (passed) {
        struct Vertex { float x, y, z, rhw; uint32_t diffuse; float u, v; };
        uint16_t indices[] = {0, 1, 2, 3};
        std::vector<uint32_t> texels(1024u * 1024u);
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("texture burst clear", d3d_backend_submit(presenter, &clear));
        for (unsigned i = 0u; i < 5u; ++i) {
            // The backend reads the texels during the submit, so one buffer serves every texture.
            std::fill(texels.begin(), texels.end(), colors[i]);
            const float left = 20.0f + 32.0f * i;
            const Vertex vertices[4] = {{left, 20.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
                {left + 16.0f, 20.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 0.0f},
                {left, 36.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 1.0f},
                {left + 16.0f, 36.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 1.0f}};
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
            draw.texture.width = draw.texture.height = 1024u;
            draw.texture.mip_levels = 1u;
            draw.texture.data = 0x400000u * (i + 1u);
            draw.texture_bytes = texels.data();
            draw.texture_byte_count = static_cast<uint32_t>(texels.size() * 4u);
            passed &= expect("texture burst draw", d3d_backend_submit(presenter, &command));
        }
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        command.data.present = {5u, 1u};
        passed &= expect("texture burst present", d3d_backend_submit(presenter, &command));
        passed &= expect("destroy texture burst", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            for (unsigned i = 0u; i < 5u; ++i) {
                unsigned char pixel[3]{};
                std::fseek(file, 54 + (240 - 1 - 28) * 320 * 3 + (28 + 32 * static_cast<int>(i)) * 3, SEEK_SET);
                passed &= std::fread(pixel, 1, 3, file) == 3;
                if (std::memcmp(pixel, bgr[i], 3) != 0) {
                    std::fprintf(stderr, "FAIL texture burst %u BGR=%u,%u,%u\n", i, pixel[0], pixel[1], pixel[2]);
                    passed = false;
                }
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS a frame's texture uploads beyond the staging buffer keep their texels");
    return passed;
}

#include "d3d_presenter_upscale_test.h"

static bool testPointMinMagFilter()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "point", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create point sampler", d3d_backend_create(&config, &presenter));
    if (passed) {
        struct Vertex { float x, y, z, rhw; uint32_t diffuse; float u, v; };
        // A 2x2 texture, red on the left and green on the right, magnified 32x.
        const uint32_t texels[] = {
            0xffff0000u, 0xff00ff00u,
            0xffff0000u, 0xff00ff00u,
        };
        Vertex vertices[] = {
            {20, 20, 0.25f, 1, 0xffffffffu, 0, 0},
            {84, 20, 0.25f, 1, 0xffffffffu, 2, 0},
            {20, 84, 0.25f, 1, 0xffffffffu, 0, 2},
            {84, 84, 0.25f, 1, 0xffffffffu, 2, 2},
        };
        uint16_t indices[] = {0, 1, 2, 3};
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("point clear", d3d_backend_submit(presenter, &clear));
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x144u;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.has_texture = true;
        draw.texture.format_byte = 0x12u;
        draw.texture.linear = true;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = draw.texture.height = 2;
        draw.texture.pitch = 8;
        draw.texture.data = 0x3000u;
        draw.texture_bytes = texels;
        draw.texture_byte_count = sizeof texels;
        // Point mag takes the nearest texel; the same quad drawn linearly blends.
        draw.point_mag_filter = true;
        passed &= expect("point mag draw", d3d_backend_submit(presenter, &command));
        for (auto &vertex : vertices) vertex.x += 64.0f;
        draw.point_mag_filter = false;
        passed &= expect("linear mag draw", d3d_backend_submit(presenter, &command));
        command = {};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
        command.data.present = {5, 1};
        passed &= expect("point present", d3d_backend_submit(presenter, &command));
        passed &= expect("destroy point sampler", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // x=51 and x=53 straddle the texel boundary at x=52; y=35 is mid-texel.
            const unsigned samples[][2] = {{51u, 35u}, {53u, 35u}, {115u, 35u}};
            unsigned char bgr[3][3]{};
            for (unsigned i = 0u; i < 3u; ++i) {
                std::fseek(file, 54 + (240 - 1 - samples[i][1]) * 320 * 3 + samples[i][0] * 3, SEEK_SET);
                passed &= std::fread(bgr[i], 1, 3, file) == 3;
            }
            std::fclose(file);
            const bool point_red = bgr[0][2] > 245 && bgr[0][1] < 10 && bgr[0][0] < 10;
            const bool point_green = bgr[1][1] > 245 && bgr[1][0] < 10 && bgr[1][2] < 10;
            const bool linear_blend = bgr[2][2] > 60 && bgr[2][2] < 200 &&
                bgr[2][1] > 60 && bgr[2][1] < 200 && bgr[2][0] < 10;
            if (!point_red) std::fprintf(stderr, "FAIL point mag left BGR=%u,%u,%u\n",
                bgr[0][0], bgr[0][1], bgr[0][2]);
            if (!point_green) std::fprintf(stderr, "FAIL point mag right BGR=%u,%u,%u\n",
                bgr[1][0], bgr[1][1], bgr[1][2]);
            if (!linear_blend) std::fprintf(stderr, "FAIL linear mag BGR=%u,%u,%u\n",
                bgr[2][0], bgr[2][1], bgr[2][2]);
            passed &= point_red && point_green && linear_blend;
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS point mag samples the nearest texel and linear mag still blends");
    return passed;
}

static bool testLines()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "lin", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create lines", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("lines clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z; uint32_t color; };
        Vertex vertices[2] = {{20,20.25f,0.5f,~0u}, {100,20.25f,0.5f,~0u}};
        const uint16_t indices[2] = {0,1};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.primitive_type = 2;
        draw.index_count = draw.vertex_count = 2;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x42;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.has_transform = true;
        draw.transform[0] = 2.0f / 320;
        draw.transform[5] = -2.0f / 240;
        draw.transform[10] = draw.transform[15] = 1;
        draw.transform[12] = -1;
        draw.transform[13] = 1;
        draw.blend.color_write_mask = 15;
        draw.blend.blend_enable = true;
        draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
        draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
        draw.line_antialias = true;
        draw.line_width = 1.25f;
        draw.cull_mode = RECOMP_D3D_CULL_CLOCKWISE;
        passed &= expect("fractional line", d3d_backend_submit(presenter, &command));
        for (auto &v : vertices) v.y = 40.5f;
        std::swap(vertices[0], vertices[1]);
        draw.line_width = 0.25f;
        passed &= expect("subpixel line", d3d_backend_submit(presenter, &command));
        std::swap(vertices[0], vertices[1]);
        // Near-plane clipping keeps the second half; the fully hidden line emits nothing.
        for (auto &v : vertices) v.y = 60.5f;
        vertices[0].z = -0.5f;
        draw.line_width = 1;
        passed &= expect("near crossing line", d3d_backend_submit(presenter, &command));
        for (auto &v : vertices) { v.y = 80.5f; v.z = -1; }
        passed &= expect("hidden line", d3d_backend_submit(presenter, &command));
        // A later aliased line must use the ordinary pipeline again.
        for (auto &v : vertices) { v.y = 100.5f; v.z = 0.5f; }
        draw.line_antialias = false;
        passed &= expect("ordinary line", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5,1};
        passed &= expect("lines present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy lines", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            const unsigned pixels[][3] = {{50,20,223}, {50,19,96}, {50,18,0}, {50,40,64},
                {40,60,0}, {80,60,255}, {50,80,0}, {50,100,255}};
            for (const auto &pixel : pixels) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239-pixel[1])*960 + pixel[0]*3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                for (unsigned c=0; c<3; ++c) {
                    const bool ok = std::abs(int(bgr[c])-int(pixel[2])) <= 2;
                    if (!ok) std::fprintf(stderr, "FAIL line pixel %u,%u channel=%u actual=%u expected=%u\n",
                        pixel[0], pixel[1], c, bgr[c], pixel[2]);
                    passed &= ok;
                }
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS transformed line widths, fractional alpha coverage, clipping and pipeline restore");
    return passed;
}

static bool testLighting()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "lit", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create lighting", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("lighting clear", d3d_backend_submit(presenter, &clear));
        for (unsigned i = 0; i < 24 && passed; ++i) {
            struct Vertex { float x, y, z, nx, ny, nz, u, v; };
            Vertex vertices[] = {
                {-0.1f, 0.1f, 0.5f, 0, 0, 1, 0, 0}, {0.1f, 0.1f, 0.5f, 0, 0, 1, 1, 0},
                {-0.1f, -0.1f, 0.5f, 0, 0, 1, 0, 1}, {0.1f, -0.1f, 0.5f, 0, 0, 1, 1, 1}};
            const uint16_t indices[] = {0, 1, 2, 3};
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
            draw.transform[0] = draw.transform[5] = 1.5f;
            draw.transform[10] = draw.transform[15] = 1;
            draw.transform[12] = -0.75f + 0.5f * (i % 4);
            draw.transform[13] = i < 4 ? 0.5f : -0.5f;
            draw.depth.alpha_test_enable = true;
            draw.depth.alpha_func = RECOMP_D3D_COMPARE_GREATER;
            draw.depth.alpha_ref = 128;
            auto &light = draw.directional;
            light.enabled = i != 5;
            light.stage_mode = light.normalize = true;
            light.count = 1;
            for (unsigned j = 0; j < 16; j += 5)
                light.normal_transforms[0][j] = light.world_transforms[0][j] = 1;
            const float base[] = {0.1f, 0.05f, 0.025f, 0};
            const float material[] = {0.5f, 0.25f, 0.75f, 0.75f};
            const float color[] = {0.6f, 0.8f, 0.4f, 0};
            const float ambient[] = {0.025f, 0.05f, 0.075f, 0};
            std::memcpy(light.ambient_emissive, base, sizeof base);
            std::memcpy(light.material_diffuse, material, sizeof material);
            std::memcpy(light.colors[0], color, sizeof color);
            std::memcpy(light.ambient[0], ambient, sizeof ambient);
            light.directions[0][2] = 1;
            if (i == 1) for (auto &vertex : vertices) vertex.nz = -1;
            if (i == 2 || i == 3) {
                light.world_transforms[0][14] = 1;
                light.positions[0][2] = 3.5f;
                light.positions[0][3] = 1;
                light.attenuation[0][0] = 1;
                light.attenuation[0][1] = 0.5f;
                light.attenuation[0][3] = i == 2 ? 3.0f : 1.0f;
            }
            if (i == 4 || i == 8 || i == 11) {
                if (i == 4) {
                    std::memset(light.colors, 0, sizeof light.colors);
                    std::memset(light.ambient, 0, sizeof light.ambient);
                }
                for (unsigned j = 0; j < 3; ++j)
                    light.specular[0][j] = i == 4 ? 0.2f + j * 0.1f : 0.05f + j * 0.05f;
                light.view[2] = 1;
                light.view[3] = 8;
            }
            if (i == 6) light.material_diffuse[3] = 0.25f;
            if (i == 7) {
                for (auto &vertex : vertices) { vertex.nx = 2; vertex.nz = 0; }
                light.normal_transforms[0][0] = light.normal_transforms[0][10] = 0;
                light.normal_transforms[0][2] = 1;
            }
            const bool vertex_diffuse = (i >= 9 && i < 14 && i != 11) || (i >= 16 && i < 18);
            const uint32_t base_pixel = i >= 20 ? ((i & 1u) ? 0xffc08040u : 0x00c08040u)
                : i >= 18 ? 0x000000ffu : i >= 14 ? 0x80c08040u : vertex_diffuse ? 0xc080e0ffu : 0x800000ffu;
            const uint32_t environment_pixel = i == 12 ? 0u : i == 13 ? 0xff804020u
                : vertex_diffuse ? 0x80ff8000u : 0x40ff0000u;
            if (i >= 8 && i < 14) {
                draw.transform[0] = 0.75f;
                draw.transform[12] = -5.0f / 6.0f + (i - 8) / 3.0f;
                draw.transform[13] = 0;
                draw.depth.alpha_test_enable = false;
                draw.blend.blend_enable = true;
                draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
                draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
                draw.has_texture = draw.has_reflection = draw.reflection_mesh_uv = true;
                draw.reflection_premultiplied = i >= 10;
                draw.texture.data = 0x1000u;
                draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
                draw.texture.bits_per_pixel = 32;
                draw.texture.width = draw.texture.height = 1;
                draw.texture_bytes = &base_pixel;
                draw.texture_byte_count = sizeof base_pixel;
                draw.reflection_texture = draw.texture;
                draw.reflection_texture.data = 0x2000u;
                draw.reflection_bytes = &environment_pixel;
                draw.reflection_byte_count = sizeof environment_pixel;
                std::memcpy(draw.reflection_diffuse, material, sizeof material);
            }
            if (i >= 14 && i < 18) {
                draw.transform[12] = (i & 1) ? 0.5f : -0.5f;
                draw.transform[13] = i >= 16 ? -0.85f : 0.85f;
                draw.depth.alpha_test_enable = false;
                draw.blend.blend_enable = true;
                draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
                draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
                draw.has_texture = true;
                draw.texture.data = 0x3000u;
                draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
                draw.texture.bits_per_pixel = 32;
                draw.texture.width = draw.texture.height = 1;
                draw.texture_bytes = &base_pixel;
                draw.texture_byte_count = sizeof base_pixel;
                draw.texture_factor = 0x804080c0u;
                light.stage[0] = light.stage[2] = 1;
                light.stage[1] = 2;
                light.stage[3] = i == 17 ? 1 : 2;
                if (i == 15) {
                    light.specular[0][0] = 0.2f;
                    light.specular[0][1] = 0.1f;
                    light.specular[0][2] = 0.05f;
                    light.view[2] = 1;
                    light.view[3] = 8;
                }
            }
            if (i >= 18) {
                draw.transform[12] = (i & 1) ? 0.5f : -0.5f;
                draw.transform[13] = 0.25f;
                draw.transform[5] = 0.4f;
                draw.has_texture = true;
                draw.texture.data = 0x4000u;
                draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
                draw.texture.bits_per_pixel = 32;
                draw.texture.width = draw.texture.height = 1;
                draw.texture_bytes = &base_pixel;
                draw.texture_byte_count = sizeof base_pixel;
                draw.alpha_kill = i == 19;
                light.stage[1] = light.stage[3] = 1;
            }
            if (i >= 20) {
                // SELECTARG1/2(TFACTOR) alpha ignores both texture and lit alpha.
                draw.transform[12] = -0.75f + 0.5f * (i - 20u);
                draw.transform[13] = 1.0f - 2.0f * 148.0f / 240.0f;
                draw.texture.data = 0x5000u + i * 4u;
                draw.texture_factor = i < 22 ? 0x804080c0u : 0x404080c0u;
                light.material_diffuse[3] = (i == 20 || i == 23) ? 0.125f : 0.875f;
                light.stage[0] = 1;
                light.stage[1] = light.stage[3] = 2;
                light.stage[2] = 0;
                draw.depth.alpha_func = RECOMP_D3D_COMPARE_EQUAL;
                draw.depth.alpha_ref = i < 22 ? 128 : 64;
                draw.blend.blend_enable = true;
                draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
                draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
            }
            struct DiffuseVertex { float x, y, z; uint32_t diffuse; float u, v; };
            DiffuseVertex diffuse_vertices[4]{};
            if (vertex_diffuse) {
                for (unsigned j = 0; j < 4; ++j)
                    diffuse_vertices[j] = {vertices[j].x, vertices[j].y, vertices[j].z,
                        i >= 16 ? 0x4080ffc0u : 0x8080ffc0u, vertices[j].u, vertices[j].v};
                draw.fvf = 0x142u;
                draw.vertex_stride = sizeof(DiffuseVertex);
                draw.vertex_bytes = diffuse_vertices;
                light.enabled = false;
            }
            if (i == 8) {
                draw.program_alpha_mask = true;
                passed &= expect("reflection mask overlap", d3d_backend_submit(presenter, &command),
                    RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
                draw.program_alpha_mask = false;
            }
            passed &= expect("lighting draw", d3d_backend_submit(presenter, &command));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("lighting present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy lighting", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            const int expected[][3] = {{102, 77, 108}, {26, 26, 32}, {54, 45, 67}, {6, 13, 26},
                {108, 89, 77}, {255, 0, 0}, {0, 0, 0}, {102, 77, 108}, {30, 7, 10}, {21, 39, 21},
                {33, 83, 44}, {46, 10, 48}, {36, 42, 12}, {12, 32, 32}, {12, 16, 12}, {15, 23, 25}, {12, 16, 12}, {6, 8, 6}, {102, 77, 108}, {0, 0, 0},
                {24, 32, 24}, {24, 32, 24}, {12, 16, 12}, {12, 16, 12}};
            // SRC_ALPHA over black checks reflection alpha as well as RGB. PM clamps before diffuse.
            for (unsigned i = 0; i < 24; ++i) {
                unsigned char bgr[3]{};
                const unsigned x = i >= 20 ? 40 + 80 * (i - 20) : i >= 14 ? 80 + 160 * (i & 1)
                    : i >= 8 ? (160 * (i - 8) + 80) / 3 : 40 + 80 * (i % 4);
                const unsigned y = i >= 20 ? 148 : i >= 18 ? 90 : i >= 16 ? 222 : i >= 14 ? 18 : i >= 8 ? 120 : 60 + 120 * (i / 4);
                std::fseek(file, 54 + (239 - y) * 960 + x * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                for (unsigned c = 0; c < 3; ++c) {
                    const bool pixel_ok = std::abs(int(bgr[c]) - expected[i][c]) <= 1;
                    if (!pixel_ok) std::fprintf(stderr, "FAIL lighting pixel %u channel=%u actual=%u expected=%d\n",
                        i, c, bgr[c], expected[i][c]);
                    passed &= pixel_ok;
                }
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS native lighting, normal and premultiplied reflections, stage saturation and alpha endpoints");
    return passed;
}

#include "d3d_presenter_lighting_test.h"

// mesh_uv: both blends read UV0 (coordinate mode 0), so stage 2 samples its red texel 0.
static bool testReflectionStage2(bool alpha_kill = false, bool mesh_uv = false)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "en3", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create third reflection", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("third reflection clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, nx, ny, nz, u, v; };
        const uint16_t indices[] = {0, 1, 2, 3};
        const unsigned alphas[] = {0, 128, 255};
        for (unsigned i = 0; i < 3; ++i) {
            const uint32_t base = alpha_kill && i == 0 ? 0x000000ffu : 0xff0000ffu;
            const uint32_t environment = alpha_kill ? (i == 1 ? 0x00ff0000u : 0xffff0000u) : 0x80ff0000u;
            const float left = -1.0f + i * (2.0f / 3.0f), right = left + 2.0f / 3.0f;
            const Vertex vertices[] = {{left,1,0.5f,0,0,1,0,0}, {right,1,0.5f,0,0,1,0,0},
                {left,-1,0.5f,0,0,1,0,0}, {right,-1,0.5f,0,0,1,0,0}};
            const uint32_t third[] = {0xffff0000u, (alphas[i] << 24) | 0x0000ff00u};
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4;
            draw.triangle_count = 2;
            draw.vertex_stride = sizeof(Vertex);
            draw.vertex_bytes = vertices;
            draw.index_bytes = indices;
            draw.fvf = 0x112u;
            draw.has_transform = true;
            draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1;
            draw.blend.color_write_mask = 15;
            draw.blend.blend_enable = !alpha_kill;
            draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
            draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
            draw.has_texture = draw.has_reflection = true;
            draw.reflection_stage2 = !alpha_kill;
            draw.reflection_mesh_uv = draw.reflection_stage2_mesh_uv = mesh_uv;
            draw.alpha_kill = draw.reflection_alpha_kill = alpha_kill;
            draw.texture.data = 0x1000u;
            draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
            draw.texture.bits_per_pixel = 32;
            draw.texture.width = draw.texture.height = draw.texture.mip_levels = 1;
            draw.texture_bytes = &base;
            draw.texture_byte_count = sizeof base;
            draw.reflection_texture = draw.texture;
            draw.reflection_texture.data = 0x2000u;
            draw.reflection_bytes = &environment;
            draw.reflection_byte_count = sizeof environment;
            draw.reflection_diffuse[0] = draw.reflection_diffuse[3] = 0.5f;
            draw.reflection_diffuse[1] = 0.75f;
            draw.reflection_diffuse[2] = 0.25f;
            draw.reflection_world_view[0] = draw.reflection_world_view[5] =
                draw.reflection_world_view[10] = draw.reflection_world_view[15] = 1;
            std::memcpy(draw.reflection_normal, draw.reflection_world_view, sizeof draw.reflection_normal);
            draw.reflection_transform[12] = draw.reflection_transform[13] = 0.25f;
            draw.reflection_stage2_texture = draw.texture;
            // Refill the same guest storage: alpha 0 -> 128 must invalidate the cached view.
            draw.reflection_stage2_texture.data = 0x3000u;
            draw.reflection_stage2_texture.width = 2;
            draw.reflection_stage2_bytes = third;
            draw.reflection_stage2_byte_count = sizeof third;
            draw.reflection_stage2_address_u = draw.reflection_stage2_address_v = 3;
            draw.reflection_stage2_point_mip_filter = true;
            draw.reflection_stage2_mip_lod_bias = -511.0f / 256.0f;
            // Own TEXTURE2 clamps to green; TEXTURE1, UV0 or WRAP would sample red.
            draw.reflection_stage2_transform[12] = 1.25f;
            draw.reflection_stage2_transform[13] = 0.25f;
            passed &= expect("third reflection draw", d3d_backend_submit(presenter, &command));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("third reflection present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy third reflection", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            const int expected[3][3] = {{8,0,16}, {4,24,8}, {0,96,0}};
            const int killed[3][3] = {{0,0,0}, {0,0,0}, {0,0,128}};
            const int mesh[3] = {0, 0, 64};
            for (unsigned i = 0; i < 3; ++i) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - 120) * 960 + (53 + 107 * i) * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                for (unsigned c = 0; c < 3; ++c) {
                    const int value = alpha_kill ? killed[i][c] : mesh_uv ? mesh[c] : expected[i][c];
                    const bool ok = std::abs(int(bgr[c]) - value) <= 1;
                    if (!ok) std::fprintf(stderr, "FAIL third reflection pixel %u channel=%u actual=%u expected=%d\n",
                        i, c, bgr[c], value);
                    passed &= ok;
                }
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    return passed;
}

// texgen: stage 0 samples the base at generated coordinates (TEXTURE0 matrix)
// while the half-alpha environment keeps mesh UV, as the fight's chrome does.
// uv_transform: no reflection; UV0 is (u, v, 1, 0) times TEXTURE0.
// stage1_texgen: with texgen, stage 1 also generates through its own TEXTURE1 matrix.
// color_only: stage 1 keeps CURRENT alpha, so quarter base alpha survives the opaque environment.
static bool testReflectionAddress(bool texgen, bool uv_transform = false, bool skip_diffuse = false,
    bool stage1_texgen = false, float skin_weight = -1.0f, bool color_only = false)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "env", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create reflection", d3d_backend_create(&config, &presenter));
    if (passed) {
        struct Vertex { float x, y, z, nx, ny, nz, u, v; };
        const Vertex vertices[] = {
            {-1, 1, 0.5f, 0, 0, 1, 0, 0}, {1, 1, 0.5f, 0, 0, 1, 2, 0},
            {-1, -1, 0.5f, 0, 0, 1, 0, 1}, {1, -1, 0.5f, 0, 0, 1, 2, 1}};
        struct SkinVertex { float x, y, z, weight, nx, ny, nz, u, v; };
        SkinVertex skinned[4];
        for (unsigned i = 0; i < 4; ++i) {
            const auto &v = vertices[i];
            skinned[i] = {v.x, v.y, v.z, skin_weight, v.nx, v.ny, v.nz, v.u, v.v};
        }
        const uint16_t indices[] = {0, 1, 2, 3};
        const uint32_t base_pixels[2] = {color_only ? 0x400000ffu : 0xff0000ffu, 0xffffff00u};
        const uint32_t environment[2] = {texgen ? 0x80ff0000u : 0xffff0000u,
            texgen ? 0x8000ff00u : 0xff00ff00u};
        const float white[] = {1, 1, 1, 1};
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
        draw.has_texture = draw.has_reflection = draw.reflection_mesh_uv = true;
        draw.texture.data = 0x1000u;
        draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = draw.texture.height = 1;
        draw.texture_bytes = base_pixels;
        draw.texture_byte_count = sizeof base_pixels[0];
        draw.reflection_texture = draw.texture;
        draw.reflection_texture.data = 0x2000u;
        draw.reflection_texture.width = 2;
        draw.reflection_bytes = environment;
        draw.reflection_byte_count = sizeof environment;
        draw.reflection_address_u = draw.reflection_address_v = 3u;
        std::memcpy(draw.reflection_diffuse, white, sizeof white);
        if (skip_diffuse) {
            // A stage-2 pass-through leaves the blend unmodulated: grey diffuse must not dim it.
            const float grey[] = {0.5f, 0.5f, 0.5f, 1};
            std::memcpy(draw.reflection_diffuse, grey, sizeof grey);
            draw.reflection_skip_diffuse = true;
        }
        if (texgen) {
            draw.texture.width = 2;
            draw.texture_byte_count = sizeof base_pixels;
            draw.texgen_reflection = true;
            draw.reflection_world_view[0] = draw.reflection_world_view[5] = 1;
            draw.reflection_world_view[10] = draw.reflection_world_view[15] = 1;
            std::memcpy(draw.reflection_normal, draw.reflection_world_view, sizeof draw.reflection_normal);
            // Every generated coordinate lands on the yellow base texel.
            draw.reflection_transform[12] = 0.75f;
            draw.reflection_transform[13] = 0.25f;
            draw.reflection_transform[15] = 1;
        }
        if (stage1_texgen) {
            // Base U -0.25 wraps to yellow; environment U 0.75 picks green, and TEXTURE0
            // or an ungenerated (0, 0) coordinate would clamp to red.
            draw.reflection_mesh_uv = false;
            draw.reflection_transform[12] = -0.25f;
            draw.reflection_stage1_transform[12] = 0.75f;
            draw.reflection_stage1_transform[13] = 0.25f;
            draw.reflection_stage1_transform[15] = 1;
        }
        if (uv_transform) {
            draw.texgen_reflection = draw.has_reflection = draw.reflection_mesh_uv = false;
            draw.texture_transform_uv = true;
            std::memset(draw.reflection_transform, 0, sizeof draw.reflection_transform);
            draw.reflection_transform[0] = draw.reflection_transform[5] = 1;
            // The third row translates 2D coordinates; the fourth must not.
            draw.reflection_transform[8] = 0.5f;
            draw.reflection_transform[12] = 0.125f;
        }
        if (skin_weight >= 0.0f) {
            draw.fvf = 0x116u;
            draw.vertex_bytes = skinned;
            draw.vertex_stride = sizeof(SkinVertex);
            draw.blend_weight_count = 1u;
            std::memcpy(draw.blend_transforms[0], draw.transform, sizeof draw.transform);
            draw.reflection_mesh_uv = false;
            draw.reflection_normalize = true;
            // Endpoint eyes (1,0,1), (-1,0,1) and normals Z, X reflect right.
            // Their equal-weight blend reflects left; either missing blend fails.
            draw.reflection_world_view[12] = draw.reflection_world_view[14] = 1;
            draw.reflection_blend_world_view[0][12] = -1;
            draw.reflection_blend_world_view[0][14] = 1;
            draw.reflection_normal[10] = 1;
            draw.reflection_blend_normal[0][8] = 1;
            draw.reflection_transform[0] = draw.reflection_transform[12] = 0.5f;
            draw.reflection_transform[13] = 0.25f;
        }
        if (color_only) {
            draw.reflection_color_only = true;
            draw.blend.blend_enable = true;
            draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
            draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
            auto clear = clearCommand();
            clear.data.clear.color = 0xff000000u;
            passed &= expect("color-only reflection clear", d3d_backend_submit(presenter, &clear));
        }
        passed &= expect("clamped reflection draw", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("reflection present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy reflection", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // U 0.25 samples the red texel; U 1.25 clamps to green (WRAP would give red).
            // With texgen, yellow base halves with them (mesh UV would give blue base).
            const unsigned xs[] = {40, 200};
            for (unsigned i = 0; i < 2; ++i) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - 120) * 960 + xs[i] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                // U 0.25 and 1.25 move to the yellow texel centre (0.75, wrapping).
                const bool pixel_ok = skin_weight >= 0.0f
                    ? bgr[0] < 10 && (skin_weight == 0.5f
                        ? bgr[2] > 245 && bgr[1] < 10 : bgr[1] > 245 && bgr[2] < 10)
                    : color_only ? bgr[0] < 10 && std::abs(int(bgr[2 - i]) - 64) <= 2 && bgr[1 + i] < 10
                    : uv_transform ? bgr[2] > 245 && bgr[1] > 245 && bgr[0] < 10
                    : stage1_texgen
                    ? bgr[0] < 10 && bgr[1] > 250 && std::abs(int(bgr[2]) - 128) <= 3
                    : texgen
                    ? bgr[0] < 10 && std::abs(int(bgr[2 - i]) - 255) <= 3 && std::abs(int(bgr[1 + i]) - 128) <= 3
                    : i == 0 ? bgr[2] > 245 && bgr[1] < 10 : bgr[1] > 245 && bgr[2] < 10;
                if (!pixel_ok) std::fprintf(stderr, "FAIL reflection address pixel %u BGR=%u,%u,%u\n",
                    i, bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts(skin_weight >= 0.0f ? "PASS skinned reflection eye, normal and remainder weights"
        : color_only ? "PASS color-only reflection blend keeps stage-0 alpha"
        : stage1_texgen ? "PASS both stages generate through their own texture matrices"
        : skip_diffuse ? "PASS reflection stage-2 pass-through skips the final diffuse"
        : uv_transform ? "PASS stage-0 texture matrix translates 2D UV by its third row"
        : texgen ? "PASS stage-0 texgen pairs with a mesh-UV reflection blend"
        : "PASS reflection texture samples with its own stage address mode");
    return passed;
}

static bool testScreenSpaceOffsetAndScissor()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "off", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create screen offset", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("offset clear", d3d_backend_submit(presenter, &clear));
        const float offsets[][2] = {{12, 10}, {-12, -10}, {20, -14}, {-20, 14}};
        const uint16_t indices[] = {0, 1, 2, 3};
        for (unsigned i = 0; i < 4 && passed; ++i) {
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4;
            draw.triangle_count = 2;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15;
            std::memcpy(draw.screen_space_offset, offsets[i], sizeof offsets[i]);
            struct ScreenVertex { float x, y, z, rhw; uint32_t diffuse; };
            ScreenVertex screen[] = {{20, 20, 0.25f, 0.5f, 0xffffffffu}, {28, 20, 0.25f, 0.25f, 0xffffffffu},
                {20, 28, 0.25f, 0.5f, 0xffffffffu}, {28, 28, 0.25f, 0.25f, 0xffffffffu}};
            struct BlendVertex { float x, y, z, weights[3]; uint32_t diffuse; };
            const BlendVertex blended[] = {{-0.5f, 1, 0.5f, {0.1f, 0.2f, 0.3f}, 0xffffffffu},
                {0.5f, 1, 0.5f, {0.1f, 0.2f, 0.3f}, 0xffffffffu},
                {-0.5f, -1, 0.5f, {0.1f, 0.2f, 0.3f}, 0xffffffffu},
                {0.5f, -1, 0.5f, {0.1f, 0.2f, 0.3f}, 0xffffffffu}};
            struct Vertex { float x, y, z; uint32_t diffuse; };
            const Vertex vertices[] = {{-0.05f, 0.1f, 0.5f, 0xffffffffu}, {0.05f, 0.1f, 0.5f, 0xffffffffu},
                {-0.05f, -0.1f, 0.5f, 0xffffffffu}, {0.05f, -0.1f, 0.5f, 0xffffffffu}};
            if (i < 2) {
                if (i == 1) for (auto &vertex : screen) vertex.x += 60;
                draw.fvf = 0x44u;
                draw.vertex_stride = sizeof(ScreenVertex);
                draw.vertex_bytes = screen;
            } else {
                draw.has_transform = true;
                if (i == 2) {
                    draw.fvf = 0x4au;
                    draw.vertex_stride = sizeof(BlendVertex);
                    draw.vertex_bytes = blended;
                    draw.blend_weight_count = 3;
                    draw.transform[0] = -0.7f;
                    draw.transform[3] = 1.5f;
                    draw.transform[5] = 0.1f;
                    draw.transform[10] = 1;
                    draw.transform[12] = -1;
                    draw.transform[15] = 2;
                    for (auto &transform : draw.blend_transforms)
                        std::memcpy(transform, draw.transform, sizeof draw.transform);
                } else {
                    draw.fvf = 0x42u;
                    draw.vertex_stride = sizeof(Vertex);
                    draw.vertex_bytes = vertices;
                    for (unsigned j = 0; j < 16; j += 5) draw.transform[j] = 1;
                    const float viewport[] = {160, 80, 160, 120, 0, 1};
                    std::memcpy(draw.viewport, viewport, sizeof viewport);
                }
            }
            passed &= expect("screen offset draw", d3d_backend_submit(presenter, &command));
            if (i == 0) {
                for (unsigned axis = 0; axis < 2; ++axis) {
                    for (float invalid : {INFINITY, NAN}) {
                        draw.screen_space_offset[axis] = invalid;
                        passed &= expect("nonfinite screen offset", d3d_backend_submit(presenter, &command),
                            RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
                    }
                    draw.screen_space_offset[axis] = offsets[i][axis];
                }
                const float program_vertices[4][8]{};
                RecompD3dVertexProgram program{};
                program.tokens[0][3] = 1; // One synthetic terminating NOP.
                program.constants[58][0] = program.constants[58][1] = program.constants[58][2] = 1;
                draw.fvf = 0x112u;
                draw.vertex_stride = sizeof program_vertices[0];
                draw.vertex_bytes = program_vertices;
                draw.program_count = 1;
                draw.program = &program;
                draw.screen_space_offset[0] = draw.screen_space_offset[1] = 0;
                passed &= expect("zero program screen offset", d3d_backend_submit(presenter, &command));
                draw.screen_space_offset[0] = 0.5f;
                passed &= expect("unsupported program screen offset", d3d_backend_submit(presenter, &command),
                    RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
            }
        }
        struct ScreenVertex { float x, y, z, rhw; uint32_t diffuse; };
        ScreenVertex vertices[] = {{20, 180, 0.25f, 1, 0xffffffffu}, {148, 180, 0.25f, 1, 0xffffffffu},
            {20, 236, 0.25f, 1, 0xffffffffu}, {148, 236, 0.25f, 1, 0xffffffffu}};
        RecompD3dPresenterCommand clipped{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = clipped.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.fvf = 0x44u;
        draw.vertex_stride = sizeof(ScreenVertex);
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.screen_space_offset[0] = 8;
        draw.screen_space_offset[1] = 4;
        draw.has_scissor = true;
        const int32_t scissor[] = {40, 192, 100, 216};
        std::memcpy(draw.scissor, scissor, sizeof scissor);
        passed &= expect("scissor draw", d3d_backend_submit(presenter, &clipped));
        draw.scissor[2] = 39;
        passed &= expect("inverted scissor", d3d_backend_submit(presenter, &clipped),
            RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
        draw.scissor[2] = 100;
        draw.has_scissor = false;
        for (auto &vertex : vertices) vertex.x += 152;
        passed &= expect("scissor disabled draw", d3d_backend_submit(presenter, &clipped));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("offset present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy offset", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // Offset positions move; scissor edges stay absolute and exclude right/bottom.
            const unsigned pixels[][3] = {{34, 32, 255}, {22, 22, 0}, {70, 12, 255}, {82, 22, 0},
                {98, 106, 255}, {80, 120, 0}, {106, 106, 0}, {220, 154, 255}, {240, 140, 0},
                {40, 192, 255}, {99, 215, 255}, {39, 200, 0}, {100, 200, 0}, {60, 191, 0}, {60, 216, 0},
                {200, 200, 255}, {280, 224, 255}};
            for (const auto &pixel : pixels) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - pixel[1]) * 960 + pixel[0] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = bgr[0] == pixel[2] && bgr[1] == pixel[2] && bgr[2] == pixel[2];
                if (!pixel_ok) std::fprintf(stderr, "FAIL offset/scissor pixel (%u,%u) BGR=%u,%u,%u expected=%u\n",
                    pixel[0], pixel[1], bgr[0], bgr[1], bgr[2], pixel[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS screen-space offsets, XYZRHW, blended transforms, clip W, subviewport and scissor reset");
    return passed;
}

static bool testBrightPass()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "brt", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create bright pass", d3d_backend_create(&config, &presenter));
    if (passed) {
        // 3x3 tiles: red 0.75 with a 1.0 centre, green 0.9, blue 0.5 (below threshold).
        uint32_t texels[9 * 9];
        for (unsigned y = 0; y < 9; ++y)
            for (unsigned x = 0; x < 9; ++x)
                texels[y * 9 + x] = (x % 3 == 1 && y % 3 == 1 ? 0xffff0000u : 0xffbf0000u) | 0xe580u;
        struct Vertex { float x, y, z, rhw, u, v; };
        const Vertex vertices[] = {{40, 40, 0, 1, 0, 0}, {43, 40, 0, 1, 9, 0},
            {40, 43, 0, 1, 0, 9}, {43, 43, 0, 1, 9, 9}};
        const uint16_t indices[] = {0, 1, 2, 3};
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("bright clear", d3d_backend_submit(presenter, &clear));
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x104u;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        // The game's -0.5 offset puts each output centre on its tile's middle texel.
        draw.screen_space_offset[0] = draw.screen_space_offset[1] = -0.5f;
        draw.address_u = draw.address_v = 3;
        draw.has_texture = true;
        draw.texture.format_byte = 0x12u;
        draw.texture.linear = true;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = draw.texture.height = 9;
        draw.texture.pitch = 36;
        draw.texture.mip_levels = 1;
        draw.texture.data = 0x2000u;
        draw.texture_bytes = texels;
        draw.texture_byte_count = sizeof texels;
        draw.bright_pass = true;
        draw.bright_pass_threshold = 0x1a1a1a1au;
        passed &= expect("bright pass draw", d3d_backend_submit(presenter, &command));
        draw.four_tap_filter = true;
        passed &= expect("bright pass excludes four tap", d3d_backend_submit(presenter, &command),
            RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
        // Four texel-centred taps of a 2x2 texture: red 0.6, 0.3, 0.9, 0; green 1.
        const uint32_t taps[] = {0xff99ff00u, 0xff4dff00u, 0xffe6ff00u, 0xff00ff00u};
        struct TapVertex { float x, y, z, rhw, uv[8]; };
        TapVertex quad[4]{};
        for (unsigned i = 0; i < 4; ++i) {
            quad[i] = {100.0f + (i & 1) * 8, 40.0f + (i >> 1) * 8, 0, 1,
                {0.5f, 0.5f, 1.5f, 0.5f, 0.5f, 1.5f, 1.5f, 1.5f}};
        }
        RecompD3dPresenterCommand tap{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &filter = tap.data.draw;
        filter.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        filter.index_count = filter.vertex_count = 4;
        filter.triangle_count = 2;
        filter.vertex_stride = sizeof(TapVertex);
        filter.fvf = 0x404u;
        filter.vertex_bytes = quad;
        filter.index_bytes = indices;
        filter.blend.color_write_mask = 15;
        filter.has_texture = true;
        filter.texture = draw.texture;
        filter.texture.width = filter.texture.height = 2;
        filter.texture.pitch = 8;
        filter.texture.data = 0x3000u;
        filter.texture_bytes = taps;
        filter.texture_byte_count = sizeof taps;
        filter.four_tap_filter = true;
        // Identity variant: 1/3 and 1/6 weights; doubled variant: 0x40 weights, x2 then /2.
        const uint32_t weights[2][2] = {{0x55555555u, 0x2b2b2b2bu}, {0x40404040u, 0x40404040u}};
        for (unsigned v = 0; v < 2 && passed; ++v) {
            for (unsigned i = 0; i < 4; ++i) filter.four_tap_factors[i] = weights[v][i & 1];
            filter.four_tap_scale = v ? 2.0f : 1.0f;
            filter.four_tap_sum_scale = v ? 0.5f : 1.0f;
            passed &= expect("four tap draw", d3d_backend_submit(presenter, &tap));
            for (auto &vertex : quad) vertex.x += 20;
        }
        // Composite: 2 * texture * 0.8, saturating at red 0.75 and keeping green 0.5 -> 0.8.
        const uint32_t composite_texel = 0xffbf8000u;
        RecompD3dPresenterCommand composite = command;
        auto &mod = composite.data.draw;
        mod.bright_pass = mod.four_tap_filter = false;
        mod.texture.width = mod.texture.height = 1;
        mod.texture.pitch = 4;
        mod.texture.data = 0x4000u;
        mod.texture_bytes = &composite_texel;
        mod.texture_byte_count = sizeof composite_texel;
        mod.texture_factor = 0xccccccccu;
        mod.texture_factor_color_scale = 2u;
        mod.material_alpha_mode = RECOMP_D3D_MATERIAL_ALPHA_SELECT_DIFFUSE;
        mod.material_alpha = 1.0f;
        Vertex composite_quad[4];
        std::memcpy(composite_quad, vertices, sizeof vertices);
        for (auto &vertex : composite_quad) { vertex.x += 100; vertex.u = vertex.v = 0.5f; }
        mod.vertex_bytes = composite_quad;
        passed &= expect("modulate2x draw", d3d_backend_submit(presenter, &composite));
        // Trail strips: 1x texture * factor, red 0.6 and green 0.4.
        mod.texture_factor_color_scale = 0u;
        mod.texture_factor_modulate = true;
        Vertex trail_quad[4];
        std::memcpy(trail_quad, composite_quad, sizeof composite_quad);
        for (auto &vertex : trail_quad) vertex.x += 40;
        mod.vertex_bytes = trail_quad;
        passed &= expect("modulate draw", d3d_backend_submit(presenter, &composite));
        // 4x color clamps red and leaves alpha independent of the factor's zero alpha.
        mod.texture_factor_modulate = false;
        mod.texture_factor_color_scale = 4u;
        mod.texture_factor = 0x00663300u;
        mod.depth.alpha_test_enable = true;
        mod.depth.alpha_func = RECOMP_D3D_COMPARE_GREATER;
        mod.depth.alpha_ref = 128u;
        for (auto &vertex : trail_quad) vertex.x += 40;
        passed &= expect("modulate4x draw", d3d_backend_submit(presenter, &composite));
        mod.texture_factor_color_scale = 3u;
        passed &= expect("invalid color scale", d3d_backend_submit(presenter, &composite),
            RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
        // Luminance tint: l = 0.298 + 0.588 * 0.502 = 0.593 times (1, 0.5, 0).
        const uint32_t tint_texel = 0xffff8000u;
        mod.texture_factor_color_scale = 0u;
        mod.depth.alpha_test_enable = false;
        mod.texture_bytes = &tint_texel;
        mod.texture_byte_count = sizeof tint_texel;
        mod.texture.data = 0x5000u;
        mod.luminance_tint = true;
        mod.luminance_tint_factors[0] = 0x004c961du;
        mod.luminance_tint_factors[1] = 0xffff8000u;
        for (auto &vertex : trail_quad) vertex.x += 40;
        passed &= expect("luminance tint draw", d3d_backend_submit(presenter, &composite));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("bright present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy bright pass", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // Gaussian red 0.8125 -> 107; linear 1.0 would give 203, a box filter 90.
            const unsigned pixels[][5] = {{40, 40, 107, 152, 0}, {42, 41, 107, 152, 0}, {43, 43, 0, 0, 0},
                {104, 44, 141, 255, 0}, {124, 44, 115, 255, 0}, {141, 41, 255, 204, 0}, {181, 41, 153, 102, 0}, {221, 41, 255, 102, 0},
                {261, 41, 151, 76, 0}};
            for (const auto &pixel : pixels) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - pixel[1]) * 960 + pixel[0] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = std::abs(bgr[2] - static_cast<int>(pixel[2])) <= 2 &&
                    std::abs(bgr[1] - static_cast<int>(pixel[3])) <= 2 && bgr[0] == pixel[4];
                if (!pixel_ok) std::fprintf(stderr, "FAIL bright pixel (%u,%u) BGR=%u,%u,%u\n",
                    pixel[0], pixel[1], bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS Gaussian-cubic bright pass, four-tap filters, 2x/4x composites and luminance tint");
    return passed;
}

// DOT_ST distortion: t2 is read at (dot(uv1, uv2.x; n), dot(uv2.y, uv3; n)) with n the signed t0 texel.
static bool testDistortion()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "dst", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create distortion", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("distortion clear", d3d_backend_submit(presenter, &clear));
        // Normal texel (255, 128, 128) is n = (1, 0, 0); ZERO_TO_ONE would give (1, 0.5, 0.5).
        const uint32_t normal = 0xffff8080u;
        const uint32_t scene[2] = {0xffff0000u, 0xff00ff00u};
        struct Vertex { float x, y, z, rhw, uv[8]; };
        const uint16_t indices[] = {0, 1, 2, 3};
        // Quad A reads s = 0.5 (red; unsigned n would add 2 and clamp to green), quad B s = 1.5 (green).
        const float s[2] = {0.5f, 1.5f};
        for (unsigned q = 0; q < 2 && passed; ++q) {
            Vertex quad[4]{};
            for (unsigned i = 0; i < 4; ++i)
                quad[i] = {40.0f + q * 160 + (i & 1) * 20, 100.0f + (i >> 1) * 40, 0, 1,
                    {0.5f, 0.5f, s[q], 4, 0, 0.5f, 4, 4}};
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4;
            draw.triangle_count = 2;
            draw.vertex_stride = sizeof(Vertex);
            draw.fvf = 0x404u;
            draw.vertex_bytes = quad;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15;
            draw.address_u = draw.address_v = 3;
            draw.has_texture = true;
            draw.texture.format_byte = 0x12u;
            draw.texture.linear = true;
            draw.texture.bits_per_pixel = 32;
            draw.texture.width = 2;
            draw.texture.height = 1;
            draw.texture.pitch = 8;
            draw.texture.mip_levels = 1;
            draw.texture.data = 0x2000u;
            draw.texture_bytes = scene;
            draw.texture_byte_count = sizeof scene;
            draw.reflection_texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
            draw.reflection_texture.bits_per_pixel = 32;
            draw.reflection_texture.width = draw.reflection_texture.height = 1;
            draw.reflection_texture.mip_levels = 1;
            draw.reflection_texture.data = 0x3000u;
            draw.reflection_bytes = &normal;
            draw.reflection_byte_count = sizeof normal;
            draw.reflection_address_u = draw.reflection_address_v = 3;
            draw.distortion = true;
            passed &= expect("distortion draw", d3d_backend_submit(presenter, &command));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("distortion present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy distortion", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            const unsigned xs[] = {50, 210};
            for (unsigned i = 0; i < 2; ++i) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - 120) * 960 + xs[i] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = bgr[0] < 10 && (i == 0 ? bgr[2] > 245 && bgr[1] < 10 : bgr[1] > 245 && bgr[2] < 10);
                if (!pixel_ok) std::fprintf(stderr, "FAIL distortion pixel %u BGR=%u,%u,%u\n",
                    i, bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS DOT_ST distortion reads the scene at signed normal dot products");
    return passed;
}

// Stage-effect overlays: unlit SELECTARG1(TEXTURE) over diffuse, texture-factor
// alpha, a stage-1 UV1 alpha mask with ALPHAKILL, and projected camera-space texgen.
static bool testStageEffect()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "eff", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create stage effect", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("effect clear", d3d_backend_submit(presenter, &clear));
        const uint16_t indices[] = {0, 1, 2, 3};
        const uint32_t green = 0xff00ff00u;
        // Pass 2 is FUN_0027be10's kill-only mask over UV0 (FVF 0x144).
        const uint32_t masks[3][2] = {{0xff000000u, 0x80000000u}, {0xff000000u, 0x00000000u},
            {0x80000000u, 0x00000000u}};
        struct Screen { float x, y, z, rhw; uint32_t diffuse; float u0, v0, u1, v1; };
        for (unsigned pass = 0; pass < 3 && passed; ++pass) {
            Screen quad[4];
            for (unsigned i = 0; i < 4; ++i)
                quad[i] = {20.0f + pass * 60 + (i & 1) * 40, 20.0f + (i >> 1) * 40, 0, 1, 0xffff0000u,
                    pass == 2 ? float(i & 1) : 0.5f, 0.5f, pass == 2 ? 0.5f : float(i & 1), 0.5f};
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4;
            draw.triangle_count = 2;
            draw.vertex_stride = sizeof(Screen);
            draw.fvf = pass == 2 ? 0x144u : 0x244u;
            draw.vertex_bytes = quad;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15;
            draw.blend.blend_enable = pass != 1;
            draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
            draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
            draw.blend.op = RECOMP_D3D_BLEND_OP_ADD;
            draw.address_u = draw.address_v = 3;
            draw.has_texture = true;
            draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
            draw.texture.bits_per_pixel = 32;
            draw.texture.width = draw.texture.height = 1;
            draw.texture.mip_levels = 1;
            draw.texture.data = 0x1000u;
            draw.texture_bytes = &green;
            draw.texture_byte_count = sizeof green;
            draw.reflection_texture = draw.texture;
            draw.reflection_texture.width = 2;
            draw.reflection_texture.data = 0x2000u + pass * 0x100u;
            draw.reflection_bytes = masks[pass];
            draw.reflection_byte_count = sizeof masks[pass];
            draw.reflection_address_u = draw.reflection_address_v = 3;
            draw.directional.stage_mode = true;
            draw.directional.stage[0] = draw.directional.stage[3] = 1;
            draw.texture_factor = 0x80ffffffu;
            draw.modulate_texture_factor_alpha = true;
            draw.stage1_alpha_mask = draw.stage1_alpha_kill = true;
            draw.stage1_kill_only = pass == 2;
            passed &= expect("masked overlay draw", d3d_backend_submit(presenter, &command));
        }
        // Eight texels, red then green; s / q = (x + 1) / 2 across the screen.
        uint32_t strip[8];
        for (unsigned i = 0; i < 8; ++i) strip[i] = i < 4 ? 0xffff0000u : 0xff00ff00u;
        struct World { float x, y, z; uint32_t diffuse; float u, v; };
        // The lower half of the screen; the overlays stay above it.
        const World quad[] = {{-1, 0, 0.5f, 0xff0000ffu, 0, 0}, {1, 0, 0.5f, 0xff0000ffu, 0, 0},
            {-1, -1, 0.5f, 0xff0000ffu, 0, 0}, {1, -1, 0.5f, 0xff0000ffu, 0, 0}};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof(World);
        draw.fvf = 0x142u;
        draw.vertex_bytes = quad;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.has_transform = true;
        draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1;
        draw.address_u = draw.address_v = 3;
        draw.has_texture = true;
        draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = 8;
        draw.texture.height = 1;
        draw.texture.mip_levels = 1;
        draw.texture.data = 0x3000u;
        draw.texture_bytes = strip;
        draw.texture_byte_count = sizeof strip;
        draw.texgen_projected = true;
        draw.reflection_world_view[0] = draw.reflection_world_view[5] = 1;
        draw.reflection_world_view[10] = draw.reflection_world_view[15] = 1;
        // s = x + 2z, t = 2z, q = 4z: with z = 0.5, q = 2 and only the divide maps s into [0, 1].
        draw.reflection_transform[0] = 1;
        draw.reflection_transform[8] = 2;
        draw.reflection_transform[9] = 2;
        draw.reflection_transform[10] = 4;
        draw.reflection_transform[15] = 1;
        draw.directional.stage_mode = true;
        draw.directional.stage[0] = draw.directional.stage[2] = draw.directional.stage[3] = 1;
        draw.texture_factor = 0xffffffffu;
        draw.modulate_texture_factor_alpha = true;
        // 0x257ee0's ADD stages: slot 1 adds (64, 64), an unbound stage passes, slot 2 adds 16 red.
        const uint32_t added[2] = {0xff404000u, 0xff100000u};
        draw.reflection_texture = draw.reflection_stage2_texture = draw.texture;
        draw.reflection_texture.width = draw.reflection_stage2_texture.width = 1;
        draw.reflection_texture.data = 0x5000u;
        draw.reflection_stage2_texture.data = 0x6000u;
        draw.reflection_bytes = &added[0];
        draw.reflection_stage2_bytes = &added[1];
        draw.reflection_byte_count = draw.reflection_stage2_byte_count = sizeof added[0];
        draw.projected_stage_count = 3;
        draw.projected_slots[0] = 1;
        draw.projected_slots[1] = -1;
        draw.projected_slots[2] = 2;
        for (auto &m : draw.projected_transforms) m[0] = m[5] = m[10] = m[15] = 1;
        passed &= expect("projected draw", d3d_backend_submit(presenter, &command));
        draw.projected_stage_count = 0;
        // COUNT2 uses Q=1. Mesh UVs are zero; camera translation and z contribute to S.
        const World unprojected[] = {{0.375f, 0.75f, 0.5f, 0xff0000ffu, 0, 0},
            {0.875f, 0.75f, 0.5f, 0xff0000ffu, 0, 0},
            {0.375f, 0.25f, 0.5f, 0xff0000ffu, 0, 0}, {0.875f, 0.25f, 0.5f, 0xff0000ffu, 0, 0}};
        draw.vertex_bytes = unprojected;
        draw.reflection_world_view[12] = 0.25f;
        std::memset(draw.reflection_transform, 0, sizeof draw.reflection_transform);
        draw.reflection_transform[0] = 2;
        draw.reflection_transform[8] = 1;
        draw.reflection_transform[12] = -1.75f;
        draw.reflection_transform[13] = 0.5f;
        draw.reflection_transform[14] = 1;
        passed &= expect("unprojected position draw", d3d_backend_submit(presenter, &command));
        // FVF 0x102 has no diffuse stream: texture times factor in both channels.
        const float white_quad[4][5] = {{-0.875f,1.0f/3,0.5f,0,0}, {-0.625f,1.0f/3,0.5f,0,0},
            {-0.875f,1.0f/6,0.5f,0,0}, {-0.625f,1.0f/6,0.5f,0,0}};
        draw.fvf = 0x102u;
        draw.vertex_stride = sizeof white_quad[0];
        draw.vertex_bytes = white_quad;
        draw.texgen_projected = false;
        draw.texture.width = 1;
        draw.texture.data = 0x4000u;
        draw.texture_bytes = &green;
        draw.texture_byte_count = sizeof green;
        draw.directional.stage[0] = draw.directional.stage[2] = 1;
        draw.directional.stage[1] = draw.directional.stage[3] = 2;
        draw.texture_factor = 0x804080c0u;
        draw.modulate_texture_factor_alpha = false;
        draw.blend.blend_enable = true;
        draw.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
        draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
        passed &= expect("white texture-factor draw", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("effect present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy stage effect", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // {x, y, R, G}: masked green at alpha 0.5 and 0.25, then 1.0 and killed, then
            // kill-only at factor alpha 0.5 and killed;
            // the projected quad reads red at s/q 0.31 (s 0.63 would be green), green at 0.69,
            // plus its ADD stages, saturating red.
            const int pixels[][4] = {{25, 40, 0, 128}, {55, 40, 0, 64}, {85, 40, 0, 255}, {115, 40, 0, 0},
                {145, 40, 0, 128}, {175, 40, 0, 0}, {100, 200, 255, 64}, {220, 200, 80, 255},
                {240, 60, 255, 0}, {280, 60, 0, 255}, {40, 90, 0, 64}};
            for (const auto &pixel : pixels) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - pixel[1]) * 960 + pixel[0] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = std::abs(bgr[2] - pixel[2]) <= 3 && std::abs(bgr[1] - pixel[3]) <= 3 &&
                    bgr[0] < 4;
                if (!pixel_ok) std::fprintf(stderr, "FAIL stage effect pixel (%d,%d) BGR=%u,%u,%u\n",
                    pixel[0], pixel[1], bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS stage-effect overlays: texture select, factor alpha, UV1 mask/kill, UV0 kill, projected texgen and ADD stages");
    return passed;
}

// Vertex-program MAX and SLT over a position/normal stream (FVF 0x012), as in
// the projected shadow program: max(v0, c1) clamps x >= 0 and slt(v2, c2) = 1.
static bool testProgramMaxSlt()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "vps", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create program", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("program clear", d3d_backend_submit(presenter, &clear));
        const float vertices[4][6] = {{-1, 1, 0.5f, 0, 0, 0}, {1, 1, 0.5f, 0, 0, 0},
            {-1, -1, 0.5f, 0, 0, 0}, {1, -1, 0.5f, 0, 0, 0}};
        const uint16_t indices[] = {0, 1, 2, 3};
        const uint32_t texels[2] = {0xffff0000u, 0xff00ff00u};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof vertices[0];
        draw.fvf = 0x012u;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.address_u = draw.address_v = 3;
        draw.has_texture = true;
        draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = 2;
        draw.texture.height = 1;
        draw.texture.mip_levels = 1;
        draw.texture.data = 0x1000u;
        draw.texture_bytes = texels;
        draw.texture_byte_count = sizeof texels;
        // a: mac, attribute, constant, A swizzle; b: A and B mux/register/swizzle; c: output.
        const uint32_t xyzw = 0x1bu;
        RecompD3dVertexProgram program{};
        program.tokens[0][1] = (10u << 21) | (1u << 13) | xyzw;
        program.tokens[0][2] = (2u << 26) | (3u << 11) | (xyzw << 17);
        program.tokens[0][3] = (15u << 12) | 2048u;
        program.tokens[1][1] = (11u << 21) | (2u << 9) | (2u << 13) | xyzw;
        program.tokens[1][2] = (2u << 26) | (3u << 11) | (xyzw << 17);
        program.tokens[1][3] = (15u << 12) | (9u << 3) | 2048u | 1u;
        const float c1[4] = {0, -2, 0.5f, 1}, c2[4] = {1, 1, 1, 2};
        std::memcpy(program.constants[1], c1, sizeof c1);
        std::memcpy(program.constants[2], c2, sizeof c2);
        program.constants[58][0] = program.constants[58][1] = program.constants[58][2] = 1;
        draw.program_count = 2;
        draw.program = &program;
        passed &= expect("max/slt program draw", d3d_backend_submit(presenter, &command));
        // Position/color/UV (FVF 0x142): oD0 = v3 feeds MODULATE(TEXTURE, oD0) color;
        // alpha is texture times the factor's 0.5, ignoring oD0's 0.5 alpha.
        struct Colored { float x, y, z; uint32_t color; float u, v; };
        const Colored colored[] = {{-1, 1, 0.5f, 0x80ff0000u, 0, 0}, {0, 1, 0.5f, 0x80ff0000u, 0, 0},
            {-1, -1, 0.5f, 0x80ff0000u, 0, 0}, {0, -1, 0.5f, 0x80ff0000u, 0, 0}};
        const uint32_t white = 0xffffffffu;
        RecompD3dPresenterCommand second = command;
        auto &color = second.data.draw;
        color.fvf = 0x142u;
        color.vertex_stride = sizeof(Colored);
        color.vertex_bytes = colored;
        color.texture.width = 1;
        color.texture.data = 0x2000u;
        color.texture_bytes = &white;
        color.texture_byte_count = sizeof white;
        color.blend.blend_enable = true;
        color.blend.src_factor = RECOMP_D3D_BLEND_SRC_ALPHA;
        color.blend.dst_factor = RECOMP_D3D_BLEND_INV_SRC_ALPHA;
        color.blend.op = RECOMP_D3D_BLEND_OP_ADD;
        color.directional.stage_mode = true;
        color.directional.stage[0] = color.directional.stage[1] = color.directional.stage[2] = 1;
        color.texture_factor = 0x80ffffffu;
        color.modulate_texture_factor_alpha = true;
        const uint32_t movs[3][2] = {{0u, 0u}, {3u, 3u}, {9u, 9u}};
        RecompD3dVertexProgram color_program{};
        for (unsigned i = 0; i < 3; ++i) {
            color_program.tokens[i][1] = (1u << 21) | (movs[i][0] << 9) | xyzw;
            color_program.tokens[i][2] = 2u << 26;
            color_program.tokens[i][3] = (15u << 12) | (movs[i][1] << 3) | 2048u | (i == 2 ? 1u : 0u);
        }
        color_program.constants[58][0] = color_program.constants[58][1] = color_program.constants[58][2] = 1;
        color.program_count = 3;
        color.program = &color_program;
        passed &= expect("color program draw", d3d_backend_submit(presenter, &second));
        // Clamp U and wrap V independently: (1.25, 1.25) selects top-right green.
        const Colored addressed[] = {{0, 1, 0.5f, white, 1.25f, 1.25f}, {1, 1, 0.5f, white, 1.25f, 1.25f},
            {0, 0, 0.5f, white, 1.25f, 1.25f}, {1, 0, 0.5f, white, 1.25f, 1.25f}};
        const uint32_t corners[] = {0xffff0000u, 0xff00ff00u, 0xff0000ffu, white};
        color.vertex_bytes = addressed;
        color.texture.width = color.texture.height = 2;
        color.texture.data = 0x3000u;
        color.texture_bytes = corners;
        color.texture_byte_count = sizeof corners;
        color.address_u = 3;
        color.address_v = 1;
        color.blend.blend_enable = false;
        color.directional.stage_mode = false;
        color.modulate_texture_factor_alpha = false;
        passed &= expect("independent program addressing", d3d_backend_submit(presenter, &second));
        // Kill tests sampled alpha, before a zero TFACTOR makes output alpha zero.
        for (unsigned q = 0; q < 2; ++q) {
            Colored quad[4];
            for (unsigned i = 0; i < 4; ++i)
                quad[i] = {q * 0.5f + (i & 1) * 0.5f, -1.0f / 3 - (i >> 1) * (2.0f / 3),
                    0.5f, white, 0.5f, 0.5f};
            const uint32_t texel = q == 0 ? 0x00ff0000u : 0xffff0000u;
            color.vertex_bytes = quad;
            color.texture.width = color.texture.height = 1;
            color.texture.data = 0x4000u + q * 0x100u;
            color.texture_bytes = &texel;
            color.texture_byte_count = sizeof texel;
            color.alpha_kill = color.modulate_texture_factor_alpha = true;
            color.texture_factor = 0x00ffffffu;
            passed &= expect("program alpha kill", d3d_backend_submit(presenter, &second));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("program present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy program", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // MAX keeps the left half for the color program (red at half alpha);
            // SLT's (1, 1, 1, 1) samples the green texel.
            const unsigned xs[] = {80, 240};
            for (unsigned i = 0; i < 2; ++i) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - 120) * 960 + xs[i] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = bgr[0] < 4 && (i == 0 ? bgr[1] < 4 && std::abs(bgr[2] - 128) <= 3
                    : bgr[2] < 4 && bgr[1] > 250);
                if (!pixel_ok) std::fprintf(stderr, "FAIL program max/slt pixel %u BGR=%u,%u,%u\n",
                    i, bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            unsigned char bgr[3]{};
            std::fseek(file, 54 + (239 - 60) * 960 + 240 * 3, SEEK_SET);
            passed &= std::fread(bgr, 1, 3, file) == 3;
            const bool addressed_ok = bgr[0] < 4 && bgr[1] > 250 && bgr[2] < 4;
            if (!addressed_ok) std::fprintf(stderr, "FAIL program U clamp V wrap BGR=%u,%u,%u\n",
                bgr[0], bgr[1], bgr[2]);
            passed &= addressed_ok;
            for (unsigned q = 0; q < 2; ++q) {
                std::fseek(file, 54 + (239 - 200) * 960 + (200 + q * 80) * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool killed_ok = bgr[0] < 4 && (q == 0 ? bgr[1] > 250 && bgr[2] < 4
                    : bgr[2] > 250 && bgr[1] < 4);
                if (!killed_ok) std::fprintf(stderr, "FAIL program alpha kill %u BGR=%u,%u,%u\n",
                    q, bgr[0], bgr[1], bgr[2]);
                passed &= killed_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS vertex-program MAX/SLT over a position/normal stream");
    return passed;
}

#ifndef RECOMP_TEST_D3D11
/* The boot precompile builds each guest vertex program's draw shader, so the
   program's first draw finds it and compiles nothing; a program the config
   lacks, or holds past RECOMP_D3D_BOOT_PROGRAMS, compiles once. The presenter
   keeps its own copy of the programs. */
static bool testBootProgramShaders(bool scaled)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "vpb", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_SCALE", scaled ? "2" : "");
    _putenv_s("RECOMP_D3D_MSAA", scaled ? "4" : "");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "0");
    // Two instructions writing oPos, encoded as the MAX/SLT program test does.
    const uint32_t xyzw = 0x1bu;
    const auto setProgram = [xyzw](uint32_t (*program)[4]) {
        program[0][1] = (10u << 21) | (1u << 13) | xyzw;
        program[0][2] = (2u << 26) | (3u << 11) | (xyzw << 17);
        program[0][3] = (15u << 12) | 2048u;
        program[1][1] = (11u << 21) | (2u << 9) | (2u << 13) | xyzw;
        program[1][2] = (2u << 26) | (3u << 11) | (xyzw << 17);
        program[1][3] = (15u << 12) | (9u << 3) | 2048u | 1u;
    };
    RecompD3dBootProgram programs[RECOMP_D3D_BOOT_PROGRAMS + 1u] = {};
    programs[0].fvf = 0x012u;
    programs[0].count = 2u;
    // True: a scaled target draws it with the sample depth bias; scale 1 ignores it.
    programs[0].depth_bias = true;
    setProgram(programs[0].tokens);
    for (RecompD3dBootProgram &program : programs) program = programs[0];
    // The late program below, one past the limit: the presenter must not build it.
    programs[RECOMP_D3D_BOOT_PROGRAMS].tokens[1][3] = (15u << 12) | (10u << 3) | 2048u | 1u;
    auto boot_config = config;
    boot_config.programs = programs;
    boot_config.program_count = RECOMP_D3D_BOOT_PROGRAMS + 1u;
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create boot program", d3d_backend_create(&boot_config, &presenter));
    std::memset(programs, 0, sizeof programs);
    if (passed) {
        const unsigned boot = d3d_backend_draw_shader_count(presenter);
        if (boot == 0u) std::fprintf(stderr, "FAIL boot program built no shaders\n");
        passed &= boot != 0u;
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("boot program clear", d3d_backend_submit(presenter, &clear));
        const float vertices[4][6] = {{-1, 1, 0.5f, 0, 0, 0}, {1, 1, 0.5f, 0, 0, 0},
            {-1, -1, 0.5f, 0, 0, 0}, {1, -1, 0.5f, 0, 0, 0}};
        const uint16_t indices[] = {0, 1, 2, 3};
        const uint32_t texels[2] = {0xffff0000u, 0xff00ff00u};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof vertices[0];
        draw.fvf = 0x012u;
        draw.vertex_bytes = vertices;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.address_u = draw.address_v = 3;
        draw.has_texture = true;
        draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = 2;
        draw.texture.height = 1;
        draw.texture.mip_levels = 1;
        draw.texture.data = 0x1000u;
        draw.texture_bytes = texels;
        draw.texture_byte_count = sizeof texels;
        draw.slope_scaled_depth_bias = scaled ? 1.0f / 16 : 0.0f;
        RecompD3dVertexProgram program{};
        setProgram(program.tokens);
        program.constants[58][0] = program.constants[58][1] = program.constants[58][2] = 1;
        draw.program_count = 2u;
        draw.program = &program;
        passed &= expect("boot program draw", d3d_backend_submit(presenter, &command));
        const unsigned after = d3d_backend_draw_shader_count(presenter);
        if (after != boot) std::fprintf(stderr, "FAIL boot program draw compiled %u shaders, had %u\n",
            after, boot);
        passed &= after == boot;
        // One output index away, so the tokens hash differently.
        RecompD3dVertexProgram other_program = program;
        other_program.tokens[1][3] = (15u << 12) | (10u << 3) | 2048u | 1u;
        RecompD3dPresenterCommand other = command;
        other.data.draw.program = &other_program;
        passed &= expect("late program draw", d3d_backend_submit(presenter, &other));
        const unsigned late = d3d_backend_draw_shader_count(presenter);
        if (late != boot + 1u) std::fprintf(stderr, "FAIL late program compiled %u shaders, had %u\n",
            late, boot);
        passed &= late == boot + 1u;
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("boot program present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy boot program", d3d_backend_destroy(&presenter));
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    _putenv_s("RECOMP_D3D_MSAA", "");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "");
    DeleteFileA(path);
    if (passed) std::printf("PASS boot vertex program%s compiled before its first draw\n",
        scaled ? " with scaled MSAA depth bias" : "");
    return passed;
}
#endif

// Vertex-program LIT and SGE over the stage effect's four-UV stream (FVF 0x442):
// oT0 = lit(v10).zwxx * sge(v11, c3).yyyy, so x = v10.y only when v10.x > 0.
static bool testProgramLitSge()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "vpl", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create lit", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("lit clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z; uint32_t color; float uv[8]; };
        const uint16_t indices[] = {0, 1, 2, 3};
        const uint32_t texels[2] = {0xffff0000u, 0xff00ff00u};
        const uint32_t xyzw = 0x1bu;
        // Left quad: v10.x > 0, so lit.z = 0.75 picks green. Right: lit.z = 0 keeps red.
        const float lit_x[2] = {0.5f, -0.5f};
        for (unsigned q = 0; q < 2 && passed; ++q) {
            Vertex quad[4]{};
            for (unsigned i = 0; i < 4; ++i)
                quad[i] = {-1.0f + q + (i & 1), 1.0f - 2.0f * (i >> 1), 0.5f, 0xffffffffu,
                    {0, 0, lit_x[q], 0.75f, 0.25f, 0.75f, 0, 0}};
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4;
            draw.triangle_count = 2;
            draw.vertex_stride = sizeof(Vertex);
            draw.fvf = 0x442u;
            draw.vertex_bytes = quad;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15;
            draw.address_u = draw.address_v = 3;
            draw.has_texture = true;
            draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
            draw.texture.bits_per_pixel = 32;
            draw.texture.width = 2;
            draw.texture.height = 1;
            draw.texture.mip_levels = 1;
            draw.texture.data = 0x1000u;
            draw.texture_bytes = texels;
            draw.texture_byte_count = sizeof texels;
            RecompD3dVertexProgram program{};
            // oPos = v0; oD0 = v3; r0 = lit(v10); r2 = sge(v11, c3); oT0 = r0.zwxx * r2.yyyy.
            program.tokens[0][1] = (1u << 21) | xyzw;
            program.tokens[0][2] = 2u << 26;
            program.tokens[0][3] = (15u << 12) | 2048u;
            program.tokens[1][1] = (1u << 21) | (3u << 9) | xyzw;
            program.tokens[1][2] = 2u << 26;
            program.tokens[1][3] = (15u << 12) | (3u << 3) | 2048u;
            program.tokens[2][1] = (7u << 25) | (10u << 9);
            program.tokens[2][2] = xyzw << 2;
            program.tokens[2][3] = (2u << 28) | (15u << 16);
            program.tokens[3][1] = (12u << 21) | (11u << 9) | (3u << 13) | xyzw;
            program.tokens[3][2] = (2u << 26) | (3u << 11) | (xyzw << 17);
            program.tokens[3][3] = (2u << 20) | (15u << 24);
            program.tokens[4][1] = (2u << 21) | 0xb0u;
            program.tokens[4][2] = (1u << 26) | (1u << 11) | (2u << 13) | (0x55u << 17);
            program.tokens[4][3] = (15u << 12) | (9u << 3) | 2048u | 1u;
            const float c3[4] = {0.5f, 0.5f, 0.5f, 0.5f};
            std::memcpy(program.constants[3], c3, sizeof c3);
            program.constants[58][0] = program.constants[58][1] = program.constants[58][2] = 1;
            draw.program_count = 5;
            draw.program = &program;
            passed &= expect("lit program draw", d3d_backend_submit(presenter, &command));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("lit present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy lit", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            const unsigned xs[] = {80, 240};
            for (unsigned i = 0; i < 2; ++i) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - 120) * 960 + xs[i] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = bgr[0] < 4 && (i == 0 ? bgr[1] > 250 && bgr[2] < 4
                    : bgr[2] > 250 && bgr[1] < 4);
                if (!pixel_ok) std::fprintf(stderr, "FAIL program lit/sge pixel %u BGR=%u,%u,%u\n",
                    i, bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS vertex-program LIT/SGE over a four-UV stream");
    return passed;
}

// Stage-effect bump pass: t2 is read at oT2 + M2 n with n the signed V8U8 map
// texel, masked by 1 - t3.a^4 and blended toward the fog color by oFog.
static bool testStageBump()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "bmp", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create bump", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("bump clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z; uint32_t color; float uv[8]; };
        const uint16_t indices[] = {0, 1, 2, 3};
        const uint32_t scene[2] = {0xffff0000u, 0xff00ff00u}, mask = 0x80ffffffu;
        // U = +64 and V = -64: u moves from 0.25 to 0.75 (green) only if U is signed and first.
        const uint8_t map[2] = {0x40u, 0xc0u};
        const uint32_t xyzw = 0x1bu;
        for (unsigned q = 0; q < 2 && passed; ++q) {
            Vertex quad[4]{};
            for (unsigned i = 0; i < 4; ++i)
                quad[i] = {-1.0f + q + (i & 1), 1.0f - 2.0f * (i >> 1), 0.5f, 0xffffffffu,
                    {0, 0, 0, 0, 0.25f, 0.5f, 0.5f, 0.5f}};
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4;
            draw.triangle_count = 2;
            draw.vertex_stride = sizeof(Vertex);
            draw.fvf = 0x442u;
            draw.vertex_bytes = quad;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15;
            draw.address_u = draw.address_v = 3;
            draw.has_texture = true;
            draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
            draw.texture.bits_per_pixel = 32;
            draw.texture.width = 2;
            draw.texture.height = 1;
            draw.texture.mip_levels = 1;
            draw.texture.data = 0x1000u;
            draw.texture_bytes = scene;
            draw.texture_byte_count = sizeof scene;
            draw.reflection_texture = draw.texture;
            draw.reflection_texture.width = 1;
            draw.reflection_texture.data = 0x2000u;
            draw.reflection_bytes = &mask;
            draw.reflection_byte_count = sizeof mask;
            draw.reflection_address_u = draw.reflection_address_v = 3;
            draw.alpha_mask.format_byte = 0x28u;
            draw.alpha_mask.bits_per_pixel = 16;
            draw.alpha_mask.width = draw.alpha_mask.height = draw.alpha_mask.mip_levels = 1;
            draw.alpha_mask.data = 0x3000u;
            draw.alpha_mask_bytes = map;
            draw.alpha_mask_byte_count = sizeof map;
            draw.bump_address_u = draw.bump_address_v = 1;
            draw.bump_env = true;
            draw.bump_matrices[0][0] = 1.0f;
            // Right quad: f = 0 + 1 * oFog = 0.25 toward blue fog.
            draw.bump_fog[1] = 1.0f;
            draw.bump_fog[2] = q ? 1.0f : 0.0f;
            draw.fog_color = 0xff0000ffu;
            // oPos = v0, oD0 = v3, oT0 = v9, oT2 = v11, oT3 = v12, oFog = c5.
            const uint32_t moves[6][2] = {{0u, 0u}, {3u, 3u}, {9u, 9u}, {11u, 11u}, {12u, 12u}, {5u, 5u}};
            RecompD3dVertexProgram program{};
            for (unsigned i = 0; i < 6; ++i) {
                const bool constant = i == 5;
                program.tokens[i][1] = (1u << 21) | (constant ? moves[i][0] << 13 : moves[i][0] << 9) | xyzw;
                program.tokens[i][2] = (constant ? 3u : 2u) << 26;
                program.tokens[i][3] = (15u << 12) | (moves[i][1] << 3) | 2048u | (constant ? 1u : 0u);
            }
            program.constants[5][0] = 0.25f;
            program.constants[58][0] = program.constants[58][1] = program.constants[58][2] = 1;
            draw.program_count = 6;
            draw.program = &program;
            passed &= expect("bump draw", d3d_backend_submit(presenter, &command));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("bump present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy bump", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // 1 - (128/255)^4 keeps 239 of 255; fog 0.25 leaves 60 green and 191 blue.
            const unsigned xs[] = {80, 240}, blue[] = {0, 191}, green[] = {239, 60};
            for (unsigned i = 0; i < 2; ++i) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - 120) * 960 + xs[i] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = std::abs(bgr[0] - int(blue[i])) <= 3 &&
                    std::abs(bgr[1] - int(green[i])) <= 3 && bgr[2] < 4;
                if (!pixel_ok) std::fprintf(stderr, "FAIL stage bump pixel %u BGR=%u,%u,%u\n",
                    i, bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS stage-effect bump: signed V8U8 offsets, t3.a^4 mask and linear fog");
    return passed;
}

// Water bump pass: t1 at oT1 + M1 n, s = dot(expand oD0, expand t3)^8, then
// r0 = max(0, s + oD1 t1.a - 1) + t3.a t1. With dark set, a flat environment
// texel turns the highlight off, so the first sum is negative and must clamp
// to 0 instead of darkening the reflection (the safari stage's distant water).
static bool testStageWater(bool dark)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "wtr", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create water", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("water clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z; uint32_t color; float uv[8]; };
        const uint16_t indices[] = {0, 1, 2, 3};
        // Opaque red at u = 0.25; half-alpha green where the +64 U offset lands.
        const uint32_t reflection[2] = {0xffff0000u, 0x8000ff00u};
        const uint32_t environment = dark ? 0x80808080u : 0x808080ffu;
        const uint8_t map[2] = {0x40u, 0x00u};
        const uint32_t xyzw = 0x1bu;
        Vertex quad[4]{};
        for (unsigned i = 0; i < 4; ++i)
            quad[i] = {-1.0f + 2.0f * (i & 1), 1.0f - 2.0f * (i >> 1), 0.5f, 0xff8080ffu,
                {0, 0, 0.25f, 0.5f, 0, 0, 0.5f, 0.5f}};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x442u;
        draw.vertex_bytes = quad;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.address_u = draw.address_v = 3;
        draw.has_texture = true;
        draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = 2;
        draw.texture.height = 1;
        draw.texture.mip_levels = 1;
        draw.texture.data = 0x1000u;
        draw.texture_bytes = reflection;
        draw.texture_byte_count = sizeof reflection;
        draw.reflection_texture = draw.texture;
        draw.reflection_texture.width = 1;
        draw.reflection_texture.data = 0x2000u;
        draw.reflection_bytes = &environment;
        draw.reflection_byte_count = sizeof environment;
        draw.reflection_address_u = draw.reflection_address_v = 3;
        draw.alpha_mask.format_byte = 0x28u;
        draw.alpha_mask.bits_per_pixel = 16;
        draw.alpha_mask.width = draw.alpha_mask.height = draw.alpha_mask.mip_levels = 1;
        draw.alpha_mask.data = 0x3000u;
        draw.alpha_mask_bytes = map;
        draw.alpha_mask_byte_count = sizeof map;
        draw.bump_address_u = draw.bump_address_v = 1;
        draw.bump_env = draw.bump_water = true;
        draw.bump_matrices[0][0] = draw.bump_matrices[0][3] = 1.0f;
        // oPos = v0, oD0 = v3, oT0 = v9, oT1 = v10, oT3 = v12, oD1 = c6.
        const uint32_t moves[6][2] = {{0u, 0u}, {3u, 3u}, {9u, 9u}, {10u, 10u}, {12u, 12u}, {6u, 4u}};
        RecompD3dVertexProgram program{};
        for (unsigned i = 0; i < 6; ++i) {
            const bool constant = i == 5;
            program.tokens[i][1] = (1u << 21) | (constant ? moves[i][0] << 13 : moves[i][0] << 9) | xyzw;
            program.tokens[i][2] = (constant ? 3u : 2u) << 26;
            program.tokens[i][3] = (15u << 12) | (moves[i][1] << 3) | 2048u | (constant ? 1u : 0u);
        }
        program.constants[6][0] = 0.5f;
        program.constants[58][0] = program.constants[58][1] = program.constants[58][2] = 1;
        draw.program_count = 6;
        draw.program = &program;
        passed &= expect("water draw", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("water present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy water", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // s = 1, t1 = green at 0.502 alpha, t3.a = 0.502: r0 = (0.25, 0.5, 0).
            // Dark: s = 0, so the first sum (-0.75, -1, -1) clamps to 0: r0 = (0, 0.5, 0).
            unsigned char bgr[3]{};
            std::fseek(file, 54 + (239 - 120) * 960 + 160 * 3, SEEK_SET);
            passed &= std::fread(bgr, 1, 3, file) == 3;
            const int red = dark ? 0 : 64;
            const bool pixel_ok = bgr[0] < 4 && std::abs(bgr[1] - 128) <= 4 && std::abs(bgr[2] - red) <= 4;
            if (!pixel_ok) std::fprintf(stderr, "FAIL stage water pixel BGR=%u,%u,%u\n", bgr[0], bgr[1], bgr[2]);
            passed &= pixel_ok;
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed)
        std::puts(dark ? "PASS stage water bump: unlit sum clamps before the reflection"
                       : "PASS stage water bump: offset reflection, oD1 and dot^8 highlight");
    return passed;
}

static bool testClose(bool idle)
{
    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create close", recomp_d3d_presenter_create(&config, &presenter))) return false;
#ifndef RECOMP_TEST_D3D11
    /* SDL delivers a close to the presenter's own thread at its next present. */
    SDL_Event quit{};
    quit.type = SDL_EVENT_QUIT;
    bool passed = SDL_PushEvent(&quit);
    RecompD3dPresenterError error = RECOMP_D3D_PRESENTER_OK;
    uint32_t ticks = 0;
    while (passed && error == RECOMP_D3D_PRESENTER_OK && ticks < 600) {
        error = tick(presenter, ++ticks);
    }
    passed &= expect("close status", error, RECOMP_D3D_PRESENTER_CLOSED);
    passed &= expect("sticky close", recomp_d3d_presenter_submit(presenter, nullptr),
        RECOMP_D3D_PRESENTER_CLOSED);
    passed &= destroy(presenter);
    if (passed) std::printf("PASS %s close ticks=%u\n", idle ? "idle" : "queued", ticks);
    return passed;
#else
    const HWND window = presenterWindow();
    bool passed = window != nullptr;
    DWORD owner = GetWindowThreadProcessId(window, nullptr);
    passed &= owner != 0 && owner != GetCurrentThreadId();
    if (passed) passed = PostMessageW(window, WM_CLOSE, 0, 0) != 0;
    if (passed && idle) {
        /* WM_CLOSE hides the window; releasePresenter destroys it later. */
        const ULONGLONG deadline = GetTickCount64() + 2000;
        while (IsWindowVisible(window) && GetTickCount64() < deadline) Sleep(1);
        passed = !IsWindowVisible(window);
    }
    RecompD3dPresenterError error = RECOMP_D3D_PRESENTER_OK;
    uint32_t ticks = 0;
    while (passed && error == RECOMP_D3D_PRESENTER_OK && ticks < 600) {
        error = tick(presenter, ++ticks);
    }
    passed &= expect("close status", error, RECOMP_D3D_PRESENTER_CLOSED);
    passed &= expect("sticky close", recomp_d3d_presenter_submit(presenter, nullptr),
        RECOMP_D3D_PRESENTER_CLOSED);
    passed &= destroy(presenter);
    if (passed) std::printf("PASS %s close ticks=%u\n", idle ? "idle" : "queued", ticks);
    else std::fprintf(stderr, "FAIL close idle=%d window=%p owner=%lu\n", idle,
        static_cast<void *>(window), owner);
    return passed;
#endif
}

// A far quad behind a near quad covering the left half counts only the right half.
static bool testVisibility()
{
    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create visibility", recomp_d3d_presenter_create(&config, &presenter))) return false;
    struct Vertex { float x, y, z, rhw; uint32_t diffuse; };
    const uint16_t indices[] = {0, 1, 2, 3};
    // The occluder's right edge avoids pixel centers with or without a half-pixel shift.
    const Vertex near_quad[] = {{-10, -10, 0.25f, 1, ~0u}, {159.9f, -10, 0.25f, 1, ~0u},
        {-10, 250, 0.25f, 1, ~0u}, {159.9f, 250, 0.25f, 1, ~0u}};
    const Vertex far_quad[] = {{-10, -10, 0.5f, 1, ~0u}, {330, -10, 0.5f, 1, ~0u},
        {-10, 250, 0.5f, 1, ~0u}, {330, 250, 0.5f, 1, ~0u}};
    RecompD3dPresenterCommand draw_command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
    auto &draw = draw_command.data.draw;
    draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
    draw.index_count = draw.vertex_count = 4;
    draw.triangle_count = 2;
    draw.vertex_stride = sizeof(Vertex);
    draw.fvf = 0x44u;
    draw.index_bytes = indices;
    draw.blend.color_write_mask = 15;
    draw.depth.depth_test_enable = true;
    draw.depth.depth_write_enable = true;
    draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
    draw.vertex_bytes = near_quad;
    RecompD3dPresenterCommand begin{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN};
    RecompD3dPresenterCommand end{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END};
    auto clear = clearCommand();
    bool passed = expect("visibility clear", recomp_d3d_presenter_submit(presenter, &clear));
    passed &= expect("occluder", recomp_d3d_presenter_submit(presenter, &draw_command));
    draw.vertex_bytes = far_quad;
    draw.depth.depth_write_enable = false;
    for (uint32_t index : {7u, 8u}) {
        draw.depth.depth_test_enable = index == 7u;
        end.data.visibility_index = index;
        passed &= expect("visibility begin", recomp_d3d_presenter_submit(presenter, &begin));
        passed &= expect("counted draw", recomp_d3d_presenter_submit(presenter, &draw_command));
        passed &= expect("visibility end", recomp_d3d_presenter_submit(presenter, &end));
    }
    bool complete = true;
    uint32_t pixels[2]{};
    passed &= expect("queued result", recomp_d3d_presenter_visibility_result(presenter, 7u, &complete, &pixels[0]));
    // Neither the worker nor the inline presenter publishes queued work before a flush.
    passed &= !complete;
    passed &= expect("unknown index", recomp_d3d_presenter_visibility_result(presenter, 9u, &complete, &pixels[0]),
        RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    passed &= expect("publish visibility", recomp_d3d_presenter_flush(presenter, false));
#ifdef RECOMP_TEST_WORKER
    passed &= expect("wait for visibility", recomp_d3d_presenter_flush(presenter, true));
    complete = false;
    passed &= expect("index 7 resolves before the wait returns",
        recomp_d3d_presenter_visibility_result(presenter, 7u, &complete, &pixels[0]));
    passed &= complete;
    complete = false;
    passed &= expect("index 8 resolves before the wait returns",
        recomp_d3d_presenter_visibility_result(presenter, 8u, &complete, &pixels[1]));
    passed &= complete;
#endif
    const ULONGLONG deadline = GetTickCount64() + 5000u;
    for (uint32_t i = 0; i < 2u && passed; ++i) {
        complete = false;
        while (passed && !complete && GetTickCount64() < deadline) {
            passed &= expect("poll visibility", recomp_d3d_presenter_visibility_result(
                presenter, 7u + i, &complete, &pixels[i]));
        }
        passed &= complete;
    }
    passed &= pixels[0] == 160u * 240u && pixels[1] == 320u * 240u;
    /* Five more tests on the same target. On SDL_GPU the first two reuse the
       counting targets kept above, with the coverage swapped so a stale count
       shows; the fifth to finish makes a kept set too many. */
    for (uint32_t index = 7u; index < 12u; ++index) {
        draw.depth.depth_test_enable = index % 2u == 0u;
        end.data.visibility_index = index;
        passed &= expect("reuse begin", recomp_d3d_presenter_submit(presenter, &begin));
        passed &= expect("reuse draw", recomp_d3d_presenter_submit(presenter, &draw_command));
        passed &= expect("reuse end", recomp_d3d_presenter_submit(presenter, &end));
    }
    passed &= expect("publish reused visibility", recomp_d3d_presenter_flush(presenter, true));
    const ULONGLONG reuse_deadline = GetTickCount64() + 5000u;
    for (uint32_t index = 7u; index < 12u && passed; ++index) {
        uint32_t counted = 0u;
        complete = false;
        while (passed && !complete && GetTickCount64() < reuse_deadline) {
            passed &= expect("poll reused visibility", recomp_d3d_presenter_visibility_result(
                presenter, index, &complete, &counted));
        }
        if (!complete || counted != (index % 2u == 0u ? 160u : 320u) * 240u) {
            std::fprintf(stderr, "FAIL reused visibility index=%u pixels=%u\n", index, counted);
            passed = false;
        }
    }
    // An END the backend cannot match to a BEGIN fails when the packet replays.
    passed &= expect("unbegun end", recomp_d3d_presenter_submit(presenter, &end));
    passed &= expect("unbegun end fails", recomp_d3d_presenter_flush(presenter, true),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
#ifndef RECOMP_TEST_WORKER
    // A failed or skipped VISIBILITY_END on the inline presenter rolls back its pending count.
    uint32_t rolled_pixels = 0u;
    complete = false;
    passed &= expect("rolled back existing visibility",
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
#endif
    recomp_d3d_presenter_destroy(&presenter);
    if (passed) std::puts("PASS occlusion counts partially hidden and unoccluded quads");
    else std::fprintf(stderr, "FAIL visibility complete=%d pixels=%u,%u\n", complete, pixels[0], pixels[1]);
    return passed;
}

static bool testVolume(bool camera_position = false)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "vol", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create volume", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        passed &= expect("volume clear", d3d_backend_submit(presenter, &clear));
        // Independent 2x1x2 Morton fixture: red/blue, then green/yellow.
        const uint32_t texels[] = {0xffff0000u, 0xff0000ffu, 0xff00ff00u, 0xffffff00u};
        const uint16_t indices[] = {0, 1, 2, 3};
        const float r[] = {0.25f, 0.75f, 0.5f, 1.25f, 1.25f, 0.25f};
        struct Vertex { float x, y, z; uint32_t color; float u, v; };
        for (unsigned pass = 0; pass < 6 && passed; ++pass) {
            Vertex quad[4];
            for (unsigned i = 0; i < 4; ++i)
                quad[i] = {-1.0f + (pass * 50.0f + (i & 1) * 50.0f) / 160.0f,
                    i < 2 ? 1.0f : -1.0f, 0.5f, 0xffffffffu, pass == 5 ? 0.75f : 0.25f, 0.5f};
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4;
            draw.triangle_count = 2;
            draw.vertex_stride = sizeof(Vertex);
            draw.fvf = 0x142u;
            draw.vertex_bytes = quad;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15;
            draw.has_transform = true;
            draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1;
            draw.address_u = draw.address_v = 3;
            draw.address_w = pass == 4 ? 3 : 1;
            draw.has_texture = true;
            draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
            draw.texture.bits_per_pixel = 32;
            draw.texture.width = draw.texture.volume_depth = 2;
            draw.texture.height = draw.texture.mip_levels = 1;
            draw.texture.data = 0x1000u;
            draw.texture_bytes = texels;
            draw.texture_byte_count = sizeof texels;
            draw.texture_transform_uv = true;
            draw.reflection_transform[0] = draw.reflection_transform[5] = 1;
            draw.reflection_transform[10] = r[pass];
            if (camera_position) {
                // Mesh UVs select the opposite texel; translated eye Z selects the slice.
                for (auto &vertex : quad) vertex.u = pass == 5 ? 0.25f : 0.75f;
                draw.texture_transform_uv = false;
                draw.texgen_projected = true;
                draw.reflection_world_view[0] = draw.reflection_world_view[5] =
                    draw.reflection_world_view[10] = draw.reflection_world_view[15] = 1;
                draw.reflection_world_view[14] = r[pass] - 0.5f;
                draw.reflection_transform[0] = draw.reflection_transform[5] = 0;
                draw.reflection_transform[10] = 1;
                draw.reflection_transform[12] = pass == 5 ? 0.75f : 0.25f;
                draw.reflection_transform[13] = 0.5f;
            }
            passed &= expect("volume sample", d3d_backend_submit(presenter, &command));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("volume present", d3d_backend_submit(presenter, &present));
    }
    d3d_backend_destroy(&presenter);
    if (passed) {
        FILE *file = std::fopen(path, "rb");
        if (file) {
            const int rgb[][3] = {{255,0,0}, {0,255,0}, {128,128,0}, {255,0,0}, {0,255,0}, {0,0,255}};
            for (unsigned pass = 0; pass < 6; ++pass) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + 119 * 960 + (25 + pass * 50) * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool pixel_ok = std::abs(bgr[2] - rgb[pass][0]) <= 3 &&
                    std::abs(bgr[1] - rgb[pass][1]) <= 3 && std::abs(bgr[0] - rgb[pass][2]) <= 3;
                if (!pixel_ok) std::fprintf(stderr, "FAIL volume pixel %u BGR=%u,%u,%u\n", pass, bgr[0], bgr[1], bgr[2]);
                passed &= pixel_ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts(camera_position
        ? "PASS camera volume S/T/R, translated eye Z, slices, interpolation and W addressing"
        : "PASS volume slices, trilinear blend, W wrap/clamp, and BGRA channels");
    return passed;
}

// PC Settings' quality applies after a present: the main target is rebuilt at
// the new scale and keeps the picture drawn before it. The request is global,
// so this runs last and leaves 1x without MSAA behind.
static bool testLiveQuality()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "qty", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "3");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create live quality", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xffff0000u;
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5,1};
        passed &= expect("red frame", d3d_backend_submit(presenter, &clear));
        passed &= expect("first present", d3d_backend_submit(presenter, &present));
        d3d_backend_set_quality(2.0f, 1u, false, 0.0f, false);
        passed &= expect("present then rebuild", d3d_backend_submit(presenter, &present));
        passed &= expect("carried present", d3d_backend_submit(presenter, &present));
    }
    d3d_backend_destroy(&presenter);
    d3d_backend_set_quality(1.0f, 1u, false, 0.0f, false);
    if (passed) {
        FILE *file = std::fopen(path, "rb");
        int32_t size[2]{};
        unsigned char bgr[3]{};
        if (file) {
            std::fseek(file, 18, SEEK_SET);
            passed &= std::fread(size, sizeof size[0], 2, file) == 2;
            std::fseek(file, 54 + 240 * 640 * 3 + 320 * 3, SEEK_SET);
            passed &= std::fread(bgr, 1, 3, file) == 3;
            std::fclose(file);
        } else passed = false;
        passed &= size[0] == 640 && size[1] == 480 && bgr[2] > 250 && bgr[1] < 4 && bgr[0] < 4;
        if (!passed) std::fprintf(stderr, "FAIL live quality %dx%d BGR=%u,%u,%u\n",
            size[0], size[1], bgr[0], bgr[1], bgr[2]);
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS live quality rebuilds the main target at 2x and keeps its picture");
    return passed;
}

static bool testFrameBufferBlend()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "frm", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "2");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create frame blend", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xffff0000u;
        passed &= expect("red first frame", d3d_backend_submit(presenter, &clear));
        const uint16_t indices[] = {0,1,2,3};
        const float quad[4][7] = {{0,0,0,1,0,0,0}, {320,0,0,1,0,320,0},
            {0,240,0,1,0,0,240}, {320,240,0,1,0,320,240}};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.fvf = 0x144u;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof quad[0];
        draw.vertex_bytes = quad;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.has_texture = draw.texture_is_backbuffer = draw.texture_is_front_buffer = true;
        draw.texture.format_byte = 0x12u;
        draw.texture.bits_per_pixel = 32;
        draw.texture.width = 320; draw.texture.height = 240; draw.texture.pitch = 1280;
        draw.texture.linear = true;
        draw.address_u = draw.address_v = 3;
        draw.directional.stage_mode = true;
        draw.directional.stage[0] = draw.directional.stage[3] = 1;
        passed &= expect("prime previous copy", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5,1};
        passed &= expect("first frame present", d3d_backend_submit(presenter, &present));
        clear.data.clear.color = 0xff0000ffu;
        passed &= expect("blue current frame", d3d_backend_submit(presenter, &clear));
        draw.blend.blend_enable = true;
        draw.blend.src_factor = RECOMP_D3D_BLEND_CONSTANT_ALPHA;
        draw.blend.dst_factor = RECOMP_D3D_BLEND_INV_CONSTANT_ALPHA;
        draw.blend.op = RECOMP_D3D_BLEND_OP_ADD;
        draw.blend.constant_color = 0x80ff0000u;
        passed &= expect("previous frame constant alpha", d3d_backend_submit(presenter, &command));
        passed &= expect("blended frame present", d3d_backend_submit(presenter, &present));
    }
    d3d_backend_destroy(&presenter);
    if (passed) {
        FILE *file = std::fopen(path, "rb");
        unsigned char bgr[3]{};
        if (file) {
            std::fseek(file, 54 + 119 * 960 + 160 * 3, SEEK_SET);
            passed &= std::fread(bgr, 1, 3, file) == 3;
            std::fclose(file);
        } else passed = false;
        passed &= std::abs(bgr[2] - 128) <= 3 && bgr[1] < 4 && std::abs(bgr[0] - 127) <= 3;
        if (!passed) std::fprintf(stderr, "FAIL frame blend BGR=%u,%u,%u\n", bgr[0], bgr[1], bgr[2]);
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS previous host frame blends over the scene with constant alpha");
    return passed;
}

static bool testDepthBias(bool scaled = false)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "bias", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_SCALE", scaled ? "2" : "1");
    RecompD3dPresenter *presenter = nullptr;
    auto bias_config = config;
    if (scaled) bias_config.width = 360; // Scaled 4:3 output has unequal X/Y ratios.
    bool passed = expect("create depth bias", d3d_backend_create(&bias_config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff808080u;
        passed &= expect("bias clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, rhw; uint32_t color; };
        const uint16_t indices[] = {0, 1, 2, 3};
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x44u;
        draw.index_bytes = indices;
        draw.depth.depth_test_enable = draw.depth.depth_write_enable = true;
        draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
        draw.blend.color_write_mask = 15;
        const int bias[] = {0, -1, 0, 0, 0, 1, 0, 0};
        const float slope[] = {0, 0, 0, -0.25f, 0.25f, 0, -0.25f, 0.25f};
        for (unsigned i = 0; i < 8; ++i) {
            const float x = 8.0f + i * 40.0f;
            const bool tilted = i == 3 || i == 4, tilted_x = i == 6 || i == 7;
            Vertex vertices[] = {
                {x, 20, tilted || tilted_x ? 0.4f : 0.5f, 1, 0xffffffffu},
                {x + 32, 20, tilted_x ? 0.6f : tilted ? 0.4f : 0.5f, 1, 0xffffffffu},
                {x, 220, tilted_x ? 0.4f : tilted ? 0.6f : 0.5f, 1, 0xffffffffu},
                {x + 32, 220, tilted || tilted_x ? 0.6f : 0.5f, 1, 0xffffffffu}};
            draw.vertex_bytes = vertices;
            draw.depth_bias = 0;
            draw.slope_scaled_depth_bias = 0;
            passed &= expect("unbiased floor", d3d_backend_submit(presenter, &command));
            for (auto &vertex : vertices) {
                vertex.color = 0xff000000u;
                if (tilted) vertex.z += 0.0002f;
                if (tilted_x) vertex.z += 0.0013f;
            }
            draw.depth_bias = bias[i];
            draw.slope_scaled_depth_bias = slope[i];
            draw.depth.depth_write_enable = false;
            draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS;
            passed &= expect("coplanar receiver", d3d_backend_submit(presenter, &command));
            draw.depth.depth_write_enable = true;
            draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("bias present", d3d_backend_submit(presenter, &present));
    }
    d3d_backend_destroy(&presenter);
    if (passed) {
        FILE *file = std::fopen(path, "rb");
        if (!file) passed = false;
        else {
            int32_t width = 0, height = 0;
            std::fseek(file, 18, SEEK_SET);
            passed &= std::fread(&width, sizeof width, 1, file) == 1;
            passed &= std::fread(&height, sizeof height, 1, file) == 1;
            if (width <= 0 || height <= 0) passed = false;
            for (unsigned i = 0; i < 8 && width > 0 && height > 0; ++i) {
                unsigned char bgr[3]{};
                const int x = (24 + i * 40) * width / bias_config.width, y = height / 2;
                std::fseek(file, 54 + (height - 1 - y) * ((width * 3 + 3) & ~3) + x * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const unsigned want = i == 1 || i == 3 || i == 6 ? 0 : 255;
                for (unsigned c = 0; c < 3; ++c) {
                    if (bgr[c] != want) {
                        std::fprintf(stderr, "FAIL depth bias pixel %u channel=%u actual=%u expected=%u\n", i, c, bgr[c], want);
                        passed = false;
                    }
                }
            }
            std::fclose(file);
        }
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS D24 receiver unit/slope bias, sign and restoration");
    return passed;
}

static bool testCard()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "card", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_SCALE", "1");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create card", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("card clear", d3d_backend_submit(presenter, &clear));
        std::vector<uint32_t> pixels(16 * 9, 0xff4080c0u);
        RecompD3dCardVertex vertices[4];
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        // A 16:9 card on a 4:3 display fills 3/4 of the height: rows 30..209.
        recomp_d3d_card_draw(pixels.data(), 16, 9, 320.0f, 240.0f, 4.0f / 3.0f, 128,
            vertices, &command.data.draw);
        passed &= expect("card draw", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("card present", d3d_backend_submit(presenter, &present));
    }
    d3d_backend_destroy(&presenter);
    FILE *file = passed ? std::fopen(path, "rb") : nullptr;
    passed &= file != nullptr;
    const struct { int y; unsigned b, g, r; } probes[] = {{10, 0, 0, 0}, {120, 96, 64, 32}, {229, 0, 0, 0}};
    for (const auto &probe : probes) {
        unsigned char bgr[3]{};
        if (file == nullptr) break;
        std::fseek(file, 54 + (239 - probe.y) * 960 + 160 * 3, SEEK_SET);
        passed &= std::fread(bgr, 1, 3, file) == 3;
        if (std::abs(bgr[0] - int(probe.b)) > 3 || std::abs(bgr[1] - int(probe.g)) > 3 ||
            std::abs(bgr[2] - int(probe.r)) > 3) {
            std::fprintf(stderr, "FAIL card row %d BGR=%u,%u,%u\n", probe.y, bgr[0], bgr[1], bgr[2]);
            passed = false;
        }
    }
    if (file != nullptr) std::fclose(file);
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS dedication card letterboxes and fades a linear BGRA image");
    return passed;
}

static bool testScaledMsaaDepthBias()
{
#ifndef RECOMP_TEST_D3D11
    /* Lavapipe (Linux CI) evaluates the position at each sample when a shader
       runs per sample, so this exact-edge test moves; Metal and RADV pass it. */
    if (std::getenv("RECOMP_TEST_SOFTWARE_VULKAN") != nullptr) {
        ++skipped_tests;
        std::puts("SKIP scaled 4x MSAA bias on a software Vulkan rasterizer");
        return true;
    }
#endif
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "msb", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_SCALE", "2");
    _putenv_s("RECOMP_D3D_MSAA", "4");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "0");
    auto bias_config = config;
    bias_config.width = 360; // Host 640x480: unequal X/Y scale, integer panel spacing.
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create scaled MSAA bias", d3d_backend_create(&bias_config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xffffffffu;
        passed &= expect("MSAA bias clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, rhw; uint32_t color; };
        const uint16_t indices[] = {0, 1, 2, 3};
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &draw = command.data.draw;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.index_count = draw.vertex_count = 4;
        draw.triangle_count = 2;
        draw.vertex_stride = sizeof(Vertex);
        draw.fvf = 0x44u;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15;
        draw.depth.depth_test_enable = true;
        // Each pair compares an unbiased plane with an equivalent biased plane.
        // Native depth interpolation is the oracle, including partial sample visibility.
        for (unsigned pair = 0; pair < 2; ++pair) {
            const float slope = pair ? -1.0f / 256 : 1.0f / 256;
            const float factor = pair ? 0.25f : -0.25f;
            const float top = pair ? 130.0f : 20.0f, bottom = top + 80;
            for (unsigned panel = 0; panel < 2; ++panel) {
                const float left = 8.0f + panel * 90;
                Vertex vertices[] = {{left, top, 0.5f, 1, 0xffffffffu},
                    {left + 72, top, 0.5f, 1, 0xffffffffu},
                    {left, bottom, 0.5f, 1, 0xffffffffu},
                    {left + 72, bottom, 0.5f, 1, 0xffffffffu}};
                draw.vertex_bytes = vertices;
                draw.depth.depth_write_enable = true;
                draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
                draw.depth.alpha_test_enable = false;
                draw.depth_bias = 0;
                draw.slope_scaled_depth_bias = 0;
                passed &= expect("MSAA flat floor", d3d_backend_submit(presenter, &command));
                for (auto &vertex : vertices) {
                    vertex.z += slope * (vertex.y - (top + 40.25f));
                    if (panel) vertex.z -= factor * std::abs(slope);
                    vertex.color = vertex.x == left ? 0x00000000u : 0xff000000u;
                }
                draw.depth_bias = pair ? 4096 : -4096;
                draw.slope_scaled_depth_bias = panel ? factor : 0;
                draw.depth.depth_write_enable = false;
                draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS;
                draw.depth.alpha_test_enable = true;
                draw.depth.alpha_func = RECOMP_D3D_COMPARE_GREATER;
                draw.depth.alpha_ref = 128;
                draw.material_alpha_mode = RECOMP_D3D_MATERIAL_ALPHA_SELECT_VERTEX_DIFFUSE;
                passed &= expect("MSAA intersecting receiver", d3d_backend_submit(presenter, &command));
            }
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("MSAA bias present", d3d_backend_submit(presenter, &present));
    }
    d3d_backend_destroy(&presenter);
    if (passed) {
        FILE *file = std::fopen(path, "rb");
        if (!file) passed = false;
        else {
            int32_t width = 0, height = 0;
            std::fseek(file, 18, SEEK_SET);
            passed &= std::fread(&width, sizeof width, 1, file) == 1;
            passed &= std::fread(&height, sizeof height, 1, file) == 1;
            passed &= width == 640 && height == 480;
            unsigned mismatches = 0, partial = 0, black = 0, white = 0;
            if (passed) {
                for (int y = 50; y < 410; ++y) {
                    for (int x = 20; x < 136; ++x) {
                        unsigned char reference[3]{}, biased[3]{};
                        const long row = 54 + (height - 1 - y) * ((width * 3 + 3) & ~3);
                        std::fseek(file, row + x * 3, SEEK_SET);
                        passed &= std::fread(reference, 1, 3, file) == 3;
                        std::fseek(file, row + (x + 160) * 3, SEEK_SET);
                        passed &= std::fread(biased, 1, 3, file) == 3;
                        for (unsigned c = 0; c < 3; ++c)
                            mismatches += std::abs(int(reference[c]) - int(biased[c])) > 1;
                        partial += reference[0] > 0 && reference[0] < 255;
                        black += reference[0] == 0;
                        white += reference[0] == 255;
                    }
                }
            }
            if (mismatches || !partial || !black || !white) {
                std::fprintf(stderr, "FAIL scaled 4x MSAA bias mismatches=%u partial=%u black=%u white=%u\n",
                    mismatches, partial, black, white);
                passed = false;
            }
            std::fclose(file);
        }
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    _putenv_s("RECOMP_D3D_MSAA", "");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS scaled 4x MSAA receiver intersection, constant bias and pixel-center alpha discard");
    return passed;
}

#ifndef RECOMP_TEST_D3D11
/* The same receivers with the rasterizer's slope bias instead of SV_Depth. The
   MSAA panels tilt along Y, the larger scale, so they match exactly; the X-tilted
   unit panel still clears the receiver with the larger scale's extra bias. */
static bool testNativeDepthBias()
{
    _putenv_s("RECOMP_D3D_NATIVE_DEPTH_BIAS", "1");
    const bool passed = testDepthBias(true) && testScaledMsaaDepthBias();
    _putenv_s("RECOMP_D3D_NATIVE_DEPTH_BIAS", "");
    if (passed) std::puts("PASS native rasterizer slope bias on scaled and scaled MSAA targets");
    return passed;
}
#endif

static bool testDrawCoverage(bool scaled_msaa = false)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "cov", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_SCALE", scaled_msaa ? "2" : "1");
    _putenv_s("RECOMP_D3D_MSAA", scaled_msaa ? "4" : "1");
    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create coverage", d3d_backend_create(&config, &presenter))) return false;
    struct Vertex { float x, y, z, nx, ny, nz, u, v; };
    Vertex vertices[] = {{-1,-1,0.5f}, {1,-1,0.5f}, {0,1,0.5f}};
    for (auto &vertex : vertices) vertex.nx = vertex.u = NAN;
    const uint16_t indices[] = {0,1,2};
    RecompD3dPresenterDrawCommand draw{};
    draw.fvf = 0x112u;
    draw.primitive_type = RECOMP_D3D_PT_TRIANGLELIST;
    draw.vertex_bytes = vertices;
    draw.vertex_stride = sizeof(Vertex);
    draw.vertex_count = draw.index_count = 3u;
    draw.triangle_count = 1u;
    draw.index_bytes = indices;
    draw.has_transform = true;
    draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1;
    // Neither obstructing tests nor incomplete/invalid shading inputs belong to coverage.
    draw.has_reflection = draw.has_texture = draw.texgen_reflection = true;
    draw.depth.depth_test_enable = draw.depth.depth_write_enable = true;
    draw.depth.depth_func = draw.depth.alpha_func = draw.depth.stencil_func = RECOMP_D3D_COMPARE_NEVER;
    draw.depth.alpha_test_enable = draw.depth.stencil_enable = true;
    draw.depth.stencil_write_mask = 255u;
    draw.depth.stencil_ref = 99u;
    draw.depth.stencil_fail = draw.depth.stencil_zfail = draw.depth.stencil_pass = RECOMP_D3D_STENCIL_REPLACE;
    draw.blend.color_write_mask = 15u;
    draw.blend.blend_enable = true;
    auto clear = clearCommand();
    clear.data.clear.z = 0.25f;
    clear.data.clear.clear_stencil = true;
    clear.data.clear.stencil = 7u;
    bool passed = expect("coverage clear", d3d_backend_submit(presenter, &clear));
    const auto coverage = [&](const char *label, bool expected) {
        bool covered = !expected;
        const auto error = d3d_backend_draw_coverage(presenter, &draw, &covered);
        const bool ok = expect(label, error) && covered == expected;
        if (!ok) std::fprintf(stderr, "FAIL %s covered=%d expected=%d\n", label, covered, expected);
        passed &= ok;
    };
    coverage("visible coverage", true);
    draw.transform[0] = draw.transform[10] = 0;
    coverage("collapsed coverage", false);
    draw.transform[0] = draw.transform[10] = 1;
    {
        // A full converted quad batch has 98,304 indices; only the tail has area.
        std::vector<uint16_t> many_indices(98304u, 0u);
        many_indices[many_indices.size() - 2u] = 1u;
        many_indices.back() = 2u;
        draw.index_bytes = many_indices.data();
        draw.index_count = static_cast<uint32_t>(many_indices.size());
        draw.triangle_count = draw.index_count / 3u;
        coverage("large index batch tail coverage", true);
        draw.transform[0] = draw.transform[10] = 0;
        coverage("large collapsed index batch coverage", false);
        draw.transform[0] = draw.transform[10] = 1;
        draw.index_bytes = indices;
        draw.index_count = 3u;
        draw.triangle_count = 1u;
    }
    for (uint32_t primitive : {5u,6u,7u}) {
        draw.primitive_type = primitive;
        coverage("polygon topology coverage", true);
    }
    draw.primitive_type = 5u;
    draw.has_scissor = true;
    std::memset(draw.scissor, 0, sizeof draw.scissor);
    coverage("empty scissor coverage", false);
    draw.scissor[0] = 80;
    draw.scissor[1] = 180;
    draw.scissor[2] = 81;
    draw.scissor[3] = 181;
    coverage("one pixel scissor coverage", true);
    draw.viewport[0] = draw.viewport[1] = 20;
    draw.viewport[2] = draw.viewport[3] = 100;
    draw.viewport[5] = 1;
    coverage("viewport outside scissor", false);
    std::memset(draw.viewport, 0, sizeof draw.viewport);
    draw.has_scissor = false;
    draw.transform[14] = -2;
    coverage("near clipped coverage", false);
    draw.transform[14] = 0;
    draw.screen_space_offset[0] = 400;
    coverage("screen offset outside target", false);
    draw.screen_space_offset[0] = 0;
    draw.cull_mode = RECOMP_D3D_CULL_CLOCKWISE;
    bool clockwise = false, counterclockwise = false;
    passed &= expect("clockwise coverage", d3d_backend_draw_coverage(presenter, &draw, &clockwise));
    draw.cull_mode = RECOMP_D3D_CULL_COUNTER_CLOCKWISE;
    passed &= expect("counterclockwise coverage", d3d_backend_draw_coverage(presenter, &draw, &counterclockwise));
    if (clockwise == counterclockwise) { std::fprintf(stderr, "FAIL coverage ignored culling\n"); passed = false; }
    draw.cull_mode = RECOMP_D3D_CULL_NONE;
    {
        // The first standard 4x sample is (3/8,1/8); the pixel center misses this triangle.
        const float width = scaled_msaa ? 640.0f : 320.0f, height = scaled_msaa ? 480.0f : 240.0f;
        const Vertex sample[] = {
            {2 * 20.25f / width - 1, 1 - 2 * 20.0f / height, 0.5f},
            {2 * 20.5f / width - 1, 1 - 2 * 20.0f / height, 0.5f},
            {2 * 20.375f / width - 1, 1 - 2 * 20.25f / height, 0.5f}};
        draw.vertex_bytes = sample;
        coverage("sample coverage without pixel-center coverage", scaled_msaa);
        draw.vertex_bytes = vertices;
    }
    if (!scaled_msaa) {
        // A rank-one affine map can gain area when screen coordinates snap to 1/256 pixels.
        // (125,127.1), (130,128.6), (135,130.1) snap around the sample (128,128).
        const Vertex line[] = {{0,0,0}, {0,1,0}, {0,2,0}};
        draw.vertex_bytes = line;
        std::memset(draw.transform, 0, sizeof draw.transform);
        draw.transform[4] = 1.0f / 8192.0f;
        draw.transform[5] = -1.0f / 20480.0f;
        draw.transform[12] = -0.9969482421875f;
        draw.transform[13] = 1.0f - 2.0f * (127.1f / 256.0f) / 240.0f;
        draw.transform[14] = 0.5f;
        draw.transform[15] = 1;
        coverage("rank-one snapped sample coverage", true);
        draw.vertex_bytes = vertices;
        std::memset(draw.transform, 0, sizeof draw.transform);
        draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1;
    }
    struct Blended { float x, y, z, weight, nx, ny, nz, u, v; };
    Blended blended[] = {{-1,-1,0.5f,0,NAN}, {1,-1,0.5f,0,NAN}, {0,1,0.5f,0,NAN}};
    draw.fvf = 0x116u;
    draw.vertex_stride = sizeof(Blended);
    draw.vertex_bytes = blended;
    draw.blend_weight_count = 1u;
    std::memcpy(draw.blend_transforms[0], draw.transform, sizeof draw.transform);
    draw.transform[0] = draw.transform[10] = 0;
    coverage("remaining blend influence coverage", true);
    for (auto &vertex : blended) vertex.weight = 1;
    coverage("collapsed weighted influence coverage", false);
    draw.fvf = 0x112u;
    draw.vertex_stride = sizeof(Vertex);
    draw.vertex_bytes = vertices;
    draw.blend_weight_count = 0u;
    draw.transform[0] = draw.transform[10] = 1;
    draw.target.offscreen = true;
    draw.target.no_depth = true;
    draw.target.color.data = 0x10000u;
    draw.target.color.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
    draw.target.color.width = draw.target.color.height = 64u;
    coverage("offscreen coverage", true);
    draw.transform[0] = draw.transform[10] = 0;
    coverage("offscreen collapsed coverage", false);
    draw.transform[0] = draw.transform[10] = 1;
    draw.target = {};
    bool covered = false;
    passed &= expect("uninitialized coverage", d3d_backend_draw_coverage(nullptr, &draw, &covered),
        RECOMP_D3D_PRESENTER_NOT_INITIALIZED);
    passed &= covered;
    passed &= expect("null coverage draw", d3d_backend_draw_coverage(presenter, nullptr, &covered),
        RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    passed &= covered;
    passed &= expect("null coverage result", d3d_backend_draw_coverage(presenter, &draw, nullptr),
        RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    draw.index_bytes = reinterpret_cast<const void *>(1u);
    draw.index_count = 64u * 1024u * 1024u / sizeof(uint16_t) + 1u;
    draw.triangle_count = draw.index_count / 3u;
    covered = false;
    passed &= expect("oversized coverage indices rejected before read",
        d3d_backend_draw_coverage(presenter, &draw, &covered), RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    passed &= covered;
    draw.index_bytes = indices;
    draw.index_count = 3u;
    draw.triangle_count = 1u;
    draw.vertex_bytes = reinterpret_cast<const void *>(1u);
    draw.vertex_stride = UINT32_MAX / draw.vertex_count;
    covered = false;
    passed &= expect("oversized coverage vertices rejected before read",
        d3d_backend_draw_coverage(presenter, &draw, &covered), RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    passed &= covered;
    draw.vertex_bytes = vertices;
    draw.vertex_stride = sizeof(Vertex);
    draw.program_count = 1u;
    passed &= expect("program coverage rejected", d3d_backend_draw_coverage(presenter, &draw, &covered),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    draw.program_count = 0u;
    draw.fvf = 0x144u;
    passed &= expect("pretransformed coverage rejected", d3d_backend_draw_coverage(presenter, &draw, &covered),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    draw.fvf = 0x112u;
    draw.primitive_type = 2u;
    passed &= expect("line coverage rejected", d3d_backend_draw_coverage(presenter, &draw, &covered),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    draw.primitive_type = 5u;
    std::thread other([&] {
        passed &= expect("coverage owner thread", d3d_backend_draw_coverage(presenter, &draw, &covered),
            RECOMP_D3D_PRESENTER_WRONG_THREAD);
    });
    other.join();
    vertices[0].x = NAN;
    passed &= expect("nonfinite coverage position", d3d_backend_draw_coverage(presenter, &draw, &covered),
        RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    passed &= covered;
    vertices[0].x = -1;
    // This fails after Begin(query); a following probe must still succeed.
    draw.has_scissor = true;
    draw.scissor[0] = 2;
    draw.scissor[2] = 1;
    passed &= expect("invalid coverage scissor", d3d_backend_draw_coverage(presenter, &draw, &covered),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    passed &= covered;
    draw.has_scissor = false;
    RecompD3dPresenterCommand begin{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN};
    RecompD3dPresenterCommand end{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END};
    end.data.visibility_index = 17u;
    passed &= expect("guest visibility begin", d3d_backend_submit(presenter, &begin));
    passed &= expect("open guest visibility rejects probe", d3d_backend_draw_coverage(presenter, &draw, &covered),
        RECOMP_D3D_PRESENTER_UNSUPPORTED_COMMAND);
    passed &= covered;
    passed &= expect("guest visibility end", d3d_backend_submit(presenter, &end));
    coverage("coverage after query error", true);
    uint32_t query_index = 0u, pixels = ~0u;
    const auto poll = d3d_backend_poll_visibility(presenter, &query_index, &pixels);
    if (poll != D3D_BACKEND_VISIBILITY_READY || query_index != 17u || pixels != 0u) {
        std::fprintf(stderr, "FAIL coverage changed guest visibility poll=%d pixels=%u\n", poll, pixels);
        passed = false;
    }
    // Paint only the right half, conditioned on the original depth AND stencil.
    struct Witness { float x, y, z; uint32_t color; };
    const Witness witness[] = {{0,1,0.25f,0xff00ff00u}, {1,1,0.25f,0xff00ff00u},
        {0,-1,0.25f,0xff00ff00u}, {1,-1,0.25f,0xff00ff00u}};
    const uint16_t quad[] = {0,1,2,3};
    RecompD3dPresenterCommand paint{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
    auto &check = paint.data.draw;
    check.fvf = 0x42u;
    check.vertex_bytes = witness;
    check.vertex_stride = sizeof(Witness);
    check.vertex_count = check.index_count = 4u;
    check.index_bytes = quad;
    check.triangle_count = 2u;
    check.primitive_type = 6u;
    check.has_transform = true;
    check.transform[0] = check.transform[5] = check.transform[10] = check.transform[15] = 1;
    check.blend.color_write_mask = 15u;
    check.depth.depth_test_enable = check.depth.stencil_enable = true;
    check.depth.depth_func = check.depth.stencil_func = RECOMP_D3D_COMPARE_EQUAL;
    check.depth.stencil_ref = 7u;
    check.depth.stencil_read_mask = 255u;
    passed &= expect("depth stencil preservation witness", d3d_backend_submit(presenter, &paint));
    RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
    present.data.present = {5,1};
    passed &= expect("coverage present", d3d_backend_submit(presenter, &present));
    passed &= expect("destroy coverage", d3d_backend_destroy(&presenter));
    if (FILE *file = std::fopen(path, "rb")) {
        uint32_t width = 0u, height = 0u;
        std::fseek(file, 18, SEEK_SET);
        passed &= std::fread(&width, sizeof width, 1, file) == 1 &&
            std::fread(&height, sizeof height, 1, file) == 1;
        passed &= width == (scaled_msaa ? 640u : 320u) && height == (scaled_msaa ? 480u : 240u);
        std::fseek(file, 54, SEEK_SET);
        unsigned mismatches = 0;
        for (unsigned pixel = 0; pixel < width * height; ++pixel) {
            unsigned char bgr[3]{};
            const bool right = pixel % width >= width / 2u;
            if (std::fread(bgr, 1, 3, file) != 3 || bgr[0] != (right ? 0 : 96) ||
                bgr[1] != (right ? 255 : 64) || bgr[2] != (right ? 0 : 32)) ++mismatches;
        }
        if (mismatches) { std::fprintf(stderr, "FAIL coverage target writes pixels=%u\n", mismatches); passed = false; }
        std::fclose(file);
    } else passed = false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    _putenv_s("RECOMP_D3D_MSAA", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS native geometry coverage, target preservation and guest query isolation");
    return passed;
}

static bool testWidescreenAntialiasing(bool smaa, bool msaa, unsigned height = 480u, unsigned samples = 4u)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "aa", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_WIDESCREEN", "1");
    _putenv_s("RECOMP_D3D_SCALE", std::to_string(height / 240.0f).c_str());
    _putenv_s("RECOMP_D3D_MSAA", msaa ? std::to_string(samples).c_str() : "1");
    _putenv_s("RECOMP_D3D_SMAA", smaa ? "1" : "0");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create widescreen AA", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("AA clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, rhw; uint32_t color; };
        const Vertex occluder[] = {{0,0,0.25f,1,0}, {160,0,0.25f,1,0},
            {0,240,0.25f,1,0}, {160,240,0.25f,1,0}};
        const uint16_t indices[] = {0,1,2,3};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.fvf = 0x44u;
        draw.vertex_stride = sizeof(Vertex);
        draw.vertex_count = draw.index_count = 4u;
        draw.triangle_count = 2u;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.vertex_bytes = occluder;
        draw.index_bytes = indices;
        draw.depth.depth_test_enable = draw.depth.depth_write_enable = true;
        draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS;
        passed &= expect("AA main occluder", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterTarget target{};
        target.offscreen = true;
        target.color.data = 0x10000u;
        target.color.format_byte = 0x12u;
        target.color.bits_per_pixel = 32u;
        target.color.width = 320u; target.color.height = 240u; target.color.pitch = 1280u;
        target.color.linear = true;
        clear.data.clear.target = target;
        clear.data.clear.clear_depth = false;
        passed &= expect("AA offscreen color clear keeps depth", d3d_backend_submit(presenter, &clear));
        const Vertex triangle[] = {{20,20,0.5f,1,0xffffffffu}, {300,20,0.5f,1,0xffffffffu},
            {300,220,0.5f,1,0xffffffffu}};
        draw.vertex_bytes = triangle;
        draw.vertex_count = draw.index_count = 3u;
        draw.triangle_count = 1u;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLELIST;
        draw.depth.depth_write_enable = false;
        draw.blend.color_write_mask = 15u;
        draw.target = target;
        passed &= expect("AA offscreen triangle shares main depth", d3d_backend_submit(presenter, &command));
        const float quad[4][7] = {{0,0,0,1,0,0,0}, {320,0,0,1,0,320,0},
            {0,240,0,1,0,0,240}, {320,240,0,1,0,320,240}};
        draw = {};
        draw.fvf = 0x144u;
        draw.vertex_stride = sizeof quad[0];
        draw.vertex_count = draw.index_count = 4u;
        draw.triangle_count = 2u;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.vertex_bytes = quad;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15u;
        draw.has_texture = true;
        draw.texture = target.color;
        draw.address_u = draw.address_v = 3u;
        draw.directional.stage_mode = true;
        draw.directional.stage[0] = draw.directional.stage[3] = 1u;
        passed &= expect("AA resolved offscreen composite", d3d_backend_submit(presenter, &command));
        if (smaa && msaa) {
            RecompD3dPresenterCommand gamma{RECOMP_D3D_PRESENTER_COMMAND_GAMMA};
            for (auto &channel : gamma.data.gamma)
                for (unsigned i = 0u; i < 256u; ++i) channel[i] = static_cast<uint8_t>((i * i + 127u) / 255u);
            passed &= expect("AA with gamma", d3d_backend_submit(presenter, &gamma));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u,1u};
        passed &= expect("AA present", d3d_backend_submit(presenter, &present));
#ifdef RECOMP_TEST_D3D11
        RECT rect{};
        // A scaled window covers the screen; the picture is fitted into it.
        passed &= GetClientRect(presenterWindow(), &rect) &&
            rect.right == GetSystemMetrics(SM_CXSCREEN) && rect.bottom == GetSystemMetrics(SM_CYSCREEN);
#endif
        passed &= expect("AA target release", d3d_backend_release_memory(presenter, 0x10000u, 4096u, true));
    }
    d3d_backend_destroy(&presenter);
    unsigned partial = 0u, changed = 0u;
    static std::vector<unsigned char> baseline;
    if (FILE *file = std::fopen(path, "rb")) {
        uint32_t width = 0u, dumped_height = 0u;
        std::fseek(file, 18, SEEK_SET);
        passed &= std::fread(&width, 4, 1, file) == 1 && std::fread(&dumped_height, 4, 1, file) == 1;
        passed &= width == (height * 16u + 8u) / 9u && dumped_height == height;
        const unsigned stride = (width * 3u + 3u) & ~3u;
        std::vector<unsigned char> row(stride);
        if (!smaa && !msaa) baseline.resize(static_cast<size_t>(stride) * height);
        std::fseek(file, 54, SEEK_SET);
        for (unsigned y = 0u; y < height; ++y) {
            passed &= std::fread(row.data(), stride, 1, file) == 1;
            for (unsigned x = 0u; x < width; ++x) {
                const unsigned color = row[x * 3u];
                partial += color > 0u && color < 255u;
                const size_t offset = static_cast<size_t>(y) * stride + x * 3u;
                if (!smaa && !msaa) baseline[offset] = static_cast<unsigned char>(color);
                else if (offset < baseline.size()) changed += std::abs(static_cast<int>(color) - baseline[offset]) > 2;
                if (x == width / 4u && y == height * 3u / 4u) passed &= color == 0u;
                if (x == width * 3u / 4u && y == height * 3u / 4u) passed &= color == 255u;
            }
        }
        std::fclose(file);
    } else passed = false;
    if (smaa || msaa) passed &= partial > 100u && changed > 100u;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    _putenv_s("RECOMP_D3D_MSAA", "");
    _putenv_s("RECOMP_D3D_SMAA", "");
    DeleteFileA(path);
    std::fprintf(passed ? stdout : stderr, "%s widescreen height=%u smaa=%d requested_msaa=%u partial=%u changed=%u and shared depth\n",
        passed ? "PASS" : "FAIL", height, smaa, msaa ? samples : 1u, partial, changed);
    return passed;
}

/* CAS in the gamma pass gives a gray step a darker and a lighter rim and
   leaves flat gray alone. With ramp, an inverting gamma ramp applies after
   it; with live, a quality request turns it off by the third frame. */
static bool testSharpen(bool ramp, bool live)
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "cas", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", live ? "3" : "1");
    _putenv_s("RECOMP_D3D_SHARPEN", "1");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create sharpen", d3d_backend_create(&config, &presenter));
    if (passed && ramp) {
        RecompD3dPresenterCommand gamma{RECOMP_D3D_PRESENTER_COMMAND_GAMMA};
        for (auto &channel : gamma.data.gamma)
            for (unsigned i = 0u; i < 256u; ++i) channel[i] = static_cast<uint8_t>(255u - i);
        passed &= expect("sharpen gamma", d3d_backend_submit(presenter, &gamma));
    }
    for (unsigned frame = 0u; passed && frame < (live ? 3u : 1u); ++frame) {
        if (live && frame == 1u) d3d_backend_set_quality(1.0f, 1u, false, 0.0f, false);
        auto clear = clearCommand();
        clear.data.clear.color = 0xff404040u;
        passed &= expect("sharpen clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, rhw; uint32_t color; };
        const Vertex quad[] = {{160,0,0.5f,1,0xffc0c0c0u}, {320,0,0.5f,1,0xffc0c0c0u},
            {160,240,0.5f,1,0xffc0c0c0u}, {320,240,0.5f,1,0xffc0c0c0u}};
        const uint16_t indices[] = {0,1,2,3};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.fvf = 0x44u;
        draw.vertex_stride = sizeof(Vertex);
        draw.vertex_count = draw.index_count = 4u;
        draw.triangle_count = 2u;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.vertex_bytes = quad;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15u;
        passed &= expect("sharpen step", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u,1u};
        passed &= expect("sharpen present", d3d_backend_submit(presenter, &present));
    }
    d3d_backend_destroy(&presenter);
    unsigned dark = 0u, dark_rim = 0u, light_rim = 0u, light = 0u;
    if (FILE *file = std::fopen(path, "rb")) {
        uint32_t width = 0u, height = 0u;
        std::fseek(file, 18, SEEK_SET);
        passed &= std::fread(&width, 4, 1, file) == 1 && std::fread(&height, 4, 1, file) == 1 &&
            width == 320u && height == 240u;
        std::vector<unsigned char> row((width * 3u + 3u) & ~3u);
        std::fseek(file, static_cast<long>(54u + row.size() * 120u), SEEK_SET);
        passed &= std::fread(row.data(), row.size(), 1, file) == 1;
        std::fclose(file);
        dark = row[80u * 3u];
        dark_rim = row[159u * 3u];
        light_rim = row[160u * 3u];
        light = row[240u * 3u];
    } else passed = false;
    const auto within1 = [](unsigned value, unsigned want) { return value + 1u >= want && value <= want + 1u; };
    // An inverting ramp swaps which side is dark; the rims still overshoot outwards.
    const unsigned low = ramp ? 191u : 64u, high = ramp ? 63u : 192u;
    passed &= within1(dark, low) && within1(light, high);
    if (live) passed &= within1(dark_rim, low) && within1(light_rim, high);
    else if (ramp) passed &= dark_rim > low + 8u && light_rim + 8u < high;
    else passed &= dark_rim + 8u < low && light_rim > high + 8u;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "");
    _putenv_s("RECOMP_D3D_SHARPEN", "");
    DeleteFileA(path);
    std::fprintf(passed ? stdout : stderr, "%s sharpen ramp=%d live=%d step %u|%u -> %u|%u\n",
        passed ? "PASS" : "FAIL", ramp, live, dark, light, dark_rim, light_rim);
    return passed;
}

/* A frame dump read back as 320x240 BGR rows, bottom-up as BMP stores them. */
static bool readFrame(const char *path, std::vector<unsigned char> &pixels)
{
    FILE *file = std::fopen(path, "rb");
    if (file == nullptr) return false;
    uint32_t width = 0u, height = 0u;
    std::fseek(file, 18, SEEK_SET);
    bool ok = std::fread(&width, 4, 1, file) == 1 && std::fread(&height, 4, 1, file) == 1 &&
        width == 320u && height == 240u;
    pixels.resize(320u * 240u * 3u);
    ok = ok && std::fread(pixels.data(), pixels.size(), 1, file) == 1;
    std::fclose(file);
    return ok;
}

static unsigned framePixel(const std::vector<unsigned char> &pixels, unsigned x, unsigned y)
{
    return pixels[((239u - y) * 320u + x) * 3u + 1u];  // BGR, the scene is grey
}

/* Ambient occlusion darkens the crease where a wall meets the floor and leaves
   an open floor, the wall's flat middle, a fighter drawn after the stage's
   blended layer and a later 2D draw alone. With live,
   a quality request turns it off by the third frame. */
static bool testAmbientOcclusion(bool live)
{
    struct AoFixture {
        bool turn_off_live;
        bool check_extra_scenes;
        unsigned on_frames;
        const char *on_dump_count;
        const char *dark_suffix;
        const char *final_suffix;
    };
    const AoFixture fixture = live
        ? AoFixture{true, false, 3u, "3", ".000.bmp", ".002.bmp"}
        : AoFixture{false, true, 1u, "1", "", ""};

    char folder[MAX_PATH], on_path[MAX_PATH], off_path[MAX_PATH], msaa_path[MAX_PATH], msaa_copy_path[MAX_PATH],
        lit_path[MAX_PATH], fog_path[MAX_PATH], full_fog_path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "ao", 0, on_path) ||
        !GetTempFileNameA(folder, "ao", 0, off_path) ||
        !GetTempFileNameA(folder, "ao", 0, msaa_path) ||
        !GetTempFileNameA(folder, "ao", 0, msaa_copy_path) ||
        !GetTempFileNameA(folder, "ao", 0, lit_path) ||
        !GetTempFileNameA(folder, "ao", 0, fog_path) ||
        !GetTempFileNameA(folder, "ao", 0, full_fog_path)) return false;

    const std::string dark_path = std::string(on_path) + fixture.dark_suffix;
    const std::string final_path = std::string(on_path) + fixture.final_suffix;
    struct AoCleanup {
        std::vector<std::string> files;
        ~AoCleanup()
        {
            _putenv_s("RECOMP_D3D_AO", "");
            _putenv_s("RECOMP_D3D_MSAA", "");
            _putenv_s("RECOMP_D3D_AO_DEPTH_REPLAY", "");
            _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
            _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "");
            _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", "");
            for (const std::string &file : files) DeleteFileA(file.c_str());
        }
    } cleanup{{on_path, off_path, msaa_path, msaa_copy_path, lit_path, fog_path, full_fog_path}};
    if (fixture.on_frames > 1u) {
        for (unsigned i = 0u; i < fixture.on_frames; ++i) {
            char burst[MAX_PATH + 16];
            std::snprintf(burst, sizeof burst, "%s.%03u.bmp", on_path, i);
            cleanup.files.emplace_back(burst);
        }
    }

    /* A floor and a wall at a right angle, then a pretransformed white band.
       Before them, a depth-only blocker that a depth clear removes and a fully
       transparent alpha-tested plane must leave the occlusion depth alone. */
    const auto drawScene = [](RecompD3dPresenter *presenter, bool lit,
        uint32_t fog_mode = 0u, float fog_start = 0.0f, float fog_end = 0.0f) {
        struct Vertex { float x, y, z; uint32_t color; };
        const Vertex floor[] = {{-4,-1,2,~0u}, {4,-1,2,~0u}, {4,-1,6,~0u}, {-4,-1,6,~0u}};
        const uint16_t floor_indices[] = {0,1,2, 0,2,3};
        const Vertex wall[] = {{-2,-1,3,~0u}, {2,-1,3,~0u}, {2,0.6f,3,~0u}, {-2,0.6f,3,~0u}};
        const uint16_t wall_indices[] = {0,1,2, 0,2,3};
        const Vertex fighter[] = {{2.8f,-1,4,~0u}, {3.6f,-1,4,~0u}, {3.6f,0.6f,4,~0u}, {2.8f,0.6f,4,~0u}};
        const auto triangle = [](const void *vertices, size_t stride, const uint16_t *indices) {
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.fvf = 0x42u;
            draw.vertex_stride = static_cast<uint32_t>(stride);
            draw.vertex_bytes = vertices;
            draw.index_bytes = indices;
            draw.index_count = 6u;
            draw.triangle_count = 2u;
            draw.vertex_count = 4u;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLELIST;
            draw.cull_mode = RECOMP_D3D_CULL_NONE;
            draw.blend.color_write_mask = 15u;
            draw.depth.depth_test_enable = draw.depth.depth_write_enable = true;
            draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
            draw.has_transform = true;
            // Near 0.5 and far 100 in the game's row-vector projection.
            float *m = draw.transform;
            m[0] = m[5] = 1.0f;
            m[10] = 100.0f / 99.5f;
            m[11] = 1.0f;
            m[14] = -0.5f * 100.0f / 99.5f;
            m[15] = 0.0f;
            std::memcpy(draw.projection, m, sizeof draw.transform);
            return command;
        };
        const Vertex blocker[] = {{-4,-4,1,~0u}, {4,-4,1,~0u}, {4,4,1,~0u}, {-4,4,1,~0u}};
        const Vertex glass[] = {{-4,-1,2.5f,0x00ffffffu}, {4,-1,2.5f,0x00ffffffu},
            {4,1,2.5f,0x00ffffffu}, {-4,1,2.5f,0x00ffffffu}};
        auto clear = clearCommand();
        clear.data.clear.color = 0xff808080u;
        bool ok = expect("ao clear", d3d_backend_submit(presenter, &clear));
        auto floorDraw = triangle(floor, sizeof floor[0], floor_indices);
        auto wallDraw = triangle(wall, sizeof wall[0], wall_indices);
        auto fighterDraw = triangle(fighter, sizeof fighter[0], wall_indices);
        auto blockerDraw = triangle(blocker, sizeof blocker[0], wall_indices);
        blockerDraw.data.draw.blend.color_write_mask = 0u;
        auto glassDraw = triangle(glass, sizeof glass[0], wall_indices);
        glassDraw.data.draw.depth.alpha_test_enable = true;
        glassDraw.data.draw.depth.alpha_func = RECOMP_D3D_COMPARE_GREATER;
        glassDraw.data.draw.depth.alpha_ref = 0;
        for (auto *draw : {&floorDraw.data.draw, &wallDraw.data.draw, &fighterDraw.data.draw,
                &blockerDraw.data.draw, &glassDraw.data.draw}) {
            draw->directional.enabled = lit;
            const float white[] = {1, 1, 1, 0}, material[] = {1, 1, 1, 1};
            std::memcpy(draw->directional.ambient_emissive, white, sizeof white);
            std::memcpy(draw->directional.material_diffuse, material, sizeof material);
            draw->fog_mode = fog_mode;
            draw->fog_start = fog_start;
            draw->fog_end = fog_end;
            draw->fog_depth[0] = 1.0f;
            draw->fog_depth[1] = 0.0f;
            draw->fog_color = 0xffffffffu;
        }
        ok &= expect("ao blocker", d3d_backend_submit(presenter, &blockerDraw));
        auto depth_clear = clearCommand();
        depth_clear.data.clear.clear_color = false;
        ok &= expect("ao depth clear", d3d_backend_submit(presenter, &depth_clear));
        ok &= expect("ao glass", d3d_backend_submit(presenter, &glassDraw));
        ok &= expect("ao floor", d3d_backend_submit(presenter, &floorDraw));
        ok &= expect("ao wall", d3d_backend_submit(presenter, &wallDraw));
        /* The stage's blended layer writes no depth and ends the scene; a
           fighter standing on the floor after it keeps the game's shading. */
        auto decal = floorDraw;
        decal.data.draw.depth.depth_write_enable = false;
        ok &= expect("ao decal", d3d_backend_submit(presenter, &decal));
        ok &= expect("ao fighter", d3d_backend_submit(presenter, &fighterDraw));
        // A coverage probe after the scene must not run occlusion inside its query.
        auto probe = triangle(floor, sizeof floor[0], floor_indices).data.draw;
        probe.transform[0] = 0.0f;
        bool covered = true;
        ok &= expect("ao coverage", d3d_backend_draw_coverage(presenter, &probe, &covered)) && !covered;
        struct ScreenVertex { float x, y, z, rhw; uint32_t color; };
        const ScreenVertex band[] = {{20,30,0.5f,1,~0u}, {300,30,0.5f,1,~0u},
            {20,70,0.5f,1,~0u}, {300,70,0.5f,1,~0u}};
        const uint16_t band_indices[] = {0,1,2,3};
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.fvf = 0x44u;
        draw.vertex_stride = sizeof(ScreenVertex);
        draw.vertex_bytes = band;
        draw.index_bytes = band_indices;
        draw.index_count = draw.vertex_count = 4u;
        draw.triangle_count = 2u;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.blend.color_write_mask = 15u;
        ok &= expect("ao band", d3d_backend_submit(presenter, &command));
        return ok;
    };
    const auto run = [&](const char *path, const char *ao, unsigned frames,
                         const char *dump_count, bool turn_off, bool lit, const char *msaa,
                         uint32_t fog_mode = 0u, float fog_start = 0.0f, float fog_end = 0.0f) {
        _putenv_s("RECOMP_D3D_AO", ao);
        _putenv_s("RECOMP_D3D_MSAA", msaa);
        _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
        _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "1");
        _putenv_s("RECOMP_D3D_FRAME_DUMP_COUNT", dump_count);
        RecompD3dPresenter *presenter = nullptr;
        bool ok = expect("create ao", d3d_backend_create(&config, &presenter));
        for (unsigned frame = 0u; ok && frame < frames; ++frame) {
            if (turn_off && frame == 1u) d3d_backend_set_quality(1.0f, 1u, false, 0.0f, false);
            ok &= drawScene(presenter, lit, fog_mode, fog_start, fog_end);
            RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
            present.data.present = {5, frame + 1u};
            ok &= expect("ao present", d3d_backend_submit(presenter, &present));
        }
        d3d_backend_destroy(&presenter);
        return ok;
    };

    bool passed = run(off_path, "0", 1u, "1", false, false, "");
    passed &= run(on_path, "1", fixture.on_frames, fixture.on_dump_count, fixture.turn_off_live, false, "");

    std::vector<unsigned char> off, dark_frame, final_frame;
    passed &= readFrame(off_path, off);
    passed &= readFrame(final_path.c_str(), final_frame);
    const std::vector<unsigned char> &dark_ref = fixture.turn_off_live
        ? (passed &= readFrame(dark_path.c_str(), dark_frame), dark_frame)
        : final_frame;

    const auto at = [](const std::vector<unsigned char> &pixels, unsigned x, unsigned y) {
        return pixels.empty() ? 0u : framePixel(pixels, x, y);
    };
    const auto close = [](unsigned a, unsigned b) { return a + 2u >= b && a <= b + 2u; };
    const unsigned crease_off = at(off, 160, 157);
    const unsigned crease_dark = at(dark_ref, 160, 157);
    const unsigned crease_final = at(final_frame, 160, 157);
    const unsigned flat_off = at(off, 160, 120), flat_final = at(final_frame, 160, 120);
    const unsigned floor_off = at(off, 280, 175), floor_final = at(final_frame, 280, 175);
    const unsigned band_off = at(off, 160, 50), band_final = at(final_frame, 160, 50);

    // AO darkens the crease (frame 1 in live mode, only frame in static mode).
    passed &= crease_dark + 8u < crease_off;
    passed &= close(flat_final, flat_off) && close(floor_final, floor_off);
    passed &= band_final == band_off && band_off > 200u;
    if (fixture.turn_off_live) {
        // Frame 3 returns to baseline after turning AO off live.
        passed &= close(crease_final, crease_off);
    }

    unsigned crease_msaa = 0u, crease_msaa_copy = 0u, flat_msaa = 0u, floor_msaa = 0u, crease_lit = 0u,
        crease_fog = 0u, crease_full_fog = 0u;
    if (fixture.check_extra_scenes) {
        // The fighter's foot on the floor, rows 143..150 at x 288, stays as drawn.
        for (unsigned y = 143u; y <= 150u; ++y) passed &= close(at(final_frame, 288, y), at(off, 288, y));
        /* With MSAA on, the crease darkens the same way: Direct3D 11 reads sample 0
           of its depth, SDL_GPU the occlusion-sized depth it replays the scene into
           or, with RECOMP_D3D_AO_DEPTH_REPLAY=0, the resolved copy its draws wrote. */
        passed &= run(msaa_path, "1", 1u, "1", false, false, "4");
        _putenv_s("RECOMP_D3D_AO_DEPTH_REPLAY", "0");
        passed &= run(msaa_copy_path, "1", 1u, "1", false, false, "4");
        _putenv_s("RECOMP_D3D_AO_DEPTH_REPLAY", "");
        passed &= run(lit_path, "1", 1u, "1", false, true, "");
        /* Table fog attenuates AO at the pixel's view depth: at z=3, linear fog
           from -3 to 5 leaves visibility 0.25 (so darkening weakens clearly),
           and fog ending at 2 leaves visibility 0 (no darkening of pure fog). */
        passed &= run(fog_path, "1", 1u, "1", false, false, "", 1u, -3.0f, 5.0f);
        passed &= run(full_fog_path, "1", 1u, "1", false, false, "", 1u, 0.0f, 2.0f);
        std::vector<unsigned char> lit_frame, msaa, msaa_copy, fog_frame, full_fog_frame;
        passed &= readFrame(lit_path, lit_frame);
        crease_lit = at(lit_frame, 160, 157);
        passed &= close(crease_lit, crease_off);  // a lit scene alone takes none
        passed &= readFrame(fog_path, fog_frame);
        passed &= readFrame(full_fog_path, full_fog_frame);
        crease_fog = at(fog_frame, 160, 157);
        crease_full_fog = at(full_fog_frame, 160, 157);
        passed &= crease_fog > crease_dark + 4u && crease_fog <= crease_off;
        passed &= close(crease_full_fog, crease_off);
        passed &= readFrame(msaa_path, msaa);
        // Direct3D 11 reads depth sample 0, off the pixel centre, so the crease may move a pixel.
        crease_msaa = 255u;
        flat_msaa = at(msaa, 160, 120);
        floor_msaa = at(msaa, 280, 175);
        for (unsigned y = 153u; y <= 161u; ++y) if (at(msaa, 160, y) < crease_msaa) crease_msaa = at(msaa, 160, y);
        passed &= crease_msaa + 8u < crease_off && close(flat_msaa, flat_off) && close(floor_msaa, floor_off);
        passed &= readFrame(msaa_copy_path, msaa_copy);
        crease_msaa_copy = 255u;
        for (unsigned y = 153u; y <= 161u; ++y)
            if (at(msaa_copy, 160, y) < crease_msaa_copy) crease_msaa_copy = at(msaa_copy, 160, y);
        passed &= crease_msaa_copy + 8u < crease_off && close(at(msaa_copy, 160, 120), flat_off) &&
            close(at(msaa_copy, 280, 175), floor_off);
    }

    std::fprintf(passed ? stdout : stderr,
        "%s ambient occlusion live=%d crease %u->%u->%u flat %u->%u floor %u->%u band %u->%u msaa %u/%u/%u"
        " copy %u lit %u fog %u/%u\n",
        passed ? "PASS" : "FAIL", fixture.turn_off_live ? 1 : 0,
        crease_off, crease_dark, crease_final, flat_off, flat_final, floor_off, floor_final,
        band_off, band_final, crease_msaa, flat_msaa, floor_msaa, crease_msaa_copy, crease_lit, crease_fog,
        crease_full_fog);
    return passed;
}

/* With RECOMP_D3D_JITTER, four frames of a plane at depth 3: the first has no
   history, so no motion; the second keeps the camera, so none either although
   its jitter differs; the third moves the camera 0.3 right, which moves the
   plane 16 pixels left, so each pixel's previous position is 16 pixels right;
   the fourth draws no scene, so its vectors are zero again.
   The jitter moves the picture too: the plane's left edge projects to
   x = 159.6, so pixel 159 is uncovered in the first frame (phase 1, no x
   offset) and covered in the second (phase 2, 0.25 px left). */
static bool testMotionVectors(bool msaa)
{
    char folder[MAX_PATH], first_path[MAX_PATH], second_path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "mv", 0, first_path) ||
        !GetTempFileNameA(folder, "mv", 0, second_path)) return false;
    struct Vertex { float x, y, z; uint32_t color; };
    static const Vertex plane[] = {{-0.0075f,-4,3,~0u}, {4,-4,3,~0u}, {4,4,3,~0u}, {-0.0075f,4,3,~0u}};
    static const Vertex beside[] = {{-8,-1,3,~0u}, {-6,-1,3,~0u}, {-6,1,3,~0u}, {-8,1,3,~0u}};
    static const uint16_t indices[] = {0,1,2, 0,2,3};
    const auto drawFrame = [](RecompD3dPresenter *presenter, float camera_x, uint32_t swap) {
        auto clear = clearCommand();
        bool ok = expect("motion clear", d3d_backend_submit(presenter, &clear));
        RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = command.data.draw;
        draw.fvf = 0x42u;
        draw.vertex_stride = sizeof(Vertex);
        draw.vertex_bytes = plane;
        draw.index_bytes = indices;
        draw.index_count = 6u;
        draw.triangle_count = 2u;
        draw.vertex_count = 4u;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLELIST;
        draw.cull_mode = RECOMP_D3D_CULL_NONE;
        draw.blend.color_write_mask = 15u;
        draw.depth.depth_test_enable = draw.depth.depth_write_enable = true;
        draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
        draw.has_transform = true;
        // Near 0.5 and far 100, after a view that moves the camera camera_x right.
        float *m = draw.transform;
        m[0] = m[5] = 1.0f;
        m[10] = 100.0f / 99.5f;
        m[11] = 1.0f;
        m[12] = -camera_x;
        m[14] = -0.5f * 100.0f / 99.5f;
        m[15] = 0.0f;
        std::memcpy(draw.view_projection, m, sizeof draw.view_projection);
        /* First an off-screen scene draw and a 3D draw that writes no depth, as
           a stage's glass draws before the fighters: the vectors wait for the plane. */
        draw.vertex_bytes = beside;
        ok &= expect("motion draw beside", d3d_backend_submit(presenter, &command));
        draw.depth.depth_write_enable = false;
        ok &= expect("motion draw unwritten", d3d_backend_submit(presenter, &command));
        draw.depth.depth_write_enable = true;
        draw.vertex_bytes = plane;
        ok &= expect("motion draw", d3d_backend_submit(presenter, &command));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, swap};
        ok &= expect("motion present", d3d_backend_submit(presenter, &present));
        return ok;
    };
    const auto run = [&](const char *path, const char *at, float (&vectors)[4][2]) {
        _putenv_s("RECOMP_D3D_JITTER", "1");
        _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
        _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", at);
        // An earlier test's quality request would otherwise reach this presenter's first present.
        d3d_backend_set_quality(1.0f, msaa ? 4u : 1u, false, 0.0f, false);
        RecompD3dPresenter *presenter = nullptr;
        bool ok = expect("create motion", d3d_backend_create(&config, &presenter));
        for (uint32_t frame = 0u; ok && frame < 4u; ++frame) {
            if (frame == 3u) {
                // No scene draw, as a menu: the last scene frame's vectors must not stay.
                auto clear = clearCommand();
                RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
                present.data.present = {5, frame + 1u};
                ok &= expect("menu clear", d3d_backend_submit(presenter, &clear)) &&
                    expect("menu present", d3d_backend_submit(presenter, &present));
            } else {
                ok &= drawFrame(presenter, frame == 2u ? 0.3f : 0.0f, frame + 1u);
            }
            if (!d3d_backend_motion_probe(presenter, 160u, 120u, vectors[frame])) {
                std::fprintf(stderr, "FAIL motion probe frame %u\n", frame);
                ok = false;
            }
        }
        d3d_backend_destroy(&presenter);
        return ok;
    };
    if (msaa) _putenv_s("RECOMP_D3D_MSAA", "4");
    float first[4][2]{}, second[4][2]{};
    bool passed = run(first_path, "1", first) && run(second_path, "2", second);
    if (msaa) _putenv_s("RECOMP_D3D_MSAA", "");
    d3d_backend_set_quality(1.0f, 1u, false, 0.0f, false);
    const auto close = [](const float (&v)[2], float x, float y) {
        return std::fabs(v[0] - x) < 0.05f && std::fabs(v[1] - y) < 0.05f;
    };
    passed &= first[0][0] == 0.0f && first[0][1] == 0.0f;
    passed &= close(first[1], 0.0f, 0.0f) && close(first[2], 16.0f, 0.0f) && close(first[3], 0.0f, 0.0f);
    // A frame dump's green at x, y: 24-bit rows, bottom-up, after the 54-byte headers.
    const auto green = [](const char *path, unsigned x, unsigned y) {
        unsigned char bgr[3]{};
        if (FILE *file = std::fopen(path, "rb")) {
            std::fseek(file, 54 + (239 - y) * 960 + x * 3, SEEK_SET);
            if (std::fread(bgr, 1, 3, file) != 3) bgr[1] = 0u;
            std::fclose(file);
        }
        return static_cast<unsigned>(bgr[1]);
    };
    unsigned edge_one = 0u, edge_two = 0u, inside_one = 0u, inside_two = 0u;
    // MSAA covers pixel 159 partly in both frames; the vectors are what it checks.
    if (!msaa) {
        edge_one = green(first_path, 159u, 120u), edge_two = green(second_path, 159u, 120u);
        inside_one = green(first_path, 160u, 120u), inside_two = green(second_path, 160u, 120u);
        passed &= edge_one == 0x40u && edge_two == 0xffu && inside_one == 0xffu && inside_two == 0xffu;
    }
    _putenv_s("RECOMP_D3D_JITTER", "");
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_FRAME_DUMP_AT", "");
    DeleteFileA(first_path);
    DeleteFileA(second_path);
    if (msaa) {
        std::fprintf(passed ? stdout : stderr,
            "%s motion vectors msaa=1 first %.3f,%.3f still %.3f,%.3f moved %.3f,%.3f menu %.3f,%.3f edge n/a inside n/a\n",
            passed ? "PASS" : "FAIL", first[0][0], first[0][1], first[1][0], first[1][1],
            first[2][0], first[2][1], first[3][0], first[3][1]);
    } else {
        std::fprintf(passed ? stdout : stderr,
            "%s motion vectors msaa=0 first %.3f,%.3f still %.3f,%.3f moved %.3f,%.3f menu %.3f,%.3f edge %02x->%02x inside %02x/%02x\n",
            passed ? "PASS" : "FAIL", first[0][0], first[0][1], first[1][0], first[1][1],
            first[2][0], first[2][1], first[3][0], first[3][1], edge_one, edge_two, inside_one, inside_two);
    }
    return passed;
}

static bool testQueuedDrawCoverage()
{
    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create queued coverage", recomp_d3d_presenter_create(&config, &presenter))) return false;
    const float vertices[][8] = {{-1,-1,0.5f}, {1,-1,0.5f}, {0,1,0.5f}};
    const uint16_t indices[] = {0,1,2};
    RecompD3dPresenterDrawCommand draw{};
    draw.fvf = 0x112u;
    draw.primitive_type = 5u;
    draw.vertex_bytes = vertices;
    draw.vertex_stride = sizeof vertices[0];
    draw.index_bytes = indices;
    draw.index_count = draw.vertex_count = 3u;
    draw.triangle_count = 1u;
    draw.has_transform = true;
    draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1;
    auto clear = clearCommand();
    bool passed = expect("queued coverage clear", recomp_d3d_presenter_submit(presenter, &clear));
    bool covered = false;
    passed &= expect("queued visible coverage", recomp_d3d_presenter_draw_coverage(presenter, &draw, &covered));
    passed &= covered;
    draw.transform[0] = draw.transform[10] = 0;
    passed &= expect("queued collapsed coverage", recomp_d3d_presenter_draw_coverage(presenter, &draw, &covered));
    passed &= !covered;
    draw.transform[0] = draw.transform[10] = 1;
    passed &= expect("queued visible after collapsed", recomp_d3d_presenter_draw_coverage(presenter, &draw, &covered));
    passed &= covered;
    passed &= destroy(presenter);
    if (passed) std::puts("PASS queued coverage returns each native result after earlier work");
    else std::fprintf(stderr, "FAIL queued coverage result\n");
    return passed;
}

/* Odd- and even-length TRIANGLESTRIP draws with identical state merge into one draw.
   Each join's degenerate triangles keep the appended strip's winding. Every triangle
   is clockwise on screen, the front face COUNTER_CLOCKWISE culling keeps, so a triangle
   that lost its winding would be culled and its centre would stay black. */
static bool testStripMerge()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "stp", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create strip merge", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("strip merge clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, rhw; uint32_t color; };
        // Three indices (one triangle), then four (two), then five (three): the joins see odd and even counts.
        const Vertex odd[] = {{10, 10, 0.5f, 1, 0xff00ff00u}, {60, 10, 0.5f, 1, 0xff00ff00u}, {10, 60, 0.5f, 1, 0xff00ff00u}};
        const Vertex even[] = {{100, 10, 0.5f, 1, 0xff00ff00u}, {160, 10, 0.5f, 1, 0xff00ff00u},
            {100, 60, 0.5f, 1, 0xff00ff00u}, {160, 60, 0.5f, 1, 0xff00ff00u}};
        const Vertex odd_five[] = {{200, 100, 0.5f, 1, 0xff00ff00u}, {260, 100, 0.5f, 1, 0xff00ff00u},
            {200, 150, 0.5f, 1, 0xff00ff00u}, {260, 150, 0.5f, 1, 0xff00ff00u}, {230, 180, 0.5f, 1, 0xff00ff00u}};
        const uint16_t odd_indices[] = {0, 1, 2};
        const uint16_t even_indices[] = {0, 1, 2, 3};
        const uint16_t odd_five_indices[] = {0, 1, 2, 3, 4};
        const auto strip = [&](const Vertex *vertex_data, const uint16_t *index_data, uint32_t count) {
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = count;
            draw.triangle_count = count - 2u;
            draw.vertex_stride = sizeof(Vertex);
            draw.fvf = 0x44u;
            draw.vertex_bytes = vertex_data;
            draw.index_bytes = index_data;
            draw.blend.color_write_mask = 15;
            draw.cull_mode = RECOMP_D3D_CULL_COUNTER_CLOCKWISE;
            return d3d_backend_submit(presenter, &command);
        };
        passed &= expect("strip odd", strip(odd, odd_indices, 3));
        passed &= expect("strip even", strip(even, even_indices, 4));
        passed &= expect("strip odd five", strip(odd_five, odd_five_indices, 5));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5, 1};
        passed &= expect("strip merge present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy strip merge", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            // The centre of each triangle is green; points outside every strip stay black.
            const unsigned lit[][2] = {{26, 26}, {120, 26}, {140, 43}, {220, 116}, {240, 133}, {230, 160}};
            const unsigned dark[][2] = {{55, 55}, {161, 30}, {300, 200}};
            const auto green = [file, &passed](unsigned x, unsigned y) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - y) * 960 + x * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                return static_cast<int>(bgr[1]);
            };
            for (const auto &p : lit) {
                const int value = green(p[0], p[1]);
                if (value < 250) std::fprintf(stderr, "FAIL strip merge (%u,%u) green=%d expected 255\n", p[0], p[1], value);
                passed &= value >= 250;
            }
            for (const auto &p : dark) {
                const int value = green(p[0], p[1]);
                if (value > 5) std::fprintf(stderr, "FAIL strip merge (%u,%u) green=%d expected 0\n", p[0], p[1], value);
                passed &= value <= 5;
            }
            std::fclose(file);
        } else passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS strip merge: odd- and even-length triangle strips keep their winding");
    return passed;
}

/* Output-correctness check for fragment-core uniform deduplication on SDL_GPU:
   consecutive draws sharing fragment fields render identically when the second
   skips a fragment push, and a subsequent fragment-field change still updates. */
static bool testFragmentCoreDedupe()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "fcd", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create fragment core", d3d_backend_create(&config, &presenter));
    struct Vertex { float x, y, z; uint32_t color; };
    const Vertex quad[] = {{-0.1f, 0.1f, 0.5f, 0xffffffffu}, {0.1f, 0.1f, 0.5f, 0xffffffffu},
        {-0.1f, -0.1f, 0.5f, 0xffffffffu}, {0.1f, -0.1f, 0.5f, 0xffffffffu}};
    const uint16_t indices[] = {0u, 1u, 2u, 3u};
    // Same factor twice (the second push is skipped), then two factor changes.
    const struct { float tx; uint32_t factor; } draws[] = {
        {-0.6f, 0xffff0000u}, {-0.2f, 0xffff0000u}, {0.2f, 0xff00ff00u}, {0.6f, 0xff0000ffu}};
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("fragment core clear", d3d_backend_submit(presenter, &clear));
        for (const auto &item : draws) {
            RecompD3dPresenterCommand command{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = command.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4u;
            draw.triangle_count = 2u;
            draw.vertex_stride = sizeof(Vertex);
            draw.fvf = 0x042u;
            draw.vertex_bytes = quad;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15u;
            draw.has_transform = true;
            draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1.0f;
            draw.transform[12] = item.tx;
            draw.use_texture_factor = true;
            draw.texture_factor = item.factor;
            passed &= expect("fragment core draw", d3d_backend_submit(presenter, &command));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u, 1u};
        passed &= expect("fragment core present", d3d_backend_submit(presenter, &present));
    }
    d3d_backend_destroy(&presenter);
    if (FILE *file = std::fopen(path, "rb")) {
        for (const auto &item : draws) {
            const unsigned x = static_cast<unsigned>((item.tx + 1.0f) * 160.0f);
            unsigned char bgr[3]{};
            std::fseek(file, 54L + 119L * 960L + static_cast<long>(x) * 3L, SEEK_SET);
            passed &= std::fread(bgr, 1u, 3u, file) == 3u;
            const uint32_t want = item.factor & 0xffffffu;
            const uint32_t got = static_cast<uint32_t>(bgr[2]) << 16u | static_cast<uint32_t>(bgr[1]) << 8u | bgr[0];
            if (got != want) {
                std::fprintf(stderr, "FAIL fragment core x=%u got=%06X want=%06X\n", x, got, want);
                passed = false;
            }
        }
        std::fclose(file);
    } else {
        passed = false;
    }
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    DeleteFileA(path);
    if (passed) std::puts("PASS fragment core dedupe: matrix-only changes keep each draw's fragment fields");
    return passed;
}

/* A 4:3 high-resolution target into a smaller window exercises the present mips. */
static bool testPresentDownscale()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "dn", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_WIDESCREEN", "0");
    _putenv_s("RECOMP_D3D_SCALE", "6");
    const RecompD3dPresenterConfig downscale_config = {
        720u, 480u, RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM,
        RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8};
    // A 4:3 target at scale 6 is 3840x2880, whatever the window.
    const uint32_t target_height = downscale_config.height * 6u, target_width = target_height * 4u / 3u;
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create present downscale", d3d_backend_create(&downscale_config, &presenter));
    bool skipped = false;
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff336699u;
        passed &= expect("downscale clear", d3d_backend_submit(presenter, &clear));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u, 1u};
        passed &= expect("downscale present", d3d_backend_submit(presenter, &present));
#ifdef RECOMP_TEST_D3D11
        RECT rect{};
        // The fitted picture must be smaller than the target, or the mip path never runs.
        if (!GetClientRect(presenterWindow(), &rect)) {
            std::fprintf(stderr, "FAIL downscale window has no client rect\n");
            passed = false;
        } else if (static_cast<uint32_t>(rect.right) >= target_width &&
                static_cast<uint32_t>(rect.bottom) >= target_height) {
            ++skipped_tests;
            std::printf("SKIP downscale window %ldx%ld is not smaller than %ux%u\n",
                rect.right, rect.bottom, target_width, target_height);
            skipped = true;
        }
#endif
    }
    d3d_backend_destroy(&presenter);
    if (FILE *file = std::fopen(path, "rb")) {
        uint32_t width = 0u, height = 0u;
        std::fseek(file, 18, SEEK_SET);
        passed &= std::fread(&width, 4, 1, file) == 1 && std::fread(&height, 4, 1, file) == 1;
        std::fclose(file);
        passed &= width == target_width && height == target_height;
    } else passed = false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_WIDESCREEN", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    DeleteFileA(path);
    if (passed && !skipped) std::puts("PASS 4:3 high-resolution present downscales into a smaller window");
    return passed;
}
// A full-frame MSAA target sampled, redrawn and sampled again must show the redraw.
static bool testResampledMsaaTarget()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "rs", 0, path)) return false;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    _putenv_s("RECOMP_D3D_SCALE", "2");
    _putenv_s("RECOMP_D3D_MSAA", "4");
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create resampled target", d3d_backend_create(&config, &presenter));
    if (passed) {
        RecompD3dPresenterTarget target{};
        target.offscreen = true;
        target.color.data = 0x10000u;
        target.color.format_byte = 0x12u;
        target.color.bits_per_pixel = 32u;
        target.color.width = 320u; target.color.height = 240u; target.color.pitch = 1280u;
        target.color.linear = true;
        const float quad[4][7] = {{0,0,0,1,0,0,0}, {320,0,0,1,0,320,0},
            {0,240,0,1,0,0,240}, {320,240,0,1,0,320,240}};
        const uint16_t indices[] = {0,1,2,3};
        RecompD3dPresenterCommand composite{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
        auto &draw = composite.data.draw;
        draw.fvf = 0x144u;
        draw.vertex_stride = sizeof quad[0];
        draw.vertex_count = draw.index_count = 4u;
        draw.triangle_count = 2u;
        draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
        draw.vertex_bytes = quad;
        draw.index_bytes = indices;
        draw.blend.color_write_mask = 15u;
        draw.has_texture = true;
        draw.texture = target.color;
        draw.address_u = draw.address_v = 3u;
        draw.directional.stage_mode = true;
        draw.directional.stage[0] = draw.directional.stage[3] = 1u;
        for (const uint32_t color : {0xffff0000u, 0xff00ff00u}) {
            auto clear = clearCommand();
            clear.data.clear.target = target;
            clear.data.clear.clear_depth = false;
            clear.data.clear.color = color;
            passed &= expect("resampled target clear", d3d_backend_submit(presenter, &clear));
            passed &= expect("resampled target composite", d3d_backend_submit(presenter, &composite));
        }
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u, 1u};
        passed &= expect("resampled present", d3d_backend_submit(presenter, &present));
        passed &= expect("resampled release", d3d_backend_release_memory(presenter, 0x10000u, 4096u, true));
    }
    d3d_backend_destroy(&presenter);
    unsigned char bgr[3]{};
    if (FILE *file = std::fopen(path, "rb")) {
        std::fseek(file, 54 + 239 * 1920 + 320 * 3, SEEK_SET);
        passed &= std::fread(bgr, 1, 3, file) == 3;
        std::fclose(file);
    } else passed = false;
    passed &= bgr[0] < 8u && bgr[1] > 247u && bgr[2] < 8u;
    _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
    _putenv_s("RECOMP_D3D_SCALE", "");
    _putenv_s("RECOMP_D3D_MSAA", "");
    DeleteFileA(path);
    std::fprintf(passed ? stdout : stderr, "%s resampled MSAA target shows its redraw BGR=%u,%u,%u\n",
        passed ? "PASS" : "FAIL", bgr[0], bgr[1], bgr[2]);
    return passed;
}

#if defined(_WIN32) && !defined(RECOMP_TEST_D3D11)
/* Direct3D 12 takes only DXIL, so the shaders the game's first frames use and
   SMAA's three passes compile through SDL_shadercross and become SDL_GPU
   shaders on a Direct3D 12 device. */
static bool testDxilShaders()
{
    if (!recomp_shader_dxil_available()) {
        ++skipped_tests;
        std::puts("SKIP dxil shaders: no dxcompiler.dll and dxil.dll beside the test");
        return true;
    }
    SDL_GPUDevice *device = SDL_InitSubSystem(SDL_INIT_VIDEO)
        ? SDL_CreateGPUDevice(SDL_GPU_SHADERFORMAT_DXIL, false, "direct3d12") : nullptr;
    if (device == nullptr) {
        ++skipped_tests;
        std::printf("SKIP dxil shaders: no Direct3D 12 device: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return true;
    }
    bool passed = true;
    const auto create = [device, &passed](const std::string &source, const char *entry, bool vertex,
                             const std::vector<std::string> &defines, Uint32 samplers,
                             Uint32 uniform_buffers) {
        RecompCompiledShader compiled;
        std::string error;
        if (!recomp_shader_compile(source, entry, vertex, RecompShaderTarget::Dxil, defines, compiled,
                error)) {
            std::fprintf(stderr, "FAIL dxil %s compile: %s\n", entry, error.c_str());
            passed = false;
            return false;
        }
        SDL_GPUShaderCreateInfo info{};
        info.code = compiled.code.data();
        info.code_size = compiled.code.size();
        info.entrypoint = compiled.entry_point.c_str();
        info.format = SDL_GPU_SHADERFORMAT_DXIL;
        info.stage = vertex ? SDL_GPU_SHADERSTAGE_VERTEX : SDL_GPU_SHADERSTAGE_FRAGMENT;
        info.num_samplers = samplers;
        info.num_uniform_buffers = uniform_buffers;
        SDL_GPUShader *shader = SDL_CreateGPUShader(device, &info);
        if (shader == nullptr) {
            std::fprintf(stderr, "FAIL dxil %s create: %s\n", entry, SDL_GetError());
            passed = false;
            return false;
        }
        SDL_ReleaseGPUShader(device, shader);
        return true;
    };
    unsigned draws = 0u;
    // Every boot FVF with each discard and per-pixel lighting combination, as the presenter builds them.
    for (const RecompD3dBootDrawShader &boot : kRecompD3dBootDrawShaders)
    for (unsigned variant = 0u; variant < 4u; ++variant) {
        const uint32_t fvf = boot.fvf;
        RecompD3dDrawShaderKey key{fvf, 0u, nullptr, false, boot.depth_bias, false, boot.projected_stages};
        key.alpha_discard = (variant & 1u) != 0u;
        key.per_pixel_lighting = (variant & 2u) != 0u;
        RecompD3dVertexLayout layout{};
        std::string source;
        if (!recomp_d3d_draw_shader_source(key, layout, source)) {
            std::fprintf(stderr, "FAIL dxil draw shader fvf=0x%03X has no source\n", fvf);
            passed = false;
            continue;
        }
        source = recomp_shader_draw_bindings(source);
        source = recomp_shader_keep_interpolants(source);
        const bool lit_fvf = recomp_d3d_draw_lit_layout(layout);
        const uint32_t vs_buffers = layout.texcoord_offset != RECOMP_D3D_FVF_ABSENT ? 4u : lit_fvf ? 3u : 1u;
        // The fragment shader reads the lighting buffer only for per-pixel lighting.
        const uint32_t ps_buffers = boot.projected_stages ? 4u : lit_fvf && key.per_pixel_lighting ? 3u : 1u;
        const bool vertex = create(source, "vs_main", true, {}, 0u, vs_buffers);
        const bool fragment = create(source, "ps_main", false, {}, 4u, ps_buffers);
        if (vertex && fragment) ++draws;
    }
    std::string smaa;
    std::vector<std::string> smaa_defines;
    d3d_backend_smaa_source(1920u, 1080u, smaa, smaa_defines);
    static const char *const passes[3] = {"edges", "weights", "blend"};
    for (unsigned p = 0u; p < 3u; ++p) {
        const std::string vertex = std::string("vs_") + passes[p];
        const std::string fragment = std::string("ps_") + passes[p];
        passed &= create(smaa, vertex.c_str(), true, smaa_defines, 0u, 0u);
        passed &= create(smaa, fragment.c_str(), false, smaa_defines, 5u, p == 2u ? 1u : 0u);
    }
    SDL_DestroyGPUDevice(device);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    if (passed) {
        std::printf("PASS dxil: %u draw shaders (boot FVFs with discard and lighting variants) and SMAA's three passes\n", draws);
    }
    return passed;
}
#endif

/* Regression: recompD3dEnvFlag parses boolean strings consistently across both
   presenters and falls back to default_value for empty or unknown strings. */
static bool testEnvFlag()
{
    static constexpr const char *kProbe = "RECOMP_TEST_ENV_FLAG_PROBE";
    struct ProbeGuard {
        ~ProbeGuard() { _putenv_s(kProbe, ""); }
    } guard;
    bool passed = true;
    const auto check = [&](const char *value, bool expected_when_default_false, bool expected_when_default_true) {
        _putenv_s(kProbe, value);
        const bool a = recompD3dEnvFlag(kProbe, false);
        const bool b = recompD3dEnvFlag(kProbe, true);
        if (a != expected_when_default_false || b != expected_when_default_true) {
            std::fprintf(stderr, "FAIL env_flag value='%s' got=(%d,%d) expected=(%d,%d)\n",
                value, a ? 1 : 0, b ? 1 : 0,
                expected_when_default_false ? 1 : 0, expected_when_default_true ? 1 : 0);
            passed = false;
        }
    };
    for (const char *falsy : {"0", "false", "FALSE", "False", "off", "OFF", "no", "NO"}) {
        check(falsy, false, false);
    }
    for (const char *truthy : {"1", "true", "TRUE", "True", "on", "ON", "yes", "YES"}) {
        check(truthy, true, true);
    }
    for (const char *fallback : {"", "maybe", "2", "yesno"}) {
        check(fallback, false, true);
    }
    if (passed) std::puts("PASS recompD3dEnvFlag parses truthy, falsy, and fallback values");
    return passed;
}

/* Regression: rewriting a linear_bgra texture at the same guest address between
   two draws in the same frame (without an intervening present) must upload the
   updated pixels for the second draw instead of serving stale cached pixels. */
static bool testLinearBgraMidFrameUpdate()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "lbu", 0, path)) return false;
    struct Cleanup {
        const char *file;
        ~Cleanup()
        {
            _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
            DeleteFileA(file);
        }
    } cleanup{path};
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create linear_bgra update", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("linear_bgra clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, rhw; uint32_t diffuse; float u, v; };
        const uint16_t indices[] = {0, 1, 2, 3};
        std::vector<uint32_t> small_tex(2u * 2u, 0xffff0000u);
        std::vector<uint32_t> large_tex(32u * 32u, 0xff0000ffu);
        const auto submitStripe = [&](float x0, float x1, uint32_t addr, uint32_t side,
                                      std::vector<uint32_t> &tex, uint32_t color) {
            std::fill(tex.begin(), tex.end(), color);
            const Vertex quad[] = {
                {x0, 0.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 0.0f},
                {x1, 0.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 0.0f},
                {x0, 240.0f, 0.25f, 1.0f, 0xffffffffu, 0.0f, 1.0f},
                {x1, 240.0f, 0.25f, 1.0f, 0xffffffffu, 1.0f, 1.0f},
            };
            RecompD3dPresenterCommand cmd{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = cmd.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4u;
            draw.triangle_count = 2u;
            draw.vertex_stride = sizeof(Vertex);
            draw.fvf = 0x144u;
            draw.vertex_bytes = quad;
            draw.index_bytes = indices;
            draw.blend.color_write_mask = 15u;
            draw.has_texture = true;
            draw.address_u = draw.address_v = 3u;
            draw.texture.format_byte = 0x12u;
            draw.texture.linear = true;
            draw.texture.bits_per_pixel = 32u;
            draw.texture.width = draw.texture.height = side;
            draw.texture.mip_levels = 1u;
            draw.texture.pitch = side * 4u;
            draw.texture.data = addr;
            draw.texture_bytes = tex.data();
            draw.texture_byte_count = static_cast<uint32_t>(tex.size() * sizeof(uint32_t));
            return expect("linear_bgra mid-frame draw", d3d_backend_submit(presenter, &cmd));
        };
        // Same guest addresses rewritten mid-frame (no present between draws):
        // small (<= 1024 B) red -> green, large (> 1024 B) blue -> yellow.
        passed &= submitStripe(0.0f, 80.0f, 0x2000u, 2u, small_tex, 0xffff0000u);
        passed &= submitStripe(80.0f, 160.0f, 0x2000u, 2u, small_tex, 0xff00ff00u);
        passed &= submitStripe(160.0f, 240.0f, 0x4000u, 32u, large_tex, 0xff0000ffu);
        passed &= submitStripe(240.0f, 320.0f, 0x4000u, 32u, large_tex, 0xffffff00u);
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u, 1u};
        passed &= expect("linear_bgra present", d3d_backend_submit(presenter, &present));
        passed &= expect("destroy linear_bgra", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            const unsigned xs[] = {40u, 120u, 200u, 280u};
            const int expected_bgr[4][3] = {
                {0, 0, 255},     // red
                {0, 255, 0},     // green
                {255, 0, 0},     // blue
                {0, 255, 255},   // yellow
            };
            for (unsigned i = 0u; i < 4u; ++i) {
                unsigned char bgr[3]{};
                std::fseek(file, 54 + (239 - 120) * 960 + xs[i] * 3, SEEK_SET);
                passed &= std::fread(bgr, 1, 3, file) == 3;
                const bool ok = std::abs(int(bgr[0]) - expected_bgr[i][0]) <= 3 &&
                    std::abs(int(bgr[1]) - expected_bgr[i][1]) <= 3 &&
                    std::abs(int(bgr[2]) - expected_bgr[i][2]) <= 3;
                if (!ok) {
                    std::fprintf(stderr, "FAIL linear_bgra stripe %u BGR=%u,%u,%u expected=%d,%d,%d\n",
                        i, bgr[0], bgr[1], bgr[2],
                        expected_bgr[i][0], expected_bgr[i][1], expected_bgr[i][2]);
                }
                passed &= ok;
            }
            std::fclose(file);
        } else passed = false;
    }
    if (passed) std::puts("PASS mid-frame linear_bgra updates render both draws accurately");
    return passed;
}

/* Regression: a draw inside an open visibility query that binds multiple
   textures/samplers and forces sampler + texture retirement before queueDraw
   must not dereference released GPU resources and must render + count cleanly. */
static bool testVisibilityRetiredResources()
{
    char folder[MAX_PATH], path[MAX_PATH];
    if (!GetTempPathA(MAX_PATH, folder) || !GetTempFileNameA(folder, "vrr", 0, path)) return false;
    struct Cleanup {
        const char *file;
        ~Cleanup()
        {
            _putenv_s("RECOMP_D3D_FRAME_DUMP", "");
            DeleteFileA(file);
        }
    } cleanup{path};
    _putenv_s("RECOMP_D3D_FRAME_DUMP", path);
    RecompD3dPresenter *presenter = nullptr;
    bool passed = expect("create visibility retired", d3d_backend_create(&config, &presenter));
    if (passed) {
        auto clear = clearCommand();
        clear.data.clear.color = 0xff000000u;
        passed &= expect("visibility retired clear", d3d_backend_submit(presenter, &clear));
        struct Vertex { float x, y, z, nx, ny, nz, u, v; };
        const uint16_t indices[] = {0, 1, 2, 3};
        const auto makeDraw = [&](const Vertex (&verts)[4], const uint32_t &base,
                                  const uint32_t &env, const uint32_t &stage2,
                                  float bias0, float bias1, float bias2, bool depth_write) {
            RecompD3dPresenterCommand cmd{RECOMP_D3D_PRESENTER_COMMAND_DRAW};
            auto &draw = cmd.data.draw;
            draw.primitive_type = RECOMP_D3D_PT_TRIANGLESTRIP;
            draw.index_count = draw.vertex_count = 4u;
            draw.triangle_count = 2u;
            draw.vertex_stride = sizeof(Vertex);
            draw.vertex_bytes = verts;
            draw.index_bytes = indices;
            draw.fvf = 0x112u;
            draw.has_transform = true;
            draw.transform[0] = draw.transform[5] = draw.transform[10] = draw.transform[15] = 1.0f;
            draw.blend.color_write_mask = 15u;
            draw.depth.depth_test_enable = true;
            draw.depth.depth_write_enable = depth_write;
            draw.depth.depth_func = RECOMP_D3D_COMPARE_LESS_EQUAL;
            draw.has_texture = draw.has_reflection = draw.reflection_stage2 = true;
            draw.reflection_mesh_uv = draw.reflection_stage2_mesh_uv = true;
            draw.texture.data = 0x1000u;
            draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
            draw.texture.bits_per_pixel = 32u;
            draw.texture.width = draw.texture.height = draw.texture.mip_levels = 1u;
            draw.texture_bytes = &base;
            draw.texture_byte_count = sizeof base;
            draw.mip_lod_bias = bias0;
            draw.reflection_texture = draw.texture;
            draw.reflection_texture.data = 0x2000u;
            draw.reflection_bytes = &env;
            draw.reflection_byte_count = sizeof env;
            draw.reflection_mip_lod_bias = bias1;
            draw.reflection_stage2_texture = draw.texture;
            draw.reflection_stage2_texture.data = 0x3000u;
            draw.reflection_stage2_bytes = &stage2;
            draw.reflection_stage2_byte_count = sizeof stage2;
            draw.reflection_stage2_mip_lod_bias = bias2;
            draw.reflection_diffuse[0] = draw.reflection_diffuse[1] =
                draw.reflection_diffuse[2] = draw.reflection_diffuse[3] = 1.0f;
            draw.reflection_world_view[0] = draw.reflection_world_view[5] =
                draw.reflection_world_view[10] = draw.reflection_world_view[15] = 1.0f;
            std::memcpy(draw.reflection_normal, draw.reflection_world_view, sizeof draw.reflection_normal);
            return cmd;
        };
        // Fill all 128 sampler slots and populate textures 0x1000..0x3000 so subsequent
        // multi-sampler draws inside the visibility query force sampler + texture retirement.
        const Vertex warmup_quad[4] = {
            {-1.0f, 1.0f, 0.9f, 0, 0, 1, 0, 0}, {-0.99f, 1.0f, 0.9f, 0, 0, 1, 1, 0},
            {-1.0f, 0.99f, 0.9f, 0, 0, 1, 0, 1}, {-0.99f, 0.99f, 0.9f, 0, 0, 1, 1, 1},
        };
        uint32_t base = 0xff0000ffu, env = 0x00000000u, stage2 = 0x00000000u;
        for (unsigned i = 0u; i < 130u && passed; ++i) {
            const float bias = -15.0f + static_cast<float>(i) * 0.125f;
            auto cmd = makeDraw(warmup_quad, base, env, stage2, bias, bias, bias, false);
            passed &= expect("visibility retired warmup", d3d_backend_submit(presenter, &cmd));
        }

        RecompD3dPresenterCommand begin{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN};
        RecompD3dPresenterCommand end{RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END};
        end.data.visibility_index = 1u;
        passed &= expect("visibility retired begin", d3d_backend_submit(presenter, &begin));

        // Left half: pure red via stage 0 (0x1000u mutated -> retires old texture), 3 new biases -> retires samplers.
        const Vertex left_quad[4] = {
            {-1.0f, 1.0f, 0.5f, 0, 0, 1, 0, 0}, {0.0f, 1.0f, 0.5f, 0, 0, 1, 1, 0},
            {-1.0f, -1.0f, 0.5f, 0, 0, 1, 0, 1}, {0.0f, -1.0f, 0.5f, 0, 0, 1, 1, 1},
        };
        base = 0xffff0000u;
        env = 0x00000001u;
        stage2 = 0x00000001u;
        auto left_cmd = makeDraw(left_quad, base, env, stage2, 2.0f, 2.25f, 2.5f, true);
        passed &= expect("visibility retired left", d3d_backend_submit(presenter, &left_cmd));

        // Right half: pure green via stage 2 (all 3 textures mutated + 3 new biases + depth write flush).
        const Vertex right_quad[4] = {
            {0.0f, 1.0f, 0.5f, 0, 0, 1, 0, 0}, {1.0f, 1.0f, 0.5f, 0, 0, 1, 1, 0},
            {0.0f, -1.0f, 0.5f, 0, 0, 1, 0, 1}, {1.0f, -1.0f, 0.5f, 0, 0, 1, 1, 1},
        };
        base = 0xff0000ffu;
        env = 0x00000002u;
        stage2 = 0xff00ff00u;
        auto right_cmd = makeDraw(right_quad, base, env, stage2, 3.0f, 3.25f, 3.5f, true);
        passed &= expect("visibility retired right", d3d_backend_submit(presenter, &right_cmd));

        passed &= expect("visibility retired end", d3d_backend_submit(presenter, &end));
        RecompD3dPresenterCommand present{RECOMP_D3D_PRESENTER_COMMAND_PRESENT};
        present.data.present = {5u, 1u};
        passed &= expect("visibility retired present", d3d_backend_submit(presenter, &present));

        uint32_t query_index = 0u, counted = 0u;
        D3dBackendVisibilityPoll poll = D3D_BACKEND_VISIBILITY_PENDING;
        const ULONGLONG deadline = GetTickCount64() + 5000u;
        while (passed && poll == D3D_BACKEND_VISIBILITY_PENDING && GetTickCount64() < deadline) {
            poll = d3d_backend_poll_visibility(presenter, &query_index, &counted);
        }
        if (poll != D3D_BACKEND_VISIBILITY_READY || query_index != 1u || counted != 320u * 240u) {
            std::fprintf(stderr, "FAIL visibility retired poll=%d index=%u pixels=%u\n",
                poll, query_index, counted);
            passed = false;
        }
        passed &= expect("destroy visibility retired", d3d_backend_destroy(&presenter));
        if (FILE *file = std::fopen(path, "rb")) {
            unsigned char left_bgr[3]{}, right_bgr[3]{};
            std::fseek(file, 54 + (239 - 120) * 960 + 80 * 3, SEEK_SET);
            passed &= std::fread(left_bgr, 1, 3, file) == 3;
            std::fseek(file, 54 + (239 - 120) * 960 + 240 * 3, SEEK_SET);
            passed &= std::fread(right_bgr, 1, 3, file) == 3;
            const bool left_ok = left_bgr[0] < 4 && left_bgr[1] < 4 && left_bgr[2] > 250;
            const bool right_ok = right_bgr[0] < 4 && right_bgr[1] > 250 && right_bgr[2] < 4;
            if (!left_ok || !right_ok) {
                std::fprintf(stderr, "FAIL visibility retired left=%u,%u,%u right=%u,%u,%u\n",
                    left_bgr[0], left_bgr[1], left_bgr[2], right_bgr[0], right_bgr[1], right_bgr[2]);
            }
            passed &= left_ok && right_ok;
            std::fclose(file);
        } else passed = false;
    }
    if (passed) std::puts("PASS visibility draw survives sampler and texture retirement");
    return passed;
}

#ifndef RECOMP_TEST_D3D11
#include "d3d_presenter_hdr_test.h"
#endif
#include "d3d_presenter_interp_test.h"

int main(int argc, char **argv)
{
    const char *filter = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--filter") == 0) {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "Usage: %s [--filter <substr>]\n", argv[0]);
                return 2;
            }
            filter = argv[++i];
        } else if (std::strncmp(argv[i], "--filter=", 9) == 0) {
            filter = argv[i] + 9;
        } else {
            std::fprintf(stderr, "Unknown option: %s\nUsage: %s [--filter <substr>]\n", argv[i], argv[0]);
            return 2;
        }
    }
    const bool strict_gpu = recompD3dEnvFlag("RECOMP_TEST_STRICT_GPU", false);

#if defined(_WIN32) && !defined(RECOMP_TEST_D3D11)
    // Hosted Windows CI has no GPU driver; ctest counts this as a skip. A run
    // that asked for Direct3D 12 creates that device instead of Vulkan.
    SDL_GPUDevice *gpu = SDL_InitSubSystem(SDL_INIT_VIDEO)
        ? SDL_CreateGPUDevice(recomp_shader_dxil_requested()
            ? SDL_GPU_SHADERFORMAT_DXIL : SDL_GPU_SHADERFORMAT_SPIRV, false, nullptr) : nullptr;
    if (gpu == nullptr) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        if (strict_gpu) {
            std::fprintf(stderr, "FAIL no SDL_GPU device under RECOMP_TEST_STRICT_GPU: %s\n", SDL_GetError());
            return 1;
        }
        std::printf("SKIP no SDL_GPU device: %s\n", SDL_GetError());
        return 77;
    }
    std::printf("SDL_GPU driver: %s\n", SDL_GetGPUDeviceDriver(gpu));
    SDL_DestroyGPUDevice(gpu);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
#endif

    // Share one temporary shader cache across all non-cache subtests so shaders
    // compile once per variant instead of repeating across 40+ presenter runs.
    struct SharedShaderCache {
        std::string original;
        std::filesystem::path temp_root;
        std::string shared_dir;
        SharedShaderCache()
        {
            const char *existing = std::getenv("RECOMP_SHADER_CACHE");
            if (existing != nullptr && existing[0] != '\0') {
                original = existing;
                shared_dir = existing;
                return;
            }
            char temp[MAX_PATH];
            if (GetTempPathA(MAX_PATH, temp)) {
                temp_root = std::filesystem::path(temp) /
                    ("recomp-test-shader-cache-" + std::to_string(GetCurrentProcessId()) + "-" +
                        std::to_string(GetTickCount64()));
                shared_dir = (temp_root / "cache").string();
            }
        }
        void apply(bool isolated) const
        {
            _putenv_s("RECOMP_SHADER_CACHE", isolated ? "" : shared_dir.c_str());
        }
        ~SharedShaderCache()
        {
            _putenv_s("RECOMP_SHADER_CACHE", original.c_str());
            if (!temp_root.empty()) {
                std::error_code error;
                std::filesystem::remove_all(temp_root, error);
            }
        }
    } shader_cache;

    recomp_d3d_presenter_set_immediate_present(false);
    struct TestCase {
        const char *name;
        bool (*fn)();
        bool isolated_cache;
    };
    const TestCase tests[] = {
        {"precompile_boot_shaders", [] { return testPrecompileBootShaders(); }, false},
#if defined(_WIN32) && !defined(RECOMP_TEST_D3D11)
        {"dxil_shaders", [] { return testDxilShaders(); }, false},
#endif
        {"shader_cache_isolation", [] { return testShaderCacheIsolation(); }, true},
        {"env_flag", [] { return testEnvFlag(); }, false},
        {"linear_bgra_mid_frame_update", [] { return testLinearBgraMidFrameUpdate(); }, false},
        {"visibility_retired_resources", [] { return testVisibilityRetiredResources(); }, false},
        {"resampled_msaa_target", [] { return testResampledMsaaTarget(); }, false},
        {"widescreen_aa_off", [] { return testWidescreenAntialiasing(false, false); }, false},
        {"widescreen_aa_msaa", [] { return testWidescreenAntialiasing(true, false); }, false},
        {"widescreen_aa_smaa", [] { return testWidescreenAntialiasing(false, true); }, false},
        {"widescreen_aa_msaa_smaa", [] { return testWidescreenAntialiasing(true, true); }, false},
        {"widescreen_aa_1080p", [] { return testWidescreenAntialiasing(false, false, 1080u); }, false},
        {"widescreen_aa_1080p_msaa32_smaa", [] { return testWidescreenAntialiasing(true, true, 1080u, 32u); }, false},
        {"sharpen_off", [] { return testSharpen(false, false); }, false},
        {"sharpen_on", [] { return testSharpen(true, false); }, false},
        {"draw_coverage", [] { return testDrawCoverage(); }, false},
        {"draw_coverage_depth", [] { return testDrawCoverage(true); }, false},
        {"queued_draw_coverage", [] { return testQueuedDrawCoverage(); }, false},
        {"strip_merge", [] { return testStripMerge(); }, false},
        {"fragment_core_dedupe", [] { return testFragmentCoreDedupe(); }, false},
#ifdef RECOMP_TEST_D3D11
        {"fullscreen_keys", [] { return testFullscreenKeys(); }, false},
        {"fullscreen_keys_start_fs", [] { return testFullscreenKeys(true); }, false},
#endif
#ifdef RECOMP_TEST_WORKER
        {"one_frame_in_flight", [] { return testOneFrameInFlight(); }, false},
#endif
        {"ticks", [] { return testTicks(); }, false},
        {"frame_clock_pacing", [] { return testFrameClockPacing(); }, false},
        {"captured_draw", [] { return testCapturedDraw(); }, false},
        {"mip_sampler", [] { return testMipSampler(); }, false},
        {"uncompressed_mip_chain", [] { return testUncompressedMipChain(); }, false},
        {"texture_burst", [] { return testTextureBurst(); }, false},
        {"upscale_swap", [] { return testUpscaleSwap(); }, false},
        {"point_min_mag_filter", [] { return testPointMinMagFilter(); }, false},
        {"lines", [] { return testLines(); }, false},
        {"lighting", [] { return testLighting(); }, false},
        {"per_pixel_lighting", [] { return testPerPixelLighting(); }, false},
        {"reflection_stage2", [] { return testReflectionStage2(); }, false},
        {"reflection_stage2_swap", [] { return testReflectionStage2(true); }, false},
        {"reflection_stage2_skip", [] { return testReflectionStage2(false, true); }, false},
        {"reflection_addr_default", [] { return testReflectionAddress(false); }, false},
        {"reflection_addr_texgen", [] { return testReflectionAddress(true); }, false},
        {"reflection_addr_texgen_uv", [] { return testReflectionAddress(true, true); }, false},
        {"reflection_addr_skip_diffuse", [] { return testReflectionAddress(false, false, true); }, false},
        {"reflection_addr_texgen_stage0", [] { return testReflectionAddress(true, false, false, true); }, false},
        {"reflection_addr_clamp_neg", [] { return testReflectionAddress(false, false, false, false, -1.0f, true); }, false},
        {"reflection_addr_clamp_0", [] { return testReflectionAddress(false, false, false, false, 0.0f); }, false},
        {"reflection_addr_clamp_05", [] { return testReflectionAddress(false, false, false, false, 0.5f); }, false},
        {"reflection_addr_clamp_1", [] { return testReflectionAddress(false, false, false, false, 1.0f); }, false},
        {"screen_space_offset_scissor", [] { return testScreenSpaceOffsetAndScissor(); }, false},
        {"bright_pass", [] { return testBrightPass(); }, false},
        {"distortion", [] { return testDistortion(); }, false},
        {"stage_effect", [] { return testStageEffect(); }, false},
        {"volume", [] { return testVolume(); }, false},
        {"volume_filtered", [] { return testVolume(true); }, false},
        {"frame_buffer_blend", [] { return testFrameBufferBlend(); }, false},
        {"depth_bias", [] { return testDepthBias(); }, false},
        {"depth_bias_scaled", [] { return testDepthBias(true); }, false},
        {"card", [] { return testCard(); }, false},
        {"scaled_msaa_depth_bias", [] { return testScaledMsaaDepthBias(); }, false},
        {"program_max_slt", [] { return testProgramMaxSlt(); }, false},
#ifndef RECOMP_TEST_D3D11
        {"native_depth_bias", [] { return testNativeDepthBias(); }, false},
        {"boot_program_shaders", [] { return testBootProgramShaders(false); }, false},
        {"boot_program_shaders_msaa", [] { return testBootProgramShaders(true); }, false},
        {"hdr_allowed", [] { return testHdrAllowed(); }, false},
#endif
        {"program_lit_sge", [] { return testProgramLitSge(); }, false},
        {"stage_bump", [] { return testStageBump(); }, false},
        {"stage_water", [] { return testStageWater(false); }, false},
        {"stage_water_alt", [] { return testStageWater(true); }, false},
        {"visibility", [] { return testVisibility(); }, false},
        {"close_unscaled", [] { return testClose(false); }, false},
        {"close_scaled", [] { return testClose(true); }, false},
        {"present_downscale", [] { return testPresentDownscale(); }, false},
        {"live_quality", [] { return testLiveQuality(); }, false},
        {"sharpen_live", [] { return testSharpen(false, true); }, false},
        {"ambient_occlusion", [] { return testAmbientOcclusion(false); }, false},
        {"ambient_occlusion_live", [] { return testAmbientOcclusion(true); }, false},
        {"motion_vectors", [] { return testMotionVectors(false); }, false},
        {"motion_vectors_msaa", [] { return testMotionVectors(true); }, false},
        {"native_interpolation", [] { return testNativeInterpolation(); }, false},
#ifndef RECOMP_TEST_D3D11
        {"native_interpolation_replay_cache", [] { return testReplayCache(); }, false},
#endif
    };

    unsigned ran = 0u;
    std::vector<const char *> failed;
    for (const TestCase &test : tests) {
        if (filter != nullptr && std::strstr(test.name, filter) == nullptr) continue;
        ++ran;
        shader_cache.apply(test.isolated_cache);
        const unsigned skips_before = skipped_tests;
        const auto started = std::chrono::steady_clock::now();
        const bool ok = test.fn();
        const double elapsed_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - started).count();
        const char *tag = !ok ? "FAIL" : (skipped_tests > skips_before ? "SKIP" : "PASS");
        std::fprintf(ok ? stdout : stderr, "[%s] %s (%.1f ms)\n", tag, test.name, elapsed_ms);
        if (!ok) failed.push_back(test.name);
    }
    if (ran == 0u) {
        std::fprintf(stderr, "FAIL no presenter tests matched --filter '%s'\n", filter);
        return 1;
    }
    if (!failed.empty()) {
        std::fprintf(stderr, "FAIL presenter render thread: %zu/%u failed:", failed.size(), ran);
        for (const char *name : failed) std::fprintf(stderr, " %s", name);
        std::fputc('\n', stderr);
        return 1;
    }
    if (skipped_tests != 0u && strict_gpu) {
        std::fprintf(stderr,
            "FAIL presenter render thread: %u test(s) skipped under RECOMP_TEST_STRICT_GPU\n",
            skipped_tests);
        return 1;
    }
    std::printf("PASS presenter render thread (%u ran, %u skipped)\n", ran, skipped_tests);
    return 0;
}
