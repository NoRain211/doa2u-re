/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The Jukebox toast without a game, a renderer or a clock: the text it
   carries, how it fades, its On/Off row, and how it asks the HUD text module
   to draw it (a stand-in module records the runs). */
#include "game_hud_text.h"
#include "utf8_text.h"

#include <stdio.h>
#include <string.h>

/* A stand-in for the game's lettering: every character is 8 pixels wide. */
static RecompHudTextDrawFn registered;
static unsigned drawn;
static char drawn_text[512];
static int drawn_x, drawn_y;
static RecompHudTextStyle drawn_style;
static unsigned width_calls;
static bool font_ready = true;

bool recomp_hud_text_add_draw(RecompHudTextDrawFn draw) { registered = draw; return true; }
void recomp_hud_text_remove_draw(RecompHudTextDrawFn draw) { if (registered == draw) registered = NULL; }
void recomp_hud_text_style(RecompHudTextStyle *style)
{
    memset(style, 0, sizeof *style);
    style->label = RECOMP_HUD_TEXT_ARGB_LABEL;
    style->scale = 0.9f;
}
int recomp_hud_text_width(const char *text, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    (void)tone; (void)style;
    ++width_calls;
    if (!font_ready) return -1;
    int width = 0;
    for (const char *at = text; *at != '\0'; width += 8) recomp_utf8_next(&at);
    return width;
}
bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    (void)tone;
    if (!font_ready) return false; /* as game_hud_text.h: no font, no draw */
    snprintf(drawn_text, sizeof drawn_text, "%s", text);
    drawn_x = x;
    drawn_y = y;
    drawn_style = *style;
    ++drawn;
    return true;
}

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
        /* No overlong forms, surrogates or code points past U+10FFFF. */
        if ((*at == 0xe0u && at[1] < 0xa0u) || (*at == 0xedu && at[1] > 0x9fu) ||
            (*at == 0xf0u && at[1] < 0x90u) || (*at == 0xf4u && at[1] > 0x8fu)) return false;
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
        char wide_track[600], presenter[CAPTION_SIZE];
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

    /* The draw: registered offline only, bottom right, in the label colour
       faded by the toast's opacity; the free camera's hint lifts it. */
    recomp_jukebox_toast_set_online(false);
    CHECK(registered == draw_toast);
    recomp_jukebox_toast_reset();
    registered();
    CHECK(drawn == 0u);
    recomp_jukebox_toast_show("DOA2U", "Track One");
    registered();
    CHECK(drawn == 1u && strcmp(drawn_text, "DOA2U - Track One") == 0);
    CHECK(drawn_style.align == RECOMP_HUD_TEXT_RIGHT && drawn_style.valign == RECOMP_HUD_TEXT_BOTTOM &&
        drawn_style.anchor_x == RECOMP_HUD_TEXT_ANCHOR_RIGHT && drawn_style.anchor_y == RECOMP_HUD_TEXT_ANCHOR_BOTTOM);
    CHECK(drawn_style.label == RECOMP_HUD_TEXT_ARGB_LABEL && drawn_x == RIGHT_GAP && drawn_y == BOTTOM_GAP);
    RecompOverlayText hint;
    recomp_overlay_clear(&hint);
    recomp_overlay_set_hint(&hint, "WASD fly");
    recomp_overlay_publish(RECOMP_OVERLAY_FREE_CAMERA, &hint);
    registered();
    CHECK(drawn == 2u && drawn_y == BOTTOM_GAP + HINT_LIFT);
    recomp_overlay_clear(&hint);
    hint.camera.active = true;
    recomp_overlay_add_control(&hint, 0u, "WASD", '\0', NULL, "Move");
    recomp_overlay_publish(RECOMP_OVERLAY_FREE_CAMERA, &hint);
    registered();
    CHECK(drawn == 3u && drawn_y == BOTTOM_GAP + HINT_LIFT);
    recomp_overlay_clear(&hint);
    recomp_overlay_publish(RECOMP_OVERLAY_FREE_CAMERA, &hint);

    /* A caption wider than the toast's room is cut to fit at a character
       boundary, and measured once, not every frame. */
    static char sixty[65];
    memset(sixty, 'W', 60u);
    recomp_jukebox_toast_show("", sixty);
    registered();
    CHECK(strlen(drawn_text) * 8u <= MAX_WIDTH && strlen(drawn_text) > 40u &&
        strcmp(drawn_text + strlen(drawn_text) - 3u, "...") == 0);
    const unsigned measured = width_calls;
    registered();
    CHECK(width_calls == measured);
    recomp_jukebox_toast_show("\xf0\x9f\x8e\xb5\xf0\x9f\x8e\xb5", "\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5"
        "\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5"
        "\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5"
        "\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5\xe6\x97\xa5");
    registered();
    CHECK(valid_utf8(drawn_text) && strlen(drawn_text) <= CAPTION_SIZE - 1u);

    /* Before the font loads nothing is measured for good: the cut comes once it does. */
    static char late[65];
    memset(late, 'V', 59u);
    font_ready = false;
    recomp_jukebox_toast_show("", late);
    const unsigned drawn_before = drawn;
    registered();
    CHECK(drawn == drawn_before);
    font_ready = true;
    registered();
    CHECK(strlen(drawn_text) * 8u <= MAX_WIDTH && strcmp(drawn_text + strlen(drawn_text) - 3u, "...") == 0);

    /* Online the draw is taken out. */
    recomp_jukebox_toast_set_online(true);
    CHECK(registered == NULL);

    return failures == 0u ? 0 : 1;
}
