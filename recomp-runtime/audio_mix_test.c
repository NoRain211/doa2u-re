/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "audio_mix.h"
#include "audio_output.h"

#include <stdio.h>

static int fails;
#define CHECK(condition) do { if (!(condition)) { \
    fprintf(stderr, "FAIL audio mix line %d: %s\n", __LINE__, #condition); ++fails; \
} } while (0)

static void defaults(void)
{
    CHECK(recomp_audio_mix_step_db(0u) == -10000);
    CHECK(recomp_audio_mix_step_db(1u) == -2000);
    CHECK(recomp_audio_mix_step_db(5u) == -602);
    CHECK(recomp_audio_mix_step_db(10u) == 0);
    CHECK(recomp_audio_mix_step_db(11u) == 0);
    CHECK(recomp_audio_mix_row(RECOMP_AUDIO_VOLUME_MASTER) == 10u);
    CHECK(recomp_audio_mix_row(RECOMP_AUDIO_VOLUME_MUSIC) == 10u);
    CHECK(recomp_audio_mix_row(RECOMP_AUDIO_VOLUME_VOICE) == 10u);
    CHECK(recomp_audio_mix_row(RECOMP_AUDIO_VOLUME_EFFECTS) == 10u);
    CHECK(recomp_audio_mix_adjust(0u, 0) == 0);
    CHECK(recomp_audio_mix_adjust(RECOMP_AUDIO_OUTPUT_JUKEBOX_SLOT, -1590) == -1590);
    CHECK(recomp_audio_mix_adjust(RECOMP_AUDIO_OUTPUT_SLOTS, 0) == 0); /* an untagged slot */
}

static void categories(void)
{
    /* The host slots start tagged: movie and hit voices are voice, the Jukebox is music. */
    CHECK(recomp_audio_mix_slot_category(RECOMP_AUDIO_OUTPUT_MOVIE_SLOT) == RECOMP_AUDIO_VOICE);
    CHECK(recomp_audio_mix_slot_category(RECOMP_AUDIO_OUTPUT_HIT_VOICE_SLOT) == RECOMP_AUDIO_VOICE);
    CHECK(recomp_audio_mix_slot_category(RECOMP_AUDIO_OUTPUT_HIT_VOICE_SLOT + 1u) == RECOMP_AUDIO_VOICE);
    CHECK(recomp_audio_mix_slot_category(RECOMP_AUDIO_OUTPUT_JUKEBOX_SLOT) == RECOMP_AUDIO_MUSIC);
    CHECK(recomp_audio_mix_slot_category(0u) == RECOMP_AUDIO_EFFECTS);

    /* A music row scales music only. */
    recomp_audio_mix_set_row(RECOMP_AUDIO_VOLUME_MUSIC, 5u);
    CHECK(recomp_audio_mix_adjust(RECOMP_AUDIO_OUTPUT_JUKEBOX_SLOT, 0) == -602);
    CHECK(recomp_audio_mix_adjust(0u, 0) == 0);
    CHECK(recomp_audio_mix_adjust(RECOMP_AUDIO_OUTPUT_HIT_VOICE_SLOT, 0) == 0);

    /* A voice row scales voices only. */
    recomp_audio_mix_set_row(RECOMP_AUDIO_VOLUME_VOICE, 0u);
    CHECK(recomp_audio_mix_adjust(RECOMP_AUDIO_OUTPUT_HIT_VOICE_SLOT, 0) == -10000);
    CHECK(recomp_audio_mix_adjust(RECOMP_AUDIO_OUTPUT_MOVIE_SLOT, -1590) == -10000);
    CHECK(recomp_audio_mix_adjust(RECOMP_AUDIO_OUTPUT_JUKEBOX_SLOT, 0) == -602);

    /* Effects is the fallback category; Master adds to everything. */
    recomp_audio_mix_set_row(RECOMP_AUDIO_VOLUME_EFFECTS, 4u);
    recomp_audio_mix_set_row(RECOMP_AUDIO_VOLUME_MASTER, 5u);
    CHECK(recomp_audio_mix_adjust(0u, 0) == -1398);
    recomp_audio_mix_set_slot(0u, RECOMP_AUDIO_MUSIC);
    CHECK(recomp_audio_mix_adjust(0u, 0) == -1204); /* Master 5 plus Music 5 */
    CHECK(recomp_audio_mix_adjust(1u, 0) == -1398);
    CHECK(recomp_audio_mix_adjust(0u, -9900) == -10000);
    CHECK(recomp_audio_mix_adjust(0u, 100) == -1104); /* never above unity */
    CHECK(recomp_audio_mix_row(RECOMP_AUDIO_VOLUME_MASTER) == 5u);
    CHECK(recomp_audio_mix_row(RECOMP_AUDIO_VOLUME_MUSIC) == 5u);

    /* Muting Master mutes every slot. */
    recomp_audio_mix_set_row(RECOMP_AUDIO_VOLUME_MASTER, 0u);
    CHECK(recomp_audio_mix_adjust(0u, 0) == -10000);
    CHECK(recomp_audio_mix_adjust(RECOMP_AUDIO_OUTPUT_JUKEBOX_SLOT, -1590) == -10000);
}

static void game_categories(void)
{
    CHECK(recomp_audio_mix_sound_category(0x15u) == RECOMP_AUDIO_MUSIC);
    CHECK(recomp_audio_mix_sound_category(0x24u) == RECOMP_AUDIO_MUSIC);
    CHECK(recomp_audio_mix_sound_category(0x16u) == RECOMP_AUDIO_VOICE);
    CHECK(recomp_audio_mix_sound_category(0x17u) == RECOMP_AUDIO_VOICE);
    CHECK(recomp_audio_mix_sound_category(0x18u) == RECOMP_AUDIO_VOICE);
    CHECK(recomp_audio_mix_sound_category(0x19u) == RECOMP_AUDIO_VOICE);
    CHECK(recomp_audio_mix_sound_category(0x1au) == RECOMP_AUDIO_EFFECTS);
    CHECK(recomp_audio_mix_sound_category(0x25u) == RECOMP_AUDIO_EFFECTS);
    CHECK(recomp_audio_mix_sound_category(0u) == RECOMP_AUDIO_EFFECTS);

    CHECK(recomp_audio_mix_format_category(44100u, 16u, 2u) == RECOMP_AUDIO_MUSIC);
    CHECK(recomp_audio_mix_format_category(44100u, 16u, 1u) == RECOMP_AUDIO_VOICE);
    CHECK(recomp_audio_mix_format_category(22050u, 16u, 1u) == RECOMP_AUDIO_EFFECTS);
    CHECK(recomp_audio_mix_format_category(44100u, 8u, 2u) == RECOMP_AUDIO_EFFECTS);
}

int main(void)
{
    defaults();
    categories();
    game_categories();
    if (fails == 0) puts("PASS audio mix rows, slots and categories");
    return fails == 0 ? 0 : 1;
}
