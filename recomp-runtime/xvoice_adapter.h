/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_XVOICE_ADAPTER_H
#define DOA2U_RECOMP_XVOICE_ADAPTER_H

#include "runtime.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Native XDK 5849 XVoice Media Object adapter: exposes the virtual Xbox
   Communicator mic/headphone XMOs backed by SDL3 host microphone capture. */
RecompFunction recomp_xvoice_lookup_manual(uint32_t guest_address);
void recomp_xvoice_pump(uint64_t now_ms);
void recomp_xvoice_poll_mute_key(bool key_down, bool text_wanted);
void recomp_xvoice_reset(void);

#ifdef __cplusplus
}
#endif

#endif
