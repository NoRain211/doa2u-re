// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_presenter_backend.h"
#include "d3d_presenter_capture.h"
#include "d3d_interp.h"
#include "d3d_vblank.h"

#include <atomic>
#include <cstdio>
#include <exception>
#include <memory>
#include <new>
#include <thread>
#include <unordered_map>

/* The presenter API run on the calling thread, for macOS and Linux. SDL
   creates its window, takes its swapchain and pumps its events on one thread,
   the main thread on macOS. Windows runs SDL_GPU on the worker
   (d3d_presenter_thread.cpp), which then owns SDL's video thread and window
   messages. The backend records commands as they arrive
   and submits them in batches, so the guest only waits for the GPU at a
   present or when it asks for a visibility result. */

namespace {

struct InlinePresenter {
    RecompD3dPresenter *backend = nullptr;
    std::thread::id owner = std::this_thread::get_id();
    // Guest visibility indices: ENDs submitted but unresolved, and the latest count.
    struct Visibility { unsigned pending = 0; uint32_t pixels = 0; };
    std::unordered_map<uint32_t, Visibility> visibility;
    // RECOMP_D3D_FPS: presenter-side semantic frame interpolation (d3d_interp.h).
    D3dCapturePacket packet;
    D3dInterpRunner interp;
};

InlinePresenter *active;
std::atomic<bool> immediate_present_flag{false};

RecompD3dPresenterError validate(RecompD3dPresenter *presenter)
{
    if (presenter == nullptr || presenter != reinterpret_cast<RecompD3dPresenter *>(active)) {
        return RECOMP_D3D_PRESENTER_NOT_INITIALIZED;
    }
    return std::this_thread::get_id() == active->owner
        ? RECOMP_D3D_PRESENTER_OK : RECOMP_D3D_PRESENTER_WRONG_THREAD;
}

// Publishes every resolved query; a failed poll fails the presenter.
RecompD3dPresenterError resolveVisibility(InlinePresenter &state)
{
    for (;;) {
        uint32_t index = 0u, pixels = 0u;
        const auto poll = d3d_backend_poll_visibility(state.backend, &index, &pixels);
        if (poll == D3D_BACKEND_VISIBILITY_FAILED) return RECOMP_D3D_PRESENTER_HOST_FAILURE;
        if (poll != D3D_BACKEND_VISIBILITY_READY) return RECOMP_D3D_PRESENTER_OK;
        const auto found = state.visibility.find(index);
        if (found != state.visibility.end() && found->second.pending != 0u) {
            found->second.pixels = pixels;
            --found->second.pending;
        }
    }
}

template <typename Fn>
RecompD3dPresenterError guardError(Fn &&fn)
{
    try {
        return fn();
    } catch (const std::bad_alloc &) {
        return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
    } catch (const std::exception &exception) {
        std::fprintf(stderr, "recomp d3d presenter: host exception: %s\n", exception.what());
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    } catch (...) {
        std::fprintf(stderr, "recomp d3d presenter: host exception of unknown type\n");
        return RECOMP_D3D_PRESENTER_HOST_FAILURE;
    }
}

RecompD3dPresenterError drainInlinePacket(InlinePresenter &state, bool allow_interp)
{
    if (state.packet.count() == 0u) return RECOMP_D3D_PRESENTER_OK;
    state.packet.seal();
    D3dInterpReplayHost host{};
    host.context = state.backend;
    host.submit = [](void *p, const RecompD3dPresenterCommand *cmd) {
        return d3d_backend_submit(static_cast<RecompD3dPresenter *>(p), cmd);
    };
    host.release_memory = [](void *p, uint32_t base, uint32_t size, bool release_heap) {
        return d3d_backend_release_memory(static_cast<RecompD3dPresenter *>(p), base, size, release_heap);
    };
    host.pace_present = [](void *p, uint32_t target_fps) {
        auto *backend = static_cast<RecompD3dPresenter *>(p);
        if (!d3d_backend_paces_present(backend)) {
            recomp_d3d_pace_present_rate(d3d_backend_flush, backend, target_fps);
        }
    };
    host.take_pace_sleep_us = [](void *) { return recomp_d3d_take_thread_sleep_us(); };
    host.report_textures = [](void *) { d3d_backend_report_draw_textures(); };
    struct ClearPacket {
        D3dCapturePacket &packet;
        ~ClearPacket() { packet.clear(); }
    } clear_guard{state.packet};
    return state.interp.executePacket(state.packet, allow_interp,
        immediate_present_flag.load(std::memory_order_relaxed), host);
}

} // namespace

RecompD3dPresenterError recomp_d3d_presenter_create(
    const RecompD3dPresenterConfig *config, RecompD3dPresenter **presenter)
{
    return guardError([&]() -> RecompD3dPresenterError {
        if (config == nullptr || presenter == nullptr || config->width == 0 ||
            config->height == 0 ||
            config->color_format != RECOMP_D3D_PRESENTER_COLOR_FORMAT_BGRA8_UNORM ||
            config->depth_format != RECOMP_D3D_PRESENTER_DEPTH_FORMAT_D24S8) {
            return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        }
        if (*presenter != nullptr || active != nullptr) {
            return RECOMP_D3D_PRESENTER_ALREADY_INITIALIZED;
        }
        auto created = std::make_unique<InlinePresenter>();
        const auto error = d3d_backend_create(config, &created->backend);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        created->interp.init();
        active = created.release();
        *presenter = reinterpret_cast<RecompD3dPresenter *>(active);
        return RECOMP_D3D_PRESENTER_OK;
    });
}

RecompD3dPresenterError recomp_d3d_presenter_submit(
    RecompD3dPresenter *presenter, const RecompD3dPresenterCommand *command)
{
    return guardError([&]() -> RecompD3dPresenterError {
        auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        // The backend reports a closed window before it checks the command.
        if (command == nullptr) return d3d_backend_submit(active->backend, command);
        if (active->interp.modeChanged()) {
            if (active->packet.count() != 0u) {
                error = drainInlinePacket(*active, false);
                if (error != RECOMP_D3D_PRESENTER_OK) return error;
            }
            active->interp.syncMode();
        }
        const bool is_visibility_end =
            command->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END;
        decltype(active->visibility)::iterator visibility_it = active->visibility.end();
        bool visibility_inserted = false;
        if (is_visibility_end) {
            auto [it, inserted] = active->visibility.emplace(command->data.visibility_index,
                InlinePresenter::Visibility{});
            visibility_it = it;
            visibility_inserted = inserted;
            ++visibility_it->second.pending;
        }
        const auto rollback_visibility = [&] {
            if (visibility_it != active->visibility.end()) {
                --visibility_it->second.pending;
                if (visibility_inserted) active->visibility.erase(visibility_it);
            }
        };
        if (active->interp.active()) {
            error = active->packet.add(*command);
            if (error != RECOMP_D3D_PRESENTER_OK) {
                rollback_visibility();
                return error;
            }
            if (command->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT) {
                return drainInlinePacket(*active, true);
            }
            return RECOMP_D3D_PRESENTER_OK;
        }
        if (command->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT &&
            !d3d_backend_paces_present(active->backend)) {
            recomp_d3d_pace_present(d3d_backend_flush, active->backend);
        }
        error = d3d_backend_submit(active->backend, command);
        if (error != RECOMP_D3D_PRESENTER_OK) rollback_visibility();
        return error;
    });
}

RecompD3dPresenterError recomp_d3d_presenter_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    return guardError([&]() -> RecompD3dPresenterError {
        const auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        if (active->interp.active() || active->packet.count() != 0u) return active->packet.addRelease(base, size);
        return d3d_backend_release_memory(active->backend, base, size, true);
    });
}

RecompD3dPresenterError recomp_d3d_presenter_invalidate_textures(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    return guardError([&]() -> RecompD3dPresenterError {
        const auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        if (active->interp.active() || active->packet.count() != 0u) return active->packet.addInvalidate(base, size);
        return d3d_backend_release_memory(active->backend, base, size, false);
    });
}

/* Commands have already reached the backend when interpolation is off; with
   interpolation on, mid-frame kicks stay buffered until PRESENT or a blocking flush. */
RecompD3dPresenterError recomp_d3d_presenter_flush(RecompD3dPresenter *presenter, bool wait)
{
    return guardError([&]() -> RecompD3dPresenterError {
        const auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        if ((active->interp.active() || active->packet.count() != 0u) && wait) {
            return drainInlinePacket(*active, true);
        }
        return RECOMP_D3D_PRESENTER_OK;
    });
}

bool recomp_d3d_presenter_present_ready(RecompD3dPresenter *presenter)
{
    try {
        return validate(presenter) != RECOMP_D3D_PRESENTER_OK ||
            d3d_backend_present_ready(active->backend);
    } catch (const std::exception &exception) {
        std::fprintf(stderr, "recomp d3d presenter: host exception: %s\n", exception.what());
        return true;
    } catch (...) {
        std::fprintf(stderr, "recomp d3d presenter: host exception of unknown type\n");
        return true;
    }
}

RecompD3dPresenterError recomp_d3d_presenter_draw_coverage(
    RecompD3dPresenter *presenter, const RecompD3dPresenterDrawCommand *draw, bool *covered)
{
    return guardError([&]() -> RecompD3dPresenterError {
        const auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        if (draw == nullptr || covered == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        if (active->interp.active() || active->packet.count() != 0u) {
            const auto drained = drainInlinePacket(*active, false);
            if (drained != RECOMP_D3D_PRESENTER_OK) return drained;
        }
        return d3d_backend_draw_coverage(active->backend, draw, covered);
    });
}

RecompD3dPresenterError recomp_d3d_presenter_visibility_result(
    RecompD3dPresenter *presenter, uint32_t index, bool *complete, uint32_t *pixels)
{
    return guardError([&]() -> RecompD3dPresenterError {
        auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        if (complete == nullptr || pixels == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        error = resolveVisibility(*active);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        const auto found = active->visibility.find(index);
        if (found == active->visibility.end()) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        *complete = found->second.pending == 0u;
        *pixels = found->second.pixels;
        return RECOMP_D3D_PRESENTER_OK;
    });
}

RecompD3dPresenterError recomp_d3d_presenter_destroy(RecompD3dPresenter **presenter)
{
    if (presenter == nullptr) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    const auto error = validate(*presenter);
    if (error != RECOMP_D3D_PRESENTER_OK) return error;
    std::unique_ptr<InlinePresenter> owned(active);
    active = nullptr;
    *presenter = nullptr;
    return guardError([&] {
        if (owned->interp.active() || owned->packet.count() != 0u) (void)drainInlinePacket(*owned, false);
        return d3d_backend_destroy(&owned->backend);
    });
}

void recomp_d3d_presenter_set_immediate_present(bool enabled)
{
    immediate_present_flag.store(enabled, std::memory_order_relaxed);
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
    if (active == nullptr || std::this_thread::get_id() != active->owner) return;
    d3d_backend_report_draw_textures();
}
