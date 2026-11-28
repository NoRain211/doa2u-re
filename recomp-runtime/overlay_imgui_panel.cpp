/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_imgui_panel.h"

#include "imgui.h"

namespace {

/* Text is sized for the target's height, as the game's own is: ImGui's
   13-pixel font at kReferenceHeight lines, built once at that size. */
constexpr float kReferenceHeight = 480.0f;
constexpr float kFontPixels = 13.0f;
float panel_scale = 1.0f;
/* Where the hint line's top is, and in which frame: the toast sits above it. */
float hint_top = 0.0f;
int hint_frame = -1;

}  // namespace

void recomp_overlay_imgui_style(float target_height)
{
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    panel_scale = target_height > kReferenceHeight ? target_height / kReferenceHeight : 1.0f;
    ImFontConfig font{};
    font.SizePixels = kFontPixels * panel_scale;
    io.Fonts->AddFontDefault(&font);
    ImGui::StyleColorsDark();
    ImGuiStyle &style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.WindowBorderSize = 0.0f;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.02f, 0.06f, 0.10f, 0.70f);
    style.ScaleAllSizes(panel_scale);
}

/* A small box under the life bars, centred: the title, then one line per
   entry (one per player for the suit switch). */
void recomp_overlay_imgui_build(const RecompOverlayText &text, float width, float height)
{
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    if (text.title[0] != '\0' || text.count != 0u) {
        ImGui::SetNextWindowPos(ImVec2(width * 0.5f, height * 0.17f), 0, ImVec2(0.5f, 0.0f));
        /* Fixed width, wide enough for the longest suit line, so the box does
           not change size while scrolling. */
        const float fixed = ImGui::CalcTextSize("P1  307 / 307  Carnation (skirt)  ").x +
            ImGui::GetStyle().WindowPadding.x * 2.0f;
        ImGui::SetNextWindowSizeConstraints(ImVec2(fixed, 0.0f), ImVec2(fixed, height));
        ImGui::Begin("recomp-overlay-panel", nullptr, flags);
        if (text.title[0] != '\0') ImGui::TextColored(ImVec4(1.0f, 0.86f, 0.35f, 1.0f), "%s", text.title);
        for (unsigned i = 0u; i < text.count; ++i) ImGui::TextUnformatted(text.line[i]);
        ImGui::End();
    }
    /* The hint: the controls, along the bottom. */
    if (text.hint[0] == '\0') return;
    ImGui::SetNextWindowPos(ImVec2(width * 0.5f, height * 0.97f), 0, ImVec2(0.5f, 1.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(width * 0.96f, height));
    ImGui::Begin("recomp-overlay-hint", nullptr, flags);
    hint_top = ImGui::GetWindowPos().y;
    hint_frame = ImGui::GetFrameCount();
    ImGui::PushTextWrapPos(width * 0.94f);
    ImGui::TextUnformatted(text.hint);
    ImGui::PopTextWrapPos();
    ImGui::End();
}

/* The Jukebox's now-playing line: a small box in the bottom right corner,
   as wide as its text and never past the screen, above the hint line while
   one shows. The font is ImGui's Latin one, so a name in another script
   shows its other characters as "?" (jukebox_toast.h). */
void recomp_overlay_imgui_toast(const char *text, unsigned alpha, float width, float height)
{
    if (text == nullptr || text[0] == '\0' || alpha == 0u) return;
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs |
        ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav;
    const float margin = 16.0f * panel_scale;
    const float fade = static_cast<float>(alpha) / 255.0f;
    const float bottom = hint_frame == ImGui::GetFrameCount() && hint_top > 0.0f
        ? hint_top - margin * 0.5f : height - margin;
    ImGui::SetNextWindowPos(ImVec2(width - margin, bottom), 0, ImVec2(1.0f, 1.0f));
    ImGui::SetNextWindowSizeConstraints(ImVec2(0.0f, 0.0f), ImVec2(width * 0.9f, height));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding,
        ImVec2(10.0f * panel_scale, 6.0f * panel_scale));
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.02f, 0.04f, 0.06f, 0.72f * fade));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, fade));
    ImGui::Begin("recomp-overlay-toast", nullptr, flags);
    ImGui::TextUnformatted(text);
    ImGui::End();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
}
