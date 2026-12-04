/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_imgui_panel.h"

#include "imgui.h"

#include <chrono>
#include <cstdio>

namespace {

/* Text is sized for the target's height, as the game's own is: ImGui's
   13-pixel font at kReferenceHeight lines. */
constexpr float kReferenceHeight = 480.0f;
constexpr float kFontPixels = 13.0f;
constexpr uint32_t kRestyleThreshold = 16u;

double nowMs()
{
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

void applyStyle(float target_height)
{
    ImGuiIO &io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    const float scale = target_height > kReferenceHeight ? target_height / kReferenceHeight : 1.0f;
    ImFontConfig font{};
    font.SizePixels = kFontPixels * scale;
    io.Fonts->AddFontDefault(&font);
    ImGui::StyleColorsDark();
    ImGuiStyle &style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.WindowBorderSize = 0.0f;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.02f, 0.06f, 0.10f, 0.70f);
    style.ScaleAllSizes(scale);
}

/* A small box under the life bars, centred: the title, then one line per
   entry (one per player for the suit switch). */
void buildPanel(const RecompOverlayText &text, float width, float height)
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
    ImGui::PushTextWrapPos(width * 0.94f);
    ImGui::TextUnformatted(text.hint);
    ImGui::PopTextWrapPos();
    ImGui::End();
}

}  // namespace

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
    applyStyle(static_cast<float>(height));
    if (init_backend == nullptr || !init_backend(user)) {
        ImGui::DestroyContext(state.context);
        state.context = nullptr;
        state.failed = true;
        return false;
    }
    state.styled_height = height;
    state.ready = true;
    state.last_ms = nowMs();
    return true;
}

ImDrawData *recomp_overlay_imgui_render(RecompOverlayImgui &state, uint32_t width, uint32_t height,
    const RecompOverlayText &text, void (*invalidate_fonts)(void *), void (*new_frame)(void *),
    void *user)
{
    if (!state.ready) return nullptr;
    ImGui::SetCurrentContext(state.context);

    /* The window is resizable: size the panel for the new height. Ignore small
       jitter (< 16 px) so dragging a border does not rebuild the font atlas
       every frame. The style and font start over so the scale is not applied
       twice; the backend rebuilds the font texture on the next frame. */
    const uint32_t delta = height > state.styled_height
        ? height - state.styled_height : state.styled_height - height;
    if (delta >= kRestyleThreshold) {
        state.styled_height = height;
        ImGui::GetStyle() = ImGuiStyle();
        ImGui::GetIO().Fonts->Clear();
        applyStyle(static_cast<float>(height));
        if (invalidate_fonts != nullptr) invalidate_fonts(user);
    }

    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(width), static_cast<float>(height));
    const double now = nowMs();
    io.DeltaTime = now > state.last_ms ? static_cast<float>((now - state.last_ms) / 1000.0) : 1.0f / 60.0f;
    state.last_ms = now;

    if (new_frame != nullptr) new_frame(user);
    ImGui::NewFrame();
    buildPanel(text, io.DisplaySize.x, io.DisplaySize.y);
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
