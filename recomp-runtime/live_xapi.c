/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "live_xapi.h"
#include "live_backend.h"
#include "live_session.h"
#include "live_xapi_internal.h"
#include "live_transport.h"
#include "kernel_abi.h"
#include "platform_random.h"
#include "rollback.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/* live_transport.c owns the peer table; a logoff forgets every route it holds.
   The fallback at the bottom of this file covers the targets that link this
   guest API without the transport, as recomp_live_transport_lookup's does. */
void recomp_live_transport_forget(uint32_t virtual_ina);

/* Set by the runner: the guest logged on, or closed the task that carried the
   logon. A failed logon the game then closes counts as leaving. */
void (*recomp_live_online_hook)(bool online) = NULL;

/* DOA TV lifecycle hooks (live_tv.c); weak fallbacks keep standalone tests linkable. */
void recomp_live_tv_tick(uint64_t now_ms);
void recomp_live_tv_reset(void);
void recomp_live_tv_on_logoff(void);
bool recomp_live_tv_spectating(void);

static const void *live_logon_task; /* the task of the newest logon */

static void live_online_changed(bool online)
{
    if (recomp_live_online_hook != NULL) recomp_live_online_hook(online);
}

/* The guest's statically linked XOnline/XNet service, replaced at the API
   boundary (docs/xbox-live.md). Every entry is a stdcall thunk whose argument
   count was read from the function's RET in the retail executable; the
   handlers read their arguments with kernel_arg() and finish with
   kernel_return(count, result), which applies the same cleanup.

   Guest layouts are named below, from the retail call sites. */
enum {
    LIVE_USER_RECORD_BYTES = 0x70,
    LIVE_LOGON_USERS = 4, /* XOnlineLogon takes one user per controller */
    LIVE_USER_XUID = 0x00,
    LIVE_USER_GAMERTAG = 0x0c,

    LIVE_SEARCH_RECORD_BYTES = 0x2f4,
    LIVE_SEARCH_KID = 0x04,
    LIVE_SEARCH_XNADDR = 0x0c,
    LIVE_SEARCH_KEY = 0x30,
    LIVE_SEARCH_SLOTS = 0x40,
    LIVE_SEARCH_ATTRIBUTES = 0x54,
    LIVE_SEARCH_HEADER_BYTES = LIVE_SEARCH_ATTRIBUTES,

    LIVE_ATTRIBUTE_BYTES = RECOMP_LIVE_ATTRIBUTES_BYTES,
    LIVE_ATTRIBUTE_COUNT = 27,
    LIVE_ATTRIBUTE_ENTRY_BYTES = 16,

    /* XONLINE_FRIEND, 0x56 bytes: the library's GetLatest copies 0x15 dwords
       and a word out of its own 0x74-byte record (xonline_friends_get_latest,
       0x39f69e), which fills the gamertag at +0x0c (FUN_003a0734) and the
       presence at +0x34/+0x35 (xonline_friend_record_update, 0x3a0559). The
       game reads +0x0c through get_friend_entry (0x2a0010, record + 0xc), the
       state flags at +0x1c through get_friend_id/friend_invite_state/
       friend_ui_state (0x2a0030), the session id at +0x28 and the title at
       +0x30 (XOnlineMatchSessionFindFromID takes record +0x28/+0x2c in
       online_find_match_session_from_id). */
    LIVE_FRIEND_RECORD_BYTES = 0x56,
    LIVE_FRIEND_XUID = 0x00,
    LIVE_FRIEND_GAMERTAG = 0x0c,
    LIVE_FRIEND_FLAGS = 0x1c,
    LIVE_FRIEND_KID = 0x28,
    LIVE_FRIEND_TITLE = 0x30,
    LIVE_FRIEND_PRESENCE_LENGTH = 0x34,
    LIVE_FRIEND_PRESENCE = 0x35,
    LIVE_FRIEND_PRESENCE_BYTES = 2, /* what the game sends for itself (0x7bfdf0) */
    /* g_presence_state_blob (0x7bfdf0), the first of those two bytes: the XBE
       data section initializes it to 1 and nothing writes it. The same byte is
       the game number in friend_title_name's L"DEAD OR ALIVE %d ULTIMATE". */
    LIVE_FRIEND_SELF_PRESENCE = 1,

    LIVE_MUTE_RECORD_BYTES = 0x10,

    /* XNQOS: dwNumProbes at +0, dwNumPending at +4, then one 0x18-byte
       XNQOSINFO per queried address from +8. The game reads entry+0 (bit 0 =
       complete, bit 2 = target disabled) and entry+0xe (u16 median RTT in
       ms); see the comment above live_qos_lookup. A search can query all 25
       result slots, so one handle must carry 25 entries, not eight. */
    LIVE_QOS_HANDLES = 8, /* one search plus up to seven session peers */
    LIVE_QOS_ENTRIES = RECOMP_LIVE_MAX_RESULTS,
    LIVE_QOS_ENTRY_BYTES = 0x18,
    LIVE_QOS_BYTES = 8 + LIVE_QOS_ENTRIES * LIVE_QOS_ENTRY_BYTES,
    LIVE_QOS_FLAGS = 0x00,
    LIVE_QOS_PROBES_SENT = 0x02,   /* XNQOSINFO cProbesXmit */
    LIVE_QOS_PROBES_RECEIVED = 0x04, /* cProbesRecv; sent - received is the loss */
    LIVE_QOS_MIN_RTT = 0x0c,       /* wRttMinInMsecs */
    LIVE_QOS_MEDIAN_RTT = 0x0e,    /* wRttMedInMsecs */
    LIVE_QOS_COMPLETE = 0x01,
    LIVE_QOS_CONTACTED = 0x02,
    LIVE_QOS_MISSING_RTT_MS = 0xffff, /* what the game reads as "no quality" */
    LIVE_QOS_DEFAULT_RTT_MS = 50,     /* (50*3+199)/100 = 3, the shipped delay */

    LIVE_TASK_SLOTS = 16,
    LIVE_DETACHED_REQUESTS = 8,
};

/* Profile binding seam (temporary): a save keeps the XUID it
   was created with at 0x7ef8e0 + 0xabe8. A profile made under another account
   makes the account page say the account cannot be found, so the user query
   writes the logged-on player's XUID over it in memory. The save itself still
   carries the old value; the seam goes when profiles learn the account. */
enum { LIVE_PROFILE_XUID = 0x007ef8e0u + 0xabe8u };

/* The title this executable is. XOnlineStartup's initializer FUN_00393e99
   copies it from *(XBE certificate + 8) into the library singleton and
   XOnlineTitleIdIsSameTitle compares against that dword; the certificate at
   0x10184 in DOA2.xbe holds 0x54430006 and an empty name field, so the
   title-name query answers with the game's own name. */
enum { LIVE_TITLE_ID = 0x54430006u };
static const char live_title_name[] = "DEAD OR ALIVE ULTIMATE";

/* The spec array passed to XOnlineMatchSearchResultsLen (at 0x7bfd00) makes 17
   of the 27 attributes wide strings of 34 bytes; the rest are 8-byte integers
   or the one blob, which the game passes 8 bytes for too. Index order is the
   game's create/update order (g_session_attributes 0xf24918), also the parse order. */
static const uint8_t live_attribute_bytes[LIVE_ATTRIBUTE_COUNT] = {
    8, 8, 8, 34, 34, 34, 34, 34, 34, 34, 34, 34, 8, 8, 8, 8, 8, 8, 8, 34, 34, 34, 34, 34, 34, 34, 34};

/* The wide-string fields are fixed 34-byte slots, and a host's copy is not to
   be trusted: force a terminating NUL into each one's last unit before the game
   parses the record with XOnlineMatchSearchParse. */
static void live_terminate_attributes(uint8_t *attributes, uint32_t size)
{
    uint32_t offset = 0u;
    for (unsigned i = 0u; i < LIVE_ATTRIBUTE_COUNT; ++i) {
        const uint32_t field = live_attribute_bytes[i];
        if (offset + field > size) break;
        if (field == 34u) {
            attributes[offset + field - 2u] = 0u;
            attributes[offset + field - 1u] = 0u;
        }
        offset += field;
    }
}

static LiveTask live_tasks[LIVE_TASK_SLOTS];
static uint32_t live_next_handle = 0x4c000001u;
static uint32_t live_logon_users;
static uint32_t live_logon_slot; /* which of the four XONLINE_USER records */
static uint64_t live_now_ms; /* the frame pump's clock, for the friends refresh */
static uint32_t live_search_scratch;
static uint32_t live_search_pointers;
static uint32_t live_qos_pool;
static uint32_t live_logon_copy; /* the guest copy of the logon users array */
/* One guest handle per slot. The transport probes for the same slot number,
   and the guest's XNQOS is filled in place as the answers come back. */
static struct {
    uint32_t guest; /* the guest's XNQOS, 0 when the slot is free */
    uint32_t count;
    bool started;   /* the transport is probing */
    bool done;      /* every entry has settled; no more writes */
    bool rollback_created;
    bool orphaned;
    bool closed;
    uint32_t created_frame;
    uint32_t closed_frame;
    uint32_t inas[LIVE_QOS_ENTRIES];
} live_qos_slots[LIVE_QOS_HANDLES];
static uint32_t live_notification_state;
static uint8_t live_notification_kid[8];
static bool live_notification_valid;
/* The session players last reported to the backend. */
static uint64_t live_members[8];
static uint32_t live_member_count;
static uint8_t live_members_kid[8];
static bool live_members_valid;
static RecompLiveRequest live_detached[LIVE_DETACHED_REQUESTS];
static const char *live_detached_names[LIVE_DETACHED_REQUESTS];
static uint8_t live_attributes[LIVE_ATTRIBUTE_BYTES];
static uint32_t live_attributes_size = LIVE_ATTRIBUTE_BYTES;
static RecompLiveSession live_sessions[RECOMP_LIVE_MAX_RESULTS];
static RecompLiveFriend live_friends[RECOMP_LIVE_MAX_FRIENDS];
static uint64_t live_mutes[RECOMP_LIVE_MAX_MUTES];

/* --- guest memory --- */

void live_xapi_load(void *out, uint32_t address, size_t size)
{
    if (address == 0u || size == 0u) return;
    memcpy(out, recomp_memory(address, size), size);
}

void live_xapi_store(uint32_t address, const void *data, size_t size)
{
    if (address == 0u || size == 0u) return;
    memcpy(recomp_memory(address, size), data, size);
}

uint32_t live_xapi_u32(uint32_t address)
{
    uint32_t value;
    memcpy(&value, recomp_memory(address, sizeof value), sizeof value);
    return value;
}

uint16_t live_xapi_u16(uint32_t address)
{
    uint16_t value;
    memcpy(&value, recomp_memory(address, sizeof value), sizeof value);
    return value;
}

void live_xapi_set_u32(uint32_t address, uint32_t value)
{
    if (address == 0u) return;
    memcpy(recomp_memory(address, sizeof value), &value, sizeof value);
}

const RecompLiveBackend *live_xapi_backend(void)
{
    return recomp_live_backend();
}

static void live_copy_tag(char *destination, const char *source, unsigned size)
{
    unsigned length = 0u;
    for (; source != NULL && source[length] != '\0' && length + 1u < size; ++length) destination[length] = source[length];
    destination[length] = '\0';
}

/* Guest scratch, allocated once from the kernel host's pool (QoS buffers and
   the search records the game reads). */
static uint32_t live_scratch(uint32_t *slot, uint32_t bytes)
{
    if (*slot == 0u) *slot = recomp_kernel_allocate_pool(bytes);
    return *slot;
}

/* --- XNADDR and user records --- */

static void live_fill_xnaddr(uint8_t xnaddr[0x24], const RecompLiveAddress *address)
{
    memset(xnaddr, 0, 0x24u);
    memcpy(xnaddr + 0x00, &address->virtual_ina, 4u);
    memcpy(xnaddr + 0x04, &address->virtual_ina, 4u);
    const uint16_t port = (uint16_t)((address->port >> 8) | (address->port << 8));
    memcpy(xnaddr + 0x08, &port, 2u);
    memcpy(xnaddr + 0x0a, address->mac, 6u);
}

static void live_write_user(uint32_t address, const RecompLiveUser *user)
{
    uint8_t record[LIVE_USER_RECORD_BYTES];
    memset(record, 0, sizeof record);
    memcpy(record + LIVE_USER_XUID, &user->xuid, sizeof user->xuid);
    live_copy_tag((char *)record + LIVE_USER_GAMERTAG, user->gamertag, RECOMP_LIVE_GAMERTAG_BYTES);
    live_xapi_store(address, record, sizeof record);
}

static void live_bind_profile_xuid(uint64_t xuid)
{
    uint64_t saved;
    live_xapi_load(&saved, LIVE_PROFILE_XUID, sizeof saved);
    if (saved == xuid) return;
    live_xapi_store(LIVE_PROFILE_XUID, &xuid, sizeof xuid);
}

/* --- task model --- */

/* Handles are opaque small integers. The game's own task helpers only pass
   them back to XOnlineTaskContinue/Close:
   online_task_continue 0x29f500, online_task_release 0x29f520 and 0x2935c0,
   online_task_array_close_all 0x2a1830 and online_task_close_all 0x2a3890
   load, store and compare the dword; none reads through it. The only task
   object dereferences are inside the retail library behind the replaced
   thunks: XOnlineTaskContinue 0x393b80 jumps to FUN_0039c7af 0x39c7af which
   calls handle[0], XOnlineTaskClose 0x393b8b jumps to FUN_0039c7c4 0x39c7c4
   which calls handle[1], and FUN_0039c7dc loops on one. The game never calls
   those helpers directly, so a handle only has to be non-zero and unique.
   Backing it with guest memory is not needed. The retail-created task objects
   at 0xf1ca64 (extended friend/voicemail paths) are a separate problem: they
   are not ours, and live_notification_context below keeps the game off the
   extended friends path so it uses the thunks this file owns. */

/* The Live log: one line when a task starts, ends or is closed unfinished, so
   a stuck online page shows which call it waits on. */
static const char *live_kind_name(uint32_t kind)
{
    switch (kind) {
    case LIVE_KIND_LOGON: return "logon";
    case LIVE_KIND_SESSION_CREATE: return "session create";
    case LIVE_KIND_SESSION_UPDATE: return "session update";
    case LIVE_KIND_SESSION_DELETE: return "session delete";
    case LIVE_KIND_SEARCH: return "session search";
    case LIVE_KIND_FIND: return "session find";
    case LIVE_KIND_FRIENDS_STARTUP: return "friends startup";
    case LIVE_KIND_FRIENDS_ENUMERATE: return "friends enumerate";
    case LIVE_KIND_MUTELIST_STARTUP: return "mutelist startup";
    case LIVE_KIND_MUTELIST_GET: return "mutelist get";
    case LIVE_KIND_FEEDBACK: return "feedback";
    case LIVE_KIND_STAT_WRITE: return "stat write";
    case LIVE_KIND_STAT_READ: return "stat read";
    case LIVE_KIND_LEADER: return "leaderboard";
    default: return NULL; /* string verification and the like: not worth a line */
    }
}

void live_xapi_task_log(const LiveTask *task, const char *what, uint32_t result)
{
    const char *name = live_kind_name(task->kind);
    if (name == NULL) return;
    char board[24] = "";
    if (task->kind == LIVE_KIND_STAT_WRITE || task->kind == LIVE_KIND_STAT_READ || task->kind == LIVE_KIND_LEADER)
        snprintf(board, sizeof board, " on board %u", task->board);
    if (result != 0u) fprintf(stderr, "recomp live: %s%s %s 0x%08x\n", name, board, what, result);
    else fprintf(stderr, "recomp live: %s%s %s\n", name, board, what);
}

static void live_qos_slot_release(unsigned slot)
{
    if (live_qos_slots[slot].started) recomp_live_transport_qos_stop(slot);
    memset(&live_qos_slots[slot], 0, sizeof live_qos_slots[slot]);
}

/* Reap deferred closes and unclaimed speculative allocations once rollback can
   no longer rewind to them: immediately when rollback ends, or on visible
   frontier frames once past RECOMP_ROLLBACK_WINDOW (and for orphaned slots
   that the full hidden replay did not reclaim). */
static void live_rollback_reap(void)
{
    if (!recomp_live_rollback_active()) {
        for (unsigned i = 0u; i < LIVE_TASK_SLOTS; ++i) {
            if (live_tasks[i].handle == 0u) continue;
            if (live_tasks[i].closed || live_tasks[i].orphaned) {
                live_xapi_task_release(&live_tasks[i]);
            } else {
                live_tasks[i].rollback_created = false;
                live_tasks[i].created_frame = 0u;
            }
        }
        for (unsigned i = 0u; i < LIVE_QOS_HANDLES; ++i) {
            if (live_qos_slots[i].guest == 0u) continue;
            if (live_qos_slots[i].closed || live_qos_slots[i].orphaned) {
                live_qos_slot_release(i);
            } else {
                live_qos_slots[i].rollback_created = false;
                live_qos_slots[i].created_frame = 0u;
            }
        }
        return;
    }
    if (recomp_live_rollback_hidden()) return;
    const uint32_t frame = recomp_live_rollback_frame();
    for (unsigned i = 0u; i < LIVE_TASK_SLOTS; ++i) {
        if (live_tasks[i].handle == 0u) continue;
        if (live_tasks[i].orphaned ||
            (live_tasks[i].closed && frame > live_tasks[i].closed_frame &&
                frame - live_tasks[i].closed_frame > RECOMP_ROLLBACK_WINDOW))
            live_xapi_task_release(&live_tasks[i]);
    }
    for (unsigned i = 0u; i < LIVE_QOS_HANDLES; ++i) {
        if (live_qos_slots[i].guest == 0u) continue;
        if (live_qos_slots[i].orphaned ||
            (live_qos_slots[i].closed && frame > live_qos_slots[i].closed_frame &&
                frame - live_qos_slots[i].closed_frame > RECOMP_ROLLBACK_WINDOW))
            live_qos_slot_release(i);
    }
}

/* Eviction when every slot is taken still prefers the oldest close; one that
   rollback could still rewind to is logged, since that rewind's handle is then stale. */
static void live_warn_in_window_eviction(const char *what, uint32_t handle, uint32_t closed_frame)
{
    if (!recomp_live_rollback_active()) return;
    const uint32_t frame = recomp_live_rollback_frame();
    if (frame <= closed_frame || frame - closed_frame <= RECOMP_ROLLBACK_WINDOW)
        fprintf(stderr, "recomp live: evicting closed %s 0x%08x still inside the rollback window\n",
            what, handle);
}

LiveTask *live_xapi_task_find(uint32_t handle)
{
    if (handle == 0u) return NULL;
    for (unsigned i = 0u; i < LIVE_TASK_SLOTS; ++i)
        if (live_tasks[i].handle == handle && !live_tasks[i].closed && !live_tasks[i].orphaned)
            return &live_tasks[i];
    return NULL;
}

void live_xapi_task_drop_requests(LiveTask *task)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    if (backend != NULL && backend->release != NULL)
        for (unsigned i = 0u; i < task->request_count; ++i)
            if (task->requests[i] != 0u) backend->release(backend->self, task->requests[i]);
    memset(task->requests, 0, sizeof task->requests);
    task->request_count = 0u;
}

void live_xapi_task_release(LiveTask *task)
{
    live_xapi_task_drop_requests(task);
    memset(task, 0, sizeof *task);
}

LiveTask *live_xapi_task_new(uint32_t kind)
{
    live_rollback_reap();
    LiveTask *slot = NULL;
    LiveTask *oldest_closed = NULL;
    for (unsigned i = 0u; i < LIVE_TASK_SLOTS; ++i) {
        if (live_tasks[i].handle == 0u) {
            slot = &live_tasks[i];
            break;
        }
        if (live_tasks[i].closed &&
            (oldest_closed == NULL || live_tasks[i].closed_frame < oldest_closed->closed_frame))
            oldest_closed = &live_tasks[i];
    }
    if (slot == NULL && oldest_closed != NULL) {
        live_warn_in_window_eviction("task", oldest_closed->handle, oldest_closed->closed_frame);
        live_xapi_task_release(oldest_closed);
        slot = oldest_closed;
    }
    if (slot == NULL) return NULL;
    memset(slot, 0, sizeof *slot);
    slot->handle = live_next_handle++;
    if (slot->handle == 0u) slot->handle = live_next_handle++;
    slot->kind = kind;
    if (recomp_live_rollback_active()) {
        slot->rollback_created = true;
        slot->created_frame = recomp_live_rollback_frame();
    }
    return slot;
}

bool live_xapi_task_add(LiveTask *task, RecompLiveRequest request)
{
    if (request == 0u) return false;
    if (task->request_count >= LIVE_TASK_REQUESTS) {
        /* The task cannot store it, so nothing else will release it. */
        const RecompLiveBackend *backend = live_xapi_backend();
        if (backend != NULL && backend->release != NULL) backend->release(backend->self, request);
        return false;
    }
    task->requests[task->request_count++] = request;
    return true;
}

static uint32_t live_friends_poll(LiveTask *task);

static void live_task_complete_now(LiveTask *task)
{
    task->complete = true;
    task->final = live_xapi_task_finished(task);
}

static void live_finish_logon(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    RecompLiveUser user;
    if (live_logon_users == 0u || backend == NULL || backend->local_user == NULL) return;
    if (!backend->local_user(backend->self, &user)) return;
    /* online_logon 0x29f7e0 copies the selected account into the slot chosen
       on the account page (its second argument), and online_update 0x2a5530
       later indexes the same slot (g_online_user_index 0xf1cb0c) for the gamertag and the
       per-user logon result at +0x6c. Write the record where the game put the
       account, not always at slot 0. */
    live_write_user(live_logon_users + live_logon_slot * LIVE_USER_RECORD_BYTES, &user);
    live_bind_profile_xuid(user.xuid);
}

static void live_finish_mutelist(LiveTask *task)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    if (backend == NULL || backend->mutes == NULL) return;
    const uint32_t capacity = task->capacity < RECOMP_LIVE_MAX_MUTES ? task->capacity : RECOMP_LIVE_MAX_MUTES;
    uint32_t count = backend->mutes(backend->self, live_mutes, capacity);
    if (count > capacity) count = capacity;
    for (uint32_t i = 0u; i < count; ++i) {
        uint8_t record[LIVE_MUTE_RECORD_BYTES];
        memset(record, 0, sizeof record);
        memcpy(record, &live_mutes[i], sizeof live_mutes[i]);
        live_xapi_store(task->out[0] + i * LIVE_MUTE_RECORD_BYTES, record, sizeof record);
    }
    live_xapi_set_u32(task->out[1], count);
}

uint32_t live_xapi_task_finished(LiveTask *task)
{
    uint32_t result = LIVE_TASK_SUCCESS;
    switch (task->kind) {
    case LIVE_KIND_LOGON:
        live_finish_logon();
        result = LIVE_TASK_LOGON_SUCCESS;
        break;
    case LIVE_KIND_FRIENDS_STARTUP:
    case LIVE_KIND_MUTELIST_STARTUP:
        result = LIVE_TASK_IDLE;
        break;
    case LIVE_KIND_MUTELIST_GET:
        live_finish_mutelist(task);
        break;
    case LIVE_KIND_SESSION_CREATE:
    case LIVE_KIND_SEARCH:
    case LIVE_KIND_FIND:
    case LIVE_KIND_STAT_READ:
    case LIVE_KIND_LEADER:
        task->keep = true; /* a result read follows */
        break;
    default:
        break;
    }
    if (!task->keep) live_xapi_task_drop_requests(task);
    return result;
}

/* A server code that is not an HRESULT failure (high bit clear) would read as
   success in a guest task result, so only a real failure keeps its value. */
uint32_t live_xapi_task_hresult(uint32_t hresult)
{
    return hresult != 0u && (hresult & 0x80000000u) != 0u ? hresult : LIVE_E_FAIL;
}

uint32_t live_xapi_task_poll(LiveTask *task)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    if (task->complete) return task->final;
    if (task->kind == LIVE_KIND_FRIENDS_ENUMERATE) return live_friends_poll(task);
    if (task->kind == LIVE_KIND_STAT_WRITE && backend != NULL && backend->poll != NULL)
        return live_xapi_task_poll_stat_write(task);
    if (task->request_count != 0u && backend != NULL && backend->poll != NULL) {
        bool pending = false;
        for (unsigned i = 0u; i < task->request_count; ++i) {
            uint32_t hresult = 0u;
            const RecompLiveStatus status = backend->poll(backend->self, task->requests[i], &hresult);
            if (status == RECOMP_LIVE_PENDING) {
                pending = true;
                continue;
            }
            if (status == RECOMP_LIVE_FAILED) {
                task->complete = true;
                task->final = live_xapi_task_hresult(hresult);
                live_xapi_task_drop_requests(task);
                live_xapi_task_log(task, "failed", task->final);
                return task->final;
            }
        }
        if (pending) return LIVE_TASK_RUNNING;
    }
    task->complete = true;
    task->final = live_xapi_task_finished(task);
    live_xapi_task_log(task, "done", 0u);
    return task->final;
}

/* Calls whose guest API returns an HRESULT at once (friend operations) still
   have a backend request in flight; finish it on the next pump. */
static void live_detach(RecompLiveRequest request, const char *name)
{
    if (request == 0u) {
        fprintf(stderr, "recomp live: %s could not start\n", name);
        return;
    }
    for (unsigned i = 0u; i < LIVE_DETACHED_REQUESTS; ++i)
        if (live_detached[i] == 0u) {
            live_detached[i] = request;
            live_detached_names[i] = name;
            return;
        }
    /* The table is small and every guest friend operation waits for the
       previous one in the UI; a full table leaves the request to its
       backend's own timeout and release. */
    fprintf(stderr, "recomp live: %s dropped, too many requests in flight\n", name);
}

static void live_pump_detached(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    if (backend == NULL || backend->poll == NULL) return;
    for (unsigned i = 0u; i < LIVE_DETACHED_REQUESTS; ++i) {
        if (live_detached[i] == 0u) continue;
        uint32_t hresult = 0u;
        const RecompLiveStatus status = backend->poll(backend->self, live_detached[i], &hresult);
        if (status == RECOMP_LIVE_PENDING) continue;
        if (status == RECOMP_LIVE_FAILED) fprintf(stderr, "recomp live: %s failed 0x%08x\n", live_detached_names[i], hresult);
        else fprintf(stderr, "recomp live: %s done\n", live_detached_names[i]);
        if (backend->release != NULL) backend->release(backend->self, live_detached[i]);
        live_detached[i] = 0u;
    }
}

/* Every task API in the table returns S_OK and hands the handle to its own
   out argument; the game stores that pointer and polls it later. Returning the
   handle here (as an earlier version did) happens to pass the callers that
   only test "< 0", but it breaks XOnlineStringVerify, whose caller loops while
   the return is zero (online_verify_strings_all_languages 0x2a1860), and it
   violates the HRESULT the rest of the library returns. */
bool live_xapi_task_start(LiveTask *task, RecompLiveRequest request, uint32_t task_out)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    if (task == NULL) {
        fprintf(stderr, "recomp live: a task could not start\n");
        if (backend != NULL && backend->release != NULL && request != 0u)
            backend->release(backend->self, request);
        return false;
    }
    if (!live_xapi_task_add(task, request)) {
        live_xapi_task_log(task, "could not start", 0u);
        live_xapi_task_release(task);
        return false;
    }
    live_xapi_set_u32(task_out, task->handle);
    live_xapi_task_log(task, "starts", 0u);
    return true;
}

/* --- lifecycle, users, logon --- */

static void live_xnet_startup(void) { kernel_return(1u, 0u); }
static void live_wsa_startup(void) { kernel_return(2u, 0u); }
static void live_xonline_startup(void) { kernel_return(1u, 0u); }
static void live_logoff_backend(bool guest_alive)
{
    if (guest_alive) recomp_live_tv_on_logoff();
    else recomp_live_tv_reset();
    const RecompLiveBackend *backend = live_xapi_backend();
    if (backend != NULL && backend->logoff != NULL) backend->logoff(backend->self);
}

static void live_xonline_cleanup(void)
{
    live_notification_valid = false;
    live_members_valid = false;
    live_logoff_backend(true);
    /* Logged off: every peer slot and route this account introduced is gone. */
    recomp_live_transport_forget(0u);
    kernel_return(0u, 0u);
}
/* The runtime reset frees the guest pool allocations these point into, so a
   reboot in the same process must not reuse them. */
void recomp_live_xapi_reset(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    for (unsigned i = 0u; i < LIVE_TASK_SLOTS; ++i)
        if (live_tasks[i].handle != 0u) live_xapi_task_release(&live_tasks[i]);
    for (unsigned i = 0u; i < LIVE_DETACHED_REQUESTS; ++i) {
        if (live_detached[i] != 0u && backend != NULL && backend->release != NULL)
            backend->release(backend->self, live_detached[i]);
        live_detached[i] = 0u;
        live_detached_names[i] = NULL;
    }
    for (unsigned i = 0u; i < LIVE_QOS_HANDLES; ++i)
        if (live_qos_slots[i].started) recomp_live_transport_qos_stop(i);
    memset(live_qos_slots, 0, sizeof live_qos_slots);
    live_logoff_backend(false);
    recomp_live_transport_forget(0u);
    live_logon_task = NULL;
    live_logon_users = 0u;
    live_logon_slot = 0u;
    live_logon_copy = 0u;
    live_search_scratch = 0u;
    live_search_pointers = 0u;
    live_qos_pool = 0u;
    live_notification_valid = false;
    live_members_valid = false;
    live_member_count = 0u;
}
static void live_xnet_cleanup(void) { kernel_return(0u, 0u); }
static void live_wsa_cleanup(void) { kernel_return(0u, 0u); }
static void live_link_status(void) { kernel_return(0u, 0x0bu); } /* up, 100 Mbit, full duplex */

static void live_get_users(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t array = kernel_arg(1), count = kernel_arg(2);
    RecompLiveUser user;
    uint32_t users = 0u;
    if (backend != NULL && backend->local_user != NULL && backend->local_user(backend->self, &user)) {
        if (array != 0u) live_write_user(array, &user);
        live_bind_profile_xuid(user.xuid);
        users = 1u;
    }
    live_xapi_set_u32(count, users);
    kernel_return(2u, 0u);
}

/* XOnlineLogon(users, service ids, count, 0, &task) returns S_OK and hands
   the task to argument 5. The user flags at +8 stay zero: the retail account
   enumerator FUN_0039c80f clears them (param_3[2] = 0) for every record, and
   the game's two flag tests (0x10000 in online_presence_set_state 0x2a1340, 0x80000 in
   online_query_service_info 0x2a53a0 and online_set_user_toggle 0x2a12d0) then take the same
   branches as they do on a real console. */
static void live_logon(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t users = kernel_arg(1), task_out = kernel_arg(5);
    if (users == 0u || task_out == 0u || backend == NULL || backend->logon == NULL) {
        kernel_return(5u, LIVE_E_INVALIDARG);
        return;
    }
    /* The game's four-user array is on its stack (online_logon 0x29f7e0), and the
       retail library copies it: XOnlineGetLogonUsers must return a copy that lasts. */
    if (live_scratch(&live_logon_copy, LIVE_LOGON_USERS * LIVE_USER_RECORD_BYTES) == 0u) {
        kernel_return(5u, LIVE_E_FAIL);
        return;
    }
    uint8_t copy[LIVE_LOGON_USERS * LIVE_USER_RECORD_BYTES];
    live_xapi_load(copy, users, sizeof copy);
    live_xapi_store(live_logon_copy, copy, sizeof copy);
    live_logon_users = live_logon_copy;
    live_logon_slot = 0u;
    for (unsigned i = 0u; i < 4u; ++i) {
        uint64_t xuid = 0u;
        live_xapi_load(&xuid, live_logon_copy + i * LIVE_USER_RECORD_BYTES, sizeof xuid);
        if (xuid != 0u) {
            live_logon_slot = i;
            break;
        }
    }
    live_notification_valid = false;
    live_members_valid = false;
    LiveTask *task = live_xapi_task_new(LIVE_KIND_LOGON);
    if (!live_xapi_task_start(task, backend->logon(backend->self), task_out)) {
        kernel_return(5u, LIVE_E_FAIL);
        return;
    }
    live_logon_task = task;
    live_online_changed(true);
    kernel_return(5u, 0u);
}

/* The logon loop (online_update 0x2a5530, cases 1 and 3) polls
   XOnlineTaskContinue once per frame: 0 means pending. The first non-zero
   value makes it call XOnlineLogonTaskGetResults, which must return the
   task's HRESULT. Only 0x1510f0 moves the logon on (it then calls
   XOnlineGetLogonUsers and online_query_service_info 0x2a53a0); every other
   non-negative value leaves the logon page waiting forever, 0x80151006 keeps
   the task open for a retry, and any other negative value is the error page.
   So the task's final value is 0x1510f0 for both Continue and GetResults,
   never the generic 0x1500f0. */
static void live_logon_results(void)
{
    LiveTask *task = live_xapi_task_find(kernel_arg(1));
    if (task == NULL || task->kind != LIVE_KIND_LOGON) {
        kernel_return(1u, LIVE_E_INVALIDARG);
        return;
    }
    kernel_return(1u, live_xapi_task_poll(task));
}

static void live_logon_users_query(void) { kernel_return(0u, live_logon_users); }

static void live_service_info(void) { kernel_return(2u, 0u); }

static void report_members(const RecompLiveBackend *backend, uint32_t state, const uint8_t kid[8]);

static void live_task_continue(void)
{
    live_rollback_reap();
    live_pump_detached();
    /* The game sets its presence (0x2a1340) only on logon and its own joins, so a
       host's table fills after its last call; this per-frame poll reports joiners. */
    const RecompLiveBackend *backend = live_xapi_backend();
    if (live_notification_valid && backend != NULL && backend->members != NULL)
        report_members(backend, live_notification_state, live_notification_kid);
    const uint32_t handle = kernel_arg(1);
    LiveTask *task = live_xapi_task_find(handle);
    if (task == NULL) {
        if (handle != 0u) fprintf(stderr, "recomp live: unknown task handle 0x%08x\n", handle);
        kernel_return(1u, LIVE_E_INVALIDARG);
        return;
    }
    kernel_return(1u, live_xapi_task_poll(task));
}

static void live_task_close(void)
{
    live_rollback_reap();
    LiveTask *task = live_xapi_task_find(kernel_arg(1));
    if (task != NULL) {
        /* online_logoff 0x2a4010 ends with XOnlineTaskClose(g_online_logon_task). */
        if (task == live_logon_task) {
            live_logon_task = NULL;
            live_logoff_backend(true);
            live_online_changed(false);
            fprintf(stderr, "recomp live: logoff\n");
            live_xapi_task_release(task);
        } else {
            if (!task->complete && !(task->kind == LIVE_KIND_FRIENDS_ENUMERATE && task->delivered)) {
                /* A friends enumerate that delivered keeps refreshing until the game closes it. */
                live_xapi_task_log(task, "closed before it finished", 0u);
            }
            /* While rollback is active a rewind can restore this handle in guest RAM,
               so defer freeing the slot until rollback passes its window or ends. */
            if (recomp_live_rollback_active()) {
                task->closed = true;
                task->closed_frame = recomp_live_rollback_frame();
            } else {
                live_xapi_task_release(task);
            }
        }
    }
    kernel_return(1u, 0u);
}

static void live_string_verify(void)
{
    /* Logon checks the account string; the service has nothing to reject.
       XOnlineStringVerify returns S_OK and stores the task in argument 5: the
       caller's loop (online_verify_strings_all_languages 0x2a1860) stops on
       any non-zero return, so a handle here would skip the other languages.
       The task must finish with 0x1500f0 (XONLINETASK_S_SUCCESS), not 1:
       online_verify_strings_poll 0x2a1940 treats 1 as "results ready" and calls
       FUN_0039718f 0x39718f, which dereferences the retail task object. */
    LiveTask *task = live_xapi_task_new(LIVE_KIND_OTHER);
    if (task == NULL) {
        kernel_return(5u, LIVE_E_FAIL);
        return;
    }
    live_task_complete_now(task);
    live_xapi_set_u32(kernel_arg(5), task->handle);
    kernel_return(5u, 0u);
}

/* XOnlineNotificationSetState(user, state, kid_lo, kid_hi, cbState, pvState).
   The last two arguments are not an out pair: online_presence_set_state 0x2a1340
   passes cbState = 2 and a pointer to the two bytes at 0x7bfdf0 (01 00 in .data),
   and the retail function FUN_0039f5e3 0x39f5e3 copies them into its kernel
   notification object (FUN_00385816 0x385816, via FUN_0039032a 0x39032a)
   without writing them back. The game later compares the blob's low byte with
   the invite's parsed match type at g_pending_invite+0x35 (0xf1c8b5) in
   session_matches_title 0x2a0f10 and online_get_accepted_game_invite
   0x2a3be0; leaving the buffer untouched is what the retail library does.
   The retail function also suppresses an unchanged state/kid through the
   kernel's change bits, so only report actual changes to the backend; the
   game calls this every frame from online_update 0x2a5530. */
/* The session's players as the game keeps them: g_session_players (0xf096f8),
   8 slots of 0x5e bytes with the XUID at +0x24, and g_session_player_count
   (0xf099ec). A host's session_players_start (0x29ea90) puts the host in slot
   0, session_add_joining_player (0x29eb80) appends each player it lets in and
   session_remove_player (0x29cd60) takes one out, so the host's table is its
   session's membership, which the matchmaker cannot see for itself. */
enum {
    SESSION_PLAYERS = 0x00f096f8u,
    SESSION_PLAYER_BYTES = 0x5eu,
    SESSION_PLAYER_XUID = 0x24u,
    SESSION_PLAYER_COUNT = 0x00f099ecu,
    SESSION_PLAYER_SLOTS = 8u,
    PRESENCE_IN_SESSION = 0x10u, /* XONLINE_NOTIFICATION's in-a-session bit */
};

static void report_members(const RecompLiveBackend *backend, uint32_t state, const uint8_t kid[8])
{
    if (recomp_live_tv_spectating()) return;
    uint64_t xuids[SESSION_PLAYER_SLOTS];
    uint32_t count = 0u;
    if ((state & PRESENCE_IN_SESSION) != 0u) {
        uint32_t players = live_xapi_u32(SESSION_PLAYER_COUNT);
        if (players > SESSION_PLAYER_SLOTS) players = SESSION_PLAYER_SLOTS;
        for (uint32_t i = 0u; i < players; ++i) {
            uint64_t xuid;
            live_xapi_load(&xuid, SESSION_PLAYERS + i * SESSION_PLAYER_BYTES + SESSION_PLAYER_XUID, sizeof xuid);
            if (xuid != 0u) xuids[count++] = xuid;
        }
    }
    if (live_members_valid && count == live_member_count && memcmp(kid, live_members_kid, 8u) == 0 &&
        memcmp(xuids, live_members, count * sizeof xuids[0]) == 0)
        return;
    live_members_valid = true;
    live_member_count = count;
    memcpy(live_members, xuids, count * sizeof xuids[0]);
    memcpy(live_members_kid, kid, 8u);
    backend->members(backend->self, kid, xuids, count);
}

static void live_notification(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    uint8_t kid[8];
    const uint32_t kid_lo = kernel_arg(3), kid_hi = kernel_arg(4);
    uint32_t state = kernel_arg(2);
    const bool spectating = recomp_live_tv_spectating();
    if (spectating) {
        /* Keep slotless DOA TV viewers out of real-session presence so the
           matchmaker does not unwatch them when DOA2U enters the shadow lobby. */
        state &= ~PRESENCE_IN_SESSION;
        memset(kid, 0, sizeof kid);
    } else {
        memcpy(kid, &kid_lo, 4u);
        memcpy(kid + 4, &kid_hi, 4u);
    }
    if (!live_notification_valid || state != live_notification_state ||
        memcmp(kid, live_notification_kid, sizeof kid) != 0) {
        live_notification_valid = true;
        live_notification_state = state;
        memcpy(live_notification_kid, kid, sizeof kid);
        if (backend != NULL && backend->presence != NULL) backend->presence(backend->self, state, kid);
    }
    /* The table changes without the state changing: a player joins or leaves. */
    if (!spectating && backend != NULL && backend->members != NULL) report_members(backend, state, kid);
    kernel_return(6u, 0u);
}

/* --- mutelist --- */

static void live_mutelist_startup(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(2);
    if (task_out == 0u || backend == NULL || backend->mutelist == NULL) {
        kernel_return(2u, LIVE_E_INVALIDARG);
        return;
    }
    LiveTask *task = live_xapi_task_new(LIVE_KIND_MUTELIST_STARTUP);
    if (!live_xapi_task_start(task, backend->mutelist(backend->self), task_out)) {
        kernel_return(2u, LIVE_E_FAIL);
        return;
    }
    kernel_return(2u, 0u);
}

static void live_mutelist_get(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(4);
    if (task_out == 0u || backend == NULL || backend->mutelist == NULL) {
        kernel_return(6u, LIVE_E_INVALIDARG);
        return;
    }
    LiveTask *task = live_xapi_task_new(LIVE_KIND_MUTELIST_GET);
    if (task == NULL) {
        kernel_return(6u, LIVE_E_FAIL);
        return;
    }
    task->out[0] = kernel_arg(5);
    task->out[1] = kernel_arg(6);
    task->capacity = kernel_arg(2);
    if (!live_xapi_task_start(task, backend->mutelist(backend->self), task_out)) {
        kernel_return(6u, LIVE_E_FAIL);
        return;
    }
    kernel_return(6u, 0u);
}

/* --- friends --- */

static void live_write_friend(uint32_t address, const RecompLiveFriend *friend)
{
    uint8_t record[LIVE_FRIEND_RECORD_BYTES];
    memset(record, 0, sizeof record);
    memcpy(record + LIVE_FRIEND_XUID, &friend->xuid, sizeof friend->xuid);
    live_copy_tag((char *)record + LIVE_FRIEND_GAMERTAG, friend->gamertag, RECOMP_LIVE_GAMERTAG_BYTES);
    /* RecompLiveFriend.flags already uses the retail XONLINE_FRIENDSTATE_FLAG_*
       values: 1 online, 2 playing, 0x10 joinable, 0x04000000 sent invite,
       0x08000000 received invite, 0x10000000/0x20000000 invite answered,
       0x40000000/0x80000000 request sent/received. friend_ui_state (0x2a0030)
       forms its UI joinable bit from (flags & 0x08000010) == 0x10, and the
       library's GetLatest (xonline_friends_get_latest, 0x39f69e) never exposes
       0x4: when it sees 0x4 it either clears every low flag or clears 0x4
       itself, so 0x4 is not this title's joinable bit. */
    const uint32_t flags = friend->flags & (RECOMP_LIVE_FRIEND_ONLINE | RECOMP_LIVE_FRIEND_PLAYING |
        RECOMP_LIVE_FRIEND_JOINABLE | RECOMP_LIVE_FRIEND_SENT_INVITE |
        RECOMP_LIVE_FRIEND_RECEIVED_INVITE | RECOMP_LIVE_FRIEND_INVITE_ACCEPTED |
        RECOMP_LIVE_FRIEND_INVITE_REJECTED | RECOMP_LIVE_FRIEND_SENT_REQUEST |
        RECOMP_LIVE_FRIEND_RECEIVED_REQUEST);
    memcpy(record + LIVE_FRIEND_FLAGS, &flags, sizeof flags);
    memcpy(record + LIVE_FRIEND_KID, friend->session_kid, sizeof friend->session_kid);
    memcpy(record + LIVE_FRIEND_TITLE, &friend->title_id, sizeof friend->title_id);
    /* An online friend carries the title's presence data. The game sends two
       bytes for itself from g_presence_state_blob (0x7bfdf0), which the data
       section initializes to 1 and nothing writes: the only address reference
       (online_presence_set_state 0x2a13b5) hands it to
       XOnlineNotificationSetState as the source, and
       xonline_notification_kernel_state copies from it. session_matches_title
       (0x2a0f10) answers 1 only when the length is nonzero and presence[0]
       equals that byte (-99 for no data, -1 - byte otherwise), and
       online_join_from_friend_record (0x2a46c0) logs Live off unless the same
       holds. */
    if ((flags & RECOMP_LIVE_FRIEND_ONLINE) != 0u) {
        record[LIVE_FRIEND_PRESENCE_LENGTH] = LIVE_FRIEND_PRESENCE_BYTES;
        record[LIVE_FRIEND_PRESENCE] = LIVE_FRIEND_SELF_PRESENCE;
    }
    live_xapi_store(address, record, sizeof record);
}

static uint64_t live_friend_xuid(uint32_t record)
{
    uint64_t xuid = 0u;
    live_xapi_load(&xuid, record + LIVE_FRIEND_XUID, sizeof xuid);
    return xuid;
}

static void live_friends_startup(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(2);
    if (task_out == 0u || backend == NULL || backend->friends_enumerate == NULL) {
        kernel_return(2u, LIVE_E_INVALIDARG);
        return;
    }
    LiveTask *task = live_xapi_task_new(LIVE_KIND_FRIENDS_STARTUP);
    if (!live_xapi_task_start(task, backend->friends_enumerate(backend->self), task_out)) {
        kernel_return(2u, LIVE_E_FAIL);
        return;
    }
    /* The library (xonline_friends_startup_task, 0x3a24d9) returns its
       task-create HRESULT and stores the handle through the out-pointer;
       online_friends_poll (0x29f540) keeps the return only to abort on < 0 and
       continues the handle at g_online_friends_startup_task. */
    kernel_return(2u, 0u);
}

static void live_friends_enumerate(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(3);
    if (task_out == 0u || backend == NULL || backend->friends_enumerate == NULL) {
        kernel_return(3u, LIVE_E_INVALIDARG);
        return;
    }
    LiveTask *task = live_xapi_task_new(LIVE_KIND_FRIENDS_ENUMERATE);
    if (!live_xapi_task_start(task, backend->friends_enumerate(backend->self), task_out)) {
        kernel_return(3u, LIVE_E_FAIL);
        return;
    }
    /* xonline_friends_enumerate_task (0x3a250e) also returns the task-create
       HRESULT and writes the handle to its third argument; online_friends_poll
       continues that handle and reads 0x1500F1 from the task, not from this
       return. */
    kernel_return(3u, 0u);
}

/* The enumerate task is long lived: the game starts it once per online session
   (online_friends_poll 0x29f540 keeps it in g_friends_enumerate_task 0xf24908) and closes it only
   when XOnlineFriendsEnumerateFinish runs at logoff. Online, the game continues
   the task every frame from online_update (0x2a5530) and calls
   XOnlineFriendsGetLatest each time it reads 0x1500f1, copying the records into
   g_friends, which the list and detail pages read afresh each frame
   (friend_ui_state 0x2a0030, friend_ui_icon_state 0x2a9930). The retail task keeps answering
   while it is open, so a friend who logs on, enters or leaves a session, or
   sends an invite shows up without reopening the page. It does not here: the
   backend keeps one list and only the server's PUSH re-queries it. A period
   refresh from the task itself closes that gap for a server that only reports
   status when asked, and it bounds both the staleness and the load (the query
   goes out only while the guest polls an open task). Between queries the task
   keeps answering 0x1500f1 once it has a list, as it did before the refresh,
   so a change the backend learns another way (a PUSH, this runner's own
   friend operations) reaches g_friends on the next frame. */
enum { LIVE_FRIENDS_REFRESH_MS = 10000u };

static uint32_t live_friends_poll(LiveTask *task)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    if (backend == NULL || backend->friends_enumerate == NULL) return LIVE_E_FAIL;
    if (task->request_count != 0u) {
        uint32_t hresult = 0u;
        const RecompLiveStatus status = backend->poll != NULL
            ? backend->poll(backend->self, task->requests[0], &hresult) : RECOMP_LIVE_DONE;
        if (status == RECOMP_LIVE_PENDING) return LIVE_TASK_RUNNING;
        live_xapi_task_drop_requests(task);
        if (status == RECOMP_LIVE_FAILED) {
            /* A failed first load is final, as for every other task: polling
               again must not send a new query. A later failure keeps the
               list already handed over and waits for the next period. */
            if (!task->delivered) {
                task->complete = true;
                task->final = live_xapi_task_hresult(hresult);
                live_xapi_task_log(task, "failed", task->final);
                return task->final;
            }
            task->next_ms = live_now_ms + LIVE_FRIENDS_REFRESH_MS;
            return LIVE_TASK_RESULTS;
        }
        if (!task->delivered) live_xapi_task_log(task, "done", 0u);
        task->delivered = true;
        task->next_ms = live_now_ms + LIVE_FRIENDS_REFRESH_MS;
        return LIVE_TASK_RESULTS;
    }
    if (task->next_ms == 0u || live_now_ms >= task->next_ms) {
        task->next_ms = live_now_ms + LIVE_FRIENDS_REFRESH_MS;
        if (live_xapi_task_add(task, backend->friends_enumerate(backend->self))) return LIVE_TASK_RUNNING;
        if (!task->delivered) {
            task->complete = true;
            task->final = LIVE_E_FAIL;
            live_xapi_task_log(task, "could not start", 0u);
            return task->final;
        }
    }
    return task->delivered ? LIVE_TASK_RESULTS : LIVE_TASK_RUNNING;
}

static void live_friends_latest(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t array = kernel_arg(3), capacity = kernel_arg(2);
    uint32_t count = 0u;
    if (array != 0u && capacity != 0u && backend != NULL && backend->friends != NULL) {
        const uint32_t available = capacity < RECOMP_LIVE_MAX_FRIENDS ? capacity : RECOMP_LIVE_MAX_FRIENDS;
        count = backend->friends(backend->self, live_friends, available);
        if (count > available) count = available;
        for (uint32_t i = 0u; i < count; ++i)
            live_write_friend(array + i * LIVE_FRIEND_RECORD_BYTES, &live_friends[i]);
    }
    kernel_return(3u, count);
}

static void live_friends_enumerate_finish(void)
{
    LiveTask *task = live_xapi_task_find(kernel_arg(1));
    if (task != NULL && task->kind == LIVE_KIND_FRIENDS_ENUMERATE) {
        task->complete = true;
        task->final = LIVE_TASK_SUCCESS;
        task->keep = false;
        /* The game polls TaskContinue once more before closing the task. */
        live_xapi_task_drop_requests(task);
    }
    kernel_return(1u, 0u);
}

static bool live_hidden_rerun(void)
{
    return recomp_live_rollback_active() && recomp_live_rollback_hidden();
}

static RecompLiveAnswer live_answer(uint32_t value)
{
    if (value == 1u) return RECOMP_LIVE_YES;
    if (value == 2u) return RECOMP_LIVE_NEVER;
    return RECOMP_LIVE_NO;
}

static void live_friends_request(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint64_t xuid = (uint64_t)kernel_arg(2) | ((uint64_t)kernel_arg(3) << 32);
    if (backend == NULL || backend->friend_request == NULL) {
        kernel_return(4u, LIVE_E_FAIL);
        return;
    }
    if (!live_hidden_rerun())
        live_detach(backend->friend_request(backend->self, xuid), "friend request");
    kernel_return(4u, 0u);
}

static void live_friends_answer_request(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint64_t xuid = live_friend_xuid(kernel_arg(2));
    if (backend == NULL || backend->friend_answer == NULL) {
        kernel_return(3u, LIVE_E_FAIL);
        return;
    }
    if (!live_hidden_rerun())
        live_detach(backend->friend_answer(backend->self, xuid, live_answer(kernel_arg(3))), "friend answer");
    kernel_return(3u, 0u);
}

static void live_friends_remove(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint64_t xuid = live_friend_xuid(kernel_arg(2));
    if (backend == NULL || backend->friend_remove == NULL) {
        kernel_return(2u, LIVE_E_FAIL);
        return;
    }
    if (!live_hidden_rerun())
        live_detach(backend->friend_remove(backend->self, xuid), "friend remove");
    kernel_return(2u, 0u);
}

static uint32_t live_friend_xuids(uint32_t records, uint32_t count, uint64_t *out)
{
    uint32_t taken = 0u;
    for (; taken < count && taken < RECOMP_LIVE_MAX_FRIENDS; ++taken)
        out[taken] = live_friend_xuid(records + taken * LIVE_FRIEND_RECORD_BYTES);
    return taken;
}

static void live_friends_game_invite(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    uint8_t kid[8];
    const uint32_t kid_lo = kernel_arg(2), kid_hi = kernel_arg(3);
    memcpy(kid, &kid_lo, 4u);
    memcpy(kid + 4, &kid_hi, 4u);
    uint64_t xuids[RECOMP_LIVE_MAX_FRIENDS];
    const uint32_t count = live_friend_xuids(kernel_arg(5), kernel_arg(4), xuids);
    if (backend == NULL || backend->game_invite == NULL) {
        kernel_return(5u, LIVE_E_FAIL);
        return;
    }
    if (!live_hidden_rerun())
        live_detach(backend->game_invite(backend->self, kid, xuids, count), "game invite");
    kernel_return(5u, 0u);
}

static void live_friends_revoke_game_invite(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    uint8_t kid[8];
    const uint32_t kid_lo = kernel_arg(2), kid_hi = kernel_arg(3);
    memcpy(kid, &kid_lo, 4u);
    memcpy(kid + 4, &kid_hi, 4u);
    uint64_t xuids[RECOMP_LIVE_MAX_FRIENDS];
    const uint32_t count = live_friend_xuids(kernel_arg(5), kernel_arg(4), xuids);
    if (backend == NULL || backend->revoke_invite == NULL) {
        kernel_return(5u, LIVE_E_FAIL);
        return;
    }
    if (!live_hidden_rerun())
        live_detach(backend->revoke_invite(backend->self, kid, xuids, count), "invite revoke");
    kernel_return(5u, 0u);
}

static void live_friends_answer_game_invite(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint64_t xuid = live_friend_xuid(kernel_arg(2));
    if (backend == NULL || backend->answer_invite == NULL) {
        kernel_return(3u, LIVE_E_FAIL);
        return;
    }
    if (!live_hidden_rerun())
        live_detach(backend->answer_invite(backend->self, xuid, live_answer(kernel_arg(3))), "invite answer");
    kernel_return(3u, 0u);
}

static void live_friends_join_game(void)
{
    /* (user index, friend record). The game calls this only for a friend in
       another title (online_friend_join_game 0x2a3390); for the same title it
       goes straight to the pending invite. Either way it then copies the
       record into g_pending_invite, and page 3 reaches
       online_join_from_friend_record (0x2a46c0), which calls
       XOnlineMatchSessionFindFromID with the record's session id
       (+0x28) and joins the result through online_session_join. The session
       lookup and the transport's connect carry the join, so no backend
       request belongs here; a cross-title launch is out of scope. */
    kernel_return(2u, 0u);
}

static void live_friends_accepted_invite(void)
{
    /* (friend record). 0 means an invite was accepted from outside the game;
       the game then ages it against its own timestamp and joins it through
       the pending-invite path, XOnlineMatchSessionFindFromID on the record's
       session id. */
    const RecompLiveBackend *backend = live_xapi_backend();
    RecompLiveFriend from;
    if (backend != NULL && backend->accepted_invite != NULL && backend->accepted_invite(backend->self, &from)) {
        live_write_friend(kernel_arg(1), &from);
        kernel_return(1u, 0u);
        return;
    }
    kernel_return(1u, 1u); /* S_FALSE: no invite was accepted outside the game */
}

static void live_friends_title_name(void)
{
    /* (title id, language, count, buffer). The friend detail page's join
       spinner (0x2a9d80 case 3) formats this name into the localized
       "joining" text through friend_title_name (0x2a0140), which also rewrites
       it as L"DEAD OR ALIVE %d ULTIMATE" with the friend's presence byte + 1
       for a same-title friend in a session. The certificate gives this title
       id but has an empty name field, so this is the game's own name for it;
       a title the service knows nothing about answers with an empty name. */
    const uint32_t title = kernel_arg(1), count = kernel_arg(3), buffer = kernel_arg(4);
    if (buffer != 0u && count != 0u) {
        uint32_t units = 0u;
        if (title == LIVE_TITLE_ID)
            for (; live_title_name[units] != '\0' && units + 1u < count; ++units) {
                const uint16_t unit = (uint16_t)(unsigned char)live_title_name[units];
                live_xapi_store(buffer + units * 2u, &unit, sizeof unit);
            }
        const uint16_t end = 0u;
        live_xapi_store(buffer + units * 2u, &end, sizeof end);
    }
    kernel_return(4u, 0u);
}

/* XOnlineTitleIdIsSameTitle (0x393c9d -> 0x39e4f4) answers
   title == *(this + 4), and XOnlineStartup fills that dword from the XBE
   certificate's title id at certificate + 8: 0x54430006 in DOA2.xbe. */
static void live_title_id_is_same(void)
{
    kernel_return(1u, kernel_arg(1) == LIVE_TITLE_ID ? 1u : 0u);
}

/* --- match sessions and search --- */

static void live_session_slots(uint32_t first, uint32_t slots[RECOMP_LIVE_SESSION_SLOTS])
{
    for (unsigned i = 0u; i < RECOMP_LIVE_SESSION_SLOTS; ++i) slots[i] = kernel_arg(first + i);
}

/* The game's create passes all 27 attributes; an update passes the same array
   with only the changed entries marked (record +4). Keep the packed image
   between calls so an update can send the whole blob the matchmaker stores: a
   re-create on a roster change uses create, so the image always belongs to the
   session this process hosts. */
static uint32_t live_pack_attributes(uint32_t array, bool all)
{
    if (array == 0u) return live_attributes_size;
    uint32_t offset = 0u;
    for (unsigned i = 0u; i < LIVE_ATTRIBUTE_COUNT; ++i) {
        const uint32_t entry = array + i * LIVE_ATTRIBUTE_ENTRY_BYTES;
        const uint32_t id = live_xapi_u32(entry);
        const uint32_t dirty = live_xapi_u32(entry + 4u);
        const uint32_t size = live_attribute_bytes[i];
        if (all || dirty != 0u) {
            uint8_t *out = live_attributes + offset;
            memset(out, 0, size);
            const uint32_t value = live_xapi_u32(entry + 8u);
            if ((id & 0x00f00000u) == 0x00100000u) {
                for (uint32_t c = 0u; value != 0u && c + 2u < size; c += 2u) {
                    memcpy(out + c, recomp_memory(value + c, 2u), 2u);
                    if (out[c] == 0u && out[c + 1u] == 0u) break;
                }
            } else if ((id & 0x00f00000u) == 0x00200000u) {
                const uint32_t length = live_xapi_u32(entry + 12u);
                const uint32_t taken = length < size ? length : size;
                if (value != 0u && taken != 0u) memcpy(out, recomp_memory(value, taken), taken);
            } else {
                memcpy(out, recomp_memory(entry + 8u, 8u), 8u);
            }
        }
        offset += size;
    }
    live_attributes_size = offset;
    return offset;
}

static void live_session_create(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(8), array = kernel_arg(6);
    if (task_out == 0u || backend == NULL || backend->session_create == NULL) {
        kernel_return(8u, LIVE_E_INVALIDARG);
        return;
    }
    uint32_t slots[RECOMP_LIVE_SESSION_SLOTS];
    live_session_slots(1u, slots);
    memset(live_attributes, 0, sizeof live_attributes);
    const uint32_t size = live_pack_attributes(array, true);
    LiveTask *task = live_xapi_task_new(LIVE_KIND_SESSION_CREATE);
    if (!live_xapi_task_start(task, backend->session_create(backend->self, slots, live_attributes, size), task_out)) {
        kernel_return(8u, LIVE_E_FAIL);
        return;
    }
    kernel_return(8u, 0u);
}

static uint64_t live_session_update_hash(const uint8_t kid[8],
    const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS], const uint8_t *attributes, uint32_t size)
{
    uint64_t hash = 14695981039346656037ull;
    for (unsigned i = 0u; i < 8u; ++i) hash = (hash ^ kid[i]) * 1099511628211ull;
    for (unsigned i = 0u; i < RECOMP_LIVE_SESSION_SLOTS; ++i) hash = (hash ^ slots[i]) * 1099511628211ull;
    for (uint32_t i = 0u; i < size; ++i) hash = (hash ^ attributes[i]) * 1099511628211ull;
    return hash;
}

static LiveTask *live_xapi_task_reclaim(uint32_t kind, uint64_t payload_hash)
{
    if (!live_hidden_rerun()) return NULL;
    const uint32_t frame = recomp_live_rollback_frame();
    for (unsigned i = 0u; i < LIVE_TASK_SLOTS; ++i) {
        LiveTask *task = &live_tasks[i];
        if (task->handle != 0u && task->orphaned && task->kind == kind &&
            task->created_frame == frame && task->payload_hash == payload_hash) {
            task->orphaned = false;
            task->closed = false;
            return task;
        }
    }
    return NULL;
}

static void live_session_update(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(10), array = kernel_arg(8);
    if (task_out == 0u || backend == NULL || backend->session_update == NULL) {
        kernel_return(10u, LIVE_E_INVALIDARG);
        return;
    }
    uint8_t kid[8];
    const uint32_t kid_lo = kernel_arg(1), kid_hi = kernel_arg(2);
    memcpy(kid, &kid_lo, 4u);
    memcpy(kid + 4, &kid_hi, 4u);
    uint32_t slots[RECOMP_LIVE_SESSION_SLOTS];
    live_session_slots(3u, slots);
    const uint32_t size = live_pack_attributes(array, false);
    const uint64_t hash = live_session_update_hash(kid, slots, live_attributes, size);
    /* Replaying a speculative frame that already sent this identical update
       reclaims the in-flight task instead of leaking it and resending; a
       changed payload still sends a fresh request. */
    LiveTask *reclaimed = live_xapi_task_reclaim(LIVE_KIND_SESSION_UPDATE, hash);
    if (reclaimed != NULL) {
        live_xapi_set_u32(task_out, reclaimed->handle);
        kernel_return(10u, 0u);
        return;
    }
    LiveTask *task = live_xapi_task_new(LIVE_KIND_SESSION_UPDATE);
    if (!live_xapi_task_start(task, backend->session_update(backend->self, kid, slots, live_attributes, size), task_out)) {
        kernel_return(10u, LIVE_E_FAIL);
        return;
    }
    task->payload_hash = hash;
    kernel_return(10u, 0u);
}

static void live_session_info(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    LiveTask *task = live_xapi_task_find(kernel_arg(1));
    if (task == NULL || task->request_count == 0u || backend == NULL || backend->session_id == NULL) {
        kernel_return(3u, LIVE_E_INVALIDARG);
        return;
    }
    RecompLiveSessionId id;
    if (!backend->session_id(backend->self, task->requests[0], &id)) {
        live_xapi_task_poll(task);
        if (!backend->session_id(backend->self, task->requests[0], &id)) {
            kernel_return(3u, (int32_t)task->final < 0 ? task->final : LIVE_E_FAIL);
            return;
        }
    }
    live_xapi_store(kernel_arg(2), id.kid, sizeof id.kid);
    live_xapi_store(kernel_arg(3), id.key, sizeof id.key);
    kernel_return(3u, 0u);
}

static void live_session_delete(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(4);
    if (task_out == 0u || backend == NULL || backend->session_delete == NULL) {
        kernel_return(4u, LIVE_E_INVALIDARG);
        return;
    }
    uint8_t kid[8];
    const uint32_t kid_lo = kernel_arg(1), kid_hi = kernel_arg(2);
    memcpy(kid, &kid_lo, 4u);
    memcpy(kid + 4, &kid_hi, 4u);
    LiveTask *task = live_xapi_task_new(LIVE_KIND_SESSION_DELETE);
    if (!live_xapi_task_start(task, backend->session_delete(backend->self, kid), task_out)) {
        kernel_return(4u, LIVE_E_FAIL);
        return;
    }
    kernel_return(4u, 0u);
}

static void live_session_find(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(4);
    if (task_out == 0u || backend == NULL || backend->find == NULL) {
        kernel_return(4u, LIVE_E_INVALIDARG);
        return;
    }
    uint8_t kid[8];
    const uint32_t kid_lo = kernel_arg(1), kid_hi = kernel_arg(2);
    memcpy(kid, &kid_lo, 4u);
    memcpy(kid + 4, &kid_hi, 4u);
    LiveTask *task = live_xapi_task_new(LIVE_KIND_FIND);
    if (!live_xapi_task_start(task, backend->find(backend->self, kid), task_out)) {
        kernel_return(4u, LIVE_E_FAIL);
        return;
    }
    kernel_return(4u, 0u);
}

/* Quick Match and OptiMatch both enter XOnlineMatchSearch from
   online_match_search_start 0x29f940 as
   (procedure 1, max results 25, attribute count 7, filters, results length,
   0, &task). The filter block is the game's own attribute array, built on
   that function's stack, not the create/update array at 0xf24918. It is seven
   16-byte records, cleared and then filled from seven page dwords:
   [id][flags = 0][value][length = 0]. Ids the game emits:
     0x00000000  integer equality filter; the value is at +8
     0x00F00000  no filter (wildcard); the retail packer writes only this id
     0x00100000  wide string; not emitted by a search
     0x00200000  blob; not emitted by a search
   The slots are positional, in the order the page edits them. Quick Match
   passes NULL and uses the defaults [3, 0, 0, 0x13, 0, 0, 0], which become
   record 0 value 3, records 1/2/6 wildcard, record 3 value 0x13, record 4
   value 0 (a literal zero, not a wildcard) and record 5 wildcard. OptiMatch
   passes page+0xe0, a copy of its edit fields at page+0x100, through the same
   builder. Only slots 0/1/2/5/6 turn a zero into the 0xF00000 wildcard.
   The game filters the returned records itself in
   online_search_filter_results 0x2a4740 using the parsed attributes and the
   gate at record+0x50, so the matchmaker may return every open session; the
   raw 112 bytes only need to be forwarded for a service that wants them. */
static void live_search(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(7);
    if (task_out == 0u || backend == NULL || backend->search == NULL) {
        kernel_return(7u, LIVE_E_INVALIDARG);
        return;
    }
    const uint32_t attributes = kernel_arg(4), attribute_count = kernel_arg(3);
    const uint32_t filters_size = attributes == 0u ? 0u
        : attribute_count < 0x40u ? attribute_count * LIVE_ATTRIBUTE_ENTRY_BYTES : 0x400u;
    const uint8_t *filters = filters_size == 0u ? NULL : recomp_memory(attributes, filters_size);
    LiveTask *task = live_xapi_task_new(LIVE_KIND_SEARCH);
    if (!live_xapi_task_start(task, backend->search(backend->self, kernel_arg(1), filters, filters_size), task_out)) {
        kernel_return(7u, LIVE_E_FAIL);
        return;
    }
    kernel_return(7u, 0u);
}

/* The backend's four slot counts are XOnlineMatchSessionCreate's own order
   (public filled, public open, private filled, private open), which is what the
   matchmaker protocol carries. The search record the game reads keeps the Live
   service's order instead: public open, private open, public filled, private
   filled. CXo_XOnlineMatchSessionCreate packs its request that way
   (xonline_match_session_put: argument 2 at +0x34, 4 at +0x38, 1 at +0x3c, 3
   at +0x40), and online_session_join adds slot 0 to slot 2 for the public total
   and slot 1 to slot 3 for the private one. Writing the create order here would
   put the open counts where the game reads the filled ones. */
static void live_record_slots(uint8_t header[LIVE_SEARCH_HEADER_BYTES], const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS])
{
    memcpy(header + LIVE_SEARCH_SLOTS, &slots[1], 4u);      /* public open */
    memcpy(header + LIVE_SEARCH_SLOTS + 4u, &slots[3], 4u); /* private open */
    memcpy(header + LIVE_SEARCH_SLOTS + 8u, &slots[0], 4u); /* public filled */
    memcpy(header + LIVE_SEARCH_SLOTS + 12u, &slots[2], 4u); /* private filled */
}

static void live_write_search_record(uint32_t record, const RecompLiveSession *session)
{
    uint8_t header[LIVE_SEARCH_HEADER_BYTES];
    memset(header, 0, sizeof header);
    memcpy(header + LIVE_SEARCH_KID, session->id.kid, sizeof session->id.kid);
    live_fill_xnaddr(header + LIVE_SEARCH_XNADDR, &session->host.address);
    memcpy(header + LIVE_SEARCH_KEY, session->id.key, sizeof session->id.key);
    live_record_slots(header, session->slots);
    /* The gate at +0x50 stays 0: the game filters the records itself. */
    live_xapi_store(record, header, sizeof header);
    uint8_t attributes[LIVE_ATTRIBUTE_BYTES];
    memset(attributes, 0, sizeof attributes);
    const uint32_t size = session->attributes_size < LIVE_ATTRIBUTE_BYTES
        ? session->attributes_size
        : LIVE_ATTRIBUTE_BYTES;
    if (size != 0u) memcpy(attributes, session->attributes, size);
    live_terminate_attributes(attributes, sizeof attributes);
    live_xapi_store(record + LIVE_SEARCH_ATTRIBUTES, attributes, sizeof attributes);
}

/* XOnlineMatchSearchGetResults(task, &result_array, &count). The second
   argument is the pointer-array out, not the count: online_update 0x2a5530
   pushes &count (0xf24910) first, then a local pointer out, then the task
   (0x2a5a23..0x2a5a34), and CXo_XOnlineMatchSearchGetResults 0x39cf35 writes
   *param_3 = the task's pointer array and *param_4 = the row count. The game
   then indexes that array, copies each 0x54-byte header into its own 25 x 0x2f4
   records at 0xf1d2f0 and calls XOnlineMatchSearchParse 0x393c87. Writing the
   count to the second argument and the pointers to the third corrupts the
   caller's stack and the search count. */
static void live_search_results(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    LiveTask *task = live_xapi_task_find(kernel_arg(1));
    const uint32_t array_out = kernel_arg(2), count_out = kernel_arg(3);
    if (task == NULL || (task->kind != LIVE_KIND_SEARCH && task->kind != LIVE_KIND_FIND) ||
        array_out == 0u || count_out == 0u || backend == NULL || backend->results == NULL) {
        kernel_return(3u, LIVE_E_INVALIDARG);
        return;
    }
    if (!task->complete) live_xapi_task_poll(task);
    uint32_t count = 0u;
    uint32_t array = 0u;
    if (task->complete && (int32_t)task->final >= 0 && task->request_count != 0u) {
        count = backend->results(backend->self, task->requests[0], live_sessions, RECOMP_LIVE_MAX_RESULTS);
        if (count > RECOMP_LIVE_MAX_RESULTS) count = RECOMP_LIVE_MAX_RESULTS;
        const uint32_t scratch = live_scratch(&live_search_scratch,
            RECOMP_LIVE_MAX_RESULTS * LIVE_SEARCH_RECORD_BYTES);
        array = live_scratch(&live_search_pointers, RECOMP_LIVE_MAX_RESULTS * 4u);
        if (scratch == 0u || array == 0u) {
            count = 0u;
            array = 0u;
        }
        for (uint32_t i = 0u; i < count; ++i) {
            const uint32_t record = scratch + i * LIVE_SEARCH_RECORD_BYTES;
            live_write_search_record(record, &live_sessions[i]);
            live_xapi_set_u32(array + i * 4u, record);
        }
    }
    live_xapi_set_u32(array_out, array);
    live_xapi_set_u32(count_out, count);
    kernel_return(3u, 0u);
}

/* XOnlineMatchSearchResultsLen(max results, attribute count, specs) is the
   retail library's response-buffer size, not the game's record array. CXo_
   XOnlineMatchSearchResultsLen 0x39d0b0 starts at 0x54, adds 0x10 for an
   integer spec, 10 + 2 * length for a wide string (id 0x100000), 10 + length
   for a blob (id 0x200000) and 8 otherwise, then multiplies by the result
   count and adds 0x5c. For the game's 27 specs (0x7bfd00) a record is 0x624
   bytes (0x54 header + 0x5d0 of attributes), so 25 results are
   0x624 * 25 + 0x5c = 0x99e0. xonline_match_session_alloc 0x39d479
   allocates exactly dwResultsLen bytes at task+0x40 (minimum 0x118) plus
   maxResults * 4 at task+0x3c; the game allocates nothing itself. The old
   0x4000 is smaller than 25 records of 0x2f4, so a library-side allocation
   would overflow. */
static void live_search_results_len(void)
{
    const uint32_t count = kernel_arg(1), attributes = kernel_arg(2), specs = kernel_arg(3);
    uint64_t record = 0x54u;
    const uint32_t clamped = attributes < 0x100u ? attributes : 0x100u;
    for (uint32_t i = 0u; i < clamped; ++i) {
        const uint32_t id = live_xapi_u32(specs + i * 8u);
        const uint32_t size = live_xapi_u32(specs + i * 8u + 4u);
        if (id == 0u) record += 0x10u;
        else if (id == 0x00100000u) record += 10u + (uint64_t)size * 2u;
        else if (id == 0x00200000u) record += 10u + size;
        else record += 8u;
    }
    const uint64_t total = record * count + 0x5cu;
    kernel_return(3u, total > 0xffffffffu ? 0xffffffffu : (uint32_t)total);
}

static void live_search_parse(void)
{
    const uint32_t result = kernel_arg(1), out = kernel_arg(4);
    if (result == 0u || out == 0u) {
        kernel_return(4u, LIVE_E_INVALIDARG);
        return;
    }
    uint8_t attributes[LIVE_ATTRIBUTE_BYTES];
    live_xapi_load(attributes, result + LIVE_SEARCH_ATTRIBUTES, sizeof attributes);
    live_terminate_attributes(attributes, sizeof attributes);
    live_xapi_store(out, attributes, sizeof attributes);
    kernel_return(4u, 0u);
}

/* FUN_00395bb4 0x395bb4 is the retail notification-context constructor that
   online_invite_message_context_create 0x2a1040 calls before a friend request or game invite. When it
   succeeds, g_online_invite_message_context 0xf1d2a8 becomes a retail object and the game switches to the
   library-internal extended paths FUN_00397b64 0x397b64 / FUN_00397b91
   0x397b91. Those create real retail task objects at 0xf1ca64 and later read
   their property bags through FUN_00395b8b 0x395b8b / 9a / a9; the task
   handle would be polled through the replaced XOnlineTaskContinue, which
   cannot run a retail task. Refusing the context keeps the game on the
   public XOnlineFriendsGameInvite / XOnlineFriendsRequest thunks that this
   file and the backend own. Temporary seam: remove it when the extended
   notification path is implemented. */
static void live_notification_context(void) { kernel_return(8u, LIVE_E_FAIL); }

/* --- feedback, stats and rankings --- */

static void live_feedback(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(8);
    const uint64_t xuid = (uint64_t)kernel_arg(2) | ((uint64_t)kernel_arg(3) << 32);
    if (task_out == 0u || backend == NULL || backend->feedback == NULL) {
        kernel_return(8u, LIVE_E_INVALIDARG);
        return;
    }
    LiveTask *task = live_xapi_task_new(LIVE_KIND_FEEDBACK);
    if (!live_xapi_task_start(task, backend->feedback(backend->self, xuid, kernel_arg(5)), task_out)) {
        kernel_return(8u, LIVE_E_FAIL);
        return;
    }
    kernel_return(8u, 0u);
}

/* --- keys, QoS and randomness --- */

static void live_register_key(void) { kernel_return(2u, 0u); }
static void live_unregister_key(void) { kernel_return(1u, 0u); }
static void live_qos_listen(void) { kernel_return(5u, 0u); }

/* XNQOS layout the game reads (XNetQosLookup, retail CXo 0x39d4xx):
     +0x00  cxnqos, the number of addresses queried
     +0x04  cxnqosPending; online_update case 0xb waits for 0
     +0x08  entry 0, then one 0x18-byte XNQOSINFO per queried address:
       +0x00  BYTE bFlags: bit 0 complete, bit 1 target contacted, bit 2 disabled
       +0x02  WORD cProbesXmit, +0x04 cProbesRecv: sent - received is the loss
       +0x0c  WORD wRttMinInMsecs
       +0x0e  WORD wRttMedInMsecs
       +0x10  DWORD dwUpBitsPerSec, +0x14 dwDnBitsPerSec
   DOA2U's readers, all found in Ghidra:
   - online_update 0x2a5530 waits on handle+4 before sorting the search.
   - online_search_filter_results 0x2a4740 stores handle+8+i*0x18 in the
     search record at +0x2f0, so all 25 result slots need an entry.
   - search_result_compare_qos 0x2a2420 sorts by entry+0 bit 0 and entry+0x0e (missing = 0xffff).
   - search_result_qos_bars 0x2ab0c0 (search result bars) and session_player_qos_bars 0x2a8850 (session bars) map
     the RTT through qos_rtt_to_delay_batches 0x2946e0; bit 2 means retry / no quality.
   - session_player_qos_state 0x294660 and session_player_qos_rtt 0x2946c0 read handle+8 and
     handle+0x16 (entry 0) for the local slot's peer.
   - online_tag_swap_resync 0xd1570 and online_team_swap_resync 0xd2070 read the peer's RTT,
     compute (rtt*3+199)/100 (qos_rtt_to_delay_batches 0x2946e0) and set the lockstep
     delay batches (lockstep_set_requested_delay_batches 0x293a60 clamps to 2..7). The transport's measured
     median puts the shipped 50 ms at 3; 20 ms gives 2, and 167 ms or more
     gives the game's own maximum of 7. No game code reads the probe counters
     or a bandwidth field, so the counters carry the loss and the bandwidth
     stays 0.

   The transport (live_transport.c) probes each address on the route its
   game datagrams use and answers asynchronously; this file copies the
   entries into the guest handle as they settle. A target runner that cannot
   answer the probes is the shipped 50 ms (an old runner, or a peer still
   opening its path), and so is a search result, which has no route; a peer
   forgotten mid-request is the console's no-reply entry, complete with wRtt
   0xffff and no bars. apxna (argument 2)
   is the array of XNADDR pointers the game builds from the search records or
   the session players. */
static uint32_t live_qos_handle(unsigned slot)
{
    return live_qos_pool + slot * LIVE_QOS_BYTES;
}

static int live_qos_slot(uint32_t handle)
{
    if (live_qos_pool == 0u || handle < live_qos_pool) return -1;
    const uint32_t offset = handle - live_qos_pool;
    if (offset % LIVE_QOS_BYTES != 0u) return -1;
    const uint32_t slot = offset / LIVE_QOS_BYTES;
    return slot < LIVE_QOS_HANDLES ? (int)slot : -1;
}

/* One XNQOSINFO from what the transport knows. Pending entries keep their
   zeroed bytes; an answer carries the contact bit and its min/median, a
   fallback the shipped 50 ms, and a no-reply entry wRtt 0xffff so the game's
   sort puts it last and its bars show none. */
static void live_qos_write_entry(uint32_t guest, uint32_t index, const RecompLiveQosEntry *entry)
{
    const uint32_t at = guest + 8u + index * LIVE_QOS_ENTRY_BYTES;
    uint8_t flags = 0u;
    uint16_t min_ms = 0u, med_ms = 0u;
    switch ((RecompLiveQosState)entry->state) {
    case RECOMP_LIVE_QOS_ANSWERED:
        flags = LIVE_QOS_COMPLETE | LIVE_QOS_CONTACTED;
        min_ms = entry->rtt_min_ms;
        med_ms = entry->rtt_med_ms;
        break;
    case RECOMP_LIVE_QOS_FALLBACK:
        flags = LIVE_QOS_COMPLETE;
        min_ms = med_ms = LIVE_QOS_DEFAULT_RTT_MS;
        break;
    case RECOMP_LIVE_QOS_NO_REPLY:
        flags = LIVE_QOS_COMPLETE;
        min_ms = med_ms = LIVE_QOS_MISSING_RTT_MS;
        break;
    default: /* pending */
        break;
    }
    live_xapi_store(at + LIVE_QOS_FLAGS, &flags, 1u);
    live_xapi_store(at + LIVE_QOS_PROBES_SENT, &entry->probes_sent, 2u);
    live_xapi_store(at + LIVE_QOS_PROBES_RECEIVED, &entry->probes_received, 2u);
    if (flags != 0u) {
        live_xapi_store(at + LIVE_QOS_MIN_RTT, &min_ms, 2u);
        live_xapi_store(at + LIVE_QOS_MEDIAN_RTT, &med_ms, 2u);
    }
}

/* Copies the transport's current entries into the guest handle and counts
   what is still pending, which is what the game polls. */
static void live_qos_refresh(unsigned slot)
{
    if (slot >= LIVE_QOS_HANDLES) return;
    if (live_qos_slots[slot].guest == 0u || !live_qos_slots[slot].started) return;
    const uint32_t count = live_qos_slots[slot].count;
    RecompLiveQosEntry entries[LIVE_QOS_ENTRIES];
    bool done = false;
    const uint32_t written = recomp_live_transport_qos_results(slot, entries, count, &done);
    if (written < count) {
        /* The transport closed under a lookup (a logoff): settle it at the
           shipped figure so the game's wait ends instead of polling forever. */
        for (uint32_t i = 0u; i < count; ++i) {
            memset(&entries[i], 0, sizeof entries[i]);
            entries[i].state = RECOMP_LIVE_QOS_FALLBACK;
        }
        done = true;
    }
    uint32_t pending = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        if (entries[i].state == RECOMP_LIVE_QOS_PENDING) ++pending;
        live_qos_write_entry(live_qos_slots[slot].guest, i, &entries[i]);
    }
    live_xapi_store(live_qos_slots[slot].guest + 4u, &pending, 4u);
    live_qos_slots[slot].done = done && pending == 0u;
}

static void live_qos_init_guest_buffer(unsigned slot)
{
    const uint32_t qos = live_qos_slots[slot].guest;
    const uint32_t queried = live_qos_slots[slot].count;
    const bool started = live_qos_slots[slot].started;
    uint8_t buffer[LIVE_QOS_BYTES];
    memset(buffer, 0, sizeof buffer);
    memcpy(buffer, &queried, sizeof queried);
    const uint32_t pending = started ? queried : 0u;
    memcpy(buffer + 4u, &pending, sizeof pending);
    live_xapi_store(qos, buffer, sizeof buffer);
    if (started) {
        live_qos_refresh(slot);
    } else {
        /* No transport (or no addresses): the shipped figure, as before. */
        RecompLiveQosEntry fallback;
        memset(&fallback, 0, sizeof fallback);
        fallback.state = RECOMP_LIVE_QOS_FALLBACK;
        for (uint32_t i = 0u; i < queried; ++i) live_qos_write_entry(qos, i, &fallback);
    }
}

/* XNetQosLookup(cxna, apxna, ...). The arrays after the count are not read:
   the transport only needs each address's virtual ina, and the session key a
   console would sign probes with has no place in this port's peer route. */
static void live_qos_lookup(void)
{
    live_rollback_reap();
    const uint32_t handle_out = kernel_arg(12);
    if (handle_out == 0u) {
        kernel_return(12u, LIVE_E_INVALIDARG);
        return;
    }
    if (live_qos_pool == 0u)
        live_qos_pool = recomp_kernel_allocate_pool(LIVE_QOS_HANDLES * LIVE_QOS_BYTES);
    uint32_t queried = kernel_arg(1);
    if (queried > LIVE_QOS_ENTRIES) queried = LIVE_QOS_ENTRIES;
    uint32_t virtual_inas[LIVE_QOS_ENTRIES];
    memset(virtual_inas, 0, sizeof virtual_inas);
    const uint32_t addresses = kernel_arg(2); /* XNADDR *apxna[] */
    for (uint32_t i = 0u; addresses != 0u && i < queried; ++i) {
        const uint32_t xnaddr = live_xapi_u32(addresses + 4u * i);
        if (xnaddr == 0u) continue;
        uint32_t ina = live_xapi_u32(xnaddr + 4u); /* XNADDR.inaOnline */
        if (ina == 0u) ina = live_xapi_u32(xnaddr); /* the same value here */
        virtual_inas[i] = ina;
    }
    if (live_hidden_rerun()) {
        const uint32_t frame = recomp_live_rollback_frame();
        for (unsigned i = 0u; i < LIVE_QOS_HANDLES; ++i) {
            if (live_qos_slots[i].guest != 0u && live_qos_slots[i].orphaned &&
                live_qos_slots[i].created_frame == frame && live_qos_slots[i].count == queried &&
                (queried == 0u || memcmp(live_qos_slots[i].inas, virtual_inas, queried * sizeof virtual_inas[0]) == 0)) {
                live_qos_slots[i].orphaned = false;
                live_qos_slots[i].closed = false;
                live_qos_init_guest_buffer(i);
                live_xapi_set_u32(handle_out, live_qos_slots[i].guest);
                kernel_return(12u, 0u);
                return;
            }
        }
    }
    unsigned slot = LIVE_QOS_HANDLES;
    unsigned oldest_closed = LIVE_QOS_HANDLES;
    for (unsigned i = 0u; live_qos_pool != 0u && i < LIVE_QOS_HANDLES; ++i) {
        if (live_qos_slots[i].guest == 0u) {
            slot = i;
            break;
        }
        if (live_qos_slots[i].closed &&
            (oldest_closed == LIVE_QOS_HANDLES ||
                live_qos_slots[i].closed_frame < live_qos_slots[oldest_closed].closed_frame))
            oldest_closed = i;
    }
    if (slot == LIVE_QOS_HANDLES && oldest_closed != LIVE_QOS_HANDLES) {
        live_warn_in_window_eviction("QoS handle", live_qos_slots[oldest_closed].guest,
            live_qos_slots[oldest_closed].closed_frame);
        live_qos_slot_release(oldest_closed);
        slot = oldest_closed;
    }
    if (slot == LIVE_QOS_HANDLES) {
        kernel_return(12u, LIVE_E_FAIL);
        return;
    }
    const bool started = queried != 0u && recomp_live_transport_qos_start(slot, virtual_inas, queried);
    const uint32_t qos = live_qos_handle(slot);
    memset(&live_qos_slots[slot], 0, sizeof live_qos_slots[slot]);
    live_qos_slots[slot].guest = qos;
    live_qos_slots[slot].count = queried;
    live_qos_slots[slot].started = started;
    live_qos_slots[slot].done = !started;
    if (queried != 0u) memcpy(live_qos_slots[slot].inas, virtual_inas, queried * sizeof virtual_inas[0]);
    if (recomp_live_rollback_active()) {
        live_qos_slots[slot].rollback_created = true;
        live_qos_slots[slot].created_frame = recomp_live_rollback_frame();
    }
    live_qos_init_guest_buffer(slot);
    live_xapi_set_u32(handle_out, qos);
    kernel_return(12u, 0u);
}

/* XNetQosRelease(handle): the game holds one handle per search or session
   peer and clears its own pointer afterwards. Free the slot so the next
   lookup gets a fresh, independent buffer instead of overwriting a live
   peer's result (a single shared buffer aliases every session player). */
static void live_qos_release(void)
{
    live_rollback_reap();
    const uint32_t qos = kernel_arg(1);
    const int slot = live_qos_slot(qos);
    if (slot >= 0 && live_qos_slots[slot].guest != 0u &&
        !live_qos_slots[slot].closed && !live_qos_slots[slot].orphaned) {
        uint8_t zero[LIVE_QOS_BYTES];
        memset(zero, 0, sizeof zero);
        live_xapi_store(qos, zero, sizeof zero);
        if (recomp_live_rollback_active()) {
            live_qos_slots[slot].closed = true;
            live_qos_slots[slot].closed_frame = recomp_live_rollback_frame();
        } else {
            live_qos_slot_release((unsigned)slot);
        }
    }
    kernel_return(1u, 0u);
}

/* Once per frame, after the transport has heard the socket: copy each live
   handle's settled entries and its pending count. A settled handle is left
   alone unless a rollback rewind put a pending count back in it, since
   rewriting it every frame would mark its pages dirty in every save. */
static void live_qos_pump(void)
{
    for (unsigned i = 0u; i < LIVE_QOS_HANDLES; ++i) {
        if (live_qos_slots[i].guest == 0u || live_qos_slots[i].closed || live_qos_slots[i].orphaned) continue;
        if (live_qos_slots[i].done && live_xapi_u32(live_qos_slots[i].guest + 4u) == 0u) continue;
        live_qos_refresh(i);
    }
}

static void live_title_xnaddr(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t out = kernel_arg(1);
    uint8_t xnaddr[0x24];
    memset(xnaddr, 0, sizeof xnaddr);
    RecompLiveUser user;
    if (backend != NULL && backend->local_user != NULL && backend->local_user(backend->self, &user))
        live_fill_xnaddr(xnaddr, &user.address);
    live_xapi_store(out, xnaddr, sizeof xnaddr);
    kernel_return(1u, 0xe6u); /* ethernet, static, gateway, dns, online */
}

/* save_blob_decrypt (cdecl: data**, size*, roamable), which deciphers a save
   in place. A non-roamable save (ups.dat) is keyed by the XNADDR MAC that
   get_title_xnaddr_mac (0x21280) caches at 0x7cac5c on first use. One that
   fails is retried once under the account's former MAC (live_backend.h), the
   cache then put back, so the game's next save of it uses the current MAC.
   A failed load makes the game delete the profile.
   The decrypt stores its pad length over its roamable argument (0x217a6), so
   the retry puts all three arguments back. A wrong key passes the pad check
   when the pad length deciphers to 0, and save_game_read (0x21c50) then fails
   the save on its trailer (0x20610), so a decrypt counts only with that
   trailer: the last 0x17 bytes, as at 0x3c1e00. */
extern void sub_000216E0(void);
enum {
    SAVE_BLOB_DECRYPT = 0x000216e0u,
    TITLE_MAC = 0x007cac5cu,
    TITLE_MAC_VALID = 0x007cac62u,
    SAVE_BLOB_MAX_BYTES = 0x20000u, /* ups.dat is 0x12148 */
    SAVE_BLOB_ARGS_BYTES = 12u,
    SAVE_BLOB_TRAILER = 0x003c1e00u,
    SAVE_BLOB_TRAILER_BYTES = 0x17u,
};

static bool live_save_blob_decrypted(uint32_t data_at, uint32_t size_at)
{
    const uint32_t size = live_xapi_u32(size_at);
    return recomp_runtime.registers.eax == 0u && size >= SAVE_BLOB_TRAILER_BYTES &&
        memcmp(recomp_memory(live_xapi_u32(data_at) + size - SAVE_BLOB_TRAILER_BYTES, SAVE_BLOB_TRAILER_BYTES),
            recomp_memory(SAVE_BLOB_TRAILER, SAVE_BLOB_TRAILER_BYTES), SAVE_BLOB_TRAILER_BYTES) == 0;
}

static void live_save_blob_decrypt(void)
{
    static const uint8_t no_mac[6];
    const uint32_t esp = recomp_runtime.registers.esp;
    const uint32_t data_at = live_xapi_u32(esp + 4u), size_at = live_xapi_u32(esp + 8u);
    const bool roamable = (live_xapi_u32(esp + 12u) & 0xffu) != 0u;
    const uint32_t data = live_xapi_u32(data_at), size = live_xapi_u32(size_at);
    const RecompLiveBackend *backend = live_xapi_backend();
    RecompLiveUser user = {0};
    uint8_t args[SAVE_BLOB_ARGS_BYTES];
    uint8_t *copy = NULL;
    memcpy(args, recomp_memory(esp + 4u, sizeof args), sizeof args);
    if (!roamable && size <= SAVE_BLOB_MAX_BYTES && backend != NULL && backend->local_user != NULL &&
        backend->local_user(backend->self, &user) && memcmp(user.former_mac, no_mac, sizeof no_mac) != 0 &&
        (copy = malloc(size != 0u ? size : 1u)) != NULL) {
        memcpy(copy, recomp_memory(data, size), size);
    }
    sub_000216E0();
    uint8_t mac[8];
    memcpy(mac, recomp_memory(TITLE_MAC, sizeof mac), sizeof mac);
    /* The first pass's result, put back when the retry does not read the save, so a
       decrypt that passed its pad check is never replaced by a failed retry. With no
       room to keep it, the retry is skipped. */
    uint8_t *first = copy != NULL && !live_save_blob_decrypted(data_at, size_at) &&
        memcmp(mac, user.former_mac, 6u) != 0 ? malloc(size != 0u ? size : 1u) : NULL;
    if (first != NULL) {
        const uint32_t after = recomp_runtime.registers.esp;
        const uint32_t first_eax = recomp_runtime.registers.eax;
        const uint32_t first_data = live_xapi_u32(data_at), first_size = live_xapi_u32(size_at);
        uint8_t first_args[SAVE_BLOB_ARGS_BYTES];
        memcpy(first, recomp_memory(data, size), size);
        memcpy(first_args, recomp_memory(esp + 4u, sizeof first_args), sizeof first_args);
        memcpy(recomp_memory(data, size), copy, size);
        memcpy(recomp_memory(esp + 4u, sizeof args), args, sizeof args);
        *recomp_memory_u32(data_at) = data;
        *recomp_memory_u32(size_at) = size;
        memcpy(recomp_memory(TITLE_MAC, 6u), user.former_mac, 6u);
        *recomp_memory(TITLE_MAC_VALID, 1u) = 1u;
        recomp_runtime.registers.esp = esp;
        sub_000216E0();
        recomp_runtime.registers.esp = after;
        memcpy(recomp_memory(TITLE_MAC, sizeof mac), mac, sizeof mac);
        if (live_save_blob_decrypted(data_at, size_at)) {
            fprintf(stderr, "recomp live: read a profile saved by 0.7.2; its next save keeps it readable\n");
        } else {
            memcpy(recomp_memory(data, size), first, size);
            memcpy(recomp_memory(esp + 4u, sizeof first_args), first_args, sizeof first_args);
            *recomp_memory_u32(data_at) = first_data;
            *recomp_memory_u32(size_at) = first_size;
            recomp_runtime.registers.eax = first_eax;
        }
    }
    free(first);
    free(copy);
}

/* XNetRandom: the host's secure random source. The retail game cannot make
   lockstep state depend on this (two consoles' values differ), so a frame run
   again after a rewind may call it without changing what is simulated. A
   source that fails leaves zeros rather than a fixed, predictable sequence. */
static void live_xnet_random(void)
{
    const uint32_t buffer = kernel_arg(1), size = kernel_arg(2);
    if (size != 0u) {
        uint8_t *out = recomp_memory(buffer, size);
        if (!recomp_platform_random_bytes(out, size)) memset(out, 0, size);
    }
    kernel_return(2u, 0u);
}

/* --- lookup --- */

void recomp_live_pump(uint64_t now_ms)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    live_now_ms = now_ms;
    if (backend == NULL) return;
    live_rollback_reap();
    live_pump_detached();
    if (backend->tick != NULL) backend->tick(backend->self, now_ms);
    live_qos_pump();
    recomp_live_tv_tick(now_ms);
}

void recomp_live_xapi_rollback_rewind(uint32_t first_replayed_frame)
{
    for (unsigned i = 0u; i < LIVE_TASK_SLOTS; ++i) {
        if (live_tasks[i].handle == 0u) continue;
        if (live_tasks[i].closed && live_tasks[i].closed_frame >= first_replayed_frame)
            live_tasks[i].closed = false;
        if (live_tasks[i].rollback_created && live_tasks[i].created_frame >= first_replayed_frame)
            live_tasks[i].orphaned = true;
    }
    for (unsigned i = 0u; i < LIVE_QOS_HANDLES; ++i) {
        if (live_qos_slots[i].guest == 0u) continue;
        if (live_qos_slots[i].closed && live_qos_slots[i].closed_frame >= first_replayed_frame)
            live_qos_slots[i].closed = false;
        if (live_qos_slots[i].rollback_created && live_qos_slots[i].created_frame >= first_replayed_frame)
            live_qos_slots[i].orphaned = true;
    }
}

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

RecompFunction recomp_live_lookup(uint32_t guest_address)
{
    /* Live is on only while a backend is installed; without one the game keeps
       its own library and no network, as before. */
    if (live_xapi_backend() == NULL) return NULL;
    switch (guest_address) {
    /* The guest winsock/XNet transport group: one UDP socket carries the
       matchmaker, every peer and the rollback session (live_transport.c). */
    case 0x00381019u: /* socket */
    case 0x00381054u: /* bind */
    case 0x0038103au: /* ioctlsocket */
    case 0x00381024u: /* closesocket */
    case 0x0038102fu: /* shutdown */
    case 0x003810a2u: /* recvfrom */
    case 0x003810c0u: /* sendto */
    case 0x003814d3u: /* WSAGetLastError */
    case 0x00380f9fu: /* XNetXnAddrToInAddr */
    case 0x00381109u: /* XNetInAddrToXnAddr */
        return recomp_live_transport_lookup(guest_address);

    case 0x00381331u: return live_xnet_startup;
    case 0x00381348u: return live_wsa_startup;
    case 0x003941ceu: return live_xonline_startup;
    case 0x003942cbu: return live_xonline_cleanup;
    case 0x00381436u: return live_xnet_cleanup;
    case 0x00381443u: return live_wsa_cleanup;
    case 0x002f9e3du: return live_link_status;
    case 0x0038100eu: return live_title_xnaddr;
    case SAVE_BLOB_DECRYPT: return live_save_blob_decrypt;
    case 0x00380f7eu: return live_xnet_random;

    case 0x00393b96u: return live_get_users;
    case 0x00393ba1u: return live_logon;
    case 0x00393bb0u: return live_logon_results;
    case 0x00393bbbu: return live_logon_users_query;
    case 0x00393bc6u: return live_service_info;
    case 0x00393b80u: return live_task_continue;
    case 0x00393b8bu: return live_task_close;
    case 0x00397394u: return live_string_verify;

    case 0x00393da9u: return live_mutelist_get;
    case 0x00393db8u: return live_mutelist_startup;
    case 0x00393ca8u: return live_notification;
    /* Not an export: the retail notification context online_invite_message_context_create 0x2a1040 starts
       before it hands friend invites/requests to the library internals. */
    case 0x00395bb4u: return live_notification_context;

    case 0x00393cd7u: return live_friends_startup;
    case 0x00393ce2u: return live_friends_enumerate;
    case 0x00393cf8u: return live_friends_latest;
    case 0x00393cedu: return live_friends_enumerate_finish;
    case 0x00393d03u: return live_friends_title_name;
    case 0x00393d0eu: return live_friends_remove;
    case 0x00393d19u: return live_friends_request;
    case 0x00393d3bu: return live_friends_game_invite;
    case 0x00393d5cu: return live_friends_revoke_game_invite;
    case 0x00393d7du: return live_friends_answer_request;
    case 0x00393d88u: return live_friends_answer_game_invite;
    case 0x00393d93u: return live_friends_join_game;
    case 0x00393d9eu: return live_friends_accepted_invite;
    case 0x00393c9du: return live_title_id_is_same;

    case 0x00393be7u: return live_session_create;
    case 0x00393bf6u: return live_session_update;
    case 0x00393c26u: return live_session_info;
    case 0x00393c31u: return live_session_delete;
    case 0x00393c4fu: return live_session_find;
    case 0x00393c6du: return live_search;
    case 0x00393c7cu: return live_search_results;
    case 0x00393c87u: return live_search_parse;
    case 0x00393c92u: return live_search_results_len;

    case 0x00393e07u: return live_feedback;
    case 0x00393e37u: return live_xapi_stat_write;
    case 0x00393e42u: return live_xapi_stat_read;
    case 0x00393e4du: return live_xapi_stat_read_results;
    case 0x00393e5cu: return live_xapi_stat_leader_enumerate;
    case 0x00393e6bu: return live_xapi_stat_leader_results;

    case 0x00380f89u: return live_register_key;
    case 0x00380f94u: return live_unregister_key;
    case 0x00380fd8u: return live_qos_listen;
    case 0x00380fe7u: return live_qos_lookup;
    case 0x00381003u: return live_qos_release;
    default: return NULL;
    }
}
