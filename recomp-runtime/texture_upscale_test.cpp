// SPDX-License-Identifier: GPL-3.0-or-later
#include "texture_upscale.h"
#include "xbrz.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

static int failures;
static void expect(const char *what, bool ok)
{
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", what); ++failures; }
}

/* Holds the upscaler's thread after it has scaled a job and before it publishes
   the pixels, until the test lets it go. */
struct PublishGate {
    std::mutex lock;
    std::condition_variable cv;
    bool reached = false, go = false;
};

static void holdPublish(void *context)
{
    PublishGate &gate = *static_cast<PublishGate *>(context);
    std::unique_lock<std::mutex> guard(gate.lock);
    gate.reached = true;
    gate.cv.notify_all();
    // Bounded: without a thread the job runs inside submit, where nothing lets go.
    gate.cv.wait_for(guard, std::chrono::seconds(5), [&gate] { return gate.go; });
}

int main()
{
    expect("factor 4", recomp_texture_upscale_factor(256u, 128u) == 4u && recomp_texture_upscale_factor(16u, 16u) == 4u);
    expect("factor 2", recomp_texture_upscale_factor(512u, 64u) == 2u);
    expect("factor 1", recomp_texture_upscale_factor(1024u, 32u) == 1u && recomp_texture_upscale_factor(0u, 4u) == 1u);

    expect("exclude", !recomp_texture_upscale_excluded(0x4000u) && !recomp_texture_upscale_excluded(0u) &&
        !recomp_texture_upscale_exclude(0u) && !recomp_texture_upscale_excluded(0u));
    expect("exclude added", recomp_texture_upscale_exclude(0x4000u));
    expect("exclude duplicate", recomp_texture_upscale_exclude(0x4000u));
    expect("excluded", recomp_texture_upscale_excluded(0x4000u) && !recomp_texture_upscale_excluded(0x5000u));
    expect("exclude fills set", recomp_texture_upscale_exclude(0x5000u) &&
        recomp_texture_upscale_exclude(0x6000u) && recomp_texture_upscale_exclude(0x7000u));
    expect("exclude duplicate when full", recomp_texture_upscale_exclude(0x7000u));
    expect("exclude full", !recomp_texture_upscale_exclude(0x8000u) && !recomp_texture_upscale_excluded(0x8000u));
    recomp_texture_upscale_include(0x4000u);
    expect("included again", !recomp_texture_upscale_excluded(0x4000u));
    expect("exclude after include", recomp_texture_upscale_exclude(0x8000u) &&
        recomp_texture_upscale_excluded(0x8000u));
    recomp_texture_upscale_include(0x5000u);
    recomp_texture_upscale_include(0x6000u);
    recomp_texture_upscale_include(0x7000u);
    recomp_texture_upscale_include(0x8000u);

    std::vector<uint8_t> out;
    const uint8_t pixel[4] = {1, 2, 3, 4};
    expect("bad factor", !recomp_texture_upscale(pixel, 1u, 1u, 1u, out) && !recomp_texture_upscale(pixel, 1u, 1u, 7u, out));
    expect("oversized output", !recomp_texture_upscale(pixel, 4096u, 4096u, 6u, out) &&
        !recomp_texture_upscale(pixel, 2048u, 2048u, 4u, out));

    /* A flat colour stays that colour, clear stays clear, at 4x the size. */
    std::vector<uint8_t> flat(32u * 16u * 4u);
    for (size_t i = 0; i < flat.size(); i += 4u) {
        const bool clear = (i / 4u) % 32u >= 16u;
        flat[i] = 0x20; flat[i + 1] = 0x40; flat[i + 2] = 0xc0; flat[i + 3] = clear ? 0x00 : 0xff;
        if (clear) flat[i] = flat[i + 1] = flat[i + 2] = 0;
    }
    expect("flat", recomp_texture_upscale(flat.data(), 32u, 16u, 4u, out) && out.size() == 128u * 64u * 4u);
    bool kept = true;
    for (uint32_t y = 0; y < 64u; ++y)
        for (uint32_t x = 0; x < 128u; ++x) {
            const uint8_t *p = &out[(y * 128u + x) * 4u];
            if (x < 56u && !(p[0] == 0x20 && p[1] == 0x40 && p[2] == 0xc0 && p[3] == 0xff)) kept = false;
            if (x >= 72u && p[3] != 0u) kept = false;
        }
    expect("flat kept", kept);

    /* Slices on several threads give the single pass's picture exactly. */
    const uint32_t w = 61u, h = 97u;
    std::vector<uint8_t> noise(w * h * 4u);
    uint32_t seed = 12345u;
    for (uint8_t &b : noise) { seed = seed * 1103515245u + 12345u; b = static_cast<uint8_t>(seed >> 24); }
    for (size_t i = 0; i < noise.size(); i += 4u) noise[i + 3] = noise[i + 3] < 64u ? 0u : 0xffu;
    std::vector<uint32_t> source(w * h), single(w * h * 9u);
    std::memcpy(source.data(), noise.data(), noise.size());
    xbrz::scale(3u, source.data(), single.data(), static_cast<int>(w), static_cast<int>(h), xbrz::ColorFormat::ARGB);
    expect("threads", recomp_texture_upscale(noise.data(), w, h, 3u, out) && out.size() == single.size() * 4u &&
        std::memcmp(out.data(), single.data(), out.size()) == 0);

    /* The upscaler's thread gives the same picture; a cancelled job, or one
       already taken, gives nothing. */
    {
        RecompTextureUpscaler upscaler;
        const uint64_t first = upscaler.submit(noise, w, h, 3u);
        const uint64_t dropped = upscaler.submit(noise, w, h, 3u);
        const uint64_t failed = upscaler.submit(std::vector<uint8_t>(4u), 1u, 1u, 7u);
        const uint64_t short_buf = upscaler.submit(std::vector<uint8_t>(4u), 4u, 4u, 2u);
        const uint64_t empty_buf = upscaler.submit(std::vector<uint8_t>(), 2u, 2u, 2u);
        upscaler.cancel(dropped);
        upscaler.wait();
        std::vector<uint8_t> larger;
        expect("job ids", first != 0u && dropped != 0u && failed != 0u && first != dropped && dropped != failed);
        expect("thread picture", upscaler.take(first, larger) && larger.size() == single.size() * 4u &&
            std::memcmp(larger.data(), single.data(), larger.size()) == 0);
        expect("taken once", !upscaler.take(first, larger));
        expect("cancelled", !upscaler.take(dropped, larger));
        expect("failed job", upscaler.take(failed, larger) && larger.empty());
        expect("short buffer", upscaler.take(short_buf, larger) && larger.empty());
        expect("empty buffer", upscaler.take(empty_buf, larger) && larger.empty());
        upscaler.cancel(0u);
        upscaler.cancel(first);
        // Jobs still queued when the upscaler goes are dropped.
        for (int i = 0; i < 4; ++i) upscaler.submit(noise, w, h, 3u);
    }

    /* A cancel that lands after the worker has scaled a job but before it
       publishes the result drops that result: the stale pixels are never
       taken, and the job queued behind it still runs. */
    {
        RecompTextureUpscaler upscaler;
        PublishGate gate;
        upscaler.setTestHook(holdPublish, &gate);
        bool inline_run = false;
        const uint64_t stale = upscaler.submit(noise, w, h, 3u, &inline_run);
        {
            std::unique_lock<std::mutex> guard(gate.lock);
            gate.cv.wait(guard, [&gate] { return gate.reached; });
        }
        upscaler.cancel(stale);
        // The thread is still scaling it, so wait() must not return yet.
        std::atomic<bool> waited{false};
        std::thread waiter([&] { upscaler.wait(); waited = true; });
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        // Without a thread the job already ran inside submit, so there is nothing to outlast.
        if (!inline_run) expect("wait outlasts a cancelled job", !waited);
        const uint64_t next = upscaler.submit(noise, w, h, 3u);
        {
            std::lock_guard<std::mutex> guard(gate.lock);
            gate.go = true;
        }
        gate.cv.notify_all();
        waiter.join();
        upscaler.wait();
        std::vector<uint8_t> larger;
        expect("cancel mid-upscale drops the result", !upscaler.take(stale, larger));
        expect("cancel mid-upscale runs the next", upscaler.take(next, larger) &&
            larger.size() == single.size() * 4u);
    }

    if (failures == 0) std::printf("texture upscale: all tests passed\n");
    return failures == 0 ? 0 : 1;
}
