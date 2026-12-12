/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "rebind_art.h"
#include "runner_assets.h"

#include <math.h>

/* The atlas is 128x64 P8. Its palette is 16 greys by 16 alphas, index
   grey << 4 | alpha, so drawing a piece needs no colour search. */
enum {
    ATLAS = RECOMP_RUNNER_SPRITE_REBIND,
    LOG_W = 7, LOG_H = 6, W = 1 << LOG_W, H = 1 << LOG_H,
    CELL = 24, SAMPLES = 4,
    PLATE_TEXTURE = 0x019a0000u,
};

typedef struct { float grey, alpha; } Ink;
static const Ink CLEAR = {0.0f, 0.0f};
typedef Ink (*Shape)(float x, float y);

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

static float segment_distance(float x, float y, float ax, float ay, float bx, float by)
{
    const float dx = bx - ax, dy = by - ay;
    const float t = clampf(((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
    return hypotf(x - ax - t * dx, y - ay - t * dy);
}

/* Inside a closed polygon (even-odd), and the distance to its edges. */
static float polygon(const float (*p)[2], unsigned n, float x, float y, int *inside)
{
    float d = 1e9f;
    *inside = 0;
    for (unsigned i = 0u, j = n - 1u; i < n; j = i++) {
        if ((p[i][1] > y) != (p[j][1] > y) && x < (p[j][0] - p[i][0]) * (y - p[i][1]) / (p[j][1] - p[i][1]) + p[i][0])
            *inside = !*inside;
        d = fminf(d, segment_distance(x, y, p[i][0], p[i][1], p[j][0], p[j][1]));
    }
    return d;
}

/* Distance outside a rounded rectangle (negative inside). */
static float rounded_box(float x, float y, float left, float top, float right, float bottom, float radius)
{
    const float qx = fmaxf(fmaxf(left + radius - x, x - (right - radius)), 0.0f);
    const float qy = fmaxf(fmaxf(top + radius - y, y - (bottom - radius)), 0.0f);
    const float inner = fminf(fmaxf(fmaxf(left + radius - x, x - (right - radius)),
                                    fmaxf(top + radius - y, y - (bottom - radius))), 0.0f);
    return hypotf(qx, qy) + inner - radius;
}

static Ink bubble(float x, float y)
{
    const float d = hypotf(x - 12.0f, y - 12.0f);
    if (d > 11.0f) return CLEAR;
    if (d > 9.6f) return (Ink){0.08f, 1.0f};
    const float shine = hypotf((x - 9.0f) / 5.5f, (y - 7.0f) / 3.2f);
    const float grey = 0.95f - 0.45f * (y - 2.0f) / 20.0f;
    return (Ink){shine < 1.0f ? fminf(1.0f, grey + 0.35f * (1.0f - shine)) : grey, 1.0f};
}

static Ink arrow_up(float x, float y)
{
    static const float points[7][2] = {{12, 2}, {22, 12}, {16, 12}, {16, 22}, {8, 22}, {8, 12}, {2, 12}};
    int inside;
    const float d = polygon(points, 7u, x, y, &inside);
    if (d < 1.4f) return (Ink){0.05f, 1.0f};
    return inside ? (Ink){1.0f, 1.0f} : CLEAR;
}

static Ink arrow_right(float x, float y) { return arrow_up(y, 24.0f - x); }

static Ink keycap(float x, float y)
{
    const float d = rounded_box(x, y, 1.0f, 1.0f, 23.0f, 23.0f, 4.5f);
    if (d > 0.0f) return CLEAR;
    if (d > -1.0f) return (Ink){0.15f, 1.0f};
    return (Ink){y < 19.0f ? 0.96f - 0.12f * (y - 2.0f) / 17.0f : 0.62f, 1.0f};
}

static Ink bar(float x, float y)
{
    const float d = rounded_box(x, y, 0.5f, 0.5f, 7.5f, 23.5f, 3.5f);
    if (d > 0.0f) return CLEAR;
    return d > -0.9f ? (Ink){0.2f, 1.0f} : (Ink){0.85f, 1.0f};
}

static Ink stroke(float d) { return d < 1.7f ? (Ink){1.0f, 1.0f} : CLEAR; }

static Ink cross(float x, float y)
{
    return stroke(fminf(segment_distance(x, y, 7, 7, 17, 17), segment_distance(x, y, 17, 7, 7, 17)));
}

static Ink circle(float x, float y) { return stroke(fabsf(hypotf(x - 12.0f, y - 12.0f) - 5.5f)); }

static Ink square(float x, float y)
{
    static const float points[4][2] = {{7, 7}, {17, 7}, {17, 17}, {7, 17}};
    int inside;
    return stroke(polygon(points, 4u, x, y, &inside));
}

static Ink triangle(float x, float y)
{
    static const float points[3][2] = {{12, 5.5f}, {18.5f, 16.5f}, {5.5f, 16.5f}};
    int inside;
    return stroke(polygon(points, 3u, x, y, &inside));
}

/* Each atlas piece: its shape and where it sits. */
static const struct { Shape shape; int x, y, width; } PIECES[] = {
    {bubble, 0, 0, CELL}, {arrow_up, 24, 0, CELL}, {arrow_right, 48, 0, CELL}, {keycap, 72, 0, CELL},
    {bar, 96, 0, 8}, {cross, 0, 24, CELL}, {circle, 24, 24, CELL}, {square, 48, 24, CELL},
    {triangle, 72, 24, CELL},
};

/* Each piece's cell: in the atlas, or in the game's plate texture. */
static const struct { int texture_is_plate, left, top, right, bottom; } CELLS[REBIND_ART_COUNT] = {
    [REBIND_ART_BUBBLE] = {0, 0, 0, 24, 24},
    [REBIND_ART_ARROW_UP] = {0, 24, 0, 48, 24},
    [REBIND_ART_ARROW_RIGHT] = {0, 48, 0, 72, 24},
    [REBIND_ART_KEY_LEFT] = {0, 72, 0, 80, 24},
    [REBIND_ART_KEY_MIDDLE] = {0, 80, 0, 88, 24},
    [REBIND_ART_KEY_RIGHT] = {0, 88, 0, 96, 24},
    [REBIND_ART_BAR_TOP] = {0, 96, 0, 104, 4},
    [REBIND_ART_BAR_MIDDLE] = {0, 96, 4, 104, 20},
    [REBIND_ART_BAR_BOTTOM] = {0, 96, 20, 104, 24},
    [REBIND_ART_CROSS] = {0, 0, 24, 24, 48},
    [REBIND_ART_CIRCLE] = {0, 24, 24, 48, 48},
    [REBIND_ART_SQUARE] = {0, 48, 24, 72, 48},
    [REBIND_ART_TRIANGLE] = {0, 72, 24, 96, 48},
    [REBIND_ART_PLATE_CAP] = {1, 0, 0, 24, 30},
    [REBIND_ART_PLATE_DARK] = {1, 24, 0, 32, 30},
    [REBIND_ART_PLATE_BAR] = {1, 36, 0, 164, 30},
    [REBIND_ART_PLATE_EDGE] = {1, 164, 0, 171, 30},
};

uint32_t recomp_rebind_art_sprite(unsigned art)
{
    return recomp_runner_sprite_id(ATLAS + 1u + (art < REBIND_ART_COUNT ? art : 0u));
}

void recomp_rebind_art_install(void)
{
    _Static_assert(ATLAS + 1 + REBIND_ART_COUNT <= RECOMP_RUNNER_SPRITE_REBIND_END, "rebind art fits its slots");
    uint32_t colours;
    const uint32_t palette = recomp_runner_palette(&colours);
    for (uint32_t i = 0u; i < 256u; ++i)
        *recomp_memory_u32(colours + 4u * i) = (i & 15u) * 17u << 24 | (i >> 4) * 17u * 0x010101u;

    static uint8_t image[H][W];
    for (unsigned p = 0u; p < sizeof PIECES / sizeof PIECES[0]; ++p)
        for (int y = 0; y < CELL; ++y)
            for (int x = 0; x < PIECES[p].width; ++x) {
                float grey = 0.0f, alpha = 0.0f;
                for (int sy = 0; sy < SAMPLES; ++sy)
                    for (int sx = 0; sx < SAMPLES; ++sx) {
                        const Ink ink = PIECES[p].shape(x + (sx + 0.5f) / SAMPLES, y + (sy + 0.5f) / SAMPLES);
                        grey += ink.grey * ink.alpha;
                        alpha += ink.alpha;
                    }
                const unsigned g = alpha > 0.0f ? (unsigned)lrintf(grey / alpha * 15.0f) : 0u;
                const unsigned a = (unsigned)lrintf(alpha / (SAMPLES * SAMPLES) * 15.0f);
                image[PIECES[p].y + y][PIECES[p].x + x] = (uint8_t)(a == 0u ? 0u : g << 4 | a);
            }
    recomp_runner_sprite(ATLAS, LOG_W, LOG_H, palette);
    recomp_runner_sprite_size(ATLAS, W, H);
    recomp_runner_sprite_pixels(ATLAS, &image[0][0]);
    for (unsigned art = 0u; art < REBIND_ART_COUNT; ++art)
        recomp_runner_sprite_cell(ATLAS + 1u + art, CELLS[art].texture_is_plate ? PLATE_TEXTURE : recomp_runner_sprite_id(ATLAS),
            CELLS[art].left, CELLS[art].top, CELLS[art].right, CELLS[art].bottom);
}
