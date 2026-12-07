/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_imgui_panel.h"

#include "host_time.h"
#include "imgui.h"
#include "live_chat.h"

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
    return !recomp_overlay_empty(text) || recomp_live_chat_should_draw(recomp_host_monotonic_ms_u64());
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
    const RecompOverlayText *text, void (*invalidate_fonts)(void *), void (*new_frame)(void *),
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
    if (text != nullptr) buildPanel(*text, io.DisplaySize.x, io.DisplaySize.y);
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
