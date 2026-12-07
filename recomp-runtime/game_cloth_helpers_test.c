/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for the cloth and rope helpers: game_fighter_mesh.c and
   game_fighter_rope.c (0x4bb60, 0x4bde0, 0x4df20, 0x4ed80). atan2 (0x2836c0)
   and vec3 scale-to-length (0x283b80) are mocked; every other guest call
   runs the bound function and is logged. */
#include "game_decomp_test_harness.h"

static uint32_t mock_calls[32];
static uint32_t mock_call_count;
static uint32_t mock_atan_angle;
/* 0x283b80 vec3 scale-to-length: its two arguments, ESP and ESI. */
static uint32_t mock_vscale_args[2];
static uint32_t mock_vscale_sp;
static uint32_t mock_vscale_esi;

void recomp_dispatch_indirect_site(
    uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    const uint32_t sp = recomp_runtime.registers.esp;
    RecompFunction fn;

    (void)saved_esp, (void)member, (void)line;
    if (mock_call_count < 32u) mock_calls[mock_call_count++] = address;
    switch (address) {
    case 0x002836c0u:
        /* atan2_u16(ex, ez) -> angle in EAX. */
        recomp_runtime.registers.eax = mock_atan_angle;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    case 0x00283b80u: {
        /* vec3 scale to length (arg1=vec, arg2=len): keep direction for test. */
        mock_vscale_args[0] = test_read_u32(sp + 4u);
        mock_vscale_args[1] = test_read_u32(sp + 8u);
        mock_vscale_sp = sp;
        mock_vscale_esi = recomp_runtime.registers.esi;
        recomp_runtime.registers.esp = sp + 4u;
        return;
    }
    }
    /* Bound callees run for real. */
    fn = test_lookup_decomp(address);
    if (fn == NULL) {
        fprintf(stderr, "unexpected guest call 0x%08x\n", address);
        abort();
    }
    fn();
}

#define A5 0xa5a5a5a5u

static RecompFunction cloth_fn(uint32_t address)
{
    RecompFunction fn = recomp_fighter_mesh_lookup_manual(address);
    if (fn == NULL) fn = recomp_fighter_rope_lookup_manual(address);
    return test_bound_fn(fn, address);
}

#define ALWAYS_PULL 0x00850348u

static void ref_pull(float q[3], const float p[3], float rest, bool always, float *dist)
{
    const float dz = q[2] - p[2], dy = q[1] - p[1], dx = q[0] - p[0];
    float denom;
    float scale;

    *dist = test_ref_fast_sqrt((dz * dz + dy * dy) + dx * dx);
    if (!always && !(*dist > rest)) return;
    denom = *dist == 0.0f ? 1.0f : *dist;
    scale = (denom - rest) / denom;
    q[0] = q[0] - scale * dx;
    q[1] = q[1] - scale * dy;
    q[2] = q[2] - scale * dz;
}

static int test_cloth_point_distance_pull(void)
{
    RecompFunction fn = cloth_fn(0x0004bb60u);
    const uint32_t q = 0x001a2000u, p = 0x001a2010u;
    static const struct { float q[3], p[3], rest; uint32_t always; } cases[] = {
        {{1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 2.0f, 0u},          /* within */
        {{1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 2.0f, 0x00ab0000u}, /* always */
        {{3.0f, 4.0f, 0.0f}, {0.0f, 0.0f, 0.0f}, 2.5f, 0u},          /* stretched */
        {{1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f}, 2.0f, 1u},          /* zero length */
        {{-0.3f, 2.2f, 5.1f}, {0.4f, -1.0f, 2.0f}, 1.25f, 0u},
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const float *pv = cases[i].p;
        float want[3];
        float dist;

        memcpy(want, cases[i].q, sizeof want);
        ref_pull(want, pv, cases[i].rest, cases[i].always != 0u, &dist);
        test_reset_regs(0x037fu);
        test_write_u32(ALWAYS_PULL, cases[i].always);
        test_write_vec(q, cases[i].q, 3u);
        test_write_vec(p, pv, 3u);
        test_write_u32(TEST_FIX_ESP + 4u, q);
        test_write_u32(TEST_FIX_ESP + 8u, p);
        test_write_f32(TEST_FIX_ESP + 12u, cases[i].rest);
        const bool pulled = cases[i].always != 0u || dist > cases[i].rest;
        const uint32_t want_eax = pulled
            ? ((cases[i].always & 0xffff00ffu) | ((dist == 0.0f ? 0x42u : 0x02u) << 8))
            : cases[i].always;

        fn();
        if (!test_regs_are(want_eax, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !test_vec_bits_is(q, want, 3u) ||
            !test_vec_bits_is(p, pv, 3u) ||
            test_read_u32(TEST_FIX_ESP - 0x0cu) != TEST_FIX_ESI ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 4u), cases[i].q[2] - pv[2]) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 8u), cases[i].q[1] - pv[1]) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 8u), cases[i].q[0] - pv[0]) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 4u), dist) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x10u), dist) ||
            test_read_u32(TEST_FIX_ESP - 0x14u) != 0x0004bbc2u ||
            test_read_u32(TEST_FIX_ESP - 0x18u) != TEST_FIX_EBP ||
            test_read_f32(TEST_FIX_ESP + 12u) != cases[i].rest ||
            recomp_runtime.fpu_top != 0u ||
            !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)dist)) {
            fprintf(stderr, "FAIL cloth_point_distance_pull case %u\n", i);
            test_write_u32(ALWAYS_PULL, 0u);
            return 0;
        }
    }
    test_write_u32(ALWAYS_PULL, 0u);
    return 1;
}

/* Pass 2's symmetric half pull, in the original's load/store order. */
static void ref_pair(float *a, float *b, float rest, bool always, float *dist)
{
    const float dz = b[2] - a[2], dy = b[1] - a[1], dx = b[0] - a[0];
    float denom, scale, sx, sy, sz, ay, ax, az;

    *dist = test_ref_fast_sqrt((dz * dz + dy * dy) + dx * dx);
    if (!always && !(*dist > rest)) return;
    denom = *dist == 0.0f ? 1.0f : *dist;
    scale = ((denom - rest) / denom) * 0.5f;
    sx = scale * dx;
    b[0] = b[0] - sx;
    sy = scale * dy;
    sz = scale * dz;
    b[1] = b[1] - sy;
    b[2] = b[2] - sz;
    ay = sy + a[1];
    ax = a[0];
    a[1] = ay;
    az = a[2];
    a[0] = ax + sx;
    a[2] = az + sz;
}

#define CLOTH_GRID 0x001a3000u

static void cloth_node(unsigned i, const float p[3], float weight)
{
    test_write_vec(CLOTH_GRID + i * 0x40u, p, 3u);
    test_write_f32(CLOTH_GRID + i * 0x40u + 0x20u, weight);
}

static void cloth_pass_call(RecompFunction fn, uint32_t grid, int32_t stride,
    int32_t count, float rest, uint32_t always)
{
    test_reset_regs(0x037fu);
    test_write_u32(ALWAYS_PULL, always);
    test_write_u32(TEST_FIX_ESP + 4u, grid);
    test_write_u32(TEST_FIX_ESP + 8u, (uint32_t)stride);
    test_write_u32(TEST_FIX_ESP + 12u, (uint32_t)count);
    test_write_f32(TEST_FIX_ESP + 16u, rest);
    fn();
}

static bool cloth_pass_saved(uint32_t grid)
{
    return test_read_u32(TEST_FIX_ESP - 0x0cu) == TEST_FIX_EBX &&
        test_read_u32(TEST_FIX_ESP - 0x10u) == TEST_FIX_EBP &&
        test_read_u32(TEST_FIX_ESP - 0x14u) == TEST_FIX_ESI &&
        test_read_u32(TEST_FIX_ESP - 0x18u) == TEST_FIX_EDI &&
        (grid == 0u || test_read_u32(TEST_FIX_ESP - 8u) == grid);
}

static int test_cloth_grid_distance_pass(void)
{
    RecompFunction fn = cloth_fn(0x0004ed80u);
    float n[4][3];
    float dist;

    if (fn == NULL) return 0;

    /* count <= 0 keeps EAX. */
    for (int32_t count = 0; count >= -1; --count) {
        cloth_pass_call(fn, CLOTH_GRID, 1, count, 1.0f, 0u);
        if (!test_regs_are(TEST_FIX_EAX, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !cloth_pass_saved(CLOTH_GRID) ||
            test_read_u32(TEST_FIX_ESP + 4u) != CLOTH_GRID) {
            fprintf(stderr, "FAIL cloth_grid_distance_pass count %d\n", (int)count);
            return 0;
        }
    }

    /* Pass 1: node 0 pinned; node 1 pulled, node 2 pinned (skipped), node 3
       has a NaN weight, which counts as unpinned. Pass 2 never runs. */
    {
        static const float start[4][3] = {
            {0.0f, 0.0f, 0.0f}, {3.0f, 4.0f, 0.0f}, {9.0f, 9.0f, 9.0f}, {9.0f, 8.5f, 15.0f},
        };
        float last_dist;

        memcpy(n, start, sizeof n);
        ref_pull(n[1], n[0], 2.5f, true, &dist);
        ref_pull(n[3], n[2], 2.5f, true, &last_dist);
        cloth_node(0u, start[0], 900.0f);
        cloth_node(1u, start[1], 0.0f);
        cloth_node(2u, start[2], 1000.0f);
        cloth_node(3u, start[3], NAN);
        cloth_pass_call(fn, CLOTH_GRID, 1, 3, 2.5f, 0x55u);
        if (!test_regs_are(0u, CLOTH_GRID + 0xc0u, TEST_FIX_EDX) || !cloth_pass_saved(CLOTH_GRID) ||
            !test_vec_bits_is(CLOTH_GRID, n[0], 3u) ||
            !test_vec_bits_is(CLOTH_GRID + 0x40u, n[1], 3u) ||
            !test_vec_bits_is(CLOTH_GRID + 0x80u, n[2], 3u) ||
            !test_vec_bits_is(CLOTH_GRID + 0xc0u, n[3], 3u) ||
            test_read_u32(TEST_FIX_ESP + 4u) != 0u ||
            test_read_u32(TEST_FIX_ESP - 0x1cu) != test_f32_bits(2.5f) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x20u), start[3][0] - start[2][0]) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x24u), last_dist) ||
            test_read_u32(TEST_FIX_ESP - 0x28u) != 0x0004ede7u ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x2cu), start[3][2] - start[2][2]) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x30u), start[3][1] - start[2][1]) ||
            test_read_u32(TEST_FIX_ESP - 0x34u) != 0x40u ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x38u), last_dist) ||
            test_read_u32(TEST_FIX_ESP - 0x3cu) != 0x0004bbc2u ||
            test_read_u32(TEST_FIX_ESP - 0x40u) != 3u ||
            recomp_runtime.fpu_top != 0u) {
            fprintf(stderr, "FAIL cloth_grid_distance_pass pinned\n");
            test_write_u32(ALWAYS_PULL, 0u);
            return 0;
        }
    }

    /* Pass 2 with stride +1 and -1, the flag clear (the close pair stays)
       and set (every pair moves). */
    for (unsigned variant = 0u; variant < 4u; ++variant) {
        static const float start[3][3] = {
            {0.0f, 0.0f, 0.0f}, {3.0f, 4.0f, 0.0f}, {1.8f, 2.4f, 0.5f},
        };
        const bool always = (variant & 1u) != 0u;
        const bool down = (variant & 2u) != 0u;
        /* Nodes in visiting order; with stride -1 they sit high to low. */
        const unsigned slot[3] = {down ? 2u : 0u, 1u, down ? 0u : 2u};
        const uint32_t flag = always ? 0x00000007u : 0u;
        float last_dist;

        memcpy(n, start, sizeof start);
        ref_pair(n[0], n[1], 1.0f, always, &dist);
        ref_pair(n[1], n[2], 1.0f, always, &last_dist);
        for (unsigned k = 0u; k < 3u; ++k) cloth_node(slot[k], start[k], 0.0f);
        cloth_pass_call(fn, CLOTH_GRID + slot[0] * 0x40u, down ? -1 : 1, 2, 1.0f, flag);
        const bool last_pulled = always || last_dist > 1.0f;
        const uint32_t want_eax = last_pulled
            ? ((flag & 0xffff00ffu) | ((last_dist == 0.0f ? 0x42u : 0x02u) << 8))
            : flag;
        if (!test_regs_are(want_eax, TEST_FIX_ECX, TEST_FIX_EDX) || !cloth_pass_saved(0u) ||
            !test_vec_bits_is(CLOTH_GRID + slot[0] * 0x40u, n[0], 3u) ||
            !test_vec_bits_is(CLOTH_GRID + slot[1] * 0x40u, n[1], 3u) ||
            !test_vec_bits_is(CLOTH_GRID + slot[2] * 0x40u, n[2], 3u) ||
            (!always && !test_vec_bits_is(CLOTH_GRID + slot[2] * 0x40u, start[2], 3u)) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 4u), last_dist) ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x1cu), last_dist) ||
            test_read_u32(TEST_FIX_ESP - 0x20u) != 0x0004ee6bu ||
            test_read_u32(TEST_FIX_ESP - 0x24u) != 1u ||
            recomp_runtime.fpu_top != 0u) {
            fprintf(stderr, "FAIL cloth_grid_distance_pass pass 2 variant %u\n", variant);
            test_write_u32(ALWAYS_PULL, 0u);
            return 0;
        }
    }

    /* Stride 0: the pair is one node, and its -0 components come back +0
       through the in-place loads and stores. */
    {
        const float neg[3] = {-0.0f, -0.0f, -0.0f};
        const float pos[3] = {0.0f, 0.0f, 0.0f};

        cloth_node(0u, neg, 0.0f);
        cloth_pass_call(fn, CLOTH_GRID, 0, 1, 2.0f, 7u);
        if (!test_regs_are(0x00004207u, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !test_vec_bits_is(CLOTH_GRID, pos, 3u) ||
            test_read_u32(TEST_FIX_ESP + 4u) != 0u) {
            fprintf(stderr, "FAIL cloth_grid_distance_pass stride 0\n");
            test_write_u32(ALWAYS_PULL, 0u);
            return 0;
        }
    }
    test_write_u32(ALWAYS_PULL, 0u);
    return 1;
}

static int test_fighter_segment_keep_above_floor(void)
{
    RecompFunction fn = cloth_fn(0x0004bde0u);
    const uint32_t v = 0x001a4000u;
    static const struct {
        float v[3], base, floor, len, want[3];
        bool call;
    } cases[] = {
        {{1.0f, 5.0f, 0.0f}, 10.0f, 0.0f, 2.0f, {1.0f, 2.0f, 0.0f}, false},  /* clamp up */
        {{1.0f, -5.0f, 0.0f}, 10.0f, 0.0f, 2.0f, {1.0f, -2.0f, 0.0f}, false}, /* clamp down */
        {{1.0f, -1.0f, 1.0f}, 0.0f, 5.0f, 2.0f, {0.0f, 2.0f, 0.0f}, false},   /* rise > len */
        {{3.0f, -2.0f, 4.0f}, 0.0f, 1.0f, 2.0f, {3.0f, 1.0f, 4.0f}, true},
        {{0.0f, -2.0f, 0.0f}, 0.0f, 2.0f, 2.0f, {1.0f, 2.0f, 0.0f}, true},    /* x, z zero */
    };

    if (fn == NULL) return 0;
    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const float len = cases[i].len;
        const float y = cases[i].v[1] > len ? len :
            (0.0f - len) > cases[i].v[1] ? 0.0f - len : cases[i].v[1];
        const bool below = cases[i].floor > cases[i].base + y;
        const float rise = cases[i].floor - cases[i].base;
        float spread = len * len - rise * rise;
        float root;
        uint32_t eax = TEST_FIX_EAX;

        if (!(spread > 0.0f)) spread = 0.0f - spread;
        root = test_ref_fast_sqrt(spread);
        if (cases[i].call) {
            eax = test_with_ah(test_f32_bits(spread), spread == 0.0f ? 0x42u : 0x02u);
        }
        mock_call_count = 0u;
        mock_vscale_sp = 0u;
        test_reset_regs(0x037fu);
        test_write_vec(v, cases[i].v, 3u);
        test_write_u32(TEST_FIX_ESP + 4u, v);
        test_write_f32(TEST_FIX_ESP + 8u, cases[i].base);
        test_write_f32(TEST_FIX_ESP + 12u, cases[i].floor);
        test_write_f32(TEST_FIX_ESP + 16u, len);
        fn();
        if (!test_regs_are(eax, TEST_FIX_ECX, TEST_FIX_EDX) ||
            !test_vec_bits_is(v, cases[i].want, 3u) ||
            test_read_u32(TEST_FIX_ESP - 4u) != TEST_FIX_ESI ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 16u), below ? rise : len) ||
            mock_call_count != (cases[i].call ? 1u : 0u)) {
            fprintf(stderr, "FAIL fighter_segment_keep_above_floor case %u\n", i);
            return 0;
        }
        if (cases[i].call &&
            (mock_calls[0] != 0x00283b80u || mock_vscale_sp != TEST_FIX_ESP - 0x10u ||
             mock_vscale_args[0] != v || mock_vscale_args[1] != test_f32_bits(root) ||
             mock_vscale_esi != v ||
             !test_same_f32_bits(test_read_f32(TEST_FIX_ESP + 4u), spread) ||
             !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 8u), root) ||
             test_read_u32(TEST_FIX_ESP - 0x0cu) != v ||
             test_read_u32(TEST_FIX_ESP - 0x10u) != 0x0004bebau ||
             recomp_runtime.fpu_top != 0u ||
             !test_same_f64_bits(recomp_runtime.fpu_stack[7], (double)root))) {
            fprintf(stderr, "FAIL fighter_segment_keep_above_floor call case %u\n", i);
            return 0;
        }
        if (!cases[i].call &&
            (test_read_u32(TEST_FIX_ESP + 4u) != v || test_read_u32(TEST_FIX_ESP - 8u) != A5)) {
            fprintf(stderr, "FAIL fighter_segment_keep_above_floor frame case %u\n", i);
            return 0;
        }
    }
    return 1;
}

static int test_cloth_twist_limit(void)
{
    RecompFunction fn = cloth_fn(0x0004df20u);
    const uint32_t cfg = 0x001a5000u, base = 0x001a5020u, out = 0x001a5030u;
    const uint32_t sin_table = 0x00e65f68u;
    /* {kind, centre_a 0, centre_b 0, max_twist 0x1000, radius 1, max 4}:
       at angle 0 the circle point is (1, 0) and the span is 3. */
    static const uint32_t first_of[3] = {2u, 0u, 0u};
    static const uint32_t second_of[3] = {1u, 2u, 1u};

    if (fn == NULL) return 0;
    test_write_f32(sin_table + 0x0000u * 4u, 0.0f);
    test_write_f32(sin_table + 0x4000u * 4u, 1.0f);
    test_write_f32(sin_table + 0xf800u * 4u, -0.25f);
    test_write_f32(sin_table + 0x3800u * 4u, 0.75f);
    test_write_f32(sin_table + 0x0800u * 4u, 0.25f);
    test_write_f32(sin_table + 0x4800u * 4u, 0.75f);

    /* atan2 is mocked to a set angle; sin_u16 / cos_u16 run for real. */
    static const struct {
        uint32_t kind, atan;
        float out_first, out_second, base_first, base_second;
        float ex, ez;        /* after any rotation */
        bool rotated, scaled;
        unsigned calls;
    } cases[] = {
        {2u, 0x0800u, 2.0f, 0.5f, 0.0f, 0.0f, 1.0f, 0.5f, false, false, 3u},
        {0u, 0x0000u, 5.0f, 4.0f, 0.5f, -0.5f, 4.5f, 3.5f, false, true, 3u},
        {1u, 0x0000u, 5.0f, 4.0f, 0.5f, -0.5f, 4.5f, 3.5f, false, true, 3u},
        {2u, 0x0000u, 5.0f, 4.0f, 0.5f, -0.5f, 4.5f, 3.5f, false, true, 3u},
        /* +0x800 past the limit: twist -0x800, cos 0.75, sin -0.25. */
        {2u, 0x1800u, 2.0f, 0.5f, 0.0f, 0.0f, 0.875f, 0.125f, true, false, 7u},
        /* -0x800 past it: twist +0x800, cos 0.75, sin 0.25. */
        {2u, 0xe800u, 2.0f, 0.5f, 0.0f, 0.0f, 0.625f, 0.625f, true, false, 7u},
    };
    static const uint32_t rotate_calls[7] = {
        0x002835c0u, 0x002835b0u, 0x002836c0u,
        0x002835c0u, 0x002835b0u, 0x002835b0u, 0x002835c0u,
    };

    for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
        const uint32_t first = first_of[cases[i].kind];
        const uint32_t second = second_of[cases[i].kind];
        const uint32_t third = 3u - first - second;
        const float span = 3.0f;
        float length;
        float x = cases[i].ex, z = cases[i].ez;
        float b[3] = {7.0f, 7.0f, 7.0f};
        float o[3] = {9.0f, 9.0f, 9.0f};
        float want[3];
        bool changed;
        uint32_t eax;

        length = test_ref_fast_sqrt(z * z + x * x);
        b[first] = cases[i].base_first;
        b[second] = cases[i].base_second;
        o[first] = cases[i].out_first;
        o[second] = cases[i].out_second;
        memcpy(want, o, sizeof want);
        if (length > span) {
            const float scale = span / length;

            x = scale * x;
            z = scale * z;
        }
        changed = cases[i].rotated || cases[i].scaled;
        if (changed) {
            want[first] = (x - b[first]) + 1.0f;
            want[second] = (z - b[second]) + 0.0f;
        }
        eax = changed ? out : 0u;

        test_reset_regs(0x037fu);
        test_write_u32(cfg + 0x00u, cases[i].kind);
        test_write_f32(cfg + 0x04u, 0.0f);
        test_write_f32(cfg + 0x08u, 0.0f);
        test_write_u32(cfg + 0x0cu, 0x1000u);
        test_write_f32(cfg + 0x10u, 1.0f);
        test_write_f32(cfg + 0x14u, 4.0f);
        test_write_vec(base, b, 3u);
        test_write_vec(out, o, 3u);
        test_write_u32(TEST_FIX_ESP + 4u, cfg);
        test_write_u32(TEST_FIX_ESP + 8u, 0u);
        test_write_u32(TEST_FIX_ESP + 12u, base);
        test_write_u32(TEST_FIX_ESP + 16u, out);
        mock_atan_angle = cases[i].atan;
        mock_call_count = 0u;
        fn();
        if (recomp_runtime.registers.eax != eax ||
            recomp_runtime.registers.esp != TEST_FIX_ESP + 4u ||
            recomp_runtime.registers.ebx != TEST_FIX_EBX ||
            recomp_runtime.registers.esi != TEST_FIX_ESI ||
            recomp_runtime.registers.edi != TEST_FIX_EDI ||
            recomp_runtime.registers.ebp != TEST_FIX_EBP ||
            !test_vec_bits_is(out, want, 3u) || test_read_f32(out + third * 4u) != 9.0f ||
            test_read_f32(TEST_FIX_ESP - 0x0cu) != 1.0f ||
            test_read_f32(TEST_FIX_ESP - 8u) != 0.0f ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 4u), length) ||
            test_read_u32(TEST_FIX_ESP - 0x10u) != (cases[i].rotated ? 1u : 0u) ||
            test_read_u32(TEST_FIX_ESP - 0x14u) != second ||
            test_read_u32(TEST_FIX_ESP - 0x18u) != TEST_FIX_EBP ||
            test_read_u32(TEST_FIX_ESP - 0x1cu) != TEST_FIX_ESI ||
            test_read_u32(TEST_FIX_ESP - 0x20u) != TEST_FIX_EBX ||
            test_read_u32(TEST_FIX_ESP - 0x24u) != TEST_FIX_EDI ||
            !test_same_f32_bits(test_read_f32(TEST_FIX_ESP - 0x28u), length) ||
            test_read_u32(TEST_FIX_ESP - 0x2cu) != 0x0004e068u ||
            test_read_u32(TEST_FIX_ESP - 0x30u) != first ||
            mock_call_count != cases[i].calls ||
            recomp_runtime.fpu_top != 0u) {
            fprintf(stderr, "FAIL cloth_twist_limit case %u: eax=0x%08x\n",
                i, recomp_runtime.registers.eax);
            return 0;
        }
        if (memcmp(mock_calls, rotate_calls, cases[i].calls * sizeof rotate_calls[0]) != 0) {
            fprintf(stderr, "FAIL cloth_twist_limit call order case %u\n", i);
            return 0;
        }
        /* Unchanged: ECX keeps the ez bits from the atan2 call (the mock
           leaves it), EDX = -max_twist; changed: ECX = base, EDX = second. */
        if (changed ? (recomp_runtime.registers.ecx != base ||
                       recomp_runtime.registers.edx != second)
                    : (recomp_runtime.registers.ecx != test_f32_bits(cases[i].ez) ||
                       recomp_runtime.registers.edx != 0xfffff000u ||
                       test_read_u32(TEST_FIX_ESP - 0x34u) != test_f32_bits(cases[i].ez) ||
                       test_read_u32(TEST_FIX_ESP - 0x38u) != 0x0004dfc2u)) {
            fprintf(stderr, "FAIL cloth_twist_limit exit registers case %u\n", i);
            return 0;
        }
    }
    return 1;
}

static int run_suite(void)
{
    return test_cloth_point_distance_pull() &&
        test_cloth_grid_distance_pass() &&
        test_fighter_segment_keep_above_floor() &&
        test_cloth_twist_limit();
}

int main(void)
{
    return test_run_ram_modes(run_suite, "game_cloth_helpers_test");
}
