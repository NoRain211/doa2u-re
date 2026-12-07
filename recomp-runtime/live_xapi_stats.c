/* SPDX-License-Identifier: GPL-3.0-or-later */
/* The guest's XOnlineStatWrite, XOnlineStatRead and leaderboard thunks, split
   from live_xapi.c (docs/xbox-live.md). They run on its task table. */
#include "live_xapi_internal.h"
#include "live_backend.h"
#include "kernel_abi.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* Guest layouts, from the retail call sites. */
enum {
    /* The record XOnlineStatWrite/XOnlineStatRead take: XUID at +0 (the user
       flag dword at +8 is skipped), board +0xc, stat count +0x10, stat array
       +0x14. The retail serializer xonline_stat_write_request 0x3a4d86 writes
       the header as context, xuid, board, count; xonline_stat_read_request
       0x3a4f60 reads the same. online_start_stat_read 0x2a36d0 passes query+8
       as the board, and ranking_read_records_build 0x299520 fills
       board/count/array from the query at +8/+0x18/+0x28. */
    LIVE_STAT_RECORD_BYTES = 0x18,
    LIVE_STAT_XUID = 0x00,
    LIVE_STAT_BOARD = 0x0c,
    LIVE_STAT_COUNT = 0x10,
    LIVE_STAT_ARRAY = 0x14,
    LIVE_STAT_ENTRY_BYTES = 0x10,
    LIVE_STAT_ID = 0x00,
    LIVE_STAT_TYPE = 0x04,  /* the library writes this as a dword */
    LIVE_STAT_VALUE = 0x08,

    /* One row of XOnlineStatLeaderEnumerateGetResults. The retail parser
       xonline_stat_leader_results_parse 0x3a46aa clears the dword at +8 (the
       struct's dwRank slot) and copies the wide gamertag to +0xc. The game
       reads the rank from pseudo stat -1 (ranking_results_apply 0x2b6740
       stores that entry's value as the row's rank), so +8 stays zero exactly
       as the library leaves it. */
    LIVE_LEADER_ROW_BYTES = 0x2c,
    LIVE_LEADER_ROW_XUID = 0x00,
    LIVE_LEADER_ROW_GAMERTAG = 0x0c,
    LIVE_LEADER_GAMERTAG_UNITS = 16,
};

/* The negative stat ids the retail library fills from the response instead of
   from stored stats (xonline_stat_leader_results_parse 0x3a46aa for
   leaderboard rows, xonline_stat_read_results_parse 0x3a441a for stat reads).
   The game's RANKINGS groups ask for them: group table 0x7bf8e0, types
   0x7bf900, boards 0x7bf940. The guest sees them as signed shorts. */
enum {
    LIVE_STAT_PSEUDO_BOARD = 0xfffc,    /* -4: the board id, from the response header */
    LIVE_STAT_PSEUDO_GAMERTAG = 0xfffd, /* -3: wide gamertag, copied to the text buffer */
    LIVE_STAT_PSEUDO_SCORE = 0xfffe,    /* -2: the row's 64-bit score */
    LIVE_STAT_PSEUDO_RANK = 0xffff,     /* -1: the row's rank */
};

/* XONLINE_STAT types; g_xonline_stat_type_sizes (0x1068608) sizes them 0/4/8/8/65. */
enum {
    LIVE_STAT_TYPE_INT32 = RECOMP_LIVE_STAT_INT32,
    LIVE_STAT_TYPE_INT64 = RECOMP_LIVE_STAT_INT64,
    LIVE_STAT_TYPE_DOUBLE = RECOMP_LIVE_STAT_DOUBLE,
    LIVE_STAT_TYPE_STRING = 4, /* wide string pointer in the guest entry */
};
static RecompLiveLeaderRow live_rows[RECOMP_LIVE_MAX_LEADER_ROWS];

/* A stat write is one request per record, while the console library packed
   every record of a call into one service request (xonline_stat_write_request
   0x3a4d86, service 0x388) and the game reads only that single task result
   (online_stat_task_update 0x29f610, which on failure moves g_online_write_state 0xf24ac8 to its
   error state and does not retry). Stopping at the first refused record would
   also cancel the resends of records the server has not acknowledged yet, which
   one console request never did, so poll every record and report the first
   refusal only after all of them have settled. The records the service
   accepted stay written. */
uint32_t live_xapi_task_poll_stat_write(LiveTask *task)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    bool pending = false;
    uint32_t failure = 0u;
    for (unsigned i = 0u; i < task->request_count; ++i) {
        uint32_t hresult = 0u;
        const RecompLiveStatus status = backend->poll(backend->self, task->requests[i], &hresult);
        if (status == RECOMP_LIVE_PENDING) {
            pending = true;
            continue;
        }
        if (status == RECOMP_LIVE_FAILED && failure == 0u) failure = live_xapi_task_hresult(hresult);
    }
    if (pending) return LIVE_TASK_RUNNING;
    task->complete = true;
    if (failure != 0u) {
        task->final = failure;
        live_xapi_task_drop_requests(task);
        live_xapi_task_log(task, "failed", task->final);
    } else {
        task->final = live_xapi_task_finished(task);
        live_xapi_task_log(task, "done", 0u);
    }
    return task->final;
}

static RecompLiveStat live_read_stat(uint32_t entry)
{
    RecompLiveStat stat;
    memset(&stat, 0, sizeof stat);
    uint8_t bytes[LIVE_STAT_ENTRY_BYTES];
    live_xapi_load(bytes, entry, sizeof bytes);
    memcpy(&stat.id, bytes + LIVE_STAT_ID, sizeof stat.id);
    uint32_t type = 0u;
    memcpy(&type, bytes + LIVE_STAT_TYPE, sizeof type);
    stat.type = (uint8_t)type;
    if (stat.type == LIVE_STAT_TYPE_INT32) {
        int32_t value = 0;
        memcpy(&value, bytes + LIVE_STAT_VALUE, sizeof value);
        stat.value = value;
    } else {
        memcpy(&stat.value, bytes + LIVE_STAT_VALUE, sizeof stat.value);
    }
    return stat;
}

/* XOnlineStatWrite returns an HRESULT and hands the library task to the fourth
   argument (retail xonline_stat_write_request 0x3a4d86 returns the allocation result and stores the
   task in *param_5); the game checks the return for < 0 and polls the
   out-pointer. */
void live_xapi_stat_write(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t count = kernel_arg(1), records = kernel_arg(2), task_out = kernel_arg(4);
    if (count == 0u || records == 0u || task_out == 0u || backend == NULL || backend->stat_write == NULL) {
        kernel_return(4u, LIVE_E_INVALIDARG);
        return;
    }
    /* One backend request per record: the matchmaker's STAT_WRITE packet names
       one board and one XUID, so records cannot share one. A call larger than a
       task holds (the game's own context holds 12) cannot be queued, and
       returning a task for it would upload a prefix and claim the rest
       succeeded. */
    if (count > LIVE_TASK_REQUESTS) {
        fprintf(stderr, "recomp live: stat write has %u records, over the %u record cap\n", (unsigned)count,
            (unsigned)LIVE_TASK_REQUESTS);
        kernel_return(4u, LIVE_E_FAIL);
        return;
    }
    LiveTask *task = live_xapi_task_new(LIVE_KIND_STAT_WRITE);
    if (task == NULL) {
        kernel_return(4u, LIVE_E_FAIL);
        return;
    }
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t record = records + i * LIVE_STAT_RECORD_BYTES;
        uint64_t xuid = 0u;
        live_xapi_load(&xuid, record + LIVE_STAT_XUID, sizeof xuid);
        const uint32_t board = live_xapi_u32(record + LIVE_STAT_BOARD);
        const uint32_t stat_count = live_xapi_u32(record + LIVE_STAT_COUNT);
        const uint32_t array = live_xapi_u32(record + LIVE_STAT_ARRAY);
        if (i == 0u) task->board = board;
        RecompLiveStat stats[RECOMP_LIVE_MAX_STAT_ATTRS];
        uint32_t wanted = stat_count;
        if (wanted > RECOMP_LIVE_MAX_STAT_ATTRS) {
            /* No RANKINGS group is this large (group 7 writes 61); a larger
               record would mean a changed group table, so say it instead of
               dropping the tail silently. */
            fprintf(stderr, "recomp live: stat write has %u stats, keeping %u\n", wanted,
                (unsigned)RECOMP_LIVE_MAX_STAT_ATTRS);
            wanted = RECOMP_LIVE_MAX_STAT_ATTRS;
        }
        uint32_t n = 0u;
        if (array != 0u)
            for (uint32_t k = 0u; k < wanted; ++k) {
                const RecompLiveStat stat = live_read_stat(array + k * LIVE_STAT_ENTRY_BYTES);
                /* -3 (gamertag) carries a guest wide-string pointer, not a
                   number the backend can keep. -1 (rank) is never sent: the
                   write record holds the group spec minus its last id. -2
                   (score) is a plain int64 and travels like any other stat. */
                if (stat.type == LIVE_STAT_TYPE_STRING) continue;
                stats[n++] = stat;
            }
        const RecompLiveRequest request = backend->stat_write(backend->self, board, xuid, stats, n);
        if (!live_xapi_task_add(task, request)) {
            /* Only a backend out of request slots gets here (live_client.c holds
               32), and the backend cannot be asked for its free slots first.
               Records before this one may already have sent their first packet;
               releasing them only stops their resends. Report the failure so
               the game retries. */
            live_xapi_task_log(task, "could not start", 0u);
            live_xapi_task_release(task);
            kernel_return(4u, LIVE_E_FAIL);
            return;
        }
    }
    live_xapi_set_u32(task_out, task->handle);
    live_xapi_task_log(task, "starts", 0u);
    kernel_return(4u, 0u);
}

/* XOnlineStatRead: same HRESULT contract (online_start_stat_read 0x2a36d0
   succeeds only on a zero return) and the same out-pointer task. */
void live_xapi_stat_read(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t count = kernel_arg(1), records = kernel_arg(2), task_out = kernel_arg(4);
    if (count == 0u || records == 0u || task_out == 0u || backend == NULL || backend->stat_read == NULL) {
        kernel_return(4u, LIVE_E_INVALIDARG);
        return;
    }
    LiveTask *task = live_xapi_task_new(LIVE_KIND_STAT_READ);
    if (task == NULL) {
        kernel_return(4u, LIVE_E_FAIL);
        return;
    }
    /* The library puts every record of the call in one request, each with its
       own board; the backend takes the xuids of one board per call. The
       RANKINGS friend page reads up to 100 records (ranking_read_query_start 0x29d9d0 with the
       friend count + 1), so batch them instead of one request per record. The
       logon profile read instead names six boards for the local player, which
       needs six requests, not one. */
    uint64_t batch[RECOMP_LIVE_MAX_FRIENDS];
    uint32_t batch_count = 0u, batch_board = 0u, batch_first = 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t record = records + i * LIVE_STAT_RECORD_BYTES;
        uint64_t xuid = 0u;
        live_xapi_load(&xuid, record + LIVE_STAT_XUID, sizeof xuid);
        const uint32_t board = live_xapi_u32(record + LIVE_STAT_BOARD);
        if (batch_count != 0u && (board != batch_board || batch_count >= RECOMP_LIVE_MAX_FRIENDS)) {
            if (!live_xapi_task_add(task, backend->stat_read(backend->self, batch_board, batch, batch_count))) {
                live_xapi_task_log(task, "could not start", 0u);
                live_xapi_task_release(task);
                kernel_return(4u, LIVE_E_FAIL);
                return;
            }
            task->record_first[task->request_count - 1u] = batch_first;
            task->record_span[task->request_count - 1u] = batch_count;
            batch_count = 0u;
        }
        if (batch_count == 0u) {
            batch_board = board;
            batch_first = i;
        }
        if (i == 0u) task->board = board;
        batch[batch_count++] = xuid;
    }
    if (batch_count != 0u) {
        if (!live_xapi_task_add(task, backend->stat_read(backend->self, batch_board, batch, batch_count))) {
            live_xapi_task_log(task, "could not start", 0u);
            live_xapi_task_release(task);
            kernel_return(4u, LIVE_E_FAIL);
            return;
        }
        task->record_first[task->request_count - 1u] = batch_first;
        task->record_span[task->request_count - 1u] = batch_count;
    }
    live_xapi_set_u32(task_out, task->handle);
    live_xapi_task_log(task, "starts", 0u);
    kernel_return(4u, 0u);
}

static void live_wide_tag(const char *text, uint16_t *out, unsigned units)
{
    unsigned length = 0u;
    for (; text[length] != '\0' && length + 1u < units; ++length) {
        const unsigned char c = (unsigned char)text[length];
        out[length] = c < 0x80u ? c : '?';
    }
    out[length] = 0u;
}

/* The caller's text buffer, where the library puts the wide gamertags the -3
   entries point at. It holds XONLINE_GAMERTAG_SIZE units per row. */
typedef struct LiveStatText {
    uint32_t buffer;
    uint32_t size;
    uint32_t offset;
    uint32_t row;     /* this row's gamertag, 0 until written */
    bool row_written;
} LiveStatText;

static void live_stat_text_begin(LiveStatText *text, uint32_t buffer, uint32_t size)
{
    text->buffer = buffer;
    text->size = size;
    text->offset = 0u;
    text->row = 0u;
    text->row_written = false;
}

static void live_stat_text_row(LiveStatText *text, const char *tag)
{
    if (text->row_written) return;
    text->row_written = true;
    text->row = 0u;
    const uint32_t bytes = LIVE_LEADER_GAMERTAG_UNITS * 2u;
    if (text->buffer == 0u || text->offset > text->size || text->size - text->offset < bytes) return;
    /* Zeroed: all of it goes to guest memory, past the tag's end too. */
    uint16_t wide[LIVE_LEADER_GAMERTAG_UNITS] = {0};
    live_wide_tag(tag, wide, LIVE_LEADER_GAMERTAG_UNITS);
    live_xapi_store(text->buffer + text->offset, wide, sizeof wide);
    text->row = text->buffer + text->offset;
    text->offset += bytes;
}

/* Writes one requested stat entry the way the retail parser does: the type as
   a dword at +4 (the game pre-fills the type from the board's group and zeroes
   +8..+0xf), an int32 in the low dword at +8, an int64/double at +8, or a
   wide-string pointer at +8. */
static void live_store_stat_value(uint32_t entry, uint8_t type, int64_t value,
    uint32_t string_pointer)
{
    uint8_t bytes[LIVE_STAT_ENTRY_BYTES];
    uint32_t type_word = type;
    live_xapi_load(bytes, entry, sizeof bytes);
    memcpy(bytes + LIVE_STAT_TYPE, &type_word, sizeof type_word);
    memset(bytes + LIVE_STAT_VALUE, 0, 8u);
    switch (type) {
    case LIVE_STAT_TYPE_INT32: {
        const int32_t narrow = (int32_t)value;
        memcpy(bytes + LIVE_STAT_VALUE, &narrow, sizeof narrow);
        break;
    }
    case LIVE_STAT_TYPE_STRING:
        memcpy(bytes + LIVE_STAT_VALUE, &string_pointer, sizeof string_pointer);
        break;
    default:
        memcpy(bytes + LIVE_STAT_VALUE, &value, sizeof value);
        break;
    }
    live_xapi_store(entry, bytes, sizeof bytes);
}

/* Fills one entry the record asked for: a stored stat by id, or one of the
   pseudo ids the library derives from the row and board. */
static void live_fill_stat_entry(uint32_t entry, uint16_t id, const RecompLiveLeaderRow *row,
    uint32_t board, LiveStatText *text)
{
    /* The library writes the id it was asked for (the service echoes it). */
    live_xapi_store(entry + LIVE_STAT_ID, &id, sizeof id);
    switch (id) {
    case LIVE_STAT_PSEUDO_RANK:
        live_store_stat_value(entry, LIVE_STAT_TYPE_INT32, (int64_t)(int32_t)row->rank, 0u);
        return;
    case LIVE_STAT_PSEUDO_SCORE: {
        int64_t score = 0;
        for (uint32_t i = 0u; i < row->stat_count; ++i)
            if (row->stats[i].id == id) {
                score = row->stats[i].value;
                break;
            }
        live_store_stat_value(entry, LIVE_STAT_TYPE_INT64, score, 0u);
        return;
    }
    case LIVE_STAT_PSEUDO_GAMERTAG:
        live_stat_text_row(text, row->gamertag);
        live_store_stat_value(entry, LIVE_STAT_TYPE_STRING, 0, text->row);
        return;
    case LIVE_STAT_PSEUDO_BOARD:
        live_store_stat_value(entry, LIVE_STAT_TYPE_INT32, (int64_t)(int32_t)board, 0u);
        return;
    default:
        break;
    }
    for (uint32_t i = 0u; i < row->stat_count; ++i) {
        if (row->stats[i].id != id) continue;
        const uint8_t type = row->stats[i].type;
        /* Only the library's three numeric types reach a guest entry: a string
           row would otherwise become a NULL (or foreign) pointer. */
        if (type < LIVE_STAT_TYPE_INT32 || type > LIVE_STAT_TYPE_DOUBLE)
            live_store_stat_value(entry, 0u, 0, 0u);
        else
            live_store_stat_value(entry, type, row->stats[i].value, 0u);
        return;
    }
    /* A stat the row has no value for: type 0, as the retail service sent it, and
       the game reads that as no data (ranking_row_to_profile_counters 0x29b590
       takes a type-0 first entry for a player with no record). The record was
       pre-filled with the group's type by ranking_stat_entries_init 0x294510
       before the read, so leaving the entry alone would make an absent stat a
       real zero. */
    live_store_stat_value(entry, 0u, 0, 0u);
}

/* Fills the entries a stat-read record requested (the record's own id list,
   filled by the game from the same RANKINGS group spec). */
static void live_fill_stat_result(uint32_t record, const RecompLiveLeaderRow *row,
    LiveStatText *text)
{
    const uint32_t array = live_xapi_u32(record + LIVE_STAT_ARRAY);
    const uint32_t count = live_xapi_u32(record + LIVE_STAT_COUNT);
    const uint32_t board = live_xapi_u32(record + LIVE_STAT_BOARD);
    if (array == 0u) return;
    text->row = 0u;
    text->row_written = false;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t entry = array + i * LIVE_STAT_ENTRY_BYTES;
        live_fill_stat_entry(entry, live_xapi_u16(entry + LIVE_STAT_ID), row, board, text);
    }
}

void live_xapi_stat_read_results(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    LiveTask *task = live_xapi_task_find(kernel_arg(1));
    /* (task, count, records, text size, text buffer): the game passes the same
       count and array it gave XOnlineStatRead, and the text buffer it
       allocated for the wide gamertags (query+0xc, count * 32 bytes). */
    const uint32_t count = kernel_arg(2), records = kernel_arg(3);
    const uint32_t text_size = kernel_arg(4), text_buffer = kernel_arg(5);
    if (task == NULL || task->kind != LIVE_KIND_STAT_READ || backend == NULL || backend->stat_results == NULL) {
        kernel_return(5u, LIVE_E_INVALIDARG);
        return;
    }
    if (!task->complete) live_xapi_task_poll(task);
    if (!task->complete) {
        kernel_return(5u, LIVE_TASK_RUNNING);
        return;
    }
    if ((int32_t)task->final < 0) {
        kernel_return(5u, task->final);
        return;
    }
    LiveStatText text;
    live_stat_text_begin(&text, text_buffer, text_size);
    for (unsigned r = 0u; r < task->request_count; ++r) {
        uint32_t rows = backend->stat_results(backend->self, task->requests[r], live_rows,
            RECOMP_LIVE_MAX_LEADER_ROWS);
        if (rows > RECOMP_LIVE_MAX_LEADER_ROWS) rows = RECOMP_LIVE_MAX_LEADER_ROWS;
        if (rows == 0u) continue;
        /* Only this request's own records: the profile read names the same
           player on six boards, and a reply for one board must not land in
           the others (its score would become the player's grade points). */
        const uint32_t first = task->record_first[r];
        const uint32_t last = first + task->record_span[r];
        for (uint32_t i = first; i < last && i < count && records != 0u; ++i) {
            const uint32_t record = records + i * LIVE_STAT_RECORD_BYTES;
            uint64_t xuid = 0u;
            live_xapi_load(&xuid, record + LIVE_STAT_XUID, sizeof xuid);
            for (uint32_t k = 0u; k < rows; ++k) {
                if (live_rows[k].xuid != xuid) continue;
                live_fill_stat_result(record, &live_rows[k], &text);
                break;
            }
        }
    }
    kernel_return(5u, 0u);
}

/* XOnlineStatLeaderEnumerate (retail xonline_stat_leader_enumerate_request
   0x3a50ba, RET 32 = 8 args):
   (pivot XUID pointer or NULL, rank pivot, row capacity, board, stat count,
   stat ids, allocator selector, task). online_start_stat_leaderboard_enumerate
   0x2a3620 pushes the last two first (0 and &g_online_stat_task 0xf21cec) and fills the first
   six around the ranking_group_stat_ids 0x294500 lookup, so the task really is
   argument 8 and the selector is a constant 0. The return is the HRESULT; the
   game only starts on zero. */
void live_xapi_stat_leader_enumerate(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    const uint32_t task_out = kernel_arg(8), pivot_pointer = kernel_arg(1);
    if (task_out == 0u || backend == NULL || backend->leader_enumerate == NULL) {
        kernel_return(8u, LIVE_E_INVALIDARG);
        return;
    }
    uint64_t pivot = 0u;
    if (pivot_pointer != 0u) live_xapi_load(&pivot, pivot_pointer, sizeof pivot);
    const uint32_t first_rank = kernel_arg(2);
    LiveTask *task = live_xapi_task_new(LIVE_KIND_LEADER);
    if (task == NULL) {
        kernel_return(8u, LIVE_E_FAIL);
        return;
    }
    task->board = kernel_arg(4);
    task->capacity = kernel_arg(3);
    task->stat_count = kernel_arg(5);
    task->stat_ids = kernel_arg(6);
    if (!live_xapi_task_start(task,
            backend->leader_enumerate(backend->self, task->board, pivot, first_rank, task->capacity), task_out)) {
        kernel_return(8u, LIVE_E_FAIL);
        return;
    }
    kernel_return(8u, 0u);
}

/* XOnlineStatLeaderEnumerateGetResults (retail xonline_stat_leader_results_parse
   0x3a46aa, RET 36 = 9
   args): (task, row capacity, rows, stat entry capacity, stat entries, board
   out, row count out, text size, text buffer). A row is 0x2c bytes; its stat
   entries are row-major with the enumerate's stat count as the stride.

   The guest sizes both buffers from its own group spec: the entries from
   g_ranking_stat_count 0xf1c944 (62 for group 7) times the row capacity, and
   the text buffer as row capacity * 32 bytes (one wide gamertag per row).
   This writes at most stat_count entries per row, never past stat_capacity,
   and one 16-unit tag per row, never past text_size, so a 62-entry group
   stays inside what the game allocated. */
static void live_write_leader_rows(uint32_t row_array, uint32_t row_capacity, uint32_t stat_array,
    uint32_t stat_capacity, uint32_t stat_count, uint32_t stat_ids, uint32_t board,
    LiveStatText *text, const RecompLiveLeaderRow *rows, uint32_t count)
{
    for (uint32_t i = 0u; i < count && i < row_capacity; ++i) {
        uint8_t row[LIVE_LEADER_ROW_BYTES];
        memset(row, 0, sizeof row);
        memcpy(row + LIVE_LEADER_ROW_XUID, &rows[i].xuid, sizeof rows[i].xuid);
        /* +8 is the struct's dwRank slot; the retail parser clears it and the
           game reads the rank from the pseudo -1 entry instead. */
        /* Zeroed: all of it goes to guest memory, past the tag's end too. */
        uint16_t tag[LIVE_LEADER_GAMERTAG_UNITS] = {0};
        live_wide_tag(rows[i].gamertag, tag, LIVE_LEADER_GAMERTAG_UNITS);
        memcpy(row + LIVE_LEADER_ROW_GAMERTAG, tag, sizeof tag);
        live_xapi_store(row_array + i * LIVE_LEADER_ROW_BYTES, row, sizeof row);
        text->row = 0u;
        text->row_written = false;
        if (stat_array == 0u || stat_ids == 0u) continue;
        for (uint32_t j = 0u; j < stat_count; ++j) {
            const uint32_t index = i * stat_count + j;
            if (index >= stat_capacity) break;
            const uint16_t id = live_xapi_u16(stat_ids + j * 2u);
            live_fill_stat_entry(stat_array + index * LIVE_STAT_ENTRY_BYTES, id, &rows[i], board, text);
        }
    }
}

void live_xapi_stat_leader_results(void)
{
    const RecompLiveBackend *backend = live_xapi_backend();
    LiveTask *task = live_xapi_task_find(kernel_arg(1));
    if (task == NULL || task->kind != LIVE_KIND_LEADER || backend == NULL || backend->stat_results == NULL) {
        kernel_return(9u, LIVE_E_INVALIDARG);
        return;
    }
    if (!task->complete) live_xapi_task_poll(task);
    if (!task->complete) {
        kernel_return(9u, LIVE_TASK_RUNNING);
        return;
    }
    if ((int32_t)task->final < 0) {
        kernel_return(9u, task->final);
        return;
    }
    const uint32_t capacity = kernel_arg(2);
    uint32_t count = 0u;
    if (task->request_count != 0u) {
        const uint32_t available = capacity < RECOMP_LIVE_MAX_LEADER_ROWS ? capacity : RECOMP_LIVE_MAX_LEADER_ROWS;
        count = backend->stat_results(backend->self, task->requests[0], live_rows, available);
        if (count > available) count = available;
        LiveStatText text;
        live_stat_text_begin(&text, kernel_arg(9), kernel_arg(8));
        live_write_leader_rows(kernel_arg(3), capacity, kernel_arg(5), kernel_arg(4),
            task->stat_count, task->stat_ids, task->board, &text, live_rows, count);
    }
    live_xapi_set_u32(kernel_arg(6), task->board);
    live_xapi_set_u32(kernel_arg(7), count);
    kernel_return(9u, 0u);
}
