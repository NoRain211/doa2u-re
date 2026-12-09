# Netcode Audit: Code Quality and Performance

Tracking document for the online and rollback netcode audit conducted at commit
`203f071f`. Items are split into hot-path optimizations (Part A) and code
quality / correctness defects (Part B), ordered by expected impact.

## Baseline Measurements

Verified on a clean build before any audit changes:

- **C/C++ unit tests (`ctest -C Debug`)**: 88/88 passed (netcode tests
  0.04-0.07 s each, except `recomp-runtime-live-transport` at 2.48 s due to
  real-socket sleeps).
- **Python tests (`python -m unittest discover -s tools`)**: all passed
  (`test_matchmaker.py`: 101 tests in 2.264 s, 1 skipped).
- **Public export check (`python tools/public_export.py verify --require-public-tree`)**:
  passed.
- **600-frame lag-4 loopback fight baseline** (3 runs, attract demo fight,
  swap 2800..3400, muted audio):

| Run | Rollbacks | Load total (per load) | Rerun total (2,376 frames) | Save total (2,379 saves) | Wall |
|---|---:|---:|---:|---:|---:|
| 1 | 594 | 161 ms (0.271 ms) | 2,572 ms (1.082 ms/f) | 459 ms (0.193 ms) | 10.0 s |
| 2 | 594 | 133 ms (0.224 ms) | 2,269 ms (0.955 ms/f) | 433 ms (0.182 ms) | 10.0 s |
| 3 | 594 | 173 ms (0.291 ms) | 2,641 ms (1.112 ms/f) | 491 ms (0.206 ms) | 10.0 s |
| **Median** | **594** | **161 ms (0.271 ms)** | **2,572 ms (1.082 ms/f)** | **459 ms (0.193 ms)** | **10.0 s** |

Host snapshot work (saves + loads = 620 ms) accounts for **19.4%** of total
rollback CPU time (620 / 3,192 ms). Component figures below were measured with
`-O2` microbenchmarks compiled against the real `recomp-runtime/*.c` sources
and `tools/matchmaker.py` (3 runs each).

---

## Top 5 Changes to Make First

1. [x] **A1 + A2** — Skip `recomp_rollback_ring_save()` on confirmed check
   frames and hash the 32 kept fight pages directly (eliminates 2.2-3.9 ms
   30-frame spikes, speeds up desync hashing 19-95x, and removes the 64/64
   `RECOMP_SNAPSHOT_HASH_RANGES` cliff in B6).
2. [x] **A3** — Pack only active slots in `dsound_buffers`, `d3d8`,
   `file_positions`, `threads`, `allocations`, and `d3d8_resources` (cuts
   per-save/load host copies from ~712 KB to ~40 KB, shortens `dsound`
   audio-lock stalls ~10x; ring block allocation sizes stay unchanged).
3. [x] **B1 + B2 + B3** — Call `backend->logoff()` on Live sign-off, allow
   `GUEST_QOS` (kind 3) on relay in `tools/matchmaker.py`, and unify
   `virtual_ina` byte order across the 5 Live files.
4. [x] **A5 + A8 + A9** — Move `Matchmaker.save()` off the UDP event loop,
   cache per-account HMAC cookies on relay, and reverse-iterate `live_search`
   (removes 69 ms relay freezes, cuts relay CPU ~55%, speeds up search 72x).
5. [x] **A6 + B4** — Reuse the 64 MB rollback ring across rematches and split
   `RollbackRun` into `Config` / `SessionState` (removes the frame-10 rematch
   allocation hitch and fixes leaked `loadMs`/`replayMs`/`saveMs` timers and
   stale `rollback.player`).

---

## Part A: Performance Optimizations

### [x] A1. Confirmed desync-check frames trigger a full 30-frame catch-up RAM save
- **Location**: `recomp-runtime/netplay_session.cpp:732-741`,
  `recomp-runtime/netplay_session.cpp:712-726`
- **Hot path**: Per check (every 30 frames / 0.5 s) & per save
- **Current cost**: `saveFrame()` forces `recomp_rollback_ring_save(s.frame)`
  whenever `isCheckFrame(s.frame)` is true, even when `s.frame < s.remote_count`
  (a confirmed frame that can never be rewound to). When frames 1..29 skipped
  saving, frame 30 accumulates ~2,700 dirty pages: **2.19-3.86 ms** for the RAM
  save alone (+ ~0.05 ms for 16 host modules) solely so `hashCheckFrame()` can
  read `ring_ram.shadow`.
- **Proposed change**: On confirmed check frames (`s.frame < s.remote_count`),
  skip `recomp_rollback_ring_save()` and hash the 32 kept pages directly from
  live guest RAM (`ram_live`). Keep saving only when unconfirmed
  (`s.frame >= s.remote_count`).
- **Expected savings**: Eliminates a **2.2-3.9 ms spike every 30 frames**
  (reduces confirmed check-frame cost to **~0.008 ms** when paired with A2).
- **Risk**: Zero determinism risk (hashing `ram_live` at the same swap boundary
  before the frame runs produces the bit-identical hash).
- **Verdict**: `MEASURED` (30-frame dirty batch save: 2.19, 3.04, 3.86 ms).

### [x] A2. Desync hashing scans 16,384 pages x 64 ignored ranges linearly instead of hashing only the 32 kept pages
- **Location**: `recomp-runtime/guest_snapshot.c:211-292`,
  `recomp-runtime/live_fight_rules.c:41-129`
- **Hot path**: Per check (every 30 frames) & first check at frame 30
- **Current cost**: `recomp_live_hash_ignored` ignores 63.87 MB and keeps only
  **32 pages** (`0x863..0x87f`, `0x8a3`, `0x8a5..0x8a6`) by emitting 64 ignored
  spans. `rehash_page()` linearly walks all 64 ranges per page — all 14,169
  pages above `0x8a612c` check 63 earlier ranges before hitting the tail
  catch-all. Measured: **680-801 us** on first check, **142-151 us** on
  incremental checks (plus 128 KB `page_hashes` + 2 KB `hash_stale` + per-page
  stale-bit writes on every save/load).
- **Proposed change**: Hash only the 4 `kept[]` spans (32 pages, 113.5 KB)
  directly against `own[]` (already sorted), or add a
  `recomp_snapshots_hash_kept()` / binary-search + whole-page skip in
  `rehash_all`/`rehash_stale`.
- **Expected savings**: First pass **680-801 us -> 7.7-8.2 us (~95x faster)**;
  every 30-frame check **142-151 us -> 8.0 us (~19x faster)**; drops 130 KB of
  hash cache and all `hash_stale()` writes on every save/load.
- **Risk**: Zero determinism risk — verified bit-identical `uint64_t` output
  (`match=1`) because wholly ignored pages contribute `0` to the additive sum.
- **Verdict**: `MEASURED` (3 runs, bit-identical verified).

### [x] A3. Six fixed-size host modules copy 691.8 KB blindly on every save and every rewind
- **Location**: `recomp-runtime/synctest_modules.c:221-245`,
  `recomp-runtime/dsound_buffer_adapter.c:49,92-104`,
  `recomp-runtime/d3d8_adapter.c:78,155-199`,
  `recomp-runtime/kernel_memory.c:16,634-653`,
  `recomp-runtime/kernel_file.c:31,224-305`,
  `recomp-runtime/kernel_thread.c:18,1099-1121`,
  `recomp-runtime/d3d8_resource_adapter.c:13,43-67`
- **Hot path**: Per save & per rewind (2,379 saves + 594 loads per 600-frame
  lag-4 fight)
- **Current cost**: Exact module sizes copied every save and every load (out of
  711.7 KB fixed host state, excluding dynamic fiber stacks):
  - `dsound_buffers`: **280,576 B** (256 x 1,096 B), copied under exclusive
    `recomp_dsound_output_lock()` (stalling the audio pump thread) even though
    ~10-30 slots are live and 2D voices leave the ~720 B `RecompHrtfVoice`
    unused.
  - `d3d8`: **173,324 B**, of which **160 KB** is four `VISIBILITY_TESTS =
    16,384` arrays; `visibility_capture_pending()` also scans all 16,384
    entries on every visible save even when `save_waits_for_visibility == false`.
  - `allocations`: **98,304 B** (4,096 x 24 B), rarely modified during a fight.
  - `file_positions`: **73,732 B** (256 x 288 B, 90% `directory_pattern[260]`),
    calling `memset(out, 0, 73732)` on every save plus an O(256^2) restore loop.
  - `threads`: **49,696 B** (32 x 1,528 B + events/timers) when ~3-6 threads
    exist.
  - `d3d8_resources`: **32,812 B**, calling `memset(out, 0, 32812)` immediately
    before `memcpy(out->owned, owned, 32768)` (64 KB written per save).
  - Warm-L3 copy alone measures **16.7 us/save + 16.7 us/load**; cold-cache
    after a game frame + audio lock contention + 6.2 MB ring footprint across 9
    slots is **~40-70 us/save** (~20-35% of the 193 us save).
- **Proposed change**: Apply the active-slot / high-water / generation-counter
  pattern already used for fiber stacks: pack only live `buffers[i].root != 0`
  (omitting `hrtf` for 2D voices), track `visibility_high_water` +
  `visibility_pending_count` in `d3d8`, copy only live `threads`/`file_positions`
  slots, drop redundant `memset` in `d3d8_resources`, and skip copying
  `allocations` when its mutation counter is unchanged.
- **Expected savings**: Shrinks per-save/load host copy from **~712 KB ->
  ~35-50 KB (>90% less memory traffic)**; saves **~30-55 us/save** and
  **~30-55 us/load** (~100-160 ms per 600-frame lag-4 fight) and cuts audio
  lock hold time by ~10x.
- **Risk**: Low; must zero newly vacated slots on restore (as `fiber_adapter.c`
  does) and preserve SyncTest equality semantics. Bit-exactness preserved.
- **Verdict**: `MEASURED` (struct sizes & warm copy cost measured; cold-cache
  fight impact estimated from memory bandwidth).

### [x] A4. Non-Windows snapshot save compares all 64 MB every save (`memcmp` over 16,384 pages)
- **Status**: Done. Fused `save()`/`load()` loops with post-write `retrack()` plus Linux 6.7+ `UFFD_FEATURE_WP_ASYNC` + `PAGEMAP_SCAN` kernel dirty tracking (measured on Linux kernel 7.0.0: 64 MB / 260-dirty-page saves dropped from ~5.5-6 ms to ~0.15 ms warm; automatic fallback to page compare on older kernels and non-Linux/non-Windows platforms).
- **Location**: `recomp-runtime/guest_snapshot.c:45-75`,
  `recomp-runtime/guest_snapshot.c:131-185`
- **Hot path**: Per save & per rewind (Linux / macOS, plus minor Windows gain)
- **Current cost**:
  - **Non-Windows (`write_watch == false`)**: `collect_dirty()` `memcmp`s all
    16,384 pages (128 MB read) on every save and load: **5.48-6.00 ms/save**.
  - **Windows (`write_watch == true`)**: `collect_dirty()` +
    `recomp_snapshots_save()` touch every dirty page twice (`memcmp`, then
    `shadow->record` + `ram->shadow`). In `recomp_snapshots_load()` (line 157),
    `collect_dirty()` can call `reset_tracking()` (line 73) right before `load`
    writes restored pages back into `s->ram`, re-dirtying them in WriteWatch;
    it also `memcmp`s pages that an undone record is about to overwrite.
- **Proposed change**: Use `userfaultfd` write-protect (`UFFDIO_WRITEPROTECT`)
  on Linux or POSIX `mprotect(PROT_READ)` + SIGSEGV dirty bitmap on POSIX. On
  all platforms, fuse `memcmp` + copy in `save()` and check the `restored`
  bitmap before `memcmp` in `load()` (never calling `ResetWriteWatch` before
  `load()`'s writes).
- **Expected savings**: Linux/macOS save **~5.7 ms -> ~0.25 ms (~22x faster)**;
  Windows fused copy saves **~4 us/save** (measured: `30.5 -> 26.5 us` on 260
  pages) plus avoids spurious WriteWatch faults after `load()`.
- **Risk**: `mprotect`/SIGSEGV requires care if host threads write guest RAM
  directly (`host_reads_restorable` guards fight reads); `userfaultfd` WP
  handles cross-thread writes on Linux >= 5.7. Zero determinism impact.
- **Verdict**: `MEASURED` (non-Windows 5.48-6.00 ms; Windows fusion 30.5 ->
  26.5 us).

### [x] A5. Matchmaker blocks the UDP event loop for ~69 ms on disk `json.dump` + double `fsync` every 30 s
- **Location**: `tools/matchmaker.py:506`, `tools/matchmaker.py:1539-1575`
- **Hot path**: Matchmaker per packet (triggers every 30 s inside
  `asyncio.DatagramProtocol.datagram_received`)
- **Current cost**: `handle()` calls `maybe_save()` -> `save()` synchronously
  on the event-loop thread, serializing every account + stat row with
  `json.dump()` and running `os.fsync(file)` + `os.replace()` + `os.fsync(dir)`.
  Measured on local NVMe with 4,096 accounts + 4,096 stat rows: **69.0 ms mean
  (63.1-73.3 ms)** — freezing all relayed fights for 4+ frames every 30 s.
- **Proposed change**: Move `maybe_save()` to a periodic background coroutine
  that snapshots `document()` in memory and runs `json.dump` + `fsync` +
  `os.replace` via `asyncio.to_thread()`.
- **Expected savings**: Reduces event-loop stall from **~69 ms -> ~3-5 ms**
  (dict snapshot only).
- **Risk**: Low; serialize saves with an `asyncio.Lock` so shutdown waits for
  any in-flight write.
- **Verdict**: `MEASURED` (3 runs at 4,096 accounts/stats: 63.1, 70.6, 73.3 ms).

### [x] A6. Rollback ring frees and re-allocates 64 MB shadow RAM on every new fight / rematch
- **Location**: `recomp-runtime/synctest.c:331-353`,
  `recomp-runtime/netplay_session.cpp:573`
- **Hot path**: Per match start / first unconfirmed frame (frame 10)
- **Current cost**: `recomp_rollback_ring_init()` frees all 9 module snapshots
  (~6.2 MB) and `ring_ram` (**64 MB** shadow + watch arrays + record buffers),
  then re-`calloc`s the 9 snapshots, and frame 10's first
  `recomp_rollback_ring_save()` `malloc`s a fresh 64 MB shadow and `memcpy`s
  64 MB — forcing 16,384 OS zero-page soft faults + 64 MB copy right at the
  lockstep-to-rollback transition (**~12-20 ms** one-frame hitch).
- **Proposed change**: Reuse `ring` and `ring_ram` across matches when `frames`
  and `ram_size` match (reset `depth`/`newest`/`record->count`, copy live RAM
  into existing shadow, `ResetWriteWatch`).
- **Expected savings**: Eliminates 64 MB VirtualFree/VirtualAlloc + 16,384 soft
  page faults (**~8-15 ms saved** at frame 10 of every rematch).
- **Risk**: Zero determinism risk (same initial shadow contents).
- **Verdict**: `ESTIMATED` (16,384 soft page faults at ~0.5-1 us/page = 8-16 ms
  plus ~4-6 ms `memcpy`).

### [x] A7. `live_transport.c`: redundant `pump()` per popped packet & 310 KB `replay_frame` scan on every rerun `recvfrom`
- **Location**: `recomp-runtime/live_transport.c:1319-1339`,
  `recomp-runtime/live_transport.c:1347,1388,1442`
- **Hot path**: Per packet & per hidden rerun frame
- **Current cost**:
  - `rollback_receive()` (line 1388) and `guest_receive()` (line 1347) call
    `recomp_live_transport_pump(netplay_now_ms())` on every iteration of
    `while (netplay_receive_from(...) >= 0)`. Draining N queued packets does
    N+1 non-blocking `recvfrom` syscalls, N+1 clock queries, and N+1 peer/QoS
    sweeps.
  - During every hidden rerun frame, `replay_frame()` (line 1326) linearly
    walks all 256 entries of `live.log` (stride 1,212 B = **310 KB**, touching
    256 cache lines) even when zero datagrams were logged (`log_head == 0`).
    `clear_log()` also `memset`s all 310 KB on session begin/end.
- **Proposed change**: Only call `recomp_live_transport_pump()` when the queue
  is empty (or once before draining). Bound `replay_frame()` by `live.log_head`
  (returning immediately when `0`) and store frame/used metadata separately
  from the 1,200-byte payloads.
- **Expected savings**: Cuts 2-4 redundant `recvfrom` syscalls per burst +
  eliminates up to **256 L2/L3 cache misses (~5-15 us)** per `recvfrom` in
  every hidden rerun frame.
- **Risk**: Zero determinism risk.
- **Verdict**: `ESTIMATED` (256 x 1,212 B = 310 KB > L1d/L2; ~20-50 ns/miss x
  256 = 5-13 us per hidden `recvfrom`).

### [x] A8. Matchmaker `live_relay` recomputes HMAC-SHA256 + `inet_aton` on every relayed packet
- **Location**: `tools/matchmaker.py:514-527`, `tools/matchmaker.py:573`,
  `tools/matchmaker.py:617-642`
- **Hot path**: Matchmaker per packet (120+ packets/sec per relayed fight)
- **Current cost**: Measured `live_relay()` at **7.01 us/pkt**; `check_cookie()`
  alone takes **3.96 us/pkt (56%)** because it packs `socket.inet_aton()` and
  computes up to 2 HMAC-SHA256 digests per datagram. `live_relay` also
  allocates `frozenset((me.xuid, other.xuid))` and rebuilds `header(RELAY)` per
  packet; `live()` rebuilds a 15-entry `checks` dict every packet.
- **Proposed change**: Cache `(epoch, cookie_bytes)` on `Account` (invalidated
  when `epoch` or `sender` changes), hoist `checks` and `RELAY_HEAD` to module
  constants, and key `live_pairs` by sorted 2-tuple `(a, b)`.
- **Expected savings**: Cuts `live_relay` CPU by **~55%** (**~7.0 -> ~3.1
  us/pkt**), doubling relayed fight capacity per core.
- **Risk**: Zero protocol or determinism risk.
- **Verdict**: `MEASURED` (10,000-packet benchmark: 7.01 us/pkt total, 3.96
  us/pkt in `check_cookie`).

### [x] A9. Matchmaker O(N) scans in `live_search`, `sweep`, and `taken_tag`
- **Location**: `tools/matchmaker.py:535-566`, `tools/matchmaker.py:707`,
  `tools/matchmaker.py:880,939-942,976-988`
- **Hot path**: Matchmaker per search / per second sweep / per logon
- **Current cost**:
  - `live_search` sorts *all* matching sessions by `born` descending, then
    slices `[:25]`: **1.671 ms/query** at 2,000 sessions.
  - `sweep()` scans all `challenges` (up to 8,192), `live_cache` (4,096), and
    `sessions` every second: **0.436 ms/s**.
  - `taken_tag()` scans all `accounts` (up to 4,096) on logon: **0.525
    ms/logon**.
- **Proposed change**: Iterate `reversed(self.sessions.values())` (already
  ordered by `born`) and stop at 25 matches (move to end on re-create). Break
  early in `sweep()` on insertion-ordered `challenges`/`live_cache`. Maintain
  `tags_lower: set[str]` and `sessions_by_host: dict[int, set[bytes]]`.
- **Expected savings**: `live_search` **1.671 ms -> 0.023 ms (72x faster)**;
  `taken_tag` **0.525 ms -> ~0.001 ms**; `sweep` O(expired) instead of O(N).
- **Risk**: Low; keep secondary indexes updated on account/session add & delete.
- **Verdict**: `MEASURED` (`live_search` 1.671 -> 0.023 ms; `taken_tag` 0.525
  ms; `sweep` 0.436 ms).

### [x] A10. `live_client.c` zeros 107 KB twice on every single request (including 5 s heartbeats)
- **Location**: `recomp-runtime/live_client.c:99-130`,
  `recomp-runtime/live_client.c:266,309,1411`
- **Hot path**: Per Live request (every 5 s heartbeat + every lobby/stats op)
- **Current cost**: `LiveRequestState` embeds `RecompLiveLeaderRow rows[100]`
  (**105,600 B**) in each of 32 slots (**3.4 MB static BSS**). `new_request()`
  and `drop_owned()`/`client_release()` `memset` the entire **107 KB** struct
  twice on every 34-byte `CHALLENGE`/`LOGON` heartbeat (214 KB written every
  5 s, evicting L1/L2 cache during a fight).
- **Proposed change**: Clear only header fields (`memset(slot, 0,
  offsetof(LiveRequestState, answer_at))`) — `answer_at` is already the final
  field and readers bound access by `count`/`total` — or pool `answer_at` into
  2-4 shared slots.
- **Expected savings**: **67x less memory zeroed per request** (`107 KB -> 1.6
  KB`) and up to **3.0 MB smaller BSS** if pooled.
- **Risk**: Zero determinism risk (outside rollback state); zero each populated
  row before filling.
- **Verdict**: `ESTIMATED` (struct size 107,184 B verified; 214 KB memset ~
  10-30 us + L2 eviction every 5 s).

### [x] A11. Quantize analog buttons above threshold in `rollback.c` + RLE pad wire bursts in `netplay.c`
- **Status**: Lossless RLE pad wire compression implemented (`NETPLAY_VERSION = 2`, 60 identical pads compress to 53 bytes with strict pre-apply validation). **Analog button clamping above threshold was intentionally rejected**: Ghidra verification of `DOA2.xbe` proved `pad_action_analog_strength` (`0x1f980`) reads full analog button pressure (`0x20..0xff` across all 8 analog buttons via `controller_layout_get`) and `camera_apply_pad_analog_input` (`0x3acf0`) reads analog X/LT/RT for camera control, so clamping would alter real game behavior.
- **Location**: `recomp-runtime/rollback.c:25-33`,
  `recomp-runtime/netplay.c:38-62`
- **Hot path**: Rerun count (triggers/face buttons) & per-packet wire size
- **Current cost**:
  - `canonical()` zeroes `analog_buttons` below threshold (`0x20` face / `0x80`
    triggers) but preserves intermediate values (`0x80..0xff`). Ghidra analysis
    of `input_update_pad_state` (`0x000fa760`) shows DOA2U maps `>= 0x20` and
    `>= 0x80` to digital bits, while copying raw analog bytes into
    `g_player_pads`. An XInput trigger squeeze ramps `0x80 -> 0xb0 -> 0xe0 ->
    0xff` over 3-4 frames, causing **3-4 unnecessary rollbacks (~3-12 ms each)**
    per press.
  - `netplay.c` sends `18 B x unacked_pads` (up to 1,185 B) every frame and
    every 4 ms stall retry even when consecutive pads are identical.
- **Proposed change**: Clamp `analog_buttons[i] >= threshold` to `0xff` in
  `canonical()` (after confirming no fight move reads pressure gradations), and
  RLE-compress identical consecutive pads on the wire.
- **Expected savings**: Avoids **2-4 full rollbacks (~3-12 ms)** per analog
  trigger press/release; cuts typical pad packet payloads by **50-80%**.
- **Risk**: **Determinism & protocol impact** — clamping `analog_buttons`
  changes bytes inside `g_player_pads` (hashed by desync checks), so both peers
  must run the same `canonical()` (bump protocol version and verify no fight
  code reads analog pressure). RLE also requires a `NETPLAY_VERSION` bump.
- **Verdict**: `ESTIMATED` (`0x000fa760` thresholds confirmed in Ghidra; 3-4
  ramp frames x ~3 ms rollback = ~9-12 ms per trigger press).

### [x] A12. `netplay_stats.c` formats 4 `snprintf` strings every frame when HUD is off; `confirmSaveFrame` uses `sleep_for(1ms)`
- **Location**: `recomp-runtime/netplay_stats.c:52-65,75-83`,
  `recomp-runtime/netplay_session.cpp:685`, `recomp-runtime/netplay.c:308-312`
- **Hot path**: Per frame & per save wait
- **Current cost**:
  - `recomp_netplay_stats_overlay()` runs 4 `snprintf` calls (**0.36 us/frame**
    measured) every shown frame even when `!enabled` discards the output.
  - `confirmSaveFrame()` sleeps with `std::this_thread::sleep_for(1ms)`, which
    rounds up to a 15.6 ms Windows timer tick (unlike `awaitFrontier()` at
    `netplay_session.cpp:327`, which uses `recomp_d3d_sleep_until`).
  - `netplay_now_ms()` calls `QueryPerformanceFrequency()` on every call
    instead of caching it once (unlike `synctest.c:65-67`).
- **Proposed change**: Skip string formatting when `!enabled` (keep state
  tracking), use `recomp_d3d_sleep_until` in `confirmSaveFrame()`, and cache
  `frequency` in `netplay_now_ms()`.
- **Expected savings**: **0.36 us/frame** with overlay off; eliminates up to
  **15 ms** stall overshoot during mid-session profile saves.
- **Risk**: Zero determinism risk.
- **Verdict**: `MEASURED` (`netplay_stats_frame`: 0.36 us/call); `sleep_for`
  overshoot `ESTIMATED` (Windows 15.6 ms timer quantum).

---

## Part B: Code Quality & Correctness Defects

### [x] B1. `virtual_ina` byte-order mismatch across 5 files (active latent bug)
- **Location**: `recomp-runtime/live_backend.h:43`,
  `recomp-runtime/live_transport.h:23`,
  `recomp-runtime/live_client.c:804,858,999`,
  `recomp-runtime/live_backend_local.c:83-89`,
  `recomp-runtime/live_xapi.c:362`,
  `recomp-runtime/live_transport.c:267,654`,
  `recomp-runtime/live_fight_rules.c:9-17`
- **Problem**: Headers and `live_backend_local.c` define `virtual_ina` as
  network byte order (`10.0.0.1` -> `0x0100000a`), but `live_client.c` unpacks
  it with `get32be()` into host order (`0x0a000001`), and downstream code mixes
  both conventions.
- **Why it hurts**: On little-endian hosts, `live_xapi.c:362` `memcpy`s raw
  host bytes into guest `XNADDR.ina` (`{1, 0, 0, 10}` instead of
  `{10, 0, 0, 1}`), `live_inaddr_to_xnaddr` builds a backwards MAC, and
  `live_fight_rules.c:address_number` byte-swaps host order back into reversed
  octets (breaking parity between `live_backend_local.c` and `live_client.c`).
- **Smallest fix**: Store `virtual_ina` consistently in network byte order
  (`memcpy` the 4 wire bytes directly or `htonl(get32be(...))` at the
  `live_client.c` decode sites) and update `live_transport.c:put_ina` and
  `live_client_test.c` to match.
- **Fix size**: `M`

### [x] B2. `live_xapi.c` never calls `backend->logoff()` — heartbeats run forever after leaving Live
- **Location**: `recomp-runtime/live_xapi.c:696-703`,
  `recomp-runtime/live_xapi.c:810-826`
- **Problem**: `RecompLiveBackend.logoff` is implemented in both `live_client.c`
  and `live_backend_local.c` but never called anywhere in `live_xapi.c`.
- **Why it hurts**: Leaving DOA ONLINE (`XOnlineTaskClose(g_online_logon_task)`
  or `XOnlineCleanup`) leaves `live.logged_on == true` in `live_client.c`, so
  the runner keeps sending 5-second `CHALLENGE`/`LOGON`/`MEMBERS` heartbeats
  and showing online to friends until process exit.
- **Smallest fix**: Call `backend->logoff(backend->self)` when closing
  `live_logon_task` in `live_task_close` and in `live_xonline_cleanup`.
- **Fix size**: `S`

### [x] B3. `tools/matchmaker.py` silently drops all relayed QoS probes
- **Location**: `tools/matchmaker.py:93`, `tools/matchmaker.py:637`
- **Problem**: `DATAGRAM_KINDS = (1, 2)` omits `GUEST_QOS = 3`
  (`recomp-runtime/live_transport.c:104`).
- **Why it hurts**: Every relayed QoS probe is silently dropped at the
  matchmaker, so lobbies behind symmetric NATs always time out QoS and fall
  back to the default 50 ms / missing ping bars.
- **Smallest fix**: Change `DATAGRAM_KINDS = (1, 2)` to `(1, 2, 3)` and add a
  `test_matchmaker.py` relay test for kind 3.
- **Fix size**: `S`

### [x] B4. `RollbackRun` mixes 50+ fields & 10 booleans into one implicit state machine (and leaks per-match timers)
- **Location**: `recomp-runtime/netplay_session.cpp:53-104`,
  `recomp-runtime/netplay_session.cpp:474-494`,
  `recomp-runtime/netplay_session.cpp:529-579`,
  `recomp-runtime/netplay_session.cpp:1021-1031`
- **Problem**: `RollbackRun` flattens process config, per-match counters, hitch
  telemetry, and 10 interdependent booleans (`active`, `hidden`, `interrupted`,
  `livePending`, `liveStopPending`, `liveLockstepStopped`, `liveAbandon`,
  `liveFailed`, `liveTail`, `delayChosen`) into one struct reset manually field
  by field.
- **Why it hurts**: `startLiveSession()` zeroes `rollbacks`/`replayed`/`saves`
  (line 543) but forgets `loadMs`, `replayMs`, and `saveMs` (match 2+ summaries
  accumulate prior matches); `resetNetplayCounters()` reaches into 18 private
  fields of `RecompNetplay` and is called twice per match (lines 569 & 1030);
  `recomp_live_round_started()` (line 1022) keeps a stale `rollback.player` if
  `recomp_game_live_fight_pair()` fails instead of declining to start.
- **Smallest fix**: Split `RollbackRun` into `Config` + `SessionState`
  (`rollback.cur = {}` in `startLiveSession`), replace the Live lifecycle
  booleans with an explicit `LivePhase` enum, and move `resetNetplayCounters()`
  into `recomp_netplay_reset_session(&net)`.
- **Fix size**: `M`

### [x] B5. Monolithic singletons in `live_transport.c`, `live_xapi.c`, `live_client.c`, and `matchmaker.py`
- **Status**: Done. Collapsed `live_client.c`'s 10 `build_*` builders, cleaned up `live_transport.c` (`PeerState` + `intro_same_route`) and extracted `live_game_datagram.c`, extracted `live_xapi_stats.c` + `live_xapi_internal.h` from `live_xapi.c`, and extracted JSON store persistence from `tools/matchmaker.py` into `tools/matchmaker_store.py`.
- **Location**: `recomp-runtime/live_transport.c:1-1805`,
  `recomp-runtime/live_xapi.c:1-2547`,
  `recomp-runtime/live_client.c:535-742`,
  `tools/matchmaker.py:442-1575`
- **Problem**: Four 1.5k-2.5k-line files pack unrelated responsibilities into
  file-scope singletons and repeated boilerplate.
- **Why it hurts**:
  - `live_transport.c` combines UDP socket + DNS worker thread, peer NAT
    punching/relay (6 implicit state booleans: `used`/`introduced`/`connected`/
    `relay`/`heard`/`waiting`), QoS prober, rollback receive log, and DOA2U
    guest packet validator/Winsock thunks in one `static struct live`.
  - `live_client.c:535-742` repeats identical 15-line
    `new_request`/`begin_request`/`send_request`/rollback boilerplate across
    10 `build_*` functions.
  - `live_xapi.c` mixes the async task engine, 50+ XOnline/XNet thunks,
    stat/leaderboard marshaling, QoS polling, and 90 lines of MSVC/GCC
    weak-symbol shims (`lines 2369-2458`).
  - `Matchmaker` (~1,120 lines) combines UDP cookie/rate-limit/reply-cache
    framing, Live domain logic, and JSON persistence.
- **Smallest fix**: Collapse `live_client.c`'s 10 `build_*` functions onto one
  `finish_request(slot, kind, len)` helper (`S`); extract `live_transport.c`'s
  guest-packet validator + Winsock/XNet thunks and replace the 6 peer flags
  with a `PeerState` enum; split `Matchmaker`'s JSON store out of the protocol
  class (`L`).
- **Fix size**: `L` (`S` for `live_client.c` helper alone)

### [x] B6. Fragile capacity cliff (64/64) in `live_fight_rules.c` + fatal `exit(2)` in `synctest.c`
- **Location**: `recomp-runtime/live_fight_rules.c:79-120`,
  `recomp-runtime/guest_snapshot.h:15`,
  `recomp-runtime/synctest.c:375-379`
- **Problem**: `recomp_live_hash_ignored` currently emits **64 of 64** allowed
  `RECOMP_SNAPSHOT_HASH_RANGES` entries, and `recomp_rollback_ring_load` calls
  `exit(2)` on RAM restore failure instead of returning `false`.
- **Why it hurts**: Adding a single entry to `own[]` silently makes
  `recomp_live_hash_ignored()` return `0` and crash every Live fight at frame
  30 with `rollback:hash` (no `_Static_assert`). Meanwhile,
  `recomp_rollback_ring_load()` aborts the whole process via `exit(2)` instead
  of returning `false` so `netplay_session.cpp:839` can hand back cleanly to
  Live (and restores host modules before checking whether RAM can rewind).
- **Smallest fix**: Add `_Static_assert(kept_count + 1 + own_count <=
  RECOMP_SNAPSHOT_HASH_RANGES)` (or eliminate inverted-range expansion via A2);
  check `back <= ring_ram.depth` before `load_snapshot(saved)` and return
  `false` instead of `exit(2)`.
- **Fix size**: `S`

### [x] B7. Dangling guest pool pointers across reset, missing stat-write logs, and edge-case bugs
- **Location**: `recomp-runtime/live_xapi.c:275-277,573-596,739`,
  `recomp-runtime/synctest_modules.c:255-272`,
  `recomp-runtime/live_bridge.cpp:33-42,61-99`,
  `recomp-runtime/live_identity.c:105-112`,
  `recomp-runtime/live_client.c:301,805-806`,
  `tools/matchmaker.py:1153`
- **Problem**: Five small correctness defects across the Live glue:
  1. `live_xapi.c` keeps guest pool addresses in `live_search_scratch`,
     `live_search_pointers`, `live_qos_pool`, and function-local static
     `logon_copy` (line 739), none cleared by an in-process reset (the former
     `recomp_reset_runtime_modules()` was removed) or `live_xonline_cleanup()`.
  2. `live_task_poll_stat_write()` (`live_xapi.c:573-596`) never calls
     `live_task_log(task, "done"/"failed", ...)`, unlike `live_task_poll`.
  3. `splitServer()` (`live_bridge.cpp:37`) passes `nullptr` as `endptr` to
     `std::strtoul` (`"host:47700abc"` parses as `47700`), and `extern "C"
     recomp_live_client_start()` has no `try/catch` around `std::string`/
     `std::filesystem` calls.
  4. `matchmaker.py:1153` checks `len(other.invites) > MAX_FRIENDS` instead of
     `>= MAX_FRIENDS`, allowing 101 invites instead of 100.
  5. `live_identity.c:105-112` leaks `.tmp` on disk if `fdopen` fails;
     `live_client.c:805-806` validates `body[12] <= 15` then ignores that
     length in `copy_tag`; `live_client.c:301` uses a single `friends_asking`
     bool that breaks if two `LIVE_FRIENDS` requests overlap.
- **Why it hurts**: Each is a silent bug or crash under edge conditions
  (in-process reboot, malformed `RECOMP_LIVE_SERVER`, failed stat writes
  leaving no log trace).
- **Smallest fix**: Call `recomp_live_xapi_reset()` from the in-process reboot
  path (`recomp_reset_runtime_modules()` was removed), add the two `live_task_log` calls, check
  `endptr` + wrap `recomp_live_client_start` in `try/catch`, fix `>=
  MAX_FRIENDS`, and unlink `.tmp` on `fdopen` error.
- **Fix size**: `S`

### [x] B8. Duplicated utilities, drifted local backend, and confirmed dead code
- **Location**: `recomp-runtime/live_identity.c:36-53`,
  `recomp-runtime/live_xapi.c:2333-2355`, `recomp-runtime/netplay.c:117-132`,
  `recomp-runtime/live_transport.c:1097-1109,1207-1215`,
  `recomp-runtime/live_backend_local.c:1-786`,
  `recomp-runtime/matchmaker_wire.h:24-25,46`,
  `recomp-runtime/synctest_modules.c:123`
- **Problem**: Core helpers are copy-pasted 2-3x across files,
  `live_backend_local.c` has drifted from `matchmaker.py`, and ~15
  functions/fields/constants are dead.
- **Why it hurts**:
  - **Duplication**: Three separate OS CSPRNG wrappers (`live_identity.c`,
    `live_xapi.c`, `netplay.c`); duplicated endian helpers across
    `netplay_wire.h`, `matchmaker_wire.h`, `live_transport.c`, and
    `live_client.c`; hand-rolled `sscanf` IPv4 parser `literal_address()`
    (`live_transport.c:1097`) instead of `inet_pton`; duplicated name-ban
    filter in `netplay_names.c` and `tools/matchmaker.py:260-326`; scattered
    magic constants (`1200`, `1000`, `0x54430006`, `0x80004005`) and raw guest
    addresses outside `game_state.c` (`netplay_session.cpp:514-526`,
    `live_fight.c:48-56`).
  - **Local backend drift**: `live_backend_local.c` ranks leaderboards by
    `stats[0]` instead of `-2` (`STAT_RATING`), returns private-open sessions
    from `local_search`, omits missing XUIDs from `local_stat_results` instead
    of returning count-0 rows, creates rows on empty `local_stat_write`, and
    lacks `.members` and summed boards 31..34/39..42.
  - **Confirmed dead code**: `recomp_synctest_ignored_ranges` (`synctest.h:76`);
    9 old Versus constants + `MATCH_LIST` in `matchmaker_wire.h`;
    `RecompNetplay.peer_advantage`; `netplay.c`'s unused 4-slot `routes[]`
    indirection + fake `sockaddr_in` round-trip in `live_transport.c:1395-1398`;
    `Matchmaker.board_total` (`matchmaker.py:1287`); `showNotice`'s `hint`
    param (`netplay_session.cpp:194`); `recomp_netplay_session_install`'s
    `synctest` param (`netplay_session.cpp:1056`); `live_xapi.c:1734-1739` &
    `1801-1806` unreachable checks, duplicate `release` at `1727`, and 7 unused
    enum values; `RECOMP_LIVE_QOS_PROBES` duplicate in `live_transport.h:85`;
    write-only `local.connects` & unused `LOCAL_STAT_VALUE_BYTES` in
    `live_backend_local.c`; always-true checks at `live_client.c:301` and
    `live_identity.c:217`.
- **Smallest fix**: Delete dead symbols/constants directly, extract one shared
  `recomp_random_bytes()` + shared big-endian wire helpers, and replace
  `literal_address()` with `inet_pton()`.
- **Fix size**: `M`

### [x] B9. Test suite flakiness, real-socket sleeps, and missing rollback/session edge tests
- **Status**: Done. `netplay_test.c` uses ephemeral UDP ports, `live_transport_test.c` shares `matchmaker_wire.h` and runs in ~0.44 s (down from 2.48 s), `rollback_test.c` covers 64-frame wraparound/delay/remote bounds, and standalone `recomp-runtime/netplay_session_test.cpp` tests `netplay_session.cpp` end to end without real sockets.
- **Location**: `recomp-runtime/netplay_test.c:213-248`,
  `recomp-runtime/live_transport_test.c:188-241`,
  `recomp-runtime/live_client_test.c:34-72`,
  `recomp-runtime/rollback_test.c:1-200`
- **Problem**: `netplay_test.c` binds hardcoded UDP ports (`47311`/`47312`)
  with `sleep_ms(5)` loops, `live_transport_test.c` takes 2.48 s (50x slower
  than peer tests) due to `Sleep(2)` after every send and `Sleep(300)` in
  `slow_resolver`, and key state machines lack unit coverage.
- **Why it hurts**: Parallel test runs collide on hardcoded ports, CI burns
  seconds sleeping on loopback sockets, `live_transport_test.c` duplicates wire
  constants instead of including `matchmaker_wire.h`, `live_client_test.c`
  re-implements transport nonce/cookie retry in its mock `feed()`, and there
  are no unit tests for `rollback.c` 64-frame history wraparound,
  `netplay_session.cpp` (stop-bit handshake, `liveTail`, desync handback,
  rematch counter reset), or `recomp_rollback_ring_init` re-init.
- **Smallest fix**: Bind port `0` (`getsockname`) in `netplay_test.c`, include
  `matchmaker_wire.h` in `live_transport_test.c` and use `select()` instead of
  fixed `Sleep(2)` calls, and add unit tests for `rollback.c` wraparound and
  `netplay_session.cpp` rematch resets.
- **Fix size**: `M`

---

## Areas Checked and Found Clean

- `tools/test_matchmaker.py`: 101 tests in 2.26 s with deterministic injected
  clocks, fake `random_bytes`, and zero sleeps.
- `tools/matchmaker.py` internals: `Links` bidirectional friend/invite index,
  `board_tally` cached rankings, `hmac.compare_digest` constant-time checks,
  and strict `MAX_PACKET` clamping.
- `recomp-runtime/live_identity.c`: exclusive atomic temp-file creation
  (`O_CREAT|O_EXCL` + `rename`), `0600` POSIX permissions, and proof
  withholding from unknown servers.
- `recomp-runtime/live_fight_rules.c`: clean separation of pure Live fight
  rules from guest/session glue.
- `recomp-runtime/live_game_datagram.c` `recomp_live_game_datagram_ok()`:
  thorough bounds/length checks on every DOA2U guest datagram kind.
- `recomp-runtime/rollback.c`: compact, allocation-free ring logic.
- `recomp-runtime/netplay_profile.cpp`: clean UTF-16LE and surrogate-pair
  bounds handling.
- `recomp-runtime/netplay_session.cpp` `scheduleFrame()`: clean 60 Hz grid with
  quarter-frame slewing and high-resolution wait.
- Fiber stack snapshotting (`fiber_adapter.c`, `kernel_thread.c`): already
  copies only the active stack slice rather than the full 64 KB allocation.

---

## Doc Claims Fixed During Audit

The following doc and comment contradictions identified in the audit were
brought in line with the current code (bugs that remain open are cross-linked
to Part B above):

- [x] `docs/rollback-netcode.md`: fixed peer timeout claim (`120 s / 15 s` ->
  `15 s` in both cases).
- [x] `docs/rollback-netcode.md` & `recomp-runtime/netplay_session.cpp`: fixed
  desync-check description (Live checks hash the 32 kept fight pages directly
  via `recomp_live_hash_spans()` and `recomp_rollback_ring_hash_kept()` without
  needing a save on confirmed frames).
- [x] `docs/xbox-live.md`: updated to match the implemented fixes (`backend->logoff()`
  called from `live_task_close` and `live_xonline_cleanup`, stat marshaling in
  `live_xapi_stats.c`, datagram validation in `live_game_datagram.c`, and
  relayed QoS probes).
- [x] `docs/matchmaking.md`: updated stale note claiming Live pages had not
  been run end-to-end against the matchmaker.
- [x] `recomp-runtime/live_fight.c`: fixed comment count (`Three` -> `Four`
  guest functions).
