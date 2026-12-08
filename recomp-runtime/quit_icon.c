/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "quit_icon.h"

#include <math.h>
#include <stdbool.h>

/* The Quit Game picture, drawn in the style of the main menu's mode pictures:
   gradient white-to-grey shapes with a 3 px outline of the pictures' own
   grey 51, on a plate of that grey, with no shadow (the pictures' only
   partial alphas are their outlines' edges). An open door swings out of a
   dark doorway and an arrow
   leaves through it. Shapes are in 128x128 picture units, drawn back to front;
   each pixel averages 4x4 samples. */

typedef struct Point { float x, y; } Point;

#define OUTLINE 51.0f

/* tops and bottoms in draw_shapes; every list is asserted against it. */
enum { MAX_SHAPES = 24 };

enum { SHAPE_POLYGON, SHAPE_CIRCLE };
typedef struct Shape {
    int kind;
    Point points[32];
    int count;           /* polygon corners; a circle's centre is points[0] */
    float radius;        /* circle */
    float outline;       /* black outline width; 0 for none */
    float top, bottom;   /* grey at the shape's top and bottom (0-255) */
} Shape;

static const Shape SHAPES[] = {
    /* The door frame: a plate of the outline grey, as behind the tools of Options. */
    {SHAPE_POLYGON, {{34, 10}, {94, 10}, {94, 116}, {34, 116}}, 4, 0, 0, 51, 51},
    /* The doorway. */
    {SHAPE_POLYGON, {{43, 19}, {85, 19}, {85, 116}, {43, 116}}, 4, 0, 0, 22, 14},
    /* The open door, hinged at the doorway's left and swung towards us. */
    {SHAPE_POLYGON, {{43, 19}, {22, 9}, {22, 124}, {43, 116}}, 4, 0, 3.0f, 250, 140},
    /* Its knob. */
    {SHAPE_CIRCLE, {{28, 70}}, 0, 4.0f, 0, 51, 51},
    /* The arrow leaving through the doorway. */
    {SHAPE_POLYGON, {{54, 55}, {90, 55}, {90, 40}, {118, 66}, {90, 92}, {90, 77}, {54, 77}}, 7, 0, 3.0f, 252, 150},
};
_Static_assert(sizeof SHAPES / sizeof SHAPES[0] <= MAX_SHAPES, "the picture's shapes exceed MAX_SHAPES");

static float segment_distance(Point p, Point a, Point b)
{
    const float dx = b.x - a.x, dy = b.y - a.y, length = dx * dx + dy * dy;
    float t = length > 0.0f ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / length : 0.0f;
    t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
    const float ex = a.x + t * dx - p.x, ey = a.y + t * dy - p.y;
    return sqrtf(ex * ex + ey * ey);
}

static bool polygon_inside(const Shape *s, Point p)
{
    bool inside = false;
    for (int i = 0, j = s->count - 1; i < s->count; j = i++) {
        const Point a = s->points[i], b = s->points[j];
        if ((a.y > p.y) != (b.y > p.y) && p.x < (b.x - a.x) * (p.y - a.y) / (b.y - a.y) + a.x) inside = !inside;
    }
    return inside;
}

/* 2 inside, 1 on the outline, 0 outside. */
static int shape_hit(const Shape *s, Point p)
{
    if (s->kind == SHAPE_CIRCLE) {
        const float dx = p.x - s->points[0].x, dy = p.y - s->points[0].y, d = sqrtf(dx * dx + dy * dy);
        return d <= s->radius ? 2 : d <= s->radius + s->outline ? 1 : 0;
    }
    if (polygon_inside(s, p)) return 2;
    if (s->outline <= 0.0f) return 0;
    for (int i = 0, j = s->count - 1; i < s->count; j = i++)
        if (segment_distance(p, s->points[j], s->points[i]) <= s->outline) return 1;
    return 0;
}

static void shape_span(const Shape *s, float *top, float *bottom)
{
    if (s->kind == SHAPE_CIRCLE) {
        *top = s->points[0].y - s->radius;
        *bottom = s->points[0].y + s->radius;
        return;
    }
    *top = *bottom = s->points[0].y;
    for (int i = 1; i < s->count; ++i) {
        if (s->points[i].y < *top) *top = s->points[i].y;
        if (s->points[i].y > *bottom) *bottom = s->points[i].y;
    }
}

/* The Jukebox picture: a record, its label and hole, and a quaver in front
   of it at the right, in the same greys and outlines. */
static const Shape JUKEBOX_SHAPES[] = {
    /* The record, darker than the other pictures' objects, and its grooves. */
    {SHAPE_CIRCLE, {{54, 60}}, 0, 42.0f, 3.0f, 130, 62},
    {SHAPE_CIRCLE, {{54, 60}}, 0, 33.0f, 0, 96, 52},
    {SHAPE_CIRCLE, {{54, 60}}, 0, 26.0f, 0, 118, 60},
    /* Its label and the hole. */
    {SHAPE_CIRCLE, {{54, 60}}, 0, 14.0f, 3.0f, 250, 170},
    {SHAPE_CIRCLE, {{54, 60}}, 0, 3.5f, 0, 51, 51},
    /* The quaver: stem, flag, head. */
    {SHAPE_POLYGON, {{99, 18}, {106, 18}, {106, 100}, {99, 100}}, 4, 0, 3.0f, 252, 150},
    {SHAPE_POLYGON, {{106, 18}, {117, 27}, {123, 42}, {120, 55}, {114, 41}, {106, 36}}, 6, 0, 3.0f, 252, 170},
    {SHAPE_CIRCLE, {{93, 100}}, 0, 13.0f, 3.0f, 252, 150},
};
_Static_assert(sizeof JUKEBOX_SHAPES / sizeof JUKEBOX_SHAPES[0] <= MAX_SHAPES, "the Jukebox's shapes exceed MAX_SHAPES");

/* The PC Settings picture: a monitor on its stand, a gear in front of its
   screen, in the same greys and outlines. */
static const Shape PC_SHAPES[] = {
    /* The stand: neck, then foot. */
    {SHAPE_POLYGON, {{56, 90}, {72, 90}, {72, 106}, {56, 106}}, 4, 0, 0, 51, 51},
    {SHAPE_POLYGON, {{36, 104}, {92, 104}, {96, 116}, {32, 116}}, 4, 0, 3.0f, 250, 140},
    /* The monitor: a plate of the outline grey, as behind the tools of Options, and its dark screen. */
    {SHAPE_POLYGON, {{12, 14}, {116, 14}, {116, 94}, {12, 94}}, 4, 0, 0, 51, 51},
    {SHAPE_POLYGON, {{20, 22}, {108, 22}, {108, 86}, {20, 86}}, 4, 0, 0, 22, 14},
    /* The gear: eight teeth around (64, 54), then its hole. */
    {SHAPE_POLYGON, {{57.6f, 33}, {58.6f, 23.5f}, {69.4f, 23.5f}, {70.4f, 33}, {74.3f, 34.6f}, {81.8f, 28.6f},
        {89.4f, 36.2f}, {83.4f, 43.7f}, {85, 47.6f}, {94.5f, 48.6f}, {94.5f, 59.4f}, {85, 60.4f}, {83.4f, 64.3f},
        {89.4f, 71.8f}, {81.8f, 79.4f}, {74.3f, 73.4f}, {70.4f, 75}, {69.4f, 84.5f}, {58.6f, 84.5f}, {57.6f, 75},
        {53.7f, 73.4f}, {46.2f, 79.4f}, {38.6f, 71.8f}, {44.6f, 64.3f}, {43, 60.4f}, {33.5f, 59.4f},
        {33.5f, 48.6f}, {43, 47.6f}, {44.6f, 43.7f}, {38.6f, 36.2f}, {46.2f, 28.6f}, {53.7f, 34.6f}},
        32, 0, 3.0f, 252, 150},
    {SHAPE_CIRCLE, {{64, 54}}, 0, 9.0f, 3.0f, 51, 51},
};
_Static_assert(sizeof PC_SHAPES / sizeof PC_SHAPES[0] <= MAX_SHAPES, "the PC Settings shapes exceed MAX_SHAPES");

/* The Battle category picture: two crossed blades over a combat crest,
   in the same greys and 3 px outlines as the game's mode pictures. */
static const Shape BATTLE_SHAPES[] = {
    /* The crest: outline plate and dark inner face. */
    {SHAPE_POLYGON, {{64, 14}, {104, 34}, {104, 82}, {64, 114}, {24, 82}, {24, 34}}, 6, 0, 0, 51, 51},
    {SHAPE_POLYGON, {{64, 23}, {96, 39}, {96, 78}, {64, 104}, {32, 78}, {32, 39}}, 6, 0, 0, 28, 16},
    /* First blade (bottom-left hilt to top-right point), guard, hilt and pommel. */
    {SHAPE_POLYGON, {{32, 84}, {98, 18}, {110, 14}, {106, 26}, {40, 92}}, 5, 0, 3.0f, 252, 155},
    {SHAPE_POLYGON, {{28, 76}, {48, 96}, {44, 100}, {24, 80}}, 4, 0, 3.0f, 235, 140},
    {SHAPE_POLYGON, {{31, 87}, {37, 93}, {21, 109}, {15, 103}}, 4, 0, 3.0f, 185, 110},
    {SHAPE_CIRCLE, {{17, 107}}, 0, 5.5f, 3.0f, 240, 145},
    /* Second blade (bottom-right hilt to top-left point), mirrored about x 64. */
    {SHAPE_POLYGON, {{96, 84}, {30, 18}, {18, 14}, {22, 26}, {88, 92}}, 5, 0, 3.0f, 252, 155},
    {SHAPE_POLYGON, {{100, 76}, {80, 96}, {84, 100}, {104, 80}}, 4, 0, 3.0f, 235, 140},
    {SHAPE_POLYGON, {{97, 87}, {91, 93}, {107, 109}, {113, 103}}, 4, 0, 3.0f, 185, 110},
    {SHAPE_CIRCLE, {{111, 107}}, 0, 5.5f, 3.0f, 240, 145},
};
_Static_assert(sizeof BATTLE_SHAPES / sizeof BATTLE_SHAPES[0] <= MAX_SHAPES, "the Battle shapes exceed MAX_SHAPES");

/* The Extras category picture: an angled film strip with sprocket holes, an
   overlapping gallery frame with a landscape silhouette, and a musical quaver
   in front (representing Watch/Replay, CG Gallery/Collection and Jukebox). */
static const Shape EXTRAS_SHAPES[] = {
    /* Angled film strip at the left: dark body, two frame windows, sprocket holes. */
    {SHAPE_POLYGON, {{14, 24}, {56, 12}, {76, 86}, {34, 98}}, 4, 0, 0, 51, 51},
    {SHAPE_POLYGON, {{26, 28}, {50, 21}, {58, 50}, {34, 57}}, 4, 0, 0, 24, 14},
    {SHAPE_POLYGON, {{36, 63}, {60, 56}, {68, 84}, {44, 91}}, 4, 0, 0, 24, 14},
    {SHAPE_POLYGON, {{18, 28}, {23, 27}, {25, 34}, {20, 35}}, 4, 0, 0, 235, 190},
    {SHAPE_POLYGON, {{23, 45}, {28, 44}, {30, 51}, {25, 52}}, 4, 0, 0, 235, 190},
    {SHAPE_POLYGON, {{28, 62}, {33, 61}, {35, 68}, {30, 69}}, 4, 0, 0, 235, 190},
    {SHAPE_POLYGON, {{33, 79}, {38, 78}, {40, 85}, {35, 86}}, 4, 0, 0, 235, 190},
    {SHAPE_POLYGON, {{49, 19}, {54, 18}, {56, 25}, {51, 26}}, 4, 0, 0, 235, 190},
    {SHAPE_POLYGON, {{54, 36}, {59, 35}, {61, 42}, {56, 43}}, 4, 0, 0, 235, 190},
    /* Overlapping tilted gallery frame: bright bevel, dark canvas, sun and peaks. */
    {SHAPE_POLYGON, {{38, 36}, {104, 42}, {98, 100}, {32, 94}}, 4, 0, 3.0f, 248, 165},
    {SHAPE_POLYGON, {{45, 44}, {96, 49}, {91, 92}, {40, 87}}, 4, 0, 0, 26, 16},
    {SHAPE_CIRCLE, {{81, 60}}, 0, 6.0f, 0, 250, 200},
    {SHAPE_POLYGON, {{42, 87}, {60, 62}, {76, 89}}, 3, 0, 0, 185, 120},
    {SHAPE_POLYGON, {{60, 88}, {76, 69}, {91, 91}}, 3, 0, 0, 238, 155},
    /* Foreground musical quaver: stem, sweeping flag, note head. */
    {SHAPE_POLYGON, {{100, 36}, {107, 36}, {107, 102}, {100, 102}}, 4, 0, 3.0f, 252, 155},
    {SHAPE_POLYGON, {{107, 36}, {118, 45}, {121, 60}, {116, 70}, {113, 56}, {107, 50}}, 6, 0, 3.0f, 252, 170},
    {SHAPE_CIRCLE, {{94, 102}}, 0, 11.5f, 3.0f, 252, 155},
};
_Static_assert(sizeof EXTRAS_SHAPES / sizeof EXTRAS_SHAPES[0] <= MAX_SHAPES, "the Extras shapes exceed MAX_SHAPES");

/* The Settings category picture: a chamfered control panel with three slider
   tracks and knobs, distinct from both Settings' tools and PC Settings' gear. */
static const Shape SETTINGS_SHAPES[] = {
    {SHAPE_POLYGON, {{24, 16}, {104, 16}, {114, 26}, {114, 102}, {104, 112}, {24, 112}, {14, 102}, {14, 26}},
        8, 0, 0, 51, 51},
    {SHAPE_POLYGON, {{28, 24}, {100, 24}, {106, 30}, {106, 98}, {100, 104}, {28, 104}, {22, 98}, {22, 30}},
        8, 0, 0, 28, 14},
    {SHAPE_POLYGON, {{30, 39}, {98, 39}, {98, 45}, {30, 45}}, 4, 0, 2.0f, 165, 120},
    {SHAPE_POLYGON, {{30, 61}, {98, 61}, {98, 67}, {30, 67}}, 4, 0, 2.0f, 165, 120},
    {SHAPE_POLYGON, {{30, 83}, {98, 83}, {98, 89}, {30, 89}}, 4, 0, 2.0f, 165, 120},
    {SHAPE_CIRCLE, {{46, 42}}, 0, 10.5f, 3.0f, 252, 155},
    {SHAPE_CIRCLE, {{46, 42}}, 0, 3.5f, 0, 51, 51},
    {SHAPE_CIRCLE, {{82, 64}}, 0, 10.5f, 3.0f, 252, 155},
    {SHAPE_CIRCLE, {{82, 64}}, 0, 3.5f, 0, 51, 51},
    {SHAPE_CIRCLE, {{56, 86}}, 0, 10.5f, 3.0f, 252, 155},
    {SHAPE_CIRCLE, {{56, 86}}, 0, 3.5f, 0, 51, 51},
};
_Static_assert(sizeof SETTINGS_SHAPES / sizeof SETTINGS_SHAPES[0] <= MAX_SHAPES, "the Settings shapes exceed MAX_SHAPES");

/* The DOA TV picture: a broadcast TV chassis with rabbit-ear antennas on top,
   angled feet, dark CRT screen and a bold play triangle inside, in the same
   greys and 3 px outlines as the DOA ONLINE mode pictures. */
static const Shape TV_SHAPES[] = {
    /* Left and right antennas + round tips + top mount dome. */
    {SHAPE_POLYGON, {{54, 34}, {36, 12}, {41, 10}, {59, 34}}, 4, 0, 3.0f, 245, 165},
    {SHAPE_POLYGON, {{74, 34}, {92, 12}, {87, 10}, {69, 34}}, 4, 0, 3.0f, 245, 165},
    {SHAPE_CIRCLE, {{38, 12}}, 0, 5.0f, 3.0f, 252, 175},
    {SHAPE_CIRCLE, {{90, 12}}, 0, 5.0f, 3.0f, 252, 175},
    {SHAPE_POLYGON, {{50, 34}, {78, 34}, {74, 27}, {54, 27}}, 4, 0, 3.0f, 220, 140},
    /* Low feet under the TV cabinet. */
    {SHAPE_POLYGON, {{24, 104}, {44, 104}, {40, 114}, {20, 114}}, 4, 0, 3.0f, 210, 130},
    {SHAPE_POLYGON, {{84, 104}, {104, 104}, {108, 114}, {88, 114}}, 4, 0, 3.0f, 210, 130},
    /* Outer chamfered TV cabinet: outline grey plate, bright bevel, dark screen. */
    {SHAPE_POLYGON, {{18, 32}, {110, 32}, {118, 40}, {118, 98}, {110, 106}, {18, 106}, {10, 98}, {10, 40}},
        8, 0, 0, 51, 51},
    {SHAPE_POLYGON, {{22, 37}, {106, 37}, {112, 43}, {112, 95}, {106, 101}, {22, 101}, {16, 95}, {16, 43}},
        8, 0, 0, 236, 145},
    {SHAPE_POLYGON, {{24, 44}, {92, 44}, {96, 48}, {96, 90}, {92, 94}, {24, 94}, {20, 90}, {20, 48}},
        8, 0, 2.5f, 26, 14},
    /* Two tuning dials on the right bezel. */
    {SHAPE_CIRCLE, {{104, 56}}, 0, 4.5f, 2.0f, 245, 165},
    {SHAPE_CIRCLE, {{104, 72}}, 0, 4.5f, 2.0f, 245, 165},
    /* Broadcast play triangle inside the screen. */
    {SHAPE_POLYGON, {{46, 52}, {78, 69}, {46, 86}}, 3, 0, 3.0f, 255, 175},
};
_Static_assert(sizeof TV_SHAPES / sizeof TV_SHAPES[0] <= MAX_SHAPES, "the DOA TV shapes exceed MAX_SHAPES");

static void draw_shapes(const Shape *list, int shapes, float squeeze,
    uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE], uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE])
{
    enum { N = QUIT_ICON_SIZE, SS = 4 };
    const float FIT = 0.88f; /* the design's margin, as the other pictures leave */
    static float shape_alpha[N * N], shape_grey[N * N];
    float tops[MAX_SHAPES], bottoms[MAX_SHAPES];
    for (int i = 0; i < shapes; ++i) shape_span(&list[i], &tops[i], &bottoms[i]);
    if (!(squeeze > 0.0f)) squeeze = 1.0f;
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            float a = 0.0f, g = 0.0f;
            for (int sy = 0; sy < SS; ++sy)
                for (int sx = 0; sx < SS; ++sx) {
                    /* A squeezed picture samples the full design wider about its centre. */
                    const Point p = {64.0f + ((float)x + (sx + 0.5f) / SS - 64.0f) / (squeeze * FIT),
                        66.0f + ((float)y + (sy + 0.5f) / SS - 66.0f) / FIT};
                    for (int i = shapes - 1; i >= 0; --i) {
                        const int hit = shape_hit(&list[i], p);
                        if (hit == 0) continue;
                        float value = OUTLINE; /* the pictures' outline grey */
                        if (hit == 2) {
                            const float span = bottoms[i] - tops[i];
                            const float t = span > 0.0f ? (p.y - tops[i]) / span : 0.0f;
                            value = list[i].top + (list[i].bottom - list[i].top) * (t < 0 ? 0 : t > 1 ? 1 : t);
                        }
                        a += 1.0f;
                        g += value;
                        break;
                    }
                }
            shape_alpha[y * N + x] = a / (SS * SS);
            shape_grey[y * N + x] = a > 0.0f ? g / a : 0.0f;
        }
    for (int i = 0; i < N * N; ++i) {
        const float value = shape_grey[i];
        grey[i] = (uint8_t)lrintf(value < 0 ? 0 : value > 255 ? 255 : value);
        alpha[i] = (uint8_t)lrintf(shape_alpha[i] * 255.0f);
    }
}

void recomp_quit_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE])
{
    draw_shapes(SHAPES, (int)(sizeof SHAPES / sizeof SHAPES[0]), squeeze, grey, alpha);
}

void recomp_jukebox_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE])
{
    draw_shapes(JUKEBOX_SHAPES, (int)(sizeof JUKEBOX_SHAPES / sizeof JUKEBOX_SHAPES[0]), squeeze, grey, alpha);
}

void recomp_pc_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE])
{
    draw_shapes(PC_SHAPES, (int)(sizeof PC_SHAPES / sizeof PC_SHAPES[0]), squeeze, grey, alpha);
}

void recomp_battle_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE])
{
    draw_shapes(BATTLE_SHAPES, (int)(sizeof BATTLE_SHAPES / sizeof BATTLE_SHAPES[0]), squeeze, grey, alpha);
}

void recomp_extras_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE])
{
    draw_shapes(EXTRAS_SHAPES, (int)(sizeof EXTRAS_SHAPES / sizeof EXTRAS_SHAPES[0]), squeeze, grey, alpha);
}

void recomp_settings_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE])
{
    draw_shapes(SETTINGS_SHAPES, (int)(sizeof SETTINGS_SHAPES / sizeof SETTINGS_SHAPES[0]), squeeze, grey, alpha);
}

void recomp_tv_icon_draw(float squeeze, uint8_t grey[QUIT_ICON_SIZE * QUIT_ICON_SIZE],
    uint8_t alpha[QUIT_ICON_SIZE * QUIT_ICON_SIZE])
{
    draw_shapes(TV_SHAPES, (int)(sizeof TV_SHAPES / sizeof TV_SHAPES[0]), squeeze, grey, alpha);
}
