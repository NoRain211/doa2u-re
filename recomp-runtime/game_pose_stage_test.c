/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for the pose constraint handlers and stage heights:
   game_fighter_pose.c (0x2ece0, 0x4bfe0), game_pose_shapes.c (0x4c140,
   0x4c290, 0x4c450, 0x4c4d0, 0x4c610, 0x4c770, 0x4c8b0, 0x4c9a0) and
   game_stage_height.c (0x146920, 0x146e90), plus the limb axis builders
   0x4b8a0 and 0x4b920. The stage and matrix subcalls are mocked;
   every other guest call runs the bound function and is logged. Handlers
   take (float *point, const float *params) with the point at PT and the
   parameter block at PRM. */
#include "game_decomp_test_harness.h"

static uint32_t mock_calls[32];
static uint32_t mock_call_count;
/* Stage height subcalls: the guest ESP and scratch registers at each call. */
static struct { uint32_t sp, eax, ecx, edx; } mock_stage[4];
static uint32_t mock_stage_count;
static float mock_stage_height;
static uint32_t mock_stage_hit;
static uint32_t mock_stage_table;
static float mock_stage_x;
static float mock_stage_z;
/* Matrix callees and 0x4b8a0: address, ESP, ECX and the top stack words. */
static struct { uint32_t address, sp, ecx, stack[7]; } mock_matrix[80];
static uint32_t mock_matrix_count;

void recomp_dispatch_indirect_site(
    uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    const uint32_t sp = recomp_runtime.registers.esp;
    RecompFunction fn;

    (void)saved_esp, (void)member, (void)line;
    if (mock_call_count < 32u) mock_calls[mock_call_count++] = address;
    switch (address) {
    case 0x00283ea0u: /* GAME_FN_MATRIX_LOAD */
    case 0x00283ed0u: /* GAME_FN_MATRIX_STORE */
    case 0x002840d0u: /* GAME_FN_MATRIX_PUSH */
    case 0x00284140u: /* GAME_FN_MATRIX_POP */
    case 0x00284e10u: /* GAME_FN_MATRIX_INVERT_SSE */
    case 0x002852c0u: /* GAME_FN_MATRIX_ROTATE_X */
    case 0x002853e0u: /* GAME_FN_MATRIX_ROTATE_Y */
    case 0x00285500u: /* GAME_FN_MATRIX_ROTATE_Z */
    case 0x0004b8a0u: /* limb_axis_matrix_build runs for real below */
        if (mock_matrix_count < 80u) {
            mock_matrix[mock_matrix_count].address = address;
            mock_matrix[mock_matrix_count].sp = sp;
            mock_matrix[mock_matrix_count].ecx = recomp_runtime.registers.ecx;
            for (unsigned i = 0u; i < 7u; ++i)
                mock_matrix[mock_matrix_count].stack[i] = test_read_u32(sp + 4u * i);
            ++mock_matrix_count;
        }
        if (address == 0x0004b8a0u) break;
        recomp_runtime.registers.esp = sp + 4u; /* cdecl ret */
        return;
    case 0x00149e20u:
    case 0x00146890u:
    case 0x00146bf0u:
    case 0x001466d0u:
        if (mock_stage_count < 4u) {
            mock_stage[mock_stage_count].sp = sp;
            mock_stage[mock_stage_count].eax = recomp_runtime.registers.eax;
            mock_stage[mock_stage_count].ecx = recomp_runtime.registers.ecx;
            mock_stage[mock_stage_count].edx = recomp_runtime.registers.edx;
            ++mock_stage_count;
        }
        if (address == 0x00146bf0u) {
            /* Height probe: writes *arg1 and returns hit in EAX. */
            test_write_f32(test_read_u32(sp + 4u), mock_stage_height);
            recomp_runtime.registers.eax = mock_stage_hit;
        } else if (address == 0x001466d0u) {
            /* Rewrites the caller's (table, x, z) through the three pointers. */
            test_write_u32(test_read_u32(sp + 4u), mock_stage_table);
            test_write_f32(test_read_u32(sp + 8u), mock_stage_x);
            test_write_f32(test_read_u32(sp + 12u), mock_stage_z);
        } else {
            /* 0x149e20 / 0x146890: the height in st(0). */
            test_x87_push((double)mock_stage_height);
        }
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    /* Bound callees run for real. */
    fn = test_lookup_decomp(address);
    if (fn == NULL) {
        fprintf(stderr, "unexpected guest call 0x%08x\n", address);
        abort();
    }
    fn();
}

#define PT 0x001a0000u
#define PRM 0x001a0010u
#define A5 0xa5a5a5a5u

static RecompFunction pose_fn(uint32_t address)
{
    RecompFunction fn = recomp_fighter_pose_lookup_manual(address);
    if (fn == NULL) fn = recomp_pose_shapes_lookup_manual(address);
    if (fn == NULL) fn = recomp_stage_height_lookup_manual(address);
    return test_bound_fn(fn, address);
}

static void handler_call(RecompFunction fn, const float point[3],
    const float *params, unsigned count)
{
    test_reset_regs(0x037fu);
    test_write_vec(PT, point, 3u);
    test_write_vec(PRM, params, count);
    test_write_u32(TEST_FIX_ESP + 4u, PT);
    test_write_u32(TEST_FIX_ESP + 8u, PRM);
    fn();
}

static double x87_rnd(uint16_t cw, double v)
{
    return (cw & 0x300u) != 0u ? v : recomp_fp_round24(v);
}

static int test_approach_with_deadzone(void)
{
    RecompFunction fn = pose_fn(0x0002ece0u);
    const uint32_t v = 0x001a0000u;
    static const struct {
        float v, target, dead, div, max, want;
        uint32_t ah;
        bool past_div;
    } cases[] = {
        {0.0f, 5.0f, 1.0f, 0.0f, 3.0f, 0.0f, 0x42u, false},   /* +0 divisor */
        {0.0f, 5.0f, 1.0f, -0.0f, 3.0f, 0.0f, 0x42u, false},  /* -0 divisor */
        {2.0f, 2.0f, 1.0f, 1.0f, 3.0f, 2.0f, 0x42u, true},    /* at target */
        {0.0f, 10.0f, 1.0f, 2.0f, 3.0f, 3.0f, 0x03u, true},   /* capped */
        {0.0f, 10.0f, 1.0f, 4.0f, 3.0f, 2.25f, 0x03u, true},  /* step */
        {-0.0f, 10.0f, 1.0f, -2.0f, 3.0f, 0.0f, 0x03u, true}, /* reversed: -0 + +0 */
        {10.0f, 0.0f, 1.0f, 2.0f, 3.0f, 7.0f, 0x02u, true},
        {10.0f, 0.0f, 1.0f, 4.0f, 3.0f, 7.75f, 0x02u, true},
        {-0.0f, -10.0f, 1.0f, -2.0f, 3.0f, 0.0f, 0x02u, true},
        {0.0f, 0.5f, 1.0f, 1.0f, 3.0f, 0.0f, 0x03u, true},    /* dead zone */
        {0.5f, 0.0f, 1.0f, 1.0f, 3.0f, 0.5f, 0x02u, true},
        {1.0f, 5.0f, 1.0f, NAN, 3.0f, NAN, 0x03u, true},      /* NaN divisor runs */
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const bool want_nan = cases[i].want != cases[i].want;
        float got;

        test_reset_regs(0x037fu);
        test_write_f32(v, cases[i].v);
        test_write_u32(TEST_FIX_ESP + 4u, v);
        test_write_f32(TEST_FIX_ESP + 8u, cases[i].target);
        test_write_f32(TEST_FIX_ESP + 12u, cases[i].dead);
        test_write_f32(TEST_FIX_ESP + 16u, cases[i].div);
        test_write_f32(TEST_FIX_ESP + 20u, cases[i].max);
        fn();
        got = test_read_f32(v);
        if (!test_regs_are(test_with_ah(TEST_FIX_EAX, cases[i].ah),
                cases[i].past_div ? v : TEST_FIX_ECX, TEST_FIX_EDX) ||
            (want_nan ? got == got : !test_same_f32_bits(got, cases[i].want)) ||
            test_read_u32(TEST_FIX_ESP - 4u) != A5 || test_read_u32(TEST_FIX_ESP + 4u) != v ||
            recomp_runtime.fpu_top != 0u) {
            fprintf(stderr, "FAIL approach_with_deadzone case %u: %g\n", i, got);
            return 0;
        }
    }
    return 1;
}

static int test_pose_box_push_out(void)
{
    RecompFunction fn = pose_fn(0x0004c140u);
    static const float boxes[2][6] = {
        {0.0f, 10.0f, 0.0f, 10.0f, 0.0f, 10.0f},
        {0.0f, 10.0f, 0.0f, 20.0f, 0.0f, 20.0f},
    };
    /* ecx: -1 untouched, else PT + offset. */
    static const struct {
        float p[3];
        unsigned box;
        uint32_t eax;
        float want[3];
        int ecx;
    } cases[] = {
        {{-1.0f, 5.0f, 5.0f}, 0u, 0u, {-1.0f, 5.0f, 5.0f}, -1},
        {{11.0f, 5.0f, 5.0f}, 0u, 0u, {11.0f, 5.0f, 5.0f}, 4},
        {{5.0f, -1.0f, 5.0f}, 0u, 0u, {5.0f, -1.0f, 5.0f}, 4},
        {{5.0f, 11.0f, 5.0f}, 0u, 0u, {5.0f, 11.0f, 5.0f}, 8},
        {{5.0f, 5.0f, -1.0f}, 0u, 0u, {5.0f, 5.0f, -1.0f}, 8},
        {{5.0f, 5.0f, 11.0f}, 0u, 0u, {5.0f, 5.0f, 11.0f}, 8},
        {{1.0f, 5.0f, 5.0f}, 0u, 1u, {0.0f, 5.0f, 5.0f}, 8},
        {{9.0f, 5.0f, 5.0f}, 0u, 1u, {10.0f, 5.0f, 5.0f}, 8},
        {{5.0f, 1.0f, 5.0f}, 0u, 1u, {5.0f, 0.0f, 5.0f}, 8},
        {{5.0f, 9.0f, 5.0f}, 0u, 1u, {5.0f, 10.0f, 5.0f}, 8},
        {{5.0f, 5.0f, 1.0f}, 0u, 1u, {5.0f, 5.0f, 0.0f}, 8},
        {{5.0f, 5.0f, 9.0f}, 0u, 1u, {5.0f, 5.0f, 10.0f}, 8}, /* index 5 path */
        {{5.0f, 10.0f, 10.0f}, 1u, 1u, {0.0f, 10.0f, 10.0f}, 8}, /* x min/max tie */
        {{2.0f, 5.0f, 8.0f}, 0u, 1u, {0.0f, 5.0f, 8.0f}, 8},  /* z max ties x min */
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        handler_call(fn, cases[i].p, boxes[cases[i].box], 6u);
        if (!test_regs_are(cases[i].eax,
                cases[i].ecx < 0 ? TEST_FIX_ECX : PT + (uint32_t)cases[i].ecx, PT) ||
            !test_vec_bits_is(PT, cases[i].want, 3u) ||
            test_read_u32(TEST_FIX_ESP - 4u) != (cases[i].ecx < 0 ? A5 : TEST_FIX_ESI) ||
            test_read_u32(TEST_FIX_ESP - 8u) != A5 || test_read_u32(TEST_FIX_ESP + 4u) != PT ||
            recomp_runtime.fpu_top != 0u) {
            fprintf(stderr, "FAIL pose_box_push_out case %u\n", i);
            return 0;
        }
    }
    return 1;
}

static int test_pose_rounded_box_push_out(void)
{
    RecompFunction fn = pose_fn(0x0004c290u);
    static const float box[6] = {0.0f, 10.0f, 0.0f, 10.0f, 0.0f, 4.0f};
    /* radius 2: x/y limits 2..8, z measured from 2. */
    static const struct { float p[3], dx, dy, dz; } cases[] = {
        {{1.0f, 5.0f, 3.0f}, -1.0f, 0.0f, 1.0f},   /* inside the radius */
        {{2.0f, 5.0f, 2.0f}, 0.0f, 0.0f, 0.0f},    /* zero length */
        {{0.5f, 0.5f, 3.5f}, -1.5f, -1.5f, 1.5f},  /* past the radius */
        {{9.0f, 9.5f, 0.5f}, 1.0f, 1.5f, -1.5f},
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const float *p = cases[i].p;
        const float dx = cases[i].dx, dy = cases[i].dy, dz = cases[i].dz;
        const float dist = test_ref_fast_sqrt((dz * dz + dy * dy) + dx * dx);
        const bool moved = 2.0f > dist;
        const float scale = dist == 0.0f ? 1.0f : (2.0f - dist) / dist;
        const float want[3] = {
            moved ? scale * dx + p[0] : p[0],
            moved ? scale * dy + p[1] : p[1],
            moved ? scale * dz + p[2] : p[2],
        };

        handler_call(fn, p, box, 6u);
        if (!test_regs_are(moved ? 1u : 0u, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !test_vec_bits_is(PT, want, 3u) ||
            test_read_u32(TEST_FIX_ESP - 0x10u) != TEST_FIX_ESI ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x0cu), dist) ||
            test_read_f32(TEST_FIX_ESP - 8u) != 2.0f ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 4u), dz) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 4u), dy) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 8u), dx) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x14u), dist) ||
            test_read_u32(TEST_FIX_ESP - 0x18u) != 0x0004c3c3u ||
            test_read_u32(TEST_FIX_ESP - 0x1cu) != TEST_FIX_EBP ||
            recomp_runtime.fpu_top != 0u ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)dist) ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[6], 2.0)) {
            fprintf(stderr, "FAIL pose_rounded_box_push_out case %u\n", i);
            return 0;
        }
    }

    /* On the z face: outside, only ESI pushed. */
    {
        const float p[3] = {5.0f, 5.0f, 4.0f};

        handler_call(fn, p, box, 6u);
        if (!test_regs_are(0u, TEST_FIX_ECX, TEST_FIX_EDX) || !test_vec_bits_is(PT, p, 3u) ||
            test_read_u32(TEST_FIX_ESP - 0x10u) != TEST_FIX_ESI ||
            test_read_u32(TEST_FIX_ESP - 0x0cu) != A5 ||
            test_read_u32(TEST_FIX_ESP - 0x14u) != A5 || test_read_u32(TEST_FIX_ESP + 4u) != PT ||
            test_read_u32(TEST_FIX_ESP + 8u) != PRM) {
            fprintf(stderr, "FAIL pose_rounded_box_push_out outside\n");
            return 0;
        }
    }
    return 1;
}

static int test_pose_box_clamp(void)
{
    RecompFunction fn = pose_fn(0x0004c450u);
    static const float boxes[2][6] = {
        {0.0f, 10.0f, 0.0f, 10.0f, 1.5f, 10.0f},
        {-0.0f, 10.0f, 0.0f, 10.0f, 1.5f, 10.0f},
    };
    static const struct {
        float p[3];
        unsigned box;
        uint32_t eax;
        float want[3];
        bool zmin;
    } cases[] = {
        {{5.0f, 5.0f, 5.0f}, 0u, 0u, {5.0f, 5.0f, 5.0f}, false},
        {{5.0f, 5.0f, -1.0f}, 0u, 1u, {5.0f, 5.0f, 1.5f}, true},
        {{-1.0f, 11.0f, 12.0f}, 0u, 1u, {0.0f, 10.0f, 10.0f}, false},
        {{11.0f, -1.0f, 5.0f}, 0u, 1u, {10.0f, 0.0f, 5.0f}, false},
        {{-1.0f, 5.0f, 0.0f}, 1u, 1u, {-0.0f, 5.0f, 1.5f}, true}, /* raw -0 bound */
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        handler_call(fn, cases[i].p, boxes[cases[i].box], 6u);
        if (!test_regs_are(cases[i].eax, cases[i].zmin ? test_f32_bits(1.5f) : PRM, PT) ||
            !test_vec_bits_is(PT, cases[i].want, 3u) || test_read_u32(TEST_FIX_ESP - 4u) != A5) {
            fprintf(stderr, "FAIL pose_box_clamp case %u\n", i);
            return 0;
        }
    }

    /* A NaN coordinate fails both compares and keeps its bits. */
    {
        const float p[3] = {0.0f, 5.0f, 5.0f};

        test_reset_regs(0x037fu);
        test_write_vec(PT, p, 3u);
        test_write_u32(PT, 0x7fc00001u);
        test_write_vec(PRM, boxes[0], 6u);
        test_write_u32(TEST_FIX_ESP + 4u, PT);
        test_write_u32(TEST_FIX_ESP + 8u, PRM);
        fn();
        if (!test_regs_are(0u, PRM, PT) || test_read_u32(PT) != 0x7fc00001u ||
            test_read_f32(PT + 4u) != 5.0f || test_read_f32(PT + 8u) != 5.0f) {
            fprintf(stderr, "FAIL pose_box_clamp NaN\n");
            return 0;
        }
    }
    return 1;
}

static int test_pose_tapered_capsule_push_out(void)
{
    RecompFunction fn = pose_fn(0x0004c610u);
    static const float prm[6] = {0.0f, 0.0f, 1.0f, 3.0f, 0.0f, 10.0f};
    static const float points[][3] = {
        {0.5f, 0.0f, 10.5f}, /* past max z: r1, dz from max */
        {0.5f, 0.0f, -0.5f}, /* below min z: r0 */
        {1.5f, 0.0f, 5.0f},  /* between: r(z) = 2 */
        {0.0f, 0.0f, 5.0f},  /* zero length */
        {2.5f, 0.0f, 5.0f},  /* outside */
        {0.3f, -2.9f, 11.0f},
        {-0.2f, 0.7f, 2.5f},
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof points / sizeof points[0]; ++i) {
        const float *p = points[i];
        const float dx = p[0] - prm[0];
        const float dy = p[1] - prm[1];
        float r;
        float dz;
        float dist;
        float scale;
        bool moved;
        float want[3];

        if (p[2] > prm[5]) {
            r = prm[3];
            dz = p[2] - prm[5];
        } else if (prm[4] > p[2]) {
            r = prm[2];
            dz = p[2] - prm[4];
        } else {
            r = ((p[2] - prm[4]) / (prm[5] - prm[4])) * (prm[3] - prm[2]) + prm[2];
            dz = 0.0f;
        }
        dist = test_ref_fast_sqrt((dz * dz + dy * dy) + dx * dx);
        moved = r > dist;
        scale = dist == 0.0f ? 1.0f : (r - dist) / dist;
        want[0] = moved ? scale * dx + p[0] : p[0];
        want[1] = moved ? scale * dy + p[1] : p[1];
        want[2] = moved ? scale * dz + p[2] : p[2];

        handler_call(fn, p, prm, 6u);
        if (!test_regs_are(moved ? 1u : 0u, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !test_vec_bits_is(PT, want, 3u) ||
            test_read_u32(TEST_FIX_ESP - 0x14u) != TEST_FIX_EDI ||
            test_read_u32(TEST_FIX_ESP - 0x10u) != TEST_FIX_ESI ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x0cu), dist) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 8u), dx) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 4u), dy) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 4u), dz) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 8u), r) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x18u), dist) ||
            test_read_u32(TEST_FIX_ESP - 0x1cu) != 0x0004c6e9u ||
            test_read_u32(TEST_FIX_ESP - 0x20u) != TEST_FIX_EBP ||
            recomp_runtime.fpu_top != 0u ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)dist) ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[6], (double)r)) {
            fprintf(stderr, "FAIL pose_tapered_capsule_push_out case %u\n", i);
            return 0;
        }
    }
    return 1;
}

/* 0x4c4d0 pushes out of the circle, 0x4c770 keeps the point inside; both
   save the params pointer, held in EBP at the sqrt call, under the sqrt's
   return address. */
static int test_pose_circle_constraints(void)
{
    static const float prm[6] = {2.0f, 0.0f, 0.0f, 2.0f, -1.0f, 1.0f};
    static const struct { uint32_t address, ret; float p[3]; } cases[] = {
        {0x0004c4d0u, 0x0004c585u, {1.0f, 0.0f, 0.0f}},
        {0x0004c4d0u, 0x0004c585u, {3.0f, 4.0f, 0.0f}},
        {0x0004c4d0u, 0x0004c585u, {0.5f, -0.5f, -1.5f}},
        {0x0004c770u, 0x0004c825u, {1.0f, 0.0f, 0.0f}},
        {0x0004c770u, 0x0004c825u, {3.0f, 4.0f, 2.0f}},
        {0x0004c770u, 0x0004c825u, {-1.5f, 1.0f, 0.5f}},
    };

    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        RecompFunction fn = pose_fn(cases[i].address);
        const bool inside = cases[i].address == 0x0004c770u;
        const float *p = cases[i].p;
        /* Axis 2: the normal is z, the plane is (x, y). */
        const float o1 = p[0] - prm[1];
        const float o2 = p[1] - prm[2];
        const float on = p[2] > prm[5] ? p[2] - prm[5] :
            prm[4] > p[2] ? p[2] - prm[4] : 0.0f;
        const float dist = test_ref_fast_sqrt(on * on + o2 * o2 + o1 * o1);
        const bool moved = inside ? dist > prm[3] : prm[3] > dist;
        const float scale = dist == 0.0f ? 1.0f : (prm[3] - dist) / dist;
        const float want[3] = {
            moved ? scale * o1 + p[0] : p[0],
            moved ? scale * o2 + p[1] : p[1],
            moved ? scale * on + p[2] : p[2],
        };

        if (fn == NULL) return 0;
        handler_call(fn, p, prm, 6u);
        if (!test_regs_are(moved ? 1u : 0u, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !test_vec_bits_is(PT, want, 3u) ||
            test_read_u32(TEST_FIX_ESP - 0x1cu) != TEST_FIX_EDI ||
            test_read_u32(TEST_FIX_ESP - 0x18u) != TEST_FIX_ESI ||
            test_read_u32(TEST_FIX_ESP - 0x14u) != TEST_FIX_EBP ||
            test_read_u32(TEST_FIX_ESP - 0x10u) != TEST_FIX_EBX ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x0cu), dist) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 8u), o1) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 4u), o2) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 8u), on) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x20u), dist) ||
            test_read_u32(TEST_FIX_ESP - 0x24u) != cases[i].ret ||
            test_read_u32(TEST_FIX_ESP - 0x28u) != PRM ||
            recomp_runtime.fpu_top != 0u) {
            fprintf(stderr, "FAIL pose_circle 0x%08x case %u\n", cases[i].address, i);
            return 0;
        }
    }
    return 1;
}

static int test_pose_sphere_push_out(void)
{
    RecompFunction fn = pose_fn(0x0004c8b0u);
    static const float prm[4] = {0.0f, 0.0f, 0.0f, 2.0f};
    static const float points[][3] = {
        {3.0f, 0.0f, 0.0f}, {1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f},
        {0.6f, -0.8f, 0.5f}, {-1.2f, 1.6f, 0.3f},
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof points / sizeof points[0]; ++i) {
        const float *p = points[i];
        const float dz = p[2] - prm[2], dy = p[1] - prm[1], dx = p[0] - prm[0];
        const float dist = test_ref_fast_sqrt((dz * dz + dy * dy) + dx * dx);
        const bool moved = prm[3] > dist;
        const float scale = dist == 0.0f ? 1.0f : (prm[3] - dist) / dist;
        const float want[3] = {
            moved ? scale * dx + p[0] : p[0],
            moved ? scale * dy + p[1] : p[1],
            moved ? scale * dz + p[2] : p[2],
        };

        handler_call(fn, p, prm, 4u);
        if (!test_regs_are(moved ? 1u : 0u, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !test_vec_bits_is(PT, want, 3u) ||
            test_read_u32(TEST_FIX_ESP - 0x14u) != TEST_FIX_EDI ||
            test_read_u32(TEST_FIX_ESP - 0x10u) != TEST_FIX_ESI ||
            test_read_u32(TEST_FIX_ESP - 0x0cu) != TEST_FIX_EBX ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 8u), dy) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 4u), dz) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 4u), dist) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 8u), dx) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x18u), dist) ||
            test_read_u32(TEST_FIX_ESP - 0x1cu) != 0x0004c916u ||
            test_read_u32(TEST_FIX_ESP - 0x20u) != TEST_FIX_EBP ||
            recomp_runtime.fpu_top != 0u ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)dist) ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[6], (double)prm[3])) {
            fprintf(stderr, "FAIL pose_sphere_push_out case %u\n", i);
            return 0;
        }
    }
    return 1;
}

static int test_pose_ellipsoid_push_out(void)
{
    RecompFunction fn = pose_fn(0x0004c9a0u);
    static const float prm[6] = {0.5f, -1.0f, 2.0f, 2.0f, 4.0f, 8.0f};
    static const float points[][3] = {
        {1.5f, -1.0f, 2.0f},  /* n = (0.5, 0, 0) */
        {4.5f, -1.0f, 2.0f},  /* n = (2, 0, 0): outside */
        {0.5f, -1.0f, 2.0f},  /* zero length */
        {1.0f, 0.0f, 4.0f},   /* n = (0.25, 0.25, 0.25) */
        {-0.7f, -3.1f, 7.5f},
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof points / sizeof points[0]; ++i) {
        const float *p = points[i];
        const float nx = (p[0] - prm[0]) / prm[3];
        const float ny = (p[1] - prm[1]) / prm[4];
        const float nz = (p[2] - prm[2]) / prm[5];
        const float dist = test_ref_fast_sqrt((nz * nz + ny * ny) + nx * nx);
        const bool moved = 1.0f > dist;
        const float scale = dist == 0.0f ? 1.0f : (1.0f - dist) / dist;
        const float want[3] = {
            moved ? (scale * nx) * prm[3] + p[0] : p[0],
            moved ? (scale * ny) * prm[4] + p[1] : p[1],
            moved ? (scale * nz) * prm[5] + p[2] : p[2],
        };

        handler_call(fn, p, prm, 6u);
        if (!test_regs_are(moved ? 1u : 0u, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !test_vec_bits_is(PT, want, 3u) ||
            test_read_u32(TEST_FIX_ESP - 0x1cu) != TEST_FIX_EDI ||
            test_read_u32(TEST_FIX_ESP - 0x18u) != TEST_FIX_ESI ||
            test_read_f32(TEST_FIX_ESP - 0x14u) != prm[3] ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x10u), ny) ||
            test_read_f32(TEST_FIX_ESP - 0x0cu) != prm[4] ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 8u), nz) ||
            test_read_f32(TEST_FIX_ESP - 4u) != prm[5] ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 4u), nx) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 8u), dist) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x20u), dist) ||
            test_read_u32(TEST_FIX_ESP - 0x24u) != 0x0004ca32u ||
            test_read_u32(TEST_FIX_ESP - 0x28u) != TEST_FIX_EBP ||
            recomp_runtime.fpu_top != 0u ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)dist) ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[6], 1.0)) {
            fprintf(stderr, "FAIL pose_ellipsoid_push_out case %u\n", i);
            return 0;
        }
    }
    return 1;
}

/* 0x4bfe0 through the handler table into the bound sphere and clamp. */
static int test_pose_constraints_dispatch(void)
{
    RecompFunction fn = pose_fn(0x0004bfe0u);
    const uint32_t matrix = 0x001a0400u;
    const uint32_t list = 0x001a0500u;
    const uint32_t position = 0x001a0600u;
    const uint32_t delta = 0x001a0610u;
    static const float sphere[4] = {0.0f, 0.0f, 0.0f, 2.0f};
    static const float clamp[6] = {-10.0f, 1.5f, -10.0f, 10.0f, -10.0f, 10.0f};
    const float start[3] = {1.0f, 0.0f, 0.0f};
    const float zero[3] = {0.0f, 0.0f, 0.0f};
    const float moved[3] = {0.5f, 0.0f, 0.0f};
    float identity[16];
    bool ok;

    if (fn == NULL) return 0;
    memset(identity, 0, sizeof identity);
    identity[0] = identity[5] = identity[10] = identity[15] = 1.0f;
    test_reset_regs(0x037fu);
    test_write_vec(matrix, identity, 16u);
    test_write_u32(0x0080b7a0u, matrix);
    test_write_u32(0x00850504u, matrix);
    test_write_u32(0x0064c79cu, 0x0004c8b0u);
    test_write_u32(0x0064c79cu + 4u, 0x0004c450u);
    memset(recomp_memory(list, 0x60u), 0, 0x60u);
    *recomp_memory(list + 1u, 1u) = 0u;
    test_write_vec(list + 4u, sphere, 4u);
    *recomp_memory(list + 0x1du, 1u) = 1u;
    test_write_vec(list + 0x20u, clamp, 6u);
    *recomp_memory(list + 0x39u, 1u) = 0xffu;
    test_write_vec(position, start, 3u);
    test_write_vec(delta, zero, 3u);
    test_write_u32(TEST_FIX_ESP + 4u, list);
    test_write_u32(TEST_FIX_ESP + 8u, 0u);
    test_write_u32(TEST_FIX_ESP + 12u, position);
    test_write_u32(TEST_FIX_ESP + 16u, delta);
    mock_call_count = 0u;
    fn();
    ok = recomp_runtime.registers.eax == 0u &&
        recomp_runtime.registers.esp == TEST_FIX_ESP + 4u &&
        test_vec_bits_is(delta, moved, 3u) && test_vec_bits_is(position, start, 3u) &&
        mock_call_count == 3u && mock_calls[0] == 0x0004c8b0u &&
        mock_calls[1] == 0x00282ef0u && mock_calls[2] == 0x0004c450u &&
        test_read_u32(TEST_FIX_ESP - 0x3cu) == 0x0004c094u &&
        test_read_u32(TEST_FIX_ESP - 0x38u) == TEST_FIX_ESP - 0x30u &&
        test_read_u32(TEST_FIX_ESP - 0x34u) == list + 0x20u &&
        test_read_f32(TEST_FIX_ESP - 0x30u) == 1.5f &&
        test_read_u32(TEST_FIX_ESP - 0x58u) == 0x0004c916u;
    if (!ok) {
        fprintf(stderr, "FAIL fighter_pose_constraints_apply dispatch\n");
        return 0;
    }
    return 1;
}

/* Stage grid: cell 2, scale 3, base 0.1, bounds 0..20 (max z as given),
   stride 11, cells at "cells". */
#define STAGE_CELLS 0x001a1000u
#define STAGE_T 0x001a1800u
#define STAGE_T2 0x001a1840u
#define STAGE_BASE 0.1f

static void stage_grid(uint32_t table, uint32_t cells, float max_z)
{
    const float head[7] = {2.0f, 3.0f, STAGE_BASE, 0.0f, 0.0f, 20.0f, max_z};

    test_write_vec(table, head, 7u);
    test_write_u32(table + 0x1cu, 0u);
    test_write_u32(table + 0x20u, 11u);
    test_write_u32(table + 0x24u, cells);
}

static void stage_setup(uint8_t kind)
{
    *recomp_memory(0x008783a9u, 1u) = 5u;
    *recomp_memory(0x0087cfa4u + 5u, 1u) = kind;
    test_write_u32(0x00e0d64cu, 0x00badbadu);
    test_write_u32(0x00e0d6e8u, 0x00123456u);
    memset(recomp_memory(STAGE_CELLS, 0x200u), 0, 0x200u);
    stage_grid(STAGE_T, STAGE_CELLS, 20.0f);
    mock_stage_count = 0u;
    mock_call_count = 0u;
    mock_stage_height = 3.25f;
}

static void stage_call(RecompFunction fn, uint16_t cw, uint32_t table, float x, float z)
{
    test_reset_regs(cw);
    test_write_u32(TEST_FIX_ESP + 4u, table);
    test_write_f32(TEST_FIX_ESP + 8u, x);
    test_write_f32(TEST_FIX_ESP + 12u, z);
    fn();
}

static bool st0_is(double v)
{
    return recomp_runtime.fpu_top == 7u && test_same_f64_bits(recomp_runtime.fpu_stack[7], v);
}

/* No grid, kind 0x39 and the bounds: shared by 0x146920 and 0x146e90.
   "frame" is how far below the entry the kind 0x39 call is made. */
static int stage_edge_cases(RecompFunction fn, const char *name, uint32_t frame,
    uint32_t ret)
{
    const uint32_t xb = test_f32_bits(4.5f), zb = test_f32_bits(6.5f);

    /* No cells: 1.0, EAX = table, ECX = 0. */
    stage_setup(0x39u);
    stage_grid(STAGE_T, 0u, 20.0f);
    stage_call(fn, 0x037fu, STAGE_T, 4.5f, 6.5f);
    if (!test_regs_are(STAGE_T, 0u, TEST_FIX_EDX) || !st0_is(1.0) || mock_call_count != 0u) {
        fprintf(stderr, "FAIL %s no cells\n", name);
        return 0;
    }
    /* Ground table, another kind: EAX = stage index. */
    stage_setup(0x38u);
    stage_grid(0x00e0d690u, 0u, 20.0f);
    stage_call(fn, 0x037fu, 0x00e0d690u, 4.5f, 6.5f);
    if (!test_regs_are(5u, 0u, TEST_FIX_EDX) || !st0_is(1.0) || mock_call_count != 0u) {
        fprintf(stderr, "FAIL %s ground table\n", name);
        return 0;
    }
    /* Ground table, kind 0x39: 0x149e20(x, z) with ECX = z, EDX = x. */
    stage_setup(0x39u);
    stage_grid(0x00e0d690u, 0u, 20.0f);
    stage_call(fn, 0x037fu, 0x00e0d690u, 4.5f, 6.5f);
    if (!test_regs_are(5u, zb, xb) || !st0_is(3.25) ||
        mock_call_count != 1u || mock_calls[0] != 0x00149e20u ||
        mock_stage[0].sp != TEST_FIX_ESP - frame - 0x0cu ||
        mock_stage[0].eax != 5u || mock_stage[0].ecx != zb || mock_stage[0].edx != xb ||
        test_read_u32(TEST_FIX_ESP - frame - 0x0cu) != ret ||
        test_read_u32(TEST_FIX_ESP - frame - 8u) != xb ||
        test_read_u32(TEST_FIX_ESP - frame - 4u) != zb) {
        fprintf(stderr, "FAIL %s kind 0x39\n", name);
        return 0;
    }

    /* Outside the grid: base + 10000, or base + 1 on the edge grid. A NaN
       coordinate is inside, so only the real bounds count here. */
    {
        static const struct { float x, z; } outside[] = {
            {21.0f, 5.0f}, {-1.0f, 5.0f}, {5.0f, 20.5f}, {5.0f, -0.5f},
        };

        for (unsigned i = 0u; i < 4u; ++i) {
            for (unsigned edge = 0u; edge < 2u; ++edge) {
                const double want = (double)STAGE_BASE + (edge ? 1.0 : 10000.0);

                stage_setup(0x37u);
                if (edge) test_write_u32(0x00e0d6e8u, STAGE_CELLS);
                stage_call(fn, 0x007fu, STAGE_T, outside[i].x, outside[i].z);
                if (!test_regs_are(STAGE_T, STAGE_CELLS, edge ? STAGE_CELLS : 0x00123456u) ||
                    !st0_is(recomp_fp_round24(want)) || mock_call_count != 0u ||
                    test_read_u32(TEST_FIX_ESP - 4u) != A5) {
                    fprintf(stderr, "FAIL %s outside %u edge %u\n", name, i, edge);
                    return 0;
                }
            }
        }
    }
    return 1;
}

static int test_stage_ground_height(void)
{
    RecompFunction fn = pose_fn(0x00146920u);
    static const uint16_t cws[] = {0x037fu, 0x007fu};

    if (fn == NULL || !stage_edge_cases(fn, "stage_ground_height", 0u, 0x00146951u)) return 0;

    /* Kind 0x37 jumps to 0x146890 on the caller's frame: nothing pushed. */
    stage_setup(0x37u);
    stage_call(fn, 0x037fu, STAGE_T, 4.9f, 7.1f);
    if (!test_regs_are(STAGE_T, STAGE_CELLS, 5u) || !st0_is(3.25) ||
        mock_call_count != 1u || mock_calls[0] != 0x00146890u ||
        mock_stage[0].sp != TEST_FIX_ESP || mock_stage[0].eax != STAGE_T ||
        mock_stage[0].ecx != STAGE_CELLS || mock_stage[0].edx != 5u ||
        test_read_u32(TEST_FIX_ESP + 4u) != STAGE_T || test_read_u32(TEST_FIX_ESP - 4u) != A5) {
        fprintf(stderr, "FAIL stage_ground_height kind 0x37\n");
        return 0;
    }

    /* (4.9, 7.1) rounds to cell (2, 4), index 26. A 0xe tile on the special
       grid is base + 10000. */
    stage_setup(0u);
    test_write_u32(0x00e0d64cu, STAGE_CELLS);
    test_write_u16(STAGE_CELLS + 26u * 2u, 0xe123u);
    stage_call(fn, 0x037fu, STAGE_T, 4.9f, 7.1f);
    if (!test_regs_are(STAGE_T, STAGE_CELLS, 2u) ||
        !st0_is((double)STAGE_BASE + 10000.0) ||
        test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_ESI ||
        test_read_u32(TEST_FIX_ESP - 8u) != TEST_FIX_EDI ||
        test_read_u32(TEST_FIX_ESP + 4u) != STAGE_T) {
        fprintf(stderr, "FAIL stage_ground_height special tile\n");
        return 0;
    }

    /* Plain cell (another top nibble on the special grid), both precisions:
       the masked cell lands over the table argument. */
    for (unsigned c = 0u; c < 2u; ++c) {
        double want = x87_rnd(cws[c], 291.0 / 3.0);

        want = x87_rnd(cws[c], want + (double)STAGE_BASE);
        want = x87_rnd(cws[c], want + 1.0);
        stage_setup(0u);
        test_write_u32(0x00e0d64cu, STAGE_CELLS);
        test_write_u16(STAGE_CELLS + 26u * 2u, 0xd123u);
        stage_call(fn, cws[c], STAGE_T, 4.9f, 7.1f);
        if (!test_regs_are(STAGE_T, 0x123u, 2u) || !st0_is(want) ||
            test_read_u32(TEST_FIX_ESP + 4u) != 0x123u ||
            test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_ESI ||
            test_read_u32(TEST_FIX_ESP - 8u) != TEST_FIX_EDI ||
            test_read_u32(TEST_FIX_ESP - 12u) != A5 || mock_call_count != 0u) {
            fprintf(stderr, "FAIL stage_ground_height cell cw=0x%04x\n", cws[c]);
            return 0;
        }
    }

    /* NaN x passes the bounds; its index is the integer indefinite, which
       the u16 index scaling folds back to the z cell. */
    stage_setup(0u);
    test_write_u16(STAGE_CELLS + 4u * 2u, 0x0456u);
    stage_call(fn, 0x037fu, STAGE_T, NAN, 7.1f);
    if (!test_regs_are(STAGE_T, 0x456u, 0x80000000u) ||
        test_read_u32(TEST_FIX_ESP + 4u) != 0x456u ||
        !st0_is(x87_rnd(0x037fu, x87_rnd(0x037fu,
            x87_rnd(0x037fu, 1110.0 / 3.0) + (double)STAGE_BASE) + 1.0))) {
        fprintf(stderr, "FAIL stage_ground_height NaN x\n");
        return 0;
    }
    return 1;
}

/* The bilinear sample of the standard cells at (4.9, 7.1): cell (2, 3). */
static double stage_bilinear(uint16_t cw, double slots[4], float *fx_out,
    float *fz_out, float *rx_out, float *rz_out)
{
    const float x = 4.9f, z = 7.1f, inverse = 1.0f / 2.0f;
    const float fx = (x - (2.0f * 2.0f + 0.0f)) * inverse;
    const float fz = (z - (3.0f * 2.0f + 0.0f)) * inverse;
    const float rx = 1.0f - fx, rz = 1.0f - fz;
    const double h00 = 100.0, h01 = 200.0, h11 = 300.0, h10 = 400.0;
    double s3;
    double s4;

    s3 = x87_rnd(cw, x87_rnd(cw, h11 * (double)fz) * (double)fx);
    s4 = x87_rnd(cw, x87_rnd(cw, h10 * (double)rz) * (double)fx);
    s3 = x87_rnd(cw, s3 + s4);
    s4 = x87_rnd(cw, x87_rnd(cw, (double)fz * (double)rx) * h01);
    s3 = x87_rnd(cw, s3 + s4);
    s4 = x87_rnd(cw, x87_rnd(cw, (double)rz * (double)rx) * h00);
    s3 = x87_rnd(cw, s3 + s4);
    s3 = x87_rnd(cw, s3 / 3.0);
    s3 = x87_rnd(cw, s3 + (double)STAGE_BASE);
    s3 = x87_rnd(cw, s3 + 1.0);
    slots[0] = s3;  /* st(0) */
    slots[1] = h01; /* popped */
    slots[2] = s3;
    slots[3] = s4;
    *fx_out = fx;
    *fz_out = fz;
    *rx_out = rx;
    *rz_out = rz;
    return s3;
}

static void stage_fill_cells(void)
{
    test_write_u16(STAGE_CELLS + 25u * 2u, 0x1064u);
    test_write_u16(STAGE_CELLS + 26u * 2u, 0x20c8u);
    test_write_u16(STAGE_CELLS + 37u * 2u, 0x312cu);
    test_write_u16(STAGE_CELLS + 36u * 2u, 0x4190u);
}

static bool stage_bilinear_state(uint16_t cw, uint32_t table)
{
    double slots[4];
    float fx, fz, rx, rz;
    const double want = stage_bilinear(cw, slots, &fx, &fz, &rx, &rz);
    /* Plain bilinear of the masked heights, as a sanity bound. */
    const double plain = (100.0 * (1.0 - 0.45) * (1.0 - 0.55) + 200.0 * 0.55 * (1.0 - 0.45) +
        400.0 * (1.0 - 0.55) * 0.45 + 300.0 * 0.55 * 0.45) / 3.0 + 0.1 + 1.0;

    return test_regs_are(table, 400u, 11u) && recomp_runtime.fpu_top == 7u &&
        test_same_f64_bits(recomp_runtime.fpu_stack[7], want) &&
        test_same_f64_bits(recomp_runtime.fpu_stack[6], slots[1]) &&
        test_same_f64_bits(recomp_runtime.fpu_stack[5], slots[2]) &&
        test_same_f64_bits(recomp_runtime.fpu_stack[4], slots[3]) &&
        fabs(want - plain) < 1e-3 &&
        test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 4u), fx) &&
        test_read_u32(TEST_FIX_ESP - 4u) == 400u &&
        test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 8u), rx) &&
        test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x0cu), rz) &&
        test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x10u), fz) &&
        test_read_u32(TEST_FIX_ESP - 0x14u) == TEST_FIX_ESI &&
        test_read_u32(TEST_FIX_ESP - 0x18u) == TEST_FIX_EDI &&
        test_read_u32(TEST_FIX_ESP - 0x1cu) == TEST_FIX_EBX;
}

static int test_stage_floor_height_at(void)
{
    RecompFunction fn = pose_fn(0x00146e90u);
    static const uint16_t cws[] = {0x037fu, 0x007fu};

    if (fn == NULL || !stage_edge_cases(fn, "stage_floor_height_at", 0x10u, 0x00146ec4u)) {
        return 0;
    }

    for (unsigned c = 0u; c < 2u; ++c) {
        stage_setup(0u);
        stage_fill_cells();
        stage_call(fn, cws[c], STAGE_T, 4.9f, 7.1f);
        if (!stage_bilinear_state(cws[c], STAGE_T) || mock_call_count != 0u ||
            test_read_u32(TEST_FIX_ESP - 0x20u) != A5) {
            fprintf(stderr, "FAIL stage_floor_height_at bilinear cw=0x%04x\n", cws[c]);
            return 0;
        }
    }

    /* A 0xe tile on the special grid: base + 10000, EDX = 0xe000. */
    stage_setup(0u);
    stage_fill_cells();
    test_write_u16(STAGE_CELLS + 25u * 2u, 0xe064u);
    test_write_u32(0x00e0d64cu, STAGE_CELLS);
    stage_call(fn, 0x037fu, STAGE_T, 4.9f, 7.1f);
    if (!test_regs_are(STAGE_T, STAGE_CELLS, 0xe000u) ||
        !st0_is((double)STAGE_BASE + 10000.0) ||
        test_read_u32(TEST_FIX_ESP - 0x14u) != TEST_FIX_ESI ||
        test_read_u32(TEST_FIX_ESP - 0x18u) != TEST_FIX_EDI ||
        test_read_u32(TEST_FIX_ESP - 0x1cu) != A5 || test_read_u32(TEST_FIX_ESP + 4u) != STAGE_T) {
        fprintf(stderr, "FAIL stage_floor_height_at special tile\n");
        return 0;
    }

    /* Kind 0x37, 0x146bf0 hits: its height from E - 8 and its EAX. */
    {
        const uint32_t xb = test_f32_bits(4.9f), zb = test_f32_bits(7.1f);

        stage_setup(0x37u);
        mock_stage_hit = 0x77u;
        stage_call(fn, 0x037fu, STAGE_T, 4.9f, 7.1f);
        if (!test_regs_are(0x77u, xb, TEST_FIX_ESP - 8u) || !st0_is(3.25) ||
            mock_call_count != 1u || mock_calls[0] != 0x00146bf0u ||
            mock_stage[0].sp != TEST_FIX_ESP - 0x24u || mock_stage[0].eax != STAGE_T ||
            mock_stage[0].ecx != xb || mock_stage[0].edx != TEST_FIX_ESP - 8u ||
            test_read_u32(TEST_FIX_ESP - 0x24u) != 0x00146f36u ||
            test_read_u32(TEST_FIX_ESP - 0x20u) != TEST_FIX_ESP - 8u ||
            test_read_u32(TEST_FIX_ESP - 0x1cu) != STAGE_T ||
            test_read_u32(TEST_FIX_ESP - 0x18u) != xb ||
            test_read_u32(TEST_FIX_ESP - 0x14u) != zb ||
            test_read_f32(TEST_FIX_ESP - 8u) != 3.25f) {
            fprintf(stderr, "FAIL stage_floor_height_at kind 0x37 hit\n");
            return 0;
        }
    }

    /* Kind 0x37 miss: 0x1466d0 rewrites the arguments to another table and
       a z past that table's max, which is sampled without a bounds check. */
    for (unsigned c = 0u; c < 2u; ++c) {
        stage_setup(0x37u);
        stage_fill_cells();
        stage_grid(STAGE_T2, STAGE_CELLS, 5.0f);
        mock_stage_hit = 0u;
        mock_stage_table = STAGE_T2;
        mock_stage_x = 4.9f;
        mock_stage_z = 7.1f;
        stage_call(fn, cws[c], STAGE_T, 1.0f, 1.0f);
        if (!stage_bilinear_state(cws[c], STAGE_T2) ||
            mock_call_count != 2u || mock_calls[0] != 0x00146bf0u ||
            mock_calls[1] != 0x001466d0u ||
            mock_stage[1].sp != TEST_FIX_ESP - 0x20u ||
            mock_stage[1].eax != TEST_FIX_ESP + 0x0cu || mock_stage[1].ecx != TEST_FIX_ESP + 8u ||
            mock_stage[1].edx != TEST_FIX_ESP + 4u ||
            test_read_u32(TEST_FIX_ESP - 0x20u) != 0x00146f59u ||
            test_read_u32(TEST_FIX_ESP - 0x24u) != 0x00146f36u ||
            test_read_f32(TEST_FIX_ESP + 8u) != 4.9f || test_read_f32(TEST_FIX_ESP + 12u) != 7.1f) {
            fprintf(stderr, "FAIL stage_floor_height_at kind 0x37 miss cw=0x%04x\n", cws[c]);
            return 0;
        }
    }
    return 1;
}

/* One logged matrix call: address, ESP, ECX (checked unless `ecx` is ~0) and
   the first `count` stack words from the return address up. */
static bool matrix_call_is(unsigned i, uint32_t address, uint32_t sp,
    uint32_t ecx, const uint32_t *stack, unsigned count)
{
    if (i >= mock_matrix_count || mock_matrix[i].address != address ||
        mock_matrix[i].sp != sp || (ecx != ~0u && mock_matrix[i].ecx != ecx))
        goto fail;
    for (unsigned k = 0u; k < count; ++k)
        if (mock_matrix[i].stack[k] != stack[k]) goto fail;
    return true;
fail:
    fprintf(stderr, "FAIL matrix call %u: want 0x%08x sp 0x%08x ecx 0x%08x\n",
        i, address, sp, ecx);
    return false;
}

/* The seven logged callees of one 0x4b8a0 run whose return address sits at
   `sp`, starting with its matrix load at log entry `i`. Pushed ESI/EDI are the caller's. */
static bool limb_axis_calls_are(unsigned i, uint32_t sp, uint32_t fighter,
    uint32_t bone, uint32_t slot, const uint32_t angle[3], uint32_t esi,
    uint32_t edi)
{
    const uint32_t forward = 0x0084a0c0u + ((slot - 0x80u) << 6);
    const uint32_t inverse = 0x00849e40u + ((slot - 0x80u) << 6);
    const uint32_t load[] = {0x0004b8c7u, edi, esi};
    const uint32_t rx[] = {0x0004b8d3u, 0u - angle[0]};
    const uint32_t ry[] = {0x0004b8dfu, 0u - angle[1], 0u - angle[0]};
    const uint32_t rz[] = {0x0004b8ebu, 0u - angle[2], 0u - angle[1], 0u - angle[0]};
    const uint32_t store[] = {0x0004b8feu};
    const uint32_t invert[] = {0x0004b905u};

    return matrix_call_is(i, 0x00283ea0u, sp - 12u,
               ((((fighter << 5) + bone) << 6) + 0x00875c20u), load, 3u) &&
        matrix_call_is(i + 1u, 0x002852c0u, sp - 16u, ~0u, rx, 2u) &&
        matrix_call_is(i + 2u, 0x002853e0u, sp - 20u, ~0u, ry, 3u) &&
        matrix_call_is(i + 3u, 0x00285500u, sp - 24u, ~0u, rz, 4u) &&
        matrix_call_is(i + 4u, 0x00283ed0u, sp - 12u, forward, store, 1u) &&
        matrix_call_is(i + 5u, 0x00284e10u, sp - 12u, forward, invert, 1u) &&
        /* Tail jump: the store returns straight to 0x4b8a0's caller. */
        matrix_call_is(i + 6u, 0x00283ed0u, sp, inverse, NULL, 0u);
}

static int test_limb_axis_matrix_build(void)
{
    RecompFunction fn = pose_fn(0x0004b8a0u);
    const uint32_t angle[3] = {0x1000u, 0xffffc000u, 0x8000u};

    if (fn == NULL) return 0;
    test_reset_regs(0x037fu);
    mock_matrix_count = 0u;
    test_write_u32(TEST_FIX_ESP, 0x00123456u);
    test_write_u32(TEST_FIX_ESP + 4u, 1u);
    test_write_u32(TEST_FIX_ESP + 8u, 5u);
    test_write_u32(TEST_FIX_ESP + 12u, 0x86u);
    test_write_u32(TEST_FIX_ESP + 16u, angle[0]);
    test_write_u32(TEST_FIX_ESP + 20u, angle[1]);
    test_write_u32(TEST_FIX_ESP + 24u, angle[2]);
    fn();
    if (mock_matrix_count != 7u ||
        !limb_axis_calls_are(0u, TEST_FIX_ESP, 1u, 5u, 0x86u, angle,
            TEST_FIX_ESI, TEST_FIX_EDI) ||
        mock_matrix[6].stack[0] != 0x00123456u ||
        !test_regs_are(0u - angle[0], 0x00849e40u + (6u << 6), 0u - angle[2])) {
        fprintf(stderr, "FAIL limb_axis_matrix_build (%u calls)\n", mock_matrix_count);
        return 0;
    }
    return 1;
}

static int test_fighter_limb_axis_matrices_build(void)
{
    RecompFunction fn = pose_fn(0x0004b920u);
    static const uint32_t axes[8][6] = {
        {0x08u, 0x84u, 0x0000u, 0xffffc000u, 0x0000u, 0x0004b943u},
        {0x04u, 0x85u, 0x0000u, 0x00004000u, 0x0000u, 0x0004b959u},
        {0x06u, 0x82u, 0xffffc000u, 0x0000u, 0xffffc000u, 0x0004b972u},
        {0x07u, 0x83u, 0xffffc000u, 0x8000u, 0x00004000u, 0x0004b991u},
        {0x0eu, 0x88u, 0x0000u, 0x00004000u, 0x0000u, 0x0004b9a7u},
        {0x0au, 0x89u, 0x0000u, 0xffffc000u, 0x0000u, 0x0004b9bdu},
        {0x0cu, 0x86u, 0xffffc000u, 0x0000u, 0x00004000u, 0x0004b9d9u},
        {0x0du, 0x87u, 0xffffc000u, 0x8000u, 0xffffc000u, 0x0004b9f5u},
    };
    const uint32_t push[] = {0x0004b928u, TEST_FIX_ESI};
    const uint32_t pop[] = {0x00123456u};
    const uint32_t frame = TEST_FIX_ESP - 4u; /* below the saved ESI */

    if (fn == NULL) return 0;
    test_reset_regs(0x037fu);
    mock_matrix_count = 0u;
    test_write_u32(TEST_FIX_ESP, 0x00123456u);
    test_write_u32(TEST_FIX_ESP + 4u, 0x0102u); /* fighter is read as a byte */
    fn();
    if (mock_matrix_count != 66u ||
        !matrix_call_is(0u, 0x002840d0u, TEST_FIX_ESP - 8u, 0u, push, 2u))
        goto fail;
    for (unsigned i = 0u; i < 8u; ++i) {
        /* Arguments are cleaned after calls 2, 5 and 7, so each batch
           lands 0x18 lower per call. */
        const uint32_t sp = frame - 0x18u * (i % 3u + 1u) - 4u;
        const uint32_t call[] = {axes[i][5], 2u, axes[i][0], axes[i][1],
            axes[i][2], axes[i][3], axes[i][4]};

        if (!matrix_call_is(1u + 8u * i, 0x0004b8a0u, sp, ~0u, call, 7u) ||
            !limb_axis_calls_are(2u + 8u * i, sp, 2u, axes[i][0], axes[i][1],
                &axes[i][2], 2u, TEST_FIX_EDI) ||
            mock_matrix[8u * i + 8u].stack[0] != axes[i][5])
            goto fail;
    }
    if (!matrix_call_is(65u, 0x00284140u, TEST_FIX_ESP, 1u, pop, 1u) ||
        !test_regs_are(0x4000u, 1u, 0x4000u))
        goto fail;
    return 1;
fail:
    fprintf(stderr, "FAIL fighter_limb_axis_matrices_build (%u calls)\n", mock_matrix_count);
    return 0;
}

static int run_suite(void)
{
    return test_approach_with_deadzone() &&
        test_pose_box_push_out() &&
        test_pose_rounded_box_push_out() &&
        test_pose_box_clamp() &&
        test_pose_tapered_capsule_push_out() &&
        test_pose_circle_constraints() &&
        test_pose_sphere_push_out() &&
        test_pose_ellipsoid_push_out() &&
        test_pose_constraints_dispatch() &&
        test_stage_ground_height() &&
        test_stage_floor_height_at() &&
        test_limb_axis_matrix_build() &&
        test_fighter_limb_axis_matrices_build();
}

int main(void)
{
    return test_run_ram_modes(run_suite, "game_pose_stage_test");
}
