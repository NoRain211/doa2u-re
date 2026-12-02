/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "jukebox_toast.h"
#include "game_hud_text.h"
#include "overlay_text.h"
#include "utf8_text.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif

/* Shown after a preview starts (the page's A, Play All and Shuffle advancing)
   and after the game starts a track assigned to one of its music entries, the
   mod loader's entry-start hook (mod_loader.h). The name comes from the
   Jukebox's own album and track text. Times are host milliseconds: the toast
   never reads the guest clock. */
enum {
    ALBUM_SIZE = 96, TRACK_SIZE = 288, /* room for the Jukebox's names, in UTF-8 */
    HOLD_MS = 3200,                    /* fully opaque this long... */
    FADE_MS = 1200,                    /* ...then this long fading out */
    MAX_CHARS = 64,                    /* a caption, not a paragraph */
    LINE_SIZE = ALBUM_SIZE + TRACK_SIZE + 4,
    CAPTION_SIZE = MAX_CHARS * 4 + 1, /* 64 characters of up to four UTF-8 bytes */
    /* Where the caption sits, in 640x480 pixels from the bottom right corner. */
    RIGHT_GAP = 16,
    BOTTOM_GAP = 16,
    HINT_LIFT = 88,  /* clears the free camera's three-line hint along the bottom */
    MAX_WIDTH = 360, /* a longer caption is cut to this, ending in "..." */
};

static char album_text[ALBUM_SIZE], track_text[TRACK_SIZE];
static double start_ms;
static bool showing, enabled = true;

#ifdef _WIN32
static volatile LONG toast_lock;

static void lock(void)
{
    while (InterlockedExchange(&toast_lock, 1) != 0) {
    }
}

static void unlock(void) { InterlockedExchange(&toast_lock, 0); }
#else
#include <stdatomic.h>
static atomic_flag toast_lock = ATOMIC_FLAG_INIT;

static void lock(void)
{
    while (atomic_flag_test_and_set_explicit(&toast_lock, memory_order_acquire)) {
    }
}

static void unlock(void) { atomic_flag_clear_explicit(&toast_lock, memory_order_release); }
#endif

/* Monotonic host milliseconds: a clock change must not keep a toast up. */
static double now_ms(void)
{
#ifdef _WIN32
    return (double)GetTickCount64();
#else
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
#endif
}

/* 1 while it shows, falling to 0 at the end of the fade; -1 once it is gone.
   A clock that went backwards hides it rather than showing it forever. */
static double alpha_at(double now, double start)
{
    const double elapsed = now - start;
    if (elapsed < 0.0 || elapsed >= (double)(HOLD_MS + FADE_MS)) return -1.0;
    if (elapsed <= (double)HOLD_MS) return 1.0;
    return 1.0 - (elapsed - (double)HOLD_MS) / (double)FADE_MS;
}

/* Copies whole characters only: a cut never splits one. */
static void copy_utf8(char *out, size_t size, const char *text)
{
    size_t used = 0u;
    while (*text != '\0') {
        const char *next = text;
        recomp_utf8_next(&next);
        const size_t bytes = (size_t)(next - text);
        if (used + bytes + 1u > size) break;
        memcpy(out + used, text, bytes);
        used += bytes;
        text = next;
    }
    out[used] = '\0';
}

static void show_at(const char *album, const char *track, double now)
{
    char next_album[ALBUM_SIZE], next_track[TRACK_SIZE];
    memset(next_album, 0, sizeof next_album);
    memset(next_track, 0, sizeof next_track);
    copy_utf8(next_album, sizeof next_album, album != NULL ? album : "");
    copy_utf8(next_track, sizeof next_track, track != NULL ? track : "");
    lock();
    if (enabled) {
        memcpy(album_text, next_album, sizeof album_text);
        memcpy(track_text, next_track, sizeof track_text);
        start_ms = now;
        showing = true;
    }
    unlock();
}

void recomp_jukebox_toast_show(const char *album, const char *track)
{
    show_at(album, track, now_ms());
}

void recomp_jukebox_toast_set_enabled(bool on)
{
    lock();
    enabled = on;
    if (!on) showing = false;
    unlock();
}

void recomp_jukebox_toast_reset(void)
{
    lock();
    memset(album_text, 0, sizeof album_text);
    memset(track_text, 0, sizeof track_text);
    start_ms = 0.0;
    showing = false;
    unlock();
}

/* Cuts to the first keep characters and marks the cut. */
static void cut_to(char *out, size_t size, const char *text, unsigned keep)
{
    if (size < 4u) { /* no room for the "..." mark */
        if (size != 0u) out[0] = '\0';
        return;
    }
    const char *end = text;
    for (unsigned i = 0u; i < keep && *end != '\0'; ++i) recomp_utf8_next(&end);
    size_t bytes = (size_t)(end - text);
    if (bytes + 4u > size) bytes = size - 4u;
    memcpy(out, text, bytes);
    memcpy(out + bytes, "...", 4u);
}
/* Counts characters, one per UTF-8 code point. */
static unsigned text_chars(const char *text)
{
    unsigned count = 0u;
    for (const char *at = text; *at != '\0'; ++count) recomp_utf8_next(&at);
    return count;
}

/* Cuts to max_chars code points and marks the cut, without splitting one. */
static void fit_text(char *out, size_t size, const char *text, unsigned max_chars)
{
    if (text_chars(text) <= max_chars) snprintf(out, size, "%s", text);
    else cut_to(out, size, text, max_chars > 3u ? max_chars - 3u : 0u);
}

static bool current_at(char *text, size_t size, unsigned *alpha, double now)
{
    char album[ALBUM_SIZE], track[TRACK_SIZE], line[LINE_SIZE];
    double start;
    lock();
    const bool on = showing && enabled;
    memcpy(album, album_text, sizeof album);
    memcpy(track, track_text, sizeof track);
    start = start_ms;
    unlock();
    if (!on) return false;
    const double cover = alpha_at(now, start);
    if (cover < 0.0) return false;
    if (album[0] != '\0' && track[0] != '\0') snprintf(line, sizeof line, "%s - %s", album, track);
    else snprintf(line, sizeof line, "%s", album[0] != '\0' ? album : track);
    if (text != NULL && size > 0u) fit_text(text, size, line, MAX_CHARS);
    if (alpha != NULL) *alpha = (unsigned)(cover * 255.0 + 0.5);
    return text != NULL && size > 0u && text[0] != '\0';
}

bool recomp_jukebox_toast_current(char *text, size_t size, unsigned *alpha)
{
    return current_at(text, size, alpha, now_ms());
}


/* Shortens text until the game's font draws it within MAX_WIDTH. A line's
   width is measured through the guest, so the answer is kept until the text
   changes. */
static void fit_width(char *text, size_t size, const RecompHudTextStyle *style)
{
    static char source[CAPTION_SIZE], fitted[CAPTION_SIZE];
    if (strcmp(source, text) != 0) {
        const int full = recomp_hud_text_width(text, RECOMP_HUD_TEXT_LABEL, style);
        if (full < 0) return; /* the font is not loaded, so the draw fails too: measure again next frame */
        snprintf(source, sizeof source, "%s", text);
        snprintf(fitted, sizeof fitted, "%s", text);
        if (full > MAX_WIDTH) {
            unsigned low = 0u, high = text_chars(text); /* the longest cut that fits */
            while (low + 1u < high) {
                const unsigned mid = (low + high) / 2u;
                cut_to(fitted, sizeof fitted, text, mid);
                if (recomp_hud_text_width(fitted, RECOMP_HUD_TEXT_LABEL, style) > MAX_WIDTH) high = mid;
                else low = mid;
            }
            cut_to(fitted, sizeof fitted, text, low);
        }
    }
    snprintf(text, size, "%s", fitted);
}

/* The game's 2D list flush calls this once a frame (game_hud_text.h). */
static void draw_toast(void)
{
    char text[CAPTION_SIZE];
    unsigned alpha = 0u;
    if (!recomp_jukebox_toast_current(text, sizeof text, &alpha)) return;
    RecompHudTextStyle style;
    recomp_hud_text_style(&style);
    style.label = (style.label & 0x00ffffffu) | (uint32_t)alpha << 24;
    style.align = RECOMP_HUD_TEXT_RIGHT;
    style.valign = RECOMP_HUD_TEXT_BOTTOM;
    style.anchor_x = RECOMP_HUD_TEXT_ANCHOR_RIGHT;
    style.anchor_y = RECOMP_HUD_TEXT_ANCHOR_BOTTOM;
    fit_width(text, sizeof text, &style);
    RecompOverlayText overlay;
    recomp_overlay_take(&overlay);
    recomp_hud_text_draw(text, RIGHT_GAP, BOTTOM_GAP + (overlay.hint[0] != '\0' ? HINT_LIFT : 0),
        RECOMP_HUD_TEXT_LABEL, &style);
}

void recomp_jukebox_toast_set_online(bool online)
{
    if (online) {
        recomp_hud_text_remove_draw(draw_toast);
        /* A track named before Live is not what plays after it. */
        lock();
        showing = false;
        unlock();
    } else {
        recomp_hud_text_add_draw(draw_toast);
    }
}
