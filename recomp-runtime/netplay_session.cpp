/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "netplay_session.h"

#include "d3d8_adapter.h"
#include "d3d_vblank.h"
#include "dsound_buffer_adapter.h"
#include "fiber_adapter.h"
#include "game_state.h"
#include "input_host_win32.h"
#include "netplay.h"
#include "netplay_desync_dump.h"
#include "netplay_stats.h"
#include "overlay.h"
#include "rollback.h"
#include "synctest.h"
#include "xapi_time_adapter.h"
#include "xbox_memory_layout.h"
extern "C" {
#include "kernel_abi.h"
#include "hit_voice.h"
#include "live_client.h"

// netplay_wire.h declares it but carries winsock; the Live pump runs on its clock.
extern "C" std::uint64_t netplay_now_ms(void);
#include "live_fight_rules.h"
#include "live_session.h"
#include "live_transport.h"
#include "live_xapi.h"
#include "stop_report.h"
}

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

static RecompNetplaySessionHost host;

/* Rollback over a fight (docs/rollback-netcode.md), from swap
   RECOMP_ROLLBACK_START. RECOMP_ROLLBACK=loopback plays a generated remote
   player on port 0 whose pads arrive RECOMP_ROLLBACK_LAG frames late. At
   session frame RECOMP_ROLLBACK_FRAMES every pad is confirmed and guest RAM
   goes to RECOMP_ROLLBACK_DUMP. Live (RollbackMode::Live) runs the same
   session over live_transport.c's route, started by each match's round
   handshake (live_fight.c).
   Everything a session changes lives here, so ending one is one reset. */
enum class RollbackMode { Off, Loopback, Live };

/* Where a Live fight's session stands. Idle: none. Pending: the round handshake asked for
   one, which starts at the next frame boundary. Running: its frames run. Ending: it is
   over, and the frame handler hands the fight back to the game's own Live code; the
   other player is still connected. EndingPeerGone: the same, but the other player left or
   went quiet, so the game's own session ends with this one. Tail: the fight is over and
   its last pads repeat over the frames that follow, instead of sleeping on the frame thread. */
enum class LivePhase { Idle, Pending, Running, Ending, EndingPeerGone, Tail };
enum class LiveStop { None, Lockstep, FightLeft };

// What lasts the whole process: the mode, its settings and the transport.
struct RollbackConfig {
    RollbackMode mode = RollbackMode::Off;
    std::uint32_t start = 0u, lag = 4u, player = 0u;
    // For the stats readout: the sessions this boot has started.
    std::uint32_t sessions = 0u;
    const char *dump = nullptr;
    // RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW=1 enables audited pure-draw skips in Loopback too.
    bool skipHiddenDrawEnv = false;
    // PC SETTINGS' Input Delay choice: 0 is Auto; 1..9 fix 0..8 frames.
    unsigned delayChoice = 0u;
    // Measured hidden-frame cost across matches in this boot for the adaptive delay budget.
    std::uint64_t measuredRerunFrames = 0u;
    double measuredRerunMs = 0.0;
    RecompNetplay net;
    // Desync check ring and D2DS dump writer; kept across sessions so matches allocate nothing.
    RecompDesyncLog desyncLog;
};

// What one match counts and holds; startLiveSession starts it over in one assignment.
struct RollbackSession {
    bool active = false;
    bool hidden = false;
    bool interrupted = false; // the other player went quiet (stalled)
    LivePhase phase = LivePhase::Idle;
    std::uint32_t stop = UINT32_MAX;
    std::uint32_t frontier = 0u; // first session frame never run
    std::uint32_t rollbacks = 0u, replayed = 0u, waited = 0u, saves = 0u;
    // For the stats readout: the frames the newest rewind ran again.
    std::uint32_t lastRewind = 0u;
    std::uint32_t paced = UINT32_MAX; // last frame paced
    std::uint64_t waitNs = 0u; // frame sync's next micro-slew lead, in ns
    std::chrono::steady_clock::time_point next_frame{};
    std::uint64_t slew = 0u; // frame sync's wait not yet added to the grid, in ns
    // Live: frames this side's pads run after they are read (chooseDelay), once chosen.
    std::uint32_t delay = 0u;
    bool delayChosen = false;
    // Measured once per new frame and repeated while stalled, so a stall's
    // inflated advantage never reaches the peer's frame sync.
    std::int32_t advantage = 0;
    std::chrono::steady_clock::time_point started;
    std::chrono::steady_clock::time_point contact{}; // when a stall first saw the other player
    // Desync checks: the last frame compared, matches since the last log line and their slowest hash.
    std::uint32_t compared = 0u, matched = 0u;
    double slowestHashMs = 0.0;
    std::uint32_t peerSpansLogged = 0u; // the other side's span hashes last logged, by frame
    std::uint32_t flip = 0u; // RECOMP_ROLLBACK_FLIP: a test frame where this side alone changes guest RAM
    // Latest motor state written during hidden rerun frames, applied on the next visible frame.
    bool rumblePending = false;
    std::uint16_t rumbleLeft = 0u, rumbleRight = 0u;
    // Live: the game's lockstep stop. The game asked (the request rides this side's next pad), and
    // a pad carrying either side's request has run (earliest frame recorded in lockstepStopFrame).
    bool stopPending = false, lockstepStopped = false;
    std::uint32_t lockstepStopFrame = UINT32_MAX, stopSource = UINT32_MAX;
    LiveStop liveStop = LiveStop::None;
    std::chrono::steady_clock::time_point liveTailUntil{};
    // Live: the goodbye this side sent, which the tail sends again as it ends.
    bool liveTailTell = false, liveTailLeaving = false;
    std::uint8_t liveTailReason = 0u; // 1 + the RecompLiveEnd it carries, 0 for none
    RecompRollbackSession session;
    RecompInputGamepad pads[2]{}; // the running frame's pads by guest port
    // The live-round second measureHitch is adding up, and when the last frontier wait ended.
    std::chrono::steady_clock::time_point hitchSince{}, frameLeft{};
    std::uint32_t hitchFrom = 0u, heldBack = 0u;
    double peerWaitMs = 0.0, longestWaitMs = 0.0, slowestFrameMs = 0.0;
    // Frames run again after rewinds this second, each timed from its load to the frontier;
    // rerunSimFrom starts after the ring load so hiddenBudget measures per-frame simulation only.
    std::chrono::steady_clock::time_point rerunFrom{}, rerunSimFrom{};
    std::uint32_t rerunDepth = 0u, rerunFrames = 0u;
    double rerunMs = 0.0;
    double rerunTotalMs = 0.0, saveMs = 0.0, loadMs = 0.0; // the session's totals for the summary
    // The last frontier wait: how late this side first saw its frame due, and how long it then lacked pads.
    double lateMs = 0.0, blockedMs = 0.0;
    // Live: rollback handed the fight back to the game's own lockstep while both players
    // stay in the match (desync, failed rewind, save, or peer ended). Cleared on fight exit.
    RecompNetplayStatsFallback fallback = RECOMP_NETPLAY_STATS_NONE;
    // The lockstep stretch setWindow reports when a round opens: its waits and slowest frame.
    std::chrono::steady_clock::time_point lockstepLeft{};
    std::uint32_t lockstepFrom = 0u;
    double lockstepWaitMs = 0.0, lockstepLongestMs = 0.0, lockstepSlowestMs = 0.0;
};

struct RollbackRun : RollbackConfig {
    RollbackSession cur;
};
static RollbackRun rollback;

/* Live's transport is the only session with a peer; Loopback generates its
   remote player and compares the result locally. */
static bool networked()
{
    return rollback.mode == RollbackMode::Live;
}

static bool inMatchState()
{
    return *recomp_memory(0x008a56d0u, 1u) == 5u;
}

// The Live client started; the frame pump then serves the matchmaker and the game.
static bool liveOn;

// Live: asks the frame handler to end the session; peerGone adds that the other player left or went quiet.
static void requestEnd(bool peerGone)
{
    LivePhase &phase = rollback.cur.phase;
    phase = peerGone || phase == LivePhase::EndingPeerGone ? LivePhase::EndingPeerGone : LivePhase::Ending;
}

static bool endRequested()
{
    return rollback.cur.phase == LivePhase::Ending || rollback.cur.phase == LivePhase::EndingPeerGone;
}

// A new pad nearly every frame, so repeating the last pad mispredicts.
static RecompInputGamepad generatedPad(std::uint32_t frame)
{
    std::uint32_t x = frame * 2654435761u;
    x ^= x >> 13;
    RecompInputGamepad pad{};
    pad.buttons = static_cast<std::uint16_t>(x & 0x000fu); // d-pad
    pad.analog_buttons[(x >> 4) & 3u] = (x & 0x40u) != 0u ? 0xffu : 0u; // A, B, X or Y
    return pad;
}

static std::uint32_t liveLocalPort()
{
    return recomp_game_active_pad();
}

static std::uint32_t liveRemotePort(std::uint32_t local)
{
    return local == 0u ? 1u : 0u;
}

static RecompInputGamepad localPad(std::uint32_t frame)
{
    RecompInputGamepad pad{};
    if (rollback.mode == RollbackMode::Loopback) return pad;
    // Scripted runs play a generated stream per player so two runners differ.
    if (host.scriptedInput) return generatedPad(frame * 2u + rollback.player);
    const std::uint32_t port = liveLocalPort();
    if (port != 0u) (void)recomp_input_host_sample(port, &pad);
    else (void)recomp_input_pulse_source_sample(host.pulses, &pad);
    return pad;
}

static void receivePads()
{
    RecompRollbackSession &s = rollback.cur.session;
    if (networked()) {
        recomp_netplay_receive(&rollback.net, &s);
        return;
    }
    const std::uint32_t lag = s.frame >= rollback.cur.stop ? 0u : rollback.lag;
    while (s.remote_count + lag <= s.frame) {
        const RecompInputGamepad pad = generatedPad(s.remote_count);
        recomp_rollback_add_remote(&s, &pad);
    }
}

static void compareChecks();
static void writeDesyncSpans(RecompLiveEnd why, bool reportOnly = false);
/* A failed or answered session end: see "Session ends" below. */
static bool failSession(RecompLiveEnd end);
static bool liveOpponentEnded();

// The panel over the last frame while a session starts, stalls or ends.
static struct {
    const char *title = nullptr;
    std::string detail;
    std::chrono::steady_clock::time_point shown{};
} notice;

static void drawNotice(const RecompD3dPresenterTarget *target)
{
    // opaque, so each redraw looks the same
    recomp_overlay_rect(120.0f, 194.0f, 400.0f, 92.0f, 0xff181820u);
    recomp_overlay_rect(120.0f, 194.0f, 400.0f, 4.0f, 0xffd8283cu);
    recomp_overlay_text(320.0f - recomp_overlay_text_width(notice.title, 3.0f) / 2.0f, 214.0f, 3.0f, 0xffffffffu,
        notice.title);
    recomp_overlay_text(320.0f - recomp_overlay_text_width(notice.detail.c_str(), 2.0f) / 2.0f, 252.0f, 2.0f,
        0xffa8a8b0u, notice.detail.c_str());
    recomp_overlay_submit(target, recomp_overlay_display_aspect());
}

static void presentNotice()
{
    notice.shown = std::chrono::steady_clock::now();
    recomp_d3d8_present_overlay(drawNotice);
}

/* A wait presents its panel again every 100 ms. The window answers only then: the SDL
   presenter reads keys and the close button when it presents, and a closed window ends the
   run at the next present. */
static bool noticeDue()
{
    return std::chrono::steady_clock::now() - notice.shown >= std::chrono::milliseconds(100);
}

// Presents the panel now.
static void showNotice(const char *title, std::string detail)
{
    notice.title = title;
    notice.detail = std::move(detail);
    presentNotice();
}

/* A stalled session shows a notice over its last frame after 1 s, which also
   keeps the window answering, and ends after 15 s without the other player:
   both games are already running, so a fight that starts on one only waits for
   the other's stage to load. A goodbye from the other runner ends it at once;
   a killed runner sends none. */
static void stalled(std::chrono::steady_clock::time_point began)
{
    using namespace std::chrono;
    // A goodbye from the other runner ends the fight here instead of at the timeout.
    if (liveOpponentEnded()) return;
    /* Live: the game's own Live messages end a fight, so one side can leave it a frame or
       two before the other and stop sending; outside a live round that ends this session gently. */
    if (rollback.cur.session.window == 0u && rollback.cur.session.frame > 60u &&
        steady_clock::now() - began > seconds(2)) {
        std::fprintf(stderr, "recomp live: the other side's session ended at frame %u\n", rollback.cur.session.frame);
        requestEnd(false);
        return;
    }
    const auto now = steady_clock::now();
    const bool heard = rollback.net.peer_seen;
    if (heard && rollback.cur.contact == steady_clock::time_point{}) rollback.cur.contact = now;
    const seconds grace(15);
    // Contact heard during this wait starts its 15 s afresh.
    const auto waited = now - (heard ? std::max(began, rollback.cur.contact) : began);
    if (waited > grace) {
        failSession(RECOMP_LIVE_END_TIMEOUT);
        return;
    }
    if (waited < seconds(1) || !noticeDue()) return;
    if (!rollback.cur.interrupted && heard)
        std::fprintf(stderr, "recomp netplay: the other player went quiet at frame %u\n", rollback.cur.session.frame);
    rollback.cur.interrupted = true;
    showNotice(heard ? "WAITING FOR OPPONENT" : "CONNECTING",
        "ENDING THE SESSION IN " + std::to_string(duration_cast<seconds>(grace - waited).count() + 1) + " S");
}

static void resumed(std::chrono::steady_clock::time_point began)
{
    if (!rollback.cur.interrupted) return;
    rollback.cur.interrupted = false;
    std::fprintf(stderr, "recomp netplay: the other player is back after %.1f s\n",
        std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
}

// Live: the transport owns the route, so take its relay state before choosing a pace.
static std::chrono::milliseconds repeatInterval()
{
    const bool relay = rollback.mode == RollbackMode::Live &&
        recomp_live_transport_relay(recomp_net_addr_ipv4(&rollback.net.peer));
    return std::chrono::milliseconds(relay ? 16 : 4);
}

/* Repeats this side's pads while a wait goes on: every 4 ms, or every 16 ms through the
   matchmaker's relay. Each repeat costs the relay bandwidth, and it drops a pair's packets
   past 250 a second. */
static void repeatPads(std::chrono::steady_clock::time_point &sent)
{
    const auto now = std::chrono::steady_clock::now();
    if (now - sent < repeatInterval()) return;
    recomp_netplay_send(&rollback.net, &rollback.cur.session, rollback.cur.advantage);
    sent = now;
}

/* Waits until `until`, or sooner when a Live packet is readable on the socket and
   waitSocket is set. The sleep is the sub-tick timer: sleep_for can round up to the
   15.6 ms Windows timer tick, this timer does not. */
static void waitForPeer(std::chrono::steady_clock::time_point until, bool waitSocket)
{
    using namespace std::chrono;
    const auto now = steady_clock::now();
    if (until <= now) return;
    if (waitSocket && rollback.mode == RollbackMode::Live) {
        const auto ms = duration_cast<milliseconds>(until - now).count();
        if (ms >= 1) {
            const unsigned waitMs = ms > 1000 ? 1000u : static_cast<unsigned>(ms);
            if (recomp_live_transport_wait_readable(waitMs)) return;
            if (steady_clock::now() >= until) return;
        }
    }
    recomp_d3d_sleep_until(duration_cast<nanoseconds>(until.time_since_epoch()).count());
}

static std::uint32_t inputDelay();

/* At the newest frame: gathers pads until the frame may run or a rewind is
   due, and returns the frame to load or RECOMP_ROLLBACK_NONE. */
static std::uint32_t awaitFrontier(bool last)
{
    using Clock = std::chrono::steady_clock;
    RecompRollbackSession &s = rollback.cur.session;
    const bool udp = networked();
    Clock::time_point sent{};
    const Clock::time_point began = Clock::now();
    // For measureHitch: when this side first saw its frame due, and first found it lacked the other's pads.
    Clock::time_point due{}, blocked{};
    const auto measured = [&] {
        const auto ms = [](Clock::duration d) { return std::chrono::duration<double, std::milli>(d).count(); };
        rollback.cur.lateMs = due == Clock::time_point{} ? 0.0 : ms(due - std::max(began, rollback.cur.next_frame));
        rollback.cur.blockedMs = blocked == Clock::time_point{} ? 0.0 : ms(Clock::now() - blocked);
    };
    // Live: a save's wait already ended this session; the caller finishes it.
    if (endRequested()) return RECOMP_ROLLBACK_NONE;
    for (;;) {
        receivePads();
        /* A side stalled on the other may still hear the other's desync check. Before the
           goodbye: a side that finds a desync sends its hash, then a goodbye, so this side
           reports (and dumps) that desync too instead of only "the other player left". */
        if (udp) compareChecks();
        // Live: a desync hands the fight back to the game instead of stopping the runner.
        if (endRequested()) return RECOMP_ROLLBACK_NONE;
        // Live: the other runner said goodbye, so its session is over and this one ends at once.
        if (rollback.mode == RollbackMode::Live && liveOpponentEnded()) return RECOMP_ROLLBACK_NONE;
        // The local pad is read at the frame's start, so pacing adds no input lag.
        // Rewinds wait for it too, so one replay covers every pad that arrived.
        const Clock::time_point checked = Clock::now();
        const bool started = checked >= rollback.cur.next_frame;
        if (started && due == Clock::time_point{}) due = checked;
        const std::uint32_t target = (started || last) ? recomp_rollback_take_rewind(&s) : RECOMP_ROLLBACK_NONE;
        if (target != RECOMP_ROLLBACK_NONE) {
            resumed(began);
            measured();
            return target;
        }
        if (started) {
            // One pad is read per frame and queued for frame + delay.
            if (recomp_rollback_local_due(&s, inputDelay())) {
                RecompInputGamepad pad = localPad(s.local_count);
                // Live: the game asked to stop its lockstep, so the request rides this side's next pad.
                if (rollback.mode == RollbackMode::Live && rollback.cur.stopPending) {
                    pad.buttons = recomp_live_pad_add_stop(pad.buttons);
                    rollback.cur.stopPending = false;
                }
                recomp_rollback_add_local(&s, &pad);
            }
        }
        const bool ready = last
            ? s.remote_count >= rollback.cur.stop && (!udp || rollback.net.peer_ack >= rollback.cur.stop)
            : started && recomp_rollback_can_run(&s) && (!udp || rollback.net.peer_seen);
        if (ready) {
            resumed(began);
            measured();
            return RECOMP_ROLLBACK_NONE;
        }
        if (started && blocked == Clock::time_point{}) blocked = checked;
        if (!udp) recomp_stop(4, "rollback:stalled");
        repeatPads(sent);
        const Clock::time_point now = Clock::now();
        stalled(began);
        if (endRequested()) return RECOMP_ROLLBACK_NONE;
        const std::chrono::milliseconds interval = repeatInterval();
        if (started) {
            // Woken by a packet, or in time to repeat this side's pads.
            Clock::time_point until = now + interval;
            if (sent != Clock::time_point{} && sent + interval < until) until = sent + interval;
            waitForPeer(until, true);
        } else if (rollback.cur.next_frame > now + std::chrono::milliseconds(3)) {
            // A packet wakes it early; the 2 ms cushion keeps the socket wait's ms granularity inside the slot.
            waitForPeer(std::min(now + interval, rollback.cur.next_frame - std::chrono::milliseconds(2)), true);
        } else {
            waitForPeer(rollback.cur.next_frame, false);
        }
    }
}

// Guest RAM without SyncTest's host-scheduled ranges, to RECOMP_ROLLBACK_DUMP when set.
static void writeDump()
{
    if (rollback.dump == nullptr) return;
    std::vector<std::uint8_t> ram(host.guestRam, host.guestRam + RECOMP_XBOX_RAM_SIZE);
    recomp_synctest_mask_ignored(ram.data(), ram.size());
    std::ofstream out(rollback.dump, std::ios::binary);
    out.write(reinterpret_cast<const char *>(ram.data()), static_cast<std::streamsize>(ram.size()));
    if (!out) recomp_stop(4, "rollback:dump");
}

static void finishLiveSession();

static void finishRollback()
{
    if (rollback.mode == RollbackMode::Live) {
        finishLiveSession();
        return;
    }
    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - rollback.cur.started).count();
    std::fprintf(stderr, "recomp rollback: frame %u reached after %u rollbacks loading %.0f ms "
        "(%u frames run again in %.0f ms, %u waited, %u saves in %.0f ms) in %.1f s\n",
        rollback.cur.session.frame, rollback.cur.rollbacks, rollback.cur.loadMs, rollback.cur.replayed,
        rollback.cur.rerunTotalMs, rollback.cur.waited, rollback.cur.saves, rollback.cur.saveMs, seconds);
    writeDump();
    recomp_stop(0, "rollback:done");
}

// Applies the motor state a hidden rerun frame left, once the frame is shown.
static void flushRumble()
{
    if (!rollback.cur.rumblePending) return;
    rollback.cur.rumblePending = false;
    const std::uint32_t hostPort = rollback.mode == RollbackMode::Live ? liveLocalPort() : 0u;
    recomp_input_host_set_vibration(hostPort, rollback.cur.rumbleLeft, rollback.cur.rumbleRight);
}

/* Live: the fight is over and the game's own Live messages carry what follows
   (results, win poses, the lobby). Nothing is recorded, and the runner keeps
   running: the session's suppression of present, GPU work and audio goes, and
   the transport is unbound so the game's own datagrams flow again. */
static void reportLockstep();

static void finishLiveSession()
{
    reportLockstep();
    const double seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - rollback.cur.started).count();
    std::fprintf(stderr, "recomp live: frame %u reached after %u rollbacks "
        "(%u frames run again, %u waited, %u saves) in %.1f s\n",
        rollback.cur.session.frame, rollback.cur.rollbacks, rollback.cur.replayed, rollback.cur.waited,
        rollback.cur.saves, seconds);
    // The other side may still need this side's last pads to reach the stop frame.
    // The frame pump repeats them from here (pumpLiveTail), so the frame thread is
    // not held for half a second.
    const bool peerGone = rollback.cur.phase == LivePhase::EndingPeerGone;
    // Only a finish at this side's own stop frame; an end the other side caused sends nothing back.
    const bool atOwnStop = !endRequested();
    rollback.cur.phase = LivePhase::Tail;
    rollback.cur.liveTailUntil = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
    if (atOwnStop && rollback.cur.liveStop == LiveStop::FightLeft && !rollback.cur.liveTailTell) {
        /* The other side may still be fighting and would wait out its timeout for pads past
           the stop. The tail tells it once its last pads are out, so a side that left on
           the same frame finishes its own stop first. */
        rollback.cur.liveTailTell = true;
        rollback.cur.liveTailLeaving = false;
    }
    rollback.cur.active = false;
    // A rumble change on the last hidden rerun before the match end still reaches the pad.
    flushRumble();
    rollback.cur.hidden = false;
    recomp_hit_voice_set_rollback_frame(UINT32_MAX, false);
    rollback.cur.stop = UINT32_MAX;
    rollback.cur.stopSource = UINT32_MAX;
    rollback.cur.lockstepStopFrame = UINT32_MAX;
    rollback.cur.liveStop = LiveStop::None;
    rollback.cur.frontier = 0u;
    rollback.cur.stopPending = rollback.cur.lockstepStopped = false;
    rollback.cur.pads[0] = rollback.cur.pads[1] = RecompInputGamepad{};
    recomp_live_transport_session_end();
    /* Live: the other player is gone, but nothing in the game has told it: its
       own lockstep and Live pages would wait on a player that is not coming.
       Type 6 with the opponent's XUID (online_receive_datagrams 0x2a50a1)
       removes that player, broadcasts the updated type-10 roster to the room,
       and either updates the matchmaker session (on the host, DAT_00f1c93c != 0)
       or starts host migration (FUN_002a29c0 on a client). So only the host —
       or the slot-0 successor when the host dropped — queues type 6 locally; a
       client whose non-host opponent dropped in a 3+ player lobby forwards type 6
       over the network to the live host so it never hijacks hostship. Type 17 is
       the game's join refusal and is never sent. An opponent already missing
       from the table gets nothing: the game's own silence timer ends it. A
       desync, failed rewind or mispredicted save leaves both players connected,
       so those send nothing either. */
    if (peerGone) {
        const std::uint32_t peerAddr = recomp_net_addr_ipv4(&rollback.net.peer);
        const RecompGameLiveLeave leave = recomp_game_live_leave_action(peerAddr);
        switch (leave.kind) {
        case RECOMP_GAME_LIVE_LEAVE_LOCAL:
            recomp_live_transport_session_player_left(peerAddr, leave.opponent_xuid);
            break;
        case RECOMP_GAME_LIVE_LEAVE_FORWARD:
            recomp_live_transport_notify_host_player_left(leave.target_ina, leave.opponent_xuid);
            break;
        case RECOMP_GAME_LIVE_LEAVE_NONE:
            break;
        }
    }
    /* RECOMP_ROLLBACK_FLIP belongs to the session it was set for; a rematch must
       not desync at the same test frame. */
    rollback.cur.flip = 0u;
    recomp_d3d8_set_present_suppressed(false);
    recomp_d3d8_set_gpu_work_suppressed(false);
    recomp_dsound_buffer_set_output_suppressed(false);
    std::fprintf(stderr, "recomp live: session over, the game's own Live code continues\n");
}

static void logPeerSpans();

/* Live: the last pads finishLiveSession kept, repeated by the frame pump. The
   transport's rollback route stays bound until the tail ends, so the peer hears
   them (and this side's goodbye) without the frame thread sleeping. */
static void pumpLiveTail()
{
    if (rollback.cur.phase != LivePhase::Tail) return;
    recomp_netplay_receive(&rollback.net, &rollback.cur.session);
    // Peer D2SP often arrives after this side already ended on frame 30; desyncLog still holds the frame.
    logPeerSpans();
    recomp_netplay_send(&rollback.net, &rollback.cur.session, 0);
    if (std::chrono::steady_clock::now() < rollback.cur.liveTailUntil) return;
    rollback.cur.phase = LivePhase::Idle;
    /* Again behind the tail's pads: one lost burst, or the tail's pads filling a
       hitched peer's queue, must not leave it waiting for its timeout. */
    if (rollback.cur.liveTailTell)
        recomp_netplay_send_goodbye(&rollback.net, rollback.cur.liveTailLeaving, rollback.cur.liveTailReason);
    rollback.cur.liveTailTell = false;
    recomp_live_transport_unbind_rollback();
}

/* Session ends: a desync, a peer timeout, a failed rewind or
   the other player's goodbye. A Live fight hands the fight back to the game, whose own
   lockstep and Live messages carry it from there, so the runner keeps running; a Loopback
   test stops the runner as it always has. live_fight_rules.c owns that decision, so the
   fight test pins it without the game; these supply what each end does. */
static void tellOpponent(void *, RecompLiveEnd end)
{
    rollback.cur.liveTailTell = true;
    rollback.cur.liveTailLeaving = recomp_live_end_leaves(end);
    rollback.cur.liveTailReason = static_cast<std::uint8_t>(end + 1u);
    // Over the bound rollback route, before finishLiveSession unbinds it.
    recomp_netplay_send_goodbye(&rollback.net, rollback.cur.liveTailLeaving, rollback.cur.liveTailReason);
}

static void stopRunner(void *, const char *stop_id)
{
    recomp_stop(4, "%s", stop_id);
}

static void handBackToGame(void *, const char *stop_id)
{
    std::fprintf(stderr, "recomp live: session ends (%s); the game's own Live code continues\n", stop_id);
    // The next frame boundary restores the game's lockstep and unbinds the route.
    requestEnd(false);
}

/* Ends the session where it failed. True when a Live fight went back to the game, so
   the caller returns without running another frame; otherwise a Loopback test stopped
   the runner and this never returns. */
static bool failSession(RecompLiveEnd end)
{
    static const RecompLiveEndOps ops = {nullptr, tellOpponent, stopRunner, handBackToGame};
    if (rollback.mode == RollbackMode::Live) {
        if (recomp_live_end_leaves(end)) {
            requestEnd(true);
            rollback.cur.fallback = RECOMP_NETPLAY_STATS_NONE;
        } else if (end == RECOMP_LIVE_END_DESYNC) {
            rollback.cur.fallback = RECOMP_NETPLAY_STATS_DESYNC;
        } else if (rollback.cur.fallback == RECOMP_NETPLAY_STATS_NONE) {
            rollback.cur.fallback = RECOMP_NETPLAY_STATS_FALLBACK;
        }
    }
    return recomp_live_end_session(rollback.mode == RollbackMode::Live, end, &ops);
}

/* Live: the other runner said goodbye over the session's route, because it quit or
   timed out, or because its own session failed first (its desync check or a rewind).
   True when the session ended. */
static bool liveOpponentEnded()
{
    if (rollback.net.peer_left) {
        std::fprintf(stderr, "recomp live: the other player left at frame %u\n", rollback.cur.session.frame);
        showNotice("OPPONENT LEFT", "ENDING THE SESSION");
        failSession(RECOMP_LIVE_END_PEER_LEFT);
        return true;
    }
    if (rollback.net.peer_ended) {
        std::fprintf(stderr, "recomp live: the other player's session ended at frame %u (%s)\n",
            rollback.cur.session.frame, recomp_live_end_reason_id(rollback.net.peer_end_reason));
        // Its desync check may have failed first; this side's checks overlap the ones it wrote.
        writeDesyncSpans(RECOMP_LIVE_END_PEER_ENDED);
        failSession(RECOMP_LIVE_END_PEER_ENDED);
        return true;
    }
    return false;
}

/* A Live end was requested: finishes the session now and returns true, so the frame
   handler leaves the fight to the game's own Live code. */
static bool liveSessionEnded()
{
    if (!endRequested()) return false;
    finishLiveSession();
    return true;
}

/* Both sides, at the round start and again at the session's start: the pad
   records still hold this side's last pad before the session (the A that
   picked the rematch) and its edges, and frame 0 would turn them into a press
   on one side only. Clear the ports'
   and the session slots' records in g_pad_state (0xa94a70, 0x30 each: buttons,
   held, pressed, released, repeated presses, analog buttons and sticks, at
   +0x24 the D-pad as two axes, then at +0x28 the key-repeat latch, the last
   new press, and at +0x2c its hold count; input_update_pad_state writes them
   all) and the four
   players' copies in g_player_pads (0x87d260). Left set, the latch keeps each
   side's last frontend press, such as the stage chooser's last direction
   against the other side's A. fighter_hit_shape_slot_load (0xe9c90) fills each
   fighter's 16 move slots as moves start, by the slot's type at 0x87d4a0:
   type 1 a vector (0x87a948, 0x10 each) and a float (0x878310), type 3 two
   vectors (0x877f00, 0x20 each) and a float (0x87ad80). The slots the last
   match's unsynced end (win poses, results) left differ per side, so both
   sides start clear. */
static void clearSessionPads()
{
    for (const std::uint32_t slot : {0u, 1u, 2u, 3u, 5u, 6u})
        std::memset(recomp_memory(0x00a94a70u + slot * 0x30u, 0x30u), 0, 0x30u);
    for (std::uint32_t player = 0u; player < 4u; ++player)
        std::memset(recomp_memory(0x0087d260u + player * 0x30u, 0x30u), 0, 0x30u);
    std::memset(recomp_memory(0x0087a948u, 0x200u), 0, 0x200u);
    std::memset(recomp_memory(0x00878310u, 0x80u), 0, 0x80u);
    std::memset(recomp_memory(0x00877f00u, 0x400u), 0, 0x400u);
    std::memset(recomp_memory(0x0087ad80u, 0x80u), 0, 0x80u);
    /* g_spectator_view_mode: a spectator copies the host's broadcast view mode
       here (spectator_apply_host_state, 0x100970) and only the watch state
       zeroes it, so a fighter who last watched starts with the last one, and
       the fight's draw and bone code branch on it. */
    *recomp_memory(0x00875c10u, 1u) = 0u;
}

/* The RNG reseed's inputs (game_mode_match_update), so two players' logs show at once
   whether they matched. */
static void logSeedInputs(const char *when, const RecompLiveSeedInputs &in)
{
    std::fprintf(stderr, "recomp live: RNG seed inputs %s (session frame %u): key %08x %08x, token %08x, "
        "batch %u, match seq %08x\n", when, rollback.cur.session.frame, in.key0, in.key1, in.token, in.batch,
        in.match_seq);
}

static void printSpans(const std::uint64_t (&spans)[RECOMP_NETPLAY_SPANS])
{
    for (std::size_t i = 0u; i < RECOMP_NETPLAY_SPANS; ++i)
        std::fprintf(stderr, " [%zu]=%016llx", i, static_cast<unsigned long long>(spans[i]));
}

/* The fight spans' hashes as frame 0 starts. Frame 1's check hashes after frame 0
   ran, so two players' lines tell a difference from before the session apart from
   one frame 0 made. */
static void logSessionStartSpans()
{
    const RecompRamRange *kept, *own;
    std::size_t keptCount, ownCount;
    recomp_live_hash_spans(&kept, &keptCount, &own, &ownCount);
    std::uint64_t spans[RECOMP_NETPLAY_SPANS]{};
    RecompDesyncLog::hashSpans(host.guestRam, RECOMP_XBOX_RAM_SIZE, kept, keptCount, own, ownCount, spans);
    std::fputs("recomp live: fight span hashes before frame 0:", stderr);
    printSpans(spans);
    std::fputc('\n', stderr);
}

/* A Live fight's session starts at the frame boundary after the game's
   round-start handshake returned (recomp_live_round_started). The transport's
   route replaces a socket of our own, and both sides begin from the same
   cleared pads and lockstep batch. */
static void startLiveSession(std::uint32_t swap)
{
    RecompRollbackSession &s = rollback.cur.session;
    /* Live is the first mode where one runner plays several sessions in a row, so the
       match starts with its own counters, timers, desync checks and pacing: a check frame
       that equals the last match's final comparison still compares, and the match's summary
       and its stall grace count only this match. */
    rollback.cur = RollbackSession{};
    rollback.desyncLog.resetSession();
    rollback.cur.phase = LivePhase::Running;
    ++rollback.sessions;
    // A later match counts its frames from 0 again, so the last session's packets must not
    // reach it: the transport drops everything its queues and receive log still hold (the
    // last match's lockstep too), then the counters start fresh. net.match stays: the
    // transport's server and the server's cookie live there.
    recomp_live_transport_session_begin();
    recomp_netplay_reset_session(&rollback.net);
    recomp_rollback_init(&s, 0u);
    s.window = 0u; // lockstep until the frontier opens it at frame 10
    clearSessionPads();
    /* The game's own lockstep ran until the handshake returned, for a batch count each
       side reached on its own; the RNG reseed adds it from batch 10 on (live_fight.c). */
    logSeedInputs("at session start, before the batch is zeroed", recomp_live_seed_inputs());
    recomp_live_reset_lockstep_batch();
    if (host.guestRam != nullptr) logSessionStartSpans();
    if (!recomp_rollback_ring_init(RECOMP_ROLLBACK_WINDOW)) recomp_stop(4, "rollback:ring");
    rollback.cur.active = true;
    rollback.cur.started = std::chrono::steady_clock::now();
    if (const char *flip = std::getenv("RECOMP_ROLLBACK_FLIP"); flip != nullptr)
        rollback.cur.flip = static_cast<std::uint32_t>(std::strtoul(flip, nullptr, 10));
    std::fprintf(stderr, "recomp live: session starts at swap %u as player %u\n", swap, rollback.player);
}

constexpr std::uint64_t frameIntervalNs = 1000000000u / 60u;

/* Schedules each new frame on a 60 Hz grid. Display backpressure alone let the
   guest regain a frame sync wait from the presenter queue; a wait moves the grid. */
static void scheduleFrame()
{
    using namespace std::chrono;
    // The grid's interval, and the nanosecond ticks the spread wait counts in.
    constexpr steady_clock::duration interval = nanoseconds(frameIntervalNs);
    const steady_clock::time_point now = steady_clock::now();
    // Late frames may catch up by the two the presenter queues.
    rollback.cur.next_frame = std::max(rollback.cur.next_frame + interval, now - 2 * interval);
    // A wait is spread over the next frames in 1/16-frame micro-steps so it stays imperceptible.
    const std::uint64_t step = recomp_netplay_micro_slew_step(&rollback.cur.slew, rollback.cur.waitNs, frameIntervalNs);
    rollback.cur.waitNs = 0u;
    if (step != 0u) rollback.cur.next_frame = std::max(rollback.cur.next_frame, now) + nanoseconds(step);
}

/* Online, guest time is one frame per Swap, so the Live pages, lobby and
   spectating ran as fast as the presenter took frames: one player's game ran
   ~2.75x and its 1,200-frame silence timer dropped a live lobby. Frames
   outside a session take the session's grid. */
static void paceOnlineFrame()
{
    using namespace std::chrono;
    static steady_clock::time_point next;
    if (!recomp_xapi_frame_clock_enabled()) return;
    constexpr steady_clock::duration interval = nanoseconds(frameIntervalNs);
    next = std::max(next + interval, steady_clock::now() - 2 * interval);
    recomp_d3d_sleep_until(duration_cast<nanoseconds>(next.time_since_epoch()).count());
}

/* Live: this side's pads run delay frames after they are read, so they reach
   the other side before it must predict them. Chosen once, when the window
   first opens: the lockstep frames before it timed the round trip. The slots
   it opens are neutral pads. Each side picks its own, since every
   pad is sent by its frame. RECOMP_ROLLBACK_DELAY fixes it instead. */
/* The delay this frame's pad is queued at. Lockstep frames (each round's
   start and KO, where the announcer plays) wait for the other side's pad, so
   at a delay of 0 each one ran half a round trip late and the game and its
   audio slowed. Their pads go out early instead; the slots that opens are
   neutral, and a live round's smaller delay reads no pad until it catches up. */
static std::uint32_t inputDelay()
{
    if (!networked() || rollback.cur.session.window != 0u || !rollback.net.rtt_known) return rollback.cur.delay;
    return std::max(rollback.cur.delay, recomp_netplay_lockstep_delay(rollback.net.rtt_ms));
}

static std::uint32_t hiddenBudget()
{
    // Default to 2 hidden frames until at least 16 real rerun frames have been timed.
    if (rollback.measuredRerunFrames < 16u || rollback.measuredRerunMs <= 0.0) return 2u;
    const double avgMs = rollback.measuredRerunMs / static_cast<double>(rollback.measuredRerunFrames);
    if (avgMs <= 0.0) return 2u;
    // Reserve ~9 ms of the 16.6 ms frame for hidden reruns, leaving ~7.6 ms for the visible frame.
    if (avgMs <= 2.25) return 4u;
    const auto fit = static_cast<std::uint32_t>(9.0 / avgMs);
    return std::clamp(fit, 1u, 4u);
}

static void chooseDelay()
{
    rollback.cur.delayChosen = true;
    const std::uint32_t budget = hiddenBudget();
    std::uint32_t delay = rollback.net.rtt_known
        ? recomp_netplay_input_delay_for(rollback.net.rtt_ms, rollback.net.rtt_jitter_ms, budget)
        : 0u;
    if (rollback.delayChoice >= 1u && rollback.delayChoice <= RECOMP_ROLLBACK_WINDOW + 1u)
        delay = rollback.delayChoice - 1u;
    // RECOMP_ROLLBACK_DELAY overrides both Auto and the PC Settings choice. A malformed
    // or negative value keeps the chosen delay rather than becoming zero or the cap.
    if (const char *text = std::getenv("RECOMP_ROLLBACK_DELAY"); text != nullptr)
        (void)recomp_netplay_parse_delay(text, &delay);
    rollback.cur.delay = delay;
    std::fprintf(stderr, "recomp netplay: input delay %u frames from frame %u "
        "(round trip %u ms, jitter %u ms, budget %u)\n",
        rollback.cur.delay, rollback.cur.session.frame, rollback.net.rtt_ms,
        rollback.net.rtt_jitter_ms, budget);
}

/* In live rounds, a second with a visible hitch gets one log line that says
   whose side it came from: time this side lacked the other player's pads once
   its frame was due, its own slowest frame (the guest, any rerun frames and
   present between two frontier waits, or a frame it noticed late), and frames
   that frame sync held back so the other side could catch up. Quiet seconds
   log nothing. */
static void measureHitch(std::chrono::steady_clock::time_point entered)
{
    using namespace std::chrono;
    RollbackSession &r = rollback.cur;
    const steady_clock::time_point left = steady_clock::now();
    const bool live = r.session.window != 0u;
    // frameLeft is only set after a live wait, so a round's last frame counts as its window closes.
    if (r.frameLeft != steady_clock::time_point{})
        r.slowestFrameMs = std::max(r.slowestFrameMs, duration<double, std::milli>(entered - r.frameLeft).count());
    if (r.rerunFrom != steady_clock::time_point{}) {
        r.rerunMs += duration<double, std::milli>(entered - r.rerunFrom).count();
        r.rerunFrames += r.rerunDepth;
        r.rerunFrom = steady_clock::time_point{};
    }
    if (live && r.frameLeft != steady_clock::time_point{}) {
        r.slowestFrameMs = std::max(r.slowestFrameMs, r.lateMs);
        r.peerWaitMs += r.blockedMs;
        r.longestWaitMs = std::max(r.longestWaitMs, r.blockedMs);
    }
    r.frameLeft = live ? left : steady_clock::time_point{};
    if (!live) {
        r.lockstepWaitMs += r.blockedMs;
        r.lockstepLongestMs = std::max(r.lockstepLongestMs, r.blockedMs);
        if (r.lockstepLeft != steady_clock::time_point{})
            r.lockstepSlowestMs = std::max(r.lockstepSlowestMs, duration<double, std::milli>(left - r.lockstepLeft).count());
    }
    r.lockstepLeft = live ? steady_clock::time_point{} : left;
    // A round's end flushes its last part second.
    const bool measuring = r.hitchSince != steady_clock::time_point{};
    if (measuring && live && left - r.hitchSince < seconds(1)) return;
    if (measuring && (r.peerWaitMs >= 50.0 || r.slowestFrameMs >= 33.0 || r.heldBack >= 2u))
        std::fprintf(stderr, "recomp netplay: hitch in frames %u-%u: waited %.0f ms for the other player "
            "(longest %.0f ms), slowest frame here %.0f ms, ran %u frames again in %.0f ms, "
            "held back %u frames for them\n",
            r.hitchFrom, r.session.frame, r.peerWaitMs, r.longestWaitMs, r.slowestFrameMs,
            r.rerunFrames, r.rerunMs, r.heldBack);
    r.hitchSince = live ? left : steady_clock::time_point{};
    r.hitchFrom = r.session.frame;
    r.peerWaitMs = r.longestWaitMs = r.slowestFrameMs = r.rerunMs = 0.0;
    r.heldBack = r.rerunFrames = 0u;
}

/* measureHitch skips lockstep frames, which wait by design; the announcer at
   each round's start and KO plays in them, so each stretch gets one line. */
static void reportLockstep()
{
    RollbackSession &r = rollback.cur;
    if (!networked() || r.session.window != 0u) return;
    std::fprintf(stderr, "recomp netplay: lockstep frames %u-%u: waited %.0f ms for the other player "
        "(longest %.0f ms), slowest frame here %.0f ms\n",
        r.lockstepFrom, r.session.frame, r.lockstepWaitMs, r.lockstepLongestMs, r.lockstepSlowestMs);
    r.lockstepWaitMs = r.lockstepLongestMs = r.lockstepSlowestMs = 0.0;
    r.lockstepLeft = std::chrono::steady_clock::time_point{};
}

static void setWindow(std::uint32_t window)
{
    RecompRollbackSession &s = rollback.cur.session;
    if (s.window == window) return;
    if (window == 0u) rollback.cur.lockstepFrom = s.frame;
    else reportLockstep();
    s.window = window;
    std::fprintf(stderr, "recomp netplay: %s from frame %u\n", window != 0u ? "rollback" : "lockstep", s.frame);
}

/* A profile write cannot be rewound (synctest_modules.c, save storage), so
   it waits until the peer's pads through the running frame have arrived.
   The window is normally closed long before, and this never waits: a Live
   fight closes it while a save-writing page is open (recomp_live_window). A
   pad that differs from the prediction means the frame is already wrong, and
   the session ends before the write: a Live fight hands back to the game's own
   Live code and the runner keeps running; a Loopback test stops the runner. */
static void confirmSaveFrame()
{
    RecompRollbackSession &s = rollback.cur.session;
    if (!rollback.cur.active || !networked() || s.frame == 0u) return;
    const std::uint32_t running = s.frame - 1u;
    if (s.remote_count <= running)
        std::fprintf(stderr, "recomp netplay: save in frame %u waits for the other player's input\n", running);
    const auto began = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point sent{};
    while (s.remote_count <= running) {
        recomp_netplay_receive(&rollback.net, &s);
        repeatPads(sent);
        stalled(began);
        // Live: the other side's session is gone, so this save goes ahead unsynced.
        if (endRequested()) return;
        const auto now = std::chrono::steady_clock::now();
        const auto interval = repeatInterval();
        auto until = now + std::chrono::milliseconds(4);
        if (sent != std::chrono::steady_clock::time_point{} && sent + interval < until) until = sent + interval;
        waitForPeer(until, true);
    }
    resumed(began);
    // Live: this save goes ahead unsynced once the session is ending, and the end is told once.
    if (endRequested()) return;
    if (s.rewind_to <= running) failSession(RECOMP_LIVE_END_SAVE);
}

static void sayGoodbye()
{
    /* Live: a running session's route replaces a socket of our own, so only then is
       there one to tell. The other runner ends its session at once instead of waiting
       for its timeout, and lets the game handle the empty seat itself. A Loopback run
       has no peer. */
    if (rollback.mode == RollbackMode::Live && rollback.cur.active) recomp_netplay_send_goodbye(&rollback.net, true, 0u);
}

/* Frame 1 and every 30th frame of a Live session, each side hashes guest RAM as the frame
   starts, restricted to the fight ranges in live_fight_rules.c. Once the other player's
   pads before that frame have all arrived, no rewind reaches it again, so
   the hash is final and rides in each packet. A different hash from the
   other side for the same frame ends the session. Frame 0 runs in lockstep on
   both sides' pads, so frame 1 only reports: a difference there was in guest RAM
   before the session started. */
constexpr std::uint32_t desyncCheckFrames = 30u;

static bool isCheckFrame(std::uint32_t frame)
{
    return networked() && (frame == 1u || (frame != 0u && frame % desyncCheckFrames == 0u));
}

static void hashCheckFrame()
{
    const std::uint32_t frame = rollback.cur.session.frame;
    if (!isCheckFrame(frame)) return;
    // A Live fight hashes only the fight: each side's Live layer, profile, HUD, draw
    // state, cloth and stage effects differ by design (live_fight_rules.c).
    const RecompRamRange *kept, *own;
    std::size_t keptCount, ownCount;
    recomp_live_hash_spans(&kept, &keptCount, &own, &ownCount);
    double elapsedMs = 0.0;
    if (!rollback.desyncLog.capture(frame, host.guestRam, RECOMP_XBOX_RAM_SIZE,
            kept, keptCount, own, ownCount, &elapsedMs))
        recomp_stop(4, "rollback:hash");
    rollback.cur.slowestHashMs = std::max(rollback.cur.slowestHashMs, elapsedMs);
}

/* A rewind goes back to the first frame whose guessed remote pad was wrong,
    so only frames starting without the other player's pad need a save.
    Lockstep frames and frames whose pad came in time skip it, which saves most
    of a fight's copying; a check on such a confirmed frame hashes live RAM. */
static bool saveFrame()
{
    const RecompRollbackSession &s = rollback.cur.session;
    if (s.frame < s.remote_count) return true;
    ++rollback.cur.saves;
    const auto began = std::chrono::steady_clock::now();
    const bool saved = recomp_rollback_ring_save(s.frame);
    rollback.cur.saveMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count();
    return saved;
}

/* The other side's per-span hashes of its failed check, once, beside this side's for
   the same frame: one log then names the spans that differ. */
static void logPeerSpans()
{
    const RecompNetplay &net = rollback.net;
    if (net.peer_span_frame == 0u || net.peer_span_frame == rollback.cur.peerSpansLogged) return;
    rollback.cur.peerSpansLogged = net.peer_span_frame;
    std::fprintf(stderr, "recomp netplay: the other player's span hashes at frame %u:", net.peer_span_frame);
    printSpans(net.peer_spans);
    std::uint64_t mine[RECOMP_NETPLAY_SPANS];
    if (!rollback.desyncLog.spanHashes(net.peer_span_frame, mine)) {
        std::fputs(" (this side no longer holds that frame)\n", stderr);
        return;
    }
    std::fputs("; differing here:", stderr);
    bool differ = false;
    for (std::size_t i = 0u; i < RECOMP_NETPLAY_SPANS; ++i) {
        if (mine[i] == net.peer_spans[i]) continue;
        std::fprintf(stderr, " [%zu]", i);
        differ = true;
    }
    std::fputs(differ ? "\n" : " none\n", stderr);
}

// Only from the newest frame once its rewinds are done, so the hash already ran with every confirmed pad.
static void confirmCheck()
{
    std::uint32_t frame = 0u;
    std::uint64_t hash = 0u;
    if (rollback.desyncLog.confirm(rollback.cur.session.remote_count, &frame, &hash))
        recomp_netplay_add_check(&rollback.net, frame, hash);
}

static void writeDesyncSpans(RecompLiveEnd why, bool reportOnly)
{
    const RecompRamRange *kept, *own;
    std::size_t keptCount, ownCount;
    recomp_live_hash_spans(&kept, &keptCount, &own, &ownCount);
    std::uint64_t mine = 0u;
    (void)recomp_netplay_own_check(&rollback.net, &mine);
    const RecompDesyncDumpMeta meta{
        why, rollback.sessions, rollback.player, rollback.cur.session.frame, rollback.cur.compared,
        mine, rollback.net.peer_check_frame, rollback.net.peer_check_hash, rollback.cur.rollbacks,
        host.digest, reportOnly,
    };
    (void)rollback.desyncLog.writeDump(host.logs, meta, kept, keptCount, own, ownCount);
}

static void compareChecks()
{
    RecompNetplay &net = rollback.net;
    logPeerSpans();
    std::uint64_t mine = 0u;
    if (!recomp_netplay_own_check(&net, &mine) || net.peer_check_frame == rollback.cur.compared) return;
    rollback.cur.compared = net.peer_check_frame;
    const bool sessionStart = rollback.cur.compared == 1u;
    if (mine == net.peer_check_hash) {
        if (sessionStart) {
            std::fputs("recomp netplay: guest RAM matches the other player's at session start (frame 1)\n", stderr);
        } else if (++rollback.cur.matched % 20u == 0u) {
            std::fprintf(stderr, "recomp netplay: guest RAM matches the other player's through frame %u "
                "(slowest check %.2f ms)\n", rollback.cur.compared, rollback.cur.slowestHashMs);
            rollback.cur.slowestHashMs = 0.0;
        }
        return;
    }
    std::fprintf(stderr, "recomp netplay: desync at frame %u%s: guest RAM hash %016llx here, %016llx there\n",
        rollback.cur.compared, sessionStart ? " (session start, report only)" : "",
        static_cast<unsigned long long>(mine), static_cast<unsigned long long>(net.peer_check_hash));
    std::uint64_t spans[RECOMP_NETPLAY_SPANS];
    if (rollback.desyncLog.spanHashes(rollback.cur.compared, spans)) {
        std::fprintf(stderr, "recomp netplay: desync span hashes at frame %u:", rollback.cur.compared);
        printSpans(spans);
        std::fputc('\n', stderr);
        // Before any goodbye, so the other side logs which spans differ even if this side ends first.
        recomp_netplay_send_spans(&net, rollback.cur.compared, spans);
    }
    logSeedInputs("at desync", recomp_live_seed_inputs());
    writeDesyncSpans(RECOMP_LIVE_END_DESYNC, sessionStart);
    // Guest RAM differed before the session; frame 30's check decides whether the fight did.
    if (sessionStart) return;
    if (rollback.dump != nullptr)
        std::fprintf(stderr, "recomp netplay: guest RAM at frame %u goes to %s\n", rollback.cur.session.frame,
            rollback.dump);
    writeDump();
    // The other side may not have this side's hash yet; it then finds the desync too.
    for (int i = 0; i < 3; ++i) recomp_netplay_send(&net, &rollback.cur.session, rollback.cur.advantage);
    failSession(RECOMP_LIVE_END_DESYNC);
}

static void onRollbackFrame(std::uint32_t swap)
{
    RecompRollbackSession &s = rollback.cur.session;
    if (!rollback.cur.active) {
        if (rollback.mode == RollbackMode::Live) {
            // A Live session starts at the frame boundary after the round handshake.
            if (rollback.cur.phase != LivePhase::Pending || recomp_fiber_adapter_model()->current_handle == 0u) {
                paceOnlineFrame();
                return;
            }
            startLiveSession(swap);
        } else {
            if (swap < rollback.start || recomp_fiber_adapter_model()->current_handle == 0u) return;
            const std::uint32_t stop = rollback.cur.stop;
            rollback.cur = RollbackSession{};
            rollback.cur.stop = stop;
            recomp_rollback_init(&s, 0u);
            if (!recomp_rollback_ring_init(RECOMP_ROLLBACK_WINDOW)) recomp_stop(4, "rollback:ring");
            rollback.cur.active = true;
            ++rollback.sessions;
            rollback.cur.started = std::chrono::steady_clock::now();
            if (const char *flip = std::getenv("RECOMP_ROLLBACK_FLIP"); flip != nullptr)
                rollback.cur.flip = static_cast<std::uint32_t>(std::strtoul(flip, nullptr, 10));
            std::fprintf(stderr, "recomp rollback: session starts at swap %u as player %u\n",
                swap, rollback.player);
        }
    }
    bool saved = true;
    if (s.frame == rollback.cur.frontier) {
        if (rollback.mode == RollbackMode::Live) {
            // The fight holds still until lockstep batch 10 (game_mode_match_update), and a
            // rematch saves meanwhile. The match ends where the game stops its lockstep, on the
            // same frame on both sides; what follows (results, the return to the lobby) runs on
            // the game's own Live messages, unsynced.
            // An open profile file is a save in progress: a rewind would close it.
            setWindow(recomp_live_window(recomp_game_round_live(),
                recomp_game_live_overlay_saves() || recomp_kernel_profile_files_open(), s.frame));
            if (s.window != 0u && !rollback.cur.delayChosen) chooseDelay();
            if (rollback.cur.lockstepStopped && rollback.cur.stop > s.frame) {
                std::fprintf(stderr, "recomp live: lockstep stopped, session ends at frame %u\n", s.frame);
                rollback.cur.stop = s.frame;
                rollback.cur.stopSource = rollback.cur.lockstepStopFrame;
                rollback.cur.liveStop = LiveStop::Lockstep;
            }
            rollback.cur.lockstepStopped = false;
            rollback.cur.lockstepStopFrame = UINT32_MAX;
            if (!recomp_game_in_fight() && rollback.cur.stop > s.frame) {
                std::fprintf(stderr, "recomp live: fight left at session frame %u\n", s.frame);
                rollback.cur.stop = s.frame;
                rollback.cur.stopSource = s.frame > 0u ? s.frame - 1u : 0u;
                rollback.cur.liveStop = LiveStop::FightLeft;
            }
        }
        if (networked() && rollback.cur.paced != s.frame) {
            scheduleFrame();
            rollback.cur.paced = s.frame;
        }
        const auto entered = std::chrono::steady_clock::now();
        if (rollback.cur.rerunFrom != std::chrono::steady_clock::time_point{}) {
            const double rerunElapsedMs =
                std::chrono::duration<double, std::milli>(entered - rollback.cur.rerunFrom).count();
            rollback.cur.rerunTotalMs += rerunElapsedMs;
            // The adaptive input delay's budget learns from hidden simulation time, excluding the ring load.
            if (rollback.cur.rerunDepth != 0u && rollback.cur.rerunSimFrom != std::chrono::steady_clock::time_point{}) {
                rollback.measuredRerunFrames += rollback.cur.rerunDepth;
                rollback.measuredRerunMs +=
                    std::chrono::duration<double, std::milli>(entered - rollback.cur.rerunSimFrom).count();
            }
            rollback.cur.rerunSimFrom = {};
        }
        const std::uint32_t target = awaitFrontier(s.frame == rollback.cur.stop);
        if (networked()) measureHitch(entered);
        else rollback.cur.rerunFrom = {};
        // Live: the other side left or this session failed; hand the fight back, runner running.
        if (liveSessionEnded()) return;
        if (target != RECOMP_ROLLBACK_NONE) {
            if (rollback.mode == RollbackMode::Live && rollback.cur.stop != UINT32_MAX &&
                target <= rollback.cur.stopSource) {
                /* Undo a stop only when the rewind reruns the frame that caused it;
                   a confirmed earlier lockstep stop is kept. */
                rollback.cur.stop = UINT32_MAX;
                rollback.cur.stopSource = UINT32_MAX;
                rollback.cur.liveStop = LiveStop::None;
            }
            rollback.cur.rerunFrom = std::chrono::steady_clock::now();
            rollback.cur.rerunDepth = rollback.cur.frontier - target;
            rollback.cur.lastRewind = rollback.cur.rerunDepth;
            // The output pump must not play the buffers mid-rewind; the frames run again are muted anyway.
            recomp_dsound_buffer_set_output_suppressed(true);
            // shortcut: a save that cannot be rewound ends the run; netplay must drop to lockstep before the game saves.
            if (!recomp_rollback_ring_load(target) || recomp_kernel_file_state_lost()) {
                // The ring logs why it refused; this names the frame.
                std::fprintf(stderr, "recomp rollback: cannot rewind to frame %u\n", target);
                failSession(RECOMP_LIVE_END_REWIND);
                if (liveSessionEnded()) return;
            }
            if (rollback.mode == RollbackMode::Live) recomp_live_xapi_rollback_rewind(target + 1u);
            const auto loaded = std::chrono::steady_clock::now();
            rollback.cur.loadMs += std::chrono::duration<double, std::milli>(loaded - rollback.cur.rerunFrom).count();
            rollback.cur.rerunSimFrom = loaded;
            ++rollback.cur.rollbacks;
            rollback.cur.replayed += rollback.cur.frontier - target;
        } else if (s.frame == rollback.cur.stop) {
            finishRollback();
            return;
        } else {
            if (networked()) {
                confirmCheck();
                compareChecks();
                // Live: a desync found at the newest frame ends the session here.
                if (liveSessionEnded()) return;
            }
            if (rollback.cur.flip != 0u && s.frame == rollback.cur.flip) {
                *recomp_memory(0x0087ae54u, 1u) ^= 1u; // fighter 1's life, which persists
                std::fprintf(stderr, "recomp rollback: test flip of guest RAM at frame %u\n", s.frame);
            }
            saved = saveFrame();
            if (networked()) {
                rollback.cur.advantage = static_cast<std::int32_t>(s.frame - rollback.net.peer_frame);
                recomp_netplay_send(&rollback.net, &s, rollback.cur.advantage);
                const std::uint64_t waitNs =
                    recomp_netplay_sync_slew(&rollback.net, rollback.cur.advantage, frameIntervalNs);
                const std::uint32_t waitFrames =
                    static_cast<std::uint32_t>((waitNs + frameIntervalNs / 2u) / frameIntervalNs);
                rollback.cur.waited += waitFrames;
                if (s.window != 0u) rollback.cur.heldBack += waitFrames;
                rollback.cur.waitNs = waitNs;
            }
        }
    } else {
        saved = saveFrame();
    }
    if (!saved) recomp_stop(4, "rollback:save");
    hashCheckFrame();
    // Frames run again were already shown and heard with the predicted pads.
    rollback.cur.hidden = s.frame < rollback.cur.frontier;
    if (!rollback.cur.hidden) flushRumble();
    recomp_d3d8_set_present_suppressed(rollback.cur.hidden);
    recomp_d3d8_set_gpu_work_suppressed(rollback.cur.hidden);
    recomp_dsound_buffer_set_output_suppressed(rollback.cur.hidden);
    recomp_hit_voice_set_rollback_frame(s.frame, rollback.cur.hidden);
    if (rollback.mode == RollbackMode::Live) recomp_live_transport_frame_begin();
    recomp_rollback_run(&s, &rollback.cur.pads[rollback.player], &rollback.cur.pads[1u - rollback.player]);
    if (rollback.mode == RollbackMode::Live &&
        recomp_live_pads_carry_stop(rollback.cur.pads[0].buttons, rollback.cur.pads[1].buttons)) {
        // Either side's stop request rides a pad; mask it out of both and reset both locksteps
        // at the start of this frame. The session then ends at the next frontier.
        rollback.cur.pads[0].buttons = recomp_live_pad_mask_stop(rollback.cur.pads[0].buttons);
        rollback.cur.pads[1].buttons = recomp_live_pad_mask_stop(rollback.cur.pads[1].buttons);
        recomp_live_stop_lockstep();
        rollback.cur.lockstepStopped = true;
        const std::uint32_t ranFrame = s.frame > 0u ? s.frame - 1u : 0u;
        if (ranFrame < rollback.cur.lockstepStopFrame) rollback.cur.lockstepStopFrame = ranFrame;
    }
    if (s.frame > rollback.cur.frontier) rollback.cur.frontier = s.frame;
}

static bool readRollbackConfig()
{
    const char *mode = std::getenv("RECOMP_ROLLBACK");
    if (mode == nullptr || *mode == '\0' || std::strcmp(mode, "0") == 0) return true;
    if (std::strcmp(mode, "loopback") != 0) return false;
    bool valid = true;
    const auto number = [&valid](const char *name, std::uint32_t &value) {
        const char *text = std::getenv(name);
        if (text == nullptr || *text == '\0') return;
        const char *end = text + std::strlen(text);
        const auto [stop, error] = std::from_chars(text, end, value);
        if (error != std::errc{} || stop != end) valid = false;
    };
    number("RECOMP_ROLLBACK_START", rollback.start);
    number("RECOMP_ROLLBACK_FRAMES", rollback.cur.stop);
    rollback.mode = RollbackMode::Loopback;
    rollback.player = 1u;
    if (const char *frames = std::getenv("RECOMP_ROLLBACK_FRAMES"); frames == nullptr || *frames == '\0')
        rollback.cur.stop = 600u;
    number("RECOMP_ROLLBACK_LAG", rollback.lag);
    return valid && rollback.lag <= RECOMP_ROLLBACK_WINDOW;
}

void recomp_netplay_session_init(const RecompNetplaySessionHost &runner)
{
    host = runner;
}

void recomp_netplay_session_set_live(bool on)
{
    if (on) {
        if (rollback.mode != RollbackMode::Off) {
            std::fprintf(stderr, "recomp live: another session mode is set; Live stays off\n");
            return;
        }
        rollback.mode = RollbackMode::Live;
        return;
    }
    if (rollback.mode == RollbackMode::Live) rollback.mode = RollbackMode::Off;
}

/* Live starts unless RECOMP_LIVE=0, and never while a Loopback test session
   or a synctest runs: those own the frame clock, the saves and the runner's
   exit, and a synctest's rewinds would resend Live traffic. The run is
   offline until the game logs on in DOA ONLINE; the runner then switches it
   online (frame clock, synchronous reads, no mods that change the fight). */
void recomp_netplay_session_start_live()
{
    const char *on = std::getenv("RECOMP_LIVE");
    if (on != nullptr && std::strcmp(on, "0") == 0) return;
    if (const char *test = std::getenv("RECOMP_ROLLBACK"); test != nullptr && *test != '\0' &&
        std::strcmp(test, "0") != 0)
        return;
    if (recomp_synctest_enabled()) return;
    const std::string storage = (host.disc / ".recomp-storage").string();
    const RecompLiveBackend *backend = recomp_live_client_start(storage.c_str(), host.digest.c_str());
    if (backend == nullptr) {
        std::fprintf(stderr, "recomp live: could not start; Xbox Live stays offline\n");
        return;
    }
    recomp_live_backend_set(backend);
    recomp_netplay_session_set_live(true);
    if (!recomp_netplay_session_live()) return;
    liveOn = true;
    std::atexit(recomp_live_client_stop);
    std::fprintf(stderr, "recomp live: on\n");
}

bool recomp_netplay_session_live()
{
    return rollback.mode == RollbackMode::Live;
}

/* live_session.h: what live_transport.c and live_fight.c read. */
bool recomp_live_rollback_active(void)
{
    return rollback.cur.active;
}

bool recomp_live_rollback_hidden(void)
{
    return rollback.cur.hidden;
}

bool recomp_live_skip_hidden_draw(void)
{
    return rollback.cur.active && rollback.cur.hidden &&
        (rollback.mode == RollbackMode::Live || rollback.skipHiddenDrawEnv);
}

std::uint32_t recomp_live_rollback_frame(void)
{
    return rollback.cur.session.frame;
}

static void clearFallbackIfFightLeft()
{
    if (rollback.cur.fallback != RECOMP_NETPLAY_STATS_NONE && !inMatchState())
        rollback.cur.fallback = RECOMP_NETPLAY_STATS_NONE;
}

/* netplay_stats.h: the numbers the corner readout shows. Everything here is a
   read of the session; the readout itself runs on the presenting thread at a
   Swap, the same thread that drives these values. */
bool recomp_netplay_session_stats(RecompNetplayStatsSample *sample)
{
    *sample = RecompNetplayStatsSample{};
    clearFallbackIfFightLeft();
    const RecompNetplayStatsFallback fallback = rollback.mode == RollbackMode::Live && !rollback.cur.active
        ? rollback.cur.fallback : RECOMP_NETPLAY_STATS_NONE;
    const bool inFallback = fallback != RECOMP_NETPLAY_STATS_NONE;
    sample->active = rollback.cur.active;
    sample->fallback = fallback;
    sample->loopback = rollback.mode == RollbackMode::Loopback;
    sample->ping_known = rollback.net.rtt_known;
    sample->ping_ms = rollback.net.rtt_ms;
    sample->session = rollback.sessions;
    sample->window = inFallback ? 0u : rollback.cur.session.window;
    sample->rewinds = rollback.cur.rollbacks;
    sample->rewound = rollback.cur.lastRewind;
    sample->blocked_ms = inFallback ? 0.0 : rollback.cur.blockedMs;
    sample->jitter_ms = rollback.net.rtt_jitter_ms;
    sample->delay = rollback.cur.delay;
    sample->relay = rollback.mode == RollbackMode::Live &&
        recomp_live_transport_relay(recomp_net_addr_ipv4(&rollback.net.peer));
    return sample->active || inFallback;
}

/* live_fight.c: the round-start handshake returned, so the session starts at the
   next frame boundary. The player index comes from the two fighters' virtual
   addresses, which both sides read the same way. */
void recomp_live_round_started(std::uint32_t opponent_ina)
{
    if (rollback.mode != RollbackMode::Live) return;
    if (rollback.cur.active) {
        std::fprintf(stderr, "recomp live: round start inside session frame %u\n", rollback.cur.session.frame);
        return;
    }
    if (opponent_ina == 0u) {
        std::fprintf(stderr, "recomp live: the round start names no opponent\n");
        return;
    }
    std::uint32_t local = 0u;
    if (!recomp_game_live_fight_pair(&local, nullptr)) {
        std::fprintf(stderr, "recomp live: cannot tell the local fighter; no session starts\n");
        return;
    }
    rollback.player = recomp_live_player_index(local, opponent_ina);
    // A new round supersedes the last fight's tail and any prior fallback HUD state.
    if (rollback.cur.phase == LivePhase::Tail) rollback.cur.phase = LivePhase::Idle;
    rollback.cur.fallback = RECOMP_NETPLAY_STATS_NONE;
    if (!recomp_live_transport_bind_rollback(opponent_ina, &rollback.net)) {
        std::fprintf(stderr, "recomp live: no route to the opponent; the game keeps its own lockstep\n");
        return;
    }
    /* The handshake's last act (0xd1205) resumed the frozen fight tasks, which run one
       step later in this scheduler pass, before the frame boundary that starts the
       session; nothing writes the pads in between. Clear them now so that step reads
       the same neutral pads on both sides, not each side's last lockstep pads. */
    clearSessionPads();
    rollback.cur.phase = LivePhase::Pending;
}

/* live_fight.c: the game asked its lockstep to stop. The request rides this side's
   next session pad; a frame run again drops it, since the match end runs in lockstep. */
void recomp_live_request_stop(void)
{
    if (rollback.mode != RollbackMode::Live || !rollback.cur.active || rollback.cur.hidden) return;
    rollback.cur.stopPending = true;
}

bool recomp_netplay_session_read_env()
{
    // Live writes it on a desync, Loopback at its last frame.
    rollback.dump = std::getenv("RECOMP_ROLLBACK_DUMP");
    // Live starts its sessions from the game's own pages, not from an env switch.
    if (rollback.mode == RollbackMode::Live) return true;
    const char *skip = std::getenv("RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW");
    if (skip != nullptr && skip[0] != '\0' && std::strcmp(skip, "0") != 0 && std::strcmp(skip, "1") != 0) {
        std::fprintf(stderr, "recomp rollback: RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW must be 0 or 1, not '%s'\n", skip);
        return false;
    }
    rollback.skipHiddenDrawEnv = skip != nullptr && std::strcmp(skip, "1") == 0;
    return readRollbackConfig();
}

bool recomp_netplay_session_enabled()
{
    return rollback.mode != RollbackMode::Off;
}

void recomp_netplay_session_install()
{
    const bool enabled = recomp_netplay_session_enabled();
    if (enabled) {
        // Rollback input lives in the session, outside the saved state.
        recomp_d3d_frame_boundary_hook = onRollbackFrame;
        recomp_kernel_profile_mutation_hook = confirmSaveFrame;
    }
    // Loopback compares whole guest RAM dumps, flare counts included; a session's checks skip them.
    recomp_d3d8_set_save_waits_for_visibility(!networked());
}

/* pads[] holds the frame's pads by session player: this side's at rollback.player, the
   other's at 1 - player, so both sides order them alike. A Live fight's guest ports are
   not player-ordered: as on the Xbox, the active port (g_frontend_active_pad, usually 0)
   is this console's own controller (the game's pause menu and rumble read it alone) and
   the spare port (1 when active is 0, else 0) is the opponent's, on both sides.
   live_fight.c copies them to the virtual slots 5 (local) and 6 (remote) the fight reads.
   Loopback keeps the player order. */
bool recomp_netplay_session_pad(std::uint32_t port, RecompInputGamepad *pad, bool *present)
{
    // Both runners must see the same controllers: the session's two ports, once it runs.
    // A host pad unplugged or plugged in mid-session never reaches the guest.
    if (rollback.cur.active) {
        if (rollback.mode == RollbackMode::Live) {
            const std::uint32_t localPort = liveLocalPort();
            const std::uint32_t remotePort = liveRemotePort(localPort);
            if (port == localPort) {
                *present = true;
                *pad = rollback.cur.pads[rollback.player];
            } else if (port == remotePort) {
                *present = true;
                *pad = rollback.cur.pads[1u - rollback.player];
            } else {
                *present = false;
            }
            return true;
        }
        if (port >= 2u) {
            *present = false;
            return true;
        }
        // Loopback has no local player, so its port stays empty.
        *present = !(rollback.mode == RollbackMode::Loopback && port == rollback.player);
        if (*present) *pad = rollback.cur.pads[port];
        return true;
    }
    return false;
}

// The local player's port drives the local pad; the peer's port stays silent. That port is
// the active guest port (usually 0) in Live (the game rumbles its own controller there on
// both sides) and the session's player port in Loopback. A hidden frame's motor state waits
// for the next visible frame, so the pad shows what the player last saw.
void recomp_netplay_session_set_vibration(std::uint32_t port, std::uint16_t left, std::uint16_t right)
{
    if (!rollback.cur.active) {
        recomp_input_host_set_vibration(port, left, right);
        return;
    }
    const std::uint32_t localPort = rollback.mode == RollbackMode::Live ? liveLocalPort() : rollback.player;
    if (port != localPort) return;
    if (rollback.cur.hidden) {
        rollback.cur.rumblePending = true;
        rollback.cur.rumbleLeft = left;
        rollback.cur.rumbleRight = right;
        return;
    }
    rollback.cur.rumblePending = false;
    const std::uint32_t hostPort = rollback.mode == RollbackMode::Live ? localPort : 0u;
    recomp_input_host_set_vibration(hostPort, left, right);
}

void recomp_netplay_session_set_delay_choice(unsigned choice)
{
    rollback.delayChoice = choice;
}

/* A player's report of a stuck online screen needs to say which screen: one
   line whenever the game mode, frontend scene, Live page, session size, match
   role or lockstep flags change. */
static void logLiveScreen()
{
    static RecompGameLiveScreen last;
    static bool logged = false;
    RecompGameLiveScreen now;
    recomp_game_live_screen(&now);
    if (logged && now.game_mode == last.game_mode && now.scene == last.scene &&
        now.scene_table == last.scene_table && now.live_page == last.live_page &&
        now.live_overlay == last.live_overlay && now.session_players == last.session_players &&
        now.match_role == last.match_role && now.lockstep_flags == last.lockstep_flags)
        return;
    logged = true;
    last = now;
    std::fprintf(stderr, "recomp live: screen: mode %u, scene %u of 0x%08x, page %s, over it %s, %u in session, "
        "role %u, lockstep 0x%02x\n", now.game_mode, now.scene, now.scene_table,
        recomp_game_live_page_name(now.live_page), recomp_game_live_page_name(now.live_overlay),
        now.session_players, now.match_role, now.lockstep_flags);
}

void recomp_netplay_session_on_swap()
{
    pumpLiveTail();
    clearFallbackIfFightLeft();
    if (!liveOn) return;
    const std::uint64_t now = netplay_now_ms(); /* the clock the transport stamps its peers with */
    recomp_live_transport_pump(now);
    recomp_live_pump(now);
    logLiveScreen();
}

void recomp_netplay_session_exit()
{
    sayGoodbye();
}
