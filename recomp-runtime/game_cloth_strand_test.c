/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for 0x51f20 fighter_cloth_strand_update in
   game_fighter_cloth.c.

   Guest calls go through recomp_dispatch_indirect_site, which logs every call
   (target, ESP, return address, registers and stack arguments). Unbound
   callees are mocked; bound matrix, math and shape callees run for real. */
#include "game_decomp_test_harness.h"

#define ROOTS 0x0084a348u
#define VECTORS 0x0084a508u
#define REST 0x0084a6c8u

static float mock_wind[3], mock_ground;
static uint32_t mock_vb_base, mock_atan2_value;
static int mock_atan2;

void recomp_dispatch_indirect_site(
    uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t sp = r->esp;
    (void)saved_esp;
    (void)member;
    (void)line;

    test_log_call(address);
    switch (address) {
    case 0x0026bb80u: /* wind sample (out, delay, position) */
        test_write_f32(test_read_u32(sp + 4u), mock_wind[0]);
        test_write_f32(test_read_u32(sp + 4u) + 4u, mock_wind[1]);
        test_write_f32(test_read_u32(sp + 4u) + 8u, mock_wind[2]);
        break;
    case 0x00146920u: /* stage ground height -> st(0) */
        test_x87_push((double)mock_ground);
        break;
    case 0x00346190u: /* vertex buffer lock */
        r->eax = mock_vb_base;
        break;
    case 0x0004bfe0u: case 0x0004df20u: case 0x0004fd00u: case 0x00050940u:
    case 0x00050a50u: case 0x00288aa0u:
        break;
    default:
        if (address == 0x002836c0u && mock_atan2) {
            r->eax = mock_atan2_value;
            break;
        }
        {
            RecompFunction fn = test_lookup_decomp(address);
            if (fn == NULL) {
                fprintf(stderr, "unexpected guest call 0x%08x\n", address);
                abort();
            }
            fn();
            return;
        }
    }
    r->esp = sp + 4u;
}

static void reset_mocks(void)
{
    mock_wind[0] = mock_wind[1] = mock_wind[2] = 0.0f;
    mock_ground = -100.0f;
    mock_vb_base = 0u;
    mock_atan2 = 0;
    mock_atan2_value = 0u;
}

/* ------------------------------------------------------------------ */
/* 0x51f20 fighter_cloth_strand_update                                 */
/* ------------------------------------------------------------------ */

#define ST_STRAND (TEST_SIM_DATA + 0x2000u)
#define ST_SEGS (TEST_SIM_DATA + 0x2200u)
#define ST_ROOTPOS (TEST_SIM_DATA + 0x2400u)
#define ST_RELAX (TEST_SIM_DATA + 0x2500u)
#define ST_OBJ (TEST_SIM_DATA + 0x2600u)
#define ST_OBJTAB (TEST_SIM_DATA + 0x2700u)
#define ST_OFFS (TEST_SIM_DATA + 0x2800u)
#define ST_YAW (TEST_SIM_DATA + 0x2900u)
#define ST_VB (TEST_SIM_DATA + 0x2a00u)
#define ST_TABLES (TEST_SIM_DATA + 0x3000u)
#define ST_SP (((TEST_SIM_STACK - 4u) & 0xfffffff0u) - 0x180u)

static uint32_t st_table(unsigned i) { return ST_TABLES + i * 0x100u; }

static void strand_setup(uint32_t strand, unsigned n, unsigned substeps, int closed,
    unsigned fwd, uint32_t flags)
{
    test_fill(strand, 0u, 0x7cu);
    test_write_u8(strand, closed ? 0u : 1u);
    test_write_u8(strand + 3u, 1u);
    test_write_u8(strand + 5u, (uint8_t)n);
    test_write_u8(strand + 6u, (uint8_t)substeps);
    test_write_u8(strand + 7u, (uint8_t)fwd);
    test_write_u8(strand + 8u, 0xeeu);
    test_write_u8(strand + 9u, 0xeeu);
    test_write_u32(strand + 0x0cu, flags);
    test_write_f32(strand + 0x28u, 1.0f);
    test_write_f32(strand + 0x34u, 100.0f);
    test_write_u32(strand + 0x48u, ST_SEGS);
    test_write_u32(strand + 0x4cu, ST_RELAX);
    test_write_u32(strand + 0x50u, ST_ROOTPOS);
    test_write_u32(strand + 0x60u, ST_OFFS);
    test_fill(ST_SEGS, 0u, 0x1cu * 6u);
    test_fill(ST_TABLES, 0u, 0x100u * 6u);
    for (unsigned i = 0u; i < 6u; ++i) {
        const uint32_t seg = ST_SEGS + 0x1cu * i;
        test_write_f32(seg + 4u, -1.0f);
        test_write_u32(seg + 0x10u, 0x1000u + i);
        test_write_u32(seg + 0x14u, st_table(i));
        test_write_f32(seg + 0x18u, 1.0f);
        test_write_vec4(ST_ROOTPOS + 16u * i, (float)i, 0.0f, 0.0f, 1.0f);
        test_write_f32(st_table(i), (float)i);
    }
    for (unsigned i = 0u; i < 4u; ++i) test_write_f32(ST_RELAX + 4u * i, 100.0f);
    test_write_u32(0x0080b7a4u, ST_OBJTAB);
    test_write_u32(ST_OBJTAB, ST_OBJ);
    test_fill(ROOTS, 0u, 0x540u);
}

static void strand_call(int32_t count)
{
    test_sim_run(0x00051f20u, TEST_SIM_STACK, (const uint32_t[]){ ST_STRAND, (uint32_t)count }, 2u);
}

static void strand_run(int32_t count)
{
    test_sim_enter();
    strand_call(count);
}

static int strand_frame_ok(int32_t count)
{
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK),
        "callee-saved esp=0x%x", recomp_runtime.registers.esp);
    TEST_CHECK(test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_EBP &&
        test_read_u32(ST_SP + 0x180u - 0x178u) == TEST_SIM_EBX &&
        test_read_u32(ST_SP + 4u) == TEST_SIM_ESI && test_read_u32(ST_SP) == TEST_SIM_EDI,
        "saves");
    TEST_CHECK(test_read_u32(0x00850350u) == 0x0084a888u, "skin matrix stack");
    TEST_CHECK(test_read_u32(ST_SP + 0x98u) == ST_STRAND &&
        test_read_u32(ST_SP + 0xa0u) == (uint32_t)count, "args copy");
    TEST_CHECK(test_read_u32(ST_SP + 0x58u) == 0u || count > 0, "+0x58");
    TEST_CHECK(count > 0 || test_read_u8(ST_SP + 0x33u) == 0u, "+0x33");
    return 1;
}

static int test_strand_empty(void)
{
    static const int32_t counts[] = { 0, -2 };
    for (unsigned i = 0u; i < 2u; ++i) {
        strand_setup(ST_STRAND, 3u, 1u, 0, 1u, 0u);
        test_write_u32(0x008504ecu, 0u);
        strand_run(counts[i]);
        if (!strand_frame_ok(counts[i])) return 0;
        TEST_CHECK(test_ncalls == 0u, "calls");
        TEST_CHECK(recomp_runtime.registers.eax == (uint32_t)counts[i] &&
            recomp_runtime.registers.edx == 0x000000ffu &&
            recomp_runtime.registers.ecx == TEST_SIM_ECX,
            "regs eax=0x%x edx=0x%x", recomp_runtime.registers.eax, recomp_runtime.registers.edx);
        TEST_CHECK(test_read_u32(ST_SP + 0x78u) == 0u &&
            test_read_u32(TEST_SIM_STACK + 8u) == (uint32_t)counts[i], "slots");
        TEST_CHECK(test_read_u8(ST_STRAND + 8u) == 0xeeu, "strand touched");
    }
    return 1;
}

static int test_strand_suspended_and_alt_gate(void)
{
    /* Tasks suspended: the always-pull flag and the per-strand slots are
       written, then only the model draw runs. */
    strand_setup(ST_STRAND, 3u, 1u, 0, 1u, 0x10u);
    test_write_f32(ST_STRAND + 0x14u, 0.5f);
    test_write_u8(0x008783c9u, 1u);
    test_write_u32(0x008504ecu, 0u);
    test_write_u32(0x00850348u, 0x12345678u);
    strand_run(1);
    test_write_u8(0x008783c9u, 0u);
    if (!strand_frame_ok(1)) return 0;
    TEST_CHECK(test_read_u32(0x00850348u) == 1u, "always pull");
    TEST_CHECK(test_read_u32(ST_SP + 0x28u) == TEST_SIM_FWD_PAL &&
        test_read_u32(ST_SP + 0x18u) == ST_OBJ &&
        test_read_f32(ST_SP + 0xb0u) == 0.25f, "strand slots");
    TEST_CHECK(test_read_u8(ST_STRAND + 8u) == 0xeeu, "simulated");
    TEST_CHECK(test_read_u32(TEST_SIM_STACK + 8u) == 0u &&
        test_read_u32(TEST_SIM_STACK + 4u) == ST_STRAND + 0x7cu,
        "arguments stepped");
    TEST_CHECK(test_ncalls == 2u, "calls %u", test_ncalls);
    TEST_CHECK(test_calls[0].addr == 0x00283ea0u && test_calls[0].ret == 0x00053589u &&
        test_calls[0].ecx == TEST_SIM_FWD_PAL, "matrix load");
    TEST_CHECK(test_calls[1].addr == 0x00288aa0u && test_calls[1].ret == 0x00053590u &&
        test_calls[1].ecx == ST_OBJ && test_calls[1].esp == ST_SP - 4u, "model draw");
    TEST_CHECK(recomp_runtime.registers.eax == 0u &&
        recomp_runtime.registers.edx == TEST_SIM_FWD_PAL, "exit regs");

    /* Bone 0x80 without the alternate matrices: the strand is skipped,
       then drawn with the shared forward matrix. */
    strand_setup(ST_STRAND, 3u, 1u, 0, 1u, 0x10u);
    test_write_u8(ST_STRAND + 2u, 0x80u);
    test_write_u8(0x008503e4u, 0u);
    test_write_u32(0x00850348u, 0x12345678u);
    strand_run(1);
    if (!strand_frame_ok(1)) return 0;
    TEST_CHECK(test_read_u32(0x00850348u) == 0x12345678u, "always pull written");
    TEST_CHECK(test_count_calls(0x0026bb80u) == 0u, "wind sampled");
    TEST_CHECK(test_ncalls == 3u && test_calls[0].addr == 0x00050940u &&
        test_calls[0].ret == 0x00053567u && test_calls[0].arg[0] == ST_STRAND &&
        test_calls[0].arg[1] == ST_OBJ, "skin");
    TEST_CHECK(test_calls[1].addr == 0x00283ea0u && test_calls[1].ecx == TEST_SIM_AXIS_FWD,
        "bone 0x80 matrix");

    /* With the alternate matrices it runs (no substeps: wind and floor only). */
    strand_setup(ST_STRAND, 3u, 0u, 0, 1u, 0u);
    test_write_u8(ST_STRAND + 2u, 0x80u);
    test_write_u8(0x008503e4u, 1u);
    strand_run(1);
    test_write_u8(0x008503e4u, 0u);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_read_u32(0x00850348u) == 0u,
        "alt run");
    TEST_CHECK(test_count_calls(0x0026bb80u) == 1u && test_count_calls(0x00146920u) == 1u,
        "alt wind/floor");
    TEST_CHECK(test_read_u32(ST_SP + 0x28u) != TEST_SIM_AXIS_FWD, "floor overwrote matrix slot");
    return 1;
}

static int test_strand_no_substeps_and_draw_variants(void)
{
    const uint32_t s1 = ST_STRAND + 0x7cu;

    strand_setup(ST_STRAND, 2u, 0u, 0, 1u, 0u);
    test_write_u8(ST_STRAND + 4u, 0xffu);
    /* The second strand: alternate skinning, a chain, no model draw. */
    memcpy(recomp_memory(s1, 0x7cu), recomp_memory(ST_STRAND, 0x7cu), 0x7cu);
    test_write_u8(s1 + 3u, 0u);
    test_write_u8(s1 + 4u, 0u);
    test_write_u32(s1 + 0x0cu, 0x100u);
    test_write_u32(s1 + 0x68u, 0x00abc000u);
    test_write_u32(s1 + 0x5cu, 0x00def000u);
    test_write_f32(ST_STRAND + 0x30u, 2.0f);
    test_write_f32(s1 + 0x30u, 2.0f);
    mock_wind[0] = 0.5f; mock_wind[1] = 0.25f; mock_wind[2] = 0.125f;
    mock_ground = 1.5f;
    test_write_u32(0x008504ecu, 0u);
    for (unsigned i = 0u; i < 2u; ++i) {
        test_write_vec4(ROOTS + 16u * i, (float)i + 0.5f, 1.0f, 2.0f, 0.0f);
    }
    test_sim_enter();
    test_write_f32(ST_SP + 0xe0u, 7.0f);
    test_write_f32(ST_SP + 0xe8u, 9.0f);
    strand_call(2);
    if (!strand_frame_ok(2)) return 0;
    TEST_CHECK(test_count_calls(0x0026bb80u) == 2u && test_count_calls(0x00146920u) == 2u,
        "wind/floor per strand");
    {
        const TestCall *w0 = test_nth_call(0x0026bb80u, 0u);
        const TestCall *w1 = test_nth_call(0x0026bb80u, 1u);
        const TestCall *g0 = test_nth_call(0x00146920u, 0u);
        TEST_CHECK(w0->arg[0] == 0x008504f4u && w0->arg[1] == 0u && w0->arg[2] == ST_SP + 0xe0u &&
            w0->ret == 0x000522bau && w0->esp == ST_SP - 0x10u, "wind 0");
        TEST_CHECK(w1->arg[1] == 3u, "wind delay advances");
        TEST_CHECK(g0->arg[0] == 0x00e0d690u && g0->arg[1] == test_f32_bits(7.0f) &&
            g0->arg[2] == test_f32_bits(9.0f) && g0->ret == 0x0005231fu &&
            g0->esp == ST_SP - 0x1cu, "floor query");
    }
    TEST_CHECK(test_read_u32(ST_SP + 0x78u) == 6u, "wind delay");
    TEST_CHECK(test_vec3_any_nan_is(0x008504f4u, 1.0f, 0.5f, 0.25f), "vertex offset");
    TEST_CHECK(test_same_f32_any_nan(test_read_f32(ST_SP + 0x28u),
        (float)((double)1.5f + (double)0.002f)), "floor %g", test_read_f32(ST_SP + 0x28u));
    TEST_CHECK(test_read_u32(ST_SP + 0x20u) == 0u, "substep counter");
    for (unsigned i = 0u; i < 2u; ++i) {
        TEST_CHECK(test_vec3_any_nan_is(st_table(i), (float)i + 0.5f, 1.0f, 2.0f),
            "final root %u", i);
    }
    TEST_CHECK(test_count_calls(0x00050940u) == 0u && test_count_calls(0x00288aa0u) == 0u,
        "first strand drawn");
    {
        const TestCall *alt = test_nth_call(0x00050a50u, 0u);
        const TestCall *chain = test_nth_call(0x0004fd00u, 0u);
        TEST_CHECK(test_count_calls(0x00050a50u) == 1u && alt->ret == 0x0005355eu &&
            alt->arg[0] == s1 && alt->arg[1] == ST_OBJ, "alt skin");
        TEST_CHECK(test_count_calls(0x0004fd00u) == 1u && chain->ret == 0x00053578u &&
            chain->arg[0] == ST_OBJ && chain->arg[1] == 0x00def000u, "chain");
    }
    TEST_CHECK(recomp_runtime.registers.eax == 0u &&
        recomp_runtime.registers.edx == TEST_SIM_FWD_PAL, "exit");
    return 1;
}

/* Expected state after one simple substep: rest (0,-1,0) of length 1, no
   wind, gravity, pull or follow, relax lengths of 100. */
static void simple_vector(float v[3])
{
    v[0] = 0.0f; v[1] = -1.0f; v[2] = 0.0f;
    test_ref_set_length(v, 1.0f);
    if (v[1] > 1.0f) v[1] = 1.0f;
    else if (-1.0f > v[1]) v[1] = -1.0f;
}

static int test_strand_simple_sim(void)
{
    static const struct { unsigned n; int closed; } cases[] = {
        { 3u, 0 }, { 4u, 0 }, { 5u, 0 }, { 3u, 1 }, { 5u, 1 },
    };
    float v[3];

    simple_vector(v);
    for (unsigned ci = 0u; ci < sizeof cases / sizeof cases[0]; ++ci) {
        const unsigned n = cases[ci].n;
        const int closed = cases[ci].closed;
        const float floor0 = (float)((double)-100.0f + (double)0.002f);

        strand_setup(ST_STRAND, n, 1u, closed, 1u, 0u);
        test_write_u32(0x008504ecu, 0u);
        strand_run(1);
        if (!strand_frame_ok(1)) return 0;
        TEST_CHECK(test_read_u8(ST_STRAND + 8u) == 0u && test_read_u8(ST_STRAND + 9u) == 0u,
            "n=%u yaw flags", n);
        TEST_CHECK(test_read_u32(ST_SP + 0x20u) == 1u && test_read_u32(ST_SP + 0x78u) == 3u,
            "n=%u counters", n);
        TEST_CHECK(test_same_f32_any_nan(test_read_f32(ST_SP + 0x28u), floor0 - 0.001f),
            "n=%u floor", n);
        TEST_CHECK(test_read_f32(ST_SP + 0x4cu) == 100.0f && test_read_f32(ST_SP + 0x58u) == 1.0f,
            "n=%u relax/length", n);
        TEST_CHECK(test_read_u32(0x00850348u) == 0u, "always pull");
        for (unsigned i = 0u; i < n; ++i) {
            const uint32_t t = st_table(i);
            TEST_CHECK(test_vec3_any_nan_is(t, (float)i, 0.0f, 0.0f), "n=%u seg %u root", n, i);
            TEST_CHECK(test_vec3_any_nan_is(t + 0x10u, v[0], v[1], v[2]),
                "n=%u seg %u vector (%g %g %g)", n, i, test_read_f32(t + 0x10u),
                test_read_f32(t + 0x14u), test_read_f32(t + 0x18u));
            TEST_CHECK(test_vec3_any_nan_is(t + 0x20u, 0.0f, 0.0f, 0.0f) &&
                test_vec3_any_nan_is(t + 0x30u, 0.0f, 0.0f, 0.0f), "n=%u seg %u carried", n, i);
            TEST_CHECK(test_vec3_any_nan_is(t + 0x40u, (float)i + v[0], v[1], v[2]),
                "n=%u seg %u final root", n, i);
            TEST_CHECK(test_vec3_any_nan_is(ROOTS + 16u * i, (float)i + v[0], v[1], v[2]),
                "n=%u roots %u", n, i);
            TEST_CHECK(test_vec3_any_nan_is(VECTORS + 16u * i, v[0], v[1], v[2]),
                "n=%u vectors %u", n, i);
            TEST_CHECK(test_vec3_any_nan_is(REST + 16u * i, 0.0f, -1.0f, 0.0f),
                "n=%u rest %u", n, i);
        }
        TEST_CHECK(test_vec3_any_nan_is(st_table(n), (float)n, 0.0f, 0.0f) &&
            test_read_f32(st_table(n) + 0x10u) == 0.0f, "n=%u table past the chain", n);
        /* Calls. */
        TEST_CHECK(test_count_ret(0x00283ea0u, 0x000521b1u) == 1u &&
            test_nth_ret(0x00283ea0u, 0x000521b1u, 0u)->ecx == TEST_SIM_FWD_PAL,
            "roots matrix");
        TEST_CHECK(test_count_ret(0x00283fb0u, 0x000521bdu) == 1u &&
            test_nth_ret(0x00283fb0u, 0x000521bdu, 0u)->ecx == ST_SP + 0xe0u, "translation");
        TEST_CHECK(test_count_ret(0x002842c0u, 0x00052279u) == n &&
            test_count_ret(0x00284370u, 0x0005228au) == n, "root transforms");
        for (unsigned i = 0u; i < n; ++i) {
            const TestCall *pt = test_nth_ret(0x002842c0u, 0x00052279u, i);
            const TestCall *dr = test_nth_ret(0x00284370u, 0x0005228au, i);
            const TestCall *sl = test_nth_ret(0x00283b80u, 0x0005269eu, i);
            TEST_CHECK(pt->ecx == ST_ROOTPOS + 16u * i && pt->edx == ROOTS + 16u * i,
                "point %u", i);
            TEST_CHECK(dr->ecx == ST_SEGS + 0x1cu * i && dr->edx == REST + 16u * i, "dir %u", i);
            TEST_CHECK(sl != NULL && sl->arg[0] == VECTORS + 16u * i &&
                sl->arg[1] == test_f32_bits(1.0f) && sl->esp == ST_SP - 0x0cu,
                "set length %u", i);
            TEST_CHECK(test_nth_ret(0x00283b20u, 0x00052631u, i)->ecx == ST_SP + 0x34u,
                "length %u", i);
        }
        TEST_CHECK(test_count_ret(0x00282ef0u, 0x000528a4u) == (closed ? n : 0u) &&
            test_count_ret(0x00282ef0u, 0x00052a2eu) == (closed ? 0u : 1u) &&
            test_count_ret(0x00282ef0u, 0x00052bdbu) == (closed ? 0u : n - 2u), "relax pairs");
        {
            const TestCall *col = test_nth_call(0x0004ce80u, 0u);
            TEST_CHECK(test_count_calls(0x0004ce80u) == 1u && col->ret == 0x00053104u &&
                col->arg[0] == ST_STRAND && col->arg[1] == ROOTS && col->arg[2] == VECTORS &&
                col->esp == ST_SP - 0x10u, "collide");
        }
        TEST_CHECK(test_count_calls(0x0004bfe0u) == 0u && test_count_calls(0x0004df20u) == 0u,
            "no attach/twist");
        {
            const TestCall *skin = test_nth_call(0x00050940u, 0u);
            TEST_CHECK(test_count_calls(0x00050940u) == 1u && skin->ret == 0x00053567u &&
                skin->arg[0] == ST_STRAND && skin->arg[1] == ST_OBJ, "skin");
            TEST_CHECK(test_count_ret(0x00283ea0u, 0x00053589u) == 1u &&
                test_count_ret(0x00288aa0u, 0x00053590u) == 1u, "model draw");
        }
        TEST_CHECK(recomp_runtime.registers.eax == 0u &&
            recomp_runtime.registers.edx == TEST_SIM_FWD_PAL, "exit");
    }

    /* Bit 15 of g_fighter_render_options hides the frame: no draw tail. */
    strand_setup(ST_STRAND, 3u, 1u, 0, 1u, 0u);
    test_write_u32(0x008504ecu, 0x00008000u);
    strand_run(1);
    test_write_u32(0x008504ecu, 0u);
    if (!strand_frame_ok(1)) return 0;
    TEST_CHECK(test_count_calls(0x00050940u) == 0u && test_count_calls(0x00288aa0u) == 0u &&
        test_count_ret(0x00283ea0u, 0x00053589u) == 0u, "hidden frame drew");
    TEST_CHECK(test_count_calls(0x0004ce80u) == 1u &&
        test_vec3_any_nan_is(VECTORS, v[0], v[1], v[2]), "hidden frame simulates");
    TEST_CHECK(recomp_runtime.registers.eax == 1u && recomp_runtime.registers.edx == 0x000000feu,
        "hidden exit eax=0x%x edx=0x%x", recomp_runtime.registers.eax,
        recomp_runtime.registers.edx);
    return 1;
}

static int test_strand_detach_reattach(void)
{
    /* Flag 0x2: closed with one segment less until substep (flags >> 28) + 1. */
    strand_setup(ST_STRAND, 3u, 3u, 0, 1u, 0x10000002u);
    test_write_u32(0x008504ecu, 0u);
    strand_run(1);
    if (!strand_frame_ok(1)) return 0;
    TEST_CHECK(test_read_u8(ST_STRAND) == 1u && test_read_u8(ST_STRAND + 5u) == 3u &&
        test_read_u8(ST_SP + 0x33u) == 3u, "reattached %u %u %u", test_read_u8(ST_STRAND),
        test_read_u8(ST_STRAND + 5u), test_read_u8(ST_SP + 0x33u));
    TEST_CHECK(test_count_ret(0x00282ef0u, 0x000528a4u) == 4u &&
        test_count_ret(0x00282ef0u, 0x00052a2eu) == 1u &&
        test_count_ret(0x00282ef0u, 0x00052bdbu) == 1u, "relax pairs per substep");
    TEST_CHECK(test_count_calls(0x00283b80u) == 7u && test_count_calls(0x0004ce80u) == 3u,
        "segments stepped");
    for (unsigned slot = 0u; slot < 2u; ++slot) {
        const uint32_t t0 = st_table(0u) + slot * 0x40u;
        const uint32_t t2 = st_table(2u) + slot * 0x40u;
        TEST_CHECK(test_read_u32(t2) == test_read_u32(t0) &&
            test_read_u32(t2 + 4u) == test_read_u32(t0 + 4u) &&
            test_read_u32(t2 + 8u) == test_read_u32(t0 + 8u) &&
            test_read_u32(t2 + 0x10u) == test_read_u32(t0 + 0x10u) &&
            test_read_u32(t2 + 0x14u) == test_read_u32(t0 + 0x14u) &&
            test_read_u32(t2 + 0x18u) == test_read_u32(t0 + 0x18u), "tip copy slot %u", slot);
    }
    TEST_CHECK(test_read_u32(ST_SP + 0x20u) == 3u, "substeps");
    return 1;
}

static int test_strand_vertex_roots_and_attach(void)
{
    float v[3];

    simple_vector(v);
    /* Flag 0x8: roots from the locked vertex buffer, -1 keeps the root. */
    strand_setup(ST_STRAND, 3u, 1u, 0, 1u, 0x8u);
    test_write_u32(ST_OBJ + 0x24u, 0x00aabb00u);
    mock_vb_base = ST_VB;
    test_write_u32(ST_OFFS, 0u);
    test_write_u32(ST_OFFS + 4u, 0xffffffffu);
    test_write_u32(ST_OFFS + 8u, 0x20u);
    test_write_vec4(ST_VB, 5.0f, 6.0f, 7.0f, 1.0f);
    test_write_vec4(ST_VB + 0x20u, 8.0f, 9.0f, 10.0f, 1.0f);
    test_write_vec4(st_table(0u), 5.0f, 6.0f, 7.0f, 0.0f);
    test_write_vec4(st_table(2u), 8.0f, 9.0f, 10.0f, 0.0f);
    test_write_u32(0x008504ecu, 0u);
    strand_run(1);
    if (!strand_frame_ok(1)) return 0;
    {
        const TestCall *lock = test_nth_call(0x00346190u, 0u);
        TEST_CHECK(test_count_calls(0x00346190u) == 1u && lock->ret == 0x000521efu &&
            lock->arg[0] == 0x00aabb00u && lock->arg[1] == 0x80u, "vb lock");
    }
    TEST_CHECK(test_count_ret(0x002842c0u, 0x0005222cu) == 3u &&
        test_count_ret(0x00284370u, 0x00052239u) == 3u, "vb transforms");
    TEST_CHECK(test_nth_ret(0x002842c0u, 0x0005222cu, 0u)->ecx == ST_VB &&
        test_nth_ret(0x002842c0u, 0x0005222cu, 1u)->ecx == ST_ROOTPOS + 16u &&
        test_nth_ret(0x002842c0u, 0x0005222cu, 2u)->ecx == ST_VB + 0x20u, "vb sources");
    TEST_CHECK(test_vec3_any_nan_is(st_table(0u), 5.0f, 6.0f, 7.0f) &&
        test_vec3_any_nan_is(st_table(1u), 1.0f, 0.0f, 0.0f) &&
        test_vec3_any_nan_is(st_table(2u), 8.0f, 9.0f, 10.0f), "vb roots");
    TEST_CHECK(test_vec3_any_nan_is(st_table(2u) + 0x40u, 8.0f + v[0], 9.0f + v[1],
        10.0f + v[2]), "vb final");

    /* Flag 0x4 on an open chain: both ends through 0x4bfe0 each substep. */
    strand_setup(ST_STRAND, 3u, 1u, 0, 1u, 0x4u);
    strand_run(1);
    if (!strand_frame_ok(1)) return 0;
    {
        const TestCall *a = test_nth_call(0x0004bfe0u, 0u);
        const TestCall *b = test_nth_call(0x0004bfe0u, 1u);
        TEST_CHECK(test_count_calls(0x0004bfe0u) == 2u, "attach calls");
        TEST_CHECK(a->ret == 0x000530d2u && a->esp == ST_SP - 0x14u && a->arg[0] == 0u &&
            a->arg[1] == test_f32_bits(1.0f) && a->arg[2] == ROOTS && a->arg[3] == VECTORS,
            "attach root");
        TEST_CHECK(b->ret == 0x000530f1u && b->esp == ST_SP - 0x24u && b->arg[2] == ROOTS + 0x20u &&
            b->arg[3] == VECTORS + 0x20u, "attach tip");
    }
    /* A closed chain skips it. */
    strand_setup(ST_STRAND, 3u, 1u, 1, 1u, 0x4u);
    strand_run(1);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_count_calls(0x0004bfe0u) == 0u,
        "closed attach");
    return 1;
}

static int test_strand_yaw_limit(void)
{
    strand_setup(ST_STRAND, 2u, 1u, 0, 1u, 0u);
    test_write_u32(ST_STRAND + 0x64u, ST_YAW);
    test_fill(ST_YAW, 0u, 0x40u);
    test_write_u32(ST_YAW, 1u);
    test_write_u8(ST_YAW + 0x18u, 0xffu);
    test_write_u8(ST_YAW + 0x19u, 2u);
    test_write_f32(ST_YAW + 0x20u, -INFINITY);
    test_write_f32(ST_YAW + 0x24u, 100.0f);
    test_write_f32(ST_YAW + 0x28u, -0.5f);
    test_write_f32(ST_YAW + 0x30u, 1.0f);
    test_write_u8(0x008504f0u, 0u);
    test_write_vec4(0x0085050cu, 0.0f, 0.0f, 0.0f, 0.0f);
    test_write_vec4(0x008793f0u + 0x20u, 0.0f, 0.0f, 1.0f, 0.0f);
    mock_atan2 = 1;
    mock_atan2_value = 0x9000u;
    test_write_u32(0x008504ecu, 0u);
    strand_run(1);
    if (!strand_frame_ok(1)) return 0;
    TEST_CHECK(test_read_u8(ST_STRAND + 8u) == 1u && test_read_u8(ST_STRAND + 9u) == 1u,
        "yaw flags");
    /* 0x9000 wraps to -0x7000, flips by 0x8000 for a negative limit. */
    TEST_CHECK(test_read_u32(ST_SP + 0x5cu) == 0x1000u && test_read_u32(ST_SP + 0xf4u) == 0x1000u,
        "angle 0x%x", test_read_u32(ST_SP + 0x5cu));
    {
        /* Root y (0) from the setup, plus vector y in the clamp pass; the
           limit -0.5 does not clamp a vector y of -1. */
        float v[3];
        simple_vector(v);
        TEST_CHECK(test_same_f32_any_nan(test_read_f32(ST_SP + 0x110u), 0.0f + v[1]) &&
            test_same_f32_any_nan(test_read_f32(ST_SP + 0x114u), 0.0f + v[1]),
            "root components %g %g", test_read_f32(ST_SP + 0x110u),
            test_read_f32(ST_SP + 0x114u));
        TEST_CHECK(test_vec3_any_nan_is(VECTORS, v[0], v[1], v[2]) &&
            test_vec3_any_nan_is(VECTORS + 16u, v[0], v[1], v[2]),
            "yaw turn by angle 0 keeps vectors");
    }
    {
        const TestCall *at = test_nth_call(0x002836c0u, 0u);
        const TestCall *dir = test_nth_ret(0x00284370u, 0x00052114u, 0u);
        TEST_CHECK(test_count_calls(0x002836c0u) == 1u && at->ret == 0x00052129u &&
            at->arg[0] == 0u && at->arg[1] == test_f32_bits(1.0f), "atan2");
        TEST_CHECK(dir != NULL && dir->ecx == ST_SP + 0xd0u && dir->edx == ST_SP + 0xd0u,
            "facing dir");
        TEST_CHECK(test_nth_ret(0x00283ea0u, 0x00052085u, 0u)->ecx == TEST_SIM_INV_PAL &&
            test_nth_ret(0x00283ea0u, 0x00052cf9u, 0u)->ecx == TEST_SIM_INV_PAL &&
            test_nth_ret(0x00283ea0u, 0x00053087u, 0u)->ecx == TEST_SIM_FWD_PAL,
            "yaw matrices");
    }
    /* -inf lower bound: (|v| + inf) / (100 + inf) is NaN, CVTTSS2SI gives
       the integer indefinite. */
    TEST_CHECK(test_read_u32(ST_SP + 0x84u) == 0x80000000u, "cvtt 0x%x",
        test_read_u32(ST_SP + 0x84u));
    TEST_CHECK(test_count_ret(0x002835c0u, 0x00052e28u) == 2u &&
        test_count_ret(0x002835c0u, 0x00052f96u) == 2u, "turn calls");
    TEST_CHECK(test_nth_ret(0x002835c0u, 0x00052e28u, 0u)->arg[0] == 0x80000000u &&
        test_nth_ret(0x002835c0u, 0x00052f96u, 1u)->arg[0] == 0x80000000u, "turn angles");
    TEST_CHECK(test_count_calls(0x002835b0u) == 16u && test_count_calls(0x002835c0u) == 16u,
        "sin/cos count");
    for (unsigned i = 0u; i < 2u; ++i) {
        const TestCall *tw = test_nth_call(0x0004df20u, i);
        TEST_CHECK(tw != NULL && tw->ret == 0x00052f67u && tw->arg[0] == ST_YAW &&
            tw->arg[1] == 0x1000u + i && tw->arg[2] == ROOTS + 16u * i &&
            tw->arg[3] == VECTORS + 16u * i, "twist %u", i);
    }
    mock_atan2 = 0;
    return 1;
}

static int run_suite(void)
{
    test_init_sim_ram();
    test_init_sine_table();
    reset_mocks();
    return test_strand_empty() &&
        test_strand_suspended_and_alt_gate() &&
        test_strand_no_substeps_and_draw_variants() &&
        (reset_mocks(), test_strand_simple_sim()) &&
        test_strand_detach_reattach() &&
        test_strand_vertex_roots_and_attach() &&
        test_strand_yaw_limit();
}

int main(void)
{
    return test_run_ram_modes(run_suite, "game_cloth_strand_test");
}
