/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_hud_draw.h"
#include "frame_data.h"
#include "frame_meter.h"

#include <algorithm>
#include <cfloat>
#include <cstdio>

static_assert(RECOMP_FRAME_METER_FRAMES == RECOMP_OVERLAY_METER_FRAMES,
    "frame meter and overlay snapshot frame counts must match");

namespace {

constexpr ImU32 kColWhite = IM_COL32(245, 248, 252, 255);
constexpr ImU32 kColDim = IM_COL32(150, 160, 174, 210);
constexpr ImU32 kColAmber = IM_COL32(255, 198, 72, 255);
constexpr ImU32 kColCyan = IM_COL32(96, 222, 245, 255);
constexpr ImU32 kColPlus = IM_COL32(82, 184, 255, 255);
constexpr ImU32 kColMinus = IM_COL32(255, 92, 104, 255);
constexpr ImU32 kColKnd = IM_COL32(198, 138, 255, 255);
constexpr ImU32 kColKeyBg = IM_COL32(255, 255, 255, 22);

void fillVGrad(ImDrawList *dl, float x0, float y0, float x1, float y1, ImU32 top_col, ImU32 bot_col)
{
    dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1), top_col, top_col, bot_col, bot_col);
}

void drawLockIcon(ImDrawList *dl, ImVec2 center, float s, bool locked, ImU32 col)
{
    const float bw = 9.0f * s;
    const float bh = 7.0f * s;
    const float bx0 = center.x - bw * 0.5f;
    const float by0 = center.y - bh * 0.25f;
    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx0 + bw, by0 + bh), col, 1.5f * s);
    dl->AddCircleFilled(ImVec2(center.x, by0 + bh * 0.48f), std::max(1.0f, 1.3f * s), IM_COL32(18, 22, 28, 240));
    const float r = 3.1f * s;
    const float stroke = std::max(1.2f, 1.5f * s);
    const float shackle_x = locked ? center.x : center.x - 1.2f * s;
    const float shackle_y = by0 - (locked ? 0.5f * s : 2.2f * s);
    dl->PathClear();
    dl->PathArcTo(ImVec2(shackle_x, shackle_y - r * 0.4f), r, 3.1415926f, 6.2831852f, 10);
    dl->PathStroke(col, ImDrawFlags_None, stroke);
    dl->AddLine(ImVec2(shackle_x - r, shackle_y - r * 0.4f), ImVec2(shackle_x - r, by0 + 0.5f * s), col, stroke);
    if (locked) {
        dl->AddLine(ImVec2(shackle_x + r, shackle_y - r * 0.4f), ImVec2(shackle_x + r, by0 + 0.5f * s), col, stroke);
    }
}

const char *statusName(uint8_t status)
{
    switch (status) {
    case RECOMP_FIGHTER_STATUS_CROUCHING: return "CROUCHING";
    case RECOMP_FIGHTER_STATUS_AIRBORNE: return "AIRBORNE";
    case RECOMP_FIGHTER_STATUS_DOWNED: return "DOWNED";
    case RECOMP_FIGHTER_STATUS_GUARDING: return "GUARDING";
    case RECOMP_FIGHTER_STATUS_HIT_STUN: return "HIT STUN";
    case RECOMP_FIGHTER_STATUS_CRITICAL_STUN: return "CRITICAL STUN";
    case RECOMP_FIGHTER_STATUS_THROWN: return "BEING THROWN";
    case RECOMP_FIGHTER_STATUS_HELD: return "BEING HELD";
    case RECOMP_FIGHTER_STATUS_THROW: return "THROW";
    case RECOMP_FIGHTER_STATUS_HOLD: return "HOLD";
    default: return "STANDING";
    }
}

void formatFrameTriple(const RecompOverlayFighterInfo &info, char *buf, size_t size)
{
    if (info.valid) {
        std::snprintf(buf, size, "%u (%u) %u", info.startup, info.active, info.recovery);
    } else {
        std::snprintf(buf, size, "--");
    }
}

void formatMoveType(const RecompOverlayFighterInfo &info, char *buf, size_t size)
{
    if (!info.valid || info.move_kind == RECOMP_MOVE_KIND_NONE) {
        std::snprintf(buf, size, "--");
        return;
    }
    static const char *const kCats[8] = {
        "HIGH P", "HIGH K", "MID P", "MID K", "LOW P", "LOW K", "HIGH", "LOW"
    };
    const char *cat = info.move_category < 8u ? kCats[info.move_category] : nullptr;
    const char *kind = nullptr;
    switch (info.move_kind) {
    case RECOMP_MOVE_KIND_STRIKE: kind = "STRIKE"; break;
    case RECOMP_MOVE_KIND_THROW: kind = "THROW"; break;
    case RECOMP_MOVE_KIND_HOLD: kind = "HOLD"; break;
    case RECOMP_MOVE_KIND_DOWN_ATTACK: kind = "DOWN ATK"; break;
    default: break;
    }
    const char *track = info.tracking == RECOMP_MOVE_TRACKING_YES ? "TRACKING"
        : info.tracking == RECOMP_MOVE_TRACKING_NO ? "NO TRACKING" : nullptr;

    size_t pos = 0u;
    auto appendPart = [&](const char *part) {
        if (part == nullptr || pos + 1u >= size) return;
        const int n = std::snprintf(buf + pos, size - pos, "%s%s", pos > 0u ? " / " : "", part);
        if (n > 0) pos += static_cast<size_t>(n);
    };
    appendPart(cat);
    appendPart(kind);
    appendPart(track);
    if (pos == 0u) std::snprintf(buf, size, "--");
}

void formatAdvantage(const RecompOverlayFighterInfo &info, bool compact, char *buf, size_t size, ImU32 &col)
{
    col = kColWhite;
    if (!info.valid || info.outcome == RECOMP_FRAME_DATA_NONE) {
        std::snprintf(buf, size, "--");
        col = kColDim;
        return;
    }
    const char *tag = info.counter == RECOMP_FRAME_DATA_COUNTER_HCH ? "  HCH"
        : info.counter == RECOMP_FRAME_DATA_COUNTER_CH ? "  CH" : "";
    if (info.outcome == RECOMP_FRAME_DATA_KNOCKDOWN || info.outcome == RECOMP_FRAME_DATA_CRITICAL) {
        std::snprintf(buf, size, "%s%s",
            info.outcome == RECOMP_FRAME_DATA_KNOCKDOWN ? "KND" : "CR", tag);
        col = info.outcome == RECOMP_FRAME_DATA_CRITICAL ? kColAmber : kColKnd;
        return;
    }
    const char *ctx = info.outcome == RECOMP_FRAME_DATA_HIT ? "ON HIT" : "ON GUARD";
    col = info.advantage > 0 ? kColPlus : info.advantage < 0 ? kColMinus : kColWhite;
    if (compact) std::snprintf(buf, size, "%+d%s", static_cast<int>(info.advantage), tag);
    else std::snprintf(buf, size, "%+d  (%s)%s", static_cast<int>(info.advantage), ctx, tag);
}

void formatCompactOpponent(const RecompOverlayFighterInfo &info, char *buf, size_t size, ImU32 &col)
{
    col = IM_COL32(195, 206, 218, 235);
    if (!info.valid) {
        std::snprintf(buf, size, "--");
        col = kColDim;
        return;
    }
    if (info.outcome == RECOMP_FRAME_DATA_NONE) {
        std::snprintf(buf, size, "%u (%u) %u", info.startup, info.active, info.recovery);
        return;
    }
    if (info.outcome == RECOMP_FRAME_DATA_KNOCKDOWN || info.outcome == RECOMP_FRAME_DATA_CRITICAL) {
        std::snprintf(buf, size, "%u (%u) %u   %s", info.startup, info.active, info.recovery,
            info.outcome == RECOMP_FRAME_DATA_KNOCKDOWN ? "KND" : "CR");
        col = info.outcome == RECOMP_FRAME_DATA_CRITICAL ? kColAmber : kColKnd;
        return;
    }
    std::snprintf(buf, size, "%u (%u) %u   %+d", info.startup, info.active, info.recovery,
        static_cast<int>(info.advantage));
    if (info.advantage > 0) col = kColPlus;
    else if (info.advantage < 0) col = kColMinus;
}

ImU32 meterPhaseColor(uint8_t phase)
{
    switch (static_cast<RecompMeterPhase>(phase)) {
    case RECOMP_METER_STARTUP: return IM_COL32(56, 212, 108, 245);
    case RECOMP_METER_ACTIVE: return IM_COL32(242, 68, 76, 245);
    case RECOMP_METER_RECOVERY: return IM_COL32(58, 156, 255, 245);
    case RECOMP_METER_HIT_STUN: return IM_COL32(246, 200, 56, 245);
    case RECOMP_METER_GUARD_STUN: return IM_COL32(48, 212, 228, 245);
    case RECOMP_METER_KNOCKDOWN: return IM_COL32(170, 102, 240, 245);
    default: return IM_COL32(82, 92, 108, 140);
    }
}

void drawSkillInfoBar(ImDrawList *dl, const RecompOverlayImgui &state,
    const RecompOverlayFrameData &fd, const RecompOverlayHudLayout &layout)
{
    const float s = layout.scale;
    const float fs = layout.font_scale;
    ImFont *f_body = state.font_body;
    ImFont *f_header = state.font_header;
    ImFont *f_small = state.font_small;
    const float body_sz = std::max(8.5f, 13.0f * fs);
    const float header_sz = std::max(10.0f, 16.0f * fs);
    const float small_sz = std::max(7.5f, 10.2f * fs);

    const float x0 = layout.skill.x0;
    const float x1 = layout.skill.x1;
    const float skill_y0 = layout.skill.y0;
    const float skill_y1 = layout.skill.y1;
    const float panel_w = layout.skill.width();
    const float skill_h = layout.skill.height();
    const float header_h = skill_h * 0.22f;
    const float body_pad_y = skill_h * 0.025f;
    const float row_h = (skill_h - header_h - body_pad_y * 2.0f) / 5.0f;

    /* Translucent DOA6 charcoal glass backdrop (square corners matching DOA6). */
    fillVGrad(dl, x0, skill_y0, x1, skill_y0 + header_h,
        IM_COL32(12, 15, 20, 224), IM_COL32(20, 24, 30, 228));
    fillVGrad(dl, x0, skill_y0 + header_h, x1, skill_y1,
        IM_COL32(26, 31, 39, 198), IM_COL32(16, 20, 26, 212));

    recomp_overlay_hud_draw_faded_hline(dl, x0, x1, skill_y0, std::max(1.0f, 1.2f * s),
        IM_COL32(235, 242, 250, 75), IM_COL32(235, 242, 250, 12), 0.10f);
    recomp_overlay_hud_draw_faded_hline(dl, x0, x1, skill_y0 + header_h - 1.0f, std::max(1.0f, 1.4f * s),
        IM_COL32(235, 242, 250, 145), IM_COL32(235, 242, 250, 18), 0.08f);
    recomp_overlay_hud_draw_faded_hline(dl, x0, x1, skill_y1 - 1.0f, std::max(1.0f, 1.2f * s),
        IM_COL32(235, 242, 250, 70), IM_COL32(235, 242, 250, 10), 0.10f);

    /* Header: Left lock prompt | Center oblique title | Right page counter. */
    const float hdr_mid_y = skill_y0 + header_h * 0.5f;
    const ImU32 lock_col = fd.locked ? kColAmber : IM_COL32(228, 234, 242, 235);
    drawLockIcon(dl, ImVec2(x0 + 13.0f * fs, hdr_mid_y), 0.84f * fs, fd.locked, lock_col);
    float badge_w = 0.0f;
    const float key_sz = small_sz * 0.88f;
    recomp_overlay_hud_draw_pill(dl, f_small, key_sz,
        ImVec2(x0 + 22.0f * fs, hdr_mid_y - (key_sz + 2.4f * fs) * 0.5f),
        "F5", fs, kColKeyBg,
        fd.locked ? IM_COL32(255, 200, 68, 175) : IM_COL32(215, 224, 236, 115),
        lock_col, 3.4f, 1.2f, 2.0f, &badge_w);

    const char *title = fd.page == RECOMP_FRAME_DATA_PAGE_RIGHT ? "SKILL INFO (RIGHT SIDE)"
        : fd.page == RECOMP_FRAME_DATA_PAGE_BOTH ? "SKILL INFO (BOTH SIDES)"
        : "SKILL INFO (LEFT SIDE)";
    const ImVec2 title_sz = f_header->CalcTextSizeA(header_sz, FLT_MAX, 0.0f, title);
    const float title_x = x0 + (panel_w - title_sz.x) * 0.5f;
    const float lock_text_x = x0 + 27.0f * fs + badge_w;
    const float lock_avail = title_x - lock_text_x - 8.0f * fs;
    if (lock_avail > 18.0f * fs) {
        recomp_overlay_hud_draw_fitted_text(dl, f_small, small_sz, hdr_mid_y, lock_text_x, lock_avail,
            lock_col, fd.locked ? "DISPLAY FIXED" : "FIX/RELEASE DISPLAY", fs);
    }

    recomp_overlay_hud_draw_italic_text(dl, f_header, header_sz,
        ImVec2(title_x, hdr_mid_y - title_sz.y * 0.50f), IM_COL32(246, 250, 255, 255), title, fs);

    char page_buf[16];
    std::snprintf(page_buf, sizeof page_buf, "%u / %u",
        static_cast<unsigned>(fd.page) + 1u, static_cast<unsigned>(RECOMP_FRAME_DATA_PAGES));
    const ImVec2 page_sz = f_header->CalcTextSizeA(header_sz * 0.92f, FLT_MAX, 0.0f, page_buf);
    const float page_x = x1 - 12.0f * fs - page_sz.x;
    recomp_overlay_hud_draw_italic_text(dl, f_header, header_sz * 0.92f,
        ImVec2(page_x, hdr_mid_y - page_sz.y * 0.50f), IM_COL32(242, 246, 252, 250), page_buf, fs);
    const ImVec2 f4_sz = f_small->CalcTextSizeA(key_sz, FLT_MAX, 0.0f, "F4");
    const float f4_x = page_x - f4_sz.x - 13.0f * fs;
    if (f4_x > title_x + title_sz.x + 8.0f * fs) {
        recomp_overlay_hud_draw_pill(dl, f_small, key_sz,
            ImVec2(f4_x, hdr_mid_y - (key_sz + 2.4f * fs) * 0.5f),
            "F4", fs, kColKeyBg, IM_COL32(215, 224, 236, 115), IM_COL32(215, 224, 236, 215),
            3.4f, 1.2f, 2.0f);
    }

    /* Body: 2-column DOA6 table. */
    const float body_y0 = skill_y0 + header_h + body_pad_y;
    const float mid_x = x0 + panel_w * 0.5f;
    const float col_pad = 10.0f * fs;
    const float half_w = panel_w * 0.5f;
    const float left_colon_x = x0 + half_w * 0.42f;
    const float right_colon_x = mid_x + half_w * 0.43f;
    const float val_gap = 5.0f * fs;

    recomp_overlay_hud_draw_faded_vline(dl, mid_x, body_y0 + 3.0f * s, body_y0 + row_h * 5.0f - 3.0f * s,
        std::max(1.0f, 1.2f * s), IM_COL32(215, 225, 238, 105), IM_COL32(215, 225, 238, 14));

    for (int r = 1; r < 5; ++r) {
        const float ly = body_y0 + row_h * static_cast<float>(r);
        recomp_overlay_hud_draw_faded_hline(dl, x0 + 8.0f * s, mid_x - 8.0f * s, ly, std::max(1.0f, 1.0f * s),
            IM_COL32(210, 222, 235, 64), IM_COL32(210, 222, 235, 6), 0.20f);
        recomp_overlay_hud_draw_faded_hline(dl, mid_x + 8.0f * s, x1 - 8.0f * s, ly, std::max(1.0f, 1.0f * s),
            IM_COL32(210, 222, 235, 64), IM_COL32(210, 222, 235, 6), 0.20f);
    }

    auto drawField = [&](bool right_col, int row, const char *label, const char *value, ImU32 val_col) {
        const float colon_x = right_col ? right_colon_x : left_colon_x;
        const float col_left = right_col ? (mid_x + col_pad) : (x0 + col_pad);
        const float col_right = right_col ? (x1 - col_pad) : (mid_x - col_pad);
        const float mid_y = body_y0 + row_h * (static_cast<float>(row) + 0.5f);
        ImVec2 lsz{};
        const float lbl_sz = recomp_overlay_hud_fit_font_size(
            f_body, body_sz, 0.78f, std::max(4.0f, colon_x - col_left), label, &lsz);
        recomp_overlay_hud_draw_shadow_text(dl, f_body, lbl_sz,
            ImVec2(std::max(col_left, colon_x - lsz.x), mid_y - lsz.y * 0.5f),
            IM_COL32(204, 212, 222, 235), label, fs);
        const float val_x = colon_x + val_gap;
        recomp_overlay_hud_draw_fitted_text(dl, f_body, body_sz, mid_y, val_x,
            std::max(4.0f, col_right - val_x), val_col, value, fs);
    };

    if (fd.page == RECOMP_FRAME_DATA_PAGE_BOTH) {
        for (unsigned side = 0u; side < 2u; ++side) {
            const RecompOverlayFighterInfo &info = fd.side[side];
            const bool rc = side == 1u;
            char frame_buf[48], adv_buf[48], dmg_buf[48], type_buf[64];
            ImU32 adv_col = kColWhite;
            formatFrameTriple(info, frame_buf, sizeof frame_buf);
            formatAdvantage(info, true, adv_buf, sizeof adv_buf, adv_col);
            if (info.damage > 0u) {
                std::snprintf(dmg_buf, sizeof dmg_buf, "%u (%u%%)  /  C %u",
                    info.damage, info.damage_pct > 0u ? info.damage_pct : 100u, info.combo_damage);
            } else {
                std::snprintf(dmg_buf, sizeof dmg_buf, "0  /  C %u", info.combo_damage);
            }
            formatMoveType(info, type_buf, sizeof type_buf);

            drawField(rc, 0, side == 0u ? "P1 FRAME:" : "P2 FRAME:", frame_buf, info.valid ? kColWhite : kColDim);
            drawField(rc, 1, "ADVANTAGE:", adv_buf, adv_col);
            drawField(rc, 2, "DAMAGE:", dmg_buf, info.damage > 0u ? kColWhite : kColDim);
            drawField(rc, 3, "STATUS:", statusName(info.status), kColWhite);
            drawField(rc, 4, "TYPE:", type_buf,
                info.tracking == RECOMP_MOVE_TRACKING_YES ? kColCyan : (info.valid ? kColWhite : kColDim));
        }
        return;
    }

    const unsigned focused = fd.page == RECOMP_FRAME_DATA_PAGE_RIGHT ? 1u : 0u;
    const unsigned other = 1u - focused;
    const RecompOverlayFighterInfo &info = fd.side[focused];
    const RecompOverlayFighterInfo &opp = fd.side[other];

    char frame_buf[48], dmg_buf[48], crit_buf[48], type_buf[64];
    char adv_buf[48], combo_buf[48], total_buf[32], opp_buf[64];
    ImU32 adv_col = kColWhite, opp_col = kColWhite;

    formatFrameTriple(info, frame_buf, sizeof frame_buf);
    if (info.valid) {
        std::snprintf(total_buf, sizeof total_buf, "%u F",
            static_cast<unsigned>(info.startup) + info.active + info.recovery);
    } else {
        std::snprintf(total_buf, sizeof total_buf, "--");
    }
    if (info.damage > 0u) {
        std::snprintf(dmg_buf, sizeof dmg_buf, "%u (%u %%)",
            info.damage, info.damage_pct > 0u ? info.damage_pct : 100u);
    } else {
        std::snprintf(dmg_buf, sizeof dmg_buf, "0 (100 %%)");
    }
    std::snprintf(crit_buf, sizeof crit_buf, "%u / %u", info.crit_damage, info.crit_limit);
    formatMoveType(info, type_buf, sizeof type_buf);
    formatAdvantage(info, false, adv_buf, sizeof adv_buf, adv_col);
    std::snprintf(combo_buf, sizeof combo_buf, "%u / MAX %u", info.combo_damage, info.max_combo);
    formatCompactOpponent(opp, opp_buf, sizeof opp_buf, opp_col);

    drawField(false, 0, "FRAME:", frame_buf, info.valid ? kColWhite : kColDim);
    drawField(false, 1, "DAMAGE:", dmg_buf, info.damage > 0u ? kColWhite : kColDim);
    drawField(false, 2, "CRITICAL DAMAGE:", crit_buf, info.crit_limit > 0u ? kColAmber : kColWhite);
    drawField(false, 3, "STATUS:", statusName(info.status), kColWhite);
    drawField(false, 4, "TYPE:", type_buf,
        info.tracking == RECOMP_MOVE_TRACKING_YES ? kColCyan : (info.valid ? kColWhite : kColDim));

    drawField(true, 0, "ADVANTAGE:", adv_buf, adv_col);
    drawField(true, 1, "COMBO DAMAGE:", combo_buf, info.combo_damage > 0u ? kColWhite : kColDim);
    drawField(true, 2, "TOTAL FRAMES:", total_buf, info.valid ? kColWhite : kColDim);
    drawField(true, 3, "FACING:", info.facing != 0u ? "BACK TURNED" : "FORWARD",
        info.facing != 0u ? kColAmber : kColWhite);
    drawField(true, 4, other == 0u ? "P1 LAST:" : "P2 LAST:", opp_buf, opp_col);
}

void drawFrameMeter(ImDrawList *dl, const RecompOverlayImgui &state,
    const RecompOverlayFrameMeter &meter, const RecompOverlayHudLayout &layout)
{
    if (!meter.visible || meter.length == 0u || !layout.meter.valid) return;

    const float s = layout.scale;
    const float fs = layout.font_scale;
    ImFont *f_small = state.font_small;
    const float small_sz = std::max(7.5f, 10.2f * fs);

    const float mx0 = layout.meter.x0;
    const float mx1 = layout.meter.x1;
    const float my0 = layout.meter.y0;
    const float my1 = layout.meter.y1;
    const float meter_h = layout.meter.height();
    const float meter_pad_x = 8.0f * fs;
    const float meter_pad_y = meter_h * 0.10f;
    const float cell_h = meter_h * 0.21f;
    const float row_gap = meter_h * 0.06f;

    fillVGrad(dl, mx0, my0, mx1, my1, IM_COL32(14, 18, 24, 210), IM_COL32(20, 24, 32, 218));
    recomp_overlay_hud_draw_faded_hline(dl, mx0, mx1, my0, std::max(1.0f, 1.0f * s),
        IM_COL32(235, 242, 250, 72), IM_COL32(235, 242, 250, 10), 0.10f);
    recomp_overlay_hud_draw_faded_hline(dl, mx0, mx1, my1 - 1.0f, std::max(1.0f, 1.0f * s),
        IM_COL32(235, 242, 250, 56), IM_COL32(235, 242, 250, 8), 0.10f);

    const float tag_w = 22.0f * fs;
    const float bars_x0 = mx0 + meter_pad_x + tag_w;
    const float bars_w = std::max(20.0f, (mx1 - meter_pad_x) - bars_x0);
    const float step = bars_w / static_cast<float>(RECOMP_OVERLAY_METER_FRAMES);
    const float cell_w = std::max(1.2f, step - std::max(0.8f, 1.0f * fs));
    const float bars_y0 = my0 + meter_pad_y;

    recomp_overlay_hud_draw_shadow_text(dl, f_small, small_sz * 0.85f,
        ImVec2(mx0 + meter_pad_x, bars_y0 + (cell_h - small_sz * 0.85f) * 0.5f),
        IM_COL32(96, 188, 255, 245), "P1", fs);
    recomp_overlay_hud_draw_shadow_text(dl, f_small, small_sz * 0.85f,
        ImVec2(mx0 + meter_pad_x, bars_y0 + cell_h + row_gap + (cell_h - small_sz * 0.85f) * 0.5f),
        IM_COL32(255, 110, 118, 245), "P2", fs);

    for (unsigned side = 0u; side < 2u; ++side) {
        const float ry0 = bars_y0 + static_cast<float>(side) * (cell_h + row_gap);
        const float ry1 = ry0 + cell_h;
        for (unsigned i = 0u; i < RECOMP_OVERLAY_METER_FRAMES; ++i) {
            const float cx0 = bars_x0 + static_cast<float>(i) * step;
            const ImU32 c = i < meter.length
                ? meterPhaseColor(meter.phases[side][i])
                : IM_COL32(42, 48, 58, 96);
            dl->AddRectFilled(ImVec2(cx0, ry0), ImVec2(cx0 + cell_w, ry1), c);
        }
    }
    for (unsigned i = 10u; i < RECOMP_OVERLAY_METER_FRAMES; i += 10u) {
        const float tx = bars_x0 + static_cast<float>(i) * step - 0.5f * fs;
        dl->AddLine(ImVec2(tx, bars_y0 - 1.5f * s), ImVec2(tx, bars_y0 + cell_h * 2.0f + row_gap + 1.5f * s),
            IM_COL32(255, 255, 255, 42), std::max(1.0f, 1.0f * s));
    }

    const float sum_mid_y = (bars_y0 + cell_h * 2.0f + row_gap + my1) * 0.5f;
    static const struct { const char *name; RecompMeterPhase phase; } kLegend[] = {
        {"STR", RECOMP_METER_STARTUP}, {"ACT", RECOMP_METER_ACTIVE}, {"RCV", RECOMP_METER_RECOVERY},
        {"HIT", RECOMP_METER_HIT_STUN}, {"GRD", RECOMP_METER_GUARD_STUN}, {"KND", RECOMP_METER_KNOCKDOWN},
    };
    float lx = mx1 - meter_pad_x;
    const float leg_sz = small_sz * 0.80f;
    const float swatch = 5.5f * fs;
    for (int i = static_cast<int>(sizeof kLegend / sizeof kLegend[0]) - 1; i >= 0; --i) {
        const ImVec2 tw = f_small->CalcTextSizeA(leg_sz, FLT_MAX, 0.0f, kLegend[i].name);
        lx -= tw.x;
        recomp_overlay_hud_draw_shadow_text(dl, f_small, leg_sz, ImVec2(lx, sum_mid_y - tw.y * 0.5f),
            IM_COL32(188, 198, 210, 215), kLegend[i].name, fs);
        lx -= swatch + 2.5f * fs;
        dl->AddRectFilled(
            ImVec2(lx, sum_mid_y - swatch * 0.5f),
            ImVec2(lx + swatch, sum_mid_y + swatch * 0.5f),
            meterPhaseColor(static_cast<uint8_t>(kLegend[i].phase)));
        lx -= 7.0f * fs;
    }

    if (meter.summary_valid) {
        char sum_buf[96];
        int n = std::snprintf(sum_buf, sizeof sum_buf, "P%u   STARTUP %uF",
            meter.attacker + 1u, meter.startup);
        if (meter.has_total && n > 0 && static_cast<size_t>(n) < sizeof sum_buf)
            n += std::snprintf(sum_buf + n, sizeof sum_buf - static_cast<size_t>(n),
                "   |   TOTAL %uF", meter.total);
        if (meter.has_advantage && n > 0 && static_cast<size_t>(n) < sizeof sum_buf)
            std::snprintf(sum_buf + n, sizeof sum_buf - static_cast<size_t>(n),
                meter.advantage > 0 ? "   |   ADVANTAGE +%dF" : "   |   ADVANTAGE %dF",
                meter.advantage);
        ImU32 sum_col = kColWhite;
        if (meter.has_advantage && meter.advantage != 0) {
            const bool p1_fav = (meter.advantage > 0) == (meter.attacker == 0u);
            sum_col = p1_fav ? kColPlus : kColMinus;
        }
        const float sum_max = std::max(20.0f, lx - (mx0 + meter_pad_x) - 6.0f * fs);
        recomp_overlay_hud_draw_fitted_text(dl, f_small, small_sz * 0.92f, sum_mid_y,
            mx0 + meter_pad_x, sum_max, sum_col, sum_buf, fs);
    }
}

}  // namespace

void recomp_overlay_hud_draw_frame_data(ImDrawList *dl, const RecompOverlayImgui &state,
    const RecompOverlayFrameData &fd, const RecompOverlayHudLayout &layout)
{
    if (!fd.visible || !layout.skill.valid) return;
    drawSkillInfoBar(dl, state, fd, layout);
    if (!fd.online) drawFrameMeter(dl, state, fd.meter, layout);
}
