/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for the cloth segment collision bodies in game_cloth_collide.c:
   the segment handlers 0x4d290, 0x4d4e0, 0x4d6d0, 0x4d920 and the strand
   dispatcher 0x4ce80 cloth_segment_collide.

   Guest calls go through recomp_dispatch_indirect_site, which logs every call
   (target, ESP, return address, registers and stack arguments). Unbound
   callees are mocked; bound matrix, math and shape callees run for real. */
#include "game_decomp_test_harness.h"

void recomp_dispatch_indirect_site(
    uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t sp = r->esp;
    TestCall *const c = test_log_call(address);
    (void)saved_esp;
    (void)member;
    (void)line;

    if ((address & 0xfffffe00u) != 0x00770000u) {
        RecompFunction fn = test_lookup_decomp(address);
        if (fn == NULL) {
            fprintf(stderr, "unexpected guest call 0x%08x\n", address);
            abort();
        }
        fn();
        return;
    }
    /* Shape handler mocks: record both points as the handler sees them. */
    if (c != NULL) {
        for (unsigned k = 0u; k < 3u; ++k) {
            c->pa[k] = test_read_f32(c->arg[0] + 4u * k);
            c->pb[k] = test_read_f32(c->arg[1] + 4u * k);
        }
    }
    r->esp = sp + 4u;
}

/* ------------------------------------------------------------------ */
/* Segment handlers 0x4d290, 0x4d4e0, 0x4d6d0, 0x4d920                 */
/* ------------------------------------------------------------------ */

#define SHAPE (TEST_SIM_DATA + 0x100u)
#define PA (TEST_SIM_DATA + 0x200u)
#define PB (TEST_SIM_DATA + 0x210u)

typedef struct SegCase {
    float shape[6];
    float a[3], b[3];
    int alias;          /* b is the same pointer as a */
    int degenerate;     /* returns before the square root */
    float p[3];         /* expected closest offset (scaled for the ellipsoid) */
    float radius;       /* tapered: the interpolated radius */
    uint8_t ah;         /* AH at the square root call */
    uint32_t axis;      /* capsule: axis index left in EDX */
} SegCase;

static void seg_run(const SegCase *c, uint32_t address)
{
    test_sim_enter();
    for (unsigned i = 0u; i < 6u; ++i) test_write_f32(SHAPE + 4u * i, c->shape[i]);
    test_write_vec4(PA, c->a[0], c->a[1], c->a[2], 5.0f);
    test_write_vec4(PB, c->b[0], c->b[1], c->b[2], 6.0f);
    test_sim_run(address, TEST_SIM_STACK, (const uint32_t[]){ PA, c->alias ? PA : PB, SHAPE }, 3u);
}

/* f32 at TEST_SIM_STACK + off, compared any-NaN. */
static bool spill_is(int32_t off, float v)
{
    return test_same_f32_any_nan(test_read_f32(TEST_SIM_STACK + (uint32_t)off), v);
}

/* Expected moved points: p * k added to both, k = (radius - dist) / dist,
   1 for a zero distance. scale[] multiplies p * k per axis (ellipsoid). */
static int seg_expect(const SegCase *c, float dist, float radius, const float scale[3],
    uint32_t result)
{
    const int hit = radius > dist;
    float a[3], b[3];

    memcpy(a, c->a, sizeof a);
    memcpy(b, c->alias ? c->a : c->b, sizeof b);
    if (hit) {
        const float k = dist == 0.0f ? 1.0f : (radius - dist) / dist;
        for (unsigned i = 0u; i < 3u; ++i) {
            const float d = scale != NULL ? (c->p[i] * k) * scale[i] : c->p[i] * k;
            if (c->alias) {
                a[i] = a[i] + d;
                a[i] = a[i] + d;
            } else {
                a[i] = a[i] + d;
                b[i] = b[i] + d;
            }
        }
    }
    TEST_CHECK(result == (uint32_t)hit, "result %u want %d", result, hit);
    TEST_CHECK(test_vec3_any_nan_is(PA, a[0], a[1], a[2]), "a (%g %g %g) want (%g %g %g)",
        test_read_f32(PA), test_read_f32(PA + 4u), test_read_f32(PA + 8u), a[0], a[1], a[2]);
    if (!c->alias) {
        TEST_CHECK(test_vec3_any_nan_is(PB, b[0], b[1], b[2]), "b (%g %g %g) want (%g %g %g)",
            test_read_f32(PB), test_read_f32(PB + 4u), test_read_f32(PB + 8u),
            b[0], b[1], b[2]);
    }
    TEST_CHECK(test_read_f32(PA + 12u) == 5.0f && test_read_f32(PB + 12u) == 6.0f,
        "w lanes touched");
    return 1;
}

static int test_capsule(void)
{
    const float r1 = test_ref_fast_sqrt(1.0f);
    const float nan = NAN;
    const SegCase cases[] = {
        /* axis z, through x = 0.5: t = 0.5 */
        { { 2, 0, 0, 1, -1, 1 }, { 0.5f, -1, 0 }, { 0.5f, 1, 0 }, 0, 0,
            { 0.5f, 0, 0 }, 0, 0x02, 2 },
        /* t < 0 clamps to a, t > 1 clamps to b */
        { { 2, 0, 0, 2, -1, 1 }, { 0.5f, 1, 0 }, { 0.5f, 3, 0 }, 0, 0,
            { 0.5f, 1, 0 }, 0, 0x02, 2 },
        { { 2, 0, 0, 2, -1, 1 }, { 0.5f, -3, 0 }, { 0.5f, -1, 0 }, 0, 0,
            { 0.5f, -1, 0 }, 0, 0x02, 2 },
        /* above max and below min: the axial excess joins the offset */
        { { 2, 0, 0, 1, -1, 1 }, { 0.5f, -1, 1.5f }, { 0.5f, 1, 1.5f }, 0, 0,
            { 0.5f, 0, 0.5f }, 0, 0x02, 2 },
        { { 2, 0, 0, 1, -1, 1 }, { 0.5f, -1, -1.25f }, { 0.5f, 1, -1.25f }, 0, 0,
            { 0.5f, 0, -0.25f }, 0, 0x02, 2 },
        /* far outside: no push */
        { { 2, 0, 0, 1, -1, 1 }, { 0.5f, -1, 3 }, { 0.5f, 1, 3 }, 0, 0,
            { 0.5f, 0, 2 }, 0, 0x02, 2 },
        /* exact zero distance: scale 1.0, moved by zero, still reports 1 */
        { { 2, 0, 0, 1, -1, 1 }, { 0, -1, 0 }, { 0, 1, 0 }, 0, 0, { 0, 0, 0 }, 0, 0x02, 2 },
        /* dist == radius: no push */
        { { 2, 0, 0, r1, -1, 1 }, { 1, -1, 0 }, { 1, 1, 0 }, 0, 0, { 1, 0, 0 }, 0, 0x02, 2 },
        /* a == b (closed chain of one) and a zero direction */
        { { 2, 0, 0, 1, -1, 1 }, { 0.5f, 0.5f, 0 }, { 0.5f, 0.5f, 0 }, 1, 1,
            { 0, 0, 0 }, 0, 0, 2 },
        { { 2, 0, 0, 1, -1, 1 }, { 0.5f, 0.5f, 0 }, { 0.5f, 0.5f, 9 }, 0, 1,
            { 0, 0, 0 }, 0, 0, 2 },
        /* NaN component: unordered compare, no push; a NaN axial value is
           neither above nor below the span, so its excess is 0 */
        { { 2, 0, 0, 1, -1, 1 }, { nan, -1, 0 }, { 0.5f, 1, 0 }, 0, 0,
            { nan, nan, 0 }, 0, 0x47, 2 },
        /* axis 0 (x): perpendicular z (centre shape[1]) and y (shape[2]) */
        { { 0, 0.25f, 0, 1, -1, 1 }, { 0, -1, 0.75f }, { 0, 1, 0.75f }, 0, 0,
            { 0, 0, 0.5f }, 0, 0x02, 0 },
        /* axis 1 (y): perpendicular x (shape[1]) and z (shape[2]) */
        { { 1, 0, 0.25f, 1, -1, 1 }, { 0.5f, 0, -1 }, { 0.5f, 0, 1 }, 0, 0,
            { 0.5f, 0, 0 }, 0, 0x02, 1 },
        /* axis -1 and NaN select z */
        { { -1, 0, 0, 1, -1, 1 }, { 0.5f, -1, 0 }, { 0.5f, 1, 0 }, 0, 0,
            { 0.5f, 0, 0 }, 0, 0x02, 2 },
        { { nan, 0, 0, 1, -1, 1 }, { 0.5f, -1, 0 }, { 0.5f, 1, 0 }, 0, 0,
            { 0.5f, 0, 0 }, 0, 0x02, 2 },
    };
    static const uint32_t eax_low[] = { 0x00000001u, 0x00000001u, 0x00000001u, 0x00000001u,
        0x00000001u, 0x00000001u, 0x00000001u, 0x00000001u, 0u, 0u, 0x00000001u,
        0x00000000u, 0x00000000u, 0xfffffffeu, 0x7fffffffu };

    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const SegCase *c = &cases[i];
        const uint32_t axis = c->axis;
        const uint32_t edi = axis == 1u ? 0u : (axis == 0u ? 2u : 0u);
        const uint32_t ebx = axis == 1u ? 2u : 1u;

        seg_run(c, 0x0004d290u);
        TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "case %u callee-saved", i);
        TEST_CHECK(recomp_runtime.registers.ecx == SHAPE, "case %u ecx", i);
        TEST_CHECK(recomp_runtime.registers.edx == axis, "case %u edx=%u", i,
            recomp_runtime.registers.edx);
        TEST_CHECK(test_read_u32(TEST_SIM_STACK - 0x0cu) == axis, "case %u axis slot", i);
        TEST_CHECK(test_read_u32(TEST_SIM_STACK - 0x10u) == TEST_SIM_EBX &&
            test_read_u32(TEST_SIM_STACK - 0x14u) == TEST_SIM_EBP &&
            test_read_u32(TEST_SIM_STACK - 0x18u) == TEST_SIM_ESI &&
            test_read_u32(TEST_SIM_STACK - 0x1cu) == TEST_SIM_EDI, "case %u saves", i);
        if (c->degenerate) {
            TEST_CHECK(test_ncalls == 0u, "case %u sqrt called", i);
            TEST_CHECK(recomp_runtime.registers.eax == 0u, "case %u eax", i);
            TEST_CHECK(test_vec3_any_nan_is(PA, c->a[0], c->a[1], c->a[2]), "case %u a moved", i);
            TEST_CHECK(c->alias || test_vec3_any_nan_is(PB, c->b[0], c->b[1], c->b[2]),
                "case %u b moved", i);
            continue;
        }
        {
            const float sum = (c->p[axis] * c->p[axis] + c->p[ebx] * c->p[ebx]) +
                c->p[edi] * c->p[edi];
            const float dist = test_ref_fast_sqrt(sum);
            const TestCall *s = test_nth_call(0x00282ef0u, 0u);

            TEST_CHECK(test_ncalls == 1u && s != NULL, "case %u calls %u", i, test_ncalls);
            TEST_CHECK(s->esp == TEST_SIM_STACK - 0x24u && s->ret == 0x0004d404u,
                "case %u sqrt frame", i);
            TEST_CHECK(test_same_f32_any_nan(test_read_f32(s->esp + 4u), dist) || isnan(sum),
                "case %u sqrt arg slot", i);
            TEST_CHECK(s->eax == test_with_ah(eax_low[i], c->ah),
                "case %u sqrt eax 0x%08x", i, s->eax);
            TEST_CHECK(spill_is(-8, c->p[edi]) && spill_is(-4, c->p[ebx]) &&
                spill_is(4, c->p[axis]) && spill_is(8, dist),
                "case %u spills %g %g %g %g", i, test_read_f32(TEST_SIM_STACK - 8u),
                test_read_f32(TEST_SIM_STACK - 4u), test_read_f32(TEST_SIM_STACK + 4u),
                test_read_f32(TEST_SIM_STACK + 8u));
            if (!seg_expect(c, dist, c->shape[3], NULL, recomp_runtime.registers.eax)) {
                fprintf(stderr, "  capsule case %u\n", i);
                return 0;
            }
        }
    }
    return 1;
}

static int test_sphere(void)
{
    const float rq = test_ref_fast_sqrt(0.25f);
    const float nan = NAN;
    const SegCase cases[] = {
        { { 0, 0, 0, 1 }, { -1, 0, 0.5f }, { 1, 0, 0.5f }, 0, 0, { 0, 0, 0.5f }, 0, 0x02, 0 },
        { { 10, 20, 30, 1 }, { 9, 20, 30.5f }, { 11, 20, 30.5f }, 0, 0,
            { 0, 0, 0.5f }, 0, 0x02, 0 },
        { { 0, 0, 0, 2 }, { 1, 0, 0.5f }, { 3, 0, 0.5f }, 0, 0, { 1, 0, 0.5f }, 0, 0x02, 0 },
        { { 0, 0, 0, 2 }, { -3, 0, 0.5f }, { -1, 0, 0.5f }, 0, 0,
            { -1, 0, 0.5f }, 0, 0x02, 0 },
        { { 0, 0, 0, 1 }, { -1, 0, 0 }, { 1, 0, 0 }, 0, 0, { 0, 0, 0 }, 0, 0x02, 0 },
        { { 0, 0, 0, rq }, { -1, 0, 0.5f }, { 1, 0, 0.5f }, 0, 0, { 0, 0, 0.5f }, 0, 0x02, 0 },
        /* a.y differs only: y is the second compare */
        { { 0, 0, 0, 1 }, { 0, -1, 0.5f }, { 0, 1, 0.5f }, 0, 0, { 0, 0, 0.5f }, 0, 0x02, 0 },
        { { 0, 0, 0, 1 }, { 0.25f, 0.5f, 0.75f }, { 0, 0, 0 }, 1, 1, { 0 }, 0, 0, 0 },
        { { 0, 0, 0, 1 }, { 0.25f, 0.5f, 0.75f }, { 0.25f, 0.5f, 0.75f }, 0, 1,
            { 0 }, 0, 0, 0 },
        { { 0, 0, 0, 1 }, { nan, 0, 0.5f }, { 1, 0, 0.5f }, 0, 0,
            { nan, nan, nan }, 0, 0x47, 0 },
    };

    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const SegCase *c = &cases[i];

        seg_run(c, 0x0004d4e0u);
        TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "case %u callee-saved", i);
        TEST_CHECK(recomp_runtime.registers.edx == TEST_SIM_EDX, "case %u edx", i);
        TEST_CHECK(test_read_u32(TEST_SIM_STACK - 8u) == TEST_SIM_EBX &&
            test_read_u32(TEST_SIM_STACK - 0x0cu) == TEST_SIM_EBP &&
            test_read_u32(TEST_SIM_STACK - 0x10u) == TEST_SIM_ESI &&
            test_read_u32(TEST_SIM_STACK - 0x14u) == TEST_SIM_EDI, "case %u saves", i);
        if (c->degenerate) {
            TEST_CHECK(test_ncalls == 0u && recomp_runtime.registers.eax == 0u,
                "case %u degenerate", i);
            /* The pushed ECX comes back; the a slot holds a.z - centre.z. */
            TEST_CHECK(recomp_runtime.registers.ecx == TEST_SIM_ECX &&
                test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_ECX, "case %u ecx", i);
            TEST_CHECK(spill_is(4, c->a[2] - c->shape[2]), "case %u a slot", i);
            TEST_CHECK(test_vec3_any_nan_is(PA, c->a[0], c->a[1], c->a[2]), "case %u a moved", i);
            continue;
        }
        {
            const float sum = (c->p[2] * c->p[2] + c->p[1] * c->p[1]) + c->p[0] * c->p[0];
            const float dist = test_ref_fast_sqrt(sum);
            const TestCall *s = test_nth_call(0x00282ef0u, 0u);

            TEST_CHECK(test_ncalls == 1u && s != NULL, "case %u calls", i);
            TEST_CHECK(s->esp == TEST_SIM_STACK - 0x1cu && s->ret == 0x0004d60au,
                "case %u sqrt frame", i);
            TEST_CHECK(s->eax == test_with_ah(TEST_SIM_EAX, c->ah), "case %u sqrt eax", i);
            /* ECX is reloaded from the pushed slot, which now holds p.z. */
            TEST_CHECK(recomp_runtime.registers.ecx == test_f32_bits(c->p[2]) ||
                (isnan(c->p[2]) && isnan(test_read_f32(TEST_SIM_STACK - 4u)) &&
                recomp_runtime.registers.ecx == test_read_u32(TEST_SIM_STACK - 4u)),
                "case %u ecx 0x%08x", i, recomp_runtime.registers.ecx);
            TEST_CHECK(spill_is(0x0c, c->p[0]) && spill_is(8, c->p[1]) && spill_is(4, dist),
                "case %u spills", i);
            if (!seg_expect(c, dist, c->shape[3], NULL, recomp_runtime.registers.eax)) {
                fprintf(stderr, "  sphere case %u\n", i);
                return 0;
            }
        }
    }
    return 1;
}

static int test_ellipsoid(void)
{
    const float nan = NAN;
    const SegCase cases[] = {
        /* centre (1, 2, 3), radii (2, 1, 4): scaled points (-1,0,.5)-(1,0,.5) */
        { { 1, 2, 3, 2, 1, 4 }, { -1, 2, 5 }, { 3, 2, 5 }, 0, 0, { 0, 0, 0.5f }, 0, 0x02, 0 },
        /* t < 0: closest is a, both x and z move */
        { { 1, 2, 3, 2, 1, 4 }, { 2, 2, 4 }, { 4, 2, 4 }, 0, 0,
            { 0.5f, 0, 0.25f }, 0, 0x02, 0 },
        /* outside the unit sphere */
        { { 1, 2, 3, 2, 1, 4 }, { -1, 2, 11 }, { 3, 2, 11 }, 0, 0, { 0, 0, 2 }, 0, 0x02, 0 },
        /* zero distance through the centre */
        { { 1, 2, 3, 2, 1, 4 }, { -1, 2, 3 }, { 3, 2, 3 }, 0, 0, { 0, 0, 0 }, 0, 0x02, 0 },
        { { 1, 2, 3, 2, 1, 4 }, { 1, 2, 3.5f }, { 0 }, 1, 1, { 0 }, 0, 0, 0 },
        { { 1, 2, 3, 2, 1, 4 }, { 1, nan, 3 }, { 1, 2, 3 }, 0, 0,
            { nan, nan, nan }, 0, 0x47, 0 },
    };

    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const SegCase *c = &cases[i];
        const float scale[3] = { c->shape[3], c->shape[4], c->shape[5] };

        seg_run(c, 0x0004d6d0u);
        TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "case %u callee-saved", i);
        TEST_CHECK(recomp_runtime.registers.ecx == TEST_SIM_ECX &&
            recomp_runtime.registers.edx == TEST_SIM_EDX, "case %u ecx/edx", i);
        TEST_CHECK(test_read_u32(TEST_SIM_STACK - 0x14u) == TEST_SIM_EBX &&
            test_read_u32(TEST_SIM_STACK - 0x18u) == TEST_SIM_ESI &&
            test_read_u32(TEST_SIM_STACK - 0x1cu) == TEST_SIM_EDI, "case %u saves", i);
        TEST_CHECK(test_read_f32(TEST_SIM_STACK - 0x10u) == c->shape[3] &&
            test_read_f32(TEST_SIM_STACK - 0x0cu) == c->shape[4] &&
            test_read_f32(TEST_SIM_STACK - 4u) == c->shape[5], "case %u radii spills", i);
        if (c->degenerate) {
            TEST_CHECK(test_ncalls == 0u && recomp_runtime.registers.eax == 0u,
                "case %u degenerate", i);
            TEST_CHECK(test_vec3_any_nan_is(PA, c->a[0], c->a[1], c->a[2]), "case %u moved", i);
            continue;
        }
        {
            const float sum = (c->p[2] * c->p[2] + c->p[1] * c->p[1]) + c->p[0] * c->p[0];
            const float dist = test_ref_fast_sqrt(sum);
            const TestCall *s = test_nth_call(0x00282ef0u, 0u);

            TEST_CHECK(test_ncalls == 1u && s != NULL, "case %u calls", i);
            TEST_CHECK(s->esp == TEST_SIM_STACK - 0x24u && s->ret == 0x0004d84eu,
                "case %u sqrt frame", i);
            TEST_CHECK(((s->eax >> 8) & 0xffu) == c->ah &&
                (s->eax & 0xffff00ffu) == (SHAPE & 0xffff00ffu),
                "case %u sqrt eax 0x%08x", i, s->eax);
            TEST_CHECK(spill_is(4, c->p[0]) && spill_is(8, c->p[1]) &&
                spill_is(-8, c->p[2]) && spill_is(0x0c, dist), "case %u spills", i);
            if (!seg_expect(c, dist, 1.0f, scale, recomp_runtime.registers.eax)) {
                fprintf(stderr, "  ellipsoid case %u\n", i);
                return 0;
            }
        }
    }
    return 1;
}

static int test_tapered_capsule(void)
{
    const float nan = NAN;
    const float r_top = test_ref_fast_sqrt(1.0625f);
    /* centre (0, 0), radius 1 at z = 0 to 2 at z = 2. */
    const SegCase cases[] = {
        { { 0, 0, 1, 2, 0, 2 }, { -1, 0.25f, 1 }, { 1, 0.25f, 1 }, 0, 0,
            { 0, 0.25f, 0 }, 1.5f, 0x02, 0 },
        { { 0, 0, 1, 2, 0, 2 }, { -1, 0.25f, 3 }, { 1, 0.25f, 3 }, 0, 0,
            { 0, 0.25f, 1 }, 2.0f, 0x02, 0 },
        { { 0, 0, 1, 2, 0, 2 }, { -1, 0.25f, -0.5f }, { 1, 0.25f, -0.5f }, 0, 0,
            { 0, 0.25f, -0.5f }, 1.0f, 0x02, 0 },
        { { 0, 0, 1, 2, 0, 2 }, { -1, 0, 1 }, { 1, 0, 1 }, 0, 0, { 0, 0, 0 }, 1.5f, 0x02, 0 },
        /* dist == top radius */
        { { 0, 0, 1, r_top, 0, 2 }, { -1, 0.25f, 3 }, { 1, 0.25f, 3 }, 0, 0,
            { 0, 0.25f, 1 }, r_top, 0x02, 0 },
        /* t clamps: closest is b, then a */
        { { 0, 0, 1, 2, 0, 2 }, { -3, 0.25f, 1 }, { -1, 0.25f, 1 }, 0, 0,
            { -1, 0.25f, 0 }, 1.5f, 0x02, 0 },
        { { 0, 0, 1, 2, 0, 2 }, { 1, 0.25f, 1 }, { 3, 0.25f, 1 }, 0, 0,
            { 1, 0.25f, 0 }, 1.5f, 0x02, 0 },
        { { 0, 0, 1, 2, 0, 2 }, { 0.5f, 0.5f, 1 }, { 0 }, 1, 1, { 0 }, 0, 0, 0 },
        { { 0, 0, 1, 2, 0, 2 }, { 0.5f, 0.5f, 1 }, { 0.5f, 0.5f, 7 }, 0, 1, { 0 }, 0, 0, 0 },
        { { 0, 0, 1, 2, 0, 2 }, { nan, 0.25f, 1 }, { 1, 0.25f, 1 }, 0, 0,
            { nan, nan, 0 }, nan, 0x47, 0 },
    };

    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const SegCase *c = &cases[i];

        seg_run(c, 0x0004d920u);
        TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "case %u callee-saved", i);
        TEST_CHECK(recomp_runtime.registers.ecx == SHAPE &&
            recomp_runtime.registers.edx == TEST_SIM_EDX, "case %u ecx/edx", i);
        TEST_CHECK(test_read_u32(TEST_SIM_STACK - 0x0cu) == TEST_SIM_EBX &&
            test_read_u32(TEST_SIM_STACK - 0x10u) == TEST_SIM_ESI &&
            test_read_u32(TEST_SIM_STACK - 0x14u) == TEST_SIM_EDI, "case %u saves", i);
        if (c->degenerate) {
            TEST_CHECK(test_ncalls == 0u && recomp_runtime.registers.eax == 0u,
                "case %u degenerate", i);
            TEST_CHECK(test_vec3_any_nan_is(PA, c->a[0], c->a[1], c->a[2]), "case %u moved", i);
            continue;
        }
        {
            const float sum = (c->p[2] * c->p[2] + c->p[1] * c->p[1]) + c->p[0] * c->p[0];
            const float dist = test_ref_fast_sqrt(sum);
            const TestCall *s = test_nth_call(0x00282ef0u, 0u);

            TEST_CHECK(test_ncalls == 1u && s != NULL, "case %u calls", i);
            TEST_CHECK(s->esp == TEST_SIM_STACK - 0x1cu && s->ret == 0x0004da89u,
                "case %u sqrt frame", i);
            TEST_CHECK(s->eax == test_with_ah(TEST_SIM_EAX, c->ah), "case %u sqrt eax", i);
            TEST_CHECK(spill_is(-8, c->p[0]) && spill_is(-4, c->p[1]) &&
                spill_is(0x0c, c->p[2]) && spill_is(4, c->radius) && spill_is(8, dist),
                "case %u spills %g %g %g %g %g", i, test_read_f32(TEST_SIM_STACK - 8u),
                test_read_f32(TEST_SIM_STACK - 4u), test_read_f32(TEST_SIM_STACK + 0x0cu),
                test_read_f32(TEST_SIM_STACK + 4u),
                test_read_f32(TEST_SIM_STACK + 8u));
            if (!seg_expect(c, dist, c->radius, NULL, recomp_runtime.registers.eax)) {
                fprintf(stderr, "  tapered case %u\n", i);
                return 0;
            }
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 0x4ce80 cloth_segment_collide                                       */
/* ------------------------------------------------------------------ */

#define CS_STRAND (TEST_SIM_DATA + 0x1000u)
#define CS_OFFS (TEST_SIM_DATA + 0x1100u)
#define CS_PTS (TEST_SIM_DATA + 0x1200u)
#define CS_SHAPES (TEST_SIM_DATA + 0x1300u)
#define CS_SP (TEST_SIM_STACK - 0x1e0u)

static void cs_point(unsigned i, float v[4])
{
    v[0] = (float)(i + 1u);
    v[1] = (float)(2u * i + 1u) * 0.5f;
    v[2] = (float)i - 3.0f;
    v[3] = 7.0f;
}

static void cs_setup(unsigned n, int closed, uint32_t shapes)
{
    test_sim_enter();
    test_fill(CS_STRAND, 0u, 0x7cu);
    test_write_u8(CS_STRAND, closed ? 0u : 1u);
    test_write_u8(CS_STRAND + 5u, (uint8_t)n);
    test_write_u32(CS_STRAND + 0x58u, shapes);
    for (unsigned i = 0u; i < 8u; ++i) {
        float p[4];
        cs_point(i, p);
        test_write_vec4(CS_PTS + 16u * i, p[0], p[1], p[2], p[3]);
        test_write_vec4(CS_OFFS + 16u * i, 0.5f, 0.25f, 1.0f, 99.0f);
    }
}

static void cs_run(void)
{
    test_sim_run(0x0004ce80u, TEST_SIM_STACK, (const uint32_t[]){ CS_STRAND, CS_OFFS, CS_PTS }, 3u);
}

static int test_segment_collide_null_list(void)
{
    cs_setup(3u, 1, 0u);
    cs_run();
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "callee-saved");
    TEST_CHECK(recomp_runtime.registers.eax == 0u && recomp_runtime.registers.ecx == TEST_SIM_ECX &&
        recomp_runtime.registers.edx == TEST_SIM_EDX, "regs");
    TEST_CHECK(test_ncalls == 0u, "calls %u", test_ncalls);
    TEST_CHECK(test_read_u32(TEST_SIM_STACK - 0x1d4u) == TEST_SIM_EDI &&
        test_read_u32(CS_SP + 0x10u) == 0u, "frame");
    TEST_CHECK(test_read_u32(CS_SP + 8u) == 0xccccccccu &&
        test_read_u32(CS_SP) == 0xccccccccu, "saves written early");
    for (unsigned i = 0u; i < 3u; ++i) {
        float p[4];
        cs_point(i, p);
        TEST_CHECK(test_vec3_any_nan_is(CS_PTS + 16u * i, p[0], p[1], p[2]),
            "point %u moved", i);
    }
    return 1;
}

static int test_segment_collide_loops(void)
{
    static const unsigned counts[] = { 0u, 3u, 4u, 7u };

    /* One shape on shared bone 0x81 (inverse +20 y, forward -20 y), kind 9
       (a logging mock), then the terminator entry. */
    test_mat_translate(TEST_SIM_AXIS_INV + 0x40u, 0.0f, 20.0f, 0.0f);
    test_mat_translate(TEST_SIM_AXIS_FWD + 0x40u, 0.0f, -20.0f, 0.0f);
    test_write_u32(0x0064c7c0u + 9u * 4u, 0x00770009u);
    test_fill(CS_SHAPES, 0u, 0x40u);
    test_write_u8(CS_SHAPES, 0x81u);
    test_write_u8(CS_SHAPES + 1u, 9u);
    test_write_u8(CS_SHAPES + 0x1du, 0xffu);

    for (unsigned ci = 0u; ci < 4u; ++ci) {
        for (int closed = 0; closed < 2; ++closed) {
            const unsigned n = counts[ci];
            const unsigned pairs = closed ? n : (n > 0u ? n - 1u : 0u);
            const uint32_t groups = n >= 4u ? ((n - 4u) >> 2) + 1u : 0u;
            const uint32_t pair_a = closed ? CS_SP + 16u * n + 0x10u : CS_SP + 0x20u;
            unsigned handler = 0u;

            cs_setup(n, closed, CS_SHAPES);
            cs_run();
            TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK),
                "n=%u closed=%d callee-saved", n, closed);
            TEST_CHECK(recomp_runtime.registers.edx == CS_PTS + 16u * n, "n=%u edx", n);
            if (n >= 4u) {
                TEST_CHECK(recomp_runtime.registers.ecx == CS_OFFS + 0x24u + groups * 0x40u,
                    "n=%u ecx", n);
                TEST_CHECK(recomp_runtime.registers.eax == CS_PTS + 0x14u + groups * 0x40u,
                    "n=%u eax", n);
                TEST_CHECK(test_read_u32(CS_SP + 0x14u) == CS_OFFS - CS_PTS, "n=%u +0x14", n);
            } else {
                TEST_CHECK(recomp_runtime.registers.ecx == CS_OFFS, "n=%u ecx", n);
                TEST_CHECK(recomp_runtime.registers.eax == CS_SHAPES + 0x1cu, "n=%u eax", n);
                TEST_CHECK(test_read_u32(CS_SP + 0x14u) == (closed ? n : n - 1u),
                    "n=%u +0x14", n);
            }
            TEST_CHECK(test_read_u32(CS_SP) == TEST_SIM_ESI &&
                test_read_u32(CS_SP + 4u) == TEST_SIM_EBP &&
                test_read_u32(CS_SP + 8u) == TEST_SIM_EBX &&
                test_read_u32(CS_SP + 0x0cu) == TEST_SIM_EDI, "saves");
            TEST_CHECK(test_read_u32(CS_SP + 0x10u) == CS_SHAPES + 0x1cu, "cursor");
            TEST_CHECK(test_read_u32(CS_SP + 0x18u) == pair_a &&
                test_read_u32(CS_SP + 0x1cu) == (closed ? CS_SP + 0x20u : CS_SP + 0x30u),
                "pair start");
            TEST_CHECK(test_count_ret(0x00283ea0u, 0x0004d068u) == 1u &&
                test_count_ret(0x00283ea0u, 0x0004d100u) == 1u, "matrix loads");
            TEST_CHECK(test_nth_ret(0x00283ea0u, 0x0004d068u, 0u)->ecx ==
                TEST_SIM_AXIS_INV + 0x40u &&
                test_nth_ret(0x00283ea0u, 0x0004d100u, 0u)->ecx == TEST_SIM_AXIS_FWD + 0x40u,
                "load ecx");
            TEST_CHECK(test_count_ret(0x002842c0u, 0x0004d08au) == n &&
                test_count_ret(0x002842c0u, 0x0004d11cu) == n, "transforms");
            for (unsigned i = 0u; i < n; ++i) {
                const TestCall *to = test_nth_ret(0x002842c0u, 0x0004d08au, i);
                const TestCall *back = test_nth_ret(0x002842c0u, 0x0004d11cu, i);
                TEST_CHECK(to->ecx == CS_PTS + 16u * i && to->edx == CS_SP + 0x20u + 16u * i &&
                    to->esp == CS_SP - 4u, "to-scratch %u", i);
                TEST_CHECK(back->ecx == CS_SP + 0x20u + 16u * i &&
                    back->edx == CS_PTS + 16u * i, "from-scratch %u", i);
            }
            for (unsigned i = 0u; i < test_ncalls; ++i) {
                const TestCall *c = &test_calls[i];
                uint32_t ia, ib;
                float p[4];
                if (c->addr != 0x00770009u) continue;
                ia = closed ? (handler + n - 1u) % n : handler;
                ib = closed ? handler : handler + 1u;
                TEST_CHECK(c->ret == 0x0004d0c2u && c->esp == CS_SP - 0x10u, "handler frame");
                TEST_CHECK(c->arg[0] == CS_SP + 0x20u + 16u * ia &&
                    c->arg[1] == CS_SP + 0x20u + 16u * ib &&
                    c->arg[2] == CS_SHAPES + 4u, "handler %u args", handler);
                cs_point(ia, p);
                TEST_CHECK(test_same_f32_any_nan(c->pa[0], p[0] + 0.5f) &&
                    test_same_f32_any_nan(c->pa[1], p[1] + 0.25f + 20.0f) &&
                    test_same_f32_any_nan(c->pa[2], p[2] + 1.0f), "handler %u sees a", handler);
                cs_point(ib, p);
                TEST_CHECK(test_same_f32_any_nan(c->pb[0], p[0] + 0.5f) &&
                    test_same_f32_any_nan(c->pb[2], p[2] + 1.0f), "handler %u sees b", handler);
                ++handler;
            }
            TEST_CHECK(handler == pairs, "n=%u closed=%d handler calls %u", n, closed, handler);
            for (unsigned i = 0u; i < 8u; ++i) {
                const uint32_t pt = CS_PTS + 16u * i;
                float p[4];
                cs_point(i, p);
                TEST_CHECK(test_vec3_any_nan_is(pt, p[0], p[1], p[2]),
                    "n=%u closed=%d point %u (%g %g %g)", n, closed, i, test_read_f32(pt),
                    test_read_f32(pt + 4u), test_read_f32(pt + 8u));
                TEST_CHECK(test_read_f32(pt + 12u) == (i < n ? 1.0f : 7.0f), "point %u w", i);
            }
        }
    }
    /* A list that starts at the terminator only offsets the points. */
    test_fill(CS_SHAPES + 0x40u, 0u, 4u);
    test_write_u8(CS_SHAPES + 0x41u, 0xffu);
    cs_setup(5u, 1, CS_SHAPES + 0x40u);
    cs_run();
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_ncalls == 0u, "terminator-only");
    for (unsigned i = 0u; i < 5u; ++i) {
        float p[4];
        cs_point(i, p);
        TEST_CHECK(test_vec3_any_nan_is(CS_PTS + 16u * i, p[0], p[1], p[2]) &&
            test_read_f32(CS_PTS + 16u * i + 12u) == 7.0f, "terminator point %u", i);
    }
    test_mat_identity(TEST_SIM_AXIS_INV + 0x40u);
    test_mat_identity(TEST_SIM_AXIS_FWD + 0x40u);
    return 1;
}

static int test_segment_collide_dispatch(void)
{
    static const uint32_t kinds[4] = { 2u, 3u, 4u, 7u };
    static const uint32_t handlers[4] = { 0x0004d290u, 0x0004d4e0u, 0x0004d6d0u, 0x0004d920u };
    static const uint8_t bones[4] = { 2u, 2u, 0x81u, 2u };
    const float far[6] = { 2.0f, 100.0f, 100.0f, 1.0f, -1.0f, 1.0f };

    for (unsigned i = 0u; i < 4u; ++i) {
        test_write_u32(0x0064c7c0u + kinds[i] * 4u, handlers[i]);
    }
    test_mat_translate(TEST_SIM_INV_PAL + 2u * 64u, 10.0f, 0.0f, 0.0f);
    test_mat_translate(TEST_SIM_FWD_PAL + 2u * 64u, -10.0f, 0.0f, 0.0f);
    test_fill(CS_SHAPES, 0u, 0x100u);
    for (unsigned i = 0u; i < 4u; ++i) {
        const uint32_t e = CS_SHAPES + 0x1cu * i;
        test_write_u8(e, bones[i]);
        test_write_u8(e + 1u, (uint8_t)kinds[i]);
        for (unsigned k = 0u; k < 6u; ++k) test_write_f32(e + 4u + 4u * k, far[k]);
    }
    /* The sphere sits at (10, 0, 0.5) in bone 2 space, radius 1. */
    test_write_f32(CS_SHAPES + 0x1cu + 4u, 10.0f);
    test_write_f32(CS_SHAPES + 0x1cu + 8u, 0.0f);
    test_write_f32(CS_SHAPES + 0x1cu + 12u, 0.5f);
    test_write_f32(CS_SHAPES + 0x1cu + 16u, 1.0f);
    test_write_u8(CS_SHAPES + 0x1cu * 4u + 1u, 0xffu);

    cs_setup(2u, 0, CS_SHAPES);
    test_write_vec4(CS_PTS, -1.0f, 0.0f, 0.0f, 1.0f);
    test_write_vec4(CS_PTS + 16u, 1.0f, 0.0f, 0.0f, 1.0f);
    test_write_vec4(CS_OFFS, 0.0f, 0.0f, 0.0f, 0.0f);
    test_write_vec4(CS_OFFS + 16u, 0.0f, 0.0f, 0.0f, 0.0f);
    cs_run();
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "callee-saved");
    TEST_CHECK(test_count_calls(0x00283ea0u) == 8u, "matrix loads %u",
        test_count_calls(0x00283ea0u));
    for (unsigned i = 0u; i < 4u; ++i) {
        const TestCall *h = test_nth_call(handlers[i], 0u);
        const TestCall *enter_call = test_nth_ret(0x00283ea0u, 0x0004d068u, i);
        const TestCall *leave_call = test_nth_ret(0x00283ea0u, 0x0004d100u, i);
        const int own = bones[i] == 2u;
        TEST_CHECK(test_count_calls(handlers[i]) == 1u && h != NULL, "handler kind %u", kinds[i]);
        TEST_CHECK(h->ret == 0x0004d0c2u && h->esp == CS_SP - 0x10u && h->arg[0] == CS_SP + 0x20u &&
            h->arg[1] == CS_SP + 0x30u && h->arg[2] == CS_SHAPES + 0x1cu * i + 4u,
            "handler %u args", i);
        TEST_CHECK(enter_call->ecx == (own ? TEST_SIM_INV_PAL + 128u : TEST_SIM_AXIS_INV + 0x40u) &&
            leave_call->ecx == (own ? TEST_SIM_FWD_PAL + 128u : TEST_SIM_AXIS_FWD + 0x40u),
            "shape %u matrices", i);
    }
    {
        const float dist = test_ref_fast_sqrt(0.25f);
        const float k = (1.0f - dist) / dist;
        const float dz = -0.5f * k;
        TEST_CHECK(test_vec3_any_nan_is(CS_PTS, -1.0f, 0.0f, dz) &&
            test_vec3_any_nan_is(CS_PTS + 16u, 1.0f, 0.0f, dz), "pushed points (%g %g %g)",
            test_read_f32(CS_PTS), test_read_f32(CS_PTS + 4u), test_read_f32(CS_PTS + 8u));
    }
    test_mat_identity(TEST_SIM_INV_PAL + 2u * 64u);
    test_mat_identity(TEST_SIM_FWD_PAL + 2u * 64u);
    return 1;
}

static int run_suite(void)
{
    test_init_sim_ram();
    return test_capsule() &&
        test_sphere() &&
        test_ellipsoid() &&
        test_tapered_capsule() &&
        test_segment_collide_null_list() &&
        test_segment_collide_loops() &&
        test_segment_collide_dispatch();
}

int main(void)
{
    return test_run_ram_modes(run_suite, "game_cloth_collide_test");
}
