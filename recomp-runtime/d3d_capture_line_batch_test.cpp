// SPDX-License-Identifier: GPL-3.0-or-later
// D3dCapturePacket LINELIST run batching (setLineBatchMin): merging, splits, caps, moves and out of memory.
#include "d3d_presenter_capture.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <utility>
#include <vector>

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "FAIL capture line batch line %d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

// Counts down to one failed allocation so line batching's out-of-memory rollback runs.
static int fail_new_countdown = 0;

void *operator new(std::size_t size)
{
    if (fail_new_countdown != 0 && --fail_new_countdown == 0) throw std::bad_alloc();
    if (void *pointer = std::malloc(size == 0u ? 1u : size)) return pointer;
    throw std::bad_alloc();
}

void operator delete(void *pointer) noexcept
{
    std::free(pointer);
}

void operator delete(void *pointer, std::size_t) noexcept
{
    std::free(pointer);
}

namespace {

// The presenters' setting: D3dFrameInterpolator::kMaxBucketMatch + 1.
constexpr uint32_t kMin = 33u;

struct LineVertex { float x, y, z; uint32_t color; };

RecompD3dPresenterCommand lineCommand(const LineVertex *vertices, uint32_t vertex_count,
    const uint16_t *indices, uint32_t index_count)
{
    RecompD3dPresenterCommand command{};
    command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
    auto &draw = command.data.draw;
    draw.primitive_type = RECOMP_D3D_PT_LINELIST;
    draw.fvf = 0x042u;
    draw.vertex_bytes = vertices;
    draw.vertex_count = vertex_count;
    draw.vertex_stride = sizeof(LineVertex);
    draw.index_bytes = indices;
    draw.index_count = index_count;
    draw.triangle_count = index_count / 2u;
    draw.has_transform = draw.has_interp_transforms = true;
    draw.interp_source.vertex_address = 0x60u;
    draw.blend.color_write_mask = 15u;
    draw.line_width = 3.0f;
    for (unsigned j = 0u; j < 16u; j += 5u) {
        draw.transform[j] = draw.projection[j] = draw.view_projection[j] =
            draw.interp_view[j] = draw.interp_world[0][j] = 1.0f;
    }
    return command;
}

D3dCapturePacket batchingPacket()
{
    D3dCapturePacket packet;
    packet.setLineBatchMin(kMin);
    return packet;
}

} // namespace

int main()
{
    LineVertex lines[4][2];
    for (unsigned l = 0u; l < 4u; ++l) {
        for (unsigned v = 0u; v < 2u; ++v) {
            lines[l][v] = {0.1f * l, 0.5f * v, 0.5f, 0xc0a0c0ffu + l};
        }
    }
    const uint16_t reversed[2] = {1u, 0u};
    const auto line = [&](unsigned l) { return lineCommand(lines[l & 3u], 2u, reversed, 2u); };
    const auto addLines = [&](D3dCapturePacket &packet, unsigned count) {
        for (unsigned l = 0u; l < count; ++l) {
            if (packet.add(line(l)) != RECOMP_D3D_PRESENTER_OK) return false;
        }
        return true;
    };
    const auto allSingle = [](const D3dCapturePacket &packet) {
        for (size_t i = 0u; i < packet.count(); ++i) {
            if (packet.mergedDraws(i) != 1u) return false;
        }
        return true;
    };

    // Off by default, and shorter runs stay one command per draw.
    {
        D3dCapturePacket off;
        CHECK(addLines(off, 40u));
        off.seal();
        CHECK(off.count() == 40u && allSingle(off));
        D3dCapturePacket shorter = batchingPacket();
        CHECK(addLines(shorter, kMin - 1u));
        shorter.seal();
        CHECK(shorter.count() == kMin - 1u && allSingle(shorter));
        CHECK(std::memcmp(shorter.command(5u).data.draw.vertex_bytes, lines[1], sizeof lines[1]) == 0);
    }

    // A run merges at its kMin-th line, with rebased indices; the sources may change afterwards.
    {
        D3dCapturePacket packet = batchingPacket();
        CHECK(addLines(packet, kMin - 1u));
        const uint64_t unmerged_bytes = packet.bytes();
        CHECK(addLines(packet, 1u));
        // Folding the run's commands into one shrinks the packet; staged lines still count.
        const uint64_t merged_bytes = packet.bytes();
        CHECK(merged_bytes < unmerged_bytes);
        CHECK(addLines(packet, 40u - kMin));
        CHECK(packet.bytes() > merged_bytes);
        LineVertex expected[40][2];
        for (unsigned l = 0u; l < 40u; ++l) {
            const unsigned source = l < kMin - 1u ? l : l < kMin ? 0u : l - kMin;
            expected[l][0] = lines[source & 3u][0];
            expected[l][1] = lines[source & 3u][1];
        }
        LineVertex saved[4][2];
        std::memcpy(saved, lines, sizeof lines);
        std::memset(lines, 0xee, sizeof lines);
        packet.seal();
        CHECK(packet.count() == 1u && packet.mergedDraws(0u) == 40u);
        const auto &draw = packet.command(0u).data.draw;
        CHECK(draw.vertex_count == 80u && draw.index_count == 80u && draw.triangle_count == 40u);
        CHECK(reinterpret_cast<uintptr_t>(draw.vertex_bytes) % 8u == 0u &&
            reinterpret_cast<uintptr_t>(draw.index_bytes) % 8u == 0u);
        CHECK(std::memcmp(draw.vertex_bytes, expected, sizeof expected) == 0);
        const auto *indices = static_cast<const uint16_t *>(draw.index_bytes);
        for (uint16_t i = 0u; i < 80u; ++i) CHECK(indices[i] == (i ^ 1u));
        std::memcpy(lines, saved, sizeof lines);
    }

    // Each difference ends the run: the changed draw stays its own command. With `both`,
    // every draw changes, so they match but may not batch at all.
    const auto splits = [&](auto &&change, bool both = false) {
        D3dCapturePacket packet = batchingPacket();
        for (unsigned l = 0u; l <= kMin; ++l) {
            auto command = line(l);
            if (both || l == kMin) change(command);
            if (packet.add(command) != RECOMP_D3D_PRESENTER_OK) return false;
        }
        packet.seal();
        if (both) return packet.count() == kMin + 1u && allSingle(packet);
        return packet.count() == 2u && packet.mergedDraws(0u) == kMin && packet.mergedDraws(1u) == 1u &&
            packet.command(0u).data.draw.vertex_count == 2u * kMin &&
            std::memcmp(packet.command(1u).data.draw.vertex_bytes, lines[kMin & 3u], sizeof lines[0]) == 0;
    };
    using Command = RecompD3dPresenterCommand;
    CHECK(!splits([](Command &) {}));
    CHECK(!splits([](Command &c) { c.data.draw.interp_world[1][0] = 2.0f; }));  // past blend_weight_count
    CHECK(splits([](Command &c) { c.data.draw.blend.blend_enable = true; }));
    CHECK(splits([](Command &c) { c.data.draw.transform[12] = 0.25f; }));
    CHECK(splits([](Command &c) { c.data.draw.interp_world[0][12] = 0.25f; }));
    CHECK(splits([](Command &c) { c.data.draw.interp_view[14] = 2.0f; }));
    CHECK(splits([](Command &c) { c.data.draw.interp_source.vertex_address = 0x61u; }));
    CHECK(splits([](Command &c) { c.data.draw.interp_source.index_address = 0x80u; }));
    CHECK(splits([](Command &c) { c.data.draw.has_interp_transforms = false; }));
    CHECK(splits([](Command &c) { c.data.draw.interp_source.vertex_address = 0u; }, true));
    CHECK(splits([](Command &c) { c.data.draw.target.offscreen = true; }, true));
    CHECK(splits([](Command &c) { c.data.draw.fvf = 0x044u; c.data.draw.has_transform = false; }, true));
    CHECK(splits([](Command &c) { c.data.draw.texture.linear = true; }, true));
    CHECK(splits([](Command &c) { c.data.draw.texture.format_byte = 0x12u; }, true));
    CHECK(splits([](Command &c) { c.data.draw.reflection_stage2_texture.linear = true; }, true));
    CHECK(splits([](Command &c) { c.data.draw.alpha_mask.format_byte = 0x12u; }, true));
    CHECK(splits([](Command &c) { c.data.draw.program_count = 1u; }, true));
    CHECK(splits([](Command &c) { c.data.draw.primitive_type = RECOMP_D3D_PT_TRIANGLELIST; }, true));
    static const uint16_t out_of_range[2] = {0u, 2u};
    CHECK(splits([](Command &c) { c.data.draw.index_bytes = out_of_range; }));
    CHECK(splits([](Command &c) { c.data.draw.index_bytes = out_of_range; }, true));
    static const uint16_t two_lines[4] = {0u, 1u, 1u, 0u};
    CHECK(splits([](Command &c) { c.data.draw.index_bytes = two_lines; c.data.draw.index_count = 4u; }));
    // A break before kMin restarts the count.
    {
        D3dCapturePacket packet = batchingPacket();
        CHECK(addLines(packet, 20u));
        auto other = line(0u);
        other.data.draw.interp_source.vertex_address = 0x61u;
        CHECK(packet.add(other) == RECOMP_D3D_PRESENTER_OK);
        CHECK(addLines(packet, 20u));
        packet.seal();
        CHECK(packet.count() == 41u && allSingle(packet));
    }

    // Records between lines split runs; matching texture bytes merge, rewritten ones split.
    {
        uint32_t texel = 0xff00ff00u;
        const auto textured = [&](unsigned l) {
            auto command = line(l);
            command.data.draw.has_texture = true;
            command.data.draw.texture.data = 0x300000u;
            command.data.draw.texture.format_byte = RECOMP_D3D_TEXTURE_FORMAT_A8R8G8B8;
            command.data.draw.texture_bytes = &texel;
            command.data.draw.texture_byte_count = sizeof texel;
            return command;
        };
        D3dCapturePacket packet = batchingPacket();
        CHECK(addLines(packet, kMin - 1u));
        CHECK(packet.addRelease(0x123000u, 0x100u) == RECOMP_D3D_PRESENTER_OK);
        CHECK(addLines(packet, 1u));
        CHECK(packet.addReport() == RECOMP_D3D_PRESENTER_OK);
        for (unsigned l = 0u; l < kMin; ++l) CHECK(packet.add(textured(l)) == RECOMP_D3D_PRESENTER_OK);
        texel = 0xffff0000u;
        CHECK(packet.add(textured(0u)) == RECOMP_D3D_PRESENTER_OK);
        packet.seal();
        CHECK(packet.count() == kMin + 4u);
        CHECK(packet.record(kMin - 1u).kind == D3dCapturePacket::RELEASE);
        CHECK(packet.record(kMin + 1u).kind == D3dCapturePacket::REPORT);
        CHECK(packet.mergedDraws(kMin) == 1u && packet.mergedDraws(kMin + 2u) == kMin &&
            packet.mergedDraws(kMin + 3u) == 1u);
        CHECK(*static_cast<const uint32_t *>(packet.command(kMin + 2u).data.draw.texture_bytes) == 0xff00ff00u);
        CHECK(*static_cast<const uint32_t *>(packet.command(kMin + 3u).data.draw.texture_bytes) == 0xffff0000u);
    }

    // kRecompD3dMaxAaLineIndices (3640 lines, max 65520 antialiased vertices) ends a run; so do 65536 vertices.
    {
        constexpr uint32_t kMaxLines = kRecompD3dMaxAaLineIndices / 2u;
        D3dCapturePacket packet = batchingPacket();
        CHECK(addLines(packet, kMaxLines + 1u));
        packet.seal();
        CHECK(packet.count() == 2u && packet.mergedDraws(0u) == kMaxLines && packet.mergedDraws(1u) == 1u);
        const auto &draw = packet.command(0u).data.draw;
        CHECK(draw.index_count == kRecompD3dMaxAaLineIndices && draw.vertex_count == kRecompD3dMaxAaLineIndices);
        const auto *indices = static_cast<const uint16_t *>(draw.index_bytes);
        CHECK(indices[7278] == 7279u && indices[7279] == 7278u);
        CHECK(std::memcmp(static_cast<const LineVertex *>(draw.vertex_bytes) + 7278u, lines[3], sizeof lines[3]) == 0);

        constexpr uint32_t kWide = 65536u / kMin;
        std::vector<LineVertex> wide(kWide, lines[1][0]);
        const uint16_t last[2] = {0u, static_cast<uint16_t>(kWide - 1u)};
        D3dCapturePacket big = batchingPacket();
        for (unsigned d = 0u; d <= kMin; ++d) {
            CHECK(big.add(lineCommand(wide.data(), kWide, last, 2u)) == RECOMP_D3D_PRESENTER_OK);
        }
        big.seal();
        CHECK(big.count() == 2u && big.mergedDraws(0u) == kMin && big.command(0u).data.draw.vertex_count == kMin * kWide);
        CHECK(static_cast<const uint16_t *>(big.command(0u).data.draw.index_bytes)[2u * kMin - 1u] == kMin * kWide - 1u);
    }

    // An open run survives a move before and after it merges; clear() drops it.
    {
        D3dCapturePacket packet = batchingPacket();
        CHECK(addLines(packet, 20u));
        D3dCapturePacket moved(std::move(packet));
        CHECK(addLines(moved, 20u));
        D3dCapturePacket assigned;
        assigned = std::move(moved);
        CHECK(addLines(assigned, 2u));
        assigned.seal();
        CHECK(assigned.count() == 1u && assigned.mergedDraws(0u) == 42u);
        CHECK(std::memcmp(static_cast<const LineVertex *>(assigned.command(0u).data.draw.vertex_bytes) + 2u * 41u,
            lines[1], sizeof lines[1]) == 0);

        assigned.clear();
        CHECK(addLines(assigned, kMin + 1u));
        assigned.clear();
        CHECK(addLines(assigned, kMin - 1u));
        assigned.clear();
        CHECK(addLines(assigned, 3u));
        assigned.seal();
        CHECK(assigned.count() == 3u && allSingle(assigned));
        CHECK(std::memcmp(assigned.command(2u).data.draw.vertex_bytes, lines[2], sizeof lines[2]) == 0);
    }

    // Out of memory while merging leaves the run's lines unmerged; the line starts the next run.
    {
        D3dCapturePacket packet = batchingPacket();
        CHECK(addLines(packet, kMin - 1u));
        fail_new_countdown = 1;
        CHECK(packet.add(line(kMin - 1u)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(fail_new_countdown == 0);
        CHECK(addLines(packet, kMin));
        packet.seal();
        CHECK(packet.count() == kMin && packet.mergedDraws(kMin - 1u) == kMin + 1u);
        CHECK(std::memcmp(packet.command(kMin - 1u).data.draw.vertex_bytes, lines[(kMin - 1u) & 3u],
            sizeof lines[0]) == 0);
        for (uint32_t i = 0u; i + 1u < kMin; ++i) {
            CHECK(packet.mergedDraws(i) == 1u && packet.command(i).data.draw.vertex_count == 2u);
            CHECK(std::memcmp(packet.command(i).data.draw.vertex_bytes, lines[i & 3u], sizeof lines[0]) == 0);
        }
    }

    std::puts("PASS capture line batching");
    return 0;
}
