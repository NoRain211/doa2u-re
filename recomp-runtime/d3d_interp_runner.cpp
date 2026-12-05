// SPDX-License-Identifier: GPL-3.0-or-later
#include "d3d_interp_runner.h"
#include "d3d_env.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <new>

namespace {

int64_t nowUs(const D3dInterpReplayHost &host)
{
    if (host.now_us != nullptr) return host.now_us(host.context);
    return std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

bool stopped(const D3dInterpReplayHost &host)
{
    return host.should_stop != nullptr && host.should_stop(host.context);
}

bool consumeGuestLag(const D3dInterpReplayHost &host)
{
    return host.consume_guest_lag != nullptr && host.consume_guest_lag(host.context);
}

int64_t takeSleepUs(const D3dInterpReplayHost &host)
{
    return host.take_pace_sleep_us != nullptr ? host.take_pace_sleep_us(host.context) : 0;
}

} // namespace

D3dInterpRunner::~D3dInterpRunner()
{
    reset();
}

void D3dInterpRunner::init()
{
    settings_ = recomp_interp_current();
    const char *unpaced_env = std::getenv("RECOMP_UNPACED");
    unpaced_ = unpaced_env != nullptr && unpaced_env[0] != '\0' && unpaced_env[0] != '0';
    pacer_.setPerfLog(recompD3dEnvFlag("RECOMP_PERF_COUNTER", false));
    replay_cache_ = recompD3dEnvFlag("RECOMP_D3D_REPLAY_CACHE", true);
    reset();
    if (settings_.subframes > 1u) {
        std::fprintf(stderr, "recomp d3d presenter: native interpolation %u fps (%ux)\n",
            settings_.target_fps, settings_.subframes);
    }
}

void D3dInterpRunner::syncMode()
{
    const RecompInterpSettings desired = recomp_interp_current();
    if (desired.subframes == settings_.subframes) return;
    settings_ = desired;
    reset();
    if (desired.subframes > 1u) {
        std::fprintf(stderr, "recomp d3d presenter: native interpolation %u fps (%ux)\n",
            desired.target_fps, desired.subframes);
    } else {
        std::fprintf(stderr, "recomp d3d presenter: native interpolation off (60 fps)\n");
    }
}

void D3dInterpRunner::reset()
{
    interpolator_.reset();
    pacer_.reset(settings_.subframes);
    present_window_start_ = {};
    present_count_ = 0u;
    split_frame_ = false;
    recomp_interp_publish_output_fps(0u);
}

void D3dInterpRunner::notePresent(bool interpolating)
{
    if (!interpolating) {
        present_window_start_ = {};
        present_count_ = 0u;
        recomp_interp_publish_output_fps(0u);
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (present_window_start_.time_since_epoch().count() == 0) {
        present_window_start_ = now;
        present_count_ = 0u;
        return;
    }
    ++present_count_;
    const double ms = std::chrono::duration<double, std::milli>(now - present_window_start_).count();
    if (ms >= 1000.0) {
        recomp_interp_publish_output_fps(static_cast<uint32_t>(std::lround(present_count_ * 1000.0 / ms)));
        present_window_start_ = now;
        present_count_ = 0u;
    }
}

bool D3dInterpRunner::PassPlan::runsOnPass(const D3dCapturePacket::Record &record,
    const RecompD3dPresenterCommand *command, size_t index) const
{
    const bool pre_draw = first_draw != SIZE_MAX && index < first_draw;
    switch (record.kind) {
    case D3dCapturePacket::COMMAND:
        if (command->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN ||
            command->type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END) {
            return final_sub;
        }
        return command->type != RECOMP_D3D_PRESENTER_COMMAND_GAMMA || sub == 0u;
    case D3dCapturePacket::INVALIDATE:
        // Pre-draw invalidates apply to the whole packet (run once); mid-packet invalidates
        // order draws before vs after an in-place rewrite, so replay them on every subframe.
        return !pre_draw || sub == 0u;
    case D3dCapturePacket::RELEASE:
        return pre_draw ? sub == 0u : final_sub;
    case D3dCapturePacket::REPORT:
        return final_sub;
    }
    return true;
}

RecompD3dPresenterError D3dInterpRunner::executeRecord(const D3dCapturePacket &packet, size_t index,
    const PassPlan &plan, const D3dInterpReplayHost &host, RecompD3dPresenterCommand &scratch)
{
    const auto &record = packet.record(index);
    switch (record.kind) {
    case D3dCapturePacket::INVALIDATE:
        return host.release_memory(host.context, record.base, record.size, false);
    case D3dCapturePacket::RELEASE:
        return host.release_memory(host.context, record.base, record.size, true);
    case D3dCapturePacket::REPORT:
        if (host.report_textures != nullptr) host.report_textures(host.context);
        return RECOMP_D3D_PRESENTER_OK;
    case D3dCapturePacket::COMMAND:
        break;
    }
    const auto &command = packet.command(index);
    switch (command.type) {
    case RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE:
        return host.draw_coverage != nullptr
            ? host.draw_coverage(host.context, &command.data.draw) : host.submit(host.context, &command);
    case RECOMP_D3D_PRESENTER_COMMAND_DRAW: {
        const bool interpolated = !plan.final_sub &&
            interpolator_.tryInterpolateDraw(index, command.data.draw, plan.alpha, scratch.data.draw);
        if (plan.replay_serial != 0u) {
            host.replay_draw(host.context, plan.replay_serial, static_cast<uint32_t>(index),
                !interpolated || scratch.data.draw.vertex_bytes == command.data.draw.vertex_bytes);
        }
        if (!interpolated) return host.submit(host.context, &command);
        scratch.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        return host.submit(host.context, &scratch);
    }
    case RECOMP_D3D_PRESENTER_COMMAND_PRESENT: {
        scratch = command;
        scratch.data.present.pacing.intermediate = !plan.final_sub;
        scratch.data.present.pacing.pace_fps = plan.pace_fps;
        scratch.data.present.pacing.pace_deadline_ns = plan.pace_deadline_ns;
        if (host.pace_present != nullptr) host.pace_present(host.context, plan.pace_fps);
        const auto error = host.submit(host.context, &scratch);
        if (error == RECOMP_D3D_PRESENTER_OK) notePresent(settings_.subframes > 1u);
        return error;
    }
    default:
        return host.submit(host.context, &command);
    }
}

RecompD3dPresenterError D3dInterpRunner::executePass(const D3dCapturePacket &packet,
    const PassPlan &plan, const D3dInterpReplayHost &host)
{
    RecompD3dPresenterCommand scratch{};
    for (size_t i = 0u; i < packet.count(); ++i) {
        if (stopped(host)) break;
        const auto &record = packet.record(i);
        const RecompD3dPresenterCommand *command =
            record.kind == D3dCapturePacket::COMMAND ? &packet.command(i) : nullptr;
        if (!plan.runsOnPass(record, command, i)) continue;
        const bool is_draw = command != nullptr && command->type == RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        RecompD3dPresenterError error = RECOMP_D3D_PRESENTER_OK;
        try {
            error = executeRecord(packet, i, plan, host, scratch);
        } catch (const std::bad_alloc &) {
            error = RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
        } catch (const std::exception &exception) {
            if (host.on_exception != nullptr) host.on_exception(host.context, is_draw, exception.what());
            error = RECOMP_D3D_PRESENTER_HOST_FAILURE;
        } catch (...) {
            if (host.on_exception != nullptr) host.on_exception(host.context, is_draw, nullptr);
            error = RECOMP_D3D_PRESENTER_HOST_FAILURE;
        }
        if (error == RECOMP_D3D_PRESENTER_OK) continue;
        if (host.on_error != nullptr) host.on_error(host.context, record, command, error);
        // A declined draw skips only itself; anything else (or a closed window) ends the packet.
        if (!is_draw || error == RECOMP_D3D_PRESENTER_CLOSED) return error;
    }
    return RECOMP_D3D_PRESENTER_OK;
}

RecompD3dPresenterError D3dInterpRunner::executeDirect(const D3dCapturePacket &packet,
    const D3dInterpReplayHost &host)
{
    (void)consumeGuestLag(host);
    return executePass(packet, PassPlan{}, host);
}

RecompD3dPresenterError D3dInterpRunner::executeInterpolated(const D3dCapturePacket &packet,
    size_t first_draw, bool immediate_present, const D3dInterpReplayHost &host)
{
    const int64_t prep_start_us = nowUs(host);
    interpolator_.prepare(packet);
    const int64_t prep_end_us = nowUs(host);
    const bool guest_lag = consumeGuestLag(host);
    pacer_.beginTick(immediate_present || unpaced_ ? D3dVrrPacer::Mode::DISABLED : D3dVrrPacer::Mode::ADAPTIVE,
        prep_start_us, prep_end_us, guest_lag);
    const uint64_t replay_serial = replay_cache_ && host.replay_draw != nullptr && pacer_.subframes() > 1u
        ? ++replay_serial_ : 0u;
    RecompD3dPresenterError error = RECOMP_D3D_PRESENTER_OK;
    for (uint32_t sub = 0u; sub < pacer_.subframes(); ++sub) {
        if (stopped(host)) break;
        (void)takeSleepUs(host); // a sleep before this pass belongs to the previous one
        PassPlan plan;
        plan.sub = sub;
        plan.final_sub = sub + 1u == pacer_.subframes();
        plan.alpha = plan.final_sub ? 1.0f : static_cast<float>(sub + 1u) / static_cast<float>(pacer_.subframes());
        plan.pace_fps = pacer_.paceFps();
        plan.first_draw = first_draw;
        plan.replay_serial = replay_serial;
        if (plan.final_sub) {
            /* The final pass submits the packet's own commands and never reads the
               interpolator, so commit() runs in its slot, not ahead of the next sub-0. */
            const int64_t commit_start_us = nowUs(host);
            interpolator_.commit(packet);
            pacer_.noteCommit(nowUs(host) - commit_start_us);
        }
        plan.pace_deadline_ns = pacer_.paceDeadlineNs(sub);
        const int64_t pass_start_us = nowUs(host);
        error = executePass(packet, plan, host);
        if (error != RECOMP_D3D_PRESENTER_OK) break;
        const int64_t pass_end_us = nowUs(host);
        pacer_.endPass(sub, pass_start_us, pass_end_us, takeSleepUs(host));
    }
    if (error == RECOMP_D3D_PRESENTER_OK && !stopped(host)) pacer_.endTick(nowUs(host));
    return error;
}

RecompD3dPresenterError D3dInterpRunner::executePacket(const D3dCapturePacket &packet,
    bool immediate_present, const D3dInterpReplayHost &host)
{
    if (!active()) return executeDirect(packet, host);

    unsigned presents = 0u;
    bool has_coverage = false;
    bool has_render = false;
    size_t first_draw = SIZE_MAX;
    for (size_t i = 0u; i < packet.count(); ++i) {
        if (packet.record(i).kind != D3dCapturePacket::COMMAND) continue;
        const auto type = packet.command(i).type;
        if (type == RECOMP_D3D_PRESENTER_COMMAND_PRESENT) ++presents;
        else if (type == RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE) has_coverage = true;
        else if (type == RECOMP_D3D_PRESENTER_COMMAND_DRAW) {
            has_render = true;
            if (first_draw == SIZE_MAX) first_draw = i;
        } else if (type == RECOMP_D3D_PRESENTER_COMMAND_CLEAR ||
                   type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_BEGIN ||
                   type == RECOMP_D3D_PRESENTER_COMMAND_VISIBILITY_END ||
                   type == RECOMP_D3D_PRESENTER_COMMAND_COPY_MAIN_COLOR) {
            has_render = true;
        }
    }
    // Interpolate only whole frames: a partial packet (kick, coverage probe, drain) replays once
    // without discarding the previous frame or the adaptive pacer's tier/backoff.
    // A 0-present packet that rendered marks the current frame split so its tail replays directly.
    if (presents != 1u || has_coverage) {
        if (presents == 0u && has_render) split_frame_ = true;
        else if (presents != 0u) split_frame_ = false;
        return executeDirect(packet, host);
    }

    const bool split = split_frame_;
    split_frame_ = false;
    // An interpolated packet commits inside its final sub-frame; a tick aborted before it keeps the previous frame.
    if (!split && interpolator_.hasPrevious()) return executeInterpolated(packet, first_draw, immediate_present, host);
    const auto error = executeDirect(packet, host);
    if (error == RECOMP_D3D_PRESENTER_OK && !stopped(host)) interpolator_.commit(packet);
    return error;
}
