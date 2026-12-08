/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "overlay_text.h"

#include <stdio.h>
#include <string.h>

static int failures;

static void publish(RecompOverlaySource source, const char *title)
{
    RecompOverlayText text;
    recomp_overlay_clear(&text);
    recomp_overlay_set_title(&text, title);
    recomp_overlay_publish(source, &text);
}

static void expect_shown(const char *what, const char *title)
{
    RecompOverlayText shown;
    recomp_overlay_take(&shown);
    if (strcmp(shown.title, title) != 0) {
        fprintf(stderr, "FAIL %s: \"%s\"\n", what, shown.title);
        ++failures;
    }
}

int main(void)
{
    expect_shown("nothing published draws nothing", "");
    publish(RECOMP_OVERLAY_FREE_CAMERA, "Free camera");
    expect_shown("the free camera panel shows", "Free camera");
    publish(RECOMP_OVERLAY_QUIT_PROMPT, "Quit?");
    expect_shown("the quit prompt covers it", "Quit?");
    publish(RECOMP_OVERLAY_FREE_CAMERA, "Free camera");
    expect_shown("a free camera republish keeps the prompt", "Quit?");
    publish(RECOMP_OVERLAY_QUIT_PROMPT, "");
    expect_shown("closing the prompt brings the panel back", "Free camera");
    publish(RECOMP_OVERLAY_FREE_CAMERA, "");
    expect_shown("both empty draws nothing", "");

    /* Camera HUD metadata and control chips survive publish/take and clear cleanly. */
    RecompOverlayText cam, taken;
    recomp_overlay_clear(&cam);
    cam.camera.active = true;
    cam.camera.photo_mode = true;
    cam.camera.speed_multiplier = 4.0f;
    recomp_overlay_add_control(&cam, 0u, "L1", '+', "R-Stick", "Roll");
    recomp_overlay_add_control(&cam, 1u, "Cross", '\0', NULL, "Boost");
    recomp_overlay_publish(RECOMP_OVERLAY_FREE_CAMERA, &cam);
    recomp_overlay_take(&taken);
    if (!taken.camera.active || taken.camera.control_count != 2u ||
        strcmp(taken.camera.controls[0].key, "L1") != 0 ||
        taken.camera.controls[0].joiner != '+' ||
        strcmp(taken.camera.controls[0].key2, "R-Stick") != 0 ||
        strcmp(taken.camera.controls[1].label, "Boost") != 0) {
        fprintf(stderr, "FAIL camera HUD publish/take\n");
        ++failures;
    }
    publish(RECOMP_OVERLAY_FREE_CAMERA, "");
    return failures == 0 ? 0 : 1;
}
