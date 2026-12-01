// SPDX-License-Identifier: GPL-3.0-or-later
/* The SDL_GPU presenter's scRGB test. d3d_presenter_thread_test.cpp includes it
   before main, after the helpers it uses; it sits in its own file to keep that
   one under public-export.json's file size limit. */

/* Only Vulkan needs the scRGB present, and RECOMP_D3D_HDR=0 keeps every window SDR. */
static bool testHdrAllowed()
{
    bool passed = true;
    for (const bool off : {false, true}) {
        _putenv_s("RECOMP_D3D_HDR", off ? "0" : "");
        RecompD3dPresenter *presenter = nullptr;
        passed &= expect("create hdr", d3d_backend_create(&config, &presenter));
        if (presenter == nullptr) continue;
#ifdef __APPLE__
        const bool expected = false;  // Metal
#else
        const bool expected = !off && !recomp_shader_dxil_requested();
#endif
        if (d3d_backend_hdr_allowed(presenter) != expected) {
            std::fprintf(stderr, "FAIL scRGB allowed with RECOMP_D3D_HDR=%s\n", off ? "0" : "unset");
            passed = false;
        }
        passed &= expect("destroy hdr", d3d_backend_destroy(&presenter));
    }
    _putenv_s("RECOMP_D3D_HDR", "");
    if (passed) std::puts("PASS scRGB only on Vulkan and off with RECOMP_D3D_HDR=0");
    return passed;
}
