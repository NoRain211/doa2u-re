/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_VOICE_H
#define DOA2U_RECOMP_LIVE_VOICE_H

/* Host voice chat: 48 kHz Opus between runners, beside the game's own XHV
   voice (8 kHz, carried as game datagram type 7). The game still decides who
   talks and who hears: this reads its voice state each shown frame and never
   writes guest memory. Off with RECOMP_VOICE_CODEC=xhv, which leaves the
   game's own voice alone. While voice is off (recomp_voice_output_off: Voice
   Chat Off, which RECOMP_VOICE=0 forces, or VOICE OUTPUT OFF), it neither
   captures, sends nor plays, and drops the frames that arrive.

   Sending: while the game's XHV engine runs (0xf24ae8) and the local talker on
   the active port (0xf24b60, talkers at 0xf24b78, 0x20 each) has voice on
   (+4 == 1), 20 ms frames of the host microphone pass the game's Voice Mask
   (g_voice_mask 0xf24b44, voice_mask_dsp.h), are Opus-encoded (VOIP, 24 kb/s,
   DTX, in-band FEC) and go to each registered, unmuted remote talker
   (g_remote_talkers 0xf24bf8, 7 x 0x1c: +0 registered, +4 muted, +8 XUID)
   whose session record (0xf192a8, XUID +0, address +0x18) names a peer the
   transport has seen send Opus voice; silent DTX frames are not sent. As the
   game does (voice_send_batch 0x2a69d0), nothing goes out while the signed-in
   user's XUID flags (0xf1d2e8 + index 0xf1cb0c * 0x70, +8) forbid voice.
   On the voice settings pages (0xf24b00 == 1, loopback talker 0xf24cbc
   registered) the same encoded frames are decoded locally and played on the
   first host voice slot, and recomp_live_voice_preview_active() tells the XHV
   playback adapters to stay quiet so only this preview is heard.

   Receiving: each remote talker's frames go through a small jitter buffer
   (40-60 ms), lost frames are concealed from the next frame's FEC or Opus PLC
   for up to 60 ms, and the PCM plays on a host voice slot of its own, scaled
   by RECOMP_VOICE_VOLUME (percent, 0..200, default 100). */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Once per shown frame, on the runtime thread; does nothing on a hidden
   rollback frame. */
void recomp_live_voice_pump(uint64_t now_ms);
void recomp_live_voice_reset(void);
bool recomp_live_voice_preview_active(void);
/* voice_is_talking (0x2a6bd0) for one XUID: true with *talking set when the
   host answers for it (a registered, unmuted remote talker on an Opus peer:
   a frame played in the last 200 ms); false leaves the game's own answer,
   as always during a rollback session, whose frames must replay the same. */
bool recomp_live_voice_talking(uint64_t xuid, uint32_t *talking);

#ifdef __cplusplus
}
#endif

#endif
