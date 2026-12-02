#include "rollback.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void check(const char *name, bool passed)
{
    if (!passed) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

static RecompInputGamepad pad(uint16_t buttons)
{
    RecompInputGamepad value;
    memset(&value, 0, sizeof value);
    value.buttons = buttons;
    return value;
}

/* The remote pad of a frame: it changes at 62 and 126, each just before a ring wrap. */
static uint16_t remote_at(uint32_t frame)
{
    return frame >= 126u ? 5u : frame >= 62u ? 9u : 0u;
}

/* 150 frames cross the history ring twice, and two rewinds replay across a wrap. */
static void ring_wraparound(void)
{
    static RecompRollbackSession s;
    uint32_t rewinds[4];
    unsigned rewind_count = 0u;
    bool ok = true;
    recomp_rollback_init(&s, 0u);
    while (s.frame < 150u && ok) {
        if (s.local_count <= s.frame) {
            const RecompInputGamepad next = pad((uint16_t)(s.local_count + 1u));
            ok = recomp_rollback_add_local(&s, &next);
        }
        const uint32_t frame = s.frame;
        const uint16_t want = s.remote_count == 0u ? 0u : remote_at(frame < s.remote_count ? frame : s.remote_count - 1u);
        RecompInputGamepad local, remote;
        ok = ok && recomp_rollback_can_run(&s);
        recomp_rollback_run(&s, &local, &remote);
        ok = ok && local.buttons == frame + 1u && remote.buttons == want;
        /* The other side's pads arrive two frames late. */
        while (ok && s.remote_count + 2u < s.frame) {
            const RecompInputGamepad arrived = pad(remote_at(s.remote_count));
            ok = recomp_rollback_add_remote(&s, &arrived);
        }
        const uint32_t target = recomp_rollback_take_rewind(&s);
        if (target != RECOMP_ROLLBACK_NONE && rewind_count < 4u) rewinds[rewind_count++] = target;
    }
    check("ring wraparound replays", ok && s.frame == 150u && s.local_count >= 150u);
    check("rewinds across both wraps", rewind_count == 2u && rewinds[0] == 62u && rewinds[1] == 126u);
}

/* local_due near the history limit, and add_remote at, ahead of and past the running frame. */
static void limits(void)
{
    static RecompRollbackSession s;
    const uint32_t reach = RECOMP_ROLLBACK_HISTORY - RECOMP_ROLLBACK_WINDOW; /* pads a side may hold ahead */
    const RecompInputGamepad six = pad(6u), zero = pad(0u);

    recomp_rollback_init(&s, 0u);
    check("delay below the limit is due", recomp_rollback_local_due(&s, reach - 1u) && s.local_count == reach - 1u);
    check("its pad fits", recomp_rollback_add_local(&s, &six) && !recomp_rollback_local_due(&s, reach - 1u));
    recomp_rollback_init(&s, 0u);
    check("delay at the limit is due", recomp_rollback_local_due(&s, reach) && s.local_count == reach);
    check("its pad does not fit", !recomp_rollback_add_local(&s, &six));
    recomp_rollback_init(&s, 0u);
    check("delay past the limit is not due", !recomp_rollback_local_due(&s, reach + 1u) && s.local_count == reach);

    /* A remote pad for the running frame or later has nothing to be compared with. */
    recomp_rollback_init(&s, 0u);
    for (unsigned i = 0u; i < 10u; ++i) recomp_rollback_add_local(&s, &zero);
    RecompInputGamepad local, remote;
    for (unsigned i = 0u; i < 3u; ++i) recomp_rollback_run(&s, &local, &remote);
    for (unsigned i = 0u; i < 3u; ++i) recomp_rollback_add_remote(&s, &zero);
    check("a pad for the running frame sets no rewind", recomp_rollback_add_remote(&s, &six) &&
        s.remote_count == 4u && s.rewind_to == RECOMP_ROLLBACK_NONE);
    check("a pad ahead of the frame sets no rewind", recomp_rollback_add_remote(&s, &six) &&
        s.remote_count == 5u && recomp_rollback_take_rewind(&s) == RECOMP_ROLLBACK_NONE && s.frame == 3u);
    recomp_rollback_init(&s, 0u);
    unsigned added = 0u;
    while (recomp_rollback_add_remote(&s, &zero)) ++added;
    check("remote history bound", added == reach);
}

int main(void)
{
    static RecompRollbackSession s;
    RecompInputGamepad local, remote;

    recomp_rollback_init(&s, 0u);
    check("needs local pad", !recomp_rollback_can_run(&s));
    for (uint16_t i = 0u; i < 4u; ++i) {
        const RecompInputGamepad value = pad(i);
        recomp_rollback_add_local(&s, &value);
    }
    const RecompInputGamepad one = pad(1u), two = pad(2u), three = pad(3u);
    recomp_rollback_add_remote(&s, &one);
    recomp_rollback_run(&s, &local, &remote);
    check("confirmed pad", remote.buttons == 1u && local.buttons == 0u);
    recomp_rollback_run(&s, &local, &remote);
    check("prediction repeats", remote.buttons == 1u && local.buttons == 1u);
    recomp_rollback_run(&s, &local, &remote);
    check("no rewind before input", recomp_rollback_take_rewind(&s) == RECOMP_ROLLBACK_NONE);

    // Frame 1 was predicted right and frame 2 wrong, so the rewind is to 2.
    recomp_rollback_add_remote(&s, &one);
    recomp_rollback_add_remote(&s, &two);
    recomp_rollback_add_remote(&s, &three);
    check("rewind to first miss", recomp_rollback_take_rewind(&s) == 2u && s.frame == 2u);
    check("rewind taken once", recomp_rollback_take_rewind(&s) == RECOMP_ROLLBACK_NONE);
    recomp_rollback_run(&s, &local, &remote);
    check("replay uses arrived pad", remote.buttons == 2u && local.buttons == 2u);
    recomp_rollback_run(&s, &local, &remote);
    check("replay reaches arrived frame", remote.buttons == 3u && local.buttons == 3u);

    // The local side stops WINDOW frames past the last remote pad.
    recomp_rollback_init(&s, 0u);
    for (unsigned i = 0u; i < 20u; ++i) recomp_rollback_add_local(&s, &local);
    unsigned ran = 0u;
    while (recomp_rollback_can_run(&s)) {
        recomp_rollback_run(&s, &local, &remote);
        ++ran;
    }
    check("window stalls", ran == RECOMP_ROLLBACK_WINDOW);
    check("late pad fits window", recomp_rollback_add_remote(&s, &two));
    check("rewind to frame 0", recomp_rollback_take_rewind(&s) == 0u);

    // History keeps the window behind the current frame, so the rest is ahead.
    recomp_rollback_init(&s, 0u);
    unsigned added = 0u;
    while (recomp_rollback_add_local(&s, &local)) ++added;
    check("history bound", added == RECOMP_ROLLBACK_HISTORY - RECOMP_ROLLBACK_WINDOW);

    // Input delay: both sides start with neutral pads already known.
    recomp_rollback_init(&s, 2u);
    check("delay runs at once", recomp_rollback_can_run(&s));
    recomp_rollback_run(&s, &local, &remote);
    check("delay frames neutral", local.buttons == 0u && remote.buttons == 0u);

    // Lockstep: window 0 runs only frames whose remote pad has arrived.
    recomp_rollback_init(&s, 0u);
    s.window = 0u;
    recomp_rollback_add_local(&s, &local);
    check("lockstep waits for remote", !recomp_rollback_can_run(&s));
    recomp_rollback_add_remote(&s, &two);
    check("lockstep runs confirmed frame", recomp_rollback_can_run(&s));

    ring_wraparound();
    limits();

    // Noise the game reads as zero is stored as zero; values it can see are kept.
    recomp_rollback_init(&s, 0u);
    RecompInputGamepad noisy = pad(0u);
    noisy.thumb_lx = 0x1fff; noisy.thumb_ly = -0x1fff; noisy.thumb_rx = 0x2000; noisy.thumb_ry = -0x2000;
    noisy.analog_buttons[0] = 0x1fu; noisy.analog_buttons[5] = 0x20u;
    noisy.analog_buttons[6] = 0x7fu; noisy.analog_buttons[7] = 0x80u;
    recomp_rollback_add_local(&s, &noisy);
    const RecompInputGamepad stored = s.local[0];
    check("rest noise zeroed", stored.thumb_lx == 0 && stored.thumb_ly == 0 &&
        stored.analog_buttons[0] == 0u && stored.analog_buttons[6] == 0u);
    check("seen values kept", stored.thumb_rx == 0x2000 && stored.thumb_ry == -0x2000 &&
        stored.analog_buttons[5] == 0x20u && stored.analog_buttons[7] == 0x80u);

    if (failures != 0) return 1;
    puts("PASS rollback predicts remote pads and rewinds to the first miss");
    return 0;
}
