#include "d3d_presenter_capture.h"
#include "d3d_presenter_backend.h"
#include "d3d_presenter_common.h"
#include "d3d_presenter_replay.h"
#include "d3d_vblank.h"
#include "xapi_time_adapter.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>


namespace {

constexpr unsigned kPacketCount = 3u;
constexpr unsigned kMaxInFlight = kPacketCount - 1u;
static_assert(kPacketCount >= 3u && kMaxInFlight == kPacketCount - 1u,
    "presenter packet ring requires one open slot and at least two in-flight slots");
constexpr auto kShutdownTimeout = std::chrono::seconds(5);

struct PresenterThread {
    // Producer-only (owner thread, hot on every submit/present).
    alignas(64) DWORD owner_thread = GetCurrentThreadId();
    unsigned open = 0u;
    // RECOMP_PERF_COUNTER pacing on the game side, reported once per second.
    bool pacing = false;
    double last_frame_ms = 0.0;
    double frame_max_ms = 0.0;
    double busy_max_ms = 0.0;  // game frame minus its vblank sleeps: the guest's own CPU work
    double busy_total_ms = 0.0;
    unsigned frames = 0u;
    double queue_wait_ms = 0.0;
    ULONGLONG pacing_start = 0u;

    // Shared synchronization state, protected by mutex (status is read lock-free, written only on create/failure).
    alignas(64) std::mutex mutex;
    std::atomic<RecompD3dPresenterError> status{RECOMP_D3D_PRESENTER_OK};
    std::condition_variable changed;
    HANDLE wake = nullptr;
    unsigned front = 0u;
    unsigned pending = 0u; // Includes the packet executing outside the mutex.
    bool started = false;
    bool shutdown = false;
    bool finished = false; // run() has released the backend
    RecompD3dPresenterError created = RECOMP_D3D_PRESENTER_OK;
    RecompD3dPresenterError destroyed = RECOMP_D3D_PRESENTER_OK;
    bool covered = true;
    int64_t guest_wait_start_ns = 0;     // first !ready poll of the current wait
    std::atomic<bool> guest_lag{false};  // the guest waited >= 1.5 ms on present_ready; consumed by the next tick
    std::atomic<bool> interp_active{false};  // the worker's interpolation mode, for flush's kick buffering
    // Guest visibility indices: ENDs submitted but unresolved, and the latest count.
    struct Visibility { unsigned pending = 0u; uint32_t pixels = 0u; };
    std::unordered_map<uint32_t, Visibility> visibility;
    unsigned visibility_outstanding = 0u;

    // Worker-only (consumer-hot).
    alignas(64) unsigned draw_declines = 0u;
    D3dInterpRunner interp;
    std::thread worker;
    // Isolate each ring slot on its own cache lines so producer fills never share a line with consumer reads.
    struct alignas(64) PacketSlot : D3dCapturePacket {};
    static_assert(sizeof(PacketSlot) % 64u == 0u, "packet ring slots must stay cache-line isolated");
    PacketSlot packets[kPacketCount];

    ~PresenterThread() { if (wake != nullptr) CloseHandle(wake); }
};

PresenterThread *active_thread;

RecompD3dPresenterError validate(RecompD3dPresenter *presenter)
{
    if (presenter == nullptr ||
        presenter != reinterpret_cast<RecompD3dPresenter *>(active_thread)) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    return GetCurrentThreadId() == active_thread->owner_thread
        ? RECOMP_D3D_PRESENTER_OK : RECOMP_D3D_PRESENTER_WRONG_THREAD;
}

RecompD3dPresenterError status(const PresenterThread &thread)
{
    return thread.status.load(std::memory_order_acquire);
}

void fail(PresenterThread &thread, RecompD3dPresenterError error)
{
    if (error == RECOMP_D3D_PRESENTER_OK) return;
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        RecompD3dPresenterError expected = RECOMP_D3D_PRESENTER_OK;
        thread.status.compare_exchange_strong(expected, error,
            std::memory_order_release, std::memory_order_relaxed);
    }
    thread.changed.notify_all();
}

template <typename Fn, typename LogPred>
RecompD3dPresenterError catchHostError(const char *context, LogPred &&should_log, Fn &&fn)
{
    try {
        return fn();
    } catch (const std::bad_alloc &) {
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    } catch (const std::exception &exception) {
        if (should_log()) {
            if (context != nullptr) {
                std::fprintf(stderr, "recomp d3d presenter: host exception %s: %s\n", context, exception.what());
            } else {
                std::fprintf(stderr, "recomp d3d presenter: host exception: %s\n", exception.what());
            }
        }
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    } catch (...) {
        if (should_log()) {
            if (context != nullptr) {
                std::fprintf(stderr, "recomp d3d presenter: host exception of unknown type %s\n", context);
            } else {
                std::fprintf(stderr, "recomp d3d presenter: host exception of unknown type\n");
            }
        }
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
}

template <typename Fn>
RecompD3dPresenterError catchHostError(const char *context, Fn &&fn)
{
    return catchHostError(context, [] { return true; }, std::forward<Fn>(fn));
}

PresenterThread &replayThread(void *context)
{
    return *static_cast<PresenterThread *>(static_cast<BackendReplayContext *>(context)->owner);
}

void execute(PresenterThread &thread, RecompD3dPresenter *backend,
    const D3dCapturePacket &packet)
{
    thread.interp.syncMode();
    thread.interp_active.store(thread.interp.active(), std::memory_order_relaxed);
    BackendReplayContext ctx{backend, &thread};
    D3dInterpReplayHost host = backendReplayHost(ctx);
    host.draw_coverage = [](void *p, const RecompD3dPresenterDrawCommand *draw) {
        bool covered = true;
        const auto err = d3d_backend_draw_coverage(replayBackend(p), draw, &covered);
        auto &t = replayThread(p);
        std::lock_guard<std::mutex> lock(t.mutex);
        t.covered = covered;
        return err;
    };
    host.consume_guest_lag = [](void *p) {
        return replayThread(p).guest_lag.exchange(false, std::memory_order_relaxed);
    };
    host.should_stop = [](void *p) {
        return status(replayThread(p)) != RECOMP_D3D_PRESENTER_OK;
    };
    host.on_exception = [](void *p, bool is_draw, const char *what) {
        const unsigned next_decline = replayThread(p).draw_declines + 1u;
        if (!is_draw || (next_decline & (next_decline - 1u)) == 0u) {
            if (what != nullptr) std::fprintf(stderr, "recomp d3d presenter: host exception: %s\n", what);
            else std::fprintf(stderr, "recomp d3d presenter: host exception of unknown type\n");
        }
    };
    host.on_error = [](void *p, const D3dCapturePacket::Record &record,
                       const RecompD3dPresenterCommand *cmd, RecompD3dPresenterError error) {
        auto &t = replayThread(p);
        const bool is_draw = cmd != nullptr && cmd->type == RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        if (is_draw && error != RECOMP_D3D_PRESENTER_CLOSED) {
            const unsigned declines = ++t.draw_declines;
            if ((declines & (declines - 1u)) == 0u) {
                const auto &d = cmd->data.draw;
                std::fprintf(stderr,
                    "recomp d3d presenter: draw declines=%u error=%d fvf=0x%08X"
                    " program=%u prim=%u target=0x%08X fmt=0x%02X %ux%u"
                    " texture=%d fmt=0x%02X\n", declines, static_cast<int>(error),
                    d.fvf, d.program_count, d.primitive_type, d.target.color.data,
                    d.target.color.format_byte, d.target.color.width,
                    d.target.color.height, d.has_texture ? 1 : 0, d.texture.format_byte);
            }
            return;
        }
        if (status(t) == RECOMP_D3D_PRESENTER_OK) {
            std::fprintf(stderr,
                "recomp d3d presenter: thread failed error=%d kind=%d command=%d\n",
                static_cast<int>(error), static_cast<int>(record.kind),
                cmd != nullptr ? static_cast<int>(cmd->type) : -1);
        }
        fail(t, error);
    };
    (void)thread.interp.executePacket(packet,
        recomp_d3d_replay_immediate_present.load(std::memory_order_relaxed), host);
}

// Publishes every resolved query; returns true while one is still pending.
bool resolveVisibility(PresenterThread &thread, RecompD3dPresenter *backend)
{
    bool pending = false;
    const auto error = catchHostError("at visibility poll", [&]() -> RecompD3dPresenterError {
        for (;;) {
            uint32_t index = 0u, pixels = 0u;
            const auto state = d3d_backend_poll_visibility(backend, &index, &pixels);
            if (state == D3D_BACKEND_VISIBILITY_FAILED) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
            if (state != D3D_BACKEND_VISIBILITY_READY) {
                pending = state == D3D_BACKEND_VISIBILITY_PENDING;
                return RECOMP_D3D_PRESENTER_OK;
            }
            {
                std::lock_guard<std::mutex> lock(thread.mutex);
                const auto found = thread.visibility.find(index);
                if (found != thread.visibility.end() && found->second.pending != 0u) {
                    found->second.pixels = pixels;
                    --found->second.pending;
                    if (thread.visibility_outstanding != 0u) --thread.visibility_outstanding;
                }
            }
            thread.changed.notify_all();
        }
    });
    if (error != RECOMP_D3D_PRESENTER_OK) {
        fail(thread, error);
        return false;
    }
    return pending;
}

thread_local PresenterThread *timer_thread;
thread_local RecompD3dPresenter *timer_backend;
thread_local bool timer_querying;
thread_local bool in_run_packet;

// Runs the oldest submitted packet; false when none is waiting.
bool runPacket(PresenterThread &thread, RecompD3dPresenter *backend, bool &querying)
{
    if (in_run_packet) return false;
    D3dCapturePacket *packet = nullptr;
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        if (thread.pending != 0u) packet = &thread.packets[thread.front];
    }
    if (packet == nullptr) return false;
    struct Guard {
        Guard() { in_run_packet = true; }
        ~Guard() { in_run_packet = false; }
    } guard;
    execute(thread, backend, *packet);
    packet->clear();
    querying = resolveVisibility(thread, backend);
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        thread.front = (thread.front + 1u) % kPacketCount;
        --thread.pending;
    }
    thread.changed.notify_all();
    return true;
}

thread_local HWND timer_window;
thread_local HHOOK modal_hook;

/* Dragging or resizing the window runs Windows' own message loop inside
   d3d_backend_pump() until the mouse is released. Arming the timer only
   between WM_ENTERSIZEMOVE and WM_EXITSIZEMOVE keeps normal gameplay free of
   10 ms idle timer wakeups and pump jitter while still drawing live during
   drag/resize on both D3D11 and SDL_GPU. in_run_packet remains a defensive
   guard against unexpected driver-internal message pumping. */
VOID CALLBACK drawDuringModalLoop(HWND, UINT, UINT_PTR, DWORD)
{
    if (in_run_packet || timer_thread == nullptr || timer_backend == nullptr) return;
    fail(*timer_thread, catchHostError("in modal loop", [] {
        // At most one queue's worth, so the modal loop still gets the mouse release.
        for (unsigned packets = 0u;
            packets < kPacketCount && runPacket(*timer_thread, timer_backend, timer_querying);
            ++packets) {
        }
        return RECOMP_D3D_PRESENTER_OK;
    }));
}

LRESULT CALLBACK modalLoopHook(int code, WPARAM wparam, LPARAM lparam)
{
    if (code >= 0 && lparam != 0 && timer_window != nullptr) {
        const auto *msg = reinterpret_cast<const CWPSTRUCT *>(lparam);
        if (msg->hwnd == timer_window) {
            if (msg->message == WM_ENTERSIZEMOVE) {
                SetTimer(timer_window, 1, USER_TIMER_MINIMUM, drawDuringModalLoop);
            } else if (msg->message == WM_EXITSIZEMOVE) {
                KillTimer(timer_window, 1);
            }
        }
    }
    return CallNextHookEx(modal_hook, code, wparam, lparam);
}

void run(PresenterThread &thread, RecompD3dPresenterConfig config)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    RecompD3dPresenter *backend = nullptr;
    const RecompD3dPresenterError created = catchHostError("at create", [&] {
        return d3d_backend_create(&config, &backend);
    });
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        thread.created = created;
        thread.status.store(created, std::memory_order_release);
        thread.started = true;
    }
    thread.changed.notify_all();
    if (created != RECOMP_D3D_PRESENTER_OK) return;

    timer_thread = &thread;
    timer_backend = backend;
    HWND window = static_cast<HWND>(d3d_backend_hwnd(backend));
    timer_window = window;
    if (window != nullptr) {
        modal_hook = SetWindowsHookExW(WH_CALLWNDPROC, modalLoopHook, nullptr, GetCurrentThreadId());
    }
    bool &querying = timer_querying;
    for (;;) {
        if (runPacket(thread, backend, querying)) {
            fail(thread, catchHostError("at pump", [&] { return d3d_backend_pump(backend); }));
            continue;
        }
        fail(thread, catchHostError("at pump", [&] { return d3d_backend_pump(backend); }));
        {
            std::lock_guard<std::mutex> lock(thread.mutex);
            if (thread.pending != 0u) continue;
            if (thread.shutdown) break;
        }
        // Resolve queries off the GPU while idle, polling until none remain.
        if (querying) querying = resolveVisibility(thread, backend);
        if (MsgWaitForMultipleObjects(1, &thread.wake, FALSE,
                querying ? 1u : INFINITE, QS_ALLINPUT) == WAIT_FAILED) {
            fail(thread, RECOMP_D3D_PRESENTER_HOST_FAILURE);
        }
    }
    if (modal_hook != nullptr) {
        UnhookWindowsHookEx(modal_hook);
        modal_hook = nullptr;
    }
    if (window != nullptr && IsWindow(window)) KillTimer(window, 1);
    timer_window = nullptr;
    timer_thread = nullptr;
    timer_backend = nullptr;
    thread.destroyed = catchHostError("at destroy", [&] {
        return d3d_backend_destroy(&backend);
    });
    std::fprintf(stderr, "recomp d3d presenter thread: draw declines=%u\n",
        thread.draw_declines);
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        thread.finished = true;
    }
    thread.changed.notify_all();
}

double clock_ms()
{
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

/* Separates a slow game frame (tick_max_ms high) from a render thread that
   cannot keep up (queue_wait_ms high). */
void notePacing(PresenterThread &thread, double wait_start_ms, double wait_end_ms)
{
    if (thread.last_frame_ms != 0.0) {
        const double frame_ms = wait_start_ms - thread.last_frame_ms;
        const double busy_ms = (std::max)(0.0, frame_ms - recomp_d3d_vblank_wait_ms);
        thread.frame_max_ms = (std::max)(thread.frame_max_ms, frame_ms);
        thread.busy_max_ms = (std::max)(thread.busy_max_ms, busy_ms);
        thread.busy_total_ms += busy_ms;
        ++thread.frames;
    }
    recomp_d3d_vblank_wait_ms = 0.0;
    thread.last_frame_ms = wait_end_ms;
    thread.queue_wait_ms += wait_end_ms - wait_start_ms;
    const ULONGLONG now = GetTickCount64();
    if (thread.pacing_start == 0u) thread.pacing_start = now;
    if (now - thread.pacing_start < 1000u) return;
    std::fprintf(stderr, "recomp pacing: tick_ms=%llu tick_max_ms=%.1f queue_wait_ms=%.1f "
        "busy_avg_ms=%.1f busy_max_ms=%.1f\n",
        static_cast<unsigned long long>(now), thread.frame_max_ms, thread.queue_wait_ms,
        thread.frames != 0u ? thread.busy_total_ms / thread.frames : 0.0, thread.busy_max_ms);
    thread.pacing_start = now;
    thread.frame_max_ms = 0.0;
    thread.busy_max_ms = 0.0;
    thread.busy_total_ms = 0.0;
    thread.frames = 0u;
    thread.queue_wait_ms = 0.0;
}

/* Caller holds thread.mutex. Both publish and Swap's guest wait use this test.
   One frame in flight: a frame waits until the worker has run the last packet.
   A mid-frame flush may queue behind it: the game's visibility polls flush
   in a loop, and a host wait there blocked every guest thread. */
bool canPublish(const PresenterThread &thread, bool destroying, unsigned limit = 1u)
{
    return thread.pending < limit || (!destroying && status(thread) != RECOMP_D3D_PRESENTER_OK);
}

RecompD3dPresenterError publish(PresenterThread &thread, bool destroying, unsigned limit = 1u)
{
    thread.packets[thread.open].seal();
    const double wait_start_ms = thread.pacing ? clock_ms() : 0.0;
    std::unique_lock<std::mutex> lock(thread.mutex);
    if (destroying) {
        if (!thread.changed.wait_for(lock, kShutdownTimeout,
                [&] { return canPublish(thread, true, limit); })) {
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
    } else {
        thread.changed.wait(lock, [&] { return canPublish(thread, false, limit); });
    }
    if (thread.pacing) notePacing(thread, wait_start_ms, clock_ms());
    const auto current_status = status(thread);
    if (!destroying && current_status != RECOMP_D3D_PRESENTER_OK) return current_status;
    thread.open = (thread.open + 1u) % kPacketCount;
    ++thread.pending;
    lock.unlock();
    SetEvent(thread.wake);
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError flush(RecompD3dPresenter *presenter, bool wait_packets, bool wait_visibility)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    error = status(thread);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (thread.packets[thread.open].count() != 0u) {
        error = publish(thread, false, kMaxInFlight);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
    }
    if (!wait_packets) return RECOMP_D3D_PRESENTER_OK;
    std::unique_lock<std::mutex> lock(thread.mutex);
    thread.changed.wait(lock, [&] {
        return (thread.pending == 0u &&
            (!wait_visibility || thread.visibility_outstanding == 0u)) ||
            status(thread) != RECOMP_D3D_PRESENTER_OK;
    });
    return status(thread);
}

} // namespace

RecompD3dPresenterError recomp_d3d_presenter_create(
    const RecompD3dPresenterConfig *config, RecompD3dPresenter **presenter)
{
    if (config == nullptr || presenter == nullptr || config->width == 0 ||
        config->height == 0 ||
        config->color_format != RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM ||
        config->depth_format != RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }
    if (*presenter != nullptr || active_thread != nullptr) {
        return RECOMP_D3D_PRESENTER_ALREADY_INITIALIZED;
    }
    std::unique_ptr<PresenterThread> thread;
    try {
        thread = std::make_unique<PresenterThread>();
        thread->pacing = recompD3dEnvFlag("RECOMP_PERF_COUNTER", false);
        const uint32_t line_batch_min = recompD3dReplayLineBatchMin();
        for (auto &packet : thread->packets) packet.setLineBatchMin(line_batch_min);
        thread->interp.init();
        thread->interp_active.store(thread->interp.active(), std::memory_order_relaxed);
        thread->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (thread->wake == nullptr) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        thread->worker = std::thread(run, std::ref(*thread), *config);
    } catch (const std::bad_alloc &) {
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    } catch (const std::system_error &) {
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
    std::unique_lock<std::mutex> lock(thread->mutex);
    thread->changed.wait(lock, [&] { return thread->started; });
    const auto error = thread->created;
    lock.unlock();
    if (error != RECOMP_D3D_PRESENTER_OK) {
        thread->worker.join();
        return error;
    }
    active_thread = thread.release();
    *presenter = reinterpret_cast<RecompD3dPresenter *>(active_thread);
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_submit(
    RecompD3dPresenter *presenter, const RecompD3dPresenterCommand *command)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    error = status(thread);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (command == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    if (command->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END) {
        // Counted before the worker can resolve it, so a read never sees stale completion.
        try {
            std::lock_guard<std::mutex> lock(thread.mutex);
            ++thread.visibility[command->data.visibility_index].pending;
            ++thread.visibility_outstanding;
        } catch (const std::bad_alloc &) {
            return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
        }
        error = thread.packets[thread.open].add(*command);
        if (error != RECOMP_D3D_PRESENTER_OK) {
            std::lock_guard<std::mutex> lock(thread.mutex);
            --thread.visibility[command->data.visibility_index].pending;
            --thread.visibility_outstanding;
        }
        return error;
    }
    error = thread.packets[thread.open].add(*command);
    if (thread.pacing) ++recomp_d3d_submit_count;
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (thread.pacing && command->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT)
        recomp_d3d_submit_mb = thread.packets[thread.open].bytes() / 1048576.0;
    /* Under the frame clock Swap skips its guest wait, so this publish blocks
       the host: the spare queued frame absorbs a slow one and keeps netplay at speed. */
    return command->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT
        ? publish(thread, false, recomp_xapi_frame_clock_enabled() ? kMaxInFlight : 1u)
        : RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    error = status(thread);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    // Standing texture bytes live in every packet, and the worker may still be
    // reading one of them; none may hand out bytes this range just released.
    // addRelease drops the open packet, the only one this scan can skip.
    for (size_t i = 0u; i < kPacketCount; ++i) {
        if (i != thread.open) thread.packets[i].dropResident(base, size);
    }
    return thread.packets[thread.open].addRelease(base, size);
}

RecompD3dPresenterError recomp_d3d_presenter_invalidate_textures(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    error = status(thread);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    // addInvalidate drops the open packet, so only the other two need this scan.
    for (size_t i = 0u; i < kPacketCount; ++i) {
        if (i != thread.open) thread.packets[i].dropResident(base, size);
    }
    return thread.packets[thread.open].addInvalidate(base, size);
}

RecompD3dPresenterError recomp_d3d_presenter_flush(RecompD3dPresenter *presenter, bool wait)
{
    if (!wait && active_thread != nullptr && active_thread->interp_active.load(std::memory_order_relaxed)) {
        const auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        // Keep mid-frame kicks (KickPushBuffer) joined with the HUD in one packet until PRESENT.
        return status(*active_thread);
    }
    return flush(presenter, wait, wait);
}

bool recomp_d3d_presenter_present_ready(RecompD3dPresenter *presenter)
{
    if (validate(presenter) != RECOMP_D3D_PRESENTER_OK) return true;
    std::lock_guard<std::mutex> lock(active_thread->mutex);
    auto &thread = *active_thread;
    const bool ready = canPublish(thread, false);
    const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // Ignore sub-1.5 ms phase overlap at the 60 Hz boundary.
    constexpr int64_t kGuestLagThresholdNs = 1500000;
    if (!ready && thread.guest_wait_start_ns == 0) thread.guest_wait_start_ns = now_ns;
    /* A wait this long means the guest now waits on the worker; the worker's
       next tick drops a sub-frame to catch up. */
    if (thread.guest_wait_start_ns != 0 && now_ns - thread.guest_wait_start_ns >= kGuestLagThresholdNs) {
        thread.guest_lag.store(true, std::memory_order_relaxed);
    }
    if (ready) thread.guest_wait_start_ns = 0;
    return ready;
}

RecompD3dPresenterError recomp_d3d_presenter_draw_coverage(
    RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand *draw, bool *covered)
{
    auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (draw == nullptr || covered == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    RecompD3dPresenterCommand command{};
    command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE;
    command.data.draw = *draw;
    error = recomp_d3d_presenter_submit(presenter, &command);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    // Only wait for queued packets, not unrelated GPU occlusion queries.
    error = flush(presenter, true, false);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    std::lock_guard<std::mutex> lock(active_thread->mutex);
    *covered = active_thread->covered;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_visibility_result(
    RecompD3dPresenter *presenter, uint32_t index, bool *complete, uint32_t *pixels)
{
    const auto error = validate(presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    if (complete == nullptr || pixels == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    auto &thread = *active_thread;
    std::lock_guard<std::mutex> lock(thread.mutex);
    const auto current_status = status(thread);
    if (current_status != RECOMP_D3D_PRESENTER_OK) return current_status;
    const auto found = thread.visibility.find(index);
    if (found == thread.visibility.end()) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    *complete = found->second.pending == 0u;
    *pixels = found->second.pixels;
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError recomp_d3d_presenter_destroy(RecompD3dPresenter **presenter)
{
    if (presenter == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const auto error = validate(*presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    auto &thread = *active_thread;
    bool publish_timed_out = false;
    if (thread.packets[thread.open].count() != 0u) {
        publish_timed_out = publish(thread, true) != RECOMP_D3D_PRESENTER_OK;
    }
    {
        std::lock_guard<std::mutex> lock(thread.mutex);
        thread.shutdown = true;
    }
    SetEvent(thread.wake);
    {
        /* Destroy runs at process exit. A driver that never returns from the
           backend release must not keep the process alive: give the worker a
           few seconds, then leave it (and its state) to the process exit. */
        std::unique_lock<std::mutex> lock(thread.mutex);
        if ((publish_timed_out && !thread.finished) ||
            !thread.changed.wait_for(lock, kShutdownTimeout, [&] { return thread.finished; })) {
            lock.unlock();
            std::fprintf(stderr, "recomp d3d presenter: render thread did not finish its release"
                " in 5 s; leaving it to the process exit\n");
            thread.worker.detach();
            active_thread = nullptr;
            *presenter = nullptr;
            return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
    }
    thread.worker.join();
    // A close already reached the owner through PRESENT; report other pending work errors.
    const auto final_status = status(thread);
    const auto pending = final_status == RECOMP_D3D_PRESENTER_CLOSED
        ? RECOMP_D3D_PRESENTER_OK : final_status;
    const auto destroyed = thread.destroyed != RECOMP_D3D_PRESENTER_OK
        ? thread.destroyed : pending;
    delete active_thread;
    active_thread = nullptr;
    *presenter = nullptr;
    return destroyed;
}

void recomp_d3d_presenter_set_immediate_present(bool enabled)
{
    recomp_d3d_replay_immediate_present.store(enabled, std::memory_order_relaxed);
    d3d_backend_set_immediate_present(enabled);
}

void recomp_d3d_presenter_set_quality(float scale, uint32_t msaa, bool smaa, float sharpen, bool ao)
{
    d3d_backend_set_quality(scale, msaa, smaa, sharpen, ao);
}

bool recomp_d3d_presenter_quality_live()
{
    return d3d_backend_quality_live();
}

void recomp_d3d_presenter_set_display_mode(unsigned mode)
{
    d3d_backend_set_display_mode(mode);
}

void recomp_d3d_presenter_report_draw_textures()
{
    if (active_thread == nullptr || GetCurrentThreadId() != active_thread->owner_thread) return;
    auto &thread = *active_thread;
    if (status(thread) == RECOMP_D3D_PRESENTER_OK) {
        fail(thread, thread.packets[thread.open].addReport());
    }
}
