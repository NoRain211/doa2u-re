/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "game_decomp_test_harness.h"

/* Mock guest callees for node_list_transform, bone_segment_distance and
   fighter_strand_update tests. */
static uint32_t mock_calls[32];
static uint32_t mock_call_count;
static uint32_t mock_atan_angle;
static float mock_ground_height;
static uint16_t mock_seen_draw_ids[4];
static uint32_t mock_draw_count;
static uint32_t mock_curve_segments;
static float mock_curve_last_prev[3];
static float mock_curve_last_cur[3];
static uint32_t mock_curve_last_user;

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
        const uint32_t arg = test_read_u32(sp + 4u);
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
            test_write_f32(recomp_runtime.registers.edx + i * 4u,
                test_read_f32(recomp_runtime.registers.ecx + i * 4u));
        }
        test_write_f32(recomp_runtime.registers.edx + 12u, 1.0f);
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x00284370u:
        /* transform_dir(ECX=in, EDX=out): identity for strand test. */
        for (unsigned i = 0u; i < 3u; ++i) {
            test_write_f32(recomp_runtime.registers.edx + i * 4u,
                test_read_f32(recomp_runtime.registers.ecx + i * 4u));
        }
        test_write_f32(recomp_runtime.registers.edx + 12u, 0.0f);
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x0026bb80u: {
        /* frame world offset history: write (1, 2, 3) to arg1 (0x8504f4). */
        const uint32_t out = test_read_u32(sp + 4u);
        test_write_f32(out + 0u, 1.0f);
        test_write_f32(out + 4u, 2.0f);
        test_write_f32(out + 8u, 3.0f);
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
    case 0x00033bc0u: {
        const uint32_t tag = test_read_u32(sp + 4u);
        recomp_runtime.registers.eax = tag == 0x20u ? 1u : 0u;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    case 0x00144a90u: {
        const uint32_t q = test_read_u32(sp + 16u);
        recomp_runtime.registers.eax = test_read_u32(q + 0x10u);
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    case 0x00770001u: {
        const uint32_t prev_p = test_read_u32(sp + 4u);
        const uint32_t cur_p = test_read_u32(sp + 8u);
        const uint32_t user = test_read_u32(sp + 12u);
        for (unsigned k = 0u; k < 3u; ++k) {
            mock_curve_last_prev[k] = test_read_f32(prev_p + k * 4u);
            mock_curve_last_cur[k] = test_read_f32(cur_p + k * 4u);
        }
        mock_curve_last_user = user;
        ++mock_curve_segments;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    case 0x00056850u:
    case 0x00056910u:
        recomp_runtime.registers.eax = address;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x0004fd00u:
        recomp_runtime.registers.eax = 0x1234u;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x00050100u:
    case 0x00050510u: {
        const uint32_t strand = test_read_u32(sp + 4u);
        const uint32_t id_list = test_read_u32(strand + 0x50u);
        if (mock_draw_count < 4u) mock_seen_draw_ids[mock_draw_count++] = test_read_u16(id_list);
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
    test_write_f32(dir_table + 0x10u + 0u, 1.0f);
    test_write_f32(dir_table + 0x10u + 4u, 0.0f);
    test_write_f32(dir_table + 0x10u + 8u, 0.0f);
    test_write_f32(dir_table + 0x10u + 12u, 0.0f);
    /* basis[0] row0 */
    test_write_f32(basis_base + 0x00u, 2.0f);
    test_write_f32(basis_base + 0x04u, 1.0f);
    test_write_f32(basis_base + 0x08u, 0.0f);
    test_write_f32(basis_base + 0x0cu, 5.0f);
    /* basis[1] row0 */
    test_write_f32(basis_base + 0x40u, 0.0f);
    test_write_f32(basis_base + 0x44u, 3.0f);
    test_write_f32(basis_base + 0x48u, 1.0f);
    test_write_f32(basis_base + 0x4cu, 7.0f);
    /* basis[2] row0 */
    test_write_f32(basis_base + 0x80u, 0.0f);
    test_write_f32(basis_base + 0x84u, 0.0f);
    test_write_f32(basis_base + 0x88u, 4.0f);
    test_write_f32(basis_base + 0x8cu, 9.0f);
    /* basis[3] row0 */
    test_write_f32(basis_base + 0xc0u, 10.0f);
    test_write_f32(basis_base + 0xc4u, 20.0f);
    test_write_f32(basis_base + 0xc8u, 30.0f);
    test_write_f32(basis_base + 0xccu, 1.0f);

    /* Choose entry_esp = 0x100028 so sp = 0x100018, sp-12-8 = 0x100004,
       aligned = 0x100000, scratch = 0x0ffff0, scratch+0xc = 0x0ffffc (sp-28). */
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x027fu;
    recomp_runtime.registers.esp = 0x00100028u;
    recomp_runtime.registers.eax = 1u;
    test_write_u32(0x00100028u, 0x00012345u);
    ortho_fn();

    if (recomp_runtime.registers.esp != 0x0010002cu) {
        fprintf(stderr, "FAIL ortho esp\n");
        return 0;
    }
    /* Row 2 should be (0,0,1), row 1 (0,1,0), row 0 (1,0,0) within rsqrt tol,
       and row 3 untouched (10,20,30,1). */
    if (fabsf(test_read_f32(world_mat + 0x20u) - 0.0f) > 1e-4f ||
        fabsf(test_read_f32(world_mat + 0x28u) - 1.0f) > 1e-4f ||
        fabsf(test_read_f32(world_mat + 0x14u) - 1.0f) > 1e-4f ||
        fabsf(test_read_f32(world_mat + 0x00u) - 1.0f) > 1e-4f ||
        test_read_f32(world_mat + 0x30u) != 10.0f ||
        test_read_f32(world_mat + 0x3cu) != 1.0f) {
        fprintf(stderr, "FAIL ortho matrix values\n");
        return 0;
    }
    /* Verify 0x283c60's 4th lane on row 1 subtracted rsqrt(16) = 0.25f left by
       row 2's 0x282f50 at sp-28 (0x0ffffc) from 7.0f (giving ~6.75f). */
    if (fabsf(test_read_f32(world_mat + 0x1cu) - 6.75f) > 1e-4f) {
        fprintf(stderr, "FAIL ortho 4th-lane leftover stack: got %g want ~6.75\n",
            test_read_f32(world_mat + 0x1cu));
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

        test_write_u32(desc + 4u, cmds);
        test_write_u32(desc + 8u, arg);
        test_write_u32(cmds + 0u, 1u);
        test_write_u32(cmds + 4u, out1);
        test_write_u32(cmds + 8u, out2);
        test_write_u32(cmds + 12u, 0xffffffffu);
        test_write_u32(cmds + 16u, 0xffffffffu);
        test_write_u32(cmds + 20u, 0u);

        test_write_f32(node + 0u, 1.0f);
        test_write_f32(node + 4u, 2.0f);
        test_write_f32(node + 8u, 3.0f);
        test_write_f32(node + 16u, 0.0f);
        test_write_f32(node + 20u, 1.0f);
        test_write_f32(node + 24u, 0.0f);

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
        if (fabsf(test_read_f32(out1 + 0u) - 11.0f) > 1e-3f ||
            fabsf(test_read_f32(out1 + 4u) - 22.0f) > 1e-3f ||
            fabsf(test_read_f32(out1 + 8u) - 33.0f) > 1e-3f ||
            fabsf(test_read_f32(out2 + 0u) - 11.0f) > 1e-3f ||
            fabsf(test_read_f32(out2 + 16u) - 1.0f) > 1e-3f) {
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
    test_write_u32(0x00e0d65cu + 4u, verts);
    test_write_u32(0x00e0d6fcu + 4u, verts);
    /* Segment along X: v0=(0,0,0), v1=(10,0,0). */
    test_write_vec(verts, (const float[]){0.0f, 0.0f, 0.0f}, 3u);
    test_write_vec(verts + 12u, (const float[]){10.0f, 0.0f, 0.0f}, 3u);
    test_write_u16(pair + 0u, 0u);
    test_write_u16(pair + 2u, 1u);
    test_write_u32(query + 0x10u, pair);

    /* Branch 1: before v0 -> q=(-3, 4), dot0 = -30 <= 0 -> 9 + 16 - (-30)*0.0001 = 25.003. */
    test_write_f32(query + 0u, -3.0f);
    test_write_f32(query + 4u, 4.0f);
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x027fu;
    recomp_runtime.registers.esp = 0x00100100u;
    test_write_u32(0x00100104u, 0u);
    test_write_u32(0x00100108u, query);
    fn();
    if (recomp_runtime.registers.esp != 0x00100104u ||
        recomp_runtime.fpu_top != 7u ||
        fabs(recomp_runtime.fpu_stack[7] - (25.0 - (-30.0) * (double)0.0001f)) > 1e-12 ||
        test_read_f32(0x00100104u) != -30.0f) {
        fprintf(stderr, "FAIL bone_segment_distance branch 1: %g\n", recomp_runtime.fpu_stack[7]);
        return 0;
    }

    /* Branch 2: past v1 -> q=(13, 4), dot1 = +30 >= 0 -> 9 + 16 + 30*0.0001 = 25.003. */
    test_write_f32(query + 0u, 13.0f);
    test_write_f32(query + 4u, 4.0f);
    recomp_runtime.registers.esp = 0x00100100u;
    recomp_runtime.fpu_top = 0u;
    test_write_u32(0x00100104u, 1u);
    test_write_u32(0x00100108u, query);
    fn();
    if (recomp_runtime.fpu_top != 7u ||
        fabs(recomp_runtime.fpu_stack[7] - (25.0 + 30.0 * (double)0.0001f)) > 1e-12) {
        fprintf(stderr, "FAIL bone_segment_distance branch 2: %g\n", recomp_runtime.fpu_stack[7]);
        return 0;
    }

    /* Branch 3: interior -> q=(5, 4), ex=10, ez=0 -> atan2_u16 runs natively
       giving ~0x4000 (90 deg -> sin=1, cos=0), dist = (0*(-5) - 1*4)^2 = 16.0. */
    test_write_f32(query + 0u, 5.0f);
    test_write_f32(query + 4u, 4.0f);
    (void)mock_atan_angle;
    for (uint32_t a = 0x3ff0u; a <= 0x4010u; ++a) {
        test_write_f32(0x00e65f68u + a * 4u, 1.0f);
        test_write_f32(0x00e65f68u + ((a + 0x4000u) & 0xffffu) * 4u, 0.0f);
    }
    mock_call_count = 0u;
    recomp_runtime.registers.esp = 0x00100100u;
    recomp_runtime.fpu_top = 0u;
    test_write_u32(0x00100104u, 0u);
    test_write_u32(0x00100108u, query);
    fn();
    if (mock_call_count != 0u ||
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
    test_write_f32(params + 0u, y0);
    test_write_f32(params + 4u, y1);
    test_write_f32(params + 8u, y2);
    test_write_f32(params + 12u, y3);
    test_write_f32(params + 16u, x1);
    test_write_f32(params + 20u, x2);

    for (unsigned i = 0u; i < sizeof ts / sizeof ts[0]; ++i) {
        const float t = ts[i];
        const float want = 2.0f * t * t * t - 3.0f * t * t + 4.0f * t + 1.0f;

        test_write_f32(params + 24u, t);
        memset(&recomp_runtime, 0, sizeof recomp_runtime);
        recomp_runtime.registers.esp = 0x00100200u;
        test_write_u32(0x00100204u, params);
        fn();
        if (recomp_runtime.registers.esp != 0x00100204u ||
            ((recomp_runtime.registers.eax >> 8) & 0xffu) != 0x03u ||
            recomp_runtime.fpu_top != 7u ||
            fabs(recomp_runtime.fpu_stack[7] - (double)want) > 1e-5 ||
            test_read_f32(0x00100204u) != (float)recomp_runtime.fpu_stack[7]) {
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
    test_write_vec(v0, (const float[]){0.0f, 0.0f, 0.0f}, 3u);
    test_write_vec(v1, (const float[]){2.0f, 0.0f, 0.0f}, 3u);
    test_write_vec(v2, (const float[]){0.0f, 2.0f, 0.0f}, 3u);
    test_write_vec(ea, (const float[]){2.0f, 0.0f, 0.0f}, 3u);
    test_write_vec(eb, (const float[]){0.0f, 2.0f, 0.0f}, 3u);

    /* 0x2e040: ray from (0.5, 0.5, 5) along (0, 0, -1) -> (0.5, 0.5, 0, 1). */
    test_write_vec(dir, (const float[]){0.0f, 0.0f, -1.0f}, 3u);
    test_write_vec(start, (const float[]){0.5f, 0.5f, 5.0f}, 3u);
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x027fu;
    recomp_runtime.registers.esp = 0x00100300u;
    test_write_u32(0x00100304u, out);
    test_write_u32(0x00100308u, dir);
    test_write_u32(0x0010030cu, start);
    test_write_u32(0x00100310u, ea);
    test_write_u32(0x00100314u, eb);
    test_write_u32(0x00100318u, v0);
    cross_fn();
    if (recomp_runtime.registers.eax != 1u ||
        fabsf(test_read_f32(out + 0u) - 0.5f) > 1e-5f ||
        fabsf(test_read_f32(out + 4u) - 0.5f) > 1e-5f ||
        fabsf(test_read_f32(out + 8u) - 0.0f) > 1e-5f ||
        test_read_f32(out + 12u) != 1.0f) {
        fprintf(stderr, "FAIL segment_triangle_crossing hit\n");
        return 0;
    }

    /* 0x2e040: parallel ray -> returns 0. */
    test_write_vec(dir, (const float[]){1.0f, 0.0f, 0.0f}, 3u);
    recomp_runtime.registers.esp = 0x00100300u;
    cross_fn();
    if (recomp_runtime.registers.eax != 0u) {
        fprintf(stderr, "FAIL segment_triangle_crossing parallel\n");
        return 0;
    }

    /* 0x2e640: (1) interior point (0.5, 0.5, 3) -> dist = 3.0. */
    test_write_vec(start, (const float[]){0.5f, 0.5f, 3.0f}, 3u);
    recomp_runtime.registers.esp = 0x00100300u;
    test_write_u32(0x00100304u, out);
    test_write_u32(0x00100308u, start);
    test_write_u32(0x0010030cu, v0);
    test_write_u32(0x00100310u, v1);
    test_write_u32(0x00100314u, v2);
    dist_fn();
    if (recomp_runtime.registers.eax != 1u || fabsf(test_read_f32(out) - 3.0f) > 1e-3f) {
        fprintf(stderr, "FAIL point_triangle_distance interior: %g\n", test_read_f32(out));
        return 0;
    }

    /* 0x2e640: (2) edge region (1.0, -3.0, 4.0) -> closest on v0-v1 is (1,0,0), dist = 5.0. */
    test_write_vec(start, (const float[]){1.0f, -3.0f, 4.0f}, 3u);
    recomp_runtime.registers.esp = 0x00100300u;
    dist_fn();
    if (recomp_runtime.registers.eax != 1u || fabsf(test_read_f32(out) - 5.0f) > 1e-3f) {
        fprintf(stderr, "FAIL point_triangle_distance edge: %g\n", test_read_f32(out));
        return 0;
    }

    /* 0x2e640: (3) vertex region (-3.0, -4.0, 0.0) -> closest is v0=(0,0,0), dist = 5.0. */
    test_write_vec(start, (const float[]){-3.0f, -4.0f, 0.0f}, 3u);
    recomp_runtime.registers.esp = 0x00100300u;
    dist_fn();
    if (recomp_runtime.registers.eax != 1u || fabsf(test_read_f32(out) - 5.0f) > 1e-3f) {
        fprintf(stderr, "FAIL point_triangle_distance vertex: %g\n", test_read_f32(out));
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
    test_write_u32(0x00100404u, strand);
    test_write_u32(0x00100408u, 0u);
    fn();
    if (recomp_runtime.registers.eax != 0u || recomp_runtime.registers.esp != 0x00100404u) {
        fprintf(stderr, "FAIL strand_update count=0\n");
        return 0;
    }

    /* Setup one 2-segment active strand with alternate_ids. */
    memset(recomp_memory(strand, 0x68u), 0, 0x68u);
    memset(recomp_memory(segs, 0x80u), 0, 0x80u);
    test_write_u32(0x00850504u, bone_tbl);
    *recomp_memory(0x008783c9u, 1u) = 0u;

    *recomp_memory(strand + 0x00u, 1u) = 2u;   /* segment_count = 2 */
    *recomp_memory(strand + 0x01u, 1u) = 0u;   /* matrix_index = 0 */
    *recomp_memory(strand + 0x02u, 1u) = 1u;   /* kind != 0 (simulate) */
    test_write_f32(strand + 0x04u, 1.0f);           /* segment_length */
    test_write_f32(strand + 0x08u, 0.2f);           /* gravity */
    test_write_f32(strand + 0x0cu, 0.5f);           /* bend */
    test_write_f32(strand + 0x10u, 0.8f);           /* chain_scale */
    test_write_f32(strand + 0x14u, 1.0f);           /* root.x */
    test_write_f32(strand + 0x24u, 0.0f);           /* axis = (0, -1, 0) */
    test_write_f32(strand + 0x28u, -1.0f);
    test_write_f32(strand + 0x2cu, 0.0f);
    test_write_f32(strand + 0x34u, 0.5f);           /* axis_scale */
    test_write_f32(strand + 0x38u, 0.25f);          /* tip_softness */
    test_write_f32(strand + 0x3cu, 0.1f);           /* offset_scale */
    test_write_f32(strand + 0x40u, 10.0f);          /* max_segment */
    test_write_u32(strand + 0x48u, segs);
    test_write_u32(strand + 0x50u, id_main);
    test_write_u32(strand + 0x64u, alt_block);

    test_write_u16(id_main, 0xffffu); /* triggers 0x50510 */
    test_write_u16(id_alt, 0x0007u);  /* triggers 0x50100 */
    test_write_u32(alt_block, id_alt);

    /* Segment 0 initial direction = (1, 0, 0). */
    test_write_f32(segs + 0x10u, 1.0f);
    /* Segment 1 initial direction = (0, 0, 1). */
    test_write_f32(segs + 0x40u + 0x18u, 1.0f);

    mock_ground_height = 2.0f;
    mock_call_count = 0u;
    mock_draw_count = 0u;
    recomp_runtime.registers.esp = 0x00100400u;
    test_write_u32(0x00100404u, strand);
    test_write_u32(0x00100408u, 1u);
    fn();

    /* Verify primary id_list restored, both draw paths ran, and seg0/seg1
       updated their source positions along the chain. */
    if (recomp_runtime.registers.eax != 0u ||
        recomp_runtime.registers.esp != 0x00100404u ||
        test_read_u32(strand + 0x50u) != id_main ||
        mock_draw_count != 2u ||
        mock_seen_draw_ids[0] != 0xffffu ||
        mock_seen_draw_ids[1] != 0x0007u ||
        test_read_f32(segs + 0x00u) != 1.0f ||
        test_read_f32(segs + 0x40u + 0x00u) != 1.0f + test_read_f32(segs + 0x10u)) {
        fprintf(stderr, "FAIL strand_update simulation/draw\n");
        return 0;
    }
    return 1;
}

static int test_trig_rotate_and_pick(void)
{
    RecompFunction fn_sin = recomp_game_math_lookup_manual(0x002835b0u);
    RecompFunction fn_cos = recomp_game_math_lookup_manual(0x002835c0u);
    RecompFunction fn_sincos = recomp_game_math_lookup_manual(0x00283610u);
    RecompFunction fn_atan = recomp_game_math_lookup_manual(0x00283370u);
    RecompFunction fn_atan2 = recomp_game_math_lookup_manual(0x002836c0u);
    RecompFunction fn_rx = recomp_game_math_lookup_manual(0x002852c0u);
    RecompFunction fn_ry = recomp_game_math_lookup_manual(0x002853e0u);
    RecompFunction fn_rz = recomp_game_math_lookup_manual(0x00285500u);
    RecompFunction fn_pick = recomp_game_math_lookup_manual(0x00145750u);

    if (!fn_sin || !fn_cos || !fn_sincos || !fn_atan || !fn_atan2 ||
        !fn_rx || !fn_ry || !fn_rz || !fn_pick) {
        fprintf(stderr, "FAIL trig/rotate/pick lookup\n");
        return 0;
    }

    /* Populate sine table entries for 0, 0x4000, 0x8000, 0xc000. */
    test_write_f32(0x00e65f68u + 0x0000u * 4u, 0.0f);
    test_write_f32(0x00e65f68u + 0x4000u * 4u, 1.0f);
    test_write_f32(0x00e65f68u + 0x8000u * 4u, 0.0f);
    test_write_f32(0x00e65f68u + 0xc000u * 4u, -1.0f);

    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.registers.esp = 0x00100100u;
    test_write_u32(0x00100104u, 0x1004000u);
    fn_sin();
    if (recomp_runtime.fpu_top != 7u || recomp_runtime.fpu_stack[7] != 1.0 ||
        recomp_runtime.registers.eax != 0x4000u) {
        fprintf(stderr, "FAIL sin_u16\n");
        return 0;
    }

    recomp_runtime.registers.esp = 0x00100100u;
    recomp_runtime.fpu_top = 0u;
    test_write_u32(0x00100104u, 0x8000u);
    fn_cos();
    if (recomp_runtime.fpu_top != 7u || recomp_runtime.fpu_stack[7] != -1.0 ||
        recomp_runtime.registers.ecx != 0xc000u) {
        fprintf(stderr, "FAIL cos_u16\n");
        return 0;
    }

    recomp_runtime.registers.esp = 0x00100100u;
    test_write_u32(0x00100104u, 0x4000u);
    test_write_u32(0x00100108u, 0x00160000u);
    fn_sincos();
    if (test_read_f32(0x00160000u) != 1.0f || test_read_f32(0x00160004u) != 0.0f ||
        recomp_runtime.registers.eax != 0x8000u) {
        fprintf(stderr, "FAIL sincos_u16\n");
        return 0;
    }

    /* atan_fast: |x| <= 1 and |x| > 1. */
    recomp_runtime.registers.esp = 0x00100100u;
    recomp_runtime.fpu_top = 0u;
    test_write_f32(0x00100104u, 0.5f);
    fn_atan();
    if (fabs(recomp_runtime.fpu_stack[7] - atan(0.5)) > 2e-3 ||
        fabsf(recomp_runtime.xmm[0].f[0] - (float)recomp_runtime.fpu_stack[7]) > 1e-6f) {
        fprintf(stderr, "FAIL atan_fast small: %g\n", recomp_runtime.fpu_stack[7]);
        return 0;
    }
    recomp_runtime.registers.esp = 0x00100100u;
    recomp_runtime.fpu_top = 0u;
    test_write_f32(0x00100104u, -2.0f);
    fn_atan();
    if (fabs(recomp_runtime.fpu_stack[7] - atan(-2.0)) > 2e-3) {
        fprintf(stderr, "FAIL atan_fast large: %g\n", recomp_runtime.fpu_stack[7]);
        return 0;
    }

    /* atan2_u16: Q1 (+1, +1 -> ~0x2000), Q2 (+1, -1 -> ~0x6000), Q3 (-1, -1 -> ~-0x6000). */
    recomp_runtime.registers.esp = 0x00100100u;
    test_write_f32(0x00100104u, 1.0f);
    test_write_f32(0x00100108u, 1.0f);
    fn_atan2();
    if (abs((int32_t)recomp_runtime.registers.eax - 0x2000) > 40) {
        fprintf(stderr, "FAIL atan2_u16 Q1: %d\n", (int32_t)recomp_runtime.registers.eax);
        return 0;
    }
    recomp_runtime.registers.esp = 0x00100100u;
    test_write_f32(0x00100104u, 1.0f);
    test_write_f32(0x00100108u, -1.0f);
    fn_atan2();
    if (abs((int32_t)recomp_runtime.registers.eax - 0x6000) > 40) {
        fprintf(stderr, "FAIL atan2_u16 Q2: %d\n", (int32_t)recomp_runtime.registers.eax);
        return 0;
    }
    recomp_runtime.registers.esp = 0x00100100u;
    test_write_f32(0x00100104u, -1.0f);
    test_write_f32(0x00100108u, -1.0f);
    fn_atan2();
    if (abs((int32_t)recomp_runtime.registers.eax + 0x6000) > 40) {
        fprintf(stderr, "FAIL atan2_u16 Q3: %d\n", (int32_t)recomp_runtime.registers.eax);
        return 0;
    }

    /* matrix_stack_rotate_{x,y,z} by 90 deg (0x4000) on identity matrix. */
    memset(recomp_memory(0x00ea6080u, 64u), 0, 64u);
    test_write_f32(0x00ea6080u + 0u, 1.0f);
    test_write_f32(0x00ea6080u + 20u, 1.0f);
    test_write_f32(0x00ea6080u + 40u, 1.0f);
    test_write_f32(0x00ea6080u + 60u, 1.0f);
    recomp_runtime.registers.esp = 0x00100100u;
    test_write_u32(0x00100104u, 0x4000u);
    fn_rx();
    /* row1 = (0,0,1,0), row2 = (0,-1,0,0) */
    if (test_read_f32(0x00ea6080u + 24u) != 1.0f || test_read_f32(0x00ea6080u + 36u) != -1.0f) {
        fprintf(stderr, "FAIL matrix_stack_rotate_x\n");
        return 0;
    }
    recomp_runtime.registers.esp = 0x00100100u;
    test_write_u32(0x00100104u, 0x4000u);
    fn_ry();
    /* row2' = (1,0,0,0), row0' = (0,1,0,0) */
    if (test_read_f32(0x00ea6080u + 32u) != 1.0f || test_read_f32(0x00ea6080u + 4u) != 1.0f) {
        fprintf(stderr, "FAIL matrix_stack_rotate_y\n");
        return 0;
    }
    recomp_runtime.registers.esp = 0x00100100u;
    test_write_u32(0x00100104u, 0x4000u);
    fn_rz();
    /* row0'' = (0,0,1,0), row1'' = (0,-1,0,0) */
    if (test_read_f32(0x00ea6080u + 8u) != 1.0f || test_read_f32(0x00ea6080u + 20u) != -1.0f) {
        fprintf(stderr, "FAIL matrix_stack_rotate_z\n");
        return 0;
    }

    /* stage_object_pick: 3 entries, entry 0 filtered (tag<0xf), entry 1 & 2 tied
       at same distance -> entry 2 wins by higher tag, then calls 0x144a90. */
    {
        const uint32_t verts = 0x00161000u;
        const uint32_t entries = 0x00161100u;
        const uint32_t query = 0x00161200u;

        test_write_u32(0x00e0d65cu + 0u, 3u);
        test_write_u32(0x00e0d65cu + 4u, verts);
        test_write_u32(0x00e0d65cu + 8u, entries);
        test_write_f32(verts + 0u, 0.0f); test_write_f32(verts + 8u, 0.0f);
        test_write_f32(verts + 12u, 10.0f); test_write_f32(verts + 20u, 0.0f);
        test_write_u16(entries + 0u, 0u); test_write_u16(entries + 2u, 1u);
        *recomp_memory(entries + 6u, 1u) = 0x05u; /* skipped for mode 0 */
        test_write_u16(entries + 8u, 0u); test_write_u16(entries + 10u, 1u);
        *recomp_memory(entries + 14u, 1u) = 0x10u;
        test_write_u16(entries + 16u, 0u); test_write_u16(entries + 18u, 1u);
        *recomp_memory(entries + 22u, 1u) = 0x20u; /* tie-breaker wins */
        test_write_f32(query + 0u, -3.0f);
        test_write_f32(query + 4u, 4.0f);
        test_write_u32(query + 0x0cu, 0u);

        mock_call_count = 0u;
        recomp_runtime.registers.esp = 0x00100100u;
        test_write_u32(0x00100104u, 0u);
        test_write_u32(0x00100108u, 11u);
        test_write_u32(0x0010010cu, 22u);
        test_write_u32(0x00100110u, query);
        fn_pick();
        if (recomp_runtime.registers.eax != entries + 16u ||
            mock_call_count != 1u || mock_calls[0] != 0x00144a90u) {
            fprintf(stderr, "FAIL stage_object_pick\n");
            return 0;
        }
    }
    return 1;
}

static int test_curve_and_tri_callbacks(void)
{
    RecompFunction fn_eval = recomp_fighter_pose_lookup_manual(0x0002dbe0u);
    RecompFunction fn_sub = recomp_fighter_pose_lookup_manual(0x0002dc70u);
    RecompFunction fn_seg_cb = recomp_fighter_pose_lookup_manual(0x0014a6c0u);
    RecompFunction fn_pt_cb = recomp_fighter_pose_lookup_manual(0x0014a7b0u);
    const uint32_t curve = 0x00162000u;

    if (!fn_eval || !fn_sub || !fn_seg_cb || !fn_pt_cb) {
        fprintf(stderr, "FAIL curve/tri callback lookup\n");
        return 0;
    }

    /* Linear curve from (0,0,0) to (4,8,12) across 4 steps. */
    memset(recomp_memory(curve, 0x70u), 0, 0x70u);
    test_write_vec(curve + 0x10u, (const float[]){1.0f, 2.0f, 3.0f}, 3u);
    test_write_vec(curve + 0x20u, (const float[]){3.0f, 6.0f, 9.0f}, 3u);
    test_write_vec(curve + 0x30u, (const float[]){4.0f, 8.0f, 12.0f}, 3u);
    test_write_f32(curve + 0x50u, 0.25f);
    test_write_f32(curve + 0x54u, 0.75f);
    test_write_f32(curve + 0x58u, 0.5f);
    test_write_u32(curve + 0x5cu, 4u);
    test_write_u32(curve + 0x60u, 0x00770001u);
    test_write_u32(curve + 0x64u, 0xdeadbeefu);

    recomp_runtime.registers.esp = 0x00100200u;
    recomp_runtime.registers.eax = 0x11223344u;
    recomp_runtime.registers.ecx = 0xdeadbeefu;
    recomp_runtime.registers.edx = 0xcafebabeu;
    test_write_u32(0x00100204u, curve);
    fn_eval();
    if (fabsf(test_read_f32(curve + 0x40u) - 2.0f) > 1e-4f ||
        fabsf(test_read_f32(curve + 0x44u) - 4.0f) > 1e-4f ||
        fabsf(test_read_f32(curve + 0x48u) - 6.0f) > 1e-4f ||
        recomp_runtime.registers.ecx != 4u ||
        recomp_runtime.registers.edx != (0x00100200u - 0x1cu) ||
        (recomp_runtime.registers.eax & 0xffff00ffu) != ((0x00100200u - 0x1cu) & 0xffff00ffu) ||
        fabsf(test_read_f32(0x00100200u - 0x2cu) - 6.0f) > 1e-4f) {
        fprintf(stderr, "FAIL stage_curve_eval\n");
        return 0;
    }

    mock_curve_segments = 0u;
    mock_curve_last_user = 0u;
    recomp_runtime.registers.esp = 0x00100200u;
    test_write_u32(0x00100204u, curve);
    fn_sub();
    if (mock_curve_segments != 4u || mock_curve_last_user != 0xdeadbeefu ||
        fabsf(mock_curve_last_prev[0] - 3.0f) > 1e-4f ||
        fabsf(mock_curve_last_cur[0] - 4.0f) > 1e-4f) {
        fprintf(stderr, "FAIL stage_curve_subdivide\n");
        return 0;
    }

    /* Tri callbacks with identity matrix + translation (0, 1, 0). */
    {
        const uint32_t v0 = 0x00163000u;
        const uint32_t v1 = 0x00163010u;
        const uint32_t v2 = 0x00163020u;
        const uint32_t p0 = 0x00163030u;
        const uint32_t p1 = 0x00163040u;
        const uint32_t ctx = 0x00163100u;

        memset(recomp_memory(0x00ea6080u, 64u), 0, 64u);
        test_write_f32(0x00ea6080u + 0u, 1.0f);
        test_write_f32(0x00ea6080u + 20u, 1.0f);
        test_write_f32(0x00ea6080u + 40u, 1.0f);
        test_write_f32(0x00ea6080u + 52u, 1.0f); /* translate Y +1 */
        test_write_f32(0x00ea6080u + 60u, 1.0f);

        test_write_vec(v0, (const float[]){0.0f, 0.0f, 0.0f}, 3u);
        test_write_vec(v1, (const float[]){4.0f, 0.0f, 0.0f}, 3u);
        test_write_vec(v2, (const float[]){0.0f, 0.0f, 4.0f}, 3u);

        test_write_vec(p0, (const float[]){1.0f, 5.0f, 1.0f}, 3u);
        test_write_vec(p1, (const float[]){1.0f, -2.0f, 1.0f}, 3u);

        /* Segment crosses interior of y=1 triangle -> score=0.0 <= limit 0.5 -> EAX=0. */
        test_write_u32(ctx + 0u, p0);
        test_write_u32(ctx + 4u, p1);
        test_write_f32(ctx + 8u, 9.0f);
        test_write_f32(ctx + 12u, 0.5f);
        recomp_runtime.registers.esp = 0x00100200u;
        test_write_u32(0x00100204u, ctx);
        test_write_u32(0x00100208u, v0);
        test_write_u32(0x0010020cu, v1);
        test_write_u32(0x00100210u, v2);
        fn_seg_cb();
        if (test_read_f32(ctx + 8u) != 0.0f || recomp_runtime.registers.eax != 0u) {
            fprintf(stderr, "FAIL stage_tri_segment_callback\n");
            return 0;
        }

        /* Point (1, 5, 1) above y=1 triangle -> dist=4.0 > limit 2.0 -> EAX=1. */
        test_write_u32(ctx + 0u, p0);
        test_write_f32(ctx + 4u, 9.0f);
        test_write_f32(ctx + 8u, 2.0f);
        recomp_runtime.registers.esp = 0x00100200u;
        test_write_u32(0x00100204u, ctx);
        test_write_u32(0x00100208u, v0);
        test_write_u32(0x0010020cu, v1);
        test_write_u32(0x00100210u, v2);
        fn_pt_cb();
        if (fabsf(test_read_f32(ctx + 4u) - 4.0f) > 1e-3f || recomp_runtime.registers.eax != 1u) {
            fprintf(stderr, "FAIL stage_tri_point_callback\n");
            return 0;
        }
    }
    return 1;
}

static int test_wind_clamp_ribbon_and_morph(void)
{
    RecompFunction fn_wind_scale = recomp_fighter_mesh_lookup_manual(0x0026b640u);
    RecompFunction fn_wind_add = recomp_fighter_mesh_lookup_manual(0x0026bb80u);
    RecompFunction fn_clamp = recomp_fighter_mesh_lookup_manual(0x0004ba70u);
    RecompFunction fn_ribbon = recomp_fighter_mesh_lookup_manual(0x00059970u);
    RecompFunction fn_mcopy = recomp_fighter_mesh_lookup_manual(0x0005de00u);
    RecompFunction fn_m2 = recomp_fighter_mesh_lookup_manual(0x0005df90u);
    RecompFunction fn_m3 = recomp_fighter_mesh_lookup_manual(0x0005e210u);

    if (!fn_wind_scale || !fn_wind_add || !fn_clamp || !fn_ribbon ||
        !fn_mcopy || !fn_m2 || !fn_m3) {
        fprintf(stderr, "FAIL wind/clamp/ribbon/morph lookup\n");
        return 0;
    }

    /* Wind radial + delayed ring sample. */
    {
        const uint32_t pos = 0x00164000u;
        const uint32_t out = 0x00164010u;

        *recomp_memory(0x00e5ae51u, 1u) = 0u;
        test_write_f32(0x00e5ae48u, 6.0f); /* radial scale */
        test_write_f32(0x00879ce0u, 0.0f);
        test_write_f32(0x00879ce4u, 0.0f);
        test_write_f32(0x00879ce8u, 0.0f);
        test_write_vec(pos, (const float[]){3.0f, 4.0f, 0.0f}, 3u);
        test_write_u32(0x00e5ae44u, 5u); /* head=5, delay=2 -> idx=(5-2-1)&63 = 2 */
        test_write_f32(0x00e5aa40u + 2u * 16u + 0u, 0.5f);
        test_write_f32(0x00e5aa40u + 2u * 16u + 4u, 1.5f);
        test_write_f32(0x00e5aa40u + 2u * 16u + 8u, 2.5f);

        recomp_runtime.registers.esp = 0x00100300u;
        test_write_u32(0x00100304u, pos);
        test_write_u32(0x00100308u, out);
        fn_wind_scale();
        /* Radial only: 6/5 * (3,4,0) = (3.6, 4.8, 0.0) */
        if (recomp_runtime.registers.eax != out ||
            recomp_runtime.registers.esp != 0x00100304u ||
            fabsf(test_read_f32(out + 0u) - 3.6f) > 1e-3f ||
            fabsf(test_read_f32(out + 4u) - 4.8f) > 1e-3f ||
            fabsf(test_read_f32(out + 8u)) > 1e-3f) {
            fprintf(stderr, "FAIL wind_scale_by_distance\n");
            return 0;
        }

        recomp_runtime.registers.esp = 0x00100300u;
        test_write_u32(0x00100304u, out);
        test_write_u32(0x00100308u, 2u);
        test_write_u32(0x0010030cu, pos);
        fn_wind_add();
        /* Radial: 6/5 * (3,4,0) = (3.6, 4.8, 0) + (0.5, 1.5, 2.5) = (4.1, 6.3, 2.5) */
        if (fabsf(test_read_f32(out + 0u) - 4.1f) > 1e-3f ||
            fabsf(test_read_f32(out + 4u) - 6.3f) > 1e-3f ||
            fabsf(test_read_f32(out + 8u) - 2.5f) > 1e-3f) {
            fprintf(stderr, "FAIL wind_add_delayed_sample\n");
            return 0;
        }
    }

    /* vec3_clamp_distance: (10, 0, 0) clamped to radius 4 around (0, 0, 0) -> (4, 0, 0). */
    {
        const uint32_t p = 0x00164100u;
        const uint32_t a = 0x00164110u;

        test_write_vec(p, (const float[]){10.0f, 0.0f, 0.0f}, 3u);
        test_write_vec(a, (const float[]){0.0f, 0.0f, 0.0f}, 3u);
        recomp_runtime.registers.esp = 0x00100300u;
        test_write_u32(0x00100304u, p);
        test_write_u32(0x00100308u, a);
        test_write_f32(0x0010030cu, 4.0f);
        fn_clamp();
        if (fabsf(test_read_f32(p + 0u) - 4.0f) > 1e-3f || test_read_f32(p + 4u) != 0.0f) {
            fprintf(stderr, "FAIL vec3_clamp_distance\n");
            return 0;
        }
    }

    /* fighter_cloth_ribbon_update: 1 node with identity matrix, no wind, gravity=1,
       clamped to radius 0.5 -> calls 0x56850 + 0x4fd00 and returns 0x1234. */
    {
        const uint32_t ribbon = 0x00165000u;
        const uint32_t cfg = 0x00165040u;
        const uint32_t rest = 0x00165080u;
        const uint32_t node = 0x00165100u;
        const uint32_t mats = 0x00165200u;
        const uint32_t objs = 0x00165300u;

        memset(recomp_memory(ribbon, 0x400u), 0, 0x400u);
        *recomp_memory(0x008783c9u, 1u) = 0u;
        *recomp_memory(0x00e5ae51u, 1u) = 1u; /* wind disabled */
        test_write_u32(0x00850504u, mats);
        test_write_u32(0x0080b7a4u, objs);
        test_write_u32(objs, 0x00169000u);
        test_write_f32(mats + 0u, 1.0f); test_write_f32(mats + 20u, 1.0f);
        test_write_f32(mats + 40u, 1.0f); test_write_f32(mats + 60u, 1.0f);

        test_write_u16(ribbon + 0u, 1u);
        test_write_u32(ribbon + 4u, cfg);
        test_write_u32(ribbon + 8u, node);
        *recomp_memory(cfg + 0u, 1u) = 0u; /* bone 0 */
        test_write_u16(cfg + 2u, 0u); /* mesh 0 */
        test_write_f32(cfg + 0x04u, 1.0f); /* gravity */
        test_write_f32(cfg + 0x0cu, 0.5f); /* damp */
        test_write_f32(cfg + 0x18u, 0.5f); /* radius */
        test_write_u32(cfg + 0x1cu, rest);
        test_write_u32(cfg + 0x20u, 0u); /* calls 0x56850 */
        test_write_u32(cfg + 0x28u, 0x777u);
        test_write_f32(rest + 4u, 2.0f);
        test_write_f32(node + 4u, 2.0f);

        mock_call_count = 0u;
        recomp_runtime.registers.esp = 0x00100400u;
        test_write_u32(0x00100404u, ribbon);
        fn_ribbon();
        if (recomp_runtime.registers.eax != 0x1234u ||
            mock_call_count != 2u ||
            mock_calls[0] != 0x00056850u ||
            mock_calls[1] != 0x0004fd00u ||
            fabsf(test_read_f32(node + 4u) - 1.5f) > 1e-3f) {
            fprintf(stderr, "FAIL fighter_cloth_ribbon_update: y=%g eax=0x%x\n",
                test_read_f32(node + 4u), recomp_runtime.registers.eax);
            return 0;
        }
    }

    /* Morph kernels: 5 vertices (exercises 4-wide + 1-tail). */
    {
        const uint32_t ptrs = 0x00166000u;
        const uint32_t dsts = 0x00166100u;
        const uint32_t s0 = 0x00166200u;
        const uint32_t s1 = 0x00166300u;
        const uint32_t s2 = 0x00166400u;

        for (unsigned i = 0u; i < 5u; ++i) {
            test_write_u32(ptrs + i * 4u, dsts + i * 16u);
            test_write_f32(s0 + i * 12u + 0u, (float)(i + 1u));
            test_write_f32(s0 + i * 12u + 4u, 2.0f);
            test_write_f32(s0 + i * 12u + 8u, 3.0f);
            test_write_f32(s1 + i * 12u + 0u, 10.0f);
            test_write_f32(s1 + i * 12u + 4u, 20.0f);
            test_write_f32(s1 + i * 12u + 8u, 30.0f);
            test_write_f32(s2 + i * 12u + 0u, 100.0f);
            test_write_f32(s2 + i * 12u + 4u, 200.0f);
            test_write_f32(s2 + i * 12u + 8u, 300.0f);
        }

        recomp_runtime.registers.esp = 0x00100300u;
        test_write_u32(0x00100304u, 5u);
        test_write_u32(0x00100308u, ptrs);
        test_write_u32(0x0010030cu, s0);
        fn_mcopy();
        if (test_read_f32(dsts + 4u * 16u + 0u) != 5.0f ||
            test_read_f32(dsts + 4u * 16u + 8u) != 3.0f) {
            fprintf(stderr, "FAIL morph_copy_vec3\n");
            return 0;
        }

        recomp_runtime.registers.eax = 0x55aa1234u;
        recomp_runtime.registers.esp = 0x00100300u;
        test_write_u32(0x00100304u, 5u);
        test_write_u32(0x00100308u, ptrs);
        test_write_u32(0x0010030cu, s0);
        test_write_f32(0x00100310u, 0.5f);
        test_write_u32(0x00100314u, s1);
        test_write_f32(0x00100318u, 0.25f);
        fn_m2();
        if (recomp_runtime.registers.eax != 0x55aa1234u ||
            fabsf(test_read_f32(dsts + 4u * 16u + 0u) - 5.0f) > 1e-5f ||
            fabsf(test_read_f32(dsts + 0u + 4u) - 6.0f) > 1e-5f) {
            fprintf(stderr, "FAIL morph_blend2_vec3\n");
            return 0;
        }

        recomp_runtime.registers.esp = 0x00100300u;
        test_write_u32(0x00100304u, 5u);
        test_write_u32(0x00100308u, ptrs);
        test_write_u32(0x0010030cu, s0);
        test_write_f32(0x00100310u, 0.5f);
        test_write_u32(0x00100314u, s1);
        test_write_f32(0x00100318u, 0.25f);
        test_write_u32(0x0010031cu, s2);
        test_write_f32(0x00100320u, 0.1f);
        fn_m3();
        if (fabsf(test_read_f32(dsts + 4u * 16u + 0u) - 15.0f) > 1e-4f ||
            fabsf(test_read_f32(dsts + 0u + 8u) - 39.0f) > 1e-4f) {
            fprintf(stderr, "FAIL morph_blend3_vec3\n");
            return 0;
        }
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
            !test_fighter_strand_update() ||
            !test_trig_rotate_and_pick() ||
            !test_curve_and_tri_callbacks() ||
            !test_wind_clamp_ribbon_and_morph()) {
            fprintf(stderr, "FAIL mode=%d\n", mode);
            failed = 1;
            break;
        }
    }

    recomp_fast_ram = NULL;
    free(test_ram);
    return failed;
}
