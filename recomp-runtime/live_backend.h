/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_LIVE_BACKEND_H
#define DOA2U_RECOMP_LIVE_BACKEND_H

/* The Xbox Live service the game's XOnline calls talk to (see docs/xbox-live.md).
   live_xapi.c translates the guest API to these calls; live_client.c implements
   them against the matchmaker; live_backend_local.c implements them in memory
   for tests. Every call returns at once. A long operation returns a request id
   that live_xapi.c polls once per XOnlineTaskContinue, as the game polls its
   task handles. All strings are UTF-8, all integers host order. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    RECOMP_LIVE_GAMERTAG_BYTES = 16,   /* XONLINE_GAMERTAG_SIZE, NUL included */
    RECOMP_LIVE_SESSION_SLOTS = 4,     /* public filled/open, private filled/open */
    RECOMP_LIVE_ATTRIBUTES_BYTES = 0x2a0, /* XOnlineMatchSearchParse output: search record 0x54..0x2f4 */
    RECOMP_LIVE_MAX_RESULTS = 25,
    RECOMP_LIVE_MAX_FRIENDS = 100,
    RECOMP_LIVE_MAX_MUTES = 250,
    /* The largest RANKINGS group is 62 entries (group 7: ids 0..59, -2, -1);
       a write carries the group minus -1, so 61. */
    RECOMP_LIVE_MAX_STAT_ATTRS = 64,
    RECOMP_LIVE_MAX_LEADER_ROWS = 100,
};

typedef uint32_t RecompLiveRequest; /* 0 is none */

typedef enum RecompLiveStatus {
    RECOMP_LIVE_PENDING = 0,
    RECOMP_LIVE_DONE = 1,
    RECOMP_LIVE_FAILED = -1, /* the request's hresult says why */
} RecompLiveStatus;

/* An XNADDR as the game sees it: the virtual address the matchmaker gave the
   player at logon stands in for both ina and inaOnline. */
typedef struct RecompLiveAddress {
    uint32_t virtual_ina; /* 10.x.y.z, network order, never loopback */
    uint16_t port;        /* the game's socket port, 1000 */
    uint8_t mac[6];       /* derived from the XUID; the game keys profile saves to it */
} RecompLiveAddress;

typedef struct RecompLiveUser {
    uint64_t xuid;
    char gamertag[RECOMP_LIVE_GAMERTAG_BYTES];
    RecompLiveAddress address;
    /* The local user only: the MAC 0.7.2 gave this account (from its Ed25519
       XUID), so profiles saved under it still load. All zero for none. */
    uint8_t former_mac[6];
} RecompLiveUser;

typedef struct RecompLiveSessionId {
    uint8_t kid[8];
    uint8_t key[16];
} RecompLiveSessionId;

typedef struct RecompLiveSession {
    RecompLiveSessionId id;
    RecompLiveUser host;
    uint32_t slots[RECOMP_LIVE_SESSION_SLOTS];
    uint32_t attributes_size;
    uint8_t attributes[RECOMP_LIVE_ATTRIBUTES_BYTES]; /* in XOnlineMatchSearchParse's format */
} RecompLiveSession;

enum { /* RecompLiveFriend.flags, the XONLINE_FRIENDSTATE_FLAG_* bits the game reads */
    RECOMP_LIVE_FRIEND_ONLINE = 0x00000001u,
    RECOMP_LIVE_FRIEND_PLAYING = 0x00000002u,
    RECOMP_LIVE_FRIEND_JOINABLE = 0x00000010u,
    RECOMP_LIVE_FRIEND_SPECTATING = 0x00010000u, /* port-only: online in DOA TV, no lobby slot */
    RECOMP_LIVE_FRIEND_SENT_INVITE = 0x04000000u,
    RECOMP_LIVE_FRIEND_RECEIVED_INVITE = 0x08000000u,
    RECOMP_LIVE_FRIEND_INVITE_ACCEPTED = 0x10000000u,
    RECOMP_LIVE_FRIEND_INVITE_REJECTED = 0x20000000u,
    RECOMP_LIVE_FRIEND_SENT_REQUEST = 0x40000000u,
    RECOMP_LIVE_FRIEND_RECEIVED_REQUEST = 0x80000000u,
};

typedef struct RecompLiveFriend {
    uint64_t xuid;
    char gamertag[RECOMP_LIVE_GAMERTAG_BYTES];
    uint32_t flags;
    uint32_t title_id;
    uint8_t session_kid[8]; /* the friend's session, zero when none */
} RecompLiveFriend;

typedef enum RecompLiveAnswer { RECOMP_LIVE_NO = 0, RECOMP_LIVE_YES = 1, RECOMP_LIVE_NEVER = 2 } RecompLiveAnswer;

enum { /* RecompLiveStat.type, matching XONLINE_STAT */
    RECOMP_LIVE_STAT_INT32 = 1u,
    RECOMP_LIVE_STAT_INT64 = 2u,
    RECOMP_LIVE_STAT_DOUBLE = 3u,
};

typedef struct RecompLiveStat {
    uint16_t id;
    uint8_t type; /* RECOMP_LIVE_STAT_* */
    int64_t value;
} RecompLiveStat;

typedef struct RecompLiveLeaderRow {
    uint64_t xuid;
    char gamertag[RECOMP_LIVE_GAMERTAG_BYTES];
    uint32_t rank;
    uint32_t stat_count;
    /* Stored stats, the score pseudo id -2 (0xfffe) among them: the game
       writes -2 as an ordinary write-record entry and reads it back by id,
       so it stays a stat here too. Rank (-1) and gamertag (-3) come from the
       row's own fields instead. */
    RecompLiveStat stats[RECOMP_LIVE_MAX_STAT_ATTRS];
} RecompLiveLeaderRow;

/* DOA TV: slotless public lobby spectating, on-demand msg10 fan-out, and waitlist holds. */
enum {
    RECOMP_LIVE_TV_MAX_PLAYERS = 8,
    RECOMP_LIVE_TV_MAX_SETTINGS = 64,
    RECOMP_LIVE_TV_MAX_PAYLOAD = 512,
    RECOMP_LIVE_TV_FLAG_IN_FIGHT = 0x01u,
    RECOMP_LIVE_TV_FLAG_RESERVED = 0x02u,
    RECOMP_LIVE_TV_STATUS_CLOSED = 0x02u,
    RECOMP_LIVE_TV_ACTION_LEAVE = 0u,
    RECOMP_LIVE_TV_ACTION_WATCH = 1u,
    RECOMP_LIVE_TV_ACTION_WAITLIST_JOIN = 2u,
    RECOMP_LIVE_TV_ACTION_WAITLIST_LEAVE = 3u,
    RECOMP_LIVE_TV_ACTION_WAITLIST_ACCEPT = 4u,
    RECOMP_LIVE_TV_STREAM_HEADER = 0u,
    RECOMP_LIVE_TV_STREAM_FRAME = 1u,
    RECOMP_LIVE_TV_STREAM_END = 2u,
    RECOMP_LIVE_TV_FRAME_FIRST = 0x01u,
    RECOMP_LIVE_TV_EVENT_VIEWERS = 1u,
    RECOMP_LIVE_TV_EVENT_CLOSED = 2u,
    RECOMP_LIVE_TV_EVENT_SLOT_OFFER = 3u,
    RECOMP_LIVE_TV_EVENT_OFFER_EXPIRED = 4u,
};

/* A lobby's fight as its host's game shows it, for the browser's match boxes. */
typedef struct RecompLiveTvScore {
    uint8_t timer;         /* round seconds left */
    uint8_t character[2];  /* each side's fighter */
    int16_t life[2];
    uint16_t max_life[2];
} RecompLiveTvScore;

typedef struct RecompLiveTvRow {
    RecompLiveSession session;
    uint8_t flags;
    uint8_t spectator_count;
    uint8_t spectator_max;
    char fighter0[RECOMP_LIVE_GAMERTAG_BYTES];
    char fighter1[RECOMP_LIVE_GAMERTAG_BYTES];
    bool has_score; /* a matchmaker without TV_SCORE sends none */
    RecompLiveTvScore score;
} RecompLiveTvRow;

typedef struct RecompLiveTvStatus {
    uint8_t kid[8];
    uint8_t spectator_count;
    uint8_t spectator_max;
    uint8_t waitlist_pos;
    uint8_t offer_seconds;
    uint8_t flags;
} RecompLiveTvStatus;

typedef struct RecompLiveTvPlayer {
    uint64_t xuid;
    uint32_t virtual_ina; /* network order */
    char gamertag[RECOMP_LIVE_GAMERTAG_BYTES];
    uint8_t flags;
} RecompLiveTvPlayer;

typedef struct RecompLiveTvState {
    uint8_t kid[8];
    uint8_t flags;
    uint8_t spectator_count;
    uint8_t waitlist_pos;
    uint8_t offer_seconds;
    uint8_t public_open; /* unreserved open public slots from matchmaker */
    uint64_t fighter0_xuid;
    uint64_t fighter1_xuid;
    uint16_t settings_size;
    uint8_t settings[RECOMP_LIVE_TV_MAX_SETTINGS];
    uint8_t player_count;
    RecompLiveTvPlayer players[RECOMP_LIVE_TV_MAX_PLAYERS];
} RecompLiveTvState;

typedef struct RecompLiveTvFrame {
    uint8_t kid[8];
    uint8_t stream_kind;
    uint8_t flags;
    uint16_t size;
    uint8_t data[RECOMP_LIVE_TV_MAX_PAYLOAD];
} RecompLiveTvFrame;

typedef struct RecompLiveTvNotify {
    uint8_t kid[8];
    uint8_t event;
    uint8_t value;
    uint8_t extra;
    uint64_t xuid;
} RecompLiveTvNotify;

/* Callback payloads are borrowed stack structs valid only until the callback
   returns; receivers must copy any data they retain. */
typedef struct RecompLiveTvCallbacks {
    void (*on_state)(const RecompLiveTvState *state, void *user);
    void (*on_frame)(const RecompLiveTvFrame *frame, void *user);
    void (*on_notify)(const RecompLiveTvNotify *notify, void *user);
    void *user;
} RecompLiveTvCallbacks;

typedef struct RecompLiveBackend RecompLiveBackend;

struct RecompLiveBackend {
    void *self;
    /* The signed-in player, filled once at startup from the netplay profile. */
    bool (*local_user)(void *self, RecompLiveUser *user);

    /* Logon: done once the matchmaker accepted the XUID and gave the virtual address. */
    RecompLiveRequest (*logon)(void *self);
    void (*logoff)(void *self);

    /* Sessions. Create fills the id; update and delete name it. */
    RecompLiveRequest (*session_create)(void *self, const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS],
        const uint8_t *attributes, uint32_t attributes_size);
    RecompLiveRequest (*session_update)(void *self, const uint8_t kid[8],
        const uint32_t slots[RECOMP_LIVE_SESSION_SLOTS], const uint8_t *attributes, uint32_t attributes_size);
    RecompLiveRequest (*session_delete)(void *self, const uint8_t kid[8]);
    /* The id of the session a finished create made. */
    bool (*session_id)(void *self, RecompLiveRequest request, RecompLiveSessionId *id);

    /* Search: Quick Match and OptiMatch; find: a session by id (invites, joins). */
    RecompLiveRequest (*search)(void *self, uint32_t procedure, const uint8_t *filters, uint32_t filters_size);
    RecompLiveRequest (*find)(void *self, const uint8_t kid[8]);
    uint32_t (*results)(void *self, RecompLiveRequest request, RecompLiveSession *out, uint32_t capacity);

    /* Ask the matchmaker to pair this player with another for punching or relay.
       live_transport.c calls it on the first datagram to an address it has no route for. */
    void (*connect)(void *self, uint32_t virtual_ina);

    /* Friends and presence. */
    RecompLiveRequest (*friends_enumerate)(void *self);
    uint32_t (*friends)(void *self, RecompLiveFriend *out, uint32_t capacity); /* the latest list */
    RecompLiveRequest (*friend_request)(void *self, uint64_t xuid);
    RecompLiveRequest (*friend_answer)(void *self, uint64_t xuid, RecompLiveAnswer answer);
    RecompLiveRequest (*friend_remove)(void *self, uint64_t xuid);
    RecompLiveRequest (*game_invite)(void *self, const uint8_t kid[8], const uint64_t *xuids, uint32_t count);
    RecompLiveRequest (*revoke_invite)(void *self, const uint8_t kid[8], const uint64_t *xuids, uint32_t count);
    RecompLiveRequest (*answer_invite)(void *self, uint64_t xuid, RecompLiveAnswer answer);
    /* The invite this player accepted from outside the game, false when none. */
    bool (*accepted_invite)(void *self, RecompLiveFriend *from);
    /* State: 1 idle, 0x13 in a session (XONLINE_NOTIFICATION state bits); kid zero when none. */
    void (*presence)(void *self, uint32_t state, const uint8_t kid[8]);

    /* Mutelist and feedback. */
    RecompLiveRequest (*mutelist)(void *self);
    uint32_t (*mutes)(void *self, uint64_t *out, uint32_t capacity);
    RecompLiveRequest (*feedback)(void *self, uint64_t xuid, uint32_t type);

    /* Stats and leaderboards (RANKINGS). */
    RecompLiveRequest (*stat_write)(void *self, uint32_t board, uint64_t xuid,
        const RecompLiveStat *stats, uint32_t count);
    RecompLiveRequest (*stat_read)(void *self, uint32_t board, const uint64_t *xuids, uint32_t count);
    uint32_t (*stat_results)(void *self, RecompLiveRequest request, RecompLiveLeaderRow *out, uint32_t capacity);
    RecompLiveRequest (*leader_enumerate)(void *self, uint32_t board, uint64_t pivot_xuid,
        uint32_t first_rank, uint32_t count);
    /* Total rows on the board, for the game's page count. */
    uint32_t (*leader_total)(void *self, RecompLiveRequest request);

    /* Polling. */
    RecompLiveStatus (*poll)(void *self, RecompLiveRequest request, uint32_t *hresult);
    void (*release)(void *self, RecompLiveRequest request);
    /* Once per frame: resend, time out, read pushed invites and presence. */
    void (*tick)(void *self, uint64_t now_ms);
    /* The XUIDs in the session kid names, as the game's own player table holds
       them, whenever they change; count 0 outside a session. The matchmaker
       takes a host's list as who may reach that session's members. Optional;
       last pre-TV field so older positional initialisers stay valid. */
    void (*members)(void *self, const uint8_t kid[8], const uint64_t *xuids, uint32_t count);
    /* DOA TV operations (optional, appended at the end to keep existing initialisers valid). */
    RecompLiveRequest (*tv_list)(void *self);
    uint32_t (*tv_rows)(void *self, RecompLiveRequest request, RecompLiveTvRow *out, uint32_t capacity);
    RecompLiveRequest (*tv_watch)(void *self, const uint8_t kid[8], uint8_t action);
    bool (*tv_status)(void *self, RecompLiveRequest request, RecompLiveTvStatus *out);
    void (*tv_lobby_state)(void *self, const RecompLiveTvState *state);
    void (*tv_publish)(void *self, const uint8_t kid[8], uint8_t stream_kind, const uint8_t *payload, uint16_t size);
    void (*tv_set_callbacks)(void *self, const RecompLiveTvCallbacks *callbacks);
    /* A host's scoreboard for its public lobby kid (optional). */
    void (*tv_score)(void *self, const uint8_t kid[8], const RecompLiveTvScore *score);
};

/* The backend live_xapi.c uses; NULL until recomp_live_backend_set. */
const RecompLiveBackend *recomp_live_backend(void);
void recomp_live_backend_set(const RecompLiveBackend *backend);

/* In memory, for tests and two runners in one process. */
const RecompLiveBackend *recomp_live_backend_local(void);
void recomp_live_backend_local_reset(void);

#ifdef __cplusplus
}
#endif

#endif
