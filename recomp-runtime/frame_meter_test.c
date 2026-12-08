/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame_meter.h"
#include "runner_assets.h"
#include "texture_upscale.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The frame meter's phases, exchange summary, freeze and reset, and its draw
   calls, against recorders in place of the HUD text and the runner's sprite. */

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;
static uint32_t scratch[16];
uint32_t *recomp_memory_u32_checked(uint32_t address) { return address / 4u < 16u ? &scratch[address / 4u] : NULL; }
static uint32_t palette_result;
uint32_t recomp_runner_palette(uint32_t *colours) { *colours = 0u; return palette_result; }
void recomp_runner_sprite(unsigned slot, unsigned lw, unsigned lh, uint32_t palette)
{ (void)slot; (void)lw; (void)lh; (void)palette; }
void recomp_runner_sprite_size(unsigned slot, int w, int h) { (void)slot; (void)w; (void)h; }
uint32_t recomp_runner_sprite_texels(unsigned slot) { return slot == RECOMP_RUNNER_SPRITE_FRAME_METER ? 0x4000u : 0u; }
static uint32_t excluded, last_included;
static bool exclude_fail;
bool recomp_texture_upscale_exclude(uint32_t address)
{
    if (address == 0u || exclude_fail) return false;
    excluded = address;
    return true;
}
void recomp_texture_upscale_include(uint32_t address)
{
    last_included = address;
    if (address != 0u && address == excluded) excluded = 0u;
}

static unsigned uploads;
static uint8_t texels[16][512];
void recomp_runner_sprite_pixels(unsigned slot, const uint8_t *pixels)
{
    (void)slot;
    ++uploads;
    memcpy(texels, pixels, sizeof texels);
}

static unsigned sprites_drawn;
static int sprite_x, sprite_y;
static uint32_t sprite_id;
bool recomp_hud_sprite_draw(uint32_t id, int x, int y)
{
    sprite_id = id;
    ++sprites_drawn;
    sprite_x = x;
    sprite_y = y;
    return true;
}
static char drawn_text[96];
static int text_x, text_y;
static RecompHudTextTone drawn_tone;
static float drawn_scale;
void recomp_hud_text_style(RecompHudTextStyle *style) { memset(style, 0, sizeof *style); style->scale = 0.9f; }
bool recomp_hud_text_draw(const char *text, int x, int y, RecompHudTextTone tone, const RecompHudTextStyle *style)
{
    drawn_scale = style->scale;
    snprintf(drawn_text, sizeof drawn_text, "%s", text);
    text_x = x;
    text_y = y;
    drawn_tone = tone;
    return true;
}

static int failures;
static void expect(const char *name, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL %s\n", name);
        ++failures;
    }
}

static void push_n(unsigned n, RecompMeterPhase a, RecompMeterPhase b)
{
    for (unsigned i = 0u; i < n; ++i) recomp_frame_meter_push(a, b);
}

/* P1: startup 4, active 2, recovery 7 (13 frames). P2 stands for the startup,
   then is hit for 14 frames from the first active frame. P2 is free 5 frames
   after P1 (the hit on frame 5 lasts until frame 18, P1 free on frame 14). */
static void exchange(void)
{
    for (unsigned f = 1u; f <= 13u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 4u, 2u, 7u);
        recomp_frame_meter_push(p1, f >= 5u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    }
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
}

int main(void)
{
    expect("phase 0 idle", recomp_frame_meter_move_phase(0u, 4u, 2u, 7u) == RECOMP_METER_IDLE);
    expect("phase startup", recomp_frame_meter_move_phase(4u, 4u, 2u, 7u) == RECOMP_METER_STARTUP);
    expect("phase active", recomp_frame_meter_move_phase(5u, 4u, 2u, 7u) == RECOMP_METER_ACTIVE &&
        recomp_frame_meter_move_phase(6u, 4u, 2u, 7u) == RECOMP_METER_ACTIVE);
    expect("phase recovery", recomp_frame_meter_move_phase(7u, 4u, 2u, 7u) == RECOMP_METER_RECOVERY &&
        recomp_frame_meter_move_phase(13u, 4u, 2u, 7u) == RECOMP_METER_RECOVERY);
    expect("phase past the end", recomp_frame_meter_move_phase(14u, 4u, 2u, 7u) == RECOMP_METER_IDLE);

    recomp_frame_meter_reset();
    RecompFrameMeterSummary s;
    expect("null arguments", !recomp_frame_meter_summary(NULL) && !recomp_frame_meter_text(NULL, 8u, NULL));
    expect("no exchange", !recomp_frame_meter_summary(&s));
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("idle frames before an action are not recorded", recomp_frame_meter_length() == 0u);

    exchange();
    expect("recorded", recomp_frame_meter_length() == 18u && !recomp_frame_meter_frozen());
    expect("p1 row", recomp_frame_meter_phase(0u, 0u) == RECOMP_METER_STARTUP &&
        recomp_frame_meter_phase(0u, 4u) == RECOMP_METER_ACTIVE &&
        recomp_frame_meter_phase(0u, 12u) == RECOMP_METER_RECOVERY &&
        recomp_frame_meter_phase(0u, 13u) == RECOMP_METER_IDLE);
    expect("p2 row", recomp_frame_meter_phase(1u, 3u) == RECOMP_METER_IDLE &&
        recomp_frame_meter_phase(1u, 4u) == RECOMP_METER_HIT_STUN);
    expect("summary while p2 is stunned",
        recomp_frame_meter_summary(&s) && s.valid && s.attacker == 0u && s.startup == 4u && s.has_total &&
        s.total == 13u && !s.has_advantage);

    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("full summary", recomp_frame_meter_summary(&s) && s.has_advantage && s.advantage == 5);
    char text[96];
    RecompHudTextTone tone;
    expect("text", recomp_frame_meter_text(text, sizeof text, &tone) &&
        strcmp(text, "P1  Startup 4F / Total 13F / Advantage +5F") == 0 && tone == RECOMP_HUD_TEXT_POSITIVE);

    /* Both free for a few frames: it freezes and takes no more frames. */
    push_n(RECOMP_FRAME_METER_HOLD, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    const unsigned frozen_length = recomp_frame_meter_length();
    expect("frozen", recomp_frame_meter_frozen());
    push_n(30u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("freeze holds", recomp_frame_meter_length() == frozen_length && recomp_frame_meter_summary(&s) &&
        s.advantage == 5);

    /* Without an installed sprite nothing is drawn. */
    recomp_frame_meter_install(); /* the palette stub fails */
    sprites_drawn = 0u;
    recomp_frame_meter_draw(0, 100, 640);
    expect("no draw before install", sprites_drawn == 0u && uploads == 0u);
    palette_result = 0x1000u;
    expect("failed install excludes nothing", excluded == 0u);
    recomp_frame_meter_install();
    expect("install excludes the texels", excluded == 0x4000u);
    /* A failed reinstall releases the last boot's texels. */
    palette_result = 0u;
    recomp_frame_meter_install();
    expect("reinstall releases the texels", excluded == 0u);
    /* A full exclusion set clears excluded_texels so the next boot does not release it. */
    palette_result = 0x1000u;
    exclude_fail = true;
    recomp_frame_meter_install();
    expect("full exclusion set keeps nothing excluded", excluded == 0u);
    exclude_fail = false;
    last_included = 0xdeadbeefu;
    recomp_frame_meter_install();
    expect("failed exclude clears excluded_texels", last_included == 0u && excluded == 0x4000u);
    recomp_frame_meter_draw(0, 100, 640);
    expect("install forgets the exchange", sprites_drawn == 0u);
    exchange();
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    push_n(RECOMP_FRAME_METER_HOLD, RECOMP_METER_IDLE, RECOMP_METER_IDLE);

    /* A draw uploads the blocks once, then the sprite and the line. */
    uploads = sprites_drawn = 0u;
    recomp_frame_meter_draw(0, 100, 640);
    recomp_frame_meter_draw(0, 100, 640);
    expect("draw", uploads == 1u && sprites_drawn == 2u && sprite_y == 100 && sprite_x == (640 - 480 * 8 / 9) / 2 &&
        text_x == 320 && text_y > 100 && drawn_tone == RECOMP_HUD_TEXT_POSITIVE &&
        strstr(drawn_text, "Advantage +5F") != NULL);
    expect("sprite id", sprite_id == recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_FRAME_METER));
    expect("text scale", drawn_scale == 0.75f);
    int bars_ok = 1;
    for (unsigned y = 0u; y < 16u; ++y)
        for (unsigned x = 0u; x < 512u; ++x) {
            const unsigned side = y / 8u, row_y = y % 8u, frame = x / 6u, block_x = x % 6u;
            unsigned want = 0u;
            if (row_y < 6u && block_x < 5u && x < 480u)
                want = frame < recomp_frame_meter_length() ? recomp_frame_meter_phase(side, frame) + 1u
                                                           : RECOMP_METER_PHASES + 1u;
            if (texels[y][x] != want) bars_ok = 0;
        }
    expect("texels", bars_ok);
    /* The same exchange again marks it dirty with identical pixels. */
    recomp_frame_meter_reset();
    exchange();
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    push_n(RECOMP_FRAME_METER_HOLD, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    recomp_frame_meter_draw(0, 100, 640);
    expect("an unchanged draw does not upload", uploads == 1u);

    /* A new action clears it and starts again; a P2 move that leaves P1 stunned favours P2. */
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_STARTUP);
    expect("reset on a new action", !recomp_frame_meter_frozen() && recomp_frame_meter_length() == 1u &&
        recomp_frame_meter_phase(1u, 0u) == RECOMP_METER_STARTUP);
    uploads = 0u;
    recomp_frame_meter_draw(0, 100, 640);
    expect("a changed draw uploads", uploads == 1u);
    recomp_frame_meter_push(RECOMP_METER_GUARD_STUN, RECOMP_METER_ACTIVE);
    recomp_frame_meter_push(RECOMP_METER_GUARD_STUN, RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("p2 attacker, p1 free first", recomp_frame_meter_summary(&s) && s.attacker == 1u &&
        s.startup == 1u && s.total == 2u && s.has_advantage && s.advantage == 1);
    expect("p2 favoured is red", recomp_frame_meter_text(text, sizeof text, &tone) &&
        strncmp(text, "P2  ", 4) == 0 && tone == RECOMP_HUD_TEXT_NEGATIVE);

    /* A whiff has no advantage; a long exchange keeps its first frames. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 20u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 3u, 1u, 12u), RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("whiff", recomp_frame_meter_summary(&s) && s.has_total && s.total == 16u && !s.has_advantage);
    /* A whiff, then a punish inside the hold: the defender's own move is no advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 6u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 2u, 1u, 3u), RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    push_n(3u, RECOMP_METER_IDLE, RECOMP_METER_STARTUP);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_RECOVERY);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("whiff then punish", recomp_frame_meter_summary(&s) && s.attacker == 0u && s.has_total &&
        s.total == 6u && !s.has_advantage);

    /* A whiff, a short idle, then a second move that hits: the whiff has no advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 6u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 2u, 1u, 3u), RECOMP_METER_IDLE);
    push_n(3u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(4u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("whiff then a hit", recomp_frame_meter_summary(&s) && s.has_total && s.total == 6u && !s.has_advantage);

    /* The defender leaves guard stun straight into its own move, with no idle frame. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 13u; ++f)
        recomp_frame_meter_push(recomp_frame_meter_move_phase(f, 4u, 2u, 7u),
            f <= 4u ? RECOMP_METER_IDLE : f <= 9u ? RECOMP_METER_GUARD_STUN : RECOMP_METER_STARTUP);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_ACTIVE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("punish with no idle frame", recomp_frame_meter_summary(&s) && s.total == 13u && s.has_advantage &&
        s.advantage == -4);

    /* A cancelled string: startup, active, recovery, startup again with no idle frame. */
    recomp_frame_meter_reset();
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(1u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_HIT_STUN);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_IDLE);
    push_n(3u, RECOMP_METER_RECOVERY, RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("cancelled string", recomp_frame_meter_summary(&s) && s.startup == 2u && s.has_total && s.total == 10u &&
        !s.has_advantage);

    /* The attacker was in guard stun before its startup. */
    recomp_frame_meter_reset();
    push_n(3u, RECOMP_METER_GUARD_STUN, RECOMP_METER_IDLE);
    push_n(4u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_RECOVERY, RECOMP_METER_GUARD_STUN);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_GUARD_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("stunned before startup", recomp_frame_meter_summary(&s) && s.startup == 4u && s.has_total &&
        s.total == 6u && s.total >= s.startup && s.has_advantage && s.advantage == 2);

    /* A trade: the attacker is hit during its move. */
    recomp_frame_meter_reset();
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_STARTUP);
    push_n(3u, RECOMP_METER_HIT_STUN, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("trade", recomp_frame_meter_summary(&s) && s.startup == 2u && !s.has_total && !s.has_advantage);

    /* Both free on the same frame prints 0F with no sign. */
    recomp_frame_meter_reset();
    recomp_frame_meter_push(RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_STARTUP, RECOMP_METER_GUARD_STUN);
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("zero advantage", recomp_frame_meter_summary(&s) && s.has_advantage && s.advantage == 0 &&
        recomp_frame_meter_text(text, sizeof text, &tone) && strcmp(text, "P1  Startup 2F / Total 2F / Advantage 0F") == 0 &&
        tone == RECOMP_HUD_TEXT_VALUE);

    /* An already-active defender stun is not this move's contact, even if P1
       whiffs while P2 is still stunned. */
    recomp_frame_meter_reset();
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    push_n(3u, RECOMP_METER_STARTUP, RECOMP_METER_HIT_STUN);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(4u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(3u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("pre-existing defender stun is not a contact", recomp_frame_meter_summary(&s) &&
        s.startup == 3u && s.has_total && s.total == 8u && !s.has_advantage);

    /* A pre-existing defender stun that ends before a new hit still reports
       the new hit's advantage. */
    recomp_frame_meter_reset();
    push_n(2u, RECOMP_METER_STARTUP, RECOMP_METER_KNOCKDOWN);
    push_n(1u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(3u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("new stun after pre-existing stun reports advantage", recomp_frame_meter_summary(&s) &&
        s.startup == 3u && s.has_total && s.total == 6u && s.has_advantage && s.advantage == 3);

    /* Exchanges longer than 80 frames keep the first 80 blocks but still report
       Total and Advantage once the exchange ends. */
    recomp_frame_meter_reset();
    push_n(10u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(78u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("long exchange past 80 frames keeps total and advantage",
        recomp_frame_meter_length() == RECOMP_FRAME_METER_FRAMES &&
        recomp_frame_meter_summary(&s) && s.startup == 10u && s.has_total && s.total == 90u &&
        s.has_advantage && s.advantage == 5);

    recomp_frame_meter_reset();
    push_n(4u, RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    push_n(2u, RECOMP_METER_ACTIVE, RECOMP_METER_KNOCKDOWN);
    push_n(14u, RECOMP_METER_RECOVERY, RECOMP_METER_KNOCKDOWN);
    push_n(70u, RECOMP_METER_IDLE, RECOMP_METER_KNOCKDOWN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("defender stun past 80 frames keeps advantage",
        recomp_frame_meter_length() == RECOMP_FRAME_METER_FRAMES &&
        recomp_frame_meter_summary(&s) && s.startup == 4u && s.has_total && s.total == 20u &&
        s.has_advantage && s.advantage == 70);

    /* A combo link: move 1 finishes while P2 is still stunned, then P1 starts
       a follow-up attack that keeps P2 stunned across the rest of the combo.
       Move 1 keeps its startup and total, with no bogus advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 39u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 14u, 2u, 23u);
        recomp_frame_meter_push(p1, f >= 15u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    }
    push_n(2u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    push_n(8u, RECOMP_METER_STARTUP, RECOMP_METER_HIT_STUN);
    push_n(2u, RECOMP_METER_ACTIVE, RECOMP_METER_HIT_STUN);
    push_n(14u, RECOMP_METER_RECOVERY, RECOMP_METER_HIT_STUN);
    push_n(180u, RECOMP_METER_IDLE, RECOMP_METER_KNOCKDOWN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("combo link suppresses advantage",
        recomp_frame_meter_summary(&s) && s.attacker == 0u && s.startup == 14u && s.has_total &&
        s.total == 39u && !s.has_advantage && recomp_frame_meter_text(text, sizeof text, &tone) &&
        strcmp(text, "P1  Startup 14F / Total 39F") == 0);

    /* A follow-up started on the exact frame P2 leaves stun still keeps move 1's advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 6u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 2u, 1u, 3u);
        recomp_frame_meter_push(p1, f >= 3u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    }
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    recomp_frame_meter_push(RECOMP_METER_STARTUP, RECOMP_METER_IDLE);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("follow-up on defender recovery frame keeps advantage",
        recomp_frame_meter_summary(&s) && s.startup == 2u && s.has_total && s.total == 6u &&
        s.has_advantage && s.advantage == 1);

    /* A blockstring link started while P2 is still in guard stun suppresses advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 6u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 2u, 1u, 3u);
        recomp_frame_meter_push(p1, f >= 3u ? RECOMP_METER_GUARD_STUN : RECOMP_METER_IDLE);
    }
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_GUARD_STUN);
    push_n(3u, RECOMP_METER_STARTUP, RECOMP_METER_GUARD_STUN);
    push_n(1u, RECOMP_METER_ACTIVE, RECOMP_METER_GUARD_STUN);
    push_n(4u, RECOMP_METER_RECOVERY, RECOMP_METER_GUARD_STUN);
    push_n(5u, RECOMP_METER_IDLE, RECOMP_METER_GUARD_STUN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("blockstring link suppresses advantage",
        recomp_frame_meter_summary(&s) && s.startup == 2u && s.has_total && s.total == 6u && !s.has_advantage);

    /* A single move transitioning from hit stun directly into knockdown still reports advantage. */
    recomp_frame_meter_reset();
    for (unsigned f = 1u; f <= 10u; ++f) {
        const RecompMeterPhase p1 = recomp_frame_meter_move_phase(f, 4u, 2u, 4u);
        recomp_frame_meter_push(p1, f >= 5u ? RECOMP_METER_HIT_STUN : RECOMP_METER_IDLE);
    }
    push_n(4u, RECOMP_METER_IDLE, RECOMP_METER_HIT_STUN);
    push_n(16u, RECOMP_METER_IDLE, RECOMP_METER_KNOCKDOWN);
    recomp_frame_meter_push(RECOMP_METER_IDLE, RECOMP_METER_IDLE);
    expect("single move hit stun into knockdown keeps advantage",
        recomp_frame_meter_summary(&s) && s.startup == 4u && s.has_total && s.total == 10u &&
        s.has_advantage && s.advantage == 20);

    recomp_frame_meter_reset();
    push_n(RECOMP_FRAME_METER_FRAMES + 20u, RECOMP_METER_RECOVERY, RECOMP_METER_IDLE);
    expect("capped", recomp_frame_meter_length() == RECOMP_FRAME_METER_FRAMES);

    if (failures != 0) return EXIT_FAILURE;
    puts("frame meter ok");
    return EXIT_SUCCESS;
}
