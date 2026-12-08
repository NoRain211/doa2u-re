/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_hud.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void expect(const char *what, int ok)
{
    if (!ok) {
        fprintf(stderr, "FAIL overlay hud: %s\n", what);
        ++failures;
    }
}

int main(void)
{
    RecompOverlayFrameData fd;
    RecompOverlayNetplayStats ns;
    RecompOverlayHudSnapshot all;

    recomp_overlay_hud_set_hidden(false);
    recomp_overlay_hud_publish_frame_data(NULL);
    recomp_overlay_hud_publish_netplay(NULL);
    expect("empty initially", !recomp_overlay_hud_any_visible() && !recomp_overlay_hud_frame_data_visible() &&
        !recomp_overlay_hud_take_all(&all));

    memset(&fd, 0, sizeof fd);
    fd.visible = true;
    fd.page = RECOMP_FRAME_DATA_PAGE_RIGHT;
    fd.locked = true;
    fd.side[0].valid = true;
    fd.side[0].startup = 14u;
    fd.side[0].active = 4u;
    fd.side[0].recovery = 5u;
    fd.side[0].damage = 37u;
    fd.side[0].damage_pct = 100u;
    fd.side[0].combo_damage = 37u;
    fd.side[0].max_combo = 64u;
    fd.side[0].move_category = RECOMP_MOVE_CAT_MID_K;
    fd.side[0].move_kind = RECOMP_MOVE_KIND_STRIKE;
    fd.side[0].tracking = RECOMP_MOVE_TRACKING_NO;
    recomp_overlay_hud_publish_frame_data(&fd);
    expect("frame data makes overlay visible",
        recomp_overlay_hud_any_visible() && recomp_overlay_hud_frame_data_visible());

    expect("frame data round-trips via take_all",
        recomp_overlay_hud_take_all(&all) && all.frame_data.visible && !all.netplay.visible &&
        all.frame_data.page == RECOMP_FRAME_DATA_PAGE_RIGHT && all.frame_data.locked &&
        all.frame_data.side[0].startup == 14u && all.frame_data.side[0].active == 4u &&
        all.frame_data.side[0].recovery == 5u && all.frame_data.side[0].damage == 37u &&
        all.frame_data.side[0].max_combo == 64u &&
        all.frame_data.side[0].move_category == RECOMP_MOVE_CAT_MID_K &&
        all.frame_data.side[0].tracking == RECOMP_MOVE_TRACKING_NO);

    /* Stale frame-data snapshot expires automatically after RECOMP_OVERLAY_HUD_STALE_MS. */
    recomp_overlay_hud_publish_frame_data_at(&fd, 1000.0);
    expect("fresh snapshot stays visible within window",
        recomp_overlay_hud_take_all_at(&all, 1100.0) && all.frame_data.visible);
    expect("stale snapshot expires when unrefreshed",
        !recomp_overlay_hud_take_all_at(&all, 1000.0 + (double)RECOMP_OVERLAY_HUD_STALE_MS + 1.0) &&
        !all.frame_data.visible);

    /* Both HUDs active together + photo-mode hide suppresses both without losing state. */
    recomp_overlay_hud_publish_frame_data(&fd);
    memset(&ns, 0, sizeof ns);
    ns.visible = true;
    ns.ping_known = true;
    ns.ping_ms = 37u;
    ns.jitter_ms = 4u;
    ns.delay = 2u;
    ns.window = 4u;
    ns.rollback_last = 2u;
    ns.rollback_max_1s = 5u;
    ns.history_count = 2u;
    ns.history[0] = (RecompOverlayNetplayPoint){35u, 0u, 0u, 1u};
    ns.history[1] = (RecompOverlayNetplayPoint){42u, 2u, 1u, 1u};
    recomp_overlay_hud_publish_netplay(&ns);

    expect("take_all returns both panels atomically",
        recomp_overlay_hud_take_all(&all) && all.frame_data.visible && all.netplay.visible &&
        all.frame_data.side[0].damage == 37u && all.netplay.ping_ms == 37u);

    recomp_overlay_hud_set_hidden(true);
    expect("hidden suppresses both HUDs",
        recomp_overlay_hud_hidden() && !recomp_overlay_hud_any_visible() &&
        !recomp_overlay_hud_frame_data_visible() &&
        !recomp_overlay_hud_take_all(&all) && !all.frame_data.visible && !all.netplay.visible);
    recomp_overlay_hud_set_hidden(false);
    expect("unhiding restores visibility", recomp_overlay_hud_any_visible());

    recomp_overlay_hud_publish_frame_data_at(&fd, 1000.0);
    recomp_overlay_hud_publish_netplay_at(&ns, 1200.0);
    expect("stale frame data expires while netplay remains visible",
        recomp_overlay_hud_take_all_at(&all, 1000.0 + (double)RECOMP_OVERLAY_HUD_STALE_MS + 1.0) &&
        !all.frame_data.visible && all.netplay.visible);
    expect("stale netplay snapshot expires too",
        !recomp_overlay_hud_take_all_at(&all, 1200.0 + (double)RECOMP_OVERLAY_HUD_STALE_MS + 1.0) &&
        !all.netplay.visible);
    recomp_overlay_hud_publish_netplay(&ns);

    /* Clearing frame data leaves netplay visible. */
    recomp_overlay_hud_publish_frame_data(NULL);
    expect("netplay keeps overlay visible after frame data clears",
        recomp_overlay_hud_any_visible() && !recomp_overlay_hud_frame_data_visible());
    expect("netplay round-trips",
        recomp_overlay_hud_take_all(&all) && all.netplay.visible && !all.frame_data.visible &&
        all.netplay.ping_ms == 37u && all.netplay.jitter_ms == 4u &&
        all.netplay.delay == 2u && all.netplay.window == 4u &&
        all.netplay.rollback_last == 2u && all.netplay.rollback_max_1s == 5u &&
        all.netplay.history_count == 2u && all.netplay.history[1].ping_ms == 42u &&
        all.netplay.history[1].rollback == 2u && all.netplay.history[1].stalled == 1u);

    recomp_overlay_hud_publish_netplay(NULL);
    expect("clearing both hides overlay", !recomp_overlay_hud_any_visible());

    return failures == 0 ? 0 : 1;
}
