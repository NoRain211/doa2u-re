#include "d3d_presenter_capture.h"
#include "d3d_presenter_common.h"
#include "runtime.h"

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <cstring>
#include <new>
#include <stdexcept>
#include <type_traits>

namespace {

using Draw = RecompD3dPresenterDrawCommand;
constexpr const void *Draw::*pointer_fields[] = {
    &Draw::vertex_bytes, &Draw::index_bytes, &Draw::texture_bytes,
    &Draw::palette_bytes, &Draw::alpha_mask_bytes,
    &Draw::alpha_mask_palette, &Draw::reflection_bytes, &Draw::reflection_stage2_bytes,
};
// No readable guest span can exceed the runner's entire 64 MiB RAM region.
constexpr uint64_t max_span_bytes = RECOMP_XBOX_RAM_SIZE;
constexpr size_t null_offset = SIZE_MAX;

// One pointer reused for thousands of small draws (rain) made a pointer-only key quadratic.
uint64_t spanKey(const void *source, size_t size)
{
    uint64_t key = (reinterpret_cast<uintptr_t>(source) * 0x9e3779b97f4a7c15ull) ^ size;
    const auto *bytes = static_cast<const unsigned char *>(source);
    for (size_t i = 0u; size != 0u && i < 8u; ++i) {
        uint64_t word = 0u;
        std::memcpy(&word, bytes + (size <= 8u ? 0u : (size - 8u) * i / 7u), size < 8u ? size : 8u);
        key = (key ^ word) * 0x100000001b3ull;
    }
    return key;
}

// spanKey's multiplies only mix upward; fold the high bits into the slot index.
size_t spanSlot(uint64_t key, size_t mask)
{
    return static_cast<size_t>(key ^ (key >> 32)) & mask;
}

static_assert(std::is_trivially_copyable_v<RecompD3dVertexProgram>,
    "RecompD3dVertexProgram must be trivially copyable for payload capture");
static_assert(alignof(RecompD3dVertexProgram) <= alignof(uint64_t),
    "payload word alignment must satisfy RecompD3dVertexProgram");

void copyRange(Draw &to, const Draw &from, size_t begin, size_t end)
{
    std::memcpy(reinterpret_cast<char *>(&to) + begin, reinterpret_cast<const char *>(&from) + begin, end - begin);
}

/* Fixed-function draws copy only the sections the presenter reads under their
   flags; skipped bytes stay uninitialized. Static asserts guard every skipped
   slice boundary so new fields in d3d_presenter.h cannot fall into a gap. */
void copyDrawSlices(Draw &out, const Draw &draw, bool interp = true)
{
    if (draw.program_count != 0u) {
        out = draw;
        return;
    }
    using Lighting = RecompD3dDirectionalLighting;
    constexpr size_t kLightingOffset = offsetof(Draw, directional);
    constexpr size_t kSkippedLightingBytes =
        sizeof(Lighting::normal_transforms) + sizeof(Lighting::ambient_emissive) +
        sizeof(Lighting::material_diffuse) + sizeof(Lighting::directions) +
        sizeof(Lighting::colors) + sizeof(Lighting::world_transforms) +
        sizeof(Lighting::positions) + sizeof(Lighting::attenuation) +
        sizeof(Lighting::ambient) + sizeof(Lighting::specular) + sizeof(Lighting::view);
    static_assert(offsetof(Lighting, enabled) < offsetof(Lighting, normal_transforms) &&
        offsetof(Lighting, normalize) < offsetof(Lighting, normal_transforms) &&
        offsetof(Lighting, stage_mode) < offsetof(Lighting, normal_transforms) &&
        offsetof(Lighting, count) < offsetof(Lighting, normal_transforms),
        "RecompD3dDirectionalLighting header fields must precede normal_transforms");
    static_assert(offsetof(Lighting, stage) - offsetof(Lighting, normal_transforms) == kSkippedLightingBytes,
        "unaccounted field in skipped RecompD3dDirectionalLighting slice");
    static_assert(offsetof(Lighting, stage) + sizeof(Lighting::stage) == sizeof(Lighting),
        "unaccounted field after RecompD3dDirectionalLighting::stage");

    constexpr size_t kSkippedReflectionBytes =
        sizeof(Draw::reflection_world_view) + sizeof(Draw::reflection_normal) +
        sizeof(Draw::reflection_blend_world_view) + sizeof(Draw::reflection_blend_normal) +
        sizeof(Draw::reflection_transform) + sizeof(Draw::reflection_stage1_transform) +
        sizeof(Draw::reflection_diffuse);
    static_assert(offsetof(Draw, reflection_diffuse) + sizeof(Draw::reflection_diffuse) ==
        offsetof(Draw, reflection_stage2),
        "unaccounted field between reflection_diffuse and reflection_stage2");
    static_assert(offsetof(Draw, reflection_stage2) - offsetof(Draw, reflection_world_view) ==
        kSkippedReflectionBytes,
        "unaccounted field in skipped reflection slice");
    static_assert(kLightingOffset + sizeof(Lighting) <= offsetof(Draw, reflection_world_view) &&
        offsetof(Draw, reflection_stage2) <= offsetof(Draw, interp_view) &&
        offsetof(Draw, interp_view) + sizeof(Draw::interp_view) == offsetof(Draw, interp_world) &&
        sizeof(Draw) - (offsetof(Draw, interp_world) + sizeof(Draw::interp_world)) < alignof(Draw),
        "draw command slices must remain ordered");

    copyRange(out, draw, 0u, kLightingOffset + (draw.directional.enabled
        ? sizeof(Lighting) : offsetof(Lighting, normal_transforms)));
    // Unlit stage_mode draws still read the stage selection.
    if (!draw.directional.enabled) std::memcpy(out.directional.stage, draw.directional.stage, sizeof draw.directional.stage);
    copyRange(out, draw, kLightingOffset + sizeof(Lighting), offsetof(Draw, reflection_world_view));
    if (draw.has_reflection || draw.texgen_reflection || draw.texture_transform_uv ||
        draw.texgen_projected || draw.stage1_mask_transform) {
        copyRange(out, draw, offsetof(Draw, reflection_world_view), offsetof(Draw, reflection_stage2));
    }
    copyRange(out, draw, offsetof(Draw, reflection_stage2), offsetof(Draw, interp_view));
    if (interp && draw.has_interp_transforms) {
        std::memcpy(out.interp_view, draw.interp_view, sizeof out.interp_view);
        const uint32_t worlds = (std::min)(draw.blend_weight_count, 3u) + 1u;
        std::memcpy(out.interp_world, draw.interp_world, worlds * sizeof out.interp_world[0]);
    }
}

void copyCommand(RecompD3dPresenterCommand &to, const RecompD3dPresenterCommand &from)
{
    if (from.type != RECOMP_D3D_PRESENTER_COMMAND_DRAW &&
        from.type != RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE) {
        to = from;
        return;
    }
    to.type = from.type;
    copyDrawSlices(to.data.draw, from.data.draw);
}

bool lineIndicesInRange(const Draw &draw)
{
    const auto *indices = static_cast<const uint16_t *>(draw.index_bytes);
    for (uint32_t i = 0u; i < draw.index_count; ++i) {
        if (indices[i] >= draw.vertex_count) return false;
    }
    return true;
}

/* Lines a batch may hold: untransformed (no UV clamp reads their vertices), on
   the main target, identified by a guest source, sampling nothing rewritten in
   place, and with every index inside the draw's own vertices, so a merged draw
   declines nothing a lone one would not. */
bool batchableLine(const RecompD3dPresenterCommand &command)
{
    if (command.type != RECOMP_D3D_PRESENTER_COMMAND_DRAW) return false;
    const Draw &draw = command.data.draw;
    if (draw.primitive_type != RECOMP_D3D_PT_LINELIST || draw.program_count != 0u || draw.target.offscreen ||
        draw.interp_source.vertex_address == 0u || (draw.fvf & 0x0eu) == 0x04u ||
        draw.vertex_bytes == nullptr || draw.index_bytes == nullptr ||
        draw.vertex_stride == 0u || draw.vertex_count == 0u || draw.vertex_count > 65536u ||
        draw.index_count < 2u || (draw.index_count & 1u) != 0u ||
        draw.palette_byte_count != 0u || draw.alpha_mask_palette_byte_count != 0u) {
        return false;
    }
    // Linear surfaces, 0x12 linear BGRA among them, are rewritten in place.
    for (const RecompD3dTextureDesc *texture : {&draw.texture, &draw.alpha_mask,
            &draw.reflection_texture, &draw.reflection_stage2_texture}) {
        if (texture->linear || texture->format_byte == 0x12u) return false;
    }
    return lineIndicesInRange(draw);
}

} // namespace

void recompD3dCopyDrawCommand(
    RecompD3dPresenterDrawCommand &out,
    const RecompD3dPresenterDrawCommand &draw)
{
    copyDrawSlices(out, draw);
}

void recompD3dCopyDrawCommandForSubmit(
    RecompD3dPresenterDrawCommand &out,
    const RecompD3dPresenterDrawCommand &draw)
{
    copyDrawSlices(out, draw, false);
}

/* Compares the slices copyDrawSlices copies, less geometry and matrices.
   Padding inside a slice is compared too, which can only miss. */
bool recompD3dSameDrawState(const RecompD3dPresenterDrawCommand &a, const RecompD3dPresenterDrawCommand &b)
{
    using Lighting = RecompD3dDirectionalLighting;
    static_assert(offsetof(Draw, index_count) < offsetof(Draw, triangle_count) &&
        offsetof(Draw, triangle_count) < offsetof(Draw, vertex_count) &&
        offsetof(Draw, vertex_count) < offsetof(Draw, vertex_stride) &&
        offsetof(Draw, vertex_stride) - offsetof(Draw, index_count) == 3u * sizeof(uint32_t) &&
        offsetof(Draw, vertex_stride) < offsetof(Draw, directional) &&
        offsetof(Draw, directional) + sizeof(Lighting) <= offsetof(Draw, vertex_bytes) &&
        offsetof(Draw, transform) == offsetof(Draw, vertex_bytes) + 2u * sizeof(void *) &&
        offsetof(Draw, transform) + 3u * sizeof(Draw::transform) == offsetof(Draw, viewport) &&
        offsetof(Draw, viewport) < offsetof(Draw, blend_transforms) &&
        offsetof(Draw, blend_weight_count) == offsetof(Draw, blend_transforms) + sizeof(Draw::blend_transforms) &&
        offsetof(Draw, blend_weight_count) < offsetof(Draw, reflection_world_view) &&
        offsetof(Draw, reflection_stage2) < offsetof(Draw, interp_source),
        "recompD3dSameDrawState slices must follow the draw command layout");
    const auto same = [&](size_t begin, size_t end) {
        return std::memcmp(reinterpret_cast<const char *>(&a) + begin,
            reinterpret_cast<const char *>(&b) + begin, end - begin) == 0;
    };
    constexpr size_t lighting = offsetof(Draw, directional);
    if (!same(0u, offsetof(Draw, index_count)) ||
        !same(offsetof(Draw, vertex_stride), lighting + offsetof(Lighting, normal_transforms)) ||
        !same(offsetof(Draw, viewport), offsetof(Draw, blend_transforms)) ||
        !same(offsetof(Draw, blend_weight_count), offsetof(Draw, reflection_world_view)) ||
        !same(offsetof(Draw, reflection_stage2), offsetof(Draw, interp_source))) {
        return false;
    }
    if (a.directional.enabled) {
        if (!same(lighting + offsetof(Lighting, normal_transforms), lighting + sizeof(Lighting))) return false;
    } else if (std::memcmp(a.directional.stage, b.directional.stage, sizeof a.directional.stage) != 0) {
        return false;
    }
    return !(a.has_reflection || a.texgen_reflection || a.texture_transform_uv || a.texgen_projected ||
            a.stage1_mask_transform) ||
        same(offsetof(Draw, reflection_world_view), offsetof(Draw, reflection_stage2));
}

// The matrices recompD3dSameDrawState leaves out feed draw constants (alongside UV clamp geometry).
bool recompD3dSameDrawMatrices(const RecompD3dPresenterDrawCommand &a, const RecompD3dPresenterDrawCommand &b)
{
    return std::memcmp(a.transform, b.transform, 3u * sizeof a.transform) == 0 &&
        std::memcmp(a.blend_transforms, b.blend_transforms, sizeof a.blend_transforms) == 0;
}

void recompD3dCopyDrawMatrices(RecompD3dPresenterDrawCommand &to, const RecompD3dPresenterDrawCommand &from)
{
    std::memcpy(to.transform, from.transform, 3u * sizeof to.transform);
    std::memcpy(to.blend_transforms, from.blend_transforms, sizeof to.blend_transforms);
}

RecompD3dPresenterError D3dCapturePacket::add(
    const RecompD3dPresenterCommand &command)
{
    if (sealed_ || static_cast<unsigned>(command.type) >
        RECOMP_D3D_PRESENTER_COMMAND_COPY_MAIN_COLOR) {
        return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    }

    uint64_t sizes[8]{};
    bool ineligible[8]{};
    if (command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW ||
        command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE) {
        const auto &draw = command.data.draw;
        sizes[0] = uint64_t(draw.vertex_count) * draw.vertex_stride;
        sizes[1] = uint64_t(draw.index_count) * 2u;
        if (command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW) {
            sizes[2] = draw.texture_byte_count;
            sizes[3] = draw.palette_byte_count;
            sizes[4] = draw.alpha_mask_byte_count;
            sizes[5] = draw.alpha_mask_palette_byte_count;
            sizes[6] = draw.reflection_byte_count;
            sizes[7] = draw.reflection_stage2_byte_count;
            // Linear surfaces and palettes are rewritten in place: a linear
            // surface refreshes from its pointer on every bind, and a draw
            // names no palette address to drop when that resource is locked.
            ineligible[2] = draw.texture.linear;
            ineligible[3] = ineligible[5] = true;
            ineligible[4] = draw.alpha_mask.linear;
            ineligible[6] = draw.reflection_texture.linear;
            ineligible[7] = draw.reflection_stage2_texture.linear;
        }
        for (uint64_t size : sizes) {
            if (size > max_span_bytes) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
        }
    }

    const bool line = line_batch_min_ != 0u && batchableLine(command);
    bool extends = false;
    if (batch_run_ != 0u) {
        extends = line && extendsLineRun(command.data.draw, sizes);
        if (extends && batch_run_ + 1u >= line_batch_min_) {
            if (mergeLine(command.data.draw)) return RECOMP_D3D_PRESENTER_OK;
            extends = false;  // Out of memory: the run ends unmerged and this line starts the next.
        }
        if (!extends) flushLineBatch();
    }

    // A fill that opens after a present may replace standing texture data; a
    // fill in progress must keep every byte its queued draws already name.
    if (commands_.empty() && (resident_bytes_.size() >= kResidentResetWords ||
            resident_live_ >= kResidentSpanLimit ||
            resident_.size() > resident_live_ * 2u + 64u)) {
        clearResident();
    }

    const size_t old_payload_size = payload_.size();
    const size_t old_command_count = commands_.size();
    try {
        CapturedCommand &captured = commands_.emplace_back();
        captured.resident_mask = 0u;
        captured.merged = 1u;
        // Guest pointers stay until seal() rebinds them: an open line run compares against them.
        copyCommand(captured.value, command);
        if (command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW ||
            command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE) {
            for (size_t i = 0u; i < 8u; ++i) {
                const void *source = command.data.draw.*pointer_fields[i];
                captured.offsets[i] = null_offset;
                if (source == nullptr || (command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE && i >= 2u)) continue;

                const size_t size = static_cast<size_t>(sizes[i]);
                if (i >= 2u && !ineligible[i]) {
                    const uint32_t address = i == 2u ? command.data.draw.texture.data
                        : i == 4u ? command.data.draw.alpha_mask.data
                        : i == 6u ? command.data.draw.reflection_texture.data
                        : command.data.draw.reflection_stage2_texture.data;
                    const size_t reused = residentReuse(residentKey(address, source, size),
                        address, source, size);
                    if (reused != null_offset) {
                        captured.offsets[i] = reused;
                        captured.resident_mask |= static_cast<uint8_t>(1u << i);
                        continue;
                    }
                }
                captured.offsets[i] = capturePayload(source, size);
            }
            captured.program_offset = null_offset;
            if (command.type == RECOMP_D3D_PRESENTER_COMMAND_DRAW &&
                command.data.draw.program_count != 0u && command.data.draw.program != nullptr) {
                captured.program_offset = capturePayload(
                    command.data.draw.program, sizeof(RecompD3dVertexProgram));
            }
        }
        entries_.push_back({{COMMAND, 0u, 0u}, old_command_count});
        if (extends) ++batch_run_;
        else if (line) batch_run_ = 1u;
        return RECOMP_D3D_PRESENTER_OK;
    } catch (const std::bad_alloc &) {
    } catch (const std::length_error &) {
    }

    // Forgetting every span only costs later reuse; none may point past the rolled-back payload.
    clearSpans();
    commands_.resize(old_command_count);
    payload_.resize(old_payload_size);
    return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
}

// The open run's first command: its first line until the run merges, then the merged draw.
size_t D3dCapturePacket::runHead() const
{
    return commands_.size() - (batch_vertices_.empty() ? batch_run_ : 1u);
}

/* Whether a line draw continues the open run: it matches the run's first draw
   in everything but its vertices, and the merged run stays inside 16-bit indices. */
bool D3dCapturePacket::extendsLineRun(const RecompD3dPresenterDrawCommand &draw, const uint64_t (&sizes)[8]) const
{
    const CapturedCommand &head = commands_[runHead()];
    const Draw &run = head.value.data.draw;
    const uint64_t lines = uint64_t(batch_run_) + 1u;
    // One shape per run lets the interpolator count its lines (mergedDraws).
    if (draw.vertex_count != run.vertex_count / head.merged || draw.index_count != run.index_count / head.merged ||
        lines * draw.vertex_count > 65536u || lines * draw.index_count > kRecompD3dMaxAaLineIndices ||
        std::memcmp(&draw.interp_source, &run.interp_source, sizeof draw.interp_source) != 0 ||
        draw.has_interp_transforms != run.has_interp_transforms ||
        !recompD3dSameDrawState(run, draw) || !recompD3dSameDrawMatrices(run, draw)) {
        return false;
    }
    if (draw.has_interp_transforms) {
        const uint32_t worlds = (std::min)(draw.blend_weight_count, 3u) + 1u;
        if (std::memcmp(draw.interp_view, run.interp_view, sizeof draw.interp_view) != 0 ||
            std::memcmp(draw.interp_world, run.interp_world, worlds * sizeof draw.interp_world[0]) != 0) {
            return false;
        }
    }
    // The state compare matched the texture pointers; a guest may rewrite the bytes behind one.
    for (size_t i = 2u; i < 8u; ++i) {
        if (sizes[i] == 0u || draw.*pointer_fields[i] == nullptr) continue;
        const uint64_t *words = (head.resident_mask & (1u << i)) != 0u ? resident_bytes_.data() : payload_.data();
        if (std::memcmp(draw.*pointer_fields[i], words + head.offsets[i], static_cast<size_t>(sizes[i])) != 0) {
            return false;
        }
    }
    return true;
}

/* Appends a line that extends the run to the merged draw, first folding the
   run's own commands into it. Leaves the packet unchanged and returns false
   when staging runs out of memory. */
bool D3dCapturePacket::mergeLine(const RecompD3dPresenterDrawCommand &draw)
{
    const bool merged_before = !batch_vertices_.empty();
    const size_t first = runHead();
    const size_t vertex_bytes = size_t(draw.vertex_count) * draw.vertex_stride;
    const size_t old_vertices = batch_vertices_.size(), old_indices = batch_indices_.size();
    uint32_t triangles = 0u;
    try {
        const auto stage = [&](const void *vertices, const void *indices, uint32_t line) {
            const auto *bytes = static_cast<const uint8_t *>(vertices);
            batch_vertices_.insert(batch_vertices_.end(), bytes, bytes + vertex_bytes);
            const auto *source = static_cast<const uint16_t *>(indices);
            const size_t at = batch_indices_.size();
            batch_indices_.resize(at + draw.index_count);
            for (uint32_t i = 0u; i < draw.index_count; ++i) {
                batch_indices_[at + i] = static_cast<uint16_t>(source[i] + line * draw.vertex_count);
            }
        };
        if (!merged_before) {
            for (uint32_t line = 0u; line < batch_run_; ++line) {
                const CapturedCommand &single = commands_[first + line];
                stage(payload_.data() + single.offsets[0], payload_.data() + single.offsets[1], line);
                triangles += single.value.data.draw.triangle_count;
            }
        }
        stage(draw.vertex_bytes, draw.index_bytes, batch_run_);
        // Reserved now so flushLineBatch never allocates.
        const size_t need = payload_.size() + (batch_vertices_.size() + 7u) / 8u +
            (batch_indices_.size() * sizeof(uint16_t) + 7u) / 8u;
        if (need > payload_.capacity()) payload_.reserve(need + need / 2u);
    } catch (const std::bad_alloc &) {
        batch_vertices_.resize(old_vertices);
        batch_indices_.resize(old_indices);
        return false;
    } catch (const std::length_error &) {
        batch_vertices_.resize(old_vertices);
        batch_indices_.resize(old_indices);
        return false;
    }
    CapturedCommand &head = commands_[first];
    Draw &merged = head.value.data.draw;
    if (!merged_before) {
        // The run's lines are the newest commands and records: any record ends a run.
        for (uint32_t line = 1u; line < batch_run_; ++line) {
            commands_.pop_back();
            entries_.pop_back();
        }
        merged.triangle_count = triangles;
    }
    ++batch_run_;
    merged.vertex_count = batch_run_ * draw.vertex_count;
    merged.index_count = batch_run_ * draw.index_count;
    merged.triangle_count += draw.triangle_count;
    head.merged = batch_run_;
    return true;
}

// Ends the open run, moving staged batch geometry into the payload within the capacity mergeLine reserved.
void D3dCapturePacket::flushLineBatch()
{
    if (batch_run_ == 0u) return;
    batch_run_ = 0u;
    if (batch_vertices_.empty()) return;
    CapturedCommand &batch = commands_.back();
    const auto append = [&](const void *source, size_t size) {
        const size_t offset = payload_.size(), words = (size + 7u) / 8u;
        payload_.resize(offset + words);
        payload_[offset + words - 1u] = 0u;
        std::memcpy(payload_.data() + offset, source, size);
        return offset;
    };
    batch.offsets[0] = append(batch_vertices_.data(), batch_vertices_.size());
    batch.offsets[1] = append(batch_indices_.data(), batch_indices_.size() * sizeof(uint16_t));
    batch_vertices_.clear();
    batch_indices_.clear();
}

size_t D3dCapturePacket::capturePayload(const void *source, size_t size)
{
    const uint64_t key = spanKey(source, size);
    if (!spans_.empty()) {
        const size_t mask = spans_.size() - 1u;
        for (size_t slot = spanSlot(key, mask); spans_[slot].offset != null_offset; slot = (slot + 1u) & mask) {
            const Span &span = spans_[slot];
            if (span.key == key && span.size == size && (size == 0u ||
                std::memcmp(source, payload_.data() + span.offset, size) == 0)) {
                return span.offset;
            }
        }
    }
    const size_t offset = payload_.size();
    // Preserve non-null empty spans without reading their source.
    const size_t words = size == 0u ? 1u : (size + 7u) / 8u;
    if (words > payload_.max_size() - offset) throw std::length_error("capture payload");
    payload_.resize(offset + words);
    // The allocator leaves new words uninitialized; define the tail before it can be relocated.
    payload_[offset + words - 1u] = 0u;
    if (size != 0u) std::memcpy(payload_.data() + offset, source, size);
    insertSpan(key, size, offset);
    return offset;
}

void D3dCapturePacket::insertSpan(uint64_t key, size_t size, size_t offset)
{
    if ((span_count_ + 1u) * 2u > spans_.size()) {
        std::vector<Span> grown(spans_.empty() ? 1024u : spans_.size() * 2u, Span{0u, 0u, null_offset});
        const size_t mask = grown.size() - 1u;
        for (const Span &span : spans_) {
            if (span.offset == null_offset) continue;
            size_t slot = spanSlot(span.key, mask);
            while (grown[slot].offset != null_offset) slot = (slot + 1u) & mask;
            grown[slot] = span;
        }
        spans_.swap(grown);
    }
    const size_t mask = spans_.size() - 1u;
    size_t slot = spanSlot(key, mask);
    while (spans_[slot].offset != null_offset) slot = (slot + 1u) & mask;
    spans_[slot] = Span{key, size, offset};
    ++span_count_;
}

void D3dCapturePacket::clearSpans()
{
    if (span_count_ == 0u) return;
    std::fill(spans_.begin(), spans_.end(), Span{0u, 0u, null_offset});
    span_count_ = 0u;
}

/* The key names the guest span, its length and sampled contents. A rewrite that
   leaves every sampled word intact is missed, the same gamble the presenter's
   texture fingerprint takes; lock and Register wrappers normally invalidate it. */
uint64_t D3dCapturePacket::residentKey(uint32_t address, const void *bytes, size_t size) const
{
    return (recompD3dTextureFingerprint(bytes, size) ^
        (static_cast<uint64_t>(address) * 0x9e3779b97f4a7c15ull)) * 0x100000001b3ull;
}

// Returns the standing copy's word offset, storing it first when it is new.
size_t D3dCapturePacket::residentReuse(uint64_t key, uint32_t address, const void *bytes, size_t size)
{
    const auto found = resident_index_.find(key);
    if (found != resident_index_.end() && resident_[found->second].live &&
        resident_[found->second].address == address && resident_[found->second].size == size) {
        return resident_[found->second].offset;
    }
    if (resident_live_ >= kResidentSpanLimit) return null_offset;
    const size_t offset = resident_used_;
    const size_t words = size == 0u ? 1u : (size + 7u) / 8u;
    if (words > resident_bytes_.max_size() - offset ||
        (offset + words) * 8u > kResidentByteLimit) {
        return null_offset;
    }
    bool stored = false;
    const size_t old_resident = resident_.size();
    try {
        resident_bytes_.resize(offset + words);
        resident_bytes_[offset + words - 1u] = 0u;
        if (size != 0u) std::memcpy(resident_bytes_.data() + offset, bytes, size);
        resident_.push_back({key, address, static_cast<uint32_t>(size), offset, true});
        resident_index_[key] = resident_.size() - 1u;
        stored = true;
    } catch (const std::bad_alloc &) {
    } catch (const std::length_error &) {
    }
    if (!stored) {
        resident_.resize(old_resident);
        resident_bytes_.resize(offset);
        return null_offset;
    }
    resident_used_ += words;
    resident_live_ += 1u;
    resident_added_ += words;
    return offset;
}

/* A lock or Register covers [base, base + size): its standing copies are stale.
   Bytes already queued for this fill stay valid; the arena is append-only. */
void D3dCapturePacket::dropResident(uint32_t base, uint32_t size)
{
    // A release may name the cached alias the presenter folds in d3d_backend_release_memory.
    if (base >= RECOMP_XBOX_CACHED_ALIAS && base < RECOMP_XBOX_CACHED_ALIAS + RECOMP_XBOX_RAM_SIZE) {
        base -= RECOMP_XBOX_CACHED_ALIAS;
    }
    const uint64_t first = base, last = uint64_t(base) + size;
    for (size_t i = 0u; i < resident_.size(); ++i) {
        Resident &entry = resident_[i];
        if (!entry.live) continue;
        const uint64_t span_last = uint64_t(entry.address) + entry.size;
        if (entry.address >= last || first >= span_last) continue;
        entry.live = false;
        const auto found = resident_index_.find(entry.key);
        // A newer copy of the same span can own the key; leave that one standing.
        if (found != resident_index_.end() && found->second == i) resident_index_.erase(found);
        --resident_live_;
    }
}

void D3dCapturePacket::clearResident()
{
    resident_.clear();
    resident_index_.clear();
    resident_bytes_.clear();
    resident_used_ = 0u;
    resident_live_ = 0u;
}

RecompD3dPresenterError D3dCapturePacket::addRecord(
    Kind kind, uint32_t base, uint32_t size)
{
    if (sealed_) return RECOMP_D3D_PRESENTER_INVALID_ARGUMENT;
    flushLineBatch();
    try {
        entries_.push_back({{kind, base, size}, 0u});
        return RECOMP_D3D_PRESENTER_OK;
    } catch (const std::bad_alloc &) {
    } catch (const std::length_error &) {
    }
    return RECOMP_D3D_PRESENTER_OUT_OF_MEMORY;
}

RecompD3dPresenterError D3dCapturePacket::addRelease(uint32_t base, uint32_t size)
{
    dropResident(base, size);
    return addRecord(RELEASE, base, size);
}

RecompD3dPresenterError D3dCapturePacket::addInvalidate(uint32_t base, uint32_t size)
{
    dropResident(base, size);
    return addRecord(INVALIDATE, base, size);
}

RecompD3dPresenterError D3dCapturePacket::addReport()
{
    return addRecord(REPORT, 0u, 0u);
}

void D3dCapturePacket::seal()
{
    if (sealed_) return;
    flushLineBatch();
    for (auto &captured : commands_) {
        if (captured.value.type != RECOMP_D3D_PRESENTER_COMMAND_DRAW &&
            captured.value.type != RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE) continue;
        for (size_t i = 0u; i < 8u; ++i) {
            const bool resident = (captured.resident_mask & (1u << i)) != 0u;
            const uint64_t *words = resident ? resident_bytes_.data() : payload_.data();
            captured.value.data.draw.*pointer_fields[i] = captured.offsets[i] == null_offset
                ? nullptr : words + captured.offsets[i];
        }
        captured.value.data.draw.program = captured.program_offset == null_offset
            ? nullptr
            : reinterpret_cast<const RecompD3dVertexProgram *>(payload_.data() + captured.program_offset);
    }
    sealed_ = true;
}

size_t D3dCapturePacket::count() const
{
    return entries_.size();
}

const D3dCapturePacket::Record &D3dCapturePacket::record(size_t index) const
{
    return entries_[index].record;
}

const RecompD3dPresenterCommand &D3dCapturePacket::command(size_t index) const
{
    assert(sealed_ && entries_[index].record.kind == COMMAND);
    return commands_[entries_[index].command_index].value;
}

uint32_t D3dCapturePacket::mergedDraws(size_t index) const
{
    assert(sealed_ && entries_[index].record.kind == COMMAND);
    return commands_[entries_[index].command_index].merged;
}

void D3dCapturePacket::clear()
{
    entries_.clear();
    commands_.clear();
    payload_.clear();
    clearSpans();
    batch_run_ = 0u;
    batch_vertices_.clear();
    batch_indices_.clear();
    // Standing texture bytes and their table outlive the fill that copied them.
    resident_added_ = 0u;
    sealed_ = false;
}

uint64_t D3dCapturePacket::bytes() const
{
    return uint64_t(commands_.size()) * sizeof(RecompD3dPresenterCommand) +
        uint64_t(entries_.size()) * sizeof(Record) + uint64_t(payload_.size()) * sizeof(uint64_t) +
        uint64_t(resident_added_) * sizeof(uint64_t) +
        uint64_t(batch_vertices_.size()) + uint64_t(batch_indices_.size()) * sizeof(uint16_t);
}
