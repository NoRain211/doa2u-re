/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Test-only fallbacks for the Live transport, rollback and TV seams that
   live_xapi.c calls. Link this only into a test target that has no real
   transport, rollback session or TV module. Each stub is weak (or a
   linker alternate name on MSVC), so a strong definition replaces it. */
#include "live_xapi.h"
#include "live_session.h"
#include "live_transport.h"

#include <stdbool.h>
#include <stdint.h>

/* The transport work package's live_transport.c defines the real lookup. Until
   it is linked, this keeps the guest API linkable: weak for the compilers the
   runner uses, a linker alternate name for MSVC. A strong definition (the
   transport, or the guest API test's stub) replaces either one. */
#if defined(_MSC_VER)
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:_recomp_live_transport_lookup=_recomp_live_transport_unbound")
#else
#pragma comment(linker, "/alternatename:recomp_live_transport_lookup=recomp_live_transport_unbound")
#endif
RecompFunction recomp_live_transport_unbound(uint32_t guest_address)
{
    (void)guest_address;
    return NULL;
}
#else
__attribute__((weak)) RecompFunction recomp_live_transport_lookup(uint32_t guest_address)
{
    (void)guest_address;
    return NULL;
}
#endif

/* The same seam for the peer table's logoff, which lives in the transport. */
#if defined(_MSC_VER)
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:_recomp_live_transport_forget=_recomp_live_transport_forget_unbound")
#else
#pragma comment(linker, "/alternatename:recomp_live_transport_forget=recomp_live_transport_forget_unbound")
#endif
void recomp_live_transport_forget_unbound(uint32_t virtual_ina)
{
    (void)virtual_ina;
}
#else
__attribute__((weak)) void recomp_live_transport_forget(uint32_t virtual_ina)
{
    (void)virtual_ina;
}
#endif

/* The QoS probes live in the transport too. Without it there is nothing to
   measure, and live_qos_lookup keeps the shipped 50 ms. */
#if defined(_MSC_VER)
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:_recomp_live_transport_qos_start=_recomp_live_transport_qos_start_unbound")
#pragma comment(linker, "/alternatename:_recomp_live_transport_qos_results=_recomp_live_transport_qos_results_unbound")
#pragma comment(linker, "/alternatename:_recomp_live_transport_qos_stop=_recomp_live_transport_qos_stop_unbound")
#else
#pragma comment(linker, "/alternatename:recomp_live_transport_qos_start=recomp_live_transport_qos_start_unbound")
#pragma comment(linker, "/alternatename:recomp_live_transport_qos_results=recomp_live_transport_qos_results_unbound")
#pragma comment(linker, "/alternatename:recomp_live_transport_qos_stop=recomp_live_transport_qos_stop_unbound")
#endif
bool recomp_live_transport_qos_start_unbound(unsigned slot, const uint32_t *virtual_inas, uint32_t count)
{
    (void)slot;
    (void)virtual_inas;
    (void)count;
    return false;
}
uint32_t recomp_live_transport_qos_results_unbound(unsigned slot, RecompLiveQosEntry *out, uint32_t capacity,
    bool *done)
{
    (void)slot;
    (void)out;
    (void)capacity;
    if (done != NULL) *done = true;
    return 0u;
}
void recomp_live_transport_qos_stop_unbound(unsigned slot) { (void)slot; }
#else
__attribute__((weak)) bool recomp_live_transport_qos_start(unsigned slot, const uint32_t *virtual_inas,
    uint32_t count)
{
    (void)slot;
    (void)virtual_inas;
    (void)count;
    return false;
}
__attribute__((weak)) uint32_t recomp_live_transport_qos_results(unsigned slot, RecompLiveQosEntry *out,
    uint32_t capacity, bool *done)
{
    (void)slot;
    (void)out;
    (void)capacity;
    if (done != NULL) *done = true;
    return 0u;
}
__attribute__((weak)) void recomp_live_transport_qos_stop(unsigned slot) { (void)slot; }
#endif

/* Rollback session state lives in netplay_session.cpp. Targets that link this
   guest API without a rollback session never run hidden rerun frames. */
#if defined(_MSC_VER)
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:_recomp_live_rollback_active=_recomp_live_rollback_active_unbound")
#pragma comment(linker, "/alternatename:_recomp_live_rollback_hidden=_recomp_live_rollback_hidden_unbound")
#pragma comment(linker, "/alternatename:_recomp_live_rollback_frame=_recomp_live_rollback_frame_unbound")
#else
#pragma comment(linker, "/alternatename:recomp_live_rollback_active=recomp_live_rollback_active_unbound")
#pragma comment(linker, "/alternatename:recomp_live_rollback_hidden=recomp_live_rollback_hidden_unbound")
#pragma comment(linker, "/alternatename:recomp_live_rollback_frame=recomp_live_rollback_frame_unbound")
#endif
bool recomp_live_rollback_active_unbound(void) { return false; }
bool recomp_live_rollback_hidden_unbound(void) { return false; }
uint32_t recomp_live_rollback_frame_unbound(void) { return 0u; }
#else
__attribute__((weak)) bool recomp_live_rollback_active(void) { return false; }
__attribute__((weak)) bool recomp_live_rollback_hidden(void) { return false; }
__attribute__((weak)) uint32_t recomp_live_rollback_frame(void) { return 0u; }
#endif

#if defined(_MSC_VER)
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:_recomp_live_tv_tick=_recomp_live_tv_tick_unbound")
#pragma comment(linker, "/alternatename:_recomp_live_tv_reset=_recomp_live_tv_reset_unbound")
#pragma comment(linker, "/alternatename:_recomp_live_tv_on_logoff=_recomp_live_tv_on_logoff_unbound")
#pragma comment(linker, "/alternatename:_recomp_live_tv_spectating=_recomp_live_tv_spectating_unbound")
#else
#pragma comment(linker, "/alternatename:recomp_live_tv_tick=recomp_live_tv_tick_unbound")
#pragma comment(linker, "/alternatename:recomp_live_tv_reset=recomp_live_tv_reset_unbound")
#pragma comment(linker, "/alternatename:recomp_live_tv_on_logoff=recomp_live_tv_on_logoff_unbound")
#pragma comment(linker, "/alternatename:recomp_live_tv_spectating=recomp_live_tv_spectating_unbound")
#endif
void recomp_live_tv_tick_unbound(uint64_t now_ms) { (void)now_ms; }
void recomp_live_tv_reset_unbound(void) {}
void recomp_live_tv_on_logoff_unbound(void) {}
bool recomp_live_tv_spectating_unbound(void) { return false; }
#else
__attribute__((weak)) void recomp_live_tv_tick(uint64_t now_ms) { (void)now_ms; }
__attribute__((weak)) void recomp_live_tv_reset(void) {}
__attribute__((weak)) void recomp_live_tv_on_logoff(void) {}
__attribute__((weak)) bool recomp_live_tv_spectating(void) { return false; }
#endif
