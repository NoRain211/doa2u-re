/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_imgui_panel.h"
#include "host_time.h"
#include "overlay_hud.h"
#include "overlay_hud_draw.h"
#include "overlay_roboto_font.h"

#include "imgui.h"

#include <algorithm>
#include <cstdio>

namespace {

constexpr float kReferenceHeight = 480.0f;
constexpr float kFontPixels = 13.0f;
constexpr uint32_t kRestyleThreshold = 16u;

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
    style.WindowRounding = 6.0f;
    style.WindowBorderSize = 0.0f;
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.02f, 0.06f, 0.10f, 0.70f);
    style.ScaleAllSizes(scale);
}

void buildTextPanel(const RecompOverlayText &text, float width, float height)
{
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
    float display_aspect, const RecompOverlayText &text,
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

    const bool has_modal_text = !recomp_overlay_empty(&text);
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
        buildTextPanel(text, io.DisplaySize.x, io.DisplaySize.y);
    }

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
