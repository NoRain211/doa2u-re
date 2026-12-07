/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_DSOUND_STREAM_ADAPTER_H
#define DOA2U_RECOMP_DSOUND_STREAM_ADAPTER_H

/* Native DirectSoundCreateStream / IDirectSoundStream adapter for DOA2.xbe.
   Feeds decoded XHV voice chat, voice settings preview, and voicemail streams
   directly into dedicated audio_output slots (260..275). */
#include "runtime.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

RecompFunction recomp_dsound_stream_lookup_manual(uint32_t guest_address);
void recomp_dsound_streams_reset(void);
/* Advances queued stream packets on their real-time PCM cadence (skipped on
   hidden rollback frames). */
void recomp_dsound_streams_pump(uint64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif
