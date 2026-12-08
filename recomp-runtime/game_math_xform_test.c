/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for the render helpers, matrix stack and radian trig:
   game_render_mesh.c (0x282ef0, 0x282f50, 0x283760, 0x283780, 0x2837d0,
   0x283a90, 0x283b20, 0x283b60), game_render_xform.c (matrix stack,
   0x283d30..0x285240) and game_math.c (0x283110, 0x283230, 0x285330,
   0x285450, 0x285570, 0x2835e0). */
#include "game_decomp_test_harness.h"

void recomp_dispatch_indirect_site(
    uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    RecompFunction fn;

    (void)saved_esp, (void)member, (void)line;
    /* Bound callees run for real. */
    fn = test_lookup_decomp(address);
    if (fn == NULL) {
        fprintf(stderr, "unexpected guest call 0x%08x\n", address);
        abort();
    }
    fn();
}

#define CUR 0x00ea6080u

static RecompFunction xform_fn(uint32_t address)
{
    return recomp_render_xform_lookup_manual(address);
}

static int test_render_fast_sqrt_and_rsqrt(void)
{
    RecompFunction fn_sqrt = recomp_render_mesh_lookup_manual(0x00282ef0u);
    RecompFunction fn_rsqrt = recomp_render_mesh_lookup_manual(0x00282f50u);
    static const struct { uint32_t in; uint32_t ah; } flags[] = {
        {0x00000000u, 0x42u}, /* +0: ZF */
        {0x80000000u, 0x42u}, /* -0 compares equal */
        {0x40800000u, 0x02u}, /* 4.0 */
        {0xc0800000u, 0x03u}, /* -4.0: CF */
        {0x7fc00000u, 0x47u}, /* NaN: ZF PF CF */
    };

    if (fn_sqrt == NULL || fn_rsqrt == NULL) return 0;
    for (unsigned i = 0u; i < sizeof flags / sizeof flags[0]; ++i) {
        const bool zero = (flags[i].in & 0x7fffffffu) == 0u;
        float root;
        float rsqrt;

        /* 0x282ef0: zero leaves the argument slot alone and returns +0. */
        test_reset_regs(0x037fu);
        test_write_u32(TEST_FIX_ESP + 4u, flags[i].in);
        fn_sqrt();
        root = test_read_f32(TEST_FIX_ESP + 4u);
        if (!test_regs_are(test_with_ah(TEST_FIX_EAX, flags[i].ah), TEST_FIX_ECX, TEST_FIX_EDX) ||
            test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_EBP || recomp_runtime.fpu_top != 7u ||
            (zero && (test_read_u32(TEST_FIX_ESP + 4u) != flags[i].in ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[7], 0.0))) ||
            (!zero && !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)root))) {
            fprintf(stderr, "FAIL render_fast_sqrt case %u\n", i);
            return 0;
        }

        /* 0x282f50: zero keeps the saved ECX at E - 8; else the result. */
        test_reset_regs(0x037fu);
        test_write_u32(TEST_FIX_ESP + 4u, flags[i].in);
        fn_rsqrt();
        rsqrt = test_read_f32(TEST_FIX_ESP - 8u);
        if (!test_regs_are(test_with_ah(TEST_FIX_EAX, flags[i].ah), TEST_FIX_ECX, TEST_FIX_EDX) ||
            test_read_u32(TEST_FIX_ESP + 4u) != flags[i].in ||
            test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_EBP || recomp_runtime.fpu_top != 7u ||
            (zero && (test_read_u32(TEST_FIX_ESP - 8u) != TEST_FIX_ECX ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[7], 0.0))) ||
            (!zero && !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)rsqrt))) {
            fprintf(stderr, "FAIL render_fast_rsqrt case %u\n", i);
            return 0;
        }
        if (!zero && !test_same_f32_bits(root, rsqrt * test_bits_f32(flags[i].in))) {
            fprintf(stderr, "FAIL render_fast_sqrt != rsqrt * x case %u\n", i);
            return 0;
        }
    }
    if (fabsf(test_call_fast_rsqrt(4.0f) - 0.5f) > 1e-6f ||
        fabsf(test_call_fast_rsqrt(2.0f) - 0.70710678f) > 1e-6f) {
        fprintf(stderr, "FAIL render_fast_rsqrt accuracy\n");
        return 0;
    }
    return 1;
}

static int test_render_vec3_lengths(void)
{
    RecompFunction fn_dist = recomp_render_mesh_lookup_manual(0x00283780u);
    RecompFunction fn_len = recomp_render_mesh_lookup_manual(0x00283b20u);
    RecompFunction fn_norm = recomp_render_mesh_lookup_manual(0x002837d0u);
    RecompFunction fn_len2 = recomp_render_mesh_lookup_manual(0x00283b60u);
    const uint32_t va = 0x00172000u;
    const uint32_t vb = 0x00172010u;

    if (!fn_dist || !fn_len || !fn_norm || !fn_len2) return 0;

    /* vec3_distance: squares summed z, y, x; the root is spilled over E - 4
       and popped into ECX. */
    {
        const float a[3] = {4.1f, 6.3f, 15.7f};
        const float b[3] = {1.0f, 2.2f, 3.3f};
        const float dz = a[2] - b[2], dy = a[1] - b[1], dx = a[0] - b[0];
        const float sum = (dz * dz + dy * dy) + dx * dx;
        const float want = test_call_fast_rsqrt(sum) * sum;

        test_reset_regs(0x037fu);
        test_write_vec(va, a, 3u);
        test_write_vec(vb, b, 3u);
        recomp_runtime.registers.ecx = va;
        recomp_runtime.registers.edx = vb;
        fn_dist();
        if (!test_regs_are(test_with_ah(TEST_FIX_EAX, 0x02u), test_f32_bits(want), vb) ||
            test_read_u32(TEST_FIX_ESP - 4u) != test_f32_bits(want) ||
            test_read_u32(TEST_FIX_ESP - 8u) != 0x002837c4u ||
            test_read_u32(TEST_FIX_ESP - 12u) != TEST_FIX_EBP || recomp_runtime.fpu_top != 7u ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)want) ||
            fabs((double)want - sqrt((double)sum)) > 1e-5 * sqrt((double)sum)) {
            fprintf(stderr, "FAIL vec3_distance\n");
            return 0;
        }

        /* Equal points: the zero squared length comes back in ECX. */
        test_reset_regs(0x037fu);
        test_write_vec(vb, a, 3u);
        recomp_runtime.registers.ecx = va;
        recomp_runtime.registers.edx = vb;
        fn_dist();
        if (!test_regs_are(test_with_ah(TEST_FIX_EAX, 0x42u), 0u, vb) ||
            test_read_u32(TEST_FIX_ESP - 4u) != 0u || recomp_runtime.fpu_top != 7u ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[7], 0.0)) {
            fprintf(stderr, "FAIL vec3_distance zero\n");
            return 0;
        }
    }

    /* vec3_length: squares summed x, y, z. */
    {
        const float v[3] = {3.0f, 4.0f, 12.0f};
        const float want = test_call_fast_rsqrt(169.0f) * 169.0f;

        test_reset_regs(0x037fu);
        test_write_vec(va, v, 3u);
        recomp_runtime.registers.ecx = va;
        fn_len();
        if (!test_regs_are(test_with_ah(TEST_FIX_EAX, 0x02u), test_f32_bits(want), TEST_FIX_EDX) ||
            test_read_u32(TEST_FIX_ESP - 8u) != 0x00283b56u ||
            test_read_u32(TEST_FIX_ESP - 12u) != TEST_FIX_EBP ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)want) ||
            fabsf(want - 13.0f) > 1e-4f) {
            fprintf(stderr, "FAIL vec3_length\n");
            return 0;
        }
    }

    /* vec3_normalize_return_length under 64-bit and 24-bit x87 precision. */
    {
        static const uint16_t cws[] = {0x037fu, 0x007fu};
        const float v[3] = {1.1f, -2.3f, 3.7f};
        const float sum = (v[0] * v[0] + v[1] * v[1]) + v[2] * v[2];
        const float r = test_call_fast_rsqrt(sum);

        for (unsigned c = 0u; c < 2u; ++c) {
            const bool pc24 = cws[c] == 0x007fu;
            const double length = pc24 ? recomp_fp_round24(1.0 / (double)r) : 1.0 / (double)r;
            double scaled[3];
            float want[3];

            for (unsigned k = 0u; k < 3u; ++k) {
                scaled[k] = (double)r * (double)v[k];
                if (pc24) scaled[k] = recomp_fp_round24(scaled[k]);
                want[k] = (float)scaled[k];
            }
            test_reset_regs(cws[c]);
            test_write_vec(va, v, 3u);
            recomp_runtime.registers.ecx = va;
            fn_norm();
            if (!test_regs_are(test_with_ah(test_f32_bits(sum), 0x02u), test_f32_bits(sum),
                    TEST_FIX_EDX) ||
                !test_vec_bits_is(va, want, 3u) ||
                test_read_u32(TEST_FIX_ESP - 4u) != test_f32_bits(sum) ||
                test_read_u32(TEST_FIX_ESP - 8u) != TEST_FIX_ESI ||
                test_read_u32(TEST_FIX_ESP - 12u) != test_f32_bits(sum) ||
                test_read_u32(TEST_FIX_ESP - 16u) != 0x00283815u ||
                test_read_u32(TEST_FIX_ESP - 20u) != TEST_FIX_EBP ||
                test_read_u32(TEST_FIX_ESP - 24u) != test_f32_bits(r) ||
                recomp_runtime.fpu_top != 7u ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[7], length) ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[6], scaled[2]) ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[5], scaled[1]) ||
                fabs(length - sqrt((double)sum)) > 1e-3) {
                fprintf(stderr, "FAIL vec3_normalize_return_length cw=0x%04x\n", cws[c]);
                return 0;
            }
        }

        /* Zero and NaN squared lengths: vector untouched, sum returned, and
           the call frame never written. */
        for (unsigned c = 0u; c < 2u; ++c) {
            const float bad[3] = {c == 0u ? 0.0f : NAN, 0.0f, -0.0f};
            const float bad_sum = (bad[0] * bad[0] + bad[1] * bad[1]) + bad[2] * bad[2];

            test_reset_regs(0x037fu);
            test_write_vec(va, bad, 3u);
            recomp_runtime.registers.ecx = va;
            fn_norm();
            if (!test_regs_are(TEST_FIX_EAX, test_f32_bits(bad_sum), TEST_FIX_EDX) ||
                !test_vec_bits_is(va, bad, 3u) ||
                test_read_u32(TEST_FIX_ESP - 4u) != test_f32_bits(bad_sum) ||
                test_read_u32(TEST_FIX_ESP - 8u) != TEST_FIX_ESI ||
                test_read_u32(TEST_FIX_ESP - 12u) != 0xa5a5a5a5u ||
                recomp_runtime.fpu_top != 7u ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)bad_sum)) {
                fprintf(stderr, "FAIL vec3_normalize_return_length skip case %u\n", c);
                return 0;
            }
        }
    }

    /* vec3_length_squared_x87: net one push, dead slots x, y, sum, z*z. */
    {
        static const uint16_t cws[] = {0x037fu, 0x007fu};
        const float v[3] = {1.1f, 2.3f, 3.7f};

        for (unsigned c = 0u; c < 2u; ++c) {
            const bool pc24 = cws[c] == 0x007fu;
            double xx = (double)v[0] * v[0];
            double yy = (double)v[1] * v[1];
            double zz = (double)v[2] * v[2];
            double sum;

            if (pc24) {
                xx = recomp_fp_round24(xx);
                yy = recomp_fp_round24(yy);
                zz = recomp_fp_round24(zz);
                sum = recomp_fp_round24(recomp_fp_round24(xx + yy) + zz);
            } else {
                sum = (xx + yy) + zz;
            }
            test_reset_regs(cws[c]);
            recomp_runtime.fpu_top = 2u;
            test_write_vec(va, v, 3u);
            recomp_runtime.registers.ecx = va;
            fn_len2();
            if (!test_regs_are(TEST_FIX_EAX, va, TEST_FIX_EDX) || recomp_runtime.fpu_top != 1u ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[1], sum) ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[0], (double)v[1]) ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)v[0]) ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[6], sum) ||
                !test_same_f64_bits(recomp_runtime.fpu_stack[5], zz)) {
                fprintf(stderr, "FAIL vec3_length_squared_x87 cw=0x%04x\n", cws[c]);
                return 0;
            }
        }
    }
    return 1;
}

static int test_render_copies(void)
{
    RecompFunction fn_vec4 = recomp_render_mesh_lookup_manual(0x00283a90u);
    RecompFunction fn_mat = recomp_render_mesh_lookup_manual(0x00283760u);
    const uint32_t src = 0x00173000u;
    float m[20];

    if (!fn_vec4 || !fn_mat) return 0;
    for (unsigned i = 0u; i < 20u; ++i) m[i] = (float)i - 7.25f;

    test_reset_regs(0x037fu);
    test_write_vec(src, m, 4u);
    recomp_runtime.registers.ecx = src + 0x40u;
    recomp_runtime.registers.edx = src;
    fn_vec4();
    if (!test_regs_are(TEST_FIX_EAX, src + 0x40u, src) || !test_vec_bits_is(src + 0x40u, m, 4u)) {
        fprintf(stderr, "FAIL vec4_copy\n");
        return 0;
    }

    /* Overlapping copy: all 64 bytes are read before the first store. */
    test_reset_regs(0x037fu);
    test_write_vec(src, m, 20u);
    recomp_runtime.registers.ecx = src + 0x10u;
    recomp_runtime.registers.edx = src;
    fn_mat();
    if (!test_regs_are(TEST_FIX_EAX, src + 0x10u, src) || !test_vec_bits_is(src + 0x10u, m, 16u) ||
        !test_vec_bits_is(src, m, 4u)) {
        fprintf(stderr, "FAIL matrix_copy\n");
        return 0;
    }
    return 1;
}

/* A general test matrix with mixed signs and no zero cells. */
static void sample_matrix(float m[16], float salt)
{
    for (unsigned i = 0u; i < 16u; ++i) {
        m[i] = ((float)(i + 1u) * 0.37f - 2.5f) * ((i & 1u) ? -salt : salt);
    }
}

static int test_matrix_stack_load_store_push_pop(void)
{
    RecompFunction fn_identity = xform_fn(0x00283e50u);
    RecompFunction fn_store = xform_fn(0x00283ed0u);
    RecompFunction fn_push = xform_fn(0x002840d0u);
    RecompFunction fn_pop = xform_fn(0x00284140u);
    RecompFunction fn_set_t = xform_fn(0x00283fa0u);
    RecompFunction fn_get_t = xform_fn(0x00283fb0u);
    const uint32_t stack_base = 0x00180400u;
    float m[4][16];
    float identity[16];

    if (!fn_identity || !fn_store || !fn_push || !fn_pop || !fn_set_t || !fn_get_t) return 0;
    for (unsigned k = 0u; k < 4u; ++k) sample_matrix(m[k], 1.0f + (float)k);

    /* load_identity copies whatever guest RAM holds at 0x7afdc0. */
    memset(identity, 0, sizeof identity);
    identity[0] = identity[5] = identity[10] = identity[15] = 1.0f;
    identity[3] = 2.5f;
    test_reset_regs(0x037fu);
    test_write_vec(0x007afdc0u, identity, 16u);
    test_write_vec(CUR, m[0], 16u);
    fn_identity();
    if (!test_regs_are(0x007afdf0u, 0x00ea60b0u, 0x00ea60a0u) ||
        !test_vec_bits_is(CUR, identity, 16u)) {
        fprintf(stderr, "FAIL matrix_stack_load_identity\n");
        return 0;
    }

    test_reset_regs(0x037fu);
    test_write_vec(CUR, m[1], 16u);
    recomp_runtime.registers.ecx = 0x00174000u;
    fn_store();
    if (!test_regs_are(0x00ea60b0u, 0x00174000u, CUR) ||
        !test_vec_bits_is(0x00174000u, m[1], 16u)) {
        fprintf(stderr, "FAIL matrix_stack_store\n");
        return 0;
    }

    /* Push three with ECX = 0, then one that loads m[3]. */
    test_write_u32(0x00ea60c0u, stack_base);
    for (unsigned k = 0u; k < 3u; ++k) {
        const uint32_t top = stack_base - 0x40u * (k + 1u);

        test_reset_regs(0x037fu);
        test_write_vec(CUR, m[k], 16u);
        recomp_runtime.registers.ecx = 0u;
        fn_push();
        if (!test_regs_are(top, 0u, CUR) || test_read_u32(0x00ea60c0u) != top ||
            !test_vec_bits_is(top, m[k], 16u) || !test_vec_bits_is(CUR, m[k], 16u)) {
            fprintf(stderr, "FAIL matrix_stack_push null %u\n", k);
            return 0;
        }
    }
    test_reset_regs(0x037fu);
    test_write_vec(0x00174000u, m[3], 16u);
    recomp_runtime.registers.ecx = 0x00174000u;
    fn_push();
    if (!test_regs_are(0x00ea60b0u, 0x00ea6090u, 0x00ea60a0u) ||
        test_read_u32(0x00ea60c0u) != stack_base - 0x100u ||
        !test_vec_bits_is(stack_base - 0x100u, m[2], 16u) || !test_vec_bits_is(CUR, m[3], 16u)) {
        fprintf(stderr, "FAIL matrix_stack_push load\n");
        return 0;
    }

    /* pop(1) restores the newest entry, pop(3) skips two to the oldest. */
    test_reset_regs(0x037fu);
    recomp_runtime.registers.ecx = 1u;
    fn_pop();
    if (!test_regs_are(0x00ea60b0u, 0x00ea6090u, 0x00ea60a0u) ||
        test_read_u32(0x00ea60c0u) != stack_base - 0xc0u || !test_vec_bits_is(CUR, m[2], 16u)) {
        fprintf(stderr, "FAIL matrix_stack_pop 1\n");
        return 0;
    }
    test_reset_regs(0x037fu);
    recomp_runtime.registers.ecx = 3u;
    fn_pop();
    if (test_read_u32(0x00ea60c0u) != stack_base || !test_vec_bits_is(CUR, m[0], 16u)) {
        fprintf(stderr, "FAIL matrix_stack_pop 3\n");
        return 0;
    }

    /* Counts below one (signed) pop one; 0x80000000 - 1 is positive and the
       skip wraps the 32-bit pointer back one entry. */
    {
        static const uint32_t counts[] = {0u, 0xfffffffbu, 0x80000000u};
        static const uint32_t reads[] = {0x00180300u, 0x00180300u, 0x001802c0u};

        for (unsigned i = 0u; i < 3u; ++i) {
            test_reset_regs(0x037fu);
            test_write_vec(0x00180300u, m[1], 16u);
            test_write_vec(0x001802c0u, m[2], 16u);
            test_write_u32(0x00ea60c0u, 0x00180300u);
            recomp_runtime.registers.ecx = counts[i];
            fn_pop();
            if (!test_regs_are(0x00ea60b0u, 0x00ea6090u, 0x00ea60a0u) ||
                test_read_u32(0x00ea60c0u) != reads[i] + 0x40u ||
                !test_vec_bits_is(CUR, reads[i] == 0x00180300u ? m[1] : m[2], 16u)) {
                fprintf(stderr, "FAIL matrix_stack_pop count 0x%08x\n", counts[i]);
                return 0;
            }
        }
    }

    test_reset_regs(0x037fu);
    test_write_vec(CUR, m[0], 16u);
    test_write_vec(0x00174100u, m[3], 4u);
    recomp_runtime.registers.ecx = 0x00174100u;
    fn_set_t();
    if (!test_regs_are(0x00ea60b0u, 0x00174100u, TEST_FIX_EDX) ||
        !test_vec_bits_is(CUR, m[0], 12u) ||
        !test_vec_bits_is(CUR + 0x30u, m[3], 4u)) {
        fprintf(stderr, "FAIL matrix_stack_set_translation\n");
        return 0;
    }
    test_reset_regs(0x037fu);
    recomp_runtime.registers.ecx = 0x00174200u;
    fn_get_t();
    if (!test_regs_are(0x00ea60b0u, 0x00174200u, TEST_FIX_EDX) ||
        !test_vec_bits_is(0x00174200u, m[3], 4u)) {
        fprintf(stderr, "FAIL matrix_stack_get_translation\n");
        return 0;
    }
    return 1;
}

static int test_matrix_stack_translate_and_scale(void)
{
    RecompFunction fn_translate = xform_fn(0x00283fc0u);
    RecompFunction fn_translate3 = xform_fn(0x00284070u);
    RecompFunction fn_scale = xform_fn(0x00283d30u);
    RecompFunction fn_scale2 = xform_fn(0x00283e00u);
    const float offset[3] = {1.5f, -2.25f, 0.375f};
    float m[16];
    float want[16];
    float moved[4];

    if (!fn_translate || !fn_translate3 || !fn_scale || !fn_scale2) return 0;
    sample_matrix(m, 1.3f);
    memcpy(want, m, sizeof want);
    for (unsigned lane = 0u; lane < 4u; ++lane) {
        moved[lane] = (m[lane] * offset[0] + m[4u + lane] * offset[1]) +
            m[8u + lane] * offset[2];
        want[12u + lane] = m[12u + lane] + moved[lane];
    }

    /* translate_local: EAX = ECX = translation row, EDX = row-sum slot. */
    {
        const uint32_t frame = ((TEST_FIX_ESP - 4u) & 0xfffffff0u) - 0x20u;

        test_reset_regs(0x037fu);
        test_write_vec(CUR, m, 16u);
        test_write_vec(TEST_FIX_ESP + 4u, offset, 3u);
        fn_translate();
        if (!test_regs_are(0x00ea60b0u, 0x00ea60b0u, frame + 0x10u) ||
            !test_vec_bits_is(CUR, want, 16u) ||
            test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_EBP ||
            !test_vec_bits_is(frame + 0x10u, moved, 4u) ||
            !test_same_f32_bits(test_read_f32(frame + 0x0cu), offset[2])) {
            fprintf(stderr, "FAIL matrix_stack_translate_local\n");
            return 0;
        }
    }

    /* translate_local_vec3 at a misaligned ESP: pushes z, y, x, then the
       callee's 16-byte aligned frame sits below its own PUSH EBP. */
    {
        const uint32_t entry = TEST_FIX_ESP + 8u;
        const uint32_t callee = entry - 0x10u;
        const uint32_t frame = ((callee - 4u) & 0xfffffff0u) - 0x20u;

        test_reset_regs(0x037fu);
        recomp_runtime.registers.esp = entry;
        test_write_vec(CUR, m, 16u);
        test_write_vec(0x00175000u, offset, 3u);
        recomp_runtime.registers.ecx = 0x00175000u;
        fn_translate3();
        if (recomp_runtime.registers.esp != entry + 4u ||
            recomp_runtime.registers.eax != 0x00ea60b0u ||
            recomp_runtime.registers.ecx != 0x00ea60b0u ||
            recomp_runtime.registers.edx != frame + 0x10u ||
            recomp_runtime.registers.ebp != TEST_FIX_EBP ||
            !test_vec_bits_is(CUR, want, 16u) ||
            !test_same_f32_bits(test_read_f32(entry - 4u), offset[2]) ||
            !test_same_f32_bits(test_read_f32(entry - 8u), offset[1]) ||
            !test_same_f32_bits(test_read_f32(entry - 12u), offset[0]) ||
            test_read_u32(entry - 16u) != 0x00284080u ||
            test_read_u32(entry - 20u) != TEST_FIX_EBP ||
            !test_vec_bits_is(frame + 0x10u, moved, 4u) ||
            !test_same_f32_bits(test_read_f32(frame + 0x0cu), offset[2])) {
            fprintf(stderr, "FAIL matrix_stack_translate_local_vec3\n");
            return 0;
        }
    }

    /* scale_local scales rows 0-2 (all lanes), scale_local_2d rows 0-1. */
    {
        const float scale[3] = {2.0f, -3.0f, 0.1f};

        for (unsigned rows = 2u; rows <= 3u; ++rows) {
            memcpy(want, m, sizeof want);
            for (unsigned i = 0u; i < rows * 4u; ++i) want[i] = m[i] * scale[i / 4u];
            test_reset_regs(0x037fu);
            test_write_vec(CUR, m, 16u);
            test_write_vec(TEST_FIX_ESP + 4u, scale, 3u);
            if (rows == 3u) fn_scale(); else fn_scale2();
            if (!test_vec_bits_is(CUR, want, 16u) ||
                test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_EBP ||
                (rows == 3u && !test_regs_are(0x00ea6090u, TEST_FIX_ESP + 0x0cu, 0x00ea60a0u)) ||
                (rows == 2u && !test_regs_are(CUR, TEST_FIX_ESP + 0x08u, 0x00ea6090u))) {
                fprintf(stderr, "FAIL matrix_stack_scale_local rows=%u\n", rows);
                return 0;
            }
        }
    }
    return 1;
}

static void reference_multiply(const float a[16], const float b[16], float out[16])
{
    for (unsigned r = 0u; r < 4u; ++r) {
        for (unsigned c = 0u; c < 4u; ++c) {
            float sum = a[r * 4u] * b[c];
            sum = sum + a[r * 4u + 1u] * b[4u + c];
            sum = sum + a[r * 4u + 2u] * b[8u + c];
            sum = sum + a[r * 4u + 3u] * b[12u + c];
            out[r * 4u + c] = sum;
        }
    }
}

static int test_matrix_stack_multiply_and_transform(void)
{
    RecompFunction fn_premul = xform_fn(0x00285240u);
    RecompFunction fn_dir_in = xform_fn(0x00284320u);
    RecompFunction fn_dir_to = xform_fn(0x00284370u);
    RecompFunction fn_point = xform_fn(0x002841f0u);
    float a[16];
    float b[16];
    float want[16];

    if (!fn_premul || !fn_dir_in || !fn_dir_to || !fn_point) return 0;
    sample_matrix(a, 1.1f);
    sample_matrix(b, -0.7f);

    /* premultiply: current = M * current, also with M the current itself. */
    for (unsigned alias = 0u; alias < 2u; ++alias) {
        const uint32_t m_addr = alias ? CUR : 0x00176000u;

        reference_multiply(alias ? a : b, a, want);
        test_reset_regs(0x037fu);
        test_write_vec(CUR, a, 16u);
        test_write_vec(0x00176000u, b, 16u);
        recomp_runtime.registers.ecx = m_addr;
        fn_premul();
        if (!test_regs_are(CUR, CUR, TEST_FIX_EDX) || !test_vec_bits_is(CUR, want, 16u) ||
            test_read_u32(TEST_FIX_ESP - 4u) != CUR || test_read_u32(TEST_FIX_ESP - 8u) != m_addr ||
            test_read_u32(TEST_FIX_ESP - 12u) != CUR ||
            test_read_u32(TEST_FIX_ESP - 16u) != 0x00285250u) {
            fprintf(stderr, "FAIL matrix_stack_premultiply alias=%u\n", alias);
            return 0;
        }
    }

    /* Directions: row0*x + (row1*y + row2*z), all four lanes. */
    {
        const float d[3] = {0.3f, -1.7f, 2.9f};
        float dir[4];

        for (unsigned lane = 0u; lane < 4u; ++lane) {
            dir[lane] = a[lane] * d[0] + (a[4u + lane] * d[1] + a[8u + lane] * d[2]);
        }
        test_reset_regs(0x037fu);
        test_write_vec(CUR, a, 16u);
        test_write_vec(0x00176100u, d, 3u);
        recomp_runtime.registers.ecx = 0x00176100u;
        fn_dir_in();
        if (!test_regs_are(CUR, 0x00176100u, 0x00ea6090u) ||
            !test_vec_bits_is(0x00176100u, dir, 4u)) {
            fprintf(stderr, "FAIL matrix_stack_transform_direction_in_place\n");
            return 0;
        }
        test_reset_regs(0x037fu);
        test_write_vec(0x00176100u, d, 3u);
        recomp_runtime.registers.ecx = 0x00176100u;
        recomp_runtime.registers.edx = 0x00176200u;
        fn_dir_to();
        if (!test_regs_are(0x00ea6090u, CUR, 0x00176200u) ||
            !test_vec_bits_is(0x00176200u, dir, 4u) ||
            !test_vec_bits_is(0x00176100u, d, 3u)) {
            fprintf(stderr, "FAIL matrix_stack_transform_direction_to\n");
            return 0;
        }
    }

    /* transform_point_args: ((row0*x + row1*y) + (row2*z + row3)). */
    {
        const float p[3] = {-4.5f, 0.25f, 7.125f};
        float point[4];

        for (unsigned lane = 0u; lane < 4u; ++lane) {
            point[lane] = (a[lane] * p[0] + a[4u + lane] * p[1]) +
                (a[8u + lane] * p[2] + a[12u + lane]);
        }
        test_reset_regs(0x037fu);
        test_write_vec(CUR, a, 16u);
        test_write_vec(TEST_FIX_ESP + 4u, p, 3u);
        test_write_u32(TEST_FIX_ESP + 16u, 0x00176300u);
        fn_point();
        if (!test_regs_are(CUR, 0x00176300u, TEST_FIX_ESP + 4u) ||
            !test_vec_bits_is(0x00176300u, point, 4u) ||
            test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_EBP) {
            fprintf(stderr, "FAIL matrix_stack_transform_point_args\n");
            return 0;
        }
    }
    return 1;
}

static int test_matrix_stack_rigid_inverse(void)
{
    RecompFunction fn = xform_fn(0x00284570u);
    float m[16];
    float before[16];
    float want[16];
    float t0, t1, t2;

    if (fn == NULL) return 0;
    sample_matrix(m, 0.9f);
    sample_matrix(before, 3.0f);

    /* The transposed 3x3 with lanes 3/7/11 untouched, row 3 in the original's
       product grouping, then w = 1. */
    memcpy(want, before, sizeof want);
    for (unsigned r = 0u; r < 3u; ++r) {
        for (unsigned c = 0u; c < 3u; ++c) want[r * 4u + c] = m[c * 4u + r];
    }
    t0 = 0.0f - m[12];
    t1 = 0.0f - m[13];
    t2 = 0.0f - m[14];
    want[12] = (m[0] * t0 + m[2] * t2) + m[1] * t1;
    want[13] = (m[5] * t1 + m[4] * t0) + m[6] * t2;
    want[14] = (m[10] * t2 + m[9] * t1) + m[8] * t0;
    want[15] = 1.0f;

    test_reset_regs(0x037fu);
    test_write_vec(CUR, before, 16u);
    test_write_vec(0x00177000u, m, 16u);
    recomp_runtime.registers.ecx = 0x00177000u;
    fn();
    if (!test_regs_are(TEST_FIX_EAX, 0x00177000u, TEST_FIX_EDX) ||
        !test_vec_bits_is(CUR, want, 16u) ||
        !test_vec_bits_is(0x00177000u, m, 16u)) {
        fprintf(stderr, "FAIL matrix_stack_load_rigid_inverse\n");
        return 0;
    }

    /* In place: the same result, with lanes 3/7/11 from m itself. */
    want[3] = m[3];
    want[7] = m[7];
    want[11] = m[11];
    test_reset_regs(0x037fu);
    test_write_vec(CUR, m, 16u);
    recomp_runtime.registers.ecx = CUR;
    fn();
    if (!test_regs_are(TEST_FIX_EAX, CUR, TEST_FIX_EDX) || !test_vec_bits_is(CUR, want, 16u)) {
        fprintf(stderr, "FAIL matrix_stack_load_rigid_inverse in place\n");
        return 0;
    }

    /* Identity with a zero translation: 0.0f - 0 keeps row 3 at +0, where a
       plain negation would leave -0. */
    memset(m, 0, sizeof m);
    m[0] = m[5] = m[10] = m[15] = 1.0f;
    test_reset_regs(0x037fu);
    test_write_vec(CUR, m, 16u);
    recomp_runtime.registers.ecx = CUR;
    fn();
    if (!test_vec_bits_is(CUR, m, 16u)) {
        fprintf(stderr, "FAIL matrix_stack_load_rigid_inverse signed zero\n");
        return 0;
    }
    return 1;
}

/* matrix_invert_sse (0x284e10): its 0xe0-byte frame sits below the aligned
   frame pointer, and a delegated 0x2847f0 runs below that. */
#define INV_SSE_SRC 0x00177100u
#define INV_SSE_BASE (((TEST_FIX_ESP - 4u) & ~15u) - 0xe0u)
#define INV_SSE_LO (INV_SSE_BASE - 0x100u)
#define INV_SSE_SIZE (TEST_FIX_ESP + 0x10u - INV_SSE_LO)

static void inv_sse_reset(const float m[16], const float before[16])
{
    test_reset_regs(0x037fu);
    test_fill(INV_SSE_LO, 0xa5u, INV_SSE_SIZE);
    test_fill(0x00ea5f70u, 0x5au, 64u);
    test_write_vec(CUR, before, 16u);
    test_write_vec(INV_SSE_SRC, m, 16u);
    recomp_runtime.registers.ecx = INV_SSE_SRC;
}

static int test_matrix_invert_sse(void)
{
    RecompFunction fn = xform_fn(0x00284e10u);
    RecompFunction fn_gj = xform_fn(0x002847f0u);
    const uint32_t base = INV_SSE_BASE;
    static uint8_t want_stack[INV_SSE_SIZE];
    uint8_t want_cur[64];
    uint8_t want_scratch[64];
    float before[16];

    if (fn == NULL || fn_gj == NULL) return 0;
    sample_matrix(before, 2.0f);

    /* A nonzero upper 3x4 calls 0x2847f0 from the frame base with EBP at the
       frame pointer. The reference runs 0x2847f0 there directly, then adds
       the caller's own writes: saved EBP, the CMPNEQPS mask, ECX at 0x1c and
       the return address 0x285175. */
    {
        static const float m[16] = {
            2.0f, 0.5f, -1.0f, 0.25f,
            0.3f, 1.5f, 0.7f, -0.5f,
            -0.8f, 0.2f, 3.0f, 0.1f,
            4.0f, -2.0f, 1.5f, 1.0f,
        };
        float inv[16];

        inv_sse_reset(m, before);
        recomp_runtime.registers.esp = base - 4u;
        recomp_runtime.registers.ebp = TEST_FIX_ESP - 4u;
        test_write_u32(base - 4u, 0x00285175u);
        fn_gj();
        test_write_u32(TEST_FIX_ESP - 4u, TEST_FIX_EBP);
        for (unsigned i = 0u; i < 4u; ++i) test_write_u32(base + 4u * i, 0xffffffffu);
        test_write_u32(base + 0x1cu, INV_SSE_SRC);
        memcpy(want_stack, recomp_memory(INV_SSE_LO, INV_SSE_SIZE), INV_SSE_SIZE);
        memcpy(want_cur, recomp_memory(CUR, 64u), 64u);
        memcpy(want_scratch, recomp_memory(0x00ea5f70u, 64u), 64u);

        inv_sse_reset(m, before);
        fn();
        if (!test_regs_are(0u, INV_SSE_SRC, TEST_FIX_EDX) ||
            memcmp(recomp_memory(INV_SSE_LO, INV_SSE_SIZE), want_stack, INV_SSE_SIZE) != 0 ||
            memcmp(recomp_memory(CUR, 64u), want_cur, 64u) != 0 ||
            memcmp(recomp_memory(0x00ea5f70u, 64u), want_scratch, 64u) != 0) {
            fprintf(stderr, "FAIL matrix_invert_sse delegated\n");
            return 0;
        }
        /* And the result really is the inverse: m * inv == I. */
        memcpy(inv, want_cur, sizeof inv);
        for (unsigned r = 0u; r < 4u; ++r) {
            for (unsigned c = 0u; c < 4u; ++c) {
                double sum = 0.0;

                for (unsigned k = 0u; k < 4u; ++k) sum += (double)m[r * 4u + k] * inv[k * 4u + c];
                if (fabs(sum - (r == c ? 1.0 : 0.0)) > 1e-5) {
                    fprintf(stderr, "FAIL matrix_invert_sse inverse [%u][%u] %g\n", r, c, sum);
                    return 0;
                }
            }
        }
    }

    /* An upper 3x4 of signed zeros takes the inline Cramer path: det = 0,
       RCPSS gives inf and every output is the default NaN. The frame slots
       were generated by running the original's SSE listing (0x284e7f..
       0x285169) on this input, not by this implementation. */
    {
        static const float m[16] = {
            0.0f, -0.0f, 0.0f, -0.0f,
            -0.0f, 0.0f, 0.0f, -0.0f,
            0.0f, 0.0f, -0.0f, -0.0f,
            -1.5f, 2.0f, -3.25f, 0.5f,
        };
        static const uint32_t slots[14][4] = {
            {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u}, /* 0x00 */
            {0xa5a5a5a5u, 0xa5a5a5a5u, 0xa5a5a5a5u, INV_SSE_SRC}, /* 0x10 */
            {0x7f800000u, 0x00000000u, 0x80000000u, 0x00000000u}, /* 0x20 */
            {0x00000000u, 0x00000000u, 0x00000000u, 0x80000000u}, /* 0x30 */
            {0x80000000u, 0x00000000u, 0x80000000u, 0x80000000u}, /* 0x40 */
            {0x80000000u, 0x00000000u, 0x00000000u, 0x00000000u}, /* 0x50 */
            {0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u}, /* 0x60 */
            {0x80000000u, 0x00000000u, 0x00000000u, 0x80000000u}, /* 0x70 */
            {0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u}, /* 0x80 */
            {0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u}, /* 0x90 */
            {0x00000000u, 0x80000000u, 0x00000000u, 0x80000000u}, /* 0xa0 */
            {0x00000000u, 0x00000000u, 0x80000000u, 0x00000000u}, /* 0xb0 */
            {0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u}, /* 0xc0 */
            {0x00000000u, 0x80000000u, 0x00000000u, 0x00000000u}, /* 0xd0 */
        };
        bool ok;

        inv_sse_reset(m, before);
        fn();
        ok = test_regs_are(0x00ea60b0u, 0x00ea60b8u, 0x00ea60a8u) &&
            test_read_u32(TEST_FIX_ESP - 4u) == TEST_FIX_EBP &&
            test_read_u32(base - 4u) == 0xa5a5a5a5u;
        /* x86 default qNaN is 0xffc00000; ARM64 clears the sign bit (0x7fc00000). */
        for (unsigned i = 0u; ok && i < 16u; ++i) ok = (test_read_u32(CUR + 4u * i) & 0x7fffffffu) == 0x7fc00000u;
        for (unsigned i = 0u; ok && i < 64u; ++i) ok = test_read_u8(0x00ea5f70u + i) == 0x5au;
        for (unsigned i = 0u; ok && i < 14u * 4u; ++i) {
            ok = test_read_u32(base + 4u * i) == slots[i / 4u][i % 4u];
        }
        for (uint32_t a = base + 0xe0u; ok && a < TEST_FIX_ESP - 4u; ++a) {
            ok = test_read_u8(a) == 0xa5u;
        }
        if (!ok) {
            fprintf(stderr, "FAIL matrix_invert_sse inline\n");
            return 0;
        }
    }
    return 1;
}

/* Runs 0x283110 at the fixture ESP with outputs at 0x178000 / 0x178004. */
static void call_sincos_f32(uint32_t angle_bits, float *s, float *c)
{
    test_reset_regs(0x037fu);
    test_write_u32(TEST_FIX_ESP + 4u, angle_bits);
    test_write_u32(TEST_FIX_ESP + 8u, 0x00178000u);
    test_write_u32(TEST_FIX_ESP + 12u, 0x00178004u);
    recomp_game_math_lookup_manual(0x00283110u)();
    *s = test_read_f32(0x00178000u);
    *c = test_read_f32(0x00178004u);
}

static int test_sincos_f32(void)
{
    RecompFunction fn_pair = recomp_game_math_lookup_manual(0x00283230u);
    float s;
    float c;
    float s2;
    float c2;

    if (recomp_game_math_lookup_manual(0x00283110u) == NULL || fn_pair == NULL) return 0;

    /* Accuracy across several turns (the polynomial is the degree-7 Taylor
       series of sin(pi/2 * t), off by up to 1.6e-4), and odd/even symmetry
       bit for bit. */
    for (int i = -60; i <= 60; ++i) {
        const float angle = (float)i * 0.3713f;

        call_sincos_f32(test_f32_bits(angle), &s, &c);
        if (fabs((double)s - sin((double)angle)) > 2.5e-4 ||
            fabs((double)c - cos((double)angle)) > 2.5e-4) {
            fprintf(stderr, "FAIL sincos_f32 accuracy %g: %g %g\n", angle, s, c);
            return 0;
        }
        call_sincos_f32(test_f32_bits(-angle), &s2, &c2);
        if (test_f32_bits(s2) != (test_f32_bits(s) ^ 0x80000000u) || !test_same_f32_bits(c2, c)) {
            fprintf(stderr, "FAIL sincos_f32 symmetry %g\n", angle);
            return 0;
        }
    }

    /* Exact bits from a separate float32 model of the 0x283110 listing, at
       the quadrant boundaries (the angle pairs whose quarter-turn count
       rounds just below and at 1, 2 and 3) and a spread of other angles. */
    {
        static const struct { uint32_t angle, s, c; } golden[] = {
            {0x3f000000u, 0x3ef57743u, 0x3f60a8ecu}, /* 0.5 */
            {0x3f800000u, 0x3f576a77u, 0x3f0a513fu}, /* 1 */
            {0x3fc90fdau, 0x3f7ff5b8u, 0x80000000u}, /* pi/2 - ulp */
            {0x3fc90fdbu, 0x3f7ff5b9u, 0x80000000u}, /* pi/2 */
            {0x40490fdau, 0x34490fdbu, 0xbf7ff5b9u}, /* pi - ulp */
            {0x40490fdbu, 0x80000000u, 0xbf7ff5b9u}, /* pi */
            {0x4096cbe3u, 0xbf7ff5b8u, 0xb5490fdbu}, /* 3pi/2 - ulp */
            {0x4096cbe4u, 0xbf7ff5b9u, 0x00000000u}, /* 3pi/2 */
            {0x40c90fdbu, 0x00000000u, 0x3f7ff5b9u}, /* 2pi */
            {0xc0200000u, 0xbf193579u, 0xbf4d17a8u}, /* -2.5 */
            {0x41200000u, 0xbf0b44f5u, 0xbf56cd3bu}, /* 10 */
            {0x42c80000u, 0xbf01a14du, 0x3f5cc069u}, /* 100 */
            {0x447a2000u, 0x3f7ec427u, 0x3dc6fafbu}, /* 1000.5 */
        };

        for (unsigned i = 0u; i < sizeof golden / sizeof golden[0]; ++i) {
            call_sincos_f32(golden[i].angle, &s, &c);
            if (test_f32_bits(s) != golden[i].s || test_f32_bits(c) != golden[i].c) {
                fprintf(stderr, "FAIL sincos_f32 golden 0x%08x: 0x%08x 0x%08x\n",
                    golden[i].angle, test_f32_bits(s), test_f32_bits(c));
                return 0;
            }
        }
    }

    /* Sign words and saved registers. 2.0: second quadrant, cosine sign set;
       4.0: third quadrant, both set; -0.0: sine is -0. */
    {
        static const struct { uint32_t angle, sign_s, sign_c; } cases[] = {
            {0x00000000u, 0x00000000u, 0x00000000u},
            {0x80000000u, 0x80000000u, 0x00000000u},
            {0x40000000u, 0x00000000u, 0x80000000u},
            {0xc0000000u, 0x80000000u, 0x80000000u},
            {0x40800000u, 0x80000000u, 0x80000000u},
            {0x7fc00000u, 0x00000000u, 0x00000000u}, /* NaN: CVTT indefinite */
            {0xffc00000u, 0x80000000u, 0x00000000u},
            {0x501502f9u, 0x00000000u, 0x00000000u}, /* 1e10: out of range */
        };

        for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
            call_sincos_f32(cases[i].angle, &s, &c);
            if (!test_regs_are(cases[i].sign_s, 0x00178004u, cases[i].sign_c) ||
                test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_EBP ||
                test_read_u32(TEST_FIX_ESP - 8u) != TEST_FIX_EBX ||
                test_read_u32(TEST_FIX_ESP - 12u) != TEST_FIX_ESI ||
                test_read_u32(TEST_FIX_ESP - 16u) != TEST_FIX_EDI) {
                fprintf(stderr, "FAIL sincos_f32 registers case %u\n", i);
                return 0;
            }
        }
        call_sincos_f32(0x80000000u, &s, &c);
        if (test_f32_bits(s) != 0x80000000u) {
            fprintf(stderr, "FAIL sincos_f32 -0\n");
            return 0;
        }
        call_sincos_f32(0x7fc00000u, &s, &c);
        if (s == s || c == c) {
            fprintf(stderr, "FAIL sincos_f32 NaN\n");
            return 0;
        }
        call_sincos_f32(0x501502f9u, &s, &c);
        if (fabsf(s) <= 1.0f || fabsf(c) <= 1.0f) {
            fprintf(stderr, "FAIL sincos_f32 out of range: %g %g\n", s, c);
            return 0;
        }
    }

    /* sincos_f32_pair: the same bits through out[0], out[1]; its pushes and
       the callee's saved registers stay below ESP. */
    call_sincos_f32(test_f32_bits(2.5f), &s, &c);
    test_reset_regs(0x037fu);
    test_write_f32(TEST_FIX_ESP + 4u, 2.5f);
    test_write_u32(TEST_FIX_ESP + 8u, 0x00178010u);
    fn_pair();
    if (!test_regs_are(0x00000000u, 0x00178014u, 0x80000000u) ||
        !test_same_f32_bits(test_read_f32(0x00178010u), s) ||
        !test_same_f32_bits(test_read_f32(0x00178014u), c) ||
        test_read_u32(TEST_FIX_ESP - 4u) != 0x00178014u ||
        test_read_u32(TEST_FIX_ESP - 8u) != 0x00178010u ||
        !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 12u), 2.5f) ||
        test_read_u32(TEST_FIX_ESP - 16u) != 0x00283243u ||
        test_read_u32(TEST_FIX_ESP - 20u) != TEST_FIX_EBP ||
        test_read_u32(TEST_FIX_ESP - 24u) != TEST_FIX_EBX ||
        test_read_u32(TEST_FIX_ESP - 28u) != TEST_FIX_ESI ||
        test_read_u32(TEST_FIX_ESP - 32u) != TEST_FIX_EDI) {
        fprintf(stderr, "FAIL sincos_f32_pair\n");
        return 0;
    }
    return 1;
}

static int test_rotate_rad_and_sincos_u16_split(void)
{
    static const struct { uint32_t address, ret; unsigned a, b; } rotations[] = {
        {0x00285330u, 0x00285342u, 1u, 2u},
        {0x00285450u, 0x00285462u, 2u, 0u},
        {0x00285570u, 0x00285582u, 0u, 1u},
    };
    const float angle = 0.7f;
    float s;
    float c;
    float m[16];

    sample_matrix(m, 1.7f);
    call_sincos_f32(test_f32_bits(angle), &s, &c);
    for (unsigned i = 0u; i < 3u; ++i) {
        RecompFunction fn = recomp_game_math_lookup_manual(rotations[i].address);
        const unsigned ra = rotations[i].a, rb = rotations[i].b;
        const uint32_t e = TEST_FIX_ESP;
        float want[16];

        if (fn == NULL) return 0;
        memcpy(want, m, sizeof want);
        for (unsigned lane = 0u; lane < 4u; ++lane) {
            want[ra * 4u + lane] = c * m[ra * 4u + lane] + s * m[rb * 4u + lane];
            want[rb * 4u + lane] = c * m[rb * 4u + lane] - s * m[ra * 4u + lane];
        }
        test_reset_regs(0x037fu);
        test_write_vec(CUR, m, 16u);
        test_write_f32(e + 4u, angle);
        fn();
        if (!test_regs_are(0u, e - 4u, 0u) || !test_vec_bits_is(CUR, want, 16u) ||
            !test_same_f32_bits(test_read_f32(e - 0x04u), c) ||
            !test_same_f32_bits(test_read_f32(e - 0x08u), s) ||
            !test_same_f32_bits(test_read_f32(e - 0x0cu), s) ||
            !test_same_f32_bits(test_read_f32(e - 0x10u), c) ||
            test_read_u32(e - 0x14u) != e - 4u ||
            !test_same_f32_bits(test_read_f32(e - 0x18u), angle) ||
            test_read_u32(e - 0x1cu) != rotations[i].ret ||
            test_read_u32(e - 0x20u) != e - 4u || test_read_u32(e - 0x24u) != e - 8u ||
            !test_same_f32_bits(test_read_f32(e - 0x28u), angle) ||
            test_read_u32(e - 0x2cu) != 0x00283243u ||
            test_read_u32(e - 0x30u) != TEST_FIX_EBP || test_read_u32(e - 0x34u) != TEST_FIX_EBX ||
            test_read_u32(e - 0x38u) != TEST_FIX_ESI || test_read_u32(e - 0x3cu) != TEST_FIX_EDI) {
            fprintf(stderr, "FAIL matrix_stack_rotate_rad 0x%08x\n", rotations[i].address);
            return 0;
        }
    }

    /* sincos_u16_split: the angle's high bits are ignored and the cosine
       index wraps. */
    {
        RecompFunction fn = recomp_game_math_lookup_manual(0x002835e0u);

        if (fn == NULL) return 0;
        test_write_f32(0x00e65f68u + 0x0000u * 4u, 0.0f);
        test_write_f32(0x00e65f68u + 0x4000u * 4u, 1.0f);
        test_write_f32(0x00e65f68u + 0xc000u * 4u, -1.0f);
        test_reset_regs(0x037fu);
        test_write_u32(TEST_FIX_ESP + 4u, 0x0001c000u);
        test_write_u32(TEST_FIX_ESP + 8u, 0x00178100u);
        test_write_u32(TEST_FIX_ESP + 12u, 0x00178104u);
        fn();
        if (!test_regs_are(test_f32_bits(0.0f), 0x00178104u, 0u) ||
            test_read_f32(0x00178100u) != -1.0f || test_read_u32(0x00178104u) != 0u) {
            fprintf(stderr, "FAIL sincos_u16_split\n");
            return 0;
        }
        test_reset_regs(0x037fu);
        test_write_u32(TEST_FIX_ESP + 4u, 0u);
        test_write_u32(TEST_FIX_ESP + 8u, 0x00178100u);
        test_write_u32(TEST_FIX_ESP + 12u, 0x00178104u);
        fn();
        if (!test_regs_are(test_f32_bits(1.0f), 0x00178104u, 0x4000u) ||
            test_read_u32(0x00178100u) != 0u || test_read_f32(0x00178104u) != 1.0f) {
            fprintf(stderr, "FAIL sincos_u16_split zero\n");
            return 0;
        }
    }
    return 1;
}

static int run_suite(void)
{
    return test_render_fast_sqrt_and_rsqrt() &&
        test_render_vec3_lengths() &&
        test_render_copies() &&
        test_matrix_stack_load_store_push_pop() &&
        test_matrix_stack_translate_and_scale() &&
        test_matrix_stack_multiply_and_transform() &&
        test_matrix_stack_rigid_inverse() &&
        test_matrix_invert_sse() &&
        test_sincos_f32() &&
        test_rotate_rad_and_sincos_u16_split();
}

int main(void)
{
    return test_run_ram_modes(run_suite, "game_math_xform_test");
}
