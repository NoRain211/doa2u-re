#include "d3d_presenter_capture.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#define CHECK(condition) do { \
    if (!(condition)) { \
        std::fprintf(stderr, "FAIL capture line %d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

int main()
{
    using Draw = RecompD3dPresenterDrawCommand;
    const void *Draw::*fields[] = {
        &Draw::vertex_bytes, &Draw::index_bytes, &Draw::texture_bytes,
        &Draw::palette_bytes, &Draw::alpha_mask_bytes,
        &Draw::alpha_mask_palette, &Draw::reflection_bytes, &Draw::reflection_stage2_bytes,
    };
    const size_t sizes[] = {33u, 6u, 65u, 1024u, 17u, 1024u, 31u, 16u};
    std::array<std::vector<uint8_t>, 8> sources;
    RecompD3dPresenterCommand input{};
    input.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
    auto &draw = input.data.draw;
    draw.vertex_count = 3u;
    draw.vertex_stride = 11u;
    draw.index_count = 3u;
    draw.texture_byte_count = 65u;
    draw.palette_byte_count = 1024u;
    draw.alpha_mask_byte_count = 17u;
    draw.alpha_mask_palette_byte_count = 1024u;
    draw.reflection_byte_count = 31u;
    draw.reflection_stage2_byte_count = 16u;
    draw.texture.data = 0x101000u;
    draw.alpha_mask.data = 0x202000u;
    draw.reflection_texture.data = 0x303000u;
    // Swizzled, P8 and linear uploads all own their queued bytes.
    draw.texture.format_byte = draw.alpha_mask.format_byte =
        draw.reflection_texture.format_byte = 0u;
    draw.alpha_mask.format_byte = 0x0bu;
    draw.reflection_texture.format_byte = 0x12u;
    draw.depth_bias = -1;
    draw.slope_scaled_depth_bias = -0.25f;
    RecompD3dVertexProgram program{};
    program.tokens[135][3] = 0x12345678u;
    program.constants[191][3] = 1.25f;
    draw.program_count = 1u;
    draw.program = &program;
    draw.target.color.data = 0x404000u;
    draw.target.depth.data = 0x505000u;
    draw.directional.colors[7][3] = 0.75f;
    for (size_t i = 0u; i < sources.size(); ++i) {
        sources[i].assign(sizes[i], static_cast<uint8_t>(i + 1u));
        draw.*fields[i] = sources[i].data();
    }

    D3dCapturePacket packet;
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    for (size_t i = 0u; i < sources.size(); ++i) {
        std::fill(sources[i].begin(), sources[i].end(), static_cast<uint8_t>(i + 21u));
    }
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.addRelease(0x123000u, 0x456u) == RECOMP_D3D_PRESENTER_OK);
    for (auto &source : sources) std::fill(source.begin(), source.end(), 0xeeu);
    std::memset(&program, 0xee, sizeof program);
    packet.seal();
    CHECK(packet.count() == 3u);
    CHECK(packet.record(0).kind == D3dCapturePacket::COMMAND);
    CHECK(packet.record(1).kind == D3dCapturePacket::COMMAND);
    CHECK(packet.record(2).kind == D3dCapturePacket::RELEASE);
    CHECK(packet.record(2).base == 0x123000u && packet.record(2).size == 0x456u);
    for (size_t record = 0u; record < 2u; ++record) {
        const auto &captured = packet.command(record).data.draw;
        CHECK(reinterpret_cast<uintptr_t>(&packet.command(record)) % 8u == 0u);
        for (size_t i = 0u; i < sources.size(); ++i) {
            const auto *bytes = static_cast<const uint8_t *>(captured.*fields[i]);
            CHECK(bytes != sources[i].data());
            CHECK(reinterpret_cast<uintptr_t>(bytes) % 8u == 0u);
            CHECK(std::all_of(bytes, bytes + sizes[i], [=](uint8_t byte) {
                return byte == i + 1u + record * 20u;
            }));
        }
        CHECK(captured.texture.data == draw.texture.data);
        CHECK(captured.alpha_mask.data == draw.alpha_mask.data);
        CHECK(captured.reflection_texture.data == draw.reflection_texture.data);
        CHECK(captured.target.color.data == draw.target.color.data);
        CHECK(captured.target.depth.data == draw.target.depth.data);
        CHECK(captured.program != nullptr && captured.program != &program);
        CHECK(reinterpret_cast<uintptr_t>(captured.program) % alignof(RecompD3dVertexProgram) == 0u);
        CHECK(captured.program->tokens[135][3] == 0x12345678u);
        CHECK(captured.program->constants[191][3] == 1.25f);
        CHECK(captured.directional.colors[7][3] == 0.75f);
        CHECK(captured.depth_bias == -1 && captured.slope_scaled_depth_bias == -0.25f);
    }
    CHECK(packet.command(0).data.draw.program == packet.command(1).data.draw.program);
    const uint64_t sealed_bytes = packet.bytes();
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    CHECK(packet.addRelease(0u, 1u) == RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    CHECK(packet.addReport() == RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    packet.seal();
    CHECK(packet.count() == 3u && packet.bytes() == sealed_bytes);

    D3dCapturePacket moved(std::move(packet));
    const void *moved_vertices = moved.command(0).data.draw.vertex_bytes;
    const RecompD3dVertexProgram *moved_program = moved.command(0).data.draw.program;
    packet.clear();
    packet = std::move(moved);
    CHECK(packet.command(0).data.draw.vertex_bytes == moved_vertices);
    CHECK(packet.command(0).data.draw.program == moved_program);
    CHECK(moved_program->tokens[135][3] == 0x12345678u && moved_program->constants[191][3] == 1.25f);
    CHECK(*static_cast<const uint8_t *>(moved_vertices) == 1u);
    packet.clear();
    CHECK(packet.count() == 0u && packet.bytes() == 0u);

    program = {};
    program.tokens[135][3] = 0x12345678u;
    program.constants[191][3] = 1.25f;
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    const uint64_t first_bytes = packet.bytes();
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    const uint64_t dedup_delta = packet.bytes() - first_bytes;
    CHECK(dedup_delta == sizeof(RecompD3dPresenterCommand) + sizeof(D3dCapturePacket::Record));
    sources[0][0] = 0xabu;
    const uint64_t before_changed = packet.bytes();
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.bytes() - before_changed > dedup_delta);
    sources[0][0] = 0xeeu;
    const uint64_t before_reverted = packet.bytes();
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.bytes() - before_reverted == dedup_delta);
    program.constants[0][0] = 9.5f;
    const uint64_t before_program_change = packet.bytes();
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.bytes() - before_program_change == dedup_delta + sizeof(RecompD3dVertexProgram));
    program.constants[0][0] = 0.0f;
    const uint64_t before_program_revert = packet.bytes();
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.bytes() - before_program_revert == dedup_delta);

    const size_t before_count = packet.count();
    const uint64_t before_bytes = packet.bytes();
    RecompD3dPresenterCommand invalid = input;
    invalid.data.draw.vertex_count = UINT32_MAX;
    invalid.data.draw.vertex_stride = UINT32_MAX;
    CHECK(packet.add(invalid) == RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    invalid = input;
    invalid.data.draw.index_count = UINT32_MAX;
    CHECK(packet.add(invalid) == RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    uint32_t Draw::*counts[] = {
        &Draw::texture_byte_count, &Draw::palette_byte_count,
        &Draw::alpha_mask_byte_count, &Draw::alpha_mask_palette_byte_count,
        &Draw::reflection_byte_count,
    };
    for (auto field : counts) {
        invalid = input;
        invalid.data.draw.*field = UINT32_MAX;
        CHECK(packet.add(invalid) == RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    }
    invalid.type = static_cast<RecompD3dPresenterCommandType>(99);
    CHECK(packet.add(invalid) == RECOMP_D3D_PRESENTER_INVALID_ARGUMENT);
    CHECK(packet.count() == before_count && packet.bytes() == before_bytes);
    packet.seal();
    CHECK(packet.command(0).data.draw.vertex_bytes == packet.command(1).data.draw.vertex_bytes);
    CHECK(packet.command(0).data.draw.vertex_bytes == packet.command(3).data.draw.vertex_bytes);
    CHECK(*static_cast<const uint8_t *>(packet.command(2).data.draw.vertex_bytes) == 0xabu);
    CHECK(packet.command(0).data.draw.texture_bytes == packet.command(2).data.draw.texture_bytes);
    CHECK(packet.command(0).data.draw.program == packet.command(5).data.draw.program);
    CHECK(packet.command(4).data.draw.program != packet.command(0).data.draw.program);
    CHECK(packet.command(4).data.draw.program->constants[0][0] == 9.5f);
    CHECK(packet.command(0).data.draw.program->constants[0][0] == 0.0f);

    // Out-of-line RecompD3dVertexProgram survives caller stack buffer destruction,
    // and fixed-function draws (program_count == 0) clear captured.program to null.
    {
        D3dCapturePacket scoped_packet;
        {
            RecompD3dVertexProgram stack_program{};
            stack_program.tokens[0][0] = 0xdeadbeefu;
            stack_program.tokens[135][3] = 0xcafebabeu;
            stack_program.constants[42][2] = -3.75f;
            RecompD3dPresenterCommand cmd{};
            cmd.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
            cmd.data.draw.program_count = 4u;
            cmd.data.draw.program = &stack_program;
            CHECK(scoped_packet.add(cmd) == RECOMP_D3D_PRESENTER_OK);
            cmd.data.draw.program_count = 0u;
            CHECK(scoped_packet.add(cmd) == RECOMP_D3D_PRESENTER_OK);
            std::memset(&stack_program, 0xa5, sizeof stack_program);
        }
        scoped_packet.seal();
        const auto &prog_draw = scoped_packet.command(0).data.draw;
        CHECK(prog_draw.program != nullptr);
        CHECK(prog_draw.program->tokens[0][0] == 0xdeadbeefu);
        CHECK(prog_draw.program->tokens[135][3] == 0xcafebabeu);
        CHECK(prog_draw.program->constants[42][2] == -3.75f);
        CHECK(scoped_packet.command(1).data.draw.program == nullptr);
    }

    // Regression: stage1_mask_transform without has_reflection/texgen must still
    // copy reflection_stage1_transform instead of leaving reused slot garbage.
    {
        D3dCapturePacket mask_packet;
        RecompD3dPresenterCommand poison{};
        poison.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        poison.data.draw.has_reflection = true;
        for (float &v : poison.data.draw.reflection_stage1_transform) v = 999.0f;
        CHECK(mask_packet.add(poison) == RECOMP_D3D_PRESENTER_OK);
        mask_packet.clear(); // Retains capacity; next emplace_back reuses poisoned storage.

        RecompD3dPresenterCommand mask_draw{};
        mask_draw.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        mask_draw.data.draw.stage1_alpha_mask = true;
        mask_draw.data.draw.stage1_mask_transform = true;
        for (size_t i = 0u; i < 16u; ++i) {
            mask_draw.data.draw.reflection_stage1_transform[i] = static_cast<float>(i + 1u);
        }
        CHECK(mask_packet.add(mask_draw) == RECOMP_D3D_PRESENTER_OK);
        mask_packet.seal();
        const auto &captured = mask_packet.command(0).data.draw;
        CHECK(!captured.has_reflection && captured.stage1_mask_transform);
        for (size_t i = 0u; i < 16u; ++i) {
            CHECK(captured.reflection_stage1_transform[i] == static_cast<float>(i + 1u));
        }
    }

    packet.clear();
    RecompD3dPresenterCommand value{};
    value.type = RECOMP_D3D_PRESENTER_COMMAND_CLEAR;
    value.data.clear.color = 0xabcdef12u;
    value.data.clear.z = 0.5f;
    CHECK(packet.add(value) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.addReport() == RECOMP_D3D_PRESENTER_OK);
    value = {};
    value.type = RECOMP_D3D_PRESENTER_COMMAND_PRESENT;
    value.data.present.swap_counter = 42u;
    CHECK(packet.add(value) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.addRelease(7u, 9u) == RECOMP_D3D_PRESENTER_OK);
    value = {};
    value.type = RECOMP_D3D_PRESENTER_COMMAND_GAMMA;
    std::memset(value.data.gamma, 0x7au, sizeof value.data.gamma);
    CHECK(packet.add(value) == RECOMP_D3D_PRESENTER_OK);
    value = {};
    value.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
    value.data.draw.texture.format_byte = value.data.draw.alpha_mask.format_byte =
        value.data.draw.reflection_texture.format_byte = 0x12u;
    for (size_t i = 0u; i < sources.size(); ++i) value.data.draw.*fields[i] = sources[i].data();
    // Lit and reflective: the guarded sections are captured.
    value.data.draw.directional.enabled = true;
    value.data.draw.has_reflection = true;
    value.data.draw.reflection_world_view[12] = 3.0f;
    value.data.draw.reflection_blend_normal[2][15] = 4.0f;
    value.data.draw.reflection_stage1_transform[3] = 5.0f;
    value.data.draw.reflection_diffuse[2] = 0.5f;
    value.data.draw.directional.world_transforms[3][14] = 12.0f;
    value.data.draw.directional.positions[7][2] = 30.0f;
    value.data.draw.directional.positions[7][3] = 1.0f;
    value.data.draw.directional.attenuation[7][1] = 0.05f;
    value.data.draw.directional.attenuation[7][3] = 100.0f;
    value.data.draw.directional.ambient[7][0] = 0.25f;
    CHECK(packet.add(value) == RECOMP_D3D_PRESENTER_OK);
    value.data.draw.directional = {};
    // Unlit stage selection without reflection keeps the stage and flags.
    value.data.draw.directional.stage_mode = true;
    value.data.draw.directional.stage[2] = 1.0f;
    value.data.draw.has_reflection = false;
    value.data.draw.texture.format_byte = 0u; // Swizzled uploads also own their bytes.
    CHECK(packet.add(value) == RECOMP_D3D_PRESENTER_OK);
    for (auto field : fields) value.data.draw.*field = nullptr;
    value.data.draw.texture_byte_count = 12u;
    // Projected texgen alone still reads the reflection matrices.
    value.data.draw.texgen_projected = true;
    value.data.draw.reflection_transform[5] = 2.5f;
    value.data.draw.projected_stage_count = 2u;
    value.data.draw.projected_slots[1] = -1;
    value.data.draw.projected_transforms[1][12] = 0.5f;
    CHECK(packet.add(value) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(packet.count() == 8u);
    CHECK(packet.command(0).data.clear.color == 0xabcdef12u);
    CHECK(packet.command(0).data.clear.z == 0.5f);
    CHECK(packet.record(1).kind == D3dCapturePacket::REPORT);
    CHECK(packet.command(2).data.present.swap_counter == 42u);
    CHECK(packet.record(3).kind == D3dCapturePacket::RELEASE);
    for (const auto &plane : packet.command(4).data.gamma) {
        for (uint8_t byte : plane) CHECK(byte == 0x7au);
    }
    for (size_t i = 0u; i < sources.size(); ++i) {
        CHECK(packet.command(5).data.draw.*fields[i] != nullptr);
        CHECK(packet.command(5).data.draw.*fields[i] != sources[i].data());
        CHECK(packet.command(7).data.draw.*fields[i] == nullptr);
    }
    CHECK(packet.command(5).data.draw.directional.world_transforms[3][14] == 12.0f);
    CHECK(packet.command(5).data.draw.directional.positions[7][2] == 30.0f);
    CHECK(packet.command(5).data.draw.directional.positions[7][3] == 1.0f);
    CHECK(packet.command(5).data.draw.directional.attenuation[7][1] == 0.05f);
    CHECK(packet.command(5).data.draw.directional.attenuation[7][3] == 100.0f);
    CHECK(packet.command(5).data.draw.directional.ambient[7][0] == 0.25f);
    CHECK(packet.command(5).data.draw.directional.enabled && packet.command(5).data.draw.has_reflection);
    CHECK(packet.command(5).data.draw.reflection_world_view[12] == 3.0f);
    CHECK(packet.command(5).data.draw.reflection_blend_normal[2][15] == 4.0f);
    CHECK(packet.command(5).data.draw.reflection_stage1_transform[3] == 5.0f);
    CHECK(packet.command(5).data.draw.reflection_diffuse[2] == 0.5f);
    CHECK(!packet.command(6).data.draw.directional.enabled && !packet.command(6).data.draw.has_reflection);
    CHECK(packet.command(6).data.draw.directional.stage_mode && packet.command(6).data.draw.directional.stage[2] == 1.0f);
    CHECK(packet.command(7).data.draw.texgen_projected && packet.command(7).data.draw.reflection_transform[5] == 2.5f);
    CHECK(packet.command(7).data.draw.projected_stage_count == 2u && packet.command(7).data.draw.projected_slots[1] == -1 &&
        packet.command(7).data.draw.projected_transforms[1][12] == 0.5f);
    CHECK(packet.command(6).data.draw.texture_bytes != sources[2].data());
    CHECK(packet.command(6).data.draw.vertex_bytes != sources[0].data());
    packet.clear();
    value = {};
    value.type = RECOMP_D3D_PRESENTER_COMMAND_COPY_MAIN_COLOR;
    value.data.copy_destination.data = 0x280000u;
    CHECK(packet.add(value) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(packet.command(0).data.copy_destination.data == 0x280000u);
    packet.clear();
    input.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE;
    input.data.draw.program_count = 0u;
    for (size_t i = 2u; i < sources.size(); ++i)
        input.data.draw.*fields[i] = reinterpret_cast<const void *>(1u);
    for (auto field : counts) input.data.draw.*field = UINT32_MAX;
    input.data.draw.reflection_stage2_byte_count = UINT32_MAX;
    CHECK(packet.add(input) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(packet.command(0).type == RECOMP_D3D_PRESENTER_COMMAND_DRAW_COVERAGE);
    const auto &geometry = packet.command(0).data.draw;
    for (size_t i = 0u; i < 2u; ++i) {
        CHECK(geometry.*fields[i] != sources[i].data());
        CHECK(std::memcmp(geometry.*fields[i], sources[i].data(), sizes[i]) == 0);
    }
    for (size_t i = 2u; i < sources.size(); ++i) CHECK(geometry.*fields[i] == nullptr);
    CHECK(geometry.program == nullptr);

    packet.clear();
    RecompD3dPresenterCommand vertices{};
    vertices.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
    vertices.data.draw.vertex_count = 3u;
    vertices.data.draw.vertex_stride = 11u;
    vertices.data.draw.vertex_bytes = sources[0].data();
    sources[0][0] = sources[0][1] = 0u;
    const std::vector<uint8_t> early_vertices = sources[0];
    for (size_t i = 0u; i < 600u; ++i) {
        sources[0][0] = static_cast<uint8_t>(i);
        sources[0][1] = static_cast<uint8_t>(i >> 8);
        CHECK(packet.add(vertices) == RECOMP_D3D_PRESENTER_OK);
    }
    sources[0] = early_vertices;
    CHECK(packet.add(vertices) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(packet.command(600).data.draw.vertex_bytes == packet.command(0).data.draw.vertex_bytes);
    CHECK(std::memcmp(packet.command(600).data.draw.vertex_bytes, early_vertices.data(), early_vertices.size()) == 0);

    packet.clear();
    sources[0][0] = 0x11u;
    CHECK(packet.add(vertices) == RECOMP_D3D_PRESENTER_OK);
    const std::vector<uint8_t> first_vertices = sources[0];
    sources[0][0] = 0x22u;
    CHECK(packet.add(vertices) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(packet.command(0).data.draw.vertex_bytes != packet.command(1).data.draw.vertex_bytes);
    CHECK(std::memcmp(packet.command(0).data.draw.vertex_bytes, first_vertices.data(), first_vertices.size()) == 0);
    CHECK(std::memcmp(packet.command(1).data.draw.vertex_bytes, sources[0].data(), sources[0].size()) == 0);
    // Standing texture bytes: a later fill reuses them until a lock or release
    // drops the span; sampled changes are copied, palettes and linear surfaces
    // always are.
    std::vector<uint8_t> texture(4096u), linear(4096u), palette(1024u);
    for (size_t i = 0u; i < texture.size(); ++i) {
        texture[i] = static_cast<uint8_t>(i);
        linear[i] = static_cast<uint8_t>(i + 3u);
    }
    for (size_t i = 0u; i < palette.size(); ++i) palette[i] = static_cast<uint8_t>(i + 7u);
    const auto standingDraw = [&](bool is_linear) {
        RecompD3dPresenterCommand command{};
        command.type = RECOMP_D3D_PRESENTER_COMMAND_DRAW;
        auto &lit = command.data.draw;
        lit.vertex_count = 3u;
        lit.vertex_stride = 11u;
        lit.index_count = 3u;
        lit.vertex_bytes = sources[0].data();
        lit.index_bytes = sources[1].data();
        lit.has_texture = true;
        lit.texture.format_byte = 0u;
        lit.texture.linear = is_linear;
        lit.texture.data = is_linear ? 0xa00000u : 0x900000u;
        lit.texture.width = lit.texture.height = 64u;
        lit.texture_bytes = is_linear ? linear.data() : texture.data();
        lit.texture_byte_count = 4096u;
        lit.palette_bytes = palette.data();
        lit.palette_byte_count = 1024u;
        return command;
    };

    packet.clear();
    CHECK(packet.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    const void *first_texture = packet.command(0).data.draw.texture_bytes;
    CHECK(std::memcmp(first_texture, texture.data(), texture.size()) == 0);
    CHECK(packet.command(0).data.draw.palette_bytes != palette.data());

    // An unsampled byte leaves the standing copy alone; the sampled word does not.
    texture[8] = 0xffu;
    palette[0] = 0x5au;
    packet.clear();
    CHECK(packet.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(packet.command(0).data.draw.texture_bytes == first_texture);
    CHECK(static_cast<const uint8_t *>(first_texture)[8] != 0xffu);
    // A palette names no address to drop, so it always refreshes.
    CHECK(static_cast<const uint8_t *>(packet.command(0).data.draw.palette_bytes)[0] == 0x5au);

    // A sampled word and a lock copy afresh; a release drops the span too.
    texture[0] = 0xfeu;
    packet.clear();
    CHECK(packet.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(static_cast<const uint8_t *>(packet.command(0).data.draw.texture_bytes)[0] == 0xfeu);
    texture[0] = 0u;

    packet.clear();
    CHECK(packet.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.addInvalidate(0x900000u, 4096u) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(std::memcmp(packet.command(2).data.draw.texture_bytes, texture.data(), texture.size()) == 0);

    packet.clear();
    CHECK(packet.addRelease(0x900000u, 4096u) == RECOMP_D3D_PRESENTER_OK);
    CHECK(packet.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(std::memcmp(packet.command(1).data.draw.texture_bytes, texture.data(), texture.size()) == 0);

    // Every packet keeps its own copy: a lock while another packet is open must
    // drop this one too, or a later fill serves the bytes from before the lock.
    {
        D3dCapturePacket older, open;
        CHECK(older.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
        older.seal();
        CHECK(open.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
        open.seal();
        texture[8] = 0x77u;  // outside every sampled word
        open.clear();
        older.clear();
        CHECK(open.addInvalidate(0x900000u, 4096u) == RECOMP_D3D_PRESENTER_OK);
        older.dropResident(0x900000u, 4096u);  // the presenter thread scans the other packets
        CHECK(older.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
        older.seal();
        CHECK(static_cast<const uint8_t *>(older.command(0).data.draw.texture_bytes)[8] == 0x77u);
        texture[8] = 0xffu;
    }

    // A moved-from packet keeps no resident counts and can fill again.
    {
        D3dCapturePacket source, target;
        CHECK(source.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
        D3dCapturePacket moved(std::move(source));
        CHECK(source.bytes() == 0u);
        target = std::move(moved);
        CHECK(moved.bytes() == 0u);
        CHECK(source.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(source.bytes() == target.bytes());
        source.seal();
        CHECK(std::memcmp(source.command(0).data.draw.texture_bytes, texture.data(), texture.size()) == 0);
        // A sealed packet's seal moves with it, so its source takes draws again.
        D3dCapturePacket sealed(std::move(source));
        CHECK(source.add(standingDraw(false)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(sealed.add(standingDraw(false)) != RECOMP_D3D_PRESENTER_OK);
    }

    // The mask and both reflection textures drop by their own addresses.
    {
        std::vector<uint8_t> mask(2048u, 0x21u), reflection(3072u, 0x31u), reflection2(2048u, 0x41u);
        const auto extraDraw = [&] {
            RecompD3dPresenterCommand command = standingDraw(false);
            auto &lit = command.data.draw;
            lit.has_alpha_mask = true;
            lit.alpha_mask.format_byte = 0u;
            lit.alpha_mask.data = 0xb00000u;
            lit.alpha_mask.width = lit.alpha_mask.height = 32u;
            lit.alpha_mask_bytes = mask.data();
            lit.alpha_mask_byte_count = static_cast<uint32_t>(mask.size());
            lit.has_reflection = true;
            lit.reflection_texture.format_byte = 0u;
            lit.reflection_texture.data = 0xc00000u;
            lit.reflection_texture.width = lit.reflection_texture.height = 48u;
            lit.reflection_bytes = reflection.data();
            lit.reflection_byte_count = static_cast<uint32_t>(reflection.size());
            lit.reflection_stage2 = true;
            lit.reflection_stage2_texture.format_byte = 0u;
            lit.reflection_stage2_texture.data = 0xd00000u;
            lit.reflection_stage2_texture.width = lit.reflection_stage2_texture.height = 32u;
            lit.reflection_stage2_bytes = reflection2.data();
            lit.reflection_stage2_byte_count = static_cast<uint32_t>(reflection2.size());
            return command;
        };
        packet.clear();
        CHECK(packet.add(extraDraw()) == RECOMP_D3D_PRESENTER_OK);
        packet.seal();
        CHECK(std::memcmp(packet.command(0).data.draw.alpha_mask_bytes, mask.data(), mask.size()) == 0);
        CHECK(std::memcmp(packet.command(0).data.draw.reflection_bytes, reflection.data(), reflection.size()) == 0);
        CHECK(std::memcmp(packet.command(0).data.draw.reflection_stage2_bytes, reflection2.data(), reflection2.size()) == 0);

        // Unsampled changes to all three: only the locked texture refreshes.
        mask[8] = 0x22u;
        reflection[8] = 0x32u;
        reflection2[8] = 0x42u;
        const auto stale = [&](const void *bytes, uint8_t expected) {
            return static_cast<const uint8_t *>(bytes)[8] == expected;
        };
        packet.clear();
        CHECK(packet.add(extraDraw()) == RECOMP_D3D_PRESENTER_OK);
        packet.seal();
        CHECK(stale(packet.command(0).data.draw.alpha_mask_bytes, 0x21u));
        CHECK(stale(packet.command(0).data.draw.reflection_bytes, 0x31u));
        CHECK(stale(packet.command(0).data.draw.reflection_stage2_bytes, 0x41u));

        packet.clear();
        CHECK(packet.addInvalidate(0xb00000u, static_cast<uint32_t>(mask.size())) == RECOMP_D3D_PRESENTER_OK);
        CHECK(packet.add(extraDraw()) == RECOMP_D3D_PRESENTER_OK);
        packet.seal();
        CHECK(stale(packet.command(1).data.draw.alpha_mask_bytes, 0x22u));
        CHECK(stale(packet.command(1).data.draw.reflection_bytes, 0x31u));
        CHECK(stale(packet.command(1).data.draw.reflection_stage2_bytes, 0x41u));

        packet.clear();
        CHECK(packet.addInvalidate(0xc00000u, static_cast<uint32_t>(reflection.size())) == RECOMP_D3D_PRESENTER_OK);
        CHECK(packet.add(extraDraw()) == RECOMP_D3D_PRESENTER_OK);
        packet.seal();
        CHECK(stale(packet.command(1).data.draw.reflection_bytes, 0x32u));
        CHECK(stale(packet.command(1).data.draw.reflection_stage2_bytes, 0x41u));

        packet.clear();
        CHECK(packet.addInvalidate(0xd00000u, static_cast<uint32_t>(reflection2.size())) == RECOMP_D3D_PRESENTER_OK);
        CHECK(packet.add(extraDraw()) == RECOMP_D3D_PRESENTER_OK);
        packet.seal();
        CHECK(stale(packet.command(1).data.draw.reflection_stage2_bytes, 0x42u));
    }

    // A linear surface is rewritten in place each frame and never stands.
    packet.clear();
    CHECK(packet.add(standingDraw(true)) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    const void *first_linear = packet.command(0).data.draw.texture_bytes;
    CHECK(std::memcmp(first_linear, linear.data(), linear.size()) == 0);
    linear[0] = 0x99u;
    packet.clear();
    CHECK(packet.add(standingDraw(true)) == RECOMP_D3D_PRESENTER_OK);
    packet.seal();
    CHECK(static_cast<const uint8_t *>(packet.command(0).data.draw.texture_bytes)[0] == 0x99u);

    // Small swizzled textures (<= 1024 B, including non-multiple-of-8 tail lengths)
    // hash every byte in residentKey() so any single-byte edit copies afresh.
    {
        const size_t small_sizes[] = {1u, 7u, 13u, 64u, 1023u, 1024u};
        for (size_t sz : small_sizes) {
            D3dCapturePacket small_packet;
            std::vector<uint8_t> data(sz);
            for (size_t i = 0u; i < sz; ++i) data[i] = static_cast<uint8_t>(i * 37u + 5u);
            auto makeSmallDraw = [&] {
                RecompD3dPresenterCommand cmd = standingDraw(false);
                cmd.data.draw.texture.data = 0x800000u;
                cmd.data.draw.texture_bytes = data.data();
                cmd.data.draw.texture_byte_count = static_cast<uint32_t>(sz);
                cmd.data.draw.palette_bytes = nullptr;
                cmd.data.draw.palette_byte_count = 0u;
                return cmd;
            };
            CHECK(small_packet.add(makeSmallDraw()) == RECOMP_D3D_PRESENTER_OK);
            small_packet.seal();
            const void *baseline = small_packet.command(0).data.draw.texture_bytes;
            CHECK(std::memcmp(baseline, data.data(), sz) == 0);

            // Unchanged bytes reuse the standing copy across clear().
            small_packet.clear();
            CHECK(small_packet.add(makeSmallDraw()) == RECOMP_D3D_PRESENTER_OK);
            small_packet.seal();
            CHECK(small_packet.command(0).data.draw.texture_bytes == baseline);
            const uint64_t reused_bytes = small_packet.bytes();

            // Every byte for small sizes, or head/middle/full tail for 1023/1024 B.
            std::vector<size_t> positions;
            if (sz <= 64u) {
                for (size_t p = 0u; p < sz; ++p) positions.push_back(p);
            } else {
                const size_t probes[] = {0u, 1u, 7u, 8u, 9u, 15u, 16u, sz / 2u - 1u, sz / 2u, sz / 2u + 1u};
                for (size_t p : probes) positions.push_back(p);
                for (size_t p = sz - 16u; p < sz; ++p) positions.push_back(p);
            }
            for (size_t pos : positions) {
                data[pos] ^= 0x5au;
                small_packet.clear();
                CHECK(small_packet.add(makeSmallDraw()) == RECOMP_D3D_PRESENTER_OK);
                small_packet.seal();
                const auto *copied = static_cast<const uint8_t *>(small_packet.command(0).data.draw.texture_bytes);
                CHECK(small_packet.bytes() > reused_bytes);
                CHECK(copied[pos] == data[pos]);
                CHECK(std::memcmp(copied, data.data(), sz) == 0);
                data[pos] ^= 0x5au;
            }
            // Reverting to the baseline bytes reuses the original standing copy (0 new resident bytes).
            small_packet.clear();
            CHECK(small_packet.add(makeSmallDraw()) == RECOMP_D3D_PRESENTER_OK);
            small_packet.seal();
            CHECK(small_packet.bytes() == reused_bytes);
            CHECK(std::memcmp(small_packet.command(0).data.draw.texture_bytes, data.data(), sz) == 0);
        }
    }

    // Resident arena resets once it reaches the 28 MiB threshold (7/8 of 32 MiB)
    // and a new empty packet opens, without disturbing an in-progress fill.
    {
        constexpr size_t kChunkBytes = 4u * 1024u * 1024u;
        D3dCapturePacket arena_packet;
        std::vector<uint8_t> big(kChunkBytes, 0x11u);
        auto makeBigDraw = [&](uint32_t index, size_t byte_count) {
            RecompD3dPresenterCommand cmd = standingDraw(false);
            cmd.data.draw.texture.data = 0x01000000u + index * static_cast<uint32_t>(kChunkBytes);
            cmd.data.draw.texture_bytes = big.data();
            cmd.data.draw.texture_byte_count = static_cast<uint32_t>(byte_count);
            cmd.data.draw.palette_bytes = nullptr;
            cmd.data.draw.palette_byte_count = 0u;
            return cmd;
        };

        // 6 * 4 MiB = 24 MiB (below 28 MiB): standing copies survive across clear().
        for (uint32_t i = 0u; i < 6u; ++i) {
            big[0] = static_cast<uint8_t>(i + 1u);
            big[8] = 0x22u;
            CHECK(arena_packet.add(makeBigDraw(i, kChunkBytes)) == RECOMP_D3D_PRESENTER_OK);
        }
        arena_packet.seal();
        const void *tex0_ptr = arena_packet.command(0).data.draw.texture_bytes;
        CHECK(static_cast<const uint8_t *>(tex0_ptr)[0] == 1u);

        arena_packet.clear();
        big[0] = 1u;
        big[8] = 0x33u; // unsampled byte; stays stale while below reset threshold
        CHECK(arena_packet.add(makeBigDraw(0u, kChunkBytes)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(arena_packet.bytes() < kChunkBytes);

        // Push to 28 MiB (7th 4 MiB chunk) and 29 MiB (1 MiB extra) within the same fill:
        // commands_ is non-empty, so the arena must not reset mid-fill.
        big[0] = 7u;
        big[8] = 0x44u;
        CHECK(arena_packet.add(makeBigDraw(6u, kChunkBytes)) == RECOMP_D3D_PRESENTER_OK);
        big[0] = 8u;
        CHECK(arena_packet.add(makeBigDraw(7u, 1024u * 1024u)) == RECOMP_D3D_PRESENTER_OK);
        arena_packet.seal();
        // Vector growth from 24 to 29 MiB may relocate resident_bytes_, so verify
        // standing-copy survival via the retained unsampled byte (0x22 vs 0x33).
        CHECK(static_cast<const uint8_t *>(arena_packet.command(0).data.draw.texture_bytes)[0] == 1u);
        CHECK(static_cast<const uint8_t *>(arena_packet.command(0).data.draw.texture_bytes)[8] == 0x22u);
        CHECK(static_cast<const uint8_t *>(arena_packet.command(1).data.draw.texture_bytes)[0] == 7u);
        CHECK(static_cast<const uint8_t *>(arena_packet.command(2).data.draw.texture_bytes)[0] == 8u);

        // Opening a new empty packet after >= 28 MiB resets the resident arena:
        // texture 0 is copied afresh (picking up the unsampled byte) into the clean arena.
        arena_packet.clear();
        big[0] = 1u;
        big[8] = 0x77u;
        CHECK(arena_packet.add(makeBigDraw(0u, kChunkBytes)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(arena_packet.bytes() >= kChunkBytes);
        arena_packet.seal();
        const auto *refreshed = static_cast<const uint8_t *>(arena_packet.command(0).data.draw.texture_bytes);
        CHECK(refreshed[0] == 1u && refreshed[8] == 0x77u);

        // Now back at 4 MiB resident, the next fill reuses it again without copying.
        arena_packet.clear();
        CHECK(arena_packet.add(makeBigDraw(0u, kChunkBytes)) == RECOMP_D3D_PRESENTER_OK);
        CHECK(arena_packet.bytes() < kChunkBytes);
        arena_packet.seal();
        CHECK(arena_packet.command(0).data.draw.texture_bytes == refreshed);
    }

    std::puts("PASS capture ownership, order, deduplication, overflow, alignment, move and reuse");
    return 0;
}
