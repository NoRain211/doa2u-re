// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_presenter_backend.h"
#include "d3d_presenter_capture.h"
#include "d3d_presenter_replay.h"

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
    struct Visibility { unsigned pending = 0; uint32_t pixels = 0; bool submitted = false; };
    std::unordered_map<uint32_t, Visibility> visibility;
    size_t queued_visibility_ends = 0u;
    // Commands wait here until PRESENT, a blocking flush or a coverage probe replays them
    // through the runner (RECOMP_D3D_FPS interpolation, d3d_interp.h).
    D3dCapturePacket packet;
    D3dInterpRunner interp;
};

InlinePresenter *active;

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

RecompD3dPresenterError drainInlinePacket(InlinePresenter &state)
{
    state.interp.syncMode();
    if (state.packet.count() == 0u) return RECOMP_D3D_PRESENTER_OK;
    state.packet.seal();
    struct ReplayState {
        InlinePresenter *presenter = nullptr;
        size_t submitted_visibility_ends = 0u;
    } replay{&state, 0u};
    BackendReplayContext context{state.backend, &replay};
    D3dInterpReplayHost host = backendReplayHost(context);
    host.submit = [](void *p, const RecompD3dPresenterCommand *cmd) {
        const auto error = d3d_backend_submit(replayBackend(p), cmd);
        if (error == RECOMP_D3D_PRESENTER_OK &&
            cmd->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END) {
            auto &r = *static_cast<ReplayState *>(static_cast<BackendReplayContext *>(p)->owner);
            ++r.submitted_visibility_ends;
            const auto found = r.presenter->visibility.find(cmd->data.visibility_index);
            if (found != r.presenter->visibility.end()) found->second.submitted = true;
        }
        return error;
    };
    struct ClearPacket {
        InlinePresenter &state;
        const ReplayState &replay;
        ~ClearPacket()
        {
            const size_t queued = state.queued_visibility_ends;
            state.queued_visibility_ends = 0u;
            if (replay.submitted_visibility_ends < queued) {
                // Roll back any queued VISIBILITY_END that failed or was skipped on an early abort.
                size_t seen = 0u;
                for (size_t i = 0u; i < state.packet.count(); ++i) {
                    if (state.packet.record(i).kind != D3dCapturePacket::COMMAND) continue;
                    const auto &cmd = state.packet.command(i);
                    if (cmd.type != RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END) continue;
                    if (seen++ < replay.submitted_visibility_ends) continue;
                    const auto found = state.visibility.find(cmd.data.visibility_index);
                    if (found != state.visibility.end() && found->second.pending != 0u) {
                        --found->second.pending;
                        if (found->second.pending == 0u && !found->second.submitted) {
                            state.visibility.erase(found);
                        }
                    }
                }
            }
            state.packet.clear();
        }
    } clear_guard{state, replay};
    return state.interp.executePacket(state.packet,
        recomp_d3d_replay_immediate_present.load(std::memory_order_relaxed), host);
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
        created->packet.setLineBatchMin(recompD3dReplayLineBatchMin());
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
        if (command->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END) {
            auto [it, inserted] = active->visibility.emplace(
                command->data.visibility_index, InlinePresenter::Visibility{});
            ++it->second.pending;
            error = active->packet.add(*command);
            if (error != RECOMP_D3D_PRESENTER_OK) {
                --it->second.pending;
                if (inserted) active->visibility.erase(it);
            } else {
                ++active->queued_visibility_ends;
            }
            return error;
        }
        error = active->packet.add(*command);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        return command->type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT
            ? drainInlinePacket(*active) : RECOMP_D3D_PRESENTER_OK;
    });
}

RecompD3dPresenterError recomp_d3d_presenter_release_memory(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    return guardError([&]() -> RecompD3dPresenterError {
        const auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        return active->packet.addRelease(base, size);
    });
}

RecompD3dPresenterError recomp_d3d_presenter_invalidate_textures(
    RecompD3dPresenter *presenter, uint32_t base, uint32_t size)
{
    return guardError([&]() -> RecompD3dPresenterError {
        const auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        return active->packet.addInvalidate(base, size);
    });
}

/* Like the threaded presenter: with interpolation on, mid-frame kicks stay
   buffered until PRESENT or a blocking flush; with it off, each kick replays. */
RecompD3dPresenterError recomp_d3d_presenter_flush(RecompD3dPresenter *presenter, bool wait)
{
    return guardError([&]() -> RecompD3dPresenterError {
        const auto error = validate(presenter);
        if (error != RECOMP_D3D_PRESENTER_OK) return error;
        return wait || !active->interp.active() ? drainInlinePacket(*active) : RECOMP_D3D_PRESENTER_OK;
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
        const auto drained = drainInlinePacket(*active);
        if (drained != RECOMP_D3D_PRESENTER_OK) return drained;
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
        (void)drainInlinePacket(*owned);
        return d3d_backend_destroy(&owned->backend);
    });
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
    if (active == nullptr || std::this_thread::get_id() != active->owner) return;
    d3d_backend_report_draw_textures();
}
