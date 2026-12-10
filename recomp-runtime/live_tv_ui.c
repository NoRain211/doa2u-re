/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_tv_ui.h"

#include "game_hud_text.h"
#include "game_state.h"
#include "kernel_abi.h"
#include "live_tv.h"
#include "live_tv_internal.h"
#include "live_tv_shadow.h"
#include "menu_quit.h"
#include "quit_icon.h"
#include "runner_assets.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Native DOA ONLINE main-menu carousel hooks and native 2D match-box screen:
   - Appends a native "DOA TV" icon as the final slot of DOA ONLINE's main-menu
     carousel (0x00128370 / 0x0012acc0 / 0x002ae270), visible immediately to
     the left of Quick Match on entry.
   - Draws a 2x3 grid of translucent match boxes in 640x480 space via
     game_hud_text (layers 3 backdrop, 2 cards, 1 text) when browsing, and a
     compact bottom HUD bar when watching. */

extern void sub_00128370(void);
extern void sub_0012ACC0(void);
extern void sub_002AE270(void);
extern void sub_002A7F80(void);

enum {
    LIVE_CAROUSEL_INIT = 0x00128370u,
    LIVE_CAROUSEL_DRAW = 0x0012acc0u,
    LIVE_MAIN_MENU_UPDATE = 0x002ae270u,
    LIVE_FOOTER_DRAW = 0x002a7f80u,
    CAROUSEL_INIT_METHOD = 0x00127d00u,
    LIVE_CAROUSEL_POLL = 0x0012b330u,
    GET_ONLINE_STATE = 0x0029f7d0u,
    ONLINE_STATE_COMMIT = 0x0029f8f0u,
    UI_SPRITE_GET_RECT = 0x000aa970u,
    UI_DRAW_STATE_RESET = 0x0006baa0u,
    UI_SPRITE_DRAW_PACKED = 0x00075a50u,

    LIVE_CAROUSEL = 0x00df5b20u,
    LIVE_HAS_RECENT = 0x00df5b1cu,      /* u8 */
    LIVE_PAGE_INDEX = 0x00df5828u,      /* s8: g_frontend_live_page_index */
    LIVE_CAROUSEL_ACTIVE = 0x00df5b68u, /* u32 */
    LIVE_CAROUSEL_ITEMS = 0x00df55b8u,  /* 8 x 8-byte packed sprite draw pairs */
    LIVE_CAROUSEL_SCALES = 0x00df5608u, /* f32[8] */
    LIVE_LABEL_PAIR = 0x006e19fcu,      /* u32 sprite_id, u32 packed_xy_layer */
    LIVE_LEAVE_OFFSETS = 0x006e1dccu,   /* s8[5] */
    VIDEO_MODE_FLAGS = 0x00e65a98u,     /* u32: bit 0 = widescreen */
    PAD_PRESSED_BUTTONS = 0x00a94a78u,  /* stride 0x30 */

    UI_SPRITE_ALIGN = 0x0088ee94u,
    UI_SPRITE_ALPHA = 0x008a098cu,
    UI_SPRITE_SCALE_X = 0x008a0990u,
    UI_SPRITE_SCALE_Y = 0x008a0994u,

    TV_LOGICAL_SLOT = 8,

    CARD_TEX_LOG_W = 8, /* 256 */
    CARD_TEX_LOG_H = 7, /* 128 */
    CARD_W = 256,
    CARD_H = 88,
    PANEL_LOG = 4,      /* 16x16 */
    LABEL_LOG_W = 7,    /* 128 */
    LABEL_LOG_H = 5,    /* 32 */
    LABEL_H = 24,
};

static bool ui_installed;
static uint32_t ui_scratch_pair;
static uint32_t ui_tv_desc_utf16;

static float clamp01(float v) { return v < 0.0f ? 0.0f : v > 1.0f ? 1.0f : v; }

static float read_f32(uint32_t addr)
{
    float v = 0.0f;
    memcpy(&v, recomp_memory(addr, sizeof v), sizeof v);
    return v;
}

static void write_f32(uint32_t addr, float v)
{
    memcpy(recomp_memory(addr, sizeof v), &v, sizeof v);
}

static int16_t read_s16(uint32_t addr)
{
    int16_t v = 0;
    memcpy(&v, recomp_memory(addr, sizeof v), sizeof v);
    return v;
}

/* ---- Procedural "DOA TV" slanted label & match-box card sprites -------- */

/* 5x7 uppercase glyphs rendered bold, slanted (0.25 px/row), brightness-ramped
   and drop-shadowed to match DOA ONLINE's native carousel word sprites. */
static const char GLYPH_D[7][6] = {
    "####.", "#...#", "#...#", "#...#", "#...#", "#...#", "####."
};
static const char GLYPH_O[7][6] = {
    ".###.", "#...#", "#...#", "#...#", "#...#", "#...#", ".###."
};
static const char GLYPH_A[7][6] = {
    ".###.", "#...#", "#...#", "#####", "#...#", "#...#", "#...#"
};
static const char GLYPH_T[7][6] = {
    "#####", "..#..", "..#..", "..#..", "..#..", "..#..", "..#.."
};
static const char GLYPH_V[7][6] = {
    "#...#", "#...#", "#...#", "#...#", "#...#", ".#.#.", "..#.."
};

static uint8_t grey_palette_index(uint8_t grey, uint8_t alpha)
{
    if (alpha >= 250u) return (uint8_t)(64u + (grey * 191u + 127u) / 255u);
    const unsigned a = (alpha * 7u + 127u) / 255u;
    return a == 0u ? 0u : (uint8_t)(a * 8u + (grey * 7u + 127u) / 255u);
}

static bool glyph_sample(const char rows[7][6], float gx, float gy)
{
    const int ix = (int)floorf(gx);
    const int iy = (int)floorf(gy);
    if (ix < 0 || ix >= 5 || iy < 0 || iy >= 7) return false;
    return rows[iy][ix] == '#';
}

static void build_tv_label_sprite(unsigned slot)
{
    static const char (*const WORD[])[6] = {GLYPH_D, GLYPH_O, GLYPH_A, NULL, GLYPH_T, GLYPH_V};
    enum { W = 128, H = 32, TOP = 3, CELL_W = 14, CELL_H = 17, ADVANCE = 16, SPACE_ADV = 10 };
    static float body[H][W];
    static float edge[H][W];
    static float shad[H][W];
    static float blur[H][W];
    static uint8_t pixels[H * W];
    memset(body, 0, sizeof body);
    memset(edge, 0, sizeof edge);
    memset(shad, 0, sizeof shad);

    /* Rasterize 4x4 supersampled slanted bold letters. */
    float pen = 10.0f;
    for (size_t i = 0u; i < sizeof WORD / sizeof WORD[0]; ++i) {
        if (WORD[i] == NULL) {
            pen += (float)SPACE_ADV;
            continue;
        }
        for (int y = 0; y < LABEL_H; ++y) {
            for (int x = 0; x < W; ++x) {
                float cov = 0.0f;
                for (int sy = 0; sy < 4; ++sy) {
                    for (int sx = 0; sx < 4; ++sx) {
                        const float px = (float)x + ((float)sx + 0.5f) * 0.25f;
                        const float py = (float)y + ((float)sy + 0.5f) * 0.25f;
                        const float slant = 0.25f * (float)(LABEL_H - 1 - py);
                        const float lx = px - slant - pen;
                        const float ly = py - (float)TOP;
                        if (lx < -0.4f || lx > (float)CELL_W + 0.4f || ly < -0.4f || ly > (float)CELL_H + 0.4f)
                            continue;
                        const float gx = lx * (5.0f / (float)CELL_W);
                        const float gy = ly * (7.0f / (float)CELL_H);
                        /* Slight bold expansion in both axes matches DOA2U's heavy menu serif weight. */
                        if (glyph_sample(WORD[i], gx, gy) || glyph_sample(WORD[i], gx - 0.18f, gy) ||
                            glyph_sample(WORD[i], gx, gy - 0.12f))
                            cov += 1.0f;
                    }
                }
                if (cov > 0.0f) {
                    const float c = cov / 16.0f;
                    if (c > body[y][x]) body[y][x] = c;
                }
            }
        }
        pen += (float)ADVANCE;
    }

    /* 1.5 px dark outline + 3 px down blurred drop shadow. */
    for (int y = 0; y < LABEL_H; ++y) {
        for (int x = 0; x < W; ++x) {
            float m = 0.0f;
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    if (dx * dx + dy * dy > 3) continue;
                    const int ny = y + dy, nx = x + dx;
                    if (ny >= 0 && ny < LABEL_H && nx >= 0 && nx < W && body[ny][nx] > m) m = body[ny][nx];
                }
            }
            edge[y][x] = m;
        }
    }
    for (int y = 3; y < H; ++y)
        for (int x = 0; x < W; ++x)
            shad[y][x] = edge[y - 3][x];
    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                float s = 0.0f;
                for (int d = -2; d <= 2; ++d)
                    if (x + d >= 0 && x + d < W) s += shad[y][x + d];
                blur[y][x] = s / 5.0f;
            }
        }
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                float s = 0.0f;
                for (int d = -2; d <= 2; ++d)
                    if (y + d >= 0 && y + d < H) s += blur[y + d][x];
                shad[y][x] = s / 5.0f;
            }
        }
    }

    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            const float b = body[y][x];
            const float e = edge[y][x];
            const float ramp = 0.66f + 0.34f * clamp01((float)(x - 8) / 56.0f);
            const float vert = 1.0f - 0.14f * clamp01((float)(y - TOP) / (float)CELL_H);
            if (b > 0.02f || e > 0.02f) {
                const float g = b * (255.0f * ramp * vert) + (1.0f - b) * 38.0f;
                const float a = e > b ? e : b;
                pixels[y * W + x] = grey_palette_index((uint8_t)lrintf(g > 255.0f ? 255.0f : g),
                    (uint8_t)lrintf(clamp01(a) * 255.0f));
            } else if (shad[y][x] > 0.02f) {
                pixels[y * W + x] = grey_palette_index(28u, (uint8_t)lrintf(clamp01(shad[y][x] * 0.45f) * 255.0f));
            } else {
                pixels[y * W + x] = 0u;
            }
        }
    }
    const int width = (int)pen + 10 < W ? (int)pen + 10 : W;
    recomp_runner_sprite_pixels(slot, pixels);
    recomp_runner_sprite_size(slot, width, LABEL_H);
}

static uint32_t build_card_palette(void)
{
    uint32_t colours = 0u;
    const uint32_t pal = recomp_runner_palette(&colours);
    *recomp_memory_u32(colours + 0u) = 0x00000000u; /* transparent */
    /* Unselected card ramp (indices 1..31): dark slate-navy body + steel border. */
    *recomp_memory_u32(colours + 4u * 1u) = 0xf0060a12u; /* outer shadow border */
    *recomp_memory_u32(colours + 4u * 2u) = 0xe8405c7eu; /* subtle steel border */
    *recomp_memory_u32(colours + 4u * 3u) = 0xec1b2b44u; /* top header bar */
    *recomp_memory_u32(colours + 4u * 4u) = 0xdc0f1826u; /* card body top */
    *recomp_memory_u32(colours + 4u * 5u) = 0xdc0b121eu; /* card body bottom */
    *recomp_memory_u32(colours + 4u * 6u) = 0xe0253a58u; /* inner divider line */
    /* Selected card ramp (indices 10..19): bright midnight-blue + vivid cyan glow. */
    *recomp_memory_u32(colours + 4u * 10u) = 0xf4081424u; /* outer bezel */
    *recomp_memory_u32(colours + 4u * 11u) = 0xff62dcffu; /* bright cyan border */
    *recomp_memory_u32(colours + 4u * 12u) = 0xf0244670u; /* highlighted header bar */
    *recomp_memory_u32(colours + 4u * 13u) = 0xea162c4au; /* selected body top */
    *recomp_memory_u32(colours + 4u * 14u) = 0xea102038u; /* selected body bottom */
    *recomp_memory_u32(colours + 4u * 15u) = 0xff3cb6f0u; /* top accent stripe */
    *recomp_memory_u32(colours + 4u * 16u) = 0xe03a6a9au; /* inner divider line */
    return pal;
}

static void build_card_sprite(unsigned slot, bool selected)
{
    enum { TW = 1 << CARD_TEX_LOG_W, TH = 1 << CARD_TEX_LOG_H };
    static uint8_t pixels[TW * TH];
    memset(pixels, 0, sizeof pixels);
    const uint8_t c_outer = selected ? 10u : 1u;
    const uint8_t c_border = selected ? 11u : 2u;
    const uint8_t c_head = selected ? 12u : 3u;
    const uint8_t c_top = selected ? 13u : 4u;
    const uint8_t c_bot = selected ? 14u : 5u;
    const uint8_t c_accent = selected ? 15u : 2u;
    const uint8_t c_div = selected ? 16u : 6u;
    const int bw = selected ? 2 : 1;

    for (int y = 0; y < CARD_H; ++y) {
        for (int x = 0; x < CARD_W; ++x) {
            /* Chamfered 3 px corners matching DOA2U's sleek tech menus. */
            const int dx = x < 3 ? 3 - x : (x >= CARD_W - 3 ? x - (CARD_W - 4) : 0);
            const int dy = y < 3 ? 3 - y : (y >= CARD_H - 3 ? y - (CARD_H - 4) : 0);
            if (dx + dy > 3) continue;

            uint8_t idx;
            if (x == 0 || x == CARD_W - 1 || y == 0 || y == CARD_H - 1 || dx + dy == 3) {
                idx = c_outer;
            } else if (x <= bw || x >= CARD_W - 1 - bw || y <= bw || y >= CARD_H - 1 - bw) {
                idx = c_border;
            } else if (selected && y <= bw + 2) {
                idx = c_accent;
            } else if (y < 27) {
                idx = c_head;
            } else if (y == 27) {
                idx = c_div;
            } else {
                idx = y < 58 ? c_top : c_bot;
            }
            pixels[y * TW + x] = idx;
        }
    }
    recomp_runner_sprite_pixels(slot, pixels);
    recomp_runner_sprite_size(slot, CARD_W, CARD_H);
}

static void build_panel_sprite(unsigned slot)
{
    enum { N = 1 << PANEL_LOG };
    uint8_t pixels[N * N];
    memset(pixels, 255, sizeof pixels); /* opaque white index in picture_palette */
    recomp_runner_sprite_pixels(slot, pixels);
    recomp_runner_sprite_size(slot, N, N);
}

/* ---- Native 2D drawing: DOA TV match boxes & watching HUD bar ---------- */

static void draw_rect(int x, int y, int w, int h, uint32_t argb, uint8_t layer)
{
    /* 16x16 white sprite scaled to w x h in 640x480 space (x uses 9/8 -> 720 layer). */
    const float sx = ((float)w * 9.0f / 8.0f) / 16.0f;
    const float sy = (float)h / 16.0f;
    recomp_hud_sprite_draw_ex(recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_TV_PANEL),
        x, y, sx, sy, argb, layer);
}

static void draw_text_ex(const char *text, int x, int y, uint32_t argb, float scale,
    RecompHudTextHAlign align, uint8_t layer)
{
    if (text == NULL || text[0] == '\0') return;
    RecompHudTextStyle st;
    recomp_hud_text_style(&st);
    st.label = argb;
    st.scale = scale;
    st.align = (uint8_t)align;
    st.layer = layer;
    recomp_hud_text_draw(text, x, y, RECOMP_HUD_TEXT_LABEL, &st);
}

/* The fighters' ids as hit_voice.c and story_roster.c name them. */
static const char *character_name(uint8_t id)
{
    static const char *const names[25] = {
        [0] = "Zack", [1] = "Tina", [2] = "Jann Lee", [3] = "Ein", [4] = "Ryu", [5] = "Kasumi",
        [6] = "Gen Fu", [7] = "Helena", [8] = "Leon", [9] = "Bass", [12] = "Leifang", [13] = "Ayane",
        [17] = "Tengu", [21] = "Hitomi", [24] = "Bayman",
    };
    return id < 25u && names[id] != NULL ? names[id] : "";
}

/* One side's life bar, filling from the box's outer edge as the fight HUD's do. */
static void draw_life_bar(int x, int y, int w, const RecompLiveTvScore *s, unsigned side)
{
    draw_rect(x, y, w, 5, 0xc0202838u, 1u);
    const int life = s->life[side] > 0 ? s->life[side] : 0;
    if (s->max_life[side] == 0u || life == 0) return;
    int fill = (int)((long)w * life / s->max_life[side]);
    if (fill > w) fill = w;
    draw_rect(side == 0u ? x : x + w - fill, y, fill, 5, 0xffffd040u, 1u);
}

static void format_match_title(const RecompLiveTvRow *r, char *out, size_t cap)
{
    const bool fight = (r->flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u;
    if (fight && r->fighter0[0] != '\0' && r->fighter1[0] != '\0') {
        snprintf(out, cap, "%.11s vs %.11s", r->fighter0, r->fighter1);
    } else if (r->session.host.gamertag[0] != '\0') {
        snprintf(out, cap, "%.24s", r->session.host.gamertag);
    } else {
        snprintf(out, cap, "Public Lobby");
    }
}

static void draw_browser_screen(const RecompLiveTvUiSnapshot *snap)
{
    /* Dimmed scrim below DOA ONLINE's top banner (y=66..480) so the game's
       native DOA ONLINE / DEAD OR ALIVE ULTIMATE header stays crisp on top. */
    draw_rect(0, 66, 640, 414, 0xc8060b14u, 3u);

    /* Sub-header band cleanly below y=66. */
    draw_rect(36, 74, 568, 30, 0xec101c30u, 2u);
    draw_rect(36, 103, 568, 2, 0xff46b8f0u, 2u);
    draw_text_ex("DOA TV", 50, 79, 0xff6ee0ffu, 0.96f, RECOMP_HUD_TEXT_LEFT, 1u);
    draw_text_ex("LIVE PUBLIC MATCHES", 126, 81, 0xffeef4ffu, 0.80f, RECOMP_HUD_TEXT_LEFT, 1u);

    if (snap->show_notice) {
        draw_text_ex(snap->notice, 590, 81, 0xffffd268u, 0.78f, RECOMP_HUD_TEXT_RIGHT, 1u);
    } else {
        char count_buf[40];
        if (snap->row_count == 0u && snap->list_loading) snprintf(count_buf, sizeof count_buf, "SEARCHING...");
        else snprintf(count_buf, sizeof count_buf, "%u LIVE", (unsigned)snap->row_count);
        draw_text_ex(count_buf, 590, 81, 0xffa8d4f8u, 0.80f, RECOMP_HUD_TEXT_RIGHT, 1u);
    }

    if (snap->row_count == 0u) {
        draw_rect(120, 192, 400, 104, 0xe4101b2cu, 2u);
        draw_rect(120, 192, 400, 2, 0xff4678a8u, 2u);
        draw_text_ex(snap->list_loading ? "Searching for live lobbies..."
                                        : "No public matches online right now.",
            320, 218, 0xffe8f0ffu, 0.90f, RECOMP_HUD_TEXT_CENTRE, 1u);
        draw_text_ex("Start a public lobby or press X to refresh",
            320, 250, 0xff9ab4d4u, 0.78f, RECOMP_HUD_TEXT_CENTRE, 1u);
    } else {
        /* 2 columns x 3 rows of native match boxes (6 per page, y=114..394). */
        const int per_page = 6;
        const int page = snap->selected_row >= 0 ? snap->selected_row / per_page : 0;
        const int first = page * per_page;
        const int base_y = 114;
        const int row_step = 96;
        const int col_x[2] = {46, 338};

        for (int slot = 0; slot < per_page; ++slot) {
            const int idx = first + slot;
            if (idx >= (int)snap->row_count) break;
            const RecompLiveTvRow *r = &snap->rows[idx];
            const bool sel = idx == snap->selected_row;
            const int cx = col_x[slot & 1];
            const int cy = base_y + (slot / 2) * row_step;

            const uint32_t card_sprite = recomp_runner_sprite_id(
                sel ? RECOMP_RUNNER_SPRITE_TV_CARD_SEL : RECOMP_RUNNER_SPRITE_TV_CARD);
            recomp_hud_sprite_draw_ex(card_sprite, cx, cy, 9.0f / 8.0f, 1.0f, 0xffffffffu, 2u);

            const bool fight = (r->flags & RECOMP_LIVE_TV_FLAG_IN_FIGHT) != 0u;
            const uint32_t cur = r->session.slots[0] + r->session.slots[2];
            const uint32_t cap = cur + r->session.slots[1] + r->session.slots[3];
            const bool full = r->session.slots[1] == 0u;

            /* Top strip: LIVE FIGHT / IN LOBBY badge + viewer count. */
            draw_text_ex(fight ? "LIVE FIGHT" : "IN LOBBY", cx + 12, cy + 6,
                fight ? 0xffff6666u : 0xff62e8a8u, 0.75f, RECOMP_HUD_TEXT_LEFT, 1u);
            char viewers[24];
            snprintf(viewers, sizeof viewers, "%u WATCHING", (unsigned)r->spectator_count);
            draw_text_ex(viewers, cx + 244, cy + 6, 0xffbfd4f0u, 0.72f, RECOMP_HUD_TEXT_RIGHT, 1u);

            /* Main line: Fighter0 vs Fighter1 (when fighting) or Host gamertag. */
            char title[40];
            format_match_title(r, title, sizeof title);
            const bool score = fight && r->has_score;
            draw_text_ex(title, cx + 12, score ? cy + 22 : cy + 33, sel ? 0xffffffffu : 0xffdde8f8u,
                score ? 0.80f : 0.88f, RECOMP_HUD_TEXT_LEFT, 1u);
            if (score) {
                /* Scoreboard: characters and round timer, then both life bars. */
                draw_text_ex(character_name(r->score.character[0]), cx + 12, cy + 38, 0xffbfe4ffu, 0.68f,
                    RECOMP_HUD_TEXT_LEFT, 1u);
                draw_text_ex(character_name(r->score.character[1]), cx + 244, cy + 38, 0xffbfe4ffu, 0.68f,
                    RECOMP_HUD_TEXT_RIGHT, 1u);
                char timer[8];
                snprintf(timer, sizeof timer, "%u", (unsigned)r->score.timer);
                draw_text_ex(timer, cx + 128, cy + 38, 0xffffffffu, 0.72f, RECOMP_HUD_TEXT_CENTRE, 1u);
                draw_life_bar(cx + 12, cy + 54, 104, &r->score, 0u);
                draw_life_bar(cx + 140, cy + 54, 104, &r->score, 1u);
            }

            /* Bottom strip: slot count + action callout. */
            char slots[32];
            snprintf(slots, sizeof slots, "%u/%u %s", cur, cap, full ? "FULL" : "OPEN");
            draw_text_ex(slots, cx + 12, cy + 62, full ? 0xffffbe58u : 0xff78f098u, 0.76f,
                RECOMP_HUD_TEXT_LEFT, 1u);

            if (sel) {
                draw_text_ex("A: WATCH", cx + 244, cy + 62, 0xff6ee0ffu, 0.76f, RECOMP_HUD_TEXT_RIGHT, 1u);
            } else if (full) {
                draw_text_ex("WAITLIST", cx + 244, cy + 62, 0xff98adc8u, 0.72f, RECOMP_HUD_TEXT_RIGHT, 1u);
            }
        }

        const int total_pages = ((int)snap->row_count + per_page - 1) / per_page;
        if (total_pages > 1) {
            char pg[24];
            snprintf(pg, sizeof pg, "PAGE %d / %d", page + 1, total_pages);
            draw_text_ex(pg, 320, 398, 0xff9ec4e8u, 0.74f, RECOMP_HUD_TEXT_CENTRE, 1u);
        }
    }

    /* Footer hint bar (native 0x2a7f80 footer is suppressed while browsing). */
    draw_rect(36, 418, 568, 34, 0xec101c30u, 2u);
    draw_rect(36, 418, 568, 1, 0xff3b5b80u, 2u);
    draw_text_ex("D-PAD Select    A Watch Match    X Refresh    B Back",
        320, 427, 0xffd8e8ffu, 0.82f, RECOMP_HUD_TEXT_CENTRE, 1u);
}

static void draw_watching_hud(const RecompLiveTvUiSnapshot *snap)
{
    if (snap->overlay_hidden && snap->offer_seconds == 0u && !snap->show_notice && !snap->join_after_match)
        return;

    draw_rect(22, 412, 596, 52, 0xdc0a1220u, 2u);
    draw_rect(22, 412, 596, 2, snap->offer_seconds != 0u ? 0xffffd84du : 0xff46b8f0u, 2u);

    /* Line 1 left: DOA TV badge + match status + host/fighters + viewer count. */
    char head[96];
    if (snap->in_fight && snap->fighter0[0] != '\0' && snap->fighter1[0] != '\0') {
        snprintf(head, sizeof head, "DOA TV  [LIVE] %.12s vs %.12s  (%u watching)",
            snap->fighter0, snap->fighter1, (unsigned)snap->watch_viewers);
    } else {
        snprintf(head, sizeof head, "DOA TV  [%s] %.16s  (%u watching)",
            snap->in_fight ? "LIVE FIGHT" : "IN LOBBY",
            snap->host_name[0] != '\0' ? snap->host_name : "Lobby",
            (unsigned)snap->watch_viewers);
    }
    draw_text_ex(head, 34, 418, 0xffeef6ffu, 0.80f, RECOMP_HUD_TEXT_LEFT, 1u);

    /* Line 1 right: live status callout. */
    char badge[64];
    uint32_t badge_col = 0xff6ee0ffu;
    if (snap->offer_seconds != 0u) {
        snprintf(badge, sizeof badge, "SLOT OPEN! (%us)", (unsigned)snap->offer_seconds);
        badge_col = 0xffffd84du;
    } else if (snap->join_after_match) {
        snprintf(badge, sizeof badge, "JOIN IN LOBBY: ON");
        badge_col = 0xff68f090u;
    } else if (snap->waitlist_pos != 0u) {
        snprintf(badge, sizeof badge, "WAITLIST #%u", (unsigned)snap->waitlist_pos);
        badge_col = 0xffffbe58u;
    } else if (snap->show_notice) {
        snprintf(badge, sizeof badge, "%.36s", snap->notice);
        badge_col = 0xff9ee0ffu;
    } else {
        badge[0] = '\0';
    }
    if (badge[0] != '\0')
        draw_text_ex(badge, 606, 418, badge_col, 0.80f, RECOMP_HUD_TEXT_RIGHT, 1u);

    /* Line 2: context-sensitive controls hint. */
    const char *hint;
    if (snap->offer_seconds != 0u) {
        hint = "A Join Lobby Now    B Decline Slot Offer";
    } else if (snap->in_fight) {
        hint = snap->join_after_match
            ? "A Cancel Join-in-Lobby    LB/RB Switch    Back Hide    B Match List"
            : "A Join When Back in Lobby    LB/RB Switch    Back Hide    B Match List";
    } else if (snap->open_now) {
        hint = "A Join Lobby Now    LB/RB Switch    Back Hide    B Match List";
    } else if (snap->waitlist_pos != 0u) {
        hint = "A Leave Waitlist    LB/RB Switch    Back Hide    B Match List";
    } else {
        hint = "A Join Waitlist    LB/RB Switch    Back Hide    B Match List";
    }
    draw_text_ex(hint, 34, 441, 0xffb8d4f4u, 0.74f, RECOMP_HUD_TEXT_LEFT, 1u);
}

static void tv_ui_draw(void)
{
    if (!ui_installed) return;
    RecompLiveTvUiSnapshot snap;
    recomp_live_tv_ui_snapshot(&snap);
    if (snap.mode == RECOMP_LIVE_TV_BROWSER) draw_browser_screen(&snap);
    else if (snap.mode == RECOMP_LIVE_TV_WATCHING) draw_watching_hud(&snap);
}

/* ---- Native DOA ONLINE carousel hooks (0x128370, 0x12acc0, 0x2ae270) --- */

static void tv_live_carousel_init(void)
{
    sub_00128370();
    if (!ui_installed || !recomp_live_tv_guest_ready()) return;

    const uint8_t has_recent = *recomp_memory(LIVE_HAS_RECENT, 1u);
    const uint32_t total = (uint32_t)(7u + (has_recent != 0u ? 1u : 0u) + 1u);
    const uint32_t initial = (uint32_t)*recomp_memory(LIVE_PAGE_INDEX, 1u);

    /* Preserve the timing fields 0x128370 wrote after frontend_carousel_init. */
    const uint32_t saved_00 = *recomp_memory_u32(LIVE_CAROUSEL + 0x00u);
    const uint32_t saved_04 = *recomp_memory_u32(LIVE_CAROUSEL + 0x04u);
    const uint32_t saved_0c = *recomp_memory_u32(LIVE_CAROUSEL + 0x0cu);
    const uint32_t saved_ecx = recomp_runtime.registers.ecx;

    recomp_runtime.registers.ecx = LIVE_CAROUSEL;
    const uint32_t args[5] = {initial < total ? initial : 0u, total, 5u, 0x78u, 1u};
    kernel_call_guest(CAROUSEL_INIT_METHOD, args, 5u);

    recomp_runtime.registers.ecx = saved_ecx;
    *recomp_memory_u32(LIVE_CAROUSEL + 0x00u) = saved_00;
    *recomp_memory_u32(LIVE_CAROUSEL + 0x04u) = saved_04;
    *recomp_memory_u32(LIVE_CAROUSEL + 0x0cu) = saved_0c;
    *recomp_memory_u32(LIVE_CAROUSEL_ACTIVE) = 1u;
}

static uint32_t live_slot_label(int slot, bool has_recent)
{
    static const uint32_t NO_RECENT[7] = {0x8001cu, 0x8001du, 0x8001eu, 0x8001fu, 0x80021u, 0x80022u, 0x80023u};
    static const uint32_t WITH_RECENT[8] = {0x8001cu, 0x8001du, 0x8001eu, 0x8001fu, 0x80020u, 0x80021u, 0x80022u, 0x80023u};
    const int native_count = has_recent ? 8 : 7;
    if (slot == native_count) return recomp_runner_sprite_id(RECOMP_RUNNER_SPRITE_TV_LABEL);
    if (slot < 0 || slot >= native_count) return 0u;
    return has_recent ? WITH_RECENT[slot] : NO_RECENT[slot];
}

static uint32_t live_slot_icon(int slot, bool has_recent, bool widescreen)
{
    static const uint32_t WIDE_NO[7] = {0x80019u, 0x80018u, 0x80015u, 0x80016u, 0x80017u, 0x8001au, 0x8001bu};
    static const uint32_t WIDE_YES[8] = {0x80019u, 0x80018u, 0x80015u, 0x80016u, 0x80014u, 0x80017u, 0x8001au, 0x8001bu};
    static const uint32_t STD_NO[7] = {0x80011u, 0x80010u, 0x8000du, 0x8000eu, 0x8000fu, 0x80012u, 0x80013u};
    static const uint32_t STD_YES[8] = {0x80011u, 0x80010u, 0x8000du, 0x8000eu, 0x8000cu, 0x8000fu, 0x80012u, 0x80013u};
    const int native_count = has_recent ? 8 : 7;
    if (slot == native_count)
        return recomp_runner_sprite_id(widescreen ? RECOMP_RUNNER_SPRITE_TV_WIDE : RECOMP_RUNNER_SPRITE_TV_PICTURE);
    if (slot < 0 || slot >= native_count) return 0u;
    if (widescreen) return has_recent ? WIDE_YES[slot] : WIDE_NO[slot];
    return has_recent ? STD_YES[slot] : STD_NO[slot];
}

static void tv_live_carousel_draw(void)
{
    if (!ui_installed) {
        sub_0012ACC0();
        return;
    }
    if (recomp_live_tv_mode() == RECOMP_LIVE_TV_BROWSER) {
        kernel_return_caller_cleanup(0u);
        return;
    }

    const uint32_t menu_state = kernel_arg(1u);
    const int visible = (int)*recomp_memory_u32(LIVE_CAROUSEL + 0x30u);
    const int stride = (int)*recomp_memory_u32(LIVE_CAROUSEL + 0x34u);
    const int total_items = (int)*recomp_memory_u32(LIVE_CAROUSEL + 0x38u);
    if (visible <= 0 || stride <= 0 || total_items <= 0) {
        sub_0012ACC0();
        return;
    }

    const bool scrolling = *recomp_memory(LIVE_CAROUSEL + 0x41u, 1u) != 0u;
    const int draw_count = visible + (scrolling ? 1 : 0);
    const int scroll_px = (int)*recomp_memory_u32(LIVE_CAROUSEL + 0x18u);
    const int base_idx = scroll_px / stride;
    const int first_item = ((base_idx % total_items) + total_items) % total_items;
    const int start_x = (stride * base_idx - scroll_px) + 0x38;
    const int center_x = (visible / 2) * stride + 0x38;

    const bool has_recent = *recomp_memory(LIVE_HAS_RECENT, 1u) != 0u;
    const bool widescreen = (*recomp_memory_u32(VIDEO_MODE_FLAGS) & 1u) != 0u;
    const int selected_idx = (int)(int8_t)*recomp_memory(menu_state + 0x190u, 1u);

    const float scale_slope = read_f32(0x00414584u);
    const float min_scale = read_f32(0x003c2c10u);
    const float half = read_f32(0x003c1a40u);
    const float base_y = read_f32(0x00442158u);

    int item = first_item;
    for (int i = 0; i < draw_count && i < 8; ++i) {
        item = ((item % total_items) + total_items) % total_items;
        const int x = i * stride + start_x;
        const int dist = x >= center_x ? x - center_x : center_x - x;
        float sc = 1.0f - (float)dist * scale_slope;
        if (sc > 1.0f) sc = 1.0f;
        if (sc < min_scale) sc = min_scale;
        write_f32(LIVE_CAROUSEL_SCALES + (uint32_t)i * 4u, sc);

        if (item == selected_idx)
            *recomp_memory_u32(LIVE_LABEL_PAIR) = live_slot_label(item, has_recent);

        const uint32_t icon_id = live_slot_icon(item, has_recent, widescreen);
        const uint32_t pair_addr = LIVE_CAROUSEL_ITEMS + (uint32_t)i * 8u;
        *recomp_memory_u32(pair_addr) = icon_id;

        const uint32_t rect_arg[1] = {icon_id};
        kernel_call_guest(UI_SPRITE_GET_RECT, rect_arg, 1u);
        const uint32_t rect_ptr = recomp_runtime.registers.eax;
        int draw_x = x;
        int draw_y = (int)base_y;
        if (rect_ptr != 0u) {
            const int w = (int)read_s16(rect_ptr + 4u) - (int)read_s16(rect_ptr + 0u);
            const int h = (int)read_s16(rect_ptr + 6u) - (int)read_s16(rect_ptr + 2u);
            draw_x = (int)((float)w * (1.0f - sc) * half + (float)x);
            draw_y = (int)((float)h * (1.0f - sc) * half + base_y);
        }
        const uint32_t packed = ((uint32_t)draw_x & 0xfffu) | (((uint32_t)draw_y & 0xfffu) << 12) | (4u << 24);
        *recomp_memory_u32(pair_addr + 4u) = packed;
        ++item;
    }

    const int anim_state = (int)*recomp_memory_u32(LIVE_CAROUSEL + 0x08u);
    const int16_t step = read_s16(LIVE_CAROUSEL + 0x2cu);
    const int16_t anim_total = read_s16(LIVE_CAROUSEL + 0x2eu);
    float fade = anim_total > 0 ? clamp01((float)step / (float)anim_total) : 1.0f;
    if (anim_state == 6 || anim_state == 7) fade = 1.0f - fade;

    kernel_call_guest(UI_DRAW_STATE_RESET, NULL, 0u);

    if (anim_state == 5 || anim_state == 6 || anim_state == 7) {
        const int mid = visible / 2;
        const int spread = (int)*recomp_memory_u32(LIVE_CAROUSEL + 0x1cu);
        for (int i = 0; i < visible && i < 8; ++i) {
            const uint32_t pair_addr = LIVE_CAROUSEL_ITEMS + (uint32_t)i * 8u;
            const uint32_t icon_id = *recomp_memory_u32(pair_addr);
            const uint32_t packed = *recomp_memory_u32(pair_addr + 4u);
            int px = (int)(packed << 20) >> 20;
            const uint32_t py = (packed >> 12) & 0xfffu;
            const uint32_t layer = (packed >> 24) & 0xffu;

            write_f32(UI_SPRITE_SCALE_X, min_scale);
            write_f32(UI_SPRITE_SCALE_Y, min_scale);
            write_f32(UI_SPRITE_ALPHA, half);
            if (i == mid) {
                write_f32(UI_SPRITE_SCALE_X, 1.0f);
                write_f32(UI_SPRITE_SCALE_Y, 1.0f);
                write_f32(UI_SPRITE_ALPHA, fade);
                if (*recomp_memory_u32(LIVE_LABEL_PAIR) != 0x70015u) {
                    *recomp_memory(UI_SPRITE_ALIGN, 1u) = 1u;
                    const uint32_t lbl_arg[1] = {LIVE_LABEL_PAIR};
                    kernel_call_guest(UI_SPRITE_DRAW_PACKED, lbl_arg, 1u);
                    *recomp_memory(UI_SPRITE_ALIGN, 1u) = 0u;
                }
            } else {
                const int8_t dir = (int8_t)*recomp_memory(LIVE_LEAVE_OFFSETS + (uint32_t)i, 1u);
                px += (int)dir * spread;
            }
            *recomp_memory_u32(ui_scratch_pair) = icon_id;
            *recomp_memory_u32(ui_scratch_pair + 4u) = ((uint32_t)px & 0xfffu) | (py << 12) | (layer << 24);
            const uint32_t draw_arg[1] = {ui_scratch_pair};
            kernel_call_guest(UI_SPRITE_DRAW_PACKED, draw_arg, 1u);
        }
    } else {
        item = first_item;
        for (int i = 0; i < draw_count && i < 8; ++i) {
            item = ((item % total_items) + total_items) % total_items;
            if (i * stride + start_x < stride * visible + 0x38) {
                write_f32(UI_SPRITE_ALPHA, half);
                if (item == selected_idx) {
                    write_f32(UI_SPRITE_ALPHA, 1.0f);
                    *recomp_memory(UI_SPRITE_ALIGN, 1u) = 1u;
                    if (*recomp_memory_u32(LIVE_LABEL_PAIR) != 0x70015u) {
                        const uint32_t lbl_arg[1] = {LIVE_LABEL_PAIR};
                        kernel_call_guest(UI_SPRITE_DRAW_PACKED, lbl_arg, 1u);
                    }
                }
                const float sc = read_f32(LIVE_CAROUSEL_SCALES + (uint32_t)i * 4u);
                write_f32(UI_SPRITE_SCALE_X, sc);
                write_f32(UI_SPRITE_SCALE_Y, sc);
                *recomp_memory(UI_SPRITE_ALIGN, 1u) = 0u;
                const uint32_t draw_arg[1] = {LIVE_CAROUSEL_ITEMS + (uint32_t)i * 8u};
                kernel_call_guest(UI_SPRITE_DRAW_PACKED, draw_arg, 1u);
                write_f32(UI_SPRITE_SCALE_X, 1.0f);
                write_f32(UI_SPRITE_SCALE_Y, 1.0f);
            }
            ++item;
        }
    }

    write_f32(UI_SPRITE_ALPHA, 1.0f);
    kernel_return_caller_cleanup(0u);
}

static void tv_live_main_menu_update(void)
{
    if (!ui_installed) {
        sub_002AE270();
        return;
    }
    if (recomp_live_tv_mode() != RECOMP_LIVE_TV_IDLE) {
        kernel_return_caller_cleanup(1u);
        return;
    }

    const uint32_t ctx = kernel_arg(1u);
    /* Let the native function handle the logoff confirmation dialog (substate != 0). */
    if (*recomp_memory_u32(ctx + 0xd0u) != 0u) {
        sub_002AE270();
        return;
    }

    kernel_call_guest(GET_ONLINE_STATE, NULL, 0u);
    if (recomp_runtime.registers.eax == 0xdu) kernel_call_guest(ONLINE_STATE_COMMIT, NULL, 0u);

    kernel_call_guest(LIVE_CAROUSEL_POLL, NULL, 0u);
    if (recomp_runtime.registers.eax != 0u) recomp_live_tv_play_ui_sfx(TV_SFX_MOVE);

    /* Keep logical cursor (0..8, skipping 4 when !has_recent) locked to the carousel's visual index. */
    const bool has_recent = *recomp_memory(ctx + 0xd5u, 1u) != 0u;
    const uint8_t visual = *recomp_memory(LIVE_PAGE_INDEX, 1u);
    uint8_t logical = visual;
    if (!has_recent && visual >= 4u) logical = (uint8_t)(visual + 1u);
    if (logical > TV_LOGICAL_SLOT) logical = TV_LOGICAL_SLOT;
    *recomp_memory(ctx + 0xd4u, 1u) = logical;

    const bool input_ready = *recomp_memory(ctx + 0x97u, 1u) >= 8u && *recomp_memory(ctx + 0x98u, 1u) == 0u;
    const uint32_t pad_idx = *recomp_memory_u32(ctx + 0x90u);
    const uint32_t pressed = input_ready ? *recomp_memory_u32(PAD_PRESSED_BUTTONS + pad_idx * 0x30u) : 0u;

    if ((pressed & 0x110u) != 0u) {
        *recomp_memory(ctx + 0x97u, 1u) = 0u;
        recomp_live_tv_play_ui_sfx(TV_SFX_CONFIRM);
        if (logical == TV_LOGICAL_SLOT) {
            recomp_live_tv_open_browser();
            kernel_return_caller_cleanup(1u);
            return;
        }
        static const uint32_t TARGET_PAGES[8] = {4u, 5u, 6u, 7u, 11u, 16u, 18u, 20u};
        *recomp_memory_u32(ctx + 0x84u) = TARGET_PAGES[logical];
        *recomp_memory_u32(ctx + 0x88u) = 1u;
        *recomp_memory(ctx + 0x98u, 1u) = 0x1eu;
        *recomp_memory(ctx + 0x9au, 1u) = 1u;
        const int8_t depth = (int8_t)*recomp_memory(ctx + 0x96u, 1u);
        if (depth >= 0) {
            const int32_t cur_page = (int32_t)*recomp_memory_u32(ctx + (uint32_t)depth * 4u);
            if (cur_page >= 0 && cur_page < 0x1b && cur_page != 0x1c) {
                const uint32_t leave_fn = *recomp_memory_u32(TV_LIVE_PAGE_TABLE + (uint32_t)cur_page * 20u + 0x0cu);
                if (leave_fn != 0u) {
                    const uint32_t arg[1] = {ctx};
                    kernel_call_guest(leave_fn, arg, 1u);
                }
            }
        }
        kernel_return_caller_cleanup(1u);
        return;
    }

    if ((pressed & 0x220u) != 0u) {
        recomp_live_tv_play_ui_sfx(TV_SFX_CANCEL);
        *recomp_memory_u32(ctx + 0xd0u) = 1u;
    }
    kernel_return_caller_cleanup(1u);
}

/* 0x002a7f80 draws DOA ONLINE's bottom description text and (A)/(B)/(Y) button
   legend. Suppress it while DOA TV owns the footer (browser / watching), and
   supply DOA TV's own description when the DOA TV carousel icon is focused. */
static void tv_live_footer_draw(void)
{
    if (!ui_installed) {
        sub_002A7F80();
        return;
    }
    const RecompLiveTvMode mode = recomp_live_tv_mode();
    if (mode != RECOMP_LIVE_TV_IDLE) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    if (ui_tv_desc_utf16 != 0u && recomp_live_tv_guest_ready()) {
        RecompGameLiveScreen screen;
        recomp_game_live_screen(&screen);
        if (screen.live_page == TV_PAGE_MAIN_MENU &&
            *recomp_memory_u32(TV_LIVE_PAGES + 0xd0u) == 0u &&
            *recomp_memory(TV_LIVE_PAGES + 0xd4u, 1u) == TV_LOGICAL_SLOT) {
            const uint32_t arg1_addr = recomp_runtime.registers.esp + 4u;
            const uint32_t saved_arg1 = *recomp_memory_u32(arg1_addr);
            *recomp_memory_u32(arg1_addr) = ui_tv_desc_utf16;
            sub_002A7F80();
            *recomp_memory_u32(arg1_addr) = saved_arg1;
            return;
        }
    }
    sub_002A7F80();
}

/* ---- Install & manual lookup ------------------------------------------- */

void recomp_live_tv_ui_install(uint32_t picture_palette)
{
    static const char TV_DESC[] = "Watch live public matches and join when ready.";
    ui_scratch_pair = recomp_runner_alloc(8u, 4u);
    ui_tv_desc_utf16 = recomp_runner_alloc((uint32_t)(sizeof TV_DESC) * 2u, 4u);
    if (ui_scratch_pair == 0u) return; /* no asset space: leave the native carousel untouched */
    if (ui_tv_desc_utf16 != 0u) {
        for (size_t i = 0u; i < sizeof TV_DESC; ++i)
            *recomp_memory_u16(ui_tv_desc_utf16 + (uint32_t)(i * 2u)) = (uint16_t)(uint8_t)TV_DESC[i];
    }
    if (picture_palette == 0u) {
        uint32_t colours = 0u;
        picture_palette = recomp_runner_palette(&colours);
        for (unsigned i = 0u; i < 256u; ++i) {
            uint32_t a, g;
            if (i >= 64u) { a = 255u; g = (i - 64u) * 255u / 191u; }
            else { a = (i / 8u) * 255u / 7u; g = (i % 8u) * 255u / 7u; }
            *recomp_memory_u32(colours + 4u * i) = a << 24 | g << 16 | g << 8 | g;
        }
    }

    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_TV_LABEL, LABEL_LOG_W, LABEL_LOG_H, picture_palette);
    build_tv_label_sprite(RECOMP_RUNNER_SPRITE_TV_LABEL);

    const unsigned icons[2] = {RECOMP_RUNNER_SPRITE_TV_PICTURE, RECOMP_RUNNER_SPRITE_TV_WIDE};
    for (unsigned j = 0u; j < 2u; ++j) {
        recomp_runner_sprite(icons[j], 7u, 7u, picture_palette);
        recomp_runner_sprite_size(icons[j], QUIT_ICON_SIZE, QUIT_ICON_SIZE);
        recomp_menu_write_picture(icons[j], j == 0u ? 1.0f : 0.75f, recomp_tv_icon_draw);
    }

    const uint32_t card_palette = build_card_palette();
    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_TV_CARD, CARD_TEX_LOG_W, CARD_TEX_LOG_H, card_palette);
    build_card_sprite(RECOMP_RUNNER_SPRITE_TV_CARD, false);
    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_TV_CARD_SEL, CARD_TEX_LOG_W, CARD_TEX_LOG_H, card_palette);
    build_card_sprite(RECOMP_RUNNER_SPRITE_TV_CARD_SEL, true);

    recomp_runner_sprite(RECOMP_RUNNER_SPRITE_TV_PANEL, PANEL_LOG, PANEL_LOG, picture_palette);
    build_panel_sprite(RECOMP_RUNNER_SPRITE_TV_PANEL);

    recomp_hud_text_add_draw(tv_ui_draw);
    recomp_live_tv_set_native_ui(true);
    ui_installed = true;
}

RecompFunction recomp_live_tv_ui_lookup(uint32_t guest_address)
{
    if (!ui_installed) return NULL;
    switch (guest_address) {
    case LIVE_CAROUSEL_INIT: return tv_live_carousel_init;
    case LIVE_CAROUSEL_DRAW: return tv_live_carousel_draw;
    case LIVE_MAIN_MENU_UPDATE: return tv_live_main_menu_update;
    case LIVE_FOOTER_DRAW: return tv_live_footer_draw;
    default: return NULL;
    }
}
