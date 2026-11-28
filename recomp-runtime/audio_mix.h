/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_AUDIO_MIX_H
#define DOA2U_RECOMP_AUDIO_MIX_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* PC SETTINGS' Audio page scales the host mix in four rows. Master applies to
   every slot; Music, Voice and Effects apply to the slots tagged with their
   category. Each row is ten 10% steps, so 10 (100%) is the loudness the game
   had before the rows existed, and 0 mutes that category. */
enum RecompAudioVolumeRow {
    RECOMP_AUDIO_VOLUME_MASTER = 0,
    RECOMP_AUDIO_VOLUME_MUSIC,
    RECOMP_AUDIO_VOLUME_VOICE,
    RECOMP_AUDIO_VOLUME_EFFECTS,
    RECOMP_AUDIO_VOLUME_COUNT
};

enum RecompAudioCategory {
    RECOMP_AUDIO_EFFECTS = 0,
    RECOMP_AUDIO_MUSIC,
    RECOMP_AUDIO_VOICE,
    RECOMP_AUDIO_CATEGORY_COUNT
};

/* Ten steps, 0 being -100 dB (the backend's mute) and 10 being unity. */
#define RECOMP_AUDIO_VOLUME_STEPS 10u

void recomp_audio_mix_set_row(unsigned row, unsigned step);
unsigned recomp_audio_mix_row(unsigned row);

/* The hundredths-of-a-dB offset a step contributes; step 0 is the backend's
   mute, so adjust() also clamps a muted category to -10000. */
int32_t recomp_audio_mix_step_db(unsigned step);

/* Tags a host output slot. Slots start as effects except the movie, hit voice
   and jukebox slots, which audio_mix.c gives voice and music. */
void recomp_audio_mix_set_slot(uint32_t slot, unsigned category);
unsigned recomp_audio_mix_slot_category(uint32_t slot);

/* The hundredths-of-a-dB offset of one category's row, for logs and tests. */
int32_t recomp_audio_mix_category_db(unsigned category);

/* Adds Master and the slot's category to a submit volume, in hundredths of a
   dB, clamped to the backend's [-10000, 0]. Safe from the game thread, the
   output pump and the movie thread. */
int32_t recomp_audio_mix_adjust(uint32_t slot, int32_t volume_hundredth_db);

/* The game's own SFX category (game_sfx_id_category / game_sfx_start_voice's byte):
   0x15 and 0x24 carry the Music multiplier, 0x16..0x19 the Voice one, and the
   rest the S.E. one. */
unsigned recomp_audio_mix_sound_category(unsigned sound_category);

/* The fallback for a DirectSound buffer neither the game's SFX table nor an
   ADX player owns: 44.1 kHz 16-bit stereo is music, mono voice, anything else effects. */
unsigned recomp_audio_mix_format_category(uint32_t rate, uint32_t bits, uint32_t channels);

#ifdef __cplusplus
}
#endif

#endif
