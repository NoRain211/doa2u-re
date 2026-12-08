/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "frame_meter.h"
#include "runner_assets.h"
#include "texture_upscale.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

/* The bars are one runner sprite, a 512x16 texture of palette indices, one
   block per frame: the text module draws only text, and a sprite is the one
   solid-colour primitive the game's 2D layer takes, so the whole meter is one
   draw and the texels are rewritten only when a frame was pushed. Texels are
   pixels of the engine's 720x480 layer. Each block is 5 texels and a 1 texel
   gap; each row is 6 texels tall with a 2 texel gap between rows. */
enum {
    TEXTURE_LOG_WIDTH = 9, TEXTURE_LOG_HEIGHT = 4,
    TEXTURE_WIDTH = 1 << TEXTURE_LOG_WIDTH, TEXTURE_HEIGHT = 1 << TEXTURE_LOG_HEIGHT,
    BLOCK_STEP = 6, BLOCK_WIDTH = 5, ROW_HEIGHT = 6, ROW_STEP = 8,
    BAR_WIDTH = RECOMP_FRAME_METER_FRAMES * BLOCK_STEP,
    BAR_HEIGHT = ROW_STEP + ROW_HEIGHT,
    SUMMARY_GAP = 3,
    PALETTE_EMPTY = RECOMP_METER_PHASES + 1,  /* a block with no frame yet */
};
_Static_assert(BAR_WIDTH <= TEXTURE_WIDTH, "the bars fit the texture");

/* Palette index 0 is clear (the gaps); phase p is index p + 1. */
static const uint32_t COLOURS[PALETTE_EMPTY + 1] = {
    0x00000000u,
    0x70505860u, /* idle: the free frames sit dim */
    0xff38c860u, /* startup */
    0xffe83838u, /* active */
    0xff3890e8u, /* recovery */
    0xfff0c828u, /* hit stun */
    0xff28c8d8u, /* guard stun */
    0xffa050e0u, /* knockdown */
    0x30404850u, /* not reached yet */
};

static RecompMeterPhase rows[2][RECOMP_FRAME_METER_FRAMES];
static unsigned length, free_run;
static bool frozen, dirty, installed, uploaded;
static uint32_t excluded_texels; /* the sprite's texels kept out of the upscaler */
static uint8_t image[TEXTURE_HEIGHT][TEXTURE_WIDTH];

/* Summary state kept across the whole exchange, including past the 80-frame
   bar cap. */
static struct {
    unsigned frames;
    bool has_attacker;
    unsigned attacker;
    unsigned start_a;
    unsigned startup;
    bool startup_done;
    bool attacker_done;
    bool attacker_free_ok;
    bool cancelled;
    unsigned free_a;
    RecompMeterPhase prev_a;
    enum {
        STUN_WAIT_CLEAR = 0, /* skipping a stun already active at start_a */
        STUN_WAIT_START,     /* waiting for a new defender stun by free_a */
        STUN_ACTIVE,         /* defender is in this move's stun */
        STUN_DONE,           /* defender left stun at free_d */
        STUN_NONE,           /* whiff: no new stun began by free_a */
    } def_state;
    unsigned free_d;
} summary_track;

static bool attacking(RecompMeterPhase p)
{
    return p == RECOMP_METER_STARTUP || p == RECOMP_METER_ACTIVE || p == RECOMP_METER_RECOVERY;
}

static bool stunned(RecompMeterPhase p)
{
    return p == RECOMP_METER_HIT_STUN || p == RECOMP_METER_GUARD_STUN || p == RECOMP_METER_KNOCKDOWN;
}

static void track_frame(RecompMeterPhase p1, RecompMeterPhase p2)
{
    if (summary_track.frames >= (unsigned)INT_MAX) return;
    const RecompMeterPhase p[2] = {p1, p2};
    const unsigned f = summary_track.frames++;
    if (!summary_track.has_attacker) {
        if (p[0] == RECOMP_METER_STARTUP) summary_track.attacker = 0u;
        else if (p[1] == RECOMP_METER_STARTUP) summary_track.attacker = 1u;
        else return;
        summary_track.has_attacker = true;
        summary_track.start_a = f;
        summary_track.startup = 1u;
        summary_track.prev_a = RECOMP_METER_STARTUP;
        const RecompMeterPhase pd = p[1u - summary_track.attacker];
        summary_track.def_state = stunned(pd) ? STUN_WAIT_CLEAR : STUN_WAIT_START;
        return;
    }

    const RecompMeterPhase pa = p[summary_track.attacker];
    const RecompMeterPhase pd = p[1u - summary_track.attacker];
    /* The attacker's free frame is the first idle index after its run. A run
       that re-enters startup after active or recovery is a cancelled string:
       its total covers every move in it and it has no advantage. */
    if (!summary_track.attacker_done) {
        if (!summary_track.startup_done) {
            if (pa == RECOMP_METER_STARTUP) ++summary_track.startup;
            else summary_track.startup_done = true;
        }
        if (attacking(pa)) {
            if (pa == RECOMP_METER_STARTUP && summary_track.prev_a != RECOMP_METER_STARTUP)
                summary_track.cancelled = true;
            summary_track.prev_a = pa;
        } else {
            summary_track.attacker_done = true;
            summary_track.attacker_free_ok = pa == RECOMP_METER_IDLE;
            summary_track.free_a = f;
        }
    }

    /* A new defender stun must begin after start_a and by free_a; a stun
       already active at start_a or begun after free_a is another move's.
       A follow-up attack while the defender is still stunned invalidates
       the first move's advantage. */
    switch (summary_track.def_state) {
    case STUN_WAIT_CLEAR:
        if (!stunned(pd))
            summary_track.def_state = summary_track.attacker_done ? STUN_NONE : STUN_WAIT_START;
        else if (summary_track.attacker_done)
            summary_track.def_state = STUN_NONE;
        break;
    case STUN_WAIT_START:
        if (stunned(pd))
            summary_track.def_state = STUN_ACTIVE;
        else if (summary_track.attacker_done)
            summary_track.def_state = STUN_NONE;
        break;
    case STUN_ACTIVE:
        if (!stunned(pd)) {
            summary_track.free_d = f;
            summary_track.def_state = STUN_DONE;
        } else if (summary_track.attacker_done && attacking(pa)) {
            summary_track.def_state = STUN_NONE;
        }
        break;
    case STUN_DONE:
    case STUN_NONE:
        break;
    }
}

RecompMeterPhase recomp_frame_meter_move_phase(unsigned frame, unsigned startup, unsigned active,
    unsigned recovery)
{
    if (frame == 0u || frame > startup + active + recovery) return RECOMP_METER_IDLE;
    if (frame <= startup) return RECOMP_METER_STARTUP;
    return frame <= startup + active ? RECOMP_METER_ACTIVE : RECOMP_METER_RECOVERY;
}

void recomp_frame_meter_reset(void)
{
    length = free_run = 0u;
    frozen = false;
    dirty = true;
    memset(&summary_track, 0, sizeof summary_track);
}

void recomp_frame_meter_push(RecompMeterPhase p1, RecompMeterPhase p2)
{
    const bool idle = p1 == RECOMP_METER_IDLE && p2 == RECOMP_METER_IDLE;
    if (idle && (length == 0u || frozen)) return;
    if (!idle && frozen) recomp_frame_meter_reset();
    free_run = idle ? free_run + 1u : 0u;
    if (length < RECOMP_FRAME_METER_FRAMES) {
        rows[0][length] = p1;
        rows[1][length] = p2;
        ++length;
        dirty = true;
    }
    track_frame(p1, p2);
    if (free_run >= RECOMP_FRAME_METER_HOLD) frozen = true;
}

unsigned recomp_frame_meter_length(void) { return length; }
bool recomp_frame_meter_frozen(void) { return frozen; }

RecompMeterPhase recomp_frame_meter_phase(unsigned side, unsigned frame)
{
    return side < 2u && frame < length ? rows[side][frame] : RECOMP_METER_IDLE;
}

bool recomp_frame_meter_summary(RecompFrameMeterSummary *summary)
{
    if (summary == NULL) return false;
    memset(summary, 0, sizeof *summary);
    if (!summary_track.has_attacker) return false;
    summary->valid = true;
    summary->attacker = summary_track.attacker;
    summary->startup = summary_track.startup;
    if (!summary_track.attacker_done || !summary_track.attacker_free_ok) return true; /* running, or traded */
    summary->has_total = true;
    summary->total = summary_track.free_a - summary_track.start_a;
    if (summary_track.cancelled || summary_track.def_state != STUN_DONE) return true;
    summary->has_advantage = true;
    summary->advantage = (int)summary_track.free_d - (int)summary_track.free_a;
    return true;
}

bool recomp_frame_meter_text(char *text, size_t size, RecompHudTextTone *tone)
{
    RecompFrameMeterSummary s;
    if (text == NULL || tone == NULL) return false;
    *tone = RECOMP_HUD_TEXT_VALUE;
    if (size > 0u) text[0] = '\0';
    if (size == 0u || !recomp_frame_meter_summary(&s)) return false;
    int n = snprintf(text, size, "P%u  Startup %uF", s.attacker + 1u, s.startup);
    if (s.has_total && n > 0 && (size_t)n < size) n += snprintf(text + n, size - (size_t)n, " / Total %uF", s.total);
    if (s.has_advantage && n > 0 && (size_t)n < size)
        snprintf(text + n, size - (size_t)n, s.advantage > 0 ? " / Advantage +%dF" : " / Advantage %dF",
            s.advantage);
    if (s.has_advantage && s.advantage != 0)
        *tone = (s.advantage > 0) == (s.attacker == 0u) ? RECOMP_HUD_TEXT_POSITIVE : RECOMP_HUD_TEXT_NEGATIVE;
    return true;
}

void recomp_frame_meter_install(void)
{
    uint32_t colours;
    const uint32_t palette = recomp_runner_palette(&colours);
    recomp_frame_meter_reset();
    installed = uploaded = false;
    /* The asset area was reset, so the last boot's texels may now be another sprite's. */
    recomp_texture_upscale_include(excluded_texels);
    excluded_texels = 0u;
    if (palette == 0u) return;
    for (unsigned i = 0u; i < sizeof COLOURS / sizeof COLOURS[0]; ++i) *recomp_memory_u32(colours + 4u * i) = COLOURS[i];
    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_FRAME_METER, TEXTURE_LOG_WIDTH, TEXTURE_LOG_HEIGHT, palette);
    recomp_runner_sprite_size(RECOMP_RUNNER_SPRITE_FRAME_METER, BAR_WIDTH, BAR_HEIGHT);
    /* Its pixels change every frame of an exchange, and smoothing blurs the blocks. */
    excluded_texels = recomp_runner_sprite_texels(RECOMP_RUNNER_SPRITE_FRAME_METER);
    if (excluded_texels != 0u && !recomp_texture_upscale_exclude(excluded_texels)) {
        fprintf(stderr, "recomp frame meter: upscale exclusion set full; 0x%08x stays upscaled\n", excluded_texels);
        excluded_texels = 0u;
    }
    installed = true;
}

static void upload(void)
{
    static uint8_t next[TEXTURE_HEIGHT][TEXTURE_WIDTH];
    memset(next, 0, sizeof next);
    for (unsigned side = 0u; side < 2u; ++side)
        for (unsigned i = 0u; i < RECOMP_FRAME_METER_FRAMES; ++i) {
            const uint8_t index = i < length ? (uint8_t)(rows[side][i] + 1u) : (uint8_t)PALETTE_EMPTY;
            for (unsigned y = 0u; y < ROW_HEIGHT; ++y)
                memset(&next[side * ROW_STEP + y][i * BLOCK_STEP], index, BLOCK_WIDTH);
        }
    dirty = false;
    /* An upload re-swizzles 8 KiB and re-creates the GPU texture, so skip one that changes nothing. */
    if (uploaded && memcmp(next, image, sizeof image) == 0) return;
    memcpy(image, next, sizeof image);
    uploaded = true;
    recomp_runner_sprite_pixels(RECOMP_RUNNER_SPRITE_FRAME_METER, &image[0][0]);
}

void recomp_frame_meter_draw(int left, int top, int width)
{
    if (!installed || length == 0u) return;
    if (dirty) upload();
    /* The sprite is in 720-layer texels, the position in 640 pixels. */
    const int bars_w = BAR_WIDTH * 8 / 9;
    (void)recomp_hud_sprite_draw(recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_FRAME_METER),
        left + (width - bars_w) / 2, top);

    char text[RECOMP_HUD_TEXT_CHARS];
    RecompHudTextTone tone;
    if (!recomp_frame_meter_text(text, sizeof text, &tone)) return;
    RecompHudTextStyle style;
    recomp_hud_text_style(&style);
    style.scale = 0.75f;
    style.align = RECOMP_HUD_TEXT_CENTRE;
    (void)recomp_hud_text_draw(text, left + width / 2, top + BAR_HEIGHT + SUMMARY_GAP, tone, &style);
}
