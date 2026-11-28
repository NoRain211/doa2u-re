/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Jukebox toast without a game, a renderer or a clock: the text it
   carries, how it fades, and its On/Off row. */
#include "utf8_text.h"

#include <stdio.h>
#include <string.h>

#include "jukebox_toast.c"

static unsigned failures;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "jukebox toast: %s\n", #c); ++failures; } } while (0)

/* True when every multi-byte sequence is complete and well formed. */
static bool valid_utf8(const char *text)
{
    for (const unsigned char *at = (const unsigned char *)text; *at != 0u;) {
        if (*at < 0x80u) { ++at; continue; }
        const unsigned count = *at >= 0xc2u && *at <= 0xdfu ? 2u : *at >= 0xe0u && *at <= 0xefu ? 3u
            : *at >= 0xf0u && *at <= 0xf4u ? 4u : 0u;
        if (count == 0u) return false;
        for (unsigned i = 1u; i < count; ++i)
            if ((at[i] & 0xc0u) != 0x80u) return false;
        at += count;
    }
    return true;
}

static bool shown(const char *want, unsigned want_alpha, double now)
{
    char text[256];
    unsigned alpha = 0u;
    const bool visible = current_at(text, sizeof text, &alpha, now);
    if (!visible) {
        fprintf(stderr, "jukebox toast: nothing at %.0f ms\n", now);
        return false;
    }
    const bool ok = strcmp(text, want) == 0 && alpha == want_alpha;
    if (!ok) fprintf(stderr, "jukebox toast: at %.0f ms got '%s' %u, wanted '%s' %u\n", now, text, alpha, want, want_alpha);
    return ok;
}

int main(void)
{
    char text[256];
    unsigned alpha = 0u;

    /* Nothing playing, nothing shown. */
    recomp_jukebox_toast_reset();
    CHECK(!current_at(text, sizeof text, &alpha, 1000.0));

    /* A track start names the album and the track, fully opaque, then it
       holds and fades away. */
    show_at("DOA2U", "Track One", 1000.0);
    CHECK(shown("DOA2U - Track One", 255u, 1000.0));
    CHECK(shown("DOA2U - Track One", 255u, 4199.0));
    CHECK(shown("DOA2U - Track One", 234u, 4300.0));
    CHECK(shown("DOA2U - Track One", 213u, 4398.0));
    CHECK(!current_at(text, sizeof text, &alpha, 5400.0));
    CHECK(!current_at(text, sizeof text, &alpha, 20000.0));

    /* A clock that went backwards hides it instead of showing it forever. */
    CHECK(!current_at(text, sizeof text, &alpha, 999.0));

    /* Off shows nothing, even for a track starting after the row changed. */
    recomp_jukebox_toast_set_enabled(false);
    show_at("DOA3", "Hidden", 20000.0);
    CHECK(!current_at(text, sizeof text, &alpha, 20000.0));
    recomp_jukebox_toast_set_enabled(true);
    show_at("DOA3", "Again", 20000.0);
    CHECK(shown("DOA3 - Again", 255u, 20000.0));

    /* A name with no track still names the album; a long one is cut to fit. */
    show_at("DOA4", "", 30000.0);
    CHECK(shown("DOA4", 255u, 30000.0));
    static char long_track[400];
    memset(long_track, 'A', sizeof long_track - 1u);
    show_at("DOA4", long_track, 40000.0);
    CHECK(current_at(text, sizeof text, &alpha, 40000.0) && strlen(text) <= MAX_CHARS &&
        strstr(text, "...") != NULL);

    /* Cutting a multi-byte name keeps whole characters, in the presenters'
       own buffer even when every character takes four bytes. */
    static const char *const wide[] = {"\xe6\x97\xa5", "\xf0\x9f\x8e\xb5"};
    for (unsigned w = 0u; w < 2u; ++w) {
        char wide_track[600], presenter[RECOMP_OVERLAY_TOAST_SIZE];
        wide_track[0] = '\0';
        for (unsigned i = 0u; i < 90u; ++i) strcat(wide_track, wide[w]);
        show_at("\xf0\x9f\x8e\xb5\xf0\x9f\x8e\xb5", wide_track, 50000.0);
        CHECK(current_at(presenter, sizeof presenter, &alpha, 50000.0) && valid_utf8(presenter) &&
            strlen(presenter) > 3u && strcmp(presenter + strlen(presenter) - 3u, "...") == 0);
    }

    /* A boot drops the last run's toast but keeps the setting. */
    recomp_jukebox_toast_reset();
    CHECK(!current_at(text, sizeof text, &alpha, 50000.0));
    show_at("DOA2U", "Kept", 60000.0);
    CHECK(shown("DOA2U - Kept", 255u, 60000.0));

    return failures == 0u ? 0 : 1;
}
