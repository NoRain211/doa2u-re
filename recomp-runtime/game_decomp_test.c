/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "game_decomp.h"

#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;
static uint8_t *test_ram;

/* Stub the four groups not linked here. */
RecompFunction recomp_render_xform_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_render_mesh_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_render_state_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_render_draw_lookup_manual(uint32_t address) { (void)address; return NULL; }
void sub_0030BC30(void) {}

static uint32_t phys_addr(uint32_t address)
{
    return address & (RECOMP_XBOX_RAM_SIZE - 1u);
}

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    const uint32_t off = phys_addr(address);
    if (test_ram == NULL || width > RECOMP_XBOX_RAM_SIZE - off) abort();
    return test_ram + off;
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, sizeof(uint32_t));
}

void recomp_guest_memcpy(uint32_t dst, uint32_t src, size_t size)
{
    memmove(recomp_memory(dst, size), recomp_memory(src, size), size);
}

void recomp_guest_load(void *dst, uint32_t src, size_t size)
{
    memcpy(dst, recomp_memory(src, size), size);
}

void recomp_guest_store(uint32_t dst, const void *src, size_t size)
{
    memcpy(recomp_memory(dst, size), src, size);
}

/* Mock guest callees for node_list_transform, bone_segment_distance and
   fighter_strand_update tests. */
static uint32_t mock_calls[32];
static uint32_t mock_call_count;
static uint32_t mock_atan_angle;
static float mock_ground_height;
static uint16_t mock_seen_draw_ids[4];
static uint32_t mock_draw_count;

static void write_f32(uint32_t addr, float v)
{
    memcpy(recomp_memory(addr, 4u), &v, 4u);
}

static float read_f32(uint32_t addr)
{
    float v;
    memcpy(&v, recomp_memory(addr, 4u), 4u);
    return v;
}

static void write_u32(uint32_t addr, uint32_t v)
{
    memcpy(recomp_memory(addr, 4u), &v, 4u);
}

static uint32_t read_u32(uint32_t addr)
{
    uint32_t v;
    memcpy(&v, recomp_memory(addr, 4u), 4u);
    return v;
}

static void write_u16(uint32_t addr, uint16_t v)
{
    memcpy(recomp_memory(addr, 2u), &v, 2u);
}

static uint16_t read_u16(uint32_t addr)
{
    uint16_t v;
    memcpy(&v, recomp_memory(addr, 2u), 2u);
    return v;
}

void recomp_dispatch_indirect_site(
    uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    const uint32_t sp = recomp_runtime.registers.esp;
    (void)saved_esp;
    (void)member;
    (void)line;
    if (mock_call_count < 32u) mock_calls[mock_call_count++] = address;

    switch (address) {
    case 0x00063510u: {
        /* build_bone_basis(arg): returns arg + 0xa0. */
        const uint32_t arg = read_u32(sp + 4u);
        recomp_runtime.registers.eax = arg + 0xa0u;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    case 0x002836c0u:
        /* atan2_u16(ex, ez) -> angle in EAX. */
        recomp_runtime.registers.eax = mock_atan_angle;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x00283ea0u:
        /* matrix_stack_load(ECX) -> copy 64 bytes to 0xea6080. */
        recomp_guest_memcpy(0x00ea6080u, recomp_runtime.registers.ecx, 0x40u);
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x002842c0u:
        /* transform_point(ECX=in, EDX=out): identity for strand test. */
        for (unsigned i = 0u; i < 3u; ++i) {
            write_f32(recomp_runtime.registers.edx + i * 4u,
                read_f32(recomp_runtime.registers.ecx + i * 4u));
        }
        write_f32(recomp_runtime.registers.edx + 12u, 1.0f);
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x00284370u:
        /* transform_dir(ECX=in, EDX=out): identity for strand test. */
        for (unsigned i = 0u; i < 3u; ++i) {
            write_f32(recomp_runtime.registers.edx + i * 4u,
                read_f32(recomp_runtime.registers.ecx + i * 4u));
        }
        write_f32(recomp_runtime.registers.edx + 12u, 0.0f);
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x0026bb80u: {
        /* frame world offset history: write (1, 2, 3) to arg1 (0x8504f4). */
        const uint32_t out = read_u32(sp + 4u);
        write_f32(out + 0u, 1.0f);
        write_f32(out + 4u, 2.0f);
        write_f32(out + 8u, 3.0f);
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    case 0x00146920u: {
        /* floor height query: push mock_ground_height onto x87 ST(0). */
        const uint32_t top = (recomp_runtime.fpu_top - 1u) & 7u;
        recomp_runtime.fpu_top = top;
        recomp_runtime.fpu_stack[top] = (double)mock_ground_height;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    case 0x00283b80u: {
        /* vec3 scale to length (arg1=vec, arg2=len): keep direction for test. */
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    case 0x0004bfe0u:
    case 0x0004bde0u:
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x00050100u:
    case 0x00050510u: {
        const uint32_t strand = read_u32(sp + 4u);
        const uint32_t id_list = read_u32(strand + 0x50u);
        if (mock_draw_count < 4u) mock_seen_draw_ids[mock_draw_count++] = read_u16(id_list);
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    default:
        fprintf(stderr, "unexpected guest call 0x%08x\n", address);
        abort();
    }
}

static int test_enabled_list(void)
{
    static const struct { const char *list, *group; bool expected; } cases[] = {
        {NULL, "game_math", true},
        {"", "game_math", true},
        {"none", "game_math", false},
        {"game_math", "game_math", true},
        {"render_xform,game_math", "game_math", true},
        {"game_math,render_xform", "render_xform", true},
        {"game_mathx", "game_math", false},
        {"xgame_math", "game_math", false},
        {"render_mesh", "render_mesh_extra", false},
    };
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        if (recomp_game_decomp_enabled(cases[i].list, cases[i].group) != cases[i].expected) {
            fprintf(stderr, "FAIL game_decomp: list '%s' group '%s'\n",
                cases[i].list != NULL ? cases[i].list : "(unset)", cases[i].group);
            return 0;
        }
    }
    return 1;
}

static int test_ftol2(void)
{
    RecompFunction fn = recomp_library_hot_lookup_manual(0x003354e0u);
    static const struct { double in; int64_t want; } cases[] = {
        {0.0, 0},
        {-0.0, 0},
        {0.4, 0},
        {-0.4, 0},
        {0.6, 0},
        {-0.6, 0},
        {1.0, 1},
        {-1.0, -1},
        {1.6, 1},
        {-1.6, -1},
        {42.999, 42},
        {-42.999, -42},
        {4294967295.6, INT64_C(4294967295)},
        {-4294967295.6, INT64_C(-4294967295)},
        {4294967296.4, INT64_C(4294967296)},
        {-4294967296.4, INT64_C(-4294967296)},
        {1e15 + 0.75, INT64_C(1000000000000000)},
        {-1e15 - 0.75, INT64_C(-1000000000000000)},
        {-9223372036854775808.0, INT64_MIN},
        {1e30, INT64_MIN},
        {-1e30, INT64_MIN},
        {INFINITY, INT64_MIN},
        {-INFINITY, INT64_MIN},
        {NAN, INT64_MIN},
    };
    static const uint16_t cws[] = {0x027fu, 0x067fu, 0x0a7fu, 0x0e7fu, 0x007fu};

    if (fn == NULL) return 0;
    for (unsigned cwi = 0u; cwi < sizeof cws / sizeof cws[0]; ++cwi) {
        for (unsigned top = 0u; top < 8u; ++top) {
            for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
                memset(&recomp_runtime, 0, sizeof recomp_runtime);
                recomp_runtime.registers.esp = 0x00100000u;
                recomp_runtime.registers.ebp = 0x11223344u;
                recomp_runtime.registers.ebx = 0x55667788u;
                recomp_runtime.fpu_control_word = cws[cwi];
                recomp_runtime.fpu_top = top;
                for (unsigned j = 0u; j < 8u; ++j) recomp_runtime.fpu_stack[j] = 100.0 + j;
                recomp_runtime.fpu_stack[top] = cases[i].in;

                fn();

                const uint64_t got =
                    ((uint64_t)recomp_runtime.registers.edx << 32) |
                    recomp_runtime.registers.eax;
                if ((int64_t)got != cases[i].want ||
                    recomp_runtime.registers.esp != 0x00100004u ||
                    recomp_runtime.registers.ebp != 0x11223344u ||
                    recomp_runtime.registers.ebx != 0x55667788u ||
                    recomp_runtime.fpu_top != ((top + 1u) & 7u)) {
                    fprintf(stderr, "FAIL ftol2 cw=0x%04x top=%u case=%u got=%lld want=%lld\n",
                        cws[cwi], top, i, (long long)(int64_t)got, (long long)cases[i].want);
                    return 0;
                }
            }
        }
    }
    return 1;
}

static int test_world_matrix_orthonormalize_and_node_list(void)
{
    RecompFunction ortho_fn = recomp_game_math_lookup_manual(0x00063630u);
    RecompFunction list_fn = recomp_game_math_lookup_manual(0x00063780u);
    const uint32_t basis_base = 0x00854e50u;
    const uint32_t dir_table = 0x00654970u;
    const uint32_t world_mat = 0x00ea6080u;

    if (ortho_fn == NULL || list_fn == NULL) return 0;

    /* Populate basis matrices 0..3 so row r = dir * basis[r]:
       row0 = (2, 1, 0, 5), row1 = (0, 3, 1, 7), row2 = (0, 0, 4, 9), row3 = (10, 20, 30, 1). */
    memset(recomp_memory(basis_base, 0x100u), 0, 0x100u);
    write_f32(dir_table + 0x10u + 0u, 1.0f);
    write_f32(dir_table + 0x10u + 4u, 0.0f);
    write_f32(dir_table + 0x10u + 8u, 0.0f);
    write_f32(dir_table + 0x10u + 12u, 0.0f);
    /* basis[0] row0 */
    write_f32(basis_base + 0x00u, 2.0f);
    write_f32(basis_base + 0x04u, 1.0f);
    write_f32(basis_base + 0x08u, 0.0f);
    write_f32(basis_base + 0x0cu, 5.0f);
    /* basis[1] row0 */
    write_f32(basis_base + 0x40u, 0.0f);
    write_f32(basis_base + 0x44u, 3.0f);
    write_f32(basis_base + 0x48u, 1.0f);
    write_f32(basis_base + 0x4cu, 7.0f);
    /* basis[2] row0 */
    write_f32(basis_base + 0x80u, 0.0f);
    write_f32(basis_base + 0x84u, 0.0f);
    write_f32(basis_base + 0x88u, 4.0f);
    write_f32(basis_base + 0x8cu, 9.0f);
    /* basis[3] row0 */
    write_f32(basis_base + 0xc0u, 10.0f);
    write_f32(basis_base + 0xc4u, 20.0f);
    write_f32(basis_base + 0xc8u, 30.0f);
    write_f32(basis_base + 0xccu, 1.0f);

    /* Choose entry_esp = 0x100028 so sp = 0x100018, sp-12-8 = 0x100004,
       aligned = 0x100000, scratch = 0x0ffff0, scratch+0xc = 0x0ffffc (sp-28). */
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x027fu;
    recomp_runtime.registers.esp = 0x00100028u;
    recomp_runtime.registers.eax = 1u;
    write_u32(0x00100028u, 0x00012345u);
    ortho_fn();

    if (recomp_runtime.registers.esp != 0x0010002cu) {
        fprintf(stderr, "FAIL ortho esp\n");
        return 0;
    }
    /* Row 2 should be (0,0,1), row 1 (0,1,0), row 0 (1,0,0) within rsqrt tol,
       and row 3 untouched (10,20,30,1). */
    if (fabsf(read_f32(world_mat + 0x20u) - 0.0f) > 1e-4f ||
        fabsf(read_f32(world_mat + 0x28u) - 1.0f) > 1e-4f ||
        fabsf(read_f32(world_mat + 0x14u) - 1.0f) > 1e-4f ||
        fabsf(read_f32(world_mat + 0x00u) - 1.0f) > 1e-4f ||
        read_f32(world_mat + 0x30u) != 10.0f ||
        read_f32(world_mat + 0x3cu) != 1.0f) {
        fprintf(stderr, "FAIL ortho matrix values\n");
        return 0;
    }
    /* Verify 0x283c60's 4th lane on row 1 subtracted rsqrt(16) = 0.25f left by
       row 2's 0x282f50 at sp-28 (0x0ffffc) from 7.0f (giving ~6.75f). */
    if (fabsf(read_f32(world_mat + 0x1cu) - 6.75f) > 1e-4f) {
        fprintf(stderr, "FAIL ortho 4th-lane leftover stack: got %g want ~6.75\n",
            read_f32(world_mat + 0x1cu));
        return 0;
    }

    /* Now test node_list_transform (0x63780): 1 tag=1, 1 node, 2 output slots. */
    {
        const uint32_t desc = 0x00120000u;
        const uint32_t cmds = 0x00120100u;
        const uint32_t arg = 0x00120200u;
        const uint32_t node = arg + 0xa0u;
        const uint32_t out1 = 0x00120400u;
        const uint32_t out2 = 0x00120440u;

        write_u32(desc + 4u, cmds);
        write_u32(desc + 8u, arg);
        write_u32(cmds + 0u, 1u);
        write_u32(cmds + 4u, out1);
        write_u32(cmds + 8u, out2);
        write_u32(cmds + 12u, 0xffffffffu);
        write_u32(cmds + 16u, 0xffffffffu);
        write_u32(cmds + 20u, 0u);

        write_f32(node + 0u, 1.0f);
        write_f32(node + 4u, 2.0f);
        write_f32(node + 8u, 3.0f);
        write_f32(node + 16u, 0.0f);
        write_f32(node + 20u, 1.0f);
        write_f32(node + 24u, 0.0f);

        mock_call_count = 0u;
        recomp_runtime.registers.esp = 0x00100040u;
        recomp_runtime.registers.eax = desc;
        list_fn();

        if (recomp_runtime.registers.eax != 0u ||
            recomp_runtime.registers.esp != 0x00100044u ||
            mock_call_count != 1u || mock_calls[0] != 0x00063510u) {
            fprintf(stderr, "FAIL node_list_transform abi\n");
            return 0;
        }
        if (fabsf(read_f32(out1 + 0u) - 11.0f) > 1e-3f ||
            fabsf(read_f32(out1 + 4u) - 22.0f) > 1e-3f ||
            fabsf(read_f32(out1 + 8u) - 33.0f) > 1e-3f ||
            fabsf(read_f32(out2 + 0u) - 11.0f) > 1e-3f ||
            fabsf(read_f32(out2 + 16u) - 1.0f) > 1e-3f) {
            fprintf(stderr, "FAIL node_list_transform outputs\n");
            return 0;
        }
    }
    return 1;
}

static int test_bone_segment_distance(void)
{
    RecompFunction fn = recomp_game_math_lookup_manual(0x00144940u);
    const uint32_t verts = 0x00130000u;
    const uint32_t pair = 0x00130100u;
    const uint32_t query = 0x00130200u;

    if (fn == NULL) return 0;
    write_u32(0x00e0d65cu + 4u, verts);
    write_u32(0x00e0d6fcu + 4u, verts);
    /* Segment along X: v0=(0,0,0), v1=(10,0,0). */
    write_f32(verts + 0u, 0.0f); write_f32(verts + 4u, 0.0f); write_f32(verts + 8u, 0.0f);
    write_f32(verts + 12u, 10.0f); write_f32(verts + 16u, 0.0f); write_f32(verts + 20u, 0.0f);
    write_u16(pair + 0u, 0u);
    write_u16(pair + 2u, 1u);
    write_u32(query + 0x10u, pair);

    /* Branch 1: before v0 -> q=(-3, 4), dot0 = -30 <= 0 -> 9 + 16 - (-30)*0.0001 = 25.003. */
    write_f32(query + 0u, -3.0f);
    write_f32(query + 4u, 4.0f);
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x027fu;
    recomp_runtime.registers.esp = 0x00100100u;
    write_u32(0x00100104u, 0u);
    write_u32(0x00100108u, query);
    fn();
    if (recomp_runtime.registers.esp != 0x00100104u ||
        recomp_runtime.fpu_top != 7u ||
        fabs(recomp_runtime.fpu_stack[7] - (25.0 - (-30.0) * (double)0.0001f)) > 1e-12 ||
        read_f32(0x00100104u) != -30.0f) {
        fprintf(stderr, "FAIL bone_segment_distance branch 1: %g\n", recomp_runtime.fpu_stack[7]);
        return 0;
    }

    /* Branch 2: past v1 -> q=(13, 4), dot1 = +30 >= 0 -> 9 + 16 + 30*0.0001 = 25.003. */
    write_f32(query + 0u, 13.0f);
    write_f32(query + 4u, 4.0f);
    recomp_runtime.registers.esp = 0x00100100u;
    recomp_runtime.fpu_top = 0u;
    write_u32(0x00100104u, 1u);
    write_u32(0x00100108u, query);
    fn();
    if (recomp_runtime.fpu_top != 7u ||
        fabs(recomp_runtime.fpu_stack[7] - (25.0 + 30.0 * (double)0.0001f)) > 1e-12) {
        fprintf(stderr, "FAIL bone_segment_distance branch 2: %g\n", recomp_runtime.fpu_stack[7]);
        return 0;
    }

    /* Branch 3: interior -> q=(5, 4), angle=0x4000 (90 deg -> sin=1, cos=0),
       dist = (0 * (-5) - 1 * 4)^2 = 16.0. */
    write_f32(query + 0u, 5.0f);
    write_f32(query + 4u, 4.0f);
    mock_atan_angle = 0x4000u;
    write_f32(0x00e65f68u + 0x4000u * 4u, 1.0f); /* sin(0x4000) = 1 */
    write_f32(0x00e65f68u + 0x8000u * 4u, 0.0f); /* cos(0x4000) = sin(0x8000) = 0 */
    mock_call_count = 0u;
    recomp_runtime.registers.esp = 0x00100100u;
    recomp_runtime.fpu_top = 0u;
    write_u32(0x00100104u, 0u);
    write_u32(0x00100108u, query);
    fn();
    if (mock_call_count != 1u || mock_calls[0] != 0x002836c0u ||
        recomp_runtime.fpu_top != 7u ||
        recomp_runtime.fpu_stack[7] != 16.0) {
        fprintf(stderr, "FAIL bone_segment_distance branch 3: %g\n", recomp_runtime.fpu_stack[7]);
        return 0;
    }
    return 1;
}

static int test_stage_lagrange_interp4(void)
{
    RecompFunction fn = recomp_fighter_pose_lookup_manual(0x0002daa0u);
    const uint32_t params = 0x00140000u;
    /* Cubic f(t) = 2t^3 - 3t^2 + 4t + 1 at x = {0, 0.25, 0.75, 1.0}. */
    const float x1 = 0.25f, x2 = 0.75f;
    const float y0 = 1.0f;
    const float y1 = 2.0f * x1 * x1 * x1 - 3.0f * x1 * x1 + 4.0f * x1 + 1.0f;
    const float y2 = 2.0f * x2 * x2 * x2 - 3.0f * x2 * x2 + 4.0f * x2 + 1.0f;
    const float y3 = 4.0f;
    const float ts[] = {0.0f, 0.25f, 0.5f, 0.75f, 1.0f};

    if (fn == NULL) return 0;
    write_f32(params + 0u, y0);
    write_f32(params + 4u, y1);
    write_f32(params + 8u, y2);
    write_f32(params + 12u, y3);
    write_f32(params + 16u, x1);
    write_f32(params + 20u, x2);

    for (unsigned i = 0u; i < sizeof ts / sizeof ts[0]; ++i) {
        const float t = ts[i];
        const float want = 2.0f * t * t * t - 3.0f * t * t + 4.0f * t + 1.0f;

        write_f32(params + 24u, t);
        memset(&recomp_runtime, 0, sizeof recomp_runtime);
        recomp_runtime.registers.esp = 0x00100200u;
        write_u32(0x00100204u, params);
        fn();
        if (recomp_runtime.registers.esp != 0x00100204u ||
            ((recomp_runtime.registers.eax >> 8) & 0xffu) != 0x03u ||
            recomp_runtime.fpu_top != 7u ||
            fabs(recomp_runtime.fpu_stack[7] - (double)want) > 1e-5 ||
            read_f32(0x00100204u) != (float)recomp_runtime.fpu_stack[7]) {
            fprintf(stderr, "FAIL lagrange t=%g got=%g want=%g ah=0x%02x\n",
                t, recomp_runtime.fpu_stack[7], want,
                (recomp_runtime.registers.eax >> 8) & 0xffu);
            return 0;
        }
    }
    return 1;
}

static int test_triangle_crossing_and_distance(void)
{
    RecompFunction cross_fn = recomp_fighter_pose_lookup_manual(0x0002e040u);
    RecompFunction dist_fn = recomp_fighter_pose_lookup_manual(0x0002e640u);
    const uint32_t base = 0x00150000u;
    const uint32_t out = base + 0x00u;
    const uint32_t dir = base + 0x10u;
    const uint32_t start = base + 0x20u;
    const uint32_t ea = base + 0x30u;
    const uint32_t eb = base + 0x40u;
    const uint32_t v0 = base + 0x50u;
    const uint32_t v1 = base + 0x60u;
    const uint32_t v2 = base + 0x70u;

    if (cross_fn == NULL || dist_fn == NULL) return 0;

    /* Triangle in XY plane: v0=(0,0,0), v1=(2,0,0), v2=(0,2,0). */
    write_f32(v0 + 0u, 0.0f); write_f32(v0 + 4u, 0.0f); write_f32(v0 + 8u, 0.0f);
    write_f32(v1 + 0u, 2.0f); write_f32(v1 + 4u, 0.0f); write_f32(v1 + 8u, 0.0f);
    write_f32(v2 + 0u, 0.0f); write_f32(v2 + 4u, 2.0f); write_f32(v2 + 8u, 0.0f);
    write_f32(ea + 0u, 2.0f); write_f32(ea + 4u, 0.0f); write_f32(ea + 8u, 0.0f);
    write_f32(eb + 0u, 0.0f); write_f32(eb + 4u, 2.0f); write_f32(eb + 8u, 0.0f);

    /* 0x2e040: ray from (0.5, 0.5, 5) along (0, 0, -1) -> (0.5, 0.5, 0, 1). */
    write_f32(dir + 0u, 0.0f); write_f32(dir + 4u, 0.0f); write_f32(dir + 8u, -1.0f);
    write_f32(start + 0u, 0.5f); write_f32(start + 4u, 0.5f); write_f32(start + 8u, 5.0f);
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x027fu;
    recomp_runtime.registers.esp = 0x00100300u;
    write_u32(0x00100304u, out);
    write_u32(0x00100308u, dir);
    write_u32(0x0010030cu, start);
    write_u32(0x00100310u, ea);
    write_u32(0x00100314u, eb);
    write_u32(0x00100318u, v0);
    cross_fn();
    if (recomp_runtime.registers.eax != 1u ||
        fabsf(read_f32(out + 0u) - 0.5f) > 1e-5f ||
        fabsf(read_f32(out + 4u) - 0.5f) > 1e-5f ||
        fabsf(read_f32(out + 8u) - 0.0f) > 1e-5f ||
        read_f32(out + 12u) != 1.0f) {
        fprintf(stderr, "FAIL segment_triangle_crossing hit\n");
        return 0;
    }

    /* 0x2e040: parallel ray -> returns 0. */
    write_f32(dir + 0u, 1.0f); write_f32(dir + 4u, 0.0f); write_f32(dir + 8u, 0.0f);
    recomp_runtime.registers.esp = 0x00100300u;
    cross_fn();
    if (recomp_runtime.registers.eax != 0u) {
        fprintf(stderr, "FAIL segment_triangle_crossing parallel\n");
        return 0;
    }

    /* 0x2e640: (1) interior point (0.5, 0.5, 3) -> dist = 3.0. */
    write_f32(start + 0u, 0.5f); write_f32(start + 4u, 0.5f); write_f32(start + 8u, 3.0f);
    recomp_runtime.registers.esp = 0x00100300u;
    write_u32(0x00100304u, out);
    write_u32(0x00100308u, start);
    write_u32(0x0010030cu, v0);
    write_u32(0x00100310u, v1);
    write_u32(0x00100314u, v2);
    dist_fn();
    if (recomp_runtime.registers.eax != 1u || fabsf(read_f32(out) - 3.0f) > 1e-3f) {
        fprintf(stderr, "FAIL point_triangle_distance interior: %g\n", read_f32(out));
        return 0;
    }

    /* 0x2e640: (2) edge region (1.0, -3.0, 4.0) -> closest on v0-v1 is (1,0,0), dist = 5.0. */
    write_f32(start + 0u, 1.0f); write_f32(start + 4u, -3.0f); write_f32(start + 8u, 4.0f);
    recomp_runtime.registers.esp = 0x00100300u;
    dist_fn();
    if (recomp_runtime.registers.eax != 1u || fabsf(read_f32(out) - 5.0f) > 1e-3f) {
        fprintf(stderr, "FAIL point_triangle_distance edge: %g\n", read_f32(out));
        return 0;
    }

    /* 0x2e640: (3) vertex region (-3.0, -4.0, 0.0) -> closest is v0=(0,0,0), dist = 5.0. */
    write_f32(start + 0u, -3.0f); write_f32(start + 4u, -4.0f); write_f32(start + 8u, 0.0f);
    recomp_runtime.registers.esp = 0x00100300u;
    dist_fn();
    if (recomp_runtime.registers.eax != 1u || fabsf(read_f32(out) - 5.0f) > 1e-3f) {
        fprintf(stderr, "FAIL point_triangle_distance vertex: %g\n", read_f32(out));
        return 0;
    }
    return 1;
}

static int test_fighter_strand_update(void)
{
    RecompFunction fn = recomp_fighter_mesh_lookup_manual(0x000591a0u);
    const uint32_t strand = 0x00160000u;
    const uint32_t segs = 0x00160200u;
    const uint32_t id_main = 0x00160400u;
    const uint32_t id_alt = 0x00160420u;
    const uint32_t alt_block = 0x00160440u;
    const uint32_t bone_tbl = 0x00160500u;

    if (fn == NULL) return 0;

    /* Early exit when count <= 0. */
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x027fu;
    recomp_runtime.registers.esp = 0x00100400u;
    write_u32(0x00100404u, strand);
    write_u32(0x00100408u, 0u);
    fn();
    if (recomp_runtime.registers.eax != 0u || recomp_runtime.registers.esp != 0x00100404u) {
        fprintf(stderr, "FAIL strand_update count=0\n");
        return 0;
    }

    /* Setup one 2-segment active strand with alternate_ids. */
    memset(recomp_memory(strand, 0x68u), 0, 0x68u);
    memset(recomp_memory(segs, 0x80u), 0, 0x80u);
    write_u32(0x00850504u, bone_tbl);
    *recomp_memory(0x008783c9u, 1u) = 0u;

    *recomp_memory(strand + 0x00u, 1u) = 2u;   /* segment_count = 2 */
    *recomp_memory(strand + 0x01u, 1u) = 0u;   /* matrix_index = 0 */
    *recomp_memory(strand + 0x02u, 1u) = 1u;   /* kind != 0 (simulate) */
    write_f32(strand + 0x04u, 1.0f);           /* segment_length */
    write_f32(strand + 0x08u, 0.2f);           /* gravity */
    write_f32(strand + 0x0cu, 0.5f);           /* bend */
    write_f32(strand + 0x10u, 0.8f);           /* chain_scale */
    write_f32(strand + 0x14u, 1.0f);           /* root.x */
    write_f32(strand + 0x24u, 0.0f);           /* axis = (0, -1, 0) */
    write_f32(strand + 0x28u, -1.0f);
    write_f32(strand + 0x2cu, 0.0f);
    write_f32(strand + 0x34u, 0.5f);           /* axis_scale */
    write_f32(strand + 0x38u, 0.25f);          /* tip_softness */
    write_f32(strand + 0x3cu, 0.1f);           /* offset_scale */
    write_f32(strand + 0x40u, 10.0f);          /* max_segment */
    write_u32(strand + 0x48u, segs);
    write_u32(strand + 0x50u, id_main);
    write_u32(strand + 0x64u, alt_block);

    write_u16(id_main, 0xffffu); /* triggers 0x50510 */
    write_u16(id_alt, 0x0007u);  /* triggers 0x50100 */
    write_u32(alt_block, id_alt);

    /* Segment 0 initial direction = (1, 0, 0). */
    write_f32(segs + 0x10u, 1.0f);
    /* Segment 1 initial direction = (0, 0, 1). */
    write_f32(segs + 0x40u + 0x18u, 1.0f);

    mock_ground_height = 2.0f;
    mock_call_count = 0u;
    mock_draw_count = 0u;
    recomp_runtime.registers.esp = 0x00100400u;
    write_u32(0x00100404u, strand);
    write_u32(0x00100408u, 1u);
    fn();

    /* Verify primary id_list restored, both draw paths ran, and seg0/seg1
       updated their source positions along the chain. */
    if (recomp_runtime.registers.eax != 0u ||
        recomp_runtime.registers.esp != 0x00100404u ||
        read_u32(strand + 0x50u) != id_main ||
        mock_draw_count != 2u ||
        mock_seen_draw_ids[0] != 0xffffu ||
        mock_seen_draw_ids[1] != 0x0007u ||
        read_f32(segs + 0x00u) != 1.0f ||
        read_f32(segs + 0x40u + 0x00u) != 1.0f + read_f32(segs + 0x10u)) {
        fprintf(stderr, "FAIL strand_update simulation/draw\n");
        return 0;
    }
    return 1;
}

int main(void)
{
    int failed = 0;

    test_ram = (uint8_t *)calloc(1u, RECOMP_XBOX_RAM_SIZE);
    if (test_ram == NULL) {
        fprintf(stderr, "FAIL alloc test_ram\n");
        return 1;
    }

    /* Run once with recomp_fast_ram enabled and once with NULL fallback. */
    for (int mode = 0; mode < 2; ++mode) {
        recomp_fast_ram = mode == 0 ? test_ram : NULL;
        if (!test_enabled_list() ||
            !test_ftol2() ||
            !test_world_matrix_orthonormalize_and_node_list() ||
            !test_bone_segment_distance() ||
            !test_stage_lagrange_interp4() ||
            !test_triangle_crossing_and_distance() ||
            !test_fighter_strand_update()) {
            fprintf(stderr, "FAIL mode=%d\n", mode);
            failed = 1;
            break;
        }
    }

    recomp_fast_ram = NULL;
    free(test_ram);
    return failed;
}
