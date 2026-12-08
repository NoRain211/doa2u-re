/* SPDX-License-Identifier: GPL-3.0-or-later */
/* What live_xapi.c shares with live_xapi_stats.c: the guest task table's
   record, its results, and the guest-memory and task helpers both use. Nothing
   outside the two files includes this. */
#ifndef RECOMP_LIVE_XAPI_INTERNAL_H
#define RECOMP_LIVE_XAPI_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "live_backend.h"

enum {
/* Stat writes take one request per record and stat reads take one request per
   consecutive same-board run (the matchmaker's STAT_WRITE and STAT_READ name
   one board each, so records on different boards cannot share a request); this
   cap counts requests. One XOnlineStatWrite carries at most the 12 records of
   the game's upload context (0xf0a738 + i*0x2ee8 holds twelve 0x3e8-byte slots,
   then the count at +0x2ee4; online_stat_values_queue 0x297150), and the
   sign-in profile read asks for six boards (43, 9, 12, 13, 14, 11) in one
   XOnlineStatRead. live_client.c keeps 32 request slots: a full 12-record
   write plus the six-board read takes 18 and leaves 14 for the friends
   refresh and detached requests. Two tasks at this 16-request cap would
   take all 32, so the cap bounds one task, not the pool. */
LIVE_TASK_REQUESTS = 16,
};

/* Results the game branches on, not HRESULTs. */
enum {
    LIVE_TASK_RUNNING = 0,
    LIVE_TASK_SUCCESS = 0x001500f0u,
    LIVE_TASK_RESULTS = 0x001500f1u, /* friends enumerate: GetLatest now */
    /* Startup tasks stay alive: online_logoff (0x2a4010) continues the
       friends startup task until it reads this code. */
    LIVE_TASK_IDLE = 0x001500f2u,
    LIVE_TASK_LOGON_SUCCESS = 0x001510f0u,
    LIVE_E_INVALIDARG = 0x80150005u,
    LIVE_E_FAIL = 0x80004005u,
};

/* Task kinds: which guest out-pointers a finished task fills and whether its
   backend request stays for a result read. */
enum {
    LIVE_KIND_OTHER = 1,
    LIVE_KIND_LOGON,
    LIVE_KIND_SESSION_CREATE,
    LIVE_KIND_SESSION_UPDATE,
    LIVE_KIND_SESSION_DELETE,
    LIVE_KIND_SEARCH,
    LIVE_KIND_FIND,
    LIVE_KIND_FRIENDS_STARTUP,
    LIVE_KIND_FRIENDS_ENUMERATE,
    LIVE_KIND_MUTELIST_STARTUP,
    LIVE_KIND_MUTELIST_GET,
    LIVE_KIND_FEEDBACK,
    LIVE_KIND_STAT_WRITE,
    LIVE_KIND_STAT_READ,
    LIVE_KIND_LEADER,
};

typedef struct LiveTask {
    uint32_t handle;
    uint32_t kind;
    RecompLiveRequest requests[LIVE_TASK_REQUESTS];
    /* A stat read batches consecutive records that name the same board into
       one request. These say which of the call's records each request covers,
       so a reply fills only those and never another board's record. */
    uint32_t record_first[LIVE_TASK_REQUESTS];
    uint32_t record_span[LIVE_TASK_REQUESTS];
    unsigned request_count;
    uint32_t out[2];  /* guest out-pointers a finished task fills */
    uint32_t capacity;
    uint32_t board; /* a leaderboard's; a stat write's or read's first, for the log */
    uint32_t stat_count;
    uint32_t stat_ids; /* the leaderboard's requested id list (shorts) */
    uint32_t final;
    uint64_t next_ms; /* friends enumerate: when its next query is due */
    bool complete;
    bool keep; /* the request still holds a result the guest reads */
    bool delivered; /* friends enumerate: a list was handed over at least once */
    bool rollback_created; /* created while a rollback session was active */
    bool orphaned;         /* rolled back past created_frame; reclaimable on hidden replay */
    bool closed;           /* XOnlineTaskClose deferred while rollback may rewind past it */
    uint32_t created_frame;
    uint32_t closed_frame;
    uint64_t payload_hash; /* session update: hash of (kid, slots, attributes) for replay match */
} LiveTask;

/* --- guest memory --- */
void live_xapi_load(void *out, uint32_t address, size_t size);
void live_xapi_store(uint32_t address, const void *data, size_t size);
uint32_t live_xapi_u32(uint32_t address);
uint16_t live_xapi_u16(uint32_t address);
void live_xapi_set_u32(uint32_t address, uint32_t value);
const RecompLiveBackend *live_xapi_backend(void);

/* --- tasks --- */
LiveTask *live_xapi_task_find(uint32_t handle);
LiveTask *live_xapi_task_new(uint32_t kind);
bool live_xapi_task_add(LiveTask *task, RecompLiveRequest request);
bool live_xapi_task_start(LiveTask *task, RecompLiveRequest request, uint32_t task_out);
void live_xapi_task_release(LiveTask *task);
void live_xapi_task_drop_requests(LiveTask *task);
void live_xapi_task_log(const LiveTask *task, const char *what, uint32_t result);
uint32_t live_xapi_task_finished(LiveTask *task);
uint32_t live_xapi_task_hresult(uint32_t hresult);
uint32_t live_xapi_task_poll(LiveTask *task);

/* --- stats and leaderboards (live_xapi_stats.c) --- */
uint32_t live_xapi_task_poll_stat_write(LiveTask *task);
void live_xapi_stat_write(void);
void live_xapi_stat_read(void);
void live_xapi_stat_read_results(void);
void live_xapi_stat_leader_enumerate(void);
void live_xapi_stat_leader_results(void);

#endif
