/* SPDX-License-Identifier: GPL-3.0-or-later */
/* netplay_session.cpp's Live rollback session, driven frame by frame through
   the frame-boundary hook the runner installs. The real session, rollback.c,
   netplay.c (packets and desync checks), live_fight_rules.c, synctest.c (the
   save ring and the fight hash) and guest_snapshot.c run over a 64 MB fake
   guest RAM. The runner, guest, presenter and transport boundaries are
   stubbed below; the transport's rollback route is an in-memory queue, so a
   test injects the other player's packets and reads this side's with no
   socket. The session paces itself on a 60 Hz grid against steady_clock,
   which the test cannot fake, so a frame waits its grid slot by spinning in
   the sleep stub (about 17 ms a frame); only the Live tail test sleeps to
   wait out the 500 ms wall-clock tail timer. */
#include "netplay.h"

extern "C" {
#include "netplay_wire.h" /* the route type; it carries winsock, so first */
}

#include "d3d8_adapter.h"
#include "d3d_vblank.h"
#include "dsound_buffer_adapter.h"
#include "fiber_adapter.h"
#include "game_state.h"
#include "input_host_win32.h"
#include "netplay_session.h"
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
#include "live_fight_rules.h"
#include "live_session.h"
#include "live_transport.h"
#include "live_xapi.h"
#include "stop_report.h"
}

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <thread>
#include <vector>

static int failures;

#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            std::fprintf(stderr, "netplay_session_test: %s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

/* --- fake guest and runner boundaries ----------------------------------- */

static std::uint8_t *ram;
static std::size_t ramSize = RECOMP_XBOX_RAM_SIZE;

// The guest's own state the fake frames fold the other player's pads into (g_game_state in the kept hash range).
constexpr std::uint32_t accAddress = 0x00864000u;
constexpr std::uint32_t modeAddress = 0x008a56d0u; // game mode 5 is a fight

struct Stop {
    std::string id;
};
struct Hang {};

static unsigned stops;
static std::chrono::steady_clock::time_point frameStarted;

// Thrown from C++ helpers: MSVC warns about a throw inside an extern "C" body.
[[noreturn]] static void raiseStop(const char *text)
{
    ++stops;
    throw Stop{text};
}

[[noreturn]] static void raiseHang()
{
    throw Hang{};
}

extern "C" void recomp_stop(int, const char *format, ...)
{
    char text[128];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    raiseStop(text);
}

std::uint8_t *recomp_memory(std::uint32_t address, std::size_t width)
{
    if (static_cast<std::size_t>(address) + width > ramSize) {
        std::fprintf(stderr, "netplay_session_test: guest address %08x+%zu is outside the fake RAM\n", address, width);
        std::abort();
    }
    return ram + address;
}

static RecompFiberModel fiberModel;
const RecompFiberModel *recomp_fiber_adapter_model(void) { return &fiberModel; }

void (*recomp_d3d_frame_boundary_hook)(std::uint32_t);
void (*recomp_kernel_profile_mutation_hook)(void);
bool recomp_kernel_file_state_lost(void) { return false; }
static bool profileFilesOpen;
bool recomp_kernel_profile_files_open(void) { return profileFilesOpen; }
// The dump only runs for RECOMP_ROLLBACK_DUMP, which the tests leave unset.
void recomp_synctest_mask_ignored(std::uint8_t *, std::size_t) {}
std::uint32_t recomp_d3d8_swap_caller(void) { return 0x1000u; }

static bool presentSuppressed, gpuSuppressed, outputSuppressed, saveWaits;
static std::uint32_t voiceFrame;
static bool voiceReplaying;
static unsigned overlays;

void recomp_d3d8_set_present_suppressed(bool on) { presentSuppressed = on; }
void recomp_d3d8_set_gpu_work_suppressed(bool on) { gpuSuppressed = on; }
void recomp_d3d8_set_save_waits_for_visibility(bool on) { saveWaits = on; }
void recomp_dsound_buffer_set_output_suppressed(bool on) { outputSuppressed = on; }
void recomp_hit_voice_set_rollback_frame(std::uint32_t frame, bool replaying)
{
    voiceFrame = frame;
    voiceReplaying = replaying;
}

static unsigned sleepCalls;
// Spinning here is the pacing wait; a frame that never becomes ready is a hang, not a 15 s timeout.
void recomp_d3d_sleep_until(long long)
{
    ++sleepCalls;
    if (std::chrono::steady_clock::now() - frameStarted > std::chrono::seconds(5)) raiseHang();
}

static bool frameClock;
bool recomp_xapi_frame_clock_enabled(void) { return frameClock; }

void recomp_d3d8_present_overlay(void (*draw)(const RecompD3dPresenterTarget *target))
{
    ++overlays;
    draw(nullptr);
}
void recomp_overlay_rect(float, float, float, float, std::uint32_t) {}
float recomp_overlay_text(float, float, float, std::uint32_t, const char *) { return 0.0f; }
float recomp_overlay_text_width(const char *, float) { return 0.0f; }
void recomp_overlay_submit(const RecompD3dPresenterTarget *, float) {}
float recomp_overlay_display_aspect(void) { return 4.0f / 3.0f; }

struct Vibration {
    std::uint32_t port;
    std::uint16_t left, right;
};
static std::vector<Vibration> vibrations;
void recomp_input_host_set_vibration(std::uint32_t port, std::uint16_t left, std::uint16_t right)
{
    vibrations.push_back({port, left, right});
}
static unsigned hostSampleCalls;
static std::uint32_t hostSamplePort;
static std::uint16_t hostSampleButtons;
bool recomp_input_host_sample(std::uint32_t port, RecompInputGamepad *gamepad)
{
    ++hostSampleCalls;
    hostSamplePort = port;
    if (gamepad != nullptr) {
        *gamepad = RecompInputGamepad{};
        gamepad->buttons = hostSampleButtons;
    }
    return true;
}
bool recomp_input_pulse_source_sample(RecompInputPulseSource *, RecompInputGamepad *) { return false; }

static bool roundLive = true;
bool recomp_game_in_fight(void) { return ram[modeAddress] == 5u; }
bool recomp_game_round_live(void) { return roundLive; }
static bool saveOverlay;
bool recomp_game_live_overlay_saves(void) { return saveOverlay; }
static std::uint32_t activePad;
std::uint32_t recomp_game_active_pad(void) { return activePad; }
static RecompGameLiveLeave leaveAction = {RECOMP_GAME_LIVE_LEAVE_NONE, 0u, 0u};
static std::uint32_t leaveActionIna;
RecompGameLiveLeave recomp_game_live_leave_action(std::uint32_t opponent_ina)
{
    leaveActionIna = opponent_ina;
    return leaveAction;
}

static bool pairOk = true;
static std::uint32_t pairLocal = 0x0100000au; // network order: 10.0.0.1
static unsigned pairCalls;
bool recomp_game_live_fight_pair(std::uint32_t *local, std::uint32_t *opponent)
{
    ++pairCalls;
    if (!pairOk) return false;
    if (local != nullptr) *local = pairLocal;
    if (opponent != nullptr) *opponent = 0u;
    return true;
}
void recomp_game_live_screen(RecompGameLiveScreen *screen) { *screen = RecompGameLiveScreen{}; }
const char *recomp_game_live_page_name(std::int32_t) { return "none"; }

static unsigned lockstepStops;
void recomp_live_stop_lockstep(void) { ++lockstepStops; }
static unsigned batchResets;
void recomp_live_reset_lockstep_batch(void) { ++batchResets; }
RecompLiveSeedInputs recomp_live_seed_inputs(void) { return RecompLiveSeedInputs{}; }

// The Live client and pump only run through start_live and on_swap, which these tests leave idle.
const RecompLiveBackend *recomp_live_client_start(const char *, const char *) { return nullptr; }
void recomp_live_client_stop(void) {}
void recomp_live_backend_set(const RecompLiveBackend *) {}
void recomp_live_pump(std::uint64_t) {}
static std::vector<std::uint32_t> xapiRewinds;
void recomp_live_xapi_rollback_rewind(std::uint32_t first_replayed_frame)
{
    xapiRewinds.push_back(first_replayed_frame);
}
void recomp_live_transport_pump(std::uint64_t) {}
static bool relayOn = false;
bool recomp_live_transport_relay(std::uint32_t) { return relayOn; }

/* --- the transport's rollback route, in memory --------------------------- */

using Packet = std::vector<std::uint8_t>;
static std::deque<Packet> inbox;   // what the other player sent
static std::vector<Packet> outbox; // what this side sent
static RecompNetplay *boundNet;
static bool bindOk = true;
static unsigned binds, unbinds, sessionBegins, sessionEnds;
struct PlayerLeave {
    std::uint32_t virtualIna;
    std::uint64_t xuid;
};
static std::vector<PlayerLeave> playerLeaves;
static std::vector<PlayerLeave> hostNotifies;

/* The socket is readable when a packet waits in the inbox. A wait runs `arrival` once
   first when set, so a test can have the other player's packet arrive mid-wait. */
static unsigned waitReadableCalls;
static void (*arrival)();
bool recomp_live_transport_wait_readable(unsigned)
{
    ++waitReadableCalls;
    if (arrival != nullptr) {
        void (*arrive)() = arrival;
        arrival = nullptr;
        arrive();
    }
    return !inbox.empty();
}

static void routeSend(const RecompNetplay *, const std::uint8_t *packet, std::size_t size)
{
    outbox.emplace_back(packet, packet + size);
}

static int routeReceive(RecompNetplay *net, std::uint8_t *packet, std::size_t capacity, RecompNetAddr *from)
{
    if (inbox.empty()) return -1;
    const Packet next = std::move(inbox.front());
    inbox.pop_front();
    *from = net->peer;
    const std::size_t size = next.size() < capacity ? next.size() : capacity;
    std::memcpy(packet, next.data(), size);
    return static_cast<int>(size);
}

bool recomp_live_transport_bind_rollback(std::uint32_t opponent_ina, RecompNetplay *net)
{
    ++binds;
    if (!bindOk) return false;
    static const RecompNetplayRoute route = {routeSend, routeReceive};
    net->peer = recomp_net_addr_from_ipv4(opponent_ina, 0x3412u);
    boundNet = net;
    return netplay_set_route(net, &route);
}

void recomp_live_transport_unbind_rollback(void)
{
    ++unbinds;
    if (boundNet != nullptr) netplay_set_route(boundNet, nullptr);
}
void recomp_live_transport_session_begin(void) { ++sessionBegins; }
void recomp_live_transport_session_end(void) { ++sessionEnds; }
void recomp_live_transport_frame_begin(void) {}
void recomp_live_transport_session_player_left(std::uint32_t virtual_ina, std::uint64_t xuid)
{
    playerLeaves.push_back({virtual_ina, xuid});
}
void recomp_live_transport_notify_host_player_left(std::uint32_t target_ina, std::uint64_t xuid)
{
    hostNotifies.push_back({target_ina, xuid});
}

/* --- the other player ---------------------------------------------------- */

constexpr std::uint16_t neutral = 0x1u;

// The other player's pad for a frame: the button the whole match holds, unless a test changes it.
static std::map<std::uint32_t, std::uint16_t> remoteChanges;
static std::uint16_t remoteButtons(std::uint32_t frame)
{
    const auto changed = remoteChanges.find(frame);
    return changed != remoteChanges.end() ? changed->second : neutral;
}

struct Peer {
    RecompNetplay net;
    RecompRollbackSession session;
    std::uint32_t acks = 0u;

    void reset()
    {
        std::memset(&net, 0, sizeof net);
        recomp_rollback_init(&session, 0u);
        session.frame = 100u; // ahead of this side, so frame sync never holds it back
        acks = 0u;
    }
    // Makes the other player's pads for frames [0, count) known.
    void know(std::uint32_t count)
    {
        for (; session.local_count < count; ++session.local_count) {
            RecompInputGamepad pad{};
            pad.buttons = remoteButtons(session.local_count);
            session.local[session.local_count % RECOMP_ROLLBACK_HISTORY] = pad;
        }
    }
    // Queues a packet with every known pad. check, when nonzero, is the newest desync check it carries.
    void send(std::uint32_t checkFrame = 0u, std::uint64_t checkHash = 0u)
    {
        session.remote_count = acks;
        if (checkFrame != 0u) recomp_netplay_add_check(&net, checkFrame, checkHash);
        Packet packet(RECOMP_NETPLAY_MAX_PACKET);
        packet.resize(recomp_netplay_encode(&net, &session, 0, packet.data()));
        inbox.push_back(std::move(packet));
    }
    // reason, when nonzero, rides as the 5th byte of a failed session's goodbye.
    void goodbye(std::uint32_t magic = GOODBYE_MAGIC, std::uint8_t reason = 0u)
    {
        Packet packet(reason != 0u ? 5 : 4);
        put32(packet.data(), magic);
        if (reason != 0u) packet[4] = reason;
        inbox.push_back(std::move(packet));
    }
};
static Peer peer;

// The pads this side has sent so far: the newest packet's first pad and count.
static std::uint32_t sentPads()
{
    for (auto it = outbox.rbegin(); it != outbox.rend(); ++it)
        if (it->size() >= RECOMP_NETPLAY_HEADER_BYTES && get32(it->data()) == MAGIC)
            return get32(it->data() + 16) + (*it)[20];
    return 0u;
}

// The pad this side sent for a frame, read from its newest packet that holds it.
static bool sentPad(std::uint32_t frame, std::uint16_t *buttons)
{
    for (auto it = outbox.rbegin(); it != outbox.rend(); ++it) {
        if (it->size() < RECOMP_NETPLAY_HEADER_BYTES || get32(it->data()) != MAGIC) continue;
        const std::uint32_t first = get32(it->data() + 16), count = (*it)[20];
        if (frame < first || frame >= first + count) continue;
        std::uint32_t offset = frame - first;
        for (std::size_t at = RECOMP_NETPLAY_HEADER_BYTES; at + RECOMP_NETPLAY_RUN_BYTES <= it->size();
             at += RECOMP_NETPLAY_RUN_BYTES) {
            const std::uint32_t run = (*it)[at];
            if (run == 0u) break;
            if (offset < run) {
                *buttons = get16(it->data() + at + 1u);
                return true;
            }
            offset -= run;
        }
    }
    return false;
}

static unsigned goodbyesSent()
{
    unsigned count = 0u;
    for (const Packet &packet : outbox)
        if (packet.size() == 4u && get32(packet.data()) == GOODBYE_MAGIC) ++count;
    return count;
}

// How many per-span hashes packets this side sent, and the newest one's frame.
static unsigned spansSent(std::uint32_t *frame = nullptr)
{
    unsigned count = 0u;
    for (const Packet &packet : outbox) {
        if (packet.size() != RECOMP_NETPLAY_SPANS_BYTES || get32(packet.data()) != SPANS_MAGIC) continue;
        ++count;
        if (frame != nullptr) *frame = get32(packet.data() + 4);
    }
    return count;
}

static unsigned endedSent()
{
    unsigned count = 0u;
    for (const Packet &packet : outbox)
        if (packet.size() == 4u && get32(packet.data()) == ENDED_MAGIC) ++count;
    return count;
}

// The reason byte of the newest 5-byte failed-session goodbye, or 0 when none was sent.
static std::uint8_t endedReason()
{
    for (auto it = outbox.rbegin(); it != outbox.rend(); ++it)
        if (it->size() == 5u && get32(it->data()) == ENDED_MAGIC) return (*it)[4];
    return 0u;
}

/* --- driving the session -------------------------------------------------- */

struct Frame {
    bool ran;             // the hook ran a frame; false when the session ended or never started
    std::uint32_t number; // the session frame that ran
    bool present, gpu, output, hidden;
    std::uint64_t hash;   // the fight ranges of guest RAM as the frame started
};

static std::uint32_t swapCounter;
static std::vector<Frame> frames;

static std::uint64_t fightHash()
{
    const RecompRamRange *kept, *own;
    std::size_t keptCount, ownCount;
    recomp_live_hash_spans(&kept, &keptCount, &own, &ownCount);
    std::uint64_t hash = 0u;
    CHECK(recomp_snapshots_hash_ranges(ram, ramSize, kept, keptCount, own, ownCount, &hash));
    return hash;
}

static std::uint32_t &acc()
{
    return *reinterpret_cast<std::uint32_t *>(ram + accAddress);
}

// What the guest's state holds after the frames [0, count) ran with the other player's true pads.
static std::uint32_t expectedAcc(std::uint32_t count)
{
    std::uint32_t value = 0u;
    for (std::uint32_t frame = 0u; frame < count; ++frame) value = value * 31u + remoteButtons(frame) + frame;
    return value;
}

/* One Present: the runner's frame-boundary hook, then the frame the guest runs with the pads the session chose. */
static Frame runFrame()
{
    frameStarted = std::chrono::steady_clock::now();
    recomp_d3d_frame_boundary_hook(swapCounter++);
    Frame frame{};
    frame.present = presentSuppressed;
    frame.gpu = gpuSuppressed;
    frame.output = outputSuppressed;
    frame.hidden = recomp_live_rollback_hidden();
    if (recomp_live_rollback_active()) {
        frame.ran = true;
        frame.number = recomp_live_rollback_frame() - 1u;
        frame.hash = fightHash();
        RecompInputGamepad local{}, remote{};
        bool present = false;
        // The active guest port is this side's pad and the spare port the other player's, whichever player this is.
        // Loopback's local port is empty, and its tests read the ports themselves.
        if (recomp_netplay_session_live()) {
            const std::uint32_t localPort = activePad;
            const std::uint32_t remotePort = localPort == 0u ? 1u : 0u;
            CHECK(recomp_netplay_session_pad(localPort, &local, &present) && present);
            CHECK(recomp_netplay_session_pad(remotePort, &remote, &present) && present);
            acc() = acc() * 31u + remote.buttons + frame.number;
        }
    }
    frames.push_back(frame);
    return frame;
}

static void runFrames(unsigned count)
{
    for (unsigned i = 0u; i < count; ++i) runFrame();
}

static void resetWorld()
{
    std::memset(ram, 0, ramSize);
    ram[modeAddress] = 5u; // a fight
    roundLive = true;
    saveOverlay = false;
    profileFilesOpen = false;
    activePad = 0u;
    leaveAction = {RECOMP_GAME_LIVE_LEAVE_NONE, 0u, 0u};
    leaveActionIna = 0u;
    hostSampleCalls = 0u;
    hostSamplePort = UINT32_MAX;
    hostSampleButtons = 0u;
    pairOk = true;
    pairLocal = 0x0100000au;
    bindOk = true;
    presentSuppressed = gpuSuppressed = outputSuppressed = false;
    inbox.clear();
    outbox.clear();
    vibrations.clear();
    playerLeaves.clear();
    hostNotifies.clear();
    frames.clear();
    remoteChanges.clear();
    peer.reset();
    stops = 0u;
    lockstepStops = 0u;
    batchResets = 0u;
    binds = unbinds = sessionBegins = sessionEnds = 0u;
    pairCalls = 0u;
    arrival = nullptr;
}

// A round start naming opponent 10.0.0.2: this side (10.0.0.1) is player 0.
constexpr std::uint32_t opponentIna = 0x0200000au;

static bool startSession()
{
    recomp_live_round_started(opponentIna);
    const Frame first = runFrame();
    return first.ran;
}

static RecompNetplayStatsSample stats()
{
    RecompNetplayStatsSample sample;
    recomp_netplay_session_stats(&sample);
    return sample;
}

// RECOMP_ROLLBACK_DELAY for the next session; null unsets it.
static void setRollbackDelayEnv(const char *value)
{
#ifdef _WIN32
    _putenv_s("RECOMP_ROLLBACK_DELAY", value != nullptr ? value : "");
#else
    if (value != nullptr) setenv("RECOMP_ROLLBACK_DELAY", value, 1);
    else unsetenv("RECOMP_ROLLBACK_DELAY");
#endif
}

/* The ring keeps a save per frame that started without the other player's pad
   (netplay_session.cpp saveFrame); load fails, with nothing changed, for a
   frame it holds none for. A load that succeeds rewinds guest RAM, so a test
   probes last. */
static bool ringHolds(std::uint32_t frame)
{
    return recomp_rollback_ring_load(frame);
}

/* --- desync spans --------------------------------------------------------- */

static RecompNetplaySessionHost testHost;
static const std::filesystem::path dumpFolder = std::filesystem::temp_directory_path() /
    ("doa2u-netplay-session-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));

// Desync spans go to an empty dumpFolder until dumpsWritten; other tests write none.
static void collectDumps()
{
    std::error_code error;
    std::filesystem::remove_all(dumpFolder, error);
    testHost.logs = dumpFolder;
    recomp_netplay_session_init(testHost);
}

static std::vector<std::filesystem::path> dumpsWritten()
{
    testHost.logs.clear();
    recomp_netplay_session_init(testHost);
    std::vector<std::filesystem::path> files;
    std::error_code error;
    for (const auto &entry : std::filesystem::directory_iterator(dumpFolder, error)) files.push_back(entry.path());
    return files;
}

struct DumpHeader {
    bool ok = false;
    std::uint32_t reason = 0u, player = 0u, current = 0u, compared = 0u, peerFrame = 0u, records = 0u;
    std::uint64_t local = 0u, peerHash = 0u;
};

// Header check for session integration; full D2DS format/rehash/wraparound tests live in netplay_desync_dump_test.cpp.
static DumpHeader readDumpHeader(const std::filesystem::path &path)
{
    DumpHeader out;
    std::ifstream in(path, std::ios::binary);
    std::uint8_t head[128]{};
    in.read(reinterpret_cast<char *>(head), sizeof head);
    if (in.gcount() < 120) return out;
    std::size_t at = 0u;
    const auto u32 = [&](std::uint32_t &v) { std::memcpy(&v, head + at, 4u); at += 4u; };
    const auto u64 = [&](std::uint64_t &v) { std::memcpy(&v, head + at, 8u); at += 8u; };
    std::uint32_t version = 0u, rollbacks = 0u, keptCount = 0u, ownCount = 0u;
    if (std::memcmp(head, "D2DS", 4u) != 0) return out;
    at = 4u;
    u32(version); u32(out.reason); u32(out.player); u32(out.current); u32(out.compared);
    u64(out.local); u32(out.peerFrame); u64(out.peerHash); u32(rollbacks);
    at += 64u; // build digest
    u32(keptCount); u32(ownCount); u32(out.records);
    out.ok = version == 1u && keptCount > 0u;
    return out;
}

static DumpHeader checkOneDump(std::uint32_t expectedRecords, std::uint32_t expectedPlayer = 0u)
{
    const std::vector<std::filesystem::path> files = dumpsWritten();
    CHECK(files.size() == 1u);
    if (files.size() != 1u) return DumpHeader{};
    const std::string name = files[0].filename().string();
    CHECK(name.rfind("desync-", 0) == 0 && name.size() > 4u && name.substr(name.size() - 4u) == ".bin");
    const DumpHeader head = readDumpHeader(files[0]);
    CHECK(head.ok && head.player == expectedPlayer && head.records == expectedRecords);
    std::error_code error;
    std::filesystem::remove_all(dumpFolder, error);
    return head;
}

/* --- the tests ------------------------------------------------------------ */

static void ends()
{
    // Every test leaves the session over, so the next one starts a clean round.
    CHECK(!recomp_live_rollback_active());
    CHECK(!presentSuppressed && !gpuSuppressed && !outputSuppressed);
}

static void testStartFailures()
{
    resetWorld();
    // No opponent named: nothing is asked of the game or the transport.
    recomp_live_round_started(0u);
    CHECK(pairCalls == 0u && binds == 0u);
    CHECK(!runFrame().ran && !recomp_live_rollback_active());

    // The game cannot name the local fighter: no route, no session.
    pairOk = false;
    pairLocal = 0x0900000au; // would be player 1 against opponentIna, if read from a stale call
    recomp_live_round_started(opponentIna);
    CHECK(pairCalls == 1u && binds == 0u);
    CHECK(!runFrame().ran);
    CHECK(sessionBegins == 0u);

    // A fighter pair without a route to the opponent keeps the game's own lockstep.
    pairOk = true;
    bindOk = false;
    recomp_live_round_started(opponentIna);
    CHECK(binds == 1u);
    CHECK(!runFrame().ran && sessionBegins == 0u);

    // Not in Live mode: a round start is the game's own business.
    recomp_netplay_session_set_live(false);
    recomp_live_round_started(opponentIna);
    CHECK(pairCalls == 2u && binds == 1u);
    recomp_netplay_session_set_live(true);
    CHECK(recomp_netplay_session_live());

    // Neither a failed start nor an idle frame hands the guest a pad.
    RecompInputGamepad pad{};
    bool present = true;
    CHECK(!recomp_netplay_session_pad(0u, &pad, &present));
    ends();
}

/* The round start resumes the fight tasks, which step once before the frame boundary
   that starts the session: the pads, hurtbox slots and spectator view are clear by then. */
static void testRoundStartClearsPadsBeforeSession()
{
    resetWorld();
    constexpr std::uint32_t marks[] = {
        0x00a94a70u,                      // port 0's buttons
        0x00a94a70u + 3u * 0x30u + 0x2cu, // port 3's hold count
        0x00a94a70u + 5u * 0x30u,         // session slot 5
        0x00a94a70u + 6u * 0x30u + 0x28u, // session slot 6's key-repeat latch
        0x0087d260u,                      // player 0's pad copy
        0x0087d260u + 3u * 0x30u + 0x2fu, // player 3's pad copy
        0x0087a948u, 0x00878310u, 0x00877f00u, 0x0087ad80u, // hurtbox slots
        0x00875c10u,                      // g_spectator_view_mode
    };
    for (const std::uint32_t at : marks) ram[at] = 0xa5u;

    // No route: the game keeps its lockstep and its pads.
    bindOk = false;
    recomp_live_round_started(opponentIna);
    for (const std::uint32_t at : marks) CHECK(ram[at] == 0xa5u);

    bindOk = true;
    recomp_live_round_started(opponentIna);
    CHECK(!recomp_live_rollback_active());
    for (const std::uint32_t at : marks) CHECK(ram[at] == 0u);

    peer.know(30u);
    peer.send();
    CHECK(runFrame().ran);
    peer.goodbye();
    CHECK(!runFrame().ran);
    ends();
}

static void testConfirmedCheckFrameSkipsSave()
{
    resetWorld();
    // The other player's pads through frame 59 are already here, so every frame is confirmed as it starts.
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    CHECK(sessionBegins == 1u && binds == 1u);
    // Both sides start the RNG reseed's lockstep batch from 0.
    CHECK(batchResets == 1u);
    CHECK(recomp_live_rollback_active());
    CHECK(stats().active && stats().window == 0u);

    while (recomp_live_rollback_frame() < 31u) runFrame();
    // Frame 30 started: the check hash is of live RAM, as the frame started, and confirmed at once.
    const std::uint64_t mine = frames[30].hash;
    CHECK(frames[30].ran && frames[30].number == 30u);
    peer.send(30u, mine);
    runFrames(2u);
    CHECK(recomp_live_rollback_active()); // the other player's matching hash ends nothing
    // Frame 1's check, then frame 30's.
    CHECK(boundNet != nullptr && boundNet->check_count == 2u);
    CHECK(boundNet->check_frames[0] == 1u && boundNet->check_hashes[0] == frames[1].hash);
    CHECK(boundNet->check_frames[1] == 30u && boundNet->check_hashes[1] == mine);
    CHECK(boundNet->peer_check_frame == 30u && boundNet->peer_check_hash == mine);
    CHECK(stops == 0u && spansSent() == 0u);

    // No frame started without the other player's pad, so the ring holds no save at all.
    for (std::uint32_t frame : {0u, 9u, 10u, 29u, 30u, 31u}) CHECK(!ringHolds(frame));
    CHECK(acc() == expectedAcc(33u));

    // The window opened at frame 10.
    CHECK(stats().window == RECOMP_ROLLBACK_WINDOW);
    peer.goodbye();
    runFrame();
    ends();
}

static void testMispredictionRewind()
{
    resetWorld();
    // Pads through frame 11 are here. Frames 12 on start without the other player's pad and run on a guess.
    remoteChanges[12u] = 0x2u;
    peer.know(12u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 16u) runFrame();
    CHECK(frames.size() == 16u);
    for (const Frame &frame : frames) {
        CHECK(!frame.hidden && !frame.present && !frame.gpu && !frame.output);
        CHECK(!voiceReplaying);
    }
    // Frames 12..15 saved, 11 and before did not.
    CHECK(!ringHolds(11u));
    CHECK(stats().window == RECOMP_ROLLBACK_WINDOW && stats().rewinds == 0u);
    // A shown frame forwards only this side's rumble: player 0 is port 0.
    recomp_netplay_session_set_vibration(0u, 100u, 200u);
    recomp_netplay_session_set_vibration(1u, 300u, 400u);
    CHECK(vibrations.size() == 1u && vibrations[0].port == 0u && vibrations[0].left == 100u && vibrations[0].right == 200u);

    // The other player's real pads arrive: frame 12 differed from the guess.
    peer.know(60u);
    peer.send();
    const std::size_t before = frames.size();
    for (unsigned i = 0u; i < 4u; ++i) {
        const Frame frame = runFrame();
        // Frames 12..15 run again, hidden from the player and the speakers.
        CHECK(frame.ran && frame.number == 12u + i);
        CHECK(frame.hidden && frame.present && frame.gpu && frame.output);
        CHECK(recomp_live_rollback_hidden() && voiceReplaying && voiceFrame == 12u + i);
        // Hidden motor writes wait: the run's last write is the one the pad shows, and the peer's port never is.
        const std::uint16_t motor = static_cast<std::uint16_t>(1u + i);
        vibrations.clear();
        recomp_netplay_session_set_vibration(0u, motor, motor);
        recomp_netplay_session_set_vibration(1u, 50u, 50u);
        CHECK(vibrations.empty());
    }
    CHECK(stats().rewinds == 1u && stats().rewound == 4u);
    // The next frame is new and shown again.
    const Frame shown = runFrame();
    CHECK(shown.ran && shown.number == 16u);
    CHECK(!shown.hidden && !shown.present && !shown.gpu && !shown.output);
    CHECK(!voiceReplaying && voiceFrame == 16u);
    CHECK(vibrations.size() == 1u && vibrations[0].port == 0u && vibrations[0].left == 4u && vibrations[0].right == 4u);
    vibrations.clear();
    recomp_netplay_session_set_vibration(0u, 7u, 8u);
    CHECK(vibrations.size() == 1u && vibrations[0].left == 7u && vibrations[0].right == 8u);
    CHECK(frames.size() == before + 5u);

    // The rewound frames ran again with the real pad: the guest's state is what it would have been.
    CHECK(acc() == expectedAcc(17u));
    peer.goodbye();
    runFrame();
    ends();
}

// A save-writing Live page (voice or volume settings) over the fight closes the window; closing it reopens it.
static void testSaveOverlayClosesWindow()
{
    resetWorld();
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 14u) runFrame();
    CHECK(stats().window == RECOMP_ROLLBACK_WINDOW);

    // voice_settings or volume_settings opens: lockstep from the next frame on.
    saveOverlay = true;
    runFrames(3u);
    CHECK(stats().window == 0u);
    CHECK(recomp_live_rollback_active());
    // Still open many frames later, as when the player backs out: the save is on a confirmed frame.
    runFrames(10u);
    CHECK(stats().window == 0u);

    // A page that writes nothing (friend_list, recent_player_list) leaves the window open.
    saveOverlay = false;
    runFrames(2u);
    CHECK(stats().window == RECOMP_ROLLBACK_WINDOW);
    CHECK(stops == 0u);
    peer.goodbye();
    runFrame();
    ends();
}

// An open profile or save file (a rematch's ups.dat) closes the window; closing it reopens it.
static void testProfileFileClosesWindow()
{
    resetWorld();
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 14u) runFrame();
    CHECK(stats().window == RECOMP_ROLLBACK_WINDOW);
    profileFilesOpen = true;
    runFrames(3u);
    CHECK(stats().window == 0u && recomp_live_rollback_active());
    profileFilesOpen = false;
    runFrames(2u);
    CHECK(stats().window == RECOMP_ROLLBACK_WINDOW);
    CHECK(stops == 0u);
    peer.goodbye();
    runFrame();
    ends();
}

// A profile write on a frame the other player's pads proved wrong hands the fight back to the game.
static void testSaveOnMispredictedFrameHandsBack()
{
    resetWorld();
    // Pads through frame 11 are here; frame 12 differs from the guess, and frames 12..15 run on it.
    remoteChanges[12u] = 0x2u;
    peer.know(12u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 16u) runFrame();
    CHECK(stats().window == RECOMP_ROLLBACK_WINDOW);

    // The real pads arrive while the save waits; the frame was wrong, so no runner stop, only a hand-back.
    peer.know(60u);
    peer.send();
    const unsigned endsBefore = sessionEnds;
    recomp_kernel_profile_mutation_hook();
    CHECK(stops == 0u);
    CHECK(recomp_live_rollback_active()); // the session ends at the next frame boundary
    const unsigned endedNotices = endedSent();
    CHECK(endedNotices >= 1u && goodbyesSent() == 0u);
    CHECK(endedReason() == 1u + RECOMP_LIVE_END_SAVE);
    // A second write in the same frame neither waits nor tells the other player again.
    recomp_kernel_profile_mutation_hook();
    CHECK(stops == 0u && endedSent() == endedNotices && goodbyesSent() == 0u);

    const Frame ended = runFrame();
    CHECK(!ended.ran && stops == 0u);
    CHECK(!recomp_live_rollback_active() && !stats().active && stats().fallback == RECOMP_NETPLAY_STATS_FALLBACK);
    CHECK(sessionEnds == endsBefore + 1u);
    CHECK(playerLeaves.empty()); // the other player is still connected
    CHECK(!presentSuppressed && !gpuSuppressed && !outputSuppressed);
    // Starting a new round clears the previous round's fallback HUD state right away,
    // even if the new round cannot bind a rollback route.
    bindOk = false;
    recomp_live_round_started(opponentIna);
    CHECK(stats().fallback == RECOMP_NETPLAY_STATS_NONE);
    bindOk = true;
    ends();
}

// A profile write on a frame whose pads all came true changes nothing.
static void testSaveOnConfirmedFrameGoesAhead()
{
    resetWorld();
    peer.know(12u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 16u) runFrame();
    peer.know(60u);
    peer.send();
    recomp_kernel_profile_mutation_hook();
    CHECK(stops == 0u && goodbyesSent() == 0u);
    CHECK(recomp_live_rollback_active());
    runFrame();
    CHECK(recomp_live_rollback_active());
    peer.goodbye();
    runFrame();
    ends();
}

// Only the generated local pads set bits below 0x10, so this marks the other player's pad.
constexpr std::uint16_t remoteMarker = 0x0200u;

/* A Live fight as the player the opponent's address makes this side. As on the Xbox, guest
   port 0 is this side's own controller and port 1 the opponent's, whichever player it is: the
   game's pause menu and rumble read port 0 alone, so neither reaches the other console. */
static void checkLivePortRouting(std::uint32_t localIna)
{
    resetWorld();
    pairLocal = localIna;
    for (std::uint32_t frame = 0u; frame < 60u; ++frame) remoteChanges[frame] = remoteMarker;
    peer.know(60u);
    peer.send();
    CHECK(startSession());

    RecompInputGamepad pad{};
    bool present = false;
    const auto checkPorts = [&](std::uint32_t frame) {
        std::uint16_t sent = 0u;
        CHECK(sentPad(frame, &sent));
        CHECK(sent != remoteMarker);
        CHECK(recomp_netplay_session_pad(0u, &pad, &present) && present);
        CHECK(pad.buttons == sent); // this side's pad, which the other player gets too
        CHECK(recomp_netplay_session_pad(1u, &pad, &present) && present);
        CHECK(pad.buttons == remoteMarker); // the other player's
    };
    checkPorts(0u); // the frame startSession ran
    for (unsigned i = 0u; i < 12u; ++i) {
        const Frame frame = runFrame();
        CHECK(frame.ran);
        checkPorts(frame.number);
    }
    // The other ports are hidden from the guest.
    for (std::uint32_t port = 2u; port < 4u; ++port) {
        present = true;
        pad.buttons = 0x55u;
        CHECK(recomp_netplay_session_pad(port, &pad, &present) && !present);
    }
    // Port 0 reaches the host pad, as the host's port 0; the opponent's port 1 and the rest stay silent.
    vibrations.clear();
    recomp_netplay_session_set_vibration(1u, 1u, 2u);
    recomp_netplay_session_set_vibration(2u, 1u, 2u);
    CHECK(vibrations.empty());
    recomp_netplay_session_set_vibration(0u, 5u, 6u);
    CHECK(vibrations.size() == 1u && vibrations[0].port == 0u && vibrations[0].left == 5u && vibrations[0].right == 6u);

    peer.goodbye();
    runFrame();
    ends();
    // With no session the runner's own pad and rumble apply.
    present = true;
    CHECK(!recomp_netplay_session_pad(0u, &pad, &present));
    vibrations.clear();
    recomp_netplay_session_set_vibration(3u, 9u, 10u);
    CHECK(vibrations.size() == 1u && vibrations[0].port == 3u);
}

static void testPadAndRumbleRouting()
{
    checkLivePortRouting(0x0100000au); // 10.0.0.1 against 10.0.0.2
    checkLivePortRouting(0x0300000au); // 10.0.0.3 against 10.0.0.2
}

/* A player who entered Live on controller port 2 keeps port 2 as their local pad and
   rumble target, gets the opponent on port 0, and hides ports 1 and 3. */
static void testActivePadNonZero()
{
    for (const std::uint32_t localIna : {0x0100000au, 0x0300000au}) {
        resetWorld();
        activePad = 2u;
        pairLocal = localIna;
        for (std::uint32_t frame = 0u; frame < 60u; ++frame) remoteChanges[frame] = remoteMarker;
        peer.know(60u);
        peer.send();
        CHECK(startSession());

        RecompInputGamepad pad{};
        bool present = false;
        std::uint16_t sent = 0u;
        CHECK(sentPad(0u, &sent));
        CHECK(recomp_netplay_session_pad(2u, &pad, &present) && present && pad.buttons == sent);
        CHECK(recomp_netplay_session_pad(0u, &pad, &present) && present && pad.buttons == remoteMarker);
        for (const std::uint32_t hiddenPort : {1u, 3u}) {
            present = true;
            CHECK(recomp_netplay_session_pad(hiddenPort, &pad, &present) && !present);
        }

        vibrations.clear();
        for (const std::uint32_t silentPort : {0u, 1u, 3u})
            recomp_netplay_session_set_vibration(silentPort, 10u, 20u);
        CHECK(vibrations.empty());
        recomp_netplay_session_set_vibration(2u, 7u, 8u);
        CHECK(vibrations.size() == 1u && vibrations[0].port == 2u && vibrations[0].left == 7u &&
            vibrations[0].right == 8u);

        peer.goodbye();
        runFrame();
        ends();
    }

    // Without scripted input, a non-zero active pad samples that host controller port directly.
    resetWorld();
    activePad = 2u;
    hostSampleButtons = 0x0010u;
    RecompNetplaySessionHost nonScripted{};
    nonScripted.scriptedInput = false;
    nonScripted.guestRam = ram;
    recomp_netplay_session_init(nonScripted);
    peer.know(12u);
    peer.send();
    CHECK(startSession());
    CHECK(hostSampleCalls >= 1u && hostSamplePort == 2u);
    std::uint16_t sent = 0u;
    CHECK(sentPad(0u, &sent) && sent == 0x0010u);
    // Hidden rumble on port 2 flushes to host port 2 at session end.
    remoteChanges[12u] = 0x2u;
    while (recomp_live_rollback_frame() < 16u) runFrame();
    peer.know(60u);
    peer.send();
    runFrames(4u);
    CHECK(recomp_live_rollback_hidden());
    vibrations.clear();
    recomp_netplay_session_set_vibration(2u, 11u, 12u);
    CHECK(vibrations.empty());
    peer.goodbye();
    runFrame();
    CHECK(vibrations.size() == 1u && vibrations[0].port == 2u && vibrations[0].left == 11u &&
        vibrations[0].right == 12u);
    ends();
    nonScripted.scriptedInput = true;
    recomp_netplay_session_init(nonScripted);
}

// A joiner's hidden rerun frames hold the rumble for the port-0 pad too, and its peer's port never rumbles.
static void testPlayerOneHiddenRumble()
{
    resetWorld();
    pairLocal = 0x0300000au; // player 1
    remoteChanges[12u] = 0x2u;
    peer.know(12u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 16u) runFrame();
    xapiRewinds.clear();
    peer.know(60u);
    peer.send();
    runFrames(4u); // frames 12..15 run again, hidden
    CHECK(recomp_live_rollback_hidden());
    CHECK(xapiRewinds.size() == 1u && xapiRewinds[0] == 13u);
    vibrations.clear();
    recomp_netplay_session_set_vibration(0u, 5u, 6u);
    recomp_netplay_session_set_vibration(1u, 50u, 50u);
    CHECK(vibrations.empty());
    const Frame shown = runFrame();
    CHECK(shown.ran && !shown.hidden);
    CHECK(vibrations.size() == 1u && vibrations[0].port == 0u && vibrations[0].left == 5u && vibrations[0].right == 6u);
    peer.goodbye();
    runFrame();
    ends();
}

static void setEnv(const char *name, const char *value)
{
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

/* Loopback is the offline test session: its generated peer sits on port 0 and the local
   player's port 1 stays empty, in both pads and rumble. Live's mapping does not touch it. It runs
   last, since it replaces the process's Live mode. */
static std::uint16_t generatedButtons(std::uint32_t frame)
{
    std::uint32_t x = frame * 2654435761u;
    x ^= x >> 13;
    return static_cast<std::uint16_t>(x & 0x000fu);
}

static void testLoopbackPortsUnchanged()
{
    resetWorld();
    recomp_netplay_session_set_live(false);
    CHECK(!recomp_netplay_session_live());
    setEnv("RECOMP_ROLLBACK", "loopback");
    setEnv("RECOMP_ROLLBACK_START", "0");
    setEnv("RECOMP_ROLLBACK_LAG", "0"); // every generated pad arrives in time
    CHECK(recomp_netplay_session_read_env());
    recomp_netplay_session_install();
    CHECK(!recomp_netplay_session_live() && recomp_netplay_session_enabled());
    runFrame();
    CHECK(recomp_live_rollback_active());
    for (unsigned i = 0u; i < 6u; ++i) {
        const Frame frame = runFrame();
        CHECK(frame.ran);
        RecompInputGamepad pad{};
        bool present = true;
        // The generated peer is port 0; the local player's port 1 is empty.
        CHECK(recomp_netplay_session_pad(0u, &pad, &present) && present);
        CHECK(pad.buttons == generatedButtons(frame.number));
        present = true;
        CHECK(recomp_netplay_session_pad(1u, &pad, &present) && !present);
    }
    // Rumble follows the session's player port, as before.
    vibrations.clear();
    recomp_netplay_session_set_vibration(0u, 1u, 2u);
    CHECK(vibrations.empty());
    recomp_netplay_session_set_vibration(1u, 5u, 6u);
    CHECK(vibrations.size() == 1u && vibrations[0].port == 0u && vibrations[0].left == 5u && vibrations[0].right == 6u);
}

static void testSkipHiddenDrawLive()
{
    resetWorld();
    CHECK(!recomp_live_skip_hidden_draw());
    remoteChanges[12u] = 0x2u;
    peer.know(12u);
    peer.send();
    CHECK(startSession());
    // Visible Live frames never skip pure-draw passes.
    CHECK(!recomp_live_rollback_hidden() && !recomp_live_skip_hidden_draw());
    for (unsigned i = 0u; i < 64u && recomp_live_rollback_frame() < 16u; ++i) {
        const Frame f = runFrame();
        CHECK(f.ran && !f.hidden && !recomp_live_skip_hidden_draw());
    }
    CHECK(recomp_live_rollback_frame() == 16u);
    // Misprediction rewinds to frame 12: hidden rerun frames skip pure draws in Live.
    peer.know(60u);
    peer.send();
    for (unsigned i = 0u; i < 4u; ++i) {
        const Frame f = runFrame();
        CHECK(f.ran && f.hidden && recomp_live_rollback_hidden() && recomp_live_skip_hidden_draw());
    }
    // Back at the frontier: visible again.
    const Frame visible = runFrame();
    CHECK(visible.ran && !visible.hidden && !recomp_live_skip_hidden_draw());
    peer.goodbye();
    runFrame();
    CHECK(!recomp_live_rollback_active() && !recomp_live_skip_hidden_draw());
    ends();
}

/* Runs after testLoopbackPortsUnchanged(), while in Loopback mode. */
static void testSkipHiddenDrawLoopback()
{
    // Default Loopback leaves hidden-draw skipping off so whole-RAM dumps stay bit-exact.
    setEnv("RECOMP_ROLLBACK_LAG", "4");
    setEnv("RECOMP_ROLLBACK_FRAMES", "200");
    setEnv("RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW", "");
    CHECK(recomp_netplay_session_read_env());
    bool sawHiddenDefault = false;
    for (unsigned i = 0u; i < 40u; ++i) {
        const Frame f = runFrame();
        CHECK(f.ran);
        if (f.hidden) {
            CHECK(recomp_live_rollback_hidden());
            CHECK(!recomp_live_skip_hidden_draw());
            sawHiddenDefault = true;
            break;
        }
        CHECK(!recomp_live_skip_hidden_draw());
    }
    CHECK(sawHiddenDefault);

    // RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW=1 enables skipping on Loopback hidden reruns only.
    setEnv("RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW", "1");
    CHECK(recomp_netplay_session_read_env());
    CHECK(recomp_live_rollback_hidden() && recomp_live_skip_hidden_draw());
    bool sawVisible = false;
    for (unsigned i = 0u; i < 16u; ++i) {
        const Frame f = runFrame();
        CHECK(f.ran);
        CHECK(recomp_live_skip_hidden_draw() == f.hidden);
        if (!f.hidden) {
            sawVisible = true;
            break;
        }
    }
    CHECK(sawVisible);
    // Malformed RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW fails loudly instead of silently turning off.
    setEnv("RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW", "true");
    CHECK(!recomp_netplay_session_read_env());
    setEnv("RECOMP_ROLLBACK_SKIP_HIDDEN_DRAW", "");
    CHECK(recomp_netplay_session_read_env());
}

static void testStopBitHandshake()
{
    resetWorld();
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    runFrames(12u);
    CHECK(recomp_live_rollback_frame() == 13u);
    CHECK(lockstepStops == 0u);

    // The game asks its lockstep to stop: the request rides this side's next pad.
    recomp_live_request_stop();
    runFrame(); // frame 13
    std::uint16_t sent = 0u;
    CHECK(sentPad(13u, &sent) && (sent & RECOMP_LIVE_STOP_BUTTON) != 0u);
    for (std::uint32_t frame = 0u; frame < 13u; ++frame) CHECK(sentPad(frame, &sent) && (sent & RECOMP_LIVE_STOP_BUTTON) == 0u);
    // The guest never sees the bit, and its lockstep reset once, at the start of this frame.
    RecompInputGamepad pad{};
    bool present = false;
    for (std::uint32_t port = 0u; port < 2u; ++port) {
        CHECK(recomp_netplay_session_pad(port, &pad, &present) && present);
        CHECK((pad.buttons & RECOMP_LIVE_STOP_BUTTON) == 0u);
    }
    CHECK(lockstepStops == 1u);
    CHECK(recomp_live_rollback_active());

    // The session ends at the next frontier, once the other player holds every pad through the stop frame.
    CHECK(sentPads() == 14u);
    peer.acks = 14u;
    peer.send();
    const unsigned before = sessionEnds;
    const Frame last = runFrame();
    CHECK(!last.ran);
    CHECK(!recomp_live_rollback_active() && !stats().active && stats().fallback == RECOMP_NETPLAY_STATS_NONE);
    CHECK(sessionEnds == before + 1u);
    CHECK(playerLeaves.empty() && goodbyesSent() == 0u && stops == 0u);
    CHECK(lockstepStops == 1u);
    CHECK(!presentSuppressed && !gpuSuppressed && !outputSuppressed);
    CHECK(voiceFrame == UINT32_MAX && !voiceReplaying);

    // The tail repeats the last pads on the frame pump and keeps the route bound.
    const std::size_t sentBefore = outbox.size();
    recomp_netplay_session_on_swap();
    CHECK(outbox.size() > sentBefore);
    CHECK(unbinds == 0u);
    // A stop request outside a session is ignored.
    recomp_live_request_stop();
    ends();
}

// Captures stderr emitted during fn via a temp file so tests can assert log lines without test-only hooks.
template <typename Fn>
static std::string captureStderr(Fn &&fn)
{
    static unsigned captureSeq = 0u;
    const std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("doa2u-netplay-stderr-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
            "-" + std::to_string(++captureSeq) + ".log");
    std::fflush(stderr);
#ifdef _WIN32
    const int saved = _dup(2);
    const int fd = _open(path.string().c_str(), _O_CREAT | _O_TRUNC | _O_WRONLY | _O_BINARY, 0600);
    if (saved >= 0 && fd >= 0) {
        _dup2(fd, 2);
        _close(fd);
    } else {
        if (fd >= 0) _close(fd);
        if (saved >= 0) _close(saved);
        std::fputs("captureStderr: could not redirect stderr\n", stderr);
        fn(); // the code under test still runs; only the log checks fail
        return {};
    }
    fn();
    std::fflush(stderr);
    _dup2(saved, 2);
    _close(saved);
#else
    const int saved = dup(2);
    FILE *file = std::fopen(path.c_str(), "wb");
    if (saved >= 0 && file != nullptr) {
        dup2(fileno(file), 2);
        std::fclose(file);
    } else {
        if (file != nullptr) std::fclose(file);
        if (saved >= 0) close(saved);
        std::fputs("captureStderr: could not redirect stderr\n", stderr);
        fn(); // the code under test still runs; only the log checks fail
        return {};
    }
    fn();
    std::fflush(stderr);
    dup2(saved, 2);
    close(saved);
#endif
    std::ifstream in(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::error_code error;
    std::filesystem::remove(path, error);
    return text;
}

static void testDesyncHandsBack()
{
    resetWorld();
    collectDumps();
    // Non-zero bytes inside own[] must be zeroed in the dumped spans so the file matches what was hashed.
    ram[0x00878390u] = 0x5au;
    ram[0x0087ae02u] = 0xa5u;
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 31u) runFrame();
    const std::uint64_t mine = frames[30].hash;
    // The other player's hash for frame 30 differs from this side's.
    peer.send(30u, mine ^ 1u);
    const unsigned before = sessionEnds;
    const Frame ended = runFrame();
    CHECK(!ended.ran);
    // The runner lives and the game's own Live code continues: both sides were told, nothing stopped.
    CHECK(stops == 0u);
    CHECK(!recomp_live_rollback_active());
    CHECK(endedSent() >= 3u && goodbyesSent() == 0u);
    // This side's per-span hashes of frame 30 went out, so the other side's log names the spans.
    std::uint32_t spanFrame = 0u;
    CHECK(spansSent(&spanFrame) == 3u && spanFrame == 30u);
    CHECK(endedReason() == 1u + RECOMP_LIVE_END_DESYNC);
    CHECK(playerLeaves.empty()); // the other player is still connected
    CHECK(sessionEnds == before + 1u);
    CHECK(!stats().active);
    // Frames 1 and 30 recorded beside the two hashes that differed.
    const DumpHeader dump = checkOneDump(2u);
    CHECK(dump.reason == RECOMP_LIVE_END_DESYNC && dump.compared == 30u && dump.peerFrame == 30u);
    CHECK(dump.local == mine && dump.peerHash == (mine ^ 1u) && dump.current == 31u);
    CHECK(stats().fallback == RECOMP_NETPLAY_STATS_DESYNC && stats().window == 0u);
    {
        RecompNetplayStatsSample s{};
        CHECK(recomp_netplay_session_stats(&s) && s.fallback == RECOMP_NETPLAY_STATS_DESYNC);
    }
    ends();
    // The tail then keeps the route for the other player's last packets, including late D2SP spans.
    CHECK(unbinds == 0u);
    {
        const std::uint64_t peerSpans[RECOMP_NETPLAY_SPANS] = {11u, 22u, 33u, 44u};
        Packet packet(RECOMP_NETPLAY_SPANS_BYTES);
        packet.resize(recomp_netplay_encode_spans(30u, peerSpans, packet.data()));
        inbox.push_back(std::move(packet));
    }
    const std::string tailLog = captureStderr([] { recomp_netplay_session_on_swap(); });
    CHECK(boundNet->peer_span_frame == 30u && boundNet->peer_spans[0] == 11u && boundNet->peer_spans[3] == 44u);
    const std::string spansLine = "the other player's span hashes at frame 30:";
    const std::size_t spansAt = tailLog.find(spansLine);
    CHECK(spansAt != std::string::npos && tailLog.find(spansLine, spansAt + 1u) == std::string::npos);
    // None of the made-up peer spans match this side's hashes.
    CHECK(tailLog.find("; differing here: [0] [1] [2] [3]\n") != std::string::npos);
    // A subsequent tail swap does not log the same frame's peer spans a second time.
    const std::string repeatLog = captureStderr([] { recomp_netplay_session_on_swap(); });
    CHECK(repeatLog.find("the other player's span hashes at frame 30:") == std::string::npos);
    // Leaving the fight clears the fallback indicator permanently, even if another fight starts offline.
    ram[modeAddress] = 0u;
    recomp_netplay_session_on_swap();
    CHECK(stats().fallback == RECOMP_NETPLAY_STATS_NONE);
    ram[modeAddress] = 5u;
    CHECK(stats().fallback == RECOMP_NETPLAY_STATS_NONE);
}

// Frame 1's check only reports: the fight goes on to frame 30's, which decides.
// A later peer-ended dump in the same second gets its own filename and does not overwrite frame 1's.
static void testSessionStartDesyncReportsOnly()
{
    resetWorld();
    collectDumps();
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 2u) runFrame();
    peer.send(1u, frames[1].hash ^ 1u);
    runFrames(2u);
    CHECK(recomp_live_rollback_active() && stops == 0u && endedSent() == 0u);
    std::uint32_t spanFrame = 0u;
    CHECK(spansSent(&spanFrame) == 3u && spanFrame == 1u);
    // The other side's span hashes of frame 1 arrive; the session goes on.
    {
        const std::uint64_t spans[RECOMP_NETPLAY_SPANS] = {1u, 2u, 3u, 4u};
        Packet packet(RECOMP_NETPLAY_SPANS_BYTES);
        packet.resize(recomp_netplay_encode_spans(1u, spans, packet.data()));
        inbox.push_back(std::move(packet));
    }
    runFrame();
    CHECK(recomp_live_rollback_active() && boundNet->peer_span_frame == 1u && boundNet->peer_spans[3] == 4u);
    while (recomp_live_rollback_frame() < 31u) runFrame();
    peer.send(30u, frames[30].hash);
    runFrames(2u);
    CHECK(recomp_live_rollback_active() && stops == 0u && endedSent() == 0u);
    peer.goodbye(ENDED_MAGIC);
    CHECK(!runFrame().ran && stops == 0u);
    std::vector<std::filesystem::path> files = dumpsWritten();
    std::sort(files.begin(), files.end());
    CHECK(files.size() == 2u);
    if (files.size() == 2u) {
        const DumpHeader first = readDumpHeader(files[0]);
        const DumpHeader second = readDumpHeader(files[1]);
        CHECK(first.ok && first.reason == RECOMP_LIVE_END_DESYNC && first.compared == 1u &&
            first.peerHash == (frames[1].hash ^ 1u) && first.records == 1u);
        CHECK(second.ok && second.reason == RECOMP_LIVE_END_PEER_ENDED && second.records == 2u);
        CHECK(files[1].filename().string().find("-f" + std::to_string(second.current) + "-") != std::string::npos);
    }
    std::error_code error;
    std::filesystem::remove_all(dumpFolder, error);
    ends();
}

// The other side's session failed, perhaps on a check this side never compared: this side's checks go too.
// Runs as player 1 (10.0.0.3 vs 10.0.0.2) so dump headers verify both player 0 (testDesyncHandsBack) and player 1.
static void testPeerEndedWritesDump()
{
    resetWorld();
    collectDumps();
    pairLocal = 0x0300000au; // 10.0.0.3 against 10.0.0.2: player 1
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 32u) runFrame();
    // A newer runner says why its session failed; an older one's 4-byte goodbye still ends it.
    peer.goodbye(ENDED_MAGIC, 1u + RECOMP_LIVE_END_REWIND);
    CHECK(!runFrame().ran && stops == 0u);
    CHECK(boundNet != nullptr && boundNet->peer_end_reason == 1u + RECOMP_LIVE_END_REWIND);
    const DumpHeader dump = checkOneDump(2u, 1u);
    CHECK(dump.reason == RECOMP_LIVE_END_PEER_ENDED && dump.compared == 0u && dump.peerFrame == 0u);
    ends();
}

static void testPeerLeft()
{
    resetWorld();
    peer.know(30u);
    peer.send();
    CHECK(startSession());
    runFrames(5u);
    peer.goodbye();
    const unsigned overlaysBefore = overlays;
    const Frame ended = runFrame();
    CHECK(!ended.ran && stops == 0u);
    CHECK(!recomp_live_rollback_active());
    CHECK(overlays == overlaysBefore + 1u);
    // The other player left, but is missing from the session table: the game's own timer ends it.
    CHECK(leaveActionIna == opponentIna);
    CHECK(playerLeaves.empty() && hostNotifies.empty());
    CHECK(goodbyesSent() == 0u);
    CHECK(boundNet != nullptr && boundNet->peer_left);
    CHECK(stats().fallback == RECOMP_NETPLAY_STATS_NONE);
    ends();
}

/* The other player left: when this console is the host (or the slot-0 successor
   after the host dropped), it queues DOA2U's type-6 player-left datagram locally;
   when a 3rd player is the live host (or slot-0 successor), it forwards type 6
   over the network to that target so this client never hijacks hostship. An
   opponent already missing from the table (or with no live target) gets nothing. */
static void testPeerLeftHostAndClientDatagrams()
{
    constexpr std::uint64_t opponentXuid = 0x0009000000123456ull;
    constexpr std::uint32_t thirdHostIna = 0x0300000au;
    const RecompGameLiveLeave cases[] = {
        {RECOMP_GAME_LIVE_LEAVE_LOCAL, opponentXuid, 0u},            // host or slot-0 successor -> local type 6
        {RECOMP_GAME_LIVE_LEAVE_FORWARD, opponentXuid, thirdHostIna}, // 3+ player client -> forward type 6 to live host
        {RECOMP_GAME_LIVE_LEAVE_NONE, 0u, 0u},                       // opponent missing or migration in flight -> nothing
    };
    for (const RecompGameLiveLeave &c : cases) {
        resetWorld();
        leaveAction = c;
        peer.know(30u);
        peer.send();
        CHECK(startSession());
        runFrames(3u);
        peer.goodbye();
        const Frame ended = runFrame();
        CHECK(!ended.ran && stops == 0u && !recomp_live_rollback_active());
        CHECK(leaveActionIna == opponentIna);
        if (c.kind == RECOMP_GAME_LIVE_LEAVE_LOCAL) {
            CHECK(playerLeaves.size() == 1u && playerLeaves[0].virtualIna == opponentIna &&
                playerLeaves[0].xuid == opponentXuid);
            CHECK(hostNotifies.empty());
        } else if (c.kind == RECOMP_GAME_LIVE_LEAVE_FORWARD) {
            CHECK(playerLeaves.empty());
            CHECK(hostNotifies.size() == 1u && hostNotifies[0].virtualIna == c.target_ina &&
                hostNotifies[0].xuid == opponentXuid);
        } else {
            CHECK(playerLeaves.empty() && hostNotifies.empty());
        }
        ends();
    }
}

/* The game leaves the fight on this side alone: the session stops there, and once the tail
   has repeated the last pads it tells the other side its session ended (without leaving),
   so a peer still fighting does not wait out its timeout. */
static void testFightLeftTellsPeer()
{
    resetWorld();
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    runFrames(5u);
    ram[modeAddress] = 0u; // the game left mode 5
    peer.acks = sentPads();
    peer.send();
    const unsigned before = sessionEnds;
    const Frame ended = runFrame();
    CHECK(!ended.ran && stops == 0u && !recomp_live_rollback_active());
    CHECK(sessionEnds == before + 1u);
    // Both players are still connected, and the goodbye waits behind the tail's pads.
    CHECK(playerLeaves.empty() && endedSent() == 0u && goodbyesSent() == 0u);
    recomp_netplay_session_on_swap();
    CHECK(endedSent() == 0u && unbinds == 0u);
    // Wait out finishLiveSession's 500 ms wall-clock tail so pumpLiveTail emits the ended notice and unbinds.
    std::this_thread::sleep_for(std::chrono::milliseconds(550));
    recomp_netplay_session_on_swap();
    CHECK(endedSent() == 3u && goodbyesSent() == 0u && unbinds == 1u);
    ends();
}

/* Leaving mode 5 on a predicted frame must not stick if a rewind restores mode 5:
   the stop frame and tail goodbye are undone with the rewind, and the session continues. */
static void testPredictedFightLeftUndoneByRewind()
{
    resetWorld();
    remoteChanges[12u] = 0x4u;
    peer.know(12u);
    peer.send();
    CHECK(startSession());
    runFrames(12u); // frame 12 ran unconfirmed with mode == 5 saved in the ring
    CHECK(recomp_live_rollback_frame() == 13u && ram[modeAddress] == 5u);
    ram[modeAddress] = 0u; // predicted frame 12 left mode 5
    peer.know(20u);
    peer.acks = sentPads();
    peer.send();
    // Frontier 13 latches stop=13, then awaitFrontier rewinds to 12 (restoring mode==5) and clears stop.
    const Frame rewound = runFrame();
    CHECK(rewound.ran && rewound.hidden && rewound.number == 12u && ram[modeAddress] == 5u);
    runFrames(3u); // frame 13 and beyond run normally without stopping
    CHECK(recomp_live_rollback_active() && recomp_live_rollback_frame() >= 15u);
    CHECK(ram[modeAddress] == 5u && endedSent() == 0u && goodbyesSent() == 0u);
    peer.goodbye();
    runFrame();
    ends();
}

static void testRematchResetsSession()
{
    resetWorld();
    remoteChanges[12u] = 0x2u;
    peer.know(12u);
    peer.send();
    const std::uint32_t firstSession = stats().session;
    CHECK(startSession());
    CHECK(stats().session == firstSession + 1u);
    while (recomp_live_rollback_frame() < 16u) runFrame();
    peer.know(60u);
    peer.send();
    runFrames(5u);
    CHECK(stats().rewinds == 1u && stats().rewound == 4u);
    // Through frame 30 of this match: its check matches the other player's.
    while (recomp_live_rollback_frame() < 31u) runFrame();
    peer.send(30u, frames.back().hash);
    runFrames(2u);
    CHECK(recomp_live_rollback_active() && stops == 0u);
    CHECK(boundNet->check_count == 2u); // frames 1 and 30
    peer.goodbye();
    runFrame();
    CHECK(!recomp_live_rollback_active());

    // The rematch's round start supersedes the last fight's tail.
    resetWorld();
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    // Per-match counters, checks, pacing and phase start over.
    CHECK(stats().session == firstSession + 2u);
    CHECK(stats().rewinds == 0u && stats().rewound == 0u && stats().window == 0u);
    CHECK(boundNet->check_count == 0u && boundNet->peer_check_frame == 0u && !boundNet->peer_left);
    CHECK(sessionBegins == 1u && binds == 1u && batchResets == 1u);

    while (recomp_live_rollback_frame() < 31u) runFrame();
    // The last match's final comparison was of frame 30 too; this match's still compares and finds the desync.
    peer.send(30u, frames.back().hash ^ 1u);
    const Frame ended = runFrame();
    CHECK(!ended.ran && stops == 0u);
    CHECK(endedSent() >= 3u && goodbyesSent() == 0u);
    ends();
}

static void testRumbleFlushesAtSessionEnd()
{
    resetWorld();
    remoteChanges[12u] = 0x2u;
    peer.know(12u);
    peer.send();
    CHECK(startSession());
    while (recomp_live_rollback_frame() < 16u) runFrame();
    // The other player's real pads arrive, so frames 12..15 run again hidden.
    peer.know(60u);
    peer.send();
    runFrames(4u);
    CHECK(recomp_live_rollback_hidden());
    vibrations.clear();
    recomp_netplay_session_set_vibration(0u, 6u, 7u);
    CHECK(vibrations.empty());
    // The other player leaves at the frontier: the last hidden motor write still reaches the pad.
    peer.goodbye();
    const Frame last = runFrame();
    CHECK(!last.ran && stops == 0u);
    CHECK(!recomp_live_rollback_active());
    CHECK(vibrations.size() == 1u && vibrations[0].port == 0u && vibrations[0].left == 6u && vibrations[0].right == 7u);
    ends();
}

static void testSocketWakeup()
{
    resetWorld();
    // Frame 0 is lockstep and waits for the other player's pads. Its first packet arrives during that wait.
    arrival = [] {
        peer.know(60u);
        peer.send();
    };
    const unsigned waits = waitReadableCalls;
    const unsigned sleeps = sleepCalls;
    CHECK(startSession());
    // The wait asked the socket once, woke on the packet, and no timed pacing sleep ran.
    CHECK(waitReadableCalls == waits + 1u && sleepCalls == sleeps);
    CHECK(recomp_live_rollback_active() && recomp_live_rollback_frame() == 1u);
    peer.goodbye();
    runFrame();
    ends();
}

// A session to its window, with PC SETTINGS' choice and RECOMP_ROLLBACK_DELAY set; returns the stats it shows there.
static RecompNetplayStatsSample sessionAtWindow(unsigned choice, const char *env)
{
    resetWorld();
    setRollbackDelayEnv(env);
    recomp_netplay_session_set_delay_choice(choice);
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    // A 1 s round trip: Auto picks its 4-frame maximum whatever the hidden budget.
    boundNet->rtt_known = true;
    boundNet->rtt_ms = 1000u;
    runFrames(12u); // the window opens at frame 10, and the delay is chosen then
    const RecompNetplayStatsSample sample = stats();
    peer.goodbye();
    runFrame();
    ends();
    return sample;
}

// Online Live pages run on the frame clock; outside a fight each frame still waits on the 60 Hz grid.
static void testOnlinePagesPaced()
{
    resetWorld();
    const unsigned sleeps = sleepCalls;
    runFrame();
    CHECK(sleepCalls == sleeps); // offline the free-running clock paces the guest
    frameClock = true;
    runFrame();
    frameClock = false;
    CHECK(sleepCalls == sleeps + 1u && !recomp_live_rollback_active());
}

static void testInputDelayChoice()
{
    // The PC SETTINGS choice holds unless RECOMP_ROLLBACK_DELAY is set; choice 0 is Auto.
    CHECK(sessionAtWindow(3u, nullptr).delay == 2u);
    CHECK(sessionAtWindow(3u, "0").delay == 0u);
    CHECK(sessionAtWindow(0u, nullptr).delay == 4u);
    setRollbackDelayEnv("0");
    recomp_netplay_session_set_delay_choice(0u);
}

static void testNetplayStats()
{
    resetWorld();
    peer.know(60u);
    peer.send();
    CHECK(startSession());
    boundNet->rtt_jitter_ms = 7u;
    CHECK(stats().jitter_ms == 7u && !stats().relay);
    relayOn = true;
    CHECK(stats().relay);
    relayOn = false;
    peer.goodbye();
    runFrame();
    ends();
}

/* --- main ----------------------------------------------------------------- */

static void run(const char *name, void (*test)())
{
    const int before = failures;
    try {
        test();
    } catch (const Stop &stop) {
        std::fprintf(stderr, "netplay_session_test: %s: recomp_stop(%s)\n", name, stop.id.c_str());
        ++failures;
    } catch (const Hang &) {
        std::fprintf(stderr, "netplay_session_test: %s: a frame never became ready\n", name);
        ++failures;
    }
    std::fprintf(stderr, "netplay_session_test: %s %s\n", name, failures == before ? "ok" : "FAILED");
}

int main()
{
    // A fixed input delay, so each test knows which frame a pad belongs to.
#ifdef _WIN32
    _putenv_s("RECOMP_ROLLBACK_DELAY", "0");
    _putenv_s("RECOMP_ROLLBACK", "");
#else
    setenv("RECOMP_ROLLBACK_DELAY", "0", 1);
    unsetenv("RECOMP_ROLLBACK");
#endif
    bool watch = false;
    ram = recomp_guest_ram_allocate(ramSize, &watch);
    if (ram == nullptr) {
        std::fprintf(stderr, "netplay_session_test: no guest RAM\n");
        return 1;
    }
    recomp_synctest_set_guest_ram(ram, ramSize, watch);
    fiberModel.current_handle = 1u;

    testHost.scriptedInput = true;
    testHost.guestRam = ram;
    recomp_netplay_session_init(testHost);
    recomp_netplay_session_set_live(true);
    CHECK(recomp_netplay_session_live() && recomp_netplay_session_enabled());
    CHECK(recomp_netplay_session_read_env());
    recomp_netplay_session_install();
    CHECK(recomp_d3d_frame_boundary_hook != nullptr && recomp_kernel_profile_mutation_hook != nullptr);
    CHECK(!saveWaits); // a session's checks skip the flare counts Loopback compares

    run("start failures", testStartFailures);
    run("the round start clears pads before the session", testRoundStartClearsPadsBeforeSession);
    run("confirmed check frame skips its save", testConfirmedCheckFrameSkipsSave);
    run("misprediction rewinds and reruns hidden", testMispredictionRewind);
    run("a save-writing Live page closes the window", testSaveOverlayClosesWindow);
    run("an open profile file closes the window", testProfileFileClosesWindow);
    run("a save on a mispredicted frame hands back", testSaveOnMispredictedFrameHandsBack);
    run("a save on a confirmed frame goes ahead", testSaveOnConfirmedFrameGoesAhead);
    run("pad and rumble routing", testPadAndRumbleRouting);
    run("non-zero active pad routing and rumble", testActivePadNonZero);
    run("player 1's hidden rumble reaches port 0", testPlayerOneHiddenRumble);
    run("stop bit handshake", testStopBitHandshake);
    run("desync hands the fight back", testDesyncHandsBack);
    run("a session-start desync only reports", testSessionStartDesyncReportsOnly);
    run("the other side's failed session writes desync spans", testPeerEndedWritesDump);
    run("peer left", testPeerLeft);
    run("peer left host vs client datagrams", testPeerLeftHostAndClientDatagrams);
    run("fight left tells the peer", testFightLeftTellsPeer);
    run("predicted fight left is undone by rewind", testPredictedFightLeftUndoneByRewind);
    run("rematch resets the session", testRematchResetsSession);
    run("rumble flushes at the session's end", testRumbleFlushesAtSessionEnd);
    run("the frontier wait wakes on a packet", testSocketWakeup);
    run("online pages outside a fight are paced", testOnlinePagesPaced);
    run("input delay choice and env precedence", testInputDelayChoice);
    run("netplay stats report jitter and relay", testNetplayStats);
    run("skip hidden draw in Live mode", testSkipHiddenDrawLive);
    run("loopback ports stay unchanged", testLoopbackPortsUnchanged);
    run("skip hidden draw in Loopback mode", testSkipHiddenDrawLoopback);

    recomp_guest_ram_free(ram);
    if (failures != 0) {
        std::fprintf(stderr, "netplay_session_test: %d check(s) failed\n", failures);
        return 1;
    }
    std::fprintf(stderr, "netplay_session_test: all checks passed\n");
    return 0;
}
