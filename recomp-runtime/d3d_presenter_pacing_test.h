// SPDX-License-Identifier: GPL-3.0-or-later
/* The frame clock's pacing test. d3d_presenter_thread_test.cpp includes it
   before main, after the helpers it uses; it sits in its own file to keep that
   one under public-export.json's file size limit. */

/* Under the frame clock the guest advances one frame per present, so the
   presenter holds real presents to 60 a second: a display accepting them
   faster would run the guest fast. */
static bool testFrameClockPacing()
{
    RecompD3dPresenter *presenter = nullptr;
    if (!expect("create pacing", recomp_d3d_presenter_create(&config, &presenter))) return false;
    uint32_t swap = 1u;
    bool passed = expect("pacing first frame", tick(presenter, swap++));
    recomp_xapi_frame_clock_set_enabled(true);
    /* A 120 or 240 Hz display paces with its swap chain's sync interval instead,
       and that queue takes its first few presents at once; time the rate after. */
    for (unsigned i = 0u; i < 4u && passed; ++i) passed &= expect("queued tick", tick(presenter, swap++));
    passed &= expect("queued flush", recomp_d3d_presenter_flush(presenter, true));
    const auto start = std::chrono::steady_clock::now();
    for (unsigned i = 0u; i < 6u && passed; ++i) passed &= expect("paced tick", tick(presenter, swap++));
    passed &= expect("paced flush", recomp_d3d_presenter_flush(presenter, true));
    const auto paced = std::chrono::steady_clock::now() - start;
    recomp_xapi_frame_clock_set_enabled(false);
    if (paced < std::chrono::milliseconds(70)) {
        std::fprintf(stderr, "FAIL six frame-clock presents took %lld us\n",
            static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(paced).count()));
        passed = false;
    }
    passed &= destroy(presenter);
    if (passed) std::puts("PASS the frame clock holds presents to 60 Hz");
    return passed;
}
