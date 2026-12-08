/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_hud.h"
#include "overlay_hud_draw.h"
#include "overlay_imgui_panel.h"
#include "overlay_text.h"

#include "imgui.h"

#include <cstdio>
#include <cstring>

namespace {

int failures = 0;

void expect(const char *what, bool ok)
{
    if (!ok) {
        std::fprintf(stderr, "FAIL overlay imgui panel: %s\n", what);
        ++failures;
    }
}

bool insideRect(const RecompOverlayHudRect &inner, const RecompOverlayHudRect &outer)
{
    return inner.valid && outer.valid &&
        inner.x0 >= outer.x0 - 1.0f && inner.y0 >= outer.y0 - 1.0f &&
        inner.x1 <= outer.x1 + 1.0f && inner.y1 <= outer.y1 + 1.0f &&
        inner.width() > 0.0f && inner.height() > 0.0f;
}

bool disjoint(const RecompOverlayHudRect &a, const RecompOverlayHudRect &b)
{
    if (!a.valid || !b.valid) return true;
    return a.x1 <= b.x0 + 0.5f || b.x1 <= a.x0 + 0.5f ||
        a.y1 <= b.y0 + 0.5f || b.y1 <= a.y0 + 0.5f;
}

bool stubInit(void *)
{
    unsigned char *pixels = nullptr;
    int w = 0, h = 0;
    ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
    return pixels != nullptr && w > 0 && h > 0;
}

void stubInvalidateFonts(void *)
{
    unsigned char *pixels = nullptr;
    int w = 0, h = 0;
    ImGui::GetIO().Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
}

void stubNewFrame(void *) {}
void stubShutdown(void *) {}

void testLayoutGeometry()
{
    struct Case {
        const char *name;
        float w, h, aspect;
        bool online;
    };
    const Case cases[] = {
        {"640x480 4:3 offline", 640.0f, 480.0f, 4.0f / 3.0f, false},
        {"960x720 4:3 offline", 960.0f, 720.0f, 4.0f / 3.0f, false},
        {"1280x720 pillarboxed 4:3 online", 1280.0f, 720.0f, 4.0f / 3.0f, true},
        {"1920x1080 16:9 offline", 1920.0f, 1080.0f, 16.0f / 9.0f, false},
        {"1920x1080 16:9 online", 1920.0f, 1080.0f, 16.0f / 9.0f, true},
        {"3440x1440 21:9 online", 3440.0f, 1440.0f, 3440.0f / 1440.0f, true},
        {"5120x1440 32:9 online", 5120.0f, 1440.0f, 5120.0f / 1440.0f, true},
        {"3840x2160 4K offline", 3840.0f, 2160.0f, 16.0f / 9.0f, false},
        {"400x600 narrow portrait online", 400.0f, 600.0f, 0.0f, true},
    };
    for (const auto &c : cases) {
        const RecompOverlayHudLayout l = recomp_overlay_hud_compute_layout(
            c.w, c.h, c.aspect, true, c.online, !c.online, true);
        const RecompOverlayHudRect screen{true, 0.0f, 0.0f, c.w, c.h};
        expect(c.name, insideRect(l.picture, screen) &&
            insideRect(l.skill, l.picture) &&
            insideRect(l.netplay, l.picture) &&
            disjoint(l.skill, l.netplay));
        if (!c.online) {
            /* Offline: top Frame Meter clears top info bar (74/480), bottom Skill Info
               clears Sparring input display (426/480), and lifted Hold Feedback (286..320/480)
               clears both Meter and Skill Info. */
            const float info_bar_bottom = l.picture.y0 + l.picture.height() * (74.0f / 480.0f);
            const float hold_top = l.picture.y0 + l.picture.height() * (286.0f / 480.0f);
            const float hold_bottom = l.picture.y0 + l.picture.height() * (320.0f / 480.0f);
            const float input_top = l.picture.y0 + l.picture.height() * (424.0f / 480.0f);
            expect("offline meter inside picture & below top info bar",
                insideRect(l.meter, l.picture) && l.meter.y0 >= info_bar_bottom &&
                l.meter.y1 <= hold_top);
            expect("offline skill clears lifted hold feedback & bottom input display",
                l.skill.y0 >= hold_bottom && l.skill.y1 <= input_top);
            expect("offline skill and meter disjoint", disjoint(l.skill, l.meter));
        }
    }

    /* 4:3 game in 16:9 window must keep both panels off the pillarbox bars (0..160 and 1120..1280). */
    const RecompOverlayHudLayout pb = recomp_overlay_hud_compute_layout(
        1280.0f, 720.0f, 4.0f / 3.0f, true, true, false, true);
    expect("pillarbox 4:3 panels stay inside active picture",
        pb.picture.x0 >= 159.0f && pb.picture.x1 <= 1121.0f &&
        pb.skill.x0 >= pb.picture.x0 && pb.skill.x1 <= pb.picture.x1 &&
        pb.netplay.x0 >= pb.picture.x0 && pb.netplay.x1 <= pb.picture.x1);
}

}  // namespace

int main()
{
    testLayoutGeometry();

    RecompOverlayImgui state{};
    expect("imgui starts and builds Roboto font atlas",
        recomp_overlay_imgui_start(state, 1080u, stubInit, nullptr));
    expect("four font slots loaded",
        state.font_panel != nullptr && state.font_body != nullptr &&
        state.font_header != nullptr && state.font_small != nullptr);

    RecompOverlayText empty_text{};
    recomp_overlay_clear(&empty_text);
    recomp_overlay_hud_set_hidden(false);
    recomp_overlay_hud_publish_frame_data(nullptr);
    recomp_overlay_hud_publish_netplay(nullptr);

    /* Worst-case strings across all 3 pages + top Frame Meter */
    RecompOverlayFrameData fd{};
    fd.visible = true;
    fd.side[0].valid = true;
    fd.side[0].startup = 14u;
    fd.side[0].active = 4u;
    fd.side[0].recovery = 25u;
    fd.side[0].outcome = 2u;
    fd.side[0].advantage = -12;
    fd.side[0].counter = 2u;
    fd.side[0].damage = 137u;
    fd.side[0].damage_pct = 150u;
    fd.side[0].combo_damage = 137u;
    fd.side[0].max_combo = 240u;
    fd.side[0].crit_damage = 45u;
    fd.side[0].crit_limit = 60u;
    fd.side[0].status = RECOMP_FIGHTER_STATUS_CRITICAL_STUN;
    fd.side[0].facing = 1u;
    fd.side[0].move_category = RECOMP_MOVE_CAT_MID_K;
    fd.side[0].move_kind = RECOMP_MOVE_KIND_DOWN_ATTACK;
    fd.side[0].tracking = RECOMP_MOVE_TRACKING_NO;
    fd.side[1] = fd.side[0];
    fd.side[1].move_category = RECOMP_MOVE_CAT_HIGH;
    fd.side[1].move_kind = RECOMP_MOVE_KIND_HOLD;
    fd.meter.visible = true;
    fd.meter.length = 24u;
    for (unsigned i = 0u; i < 24u; ++i) {
        fd.meter.phases[0][i] = i < 14u ? 1u : i < 18u ? 2u : 3u;
        fd.meter.phases[1][i] = i >= 14u ? 4u : 0u;
    }
    fd.meter.summary_valid = true;
    fd.meter.attacker = 0u;
    fd.meter.startup = 14u;
    fd.meter.has_total = true;
    fd.meter.total = 23u;
    fd.meter.has_advantage = true;
    fd.meter.advantage = 2;

    for (uint8_t page = 0u; page < RECOMP_FRAME_DATA_PAGES; ++page) {
        fd.page = page;
        fd.locked = (page == RECOMP_FRAME_DATA_PAGE_RIGHT);
        recomp_overlay_hud_publish_frame_data(&fd);
        ImDrawData *dd = recomp_overlay_imgui_render(state, 1920u, 1080u, 16.0f / 9.0f, &empty_text,
            stubInvalidateFonts, stubNewFrame, nullptr);
        expect("frame data page emits draw commands",
            dd != nullptr && dd->CmdListsCount > 0 && dd->TotalVtxCount > 100);
    }

    /* Reworked Netplay Data UI rendered simultaneously with Frame Data */
    RecompOverlayNetplayStats ns{};
    ns.visible = true;
    ns.ping_known = true;
    ns.ping_ms = 37u;
    ns.jitter_ms = 4u;
    ns.delay = 2u;
    ns.window = 4u;
    ns.rollback_last = 2u;
    ns.rollback_max_1s = 5u;
    ns.stalled = true;
    ns.relay = true;
    ns.history_count = 16u;
    for (unsigned i = 0u; i < 16u; ++i) {
        ns.history[i].ping_ms = static_cast<uint16_t>(30u + i * 2u);
        ns.history[i].rollback = static_cast<uint8_t>(i % 4u);
        ns.history[i].stalled = (i == 15u) ? 1u : 0u;
        ns.history[i].ping_known = i >= 2u ? 1u : 0u; /* first buckets predate the ping */
    }
    recomp_overlay_hud_publish_netplay(&ns);

    /* Test 480p, 4:3 720p, 1080p, 4K, 21:9, and narrow 400x600 without crashing */
    const uint32_t sizes[6][2] = {
        {640u, 480u}, {960u, 720u}, {1920u, 1080u},
        {3840u, 2160u}, {3440u, 1440u}, {400u, 600u},
    };
    for (const auto &sz : sizes) {
        const float aspect = static_cast<float>(sz[0]) / static_cast<float>(sz[1]);
        ImDrawData *dd = recomp_overlay_imgui_render(state, sz[0], sz[1], aspect, &empty_text,
            stubInvalidateFonts, stubNewFrame, nullptr);
        expect("combined frame data + netplay renders cleanly across resolutions",
            dd != nullptr && dd->CmdListsCount > 0 && dd->TotalVtxCount > 200);
    }

    /* Photo mode / hide suppresses both HUD panels completely */
    recomp_overlay_hud_set_hidden(true);
    ImDrawData *dd_hidden = recomp_overlay_imgui_render(state, 1920u, 1080u, 16.0f / 9.0f, &empty_text,
        stubInvalidateFonts, stubNewFrame, nullptr);
    expect("photo mode hide draws nothing", dd_hidden == nullptr);
    recomp_overlay_hud_set_hidden(false);

    /* Free camera modal text suppresses fight HUDs so hint never overlaps Skill Info.
       Dear ImGui defers brand-new AlwaysAutoResize windows by one frame to measure
       their size, so frame 1 returning nullptr also confirms the ForegroundDrawList
       fight HUDs were suppressed; frame 2 then emits the modal panel draw lists. */
    RecompOverlayText cam_text{};
    recomp_overlay_clear(&cam_text);
    recomp_overlay_set_title(&cam_text, "Free Camera");
    recomp_overlay_set_hint(&cam_text, "WASD move");
    ImDrawData *dd_cam_first = recomp_overlay_imgui_render(state, 1920u, 1080u, 16.0f / 9.0f, &cam_text,
        stubInvalidateFonts, stubNewFrame, nullptr);
    expect("modal text suppresses fight HUDs on first frame", dd_cam_first == nullptr);
    ImDrawData *dd_cam = recomp_overlay_imgui_render(state, 1920u, 1080u, 16.0f / 9.0f, &cam_text,
        stubInvalidateFonts, stubNewFrame, nullptr);
    expect("modal text renders cleanly", dd_cam != nullptr && dd_cam->CmdListsCount > 0);

    /* Netplay alone (lockstep + loopback variants) */
    recomp_overlay_hud_publish_frame_data(nullptr);
    ns.window = 0u;
    ns.stalled = false;
    ns.loopback = true;
    recomp_overlay_hud_publish_netplay(&ns);
    ImDrawData *dd_net = recomp_overlay_imgui_render(state, 1920u, 1080u, 16.0f / 9.0f, &empty_text,
        stubInvalidateFonts, stubNewFrame, nullptr);
    expect("netplay alone renders cleanly",
        dd_net != nullptr && dd_net->CmdListsCount > 0 && dd_net->TotalVtxCount > 80);

    recomp_overlay_hud_publish_netplay(nullptr);
    recomp_overlay_imgui_shutdown(state, stubShutdown, nullptr);
    expect("shutdown resets state", !state.ready && state.context == nullptr && state.font_body == nullptr);

    return failures == 0 ? 0 : 1;
}
