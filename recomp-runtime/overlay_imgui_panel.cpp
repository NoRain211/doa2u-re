/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_imgui_panel.h"
#include "host_time.h"
#include "overlay_hud.h"
#include "overlay_hud_draw.h"
#include "overlay_roboto_font.h"

#include "host_time.h"
#include "imgui.h"
#include "live_chat.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace {

constexpr float kReferenceHeight = 480.0f;
constexpr float kFontPixels = 13.0f;
constexpr uint32_t kRestyleThreshold = 16u;

constexpr ImGuiWindowFlags kHudWindowFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
    ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoSavedSettings |
    ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;

constexpr ImU32 kBgCol = IM_COL32(10, 15, 25, 218);
constexpr ImU32 kRimCol = IM_COL32(255, 255, 255, 38);
constexpr ImU32 kDivCol = IM_COL32(255, 255, 255, 34);
constexpr ImU32 kMutedCol = IM_COL32(158, 174, 198, 235);
constexpr ImU32 kBrightCol = IM_COL32(244, 248, 255, 255);
constexpr ImU32 kGoldCol = IM_COL32(252, 208, 92, 255);

void applyStyle(RecompOverlayImgui &state, float target_height)
{
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    const float scale = target_height > kReferenceHeight ? target_height / kReferenceHeight : 1.0f;
    /* HUD fonts bake at the window height; the HUD draws at the fitted picture
       height (<= window) and fitted widths, so glyphs are only ever minified,
       never magnified. Re-baking per layout would churn the atlas on resize. */
    const float hud_scale = target_height / 720.0f;
    const float panel_px = std::clamp(kFontPixels * scale, 12.0f, 60.0f);
    const float body_px = std::clamp(16.0f * hud_scale, 10.5f, 52.0f);
    const float header_px = std::clamp(20.0f * hud_scale, 12.5f, 64.0f);
    const float small_px = std::clamp(12.5f * hud_scale, 9.0f, 40.0f);

#ifdef RECOMP_HAS_ROBOTO_FONT
    auto addRoboto = [&](float px) -> ImFont * {
        ImFontConfig cfg{};
        cfg.FontDataOwnedByAtlas = false;
        cfg.OversampleH = 2;
        cfg.OversampleV = 1; /* ImGui aligns glyphs vertically to integer pixels */
        return io.Fonts->AddFontFromMemoryTTF(
            const_cast<unsigned char *>(recomp_overlay_roboto_ttf),
            static_cast<int>(sizeof(recomp_overlay_roboto_ttf)), px, &cfg);
    };
    state.font_panel = addRoboto(panel_px);
    state.font_body = addRoboto(body_px);
    state.font_header = addRoboto(header_px);
    state.font_small = addRoboto(small_px);
#else
    ImFontConfig font{};
    font.SizePixels = panel_px;
    state.font_panel = io.Fonts->AddFontDefault(&font);
    state.font_body = state.font_panel;
    state.font_header = state.font_panel;
    state.font_small = state.font_panel;
#endif
    if (state.font_panel == nullptr) state.font_panel = io.Fonts->AddFontDefault();
    if (state.font_body == nullptr) state.font_body = state.font_panel;
    if (state.font_header == nullptr) state.font_header = state.font_body;
    if (state.font_small == nullptr) state.font_small = state.font_body;
    io.FontDefault = state.font_panel;

    ImGui::StyleColorsDark();
    ImGuiStyle &style = ImGui::GetStyle();
    style.WindowRounding = 8.0f;
    style.WindowBorderSize = 1.0f;
    style.WindowPadding = ImVec2(12.0f, 8.0f);
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.04f, 0.06f, 0.10f, 0.84f);
    style.Colors[ImGuiCol_Border] = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);
    style.ScaleAllSizes(scale);
}

enum class BadgeKind {
    PsCross, PsCircle, PsSquare, PsTriangle,
    XboxA, XboxB, XboxX, XboxY,
    Stick, Keycap, Pill,
};

BadgeKind classifyBadge(const char *key, RecompOverlayInputStyle style)
{
    if (style == RECOMP_OVERLAY_INPUT_KEYBOARD) return BadgeKind::Keycap;
    if (style == RECOMP_OVERLAY_INPUT_PLAYSTATION) {
        if (std::strcmp(key, "Cross") == 0) return BadgeKind::PsCross;
        if (std::strcmp(key, "Circle") == 0) return BadgeKind::PsCircle;
        if (std::strcmp(key, "Square") == 0) return BadgeKind::PsSquare;
        if (std::strcmp(key, "Triangle") == 0) return BadgeKind::PsTriangle;
    } else if (style == RECOMP_OVERLAY_INPUT_XBOX) {
        if (std::strcmp(key, "A") == 0) return BadgeKind::XboxA;
        if (std::strcmp(key, "B") == 0) return BadgeKind::XboxB;
        if (std::strcmp(key, "X") == 0) return BadgeKind::XboxX;
        if (std::strcmp(key, "Y") == 0) return BadgeKind::XboxY;
    }
    if (std::strcmp(key, "L-Stick") == 0 || std::strcmp(key, "R-Stick") == 0 ||
        std::strcmp(key, "LS") == 0 || std::strcmp(key, "RS") == 0 ||
        std::strcmp(key, "L3") == 0 || std::strcmp(key, "R3") == 0) {
        return BadgeKind::Stick;
    }
    return BadgeKind::Pill;
}

bool isCircularBadge(BadgeKind kind)
{
    return static_cast<int>(kind) <= static_cast<int>(BadgeKind::XboxY);
}

float badgeWidth(const char *key, RecompOverlayInputStyle style, float s, float badge_h)
{
    const BadgeKind kind = classifyBadge(key, style);
    if (isCircularBadge(kind)) return badge_h;
    const float pad_x = (kind == BadgeKind::Keycap ? 5.0f : 6.0f) * s;
    return std::max(badge_h, ImGui::CalcTextSize(key).x + pad_x * 2.0f);
}

void drawBadge(ImDrawList *dl, ImVec2 pos, float w, float h, const char *key,
    RecompOverlayInputStyle style, float s)
{
    const BadgeKind kind = classifyBadge(key, style);
    const ImVec2 end(pos.x + w, pos.y + h);
    const ImVec2 center(pos.x + w * 0.5f, pos.y + h * 0.5f);
    const float radius = h * 0.5f;
    const float border = std::max(1.0f, 1.0f * s);

    if (static_cast<int>(kind) <= static_cast<int>(BadgeKind::PsTriangle)) {
        dl->AddCircleFilled(center, radius, IM_COL32(22, 27, 40, 245), 24);
        dl->AddCircle(center, radius, IM_COL32(180, 198, 228, 125), 24, border);
        const float r = radius * 0.48f;
        const float thick = std::max(1.5f, 1.8f * s);
        switch (kind) {
        case BadgeKind::PsCross: {
            const ImU32 col = IM_COL32(118, 182, 255, 255);
            dl->AddLine(ImVec2(center.x - r, center.y - r), ImVec2(center.x + r, center.y + r), col, thick);
            dl->AddLine(ImVec2(center.x + r, center.y - r), ImVec2(center.x - r, center.y + r), col, thick);
            break;
        }
        case BadgeKind::PsCircle:
            dl->AddCircle(center, r * 1.08f, IM_COL32(255, 108, 108, 255), 20, thick);
            break;
        case BadgeKind::PsSquare:
            dl->AddRect(ImVec2(center.x - r, center.y - r), ImVec2(center.x + r, center.y + r),
                IM_COL32(246, 136, 212, 255), 0.5f * s, 0, thick);
            break;
        case BadgeKind::PsTriangle:
            dl->AddTriangle(ImVec2(center.x, center.y - r * 1.12f),
                ImVec2(center.x + r * 1.08f, center.y + r * 0.90f),
                ImVec2(center.x - r * 1.08f, center.y + r * 0.90f),
                IM_COL32(82, 226, 170, 255), thick);
            break;
        default: break;
        }
        return;
    }

    if (static_cast<int>(kind) <= static_cast<int>(BadgeKind::XboxY)) {
        static constexpr ImU32 kXboxFill[4] = {
            IM_COL32(46, 176, 78, 240), IM_COL32(214, 62, 62, 240),
            IM_COL32(50, 134, 232, 240), IM_COL32(236, 186, 42, 245),
        };
        const int idx = static_cast<int>(kind) - static_cast<int>(BadgeKind::XboxA);
        const ImU32 text_col = kind == BadgeKind::XboxY ? IM_COL32(20, 22, 28, 255) : IM_COL32(255, 255, 255, 255);
        dl->AddCircleFilled(center, radius, kXboxFill[idx], 24);
        dl->AddCircle(center, radius, IM_COL32(255, 255, 255, 95), 24, border);
        const ImVec2 ts = ImGui::CalcTextSize(key);
        dl->AddText(ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f), text_col, key);
        return;
    }

    struct RectTheme { ImU32 fill, rim; float round_ratio; bool lip; };
    const RectTheme theme = kind == BadgeKind::Keycap
        ? RectTheme{IM_COL32(48, 56, 72, 242), IM_COL32(205, 220, 245, 115), 0.0f, true}
        : kind == BadgeKind::Stick
            ? RectTheme{IM_COL32(28, 42, 62, 240), IM_COL32(108, 186, 242, 165), 0.48f, false}
            : RectTheme{IM_COL32(40, 48, 66, 238), IM_COL32(178, 194, 222, 118), 0.42f, false};
    const float rounding = theme.lip ? 3.5f * s : h * theme.round_ratio;
    if (theme.lip) {
        dl->AddRectFilled(ImVec2(pos.x, pos.y + 1.5f * s), ImVec2(end.x, end.y + 1.5f * s),
            IM_COL32(18, 22, 32, 245), rounding);
    }
    dl->AddRectFilled(pos, end, theme.fill, rounding);
    dl->AddRect(pos, end, theme.rim, rounding, 0, border);
    const ImVec2 ts = ImGui::CalcTextSize(key);
    dl->AddText(ImVec2(center.x - ts.x * 0.5f, center.y - ts.y * 0.5f), kBrightCol, key);
}

float measureControlChip(const RecompOverlayControl &c, RecompOverlayInputStyle style, float s, float badge_h)
{
    float w = badgeWidth(c.key, style, s, badge_h);
    if (c.key2[0] != '\0') {
        const char join[2] = {c.joiner != '\0' ? c.joiner : '/', '\0'};
        w += 5.0f * s + ImGui::CalcTextSize(join).x + badgeWidth(c.key2, style, s, badge_h);
    }
    return w + 5.0f * s + ImGui::CalcTextSize(c.label).x;
}

void drawControlChip(ImDrawList *dl, ImVec2 pos, float badge_h, const RecompOverlayControl &c,
    RecompOverlayInputStyle style, float s)
{
    float x = pos.x;
    const float w1 = badgeWidth(c.key, style, s, badge_h);
    drawBadge(dl, ImVec2(x, pos.y), w1, badge_h, c.key, style, s);
    x += w1;

    if (c.key2[0] != '\0') {
        const char join[2] = {c.joiner != '\0' ? c.joiner : '/', '\0'};
        const ImVec2 js = ImGui::CalcTextSize(join);
        x += 2.5f * s;
        dl->AddText(ImVec2(x, pos.y + (badge_h - js.y) * 0.5f), IM_COL32(150, 166, 192, 220), join);
        x += js.x + 2.5f * s;
        const float w2 = badgeWidth(c.key2, style, s, badge_h);
        drawBadge(dl, ImVec2(x, pos.y), w2, badge_h, c.key2, style, s);
        x += w2;
    }

    x += 5.0f * s;
    const ImVec2 ls = ImGui::CalcTextSize(c.label);
    dl->AddText(ImVec2(x, pos.y + (badge_h - ls.y) * 0.5f), IM_COL32(214, 224, 240, 245), c.label);
}

ImVec2 drawGlassBox(ImDrawList *dl, ImVec2 win_pos, float box_w, float box_h, float s, bool gold_top)
{
    const ImVec2 box0(win_pos.x + 2.0f * s, win_pos.y + 2.0f * s);
    const ImVec2 box1(box0.x + box_w, box0.y + box_h);
    const float rounding = 8.0f * s;
    dl->AddRectFilled(box0, box1, kBgCol, rounding);
    dl->AddRect(box0, box1, kRimCol, rounding, 0, std::max(1.0f, 1.0f * s));
    if (gold_top) {
        dl->AddLine(ImVec2(box0.x + rounding, box0.y + 1.0f), ImVec2(box1.x - rounding, box0.y + 1.0f),
            IM_COL32(252, 208, 92, 150), std::max(1.5f, 1.5f * s));
    }
    return box0;
}

void formatSpeedLabel(char *out, size_t size, float mult)
{
    if (mult >= 1.0f) std::snprintf(out, size, "%dx", static_cast<int>(std::lround(mult)));
    else if (std::fabs(mult - 0.5f) < 0.05f) std::snprintf(out, size, "0.5x");
    else if (std::fabs(mult - 0.25f) < 0.04f) std::snprintf(out, size, "0.25x");
    else std::snprintf(out, size, "%.2fx", mult);
}

ImU32 speedAccentColor(float mult)
{
    if (mult < 0.99f) return IM_COL32(114, 206, 255, 255);
    if (mult <= 1.01f) return kBrightCol;
    if (mult <= 4.01f) return IM_COL32(252, 206, 86, 255);
    return IM_COL32(255, 148, 66, 255);
}

void drawCameraTelemetryBar(const RecompOverlayCameraHud &hud, float width, float height, float s)
{
    const char *mode_title = hud.photo_mode ? "PHOTO MODE" : "FREE CAMERA";
    const char *status_text = hud.frozen ? "FROZEN" : "LIVE";
    char cam_text[16], speed_val[16], fov_val[16], roll_val[16];
    std::snprintf(cam_text, sizeof cam_text, "CAM %u", hud.camera_index);
    formatSpeedLabel(speed_val, sizeof speed_val, hud.speed_multiplier);
    std::snprintf(fov_val, sizeof fov_val, "%d", hud.fov_deg);
    std::snprintf(roll_val, sizeof roll_val, "%d", hud.roll_deg);

    const float text_h = ImGui::GetFontSize();
    const float pad_x = 12.0f * s, pad_y = 6.0f * s, gap = 10.0f * s;
    const float pill_pad_x = 7.0f * s, dot_r = 2.8f * s;
    const float pip_w = 4.0f * s, pip_h = 8.0f * s, pip_gap = 2.0f * s, slider_w = 58.0f * s;

    const float title_w = ImGui::CalcTextSize(mode_title).x;
    const float status_w = pill_pad_x * 2.0f + dot_r * 2.0f + 5.0f * s + ImGui::CalcTextSize(status_text).x;
    const float cam_w = ImGui::CalcTextSize(cam_text).x;
    const float speed_lbl_w = ImGui::CalcTextSize("SPD").x;
    const float speed_val_w = std::max(ImGui::CalcTextSize("0.25x").x, ImGui::CalcTextSize(speed_val).x);
    const float pips_w = hud.speed_step_count > 0u
        ? static_cast<float>(hud.speed_step_count) * pip_w + static_cast<float>(hud.speed_step_count - 1u) * pip_gap
        : 0.0f;
    const float deg_w = 5.5f * s;
    const float fov_lbl_w = ImGui::CalcTextSize("FOV").x;
    const float fov_val_w = ImGui::CalcTextSize("149").x + deg_w;
    const float roll_lbl_w = ImGui::CalcTextSize("ROLL").x;
    const float roll_val_w = ImGui::CalcTextSize("-180").x + deg_w;

    float bar_w = pad_x * 2.0f + title_w + gap + status_w;
    if (hud.has_camera) {
        bar_w += gap * 8.0f + cam_w + speed_lbl_w + speed_val_w + fov_lbl_w + fov_val_w + roll_lbl_w + roll_val_w +
            slider_w + 22.0f * s + (pips_w > 0.0f ? 6.0f * s + pips_w : 0.0f);
    }
    const float bar_h = text_h + pad_y * 2.0f + 4.0f * s;

    ImGui::SetNextWindowPos(ImVec2(width * 0.5f, height * 0.025f), 0, ImVec2(0.5f, 0.0f));
    ImGui::SetNextWindowSize(ImVec2(bar_w + 4.0f * s, bar_h + 4.0f * s));
    ImGui::Begin("recomp-camera-telemetry", nullptr, kHudWindowFlags);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 box0 = drawGlassBox(dl, ImGui::GetWindowPos(), bar_w, bar_h, s, true);
    const float cy = box0.y + bar_h * 0.5f;
    const float border = std::max(1.0f, 1.0f * s);

    auto drawDivider = [&](float &x) {
        x += gap;
        dl->AddLine(ImVec2(x, box0.y + 6.0f * s), ImVec2(x, box0.y + bar_h - 6.0f * s), kDivCol, border);
        x += gap;
    };
    auto drawDegreeText = [&](float tx, const char *num, ImU32 col) {
        dl->AddText(ImVec2(tx, cy - text_h * 0.5f), col, num);
        dl->AddCircle(ImVec2(tx + ImGui::CalcTextSize(num).x + 2.6f * s, cy - text_h * 0.28f),
            1.8f * s, col, 12, std::max(1.0f, 1.1f * s));
    };

    float x = box0.x + pad_x;
    dl->AddText(ImVec2(x, cy - text_h * 0.5f), kGoldCol, mode_title);
    x += title_w + gap;

    const float pill_h = text_h + 4.0f * s;
    const ImVec2 sp0(x, cy - pill_h * 0.5f), sp1(x + status_w, cy + pill_h * 0.5f);
    const ImU32 status_bg = hud.frozen ? IM_COL32(32, 126, 212, 76) : IM_COL32(32, 174, 108, 76);
    const ImU32 status_rim = hud.frozen ? IM_COL32(102, 196, 255, 195) : IM_COL32(88, 230, 154, 195);
    const ImU32 status_fg = hud.frozen ? IM_COL32(146, 218, 255, 255) : IM_COL32(132, 245, 184, 255);
    dl->AddRectFilled(sp0, sp1, status_bg, pill_h * 0.5f);
    dl->AddRect(sp0, sp1, status_rim, pill_h * 0.5f, 0, border);
    dl->AddCircleFilled(ImVec2(sp0.x + pill_pad_x + dot_r, cy), dot_r, status_fg, 12);
    dl->AddText(ImVec2(sp0.x + pill_pad_x + dot_r * 2.0f + 5.0f * s, cy - text_h * 0.5f), status_fg, status_text);
    x += status_w;

    if (hud.has_camera) {
        drawDivider(x);
        dl->AddText(ImVec2(x, cy - text_h * 0.5f), kBrightCol, cam_text);
        x += cam_w;

        drawDivider(x);
        dl->AddText(ImVec2(x, cy - text_h * 0.5f), kMutedCol, "SPD");
        x += speed_lbl_w + 5.0f * s;
        const ImU32 spd_col = speedAccentColor(hud.speed_multiplier);
        dl->AddText(ImVec2(x, cy - text_h * 0.5f), spd_col, speed_val);
        x += speed_val_w;
        if (hud.speed_step_count > 0u) {
            x += 6.0f * s;
            for (unsigned i = 0u; i < hud.speed_step_count; ++i) {
                const float px = x + static_cast<float>(i) * (pip_w + pip_gap);
                dl->AddRectFilled(ImVec2(px, cy - pip_h * 0.5f), ImVec2(px + pip_w, cy + pip_h * 0.5f),
                    i <= hud.speed_step ? spd_col : IM_COL32(255, 255, 255, 42), 1.5f * s);
            }
            x += pips_w;
        }

        drawDivider(x);
        dl->AddText(ImVec2(x, cy - text_h * 0.5f), kMutedCol, "FOV");
        x += fov_lbl_w + 5.0f * s;
        drawDegreeText(x, fov_val, kBrightCol);
        x += fov_val_w + 7.0f * s;
        const float track_h = 4.0f * s;
        const float norm = std::clamp(hud.fov_norm, 0.0f, 1.0f);
        const ImVec2 t0(x, cy - track_h * 0.5f), t1(x + slider_w, cy + track_h * 0.5f);
        dl->AddRectFilled(t0, t1, IM_COL32(255, 255, 255, 38), track_h * 0.5f);
        if (norm > 0.0f) dl->AddRectFilled(t0, ImVec2(t0.x + slider_w * norm, t1.y), kGoldCol, track_h * 0.5f);
        dl->AddCircleFilled(ImVec2(t0.x + slider_w * norm, cy), 4.2f * s, kBrightCol, 16);
        dl->AddCircle(ImVec2(t0.x + slider_w * norm, cy), 4.2f * s, IM_COL32(10, 15, 25, 220), 16, border);
        x += slider_w;

        drawDivider(x);
        dl->AddText(ImVec2(x, cy - text_h * 0.5f), kMutedCol, "ROLL");
        x += roll_lbl_w + 5.0f * s;
        drawDegreeText(x, roll_val, hud.roll_deg != 0 ? IM_COL32(114, 212, 255, 255) : kMutedCol);
    }

    ImGui::End();
}

void drawCameraControlsDock(const RecompOverlayCameraHud &hud, float width, float height, float s)
{
    const unsigned count = std::min<unsigned>(hud.control_count, RECOMP_OVERLAY_CONTROLS);
    if (count == 0u) return;

    const float badge_h = ImGui::GetFontSize() + 5.0f * s;
    const float chip_gap = 12.0f * s, row_gap = 6.0f * s;
    const float dock_pad_x = 14.0f * s, dock_pad_y = 8.0f * s;
    const float max_row_w = std::max(240.0f * s, width * 0.94f - dock_pad_x * 2.0f);

    float chip_w[RECOMP_OVERLAY_CONTROLS];
    for (unsigned i = 0u; i < count; ++i) {
        chip_w[i] = measureControlChip(hud.controls[i], hud.input_style, s, badge_h);
    }

    struct DockLine {
        unsigned indices[RECOMP_OVERLAY_CONTROLS];
        unsigned count = 0u;
        float width = 0.0f;
    };
    DockLine lines[RECOMP_OVERLAY_CONTROLS];
    unsigned line_count = 0u;
    for (unsigned target_row = 0u; target_row < 2u; ++target_row) {
        DockLine cur;
        for (unsigned i = 0u; i < count; ++i) {
            if (hud.controls[i].row != target_row) continue;
            const float added = cur.count == 0u ? chip_w[i] : chip_gap + chip_w[i];
            if (cur.count > 0u && cur.width + added > max_row_w && line_count + 1u < RECOMP_OVERLAY_CONTROLS) {
                lines[line_count++] = cur;
                cur = DockLine{};
            }
            cur.width += cur.count == 0u ? chip_w[i] : chip_gap + chip_w[i];
            cur.indices[cur.count++] = i;
        }
        if (cur.count > 0u && line_count < RECOMP_OVERLAY_CONTROLS) lines[line_count++] = cur;
    }
    if (line_count == 0u) return;

    float widest = 0.0f;
    for (unsigned l = 0u; l < line_count; ++l) widest = std::max(widest, lines[l].width);
    const float dock_w = widest + dock_pad_x * 2.0f;
    const float dock_h = static_cast<float>(line_count) * badge_h +
        static_cast<float>(line_count - 1u) * row_gap + dock_pad_y * 2.0f;

    ImGui::SetNextWindowPos(ImVec2(width * 0.5f, height * 0.975f), 0, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSize(ImVec2(dock_w + 4.0f * s, dock_h + 4.0f * s));
    ImGui::Begin("recomp-camera-controls", nullptr, kHudWindowFlags);

    ImDrawList *dl = ImGui::GetWindowDrawList();
    const ImVec2 box0 = drawGlassBox(dl, ImGui::GetWindowPos(), dock_w, dock_h, s, false);

    float y = box0.y + dock_pad_y;
    for (unsigned l = 0u; l < line_count; ++l) {
        float x = box0.x + (dock_w - lines[l].width) * 0.5f;
        for (unsigned k = 0u; k < lines[l].count; ++k) {
            const unsigned idx = lines[l].indices[k];
            drawControlChip(dl, ImVec2(x, y), badge_h, hud.controls[idx], hud.input_style, s);
            x += chip_w[idx] + chip_gap;
        }
        y += badge_h + row_gap;
    }

    ImGui::End();
}

/* Generic text overlay (e.g. the quit prompt) or the dedicated camera HUD. */
void buildTextPanel(const RecompOverlayText &text, float width, float height)
{
    if (text.camera.active) {
        const float s = ImGui::GetFontSize() / kFontPixels;
        drawCameraTelemetryBar(text.camera, width, height, s);
        drawCameraControlsDock(text.camera, width, height, s);
        return;
    }
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (text.title[0] != '\0' || text.count != 0u) {
        ImGui::SetNextWindowPos(ImVec2(width * 0.5f, height * 0.17f), 0, ImVec2(0.5f, 0.0f));
        const float fixed = ImGui::CalcTextSize("P1  307 / 307  Carnation (skirt)  ").x +
            ImGui::GetStyle().WindowPadding.x * 2.0f;
        ImGui::SetNextWindowSizeConstraints(ImVec2(fixed, 0.0f), ImVec2(fixed, height));
        ImGui::Begin("recomp-overlay-panel", nullptr, flags);
        if (text.title[0] != '\0') ImGui::TextColored(ImVec4(1.0f, 0.86f, 0.35f, 1.0f), "%s", text.title);
        for (unsigned i = 0u; i < text.count; ++i) ImGui::TextUnformatted(text.line[i]);
        ImGui::End();
    }
    if (text.hint[0] == '\0') return;
    ImGui::SetNextWindowPos(ImVec2(width * 0.5f, height * 0.97f), 0, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(width * 0.96f, height));
    ImGui::Begin("recomp-overlay-hint", nullptr, flags);
    ImGui::PushTextWrapPos(width * 0.94f);
    ImGui::TextUnformatted(text.hint);
    ImGui::PopTextWrapPos();
    ImGui::End();
}

/* Twitch-style translucent chat feed anchored bottom-left, auto-fading after
   RECOMP_LIVE_CHAT_HOLD_MS..RECOMP_LIVE_CHAT_FADE_MS unless the input box is open. */
void buildChatPanel(float width, float height)
{
    RecompLiveChatSnapshot snap;
    const uint64_t now_ms = recomp_host_monotonic_ms_u64();
    if (!recomp_live_chat_snapshot(&snap, now_ms)) return;

    static const ImVec4 kPalette[] = {
        {0.40f, 0.85f, 1.00f, 1.0f}, {1.00f, 0.50f, 0.50f, 1.0f},
        {0.45f, 0.95f, 0.65f, 1.0f}, {1.00f, 0.85f, 0.35f, 1.0f},
        {0.78f, 0.60f, 1.00f, 1.0f}, {1.00f, 0.68f, 0.42f, 1.0f},
        {0.55f, 0.78f, 1.00f, 1.0f}, {0.72f, 0.95f, 0.42f, 1.0f},
        {1.00f, 0.58f, 0.84f, 1.0f}, {0.42f, 0.92f, 0.88f, 1.0f},
    };
    const float panel_w = width * 0.34f < 260.0f ? 260.0f : (width * 0.34f > 540.0f ? 540.0f : width * 0.34f);
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;

    ImGui::SetNextWindowPos(ImVec2(width * 0.02f, height * 0.93f), 0, ImVec2(0.0f, 1.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(panel_w, 0.0f), ImVec2(panel_w, height * 0.48f));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.03f, 0.04f, 0.07f, snap.typing ? 0.82f : 0.58f));
    ImGui::Begin("recomp-live-chat", nullptr, flags);
    const float wrap_w = panel_w - ImGui::GetStyle().WindowPadding.x * 2.0f;

    const uint32_t max_visible = snap.typing ? 10u : 7u;
    const uint32_t first = snap.count > max_visible ? snap.count - max_visible : 0u;
    if (snap.count > 0u) {
        const ImGuiChildFlags child_flags = ImGuiChildFlags_AutoResizeY;
        const ImGuiWindowFlags child_win = ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoInputs |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoNav;
        ImGui::SetNextWindowSizeConstraints(ImVec2(wrap_w, 0.0f), ImVec2(wrap_w, height * 0.34f));
        ImGui::BeginChild("recomp-live-chat-log", ImVec2(wrap_w, 0.0f), child_flags, child_win);
        ImGui::PushTextWrapPos(wrap_w);
        for (uint32_t i = first; i < snap.count; ++i) {
            const RecompLiveChatMessage &msg = snap.messages[i];
            float alpha = 1.0f;
            if (!snap.typing && now_ms > msg.time_ms + RECOMP_LIVE_CHAT_HOLD_MS) {
                const uint64_t fade = now_ms - (msg.time_ms + RECOMP_LIVE_CHAT_HOLD_MS);
                const uint64_t span = RECOMP_LIVE_CHAT_FADE_MS - RECOMP_LIVE_CHAT_HOLD_MS;
                alpha = fade >= span ? 0.0f : 1.0f - static_cast<float>(fade) / static_cast<float>(span);
            }
            if (alpha <= 0.01f) continue;
            if (msg.xuid == 0u) {
                ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.40f, alpha), "%s", msg.text);
            } else {
                const ImVec4 base = kPalette[static_cast<size_t>((msg.xuid ^ (msg.xuid >> 17)) %
                    (sizeof kPalette / sizeof kPalette[0]))];
                ImGui::TextColored(ImVec4(base.x, base.y, base.z, alpha), "%s:", msg.gamertag);
                ImGui::SameLine(0.0f, 5.0f);
                ImGui::TextColored(ImVec4(0.95f, 0.96f, 0.98f, alpha), "%s", msg.text);
            }
        }
        ImGui::SetScrollHereY(1.0f);
        ImGui::PopTextWrapPos();
        ImGui::EndChild();
    }

    ImGui::PushTextWrapPos(wrap_w);
    if (snap.typing) {
        if (snap.count > 0u) ImGui::Separator();
        const bool blink = ((now_ms / 500u) & 1u) == 0u;
        ImGui::TextColored(ImVec4(0.95f, 0.96f, 0.98f, 1.0f), "> %s%s", snap.draft, blink ? "_" : " ");
        ImGui::TextColored(ImVec4(0.60f, 0.66f, 0.74f, 0.9f), "Enter send   Esc cancel   F8 hide");
    }

    ImGui::PopTextWrapPos();
    ImGui::End();
    ImGui::PopStyleColor();
}

}  // namespace

bool recomp_overlay_imgui_has_content(const RecompOverlayText *text)
{
    return (text != nullptr && !recomp_overlay_empty(text)) ||
        recomp_overlay_hud_any_visible() ||
        recomp_live_chat_should_draw(recomp_host_monotonic_ms_u64());
}

bool recomp_overlay_imgui_start(RecompOverlayImgui &state, uint32_t height,
    bool (*init_backend)(void *), void *user)
{
    if (state.ready) return true;
    if (state.failed) return false;
    IMGUI_CHECKVERSION();
    state.context = ImGui::CreateContext();
    if (state.context == nullptr) {
        std::fprintf(stderr, "[overlay] ImGui context creation failed\n");
        state.failed = true;
        return false;
    }
    ImGui::SetCurrentContext(state.context);
    applyStyle(state, static_cast<float>(height));
    if (init_backend == nullptr || !init_backend(user)) {
        ImGui::DestroyContext(state.context);
        state.context = nullptr;
        state.font_panel = state.font_body = state.font_header = state.font_small = nullptr;
        state.failed = true;
        return false;
    }
    state.styled_height = height;
    state.ready = true;
    state.last_ms = recomp_host_monotonic_ms();
    return true;
}

ImDrawData *recomp_overlay_imgui_render(RecompOverlayImgui &state, uint32_t width, uint32_t height,
    float display_aspect, const RecompOverlayText *text,
    void (*invalidate_fonts)(void *), void (*new_frame)(void *), void *user)
{
    if (!state.ready) return nullptr;
    ImGui::SetCurrentContext(state.context);

    const uint32_t delta = height > state.styled_height
        ? height - state.styled_height : state.styled_height - height;
    if (delta >= kRestyleThreshold) {
        state.styled_height = height;
        ImGui::GetStyle() = ImGuiStyle();
        ImGui::GetIO().Fonts->Clear();
        applyStyle(state, static_cast<float>(height));
        if (invalidate_fonts != nullptr) invalidate_fonts(user);
    }

    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
    const double now = recomp_host_monotonic_ms();
    io.DeltaTime = now > state.last_ms ? static_cast<float>((now - state.last_ms) / 1000.0) : 1.0f / 60.0f;
    state.last_ms = now;

    if (new_frame != nullptr) new_frame(user);
    ImGui::NewFrame();
    const bool has_modal_text = text != nullptr && !recomp_overlay_empty(text);
    RecompOverlayHudSnapshot hud{};
    /* Atomically read both fight HUDs under one lock; suppress while hidden or modal text is up. */
    if (!has_modal_text && recomp_overlay_hud_take_all(&hud)) {
        const RecompOverlayHudLayout layout = recomp_overlay_hud_compute_layout(
            io.DisplaySize.x, io.DisplaySize.y, display_aspect,
            hud.frame_data.visible, hud.frame_data.online,
            !hud.frame_data.online && hud.frame_data.meter.visible && hud.frame_data.meter.length > 0u,
            hud.netplay.visible);
        ImDrawList *dl = ImGui::GetForegroundDrawList();
        recomp_overlay_hud_draw_frame_data(dl, state, hud.frame_data, layout);
        recomp_overlay_hud_draw_netplay(dl, state, hud.netplay, layout);
    }

    if (has_modal_text) {
        buildTextPanel(*text, io.DisplaySize.x, io.DisplaySize.y);
    }
    buildChatPanel(io.DisplaySize.x, io.DisplaySize.y);
    ImGui::Render();
    ImDrawData *draw_data = ImGui::GetDrawData();
    return draw_data != nullptr && draw_data->CmdListsCount > 0 ? draw_data : nullptr;
}

void recomp_overlay_imgui_shutdown(RecompOverlayImgui &state, void (*shutdown_backend)(void *),
    void *user)
{
    if (!state.ready) {
        state.failed = false;
        return;
    }
    ImGui::SetCurrentContext(state.context);
    if (shutdown_backend != nullptr) shutdown_backend(user);
    ImGui::DestroyContext(state.context);
    state = {};
}
