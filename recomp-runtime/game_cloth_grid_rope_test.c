/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for the cloth grid and rope bodies: 0x4f9a0
   fighter_cloth_grid_collide and 0x4fb80 fighter_cloth_point_collide
   (game_cloth_collide.c), 0x57550 fighter_cloth_grid_update
   (game_fighter_cloth_grid.c) and 0x59c90 fighter_rope_update
   (game_fighter_rope.c).

   Guest calls go through recomp_dispatch_indirect_site, which logs every call
   (target, ESP, return address, registers and stack arguments). Unbound
   callees are mocked; bound matrix, math and shape callees run for real. */
#include "game_decomp_test_harness.h"

static float mock_wind[3], mock_ground;

void recomp_dispatch_indirect_site(
    uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t sp = r->esp;
    TestCall *const c = test_log_call(address);
    (void)saved_esp;
    (void)member;
    (void)line;

    switch (address) {
    case 0x0026bb80u: /* wind sample (out, delay, position) */
        test_write_f32(test_read_u32(sp + 4u), mock_wind[0]);
        test_write_f32(test_read_u32(sp + 4u) + 4u, mock_wind[1]);
        test_write_f32(test_read_u32(sp + 4u) + 8u, mock_wind[2]);
        break;
    case 0x00146920u: /* stage ground height -> st(0) */
        test_x87_push((double)mock_ground);
        break;
    case 0x0004bfe0u: case 0x00057010u: case 0x0004ed80u:
        break;
    default:
        if ((address & 0xfffffe00u) == 0x00770000u) {
            /* Shape handler mocks: record both points as the handler sees them. */
            for (unsigned k = 0u; c != NULL && k < 3u; ++k) {
                c->pa[k] = test_read_f32(c->arg[0] + 4u * k);
                c->pb[k] = test_read_f32(c->arg[1] + 4u * k);
            }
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

/* Runs address(a0, a1) on the sim CPU fixture over a 0xcc-filled frame. */
static void call2(uint32_t address, uint32_t a0, uint32_t a1)
{
    test_reset_sim_cpu(TEST_SIM_STACK);
    test_fill(TEST_SIM_STACK - 0x1000u, 0xccu, 0x1000u);
    test_fill(TEST_SIM_STACK, 0u, 0x40u);
    test_sim_run(address, TEST_SIM_STACK, (const uint32_t[]){ a0, a1 }, 2u);
}

static void reset_mocks(void)
{
    mock_wind[0] = mock_wind[1] = mock_wind[2] = 0.0f;
    mock_ground = -100.0f;
}

/* ------------------------------------------------------------------ */
/* 0x4f9a0 / 0x4fb80 grid and point collision                          */
/* ------------------------------------------------------------------ */

#define GR_REC (TEST_SIM_DATA + 0x4000u)
#define GR_COLS (TEST_SIM_DATA + 0x4100u)
#define GR_SHAPES (TEST_SIM_DATA + 0x4200u)
#define GR_NODES (TEST_SIM_DATA + 0x5000u)
#define GR_PT (TEST_SIM_DATA + 0x4300u)

static uint32_t gr_node(unsigned rows, unsigned c, unsigned k)
{
    return GR_NODES + (c * rows + k) * 0x40u;
}

static void grid_rec(uint32_t rec, unsigned cols, unsigned rows, int closed, uint32_t shapes)
{
    test_fill(rec, 0u, 0x7cu);
    test_write_u8(rec, closed ? 0u : 1u);
    test_write_u8(rec + 5u, (uint8_t)cols);
    test_write_u8(rec + 6u, (uint8_t)rows);
    test_write_u32(rec + 0x48u, GR_COLS);
    test_write_u32(rec + 0x58u, shapes);
    test_write_u32(rec + 0x70u, GR_NODES);
    test_fill(GR_COLS, 0u, 0x1cu * 8u);
    test_fill(GR_NODES, 0u, 0x40u * 40u);
    for (unsigned c = 0u; c < cols; ++c) {
        test_write_u32(GR_COLS + 0x1cu * c + 0x14u, gr_node(rows, c, 0u));
        for (unsigned k = 0u; k < rows; ++k) {
            test_write_vec4(gr_node(rows, c, k), (float)c, (float)k, 0.5f, 1.0f);
        }
    }
}

/* Writes a shape list entry's bone and kind bytes. */
static void shape(uint32_t entry, uint8_t bone, uint8_t kind)
{
    test_write_u8(entry, bone);
    test_write_u8(entry + 1u, kind);
}

static int test_grid_collide(void)
{
    /* Null list. */
    grid_rec(GR_REC, 3u, 2u, 1, 0u);
    call2(0x0004f9a0u, GR_REC, 0u);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_ncalls == 0u, "null list");
    TEST_CHECK(recomp_runtime.registers.eax == TEST_SIM_EAX && recomp_runtime.registers.ecx == 0u,
        "null regs");
    TEST_CHECK(test_read_u32(TEST_SIM_STACK - 0x18u) == 0u &&
        test_read_u32(TEST_SIM_STACK - 0x1cu) == TEST_SIM_EBX &&
        test_read_u32(TEST_SIM_STACK - 0x20u) == TEST_SIM_EBP &&
        test_read_u32(TEST_SIM_STACK + 4u) == GR_REC,
        "null frame");

    /* A list starting at the terminator, closed and open. */
    test_fill(GR_SHAPES, 0u, 0x100u);
    test_write_u8(GR_SHAPES + 1u, 0xffu);
    for (int closed = 0; closed < 2; ++closed) {
        grid_rec(GR_REC, 3u, 2u, closed, GR_SHAPES);
        call2(0x0004f9a0u, GR_REC, 0u);
        TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_ncalls == 0u,
            "terminator closed=%d", closed);
        TEST_CHECK(recomp_runtime.registers.eax == 2u && recomp_runtime.registers.ecx == 0u,
            "terminator regs");
        TEST_CHECK(test_read_u32(TEST_SIM_STACK + 4u) == ((GR_REC & 0xffffff00u) | 0xffu),
            "bone cache byte 0x%x", test_read_u32(TEST_SIM_STACK + 4u));
        TEST_CHECK(test_read_u32(TEST_SIM_STACK - 0x18u) == GR_SHAPES &&
            test_read_u32(TEST_SIM_STACK - 0x14u) == (closed ? 3u : 2u) &&
            test_read_u32(TEST_SIM_STACK - 0x10u) == (closed ? 0u : 1u) &&
            test_read_u32(TEST_SIM_STACK - 0x0cu) == (closed ? 2u : 0u) &&
            test_read_u32(TEST_SIM_STACK - 0x24u) == TEST_SIM_EDI, "terminator frame");
    }

    /* Two entries on bone 2, one on bone 5, closed 3 x 2 grid with a pinned
       node and a NaN marker (unordered: not pinned). */
    test_mat_translate(TEST_SIM_INV_PAL + 2u * 64u, 10.0f, 0.0f, 0.0f);
    test_mat_translate(TEST_SIM_FWD_PAL + 2u * 64u, -10.0f, 0.0f, 0.0f);
    test_mat_translate(TEST_SIM_INV_PAL + 5u * 64u, 0.0f, 0.0f, 4.0f);
    test_mat_translate(TEST_SIM_FWD_PAL + 5u * 64u, 0.0f, 0.0f, -4.0f);
    test_write_u32(0x0064c7c0u + 3u * 4u, 0x00770003u);
    test_write_u32(0x0064c7c0u + 4u * 4u, 0x00770004u);
    test_fill(GR_SHAPES, 0u, 0x100u);
    shape(GR_SHAPES, 2u, 3u);
    shape(GR_SHAPES + 0x1cu, 2u, 4u);
    shape(GR_SHAPES + 0x38u, 5u, 3u);
    test_write_u8(GR_SHAPES + 0x55u, 0xffu);
    grid_rec(GR_REC, 3u, 2u, 1, GR_SHAPES);
    test_write_u8(GR_REC, 0u);
    test_write_f32(gr_node(2u, 1u, 1u) + 0x20u, 900.0f);
    test_write_f32(gr_node(2u, 0u, 0u) + 0x20u, NAN);
    call2(0x0004f9a0u, GR_REC, 0u);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "full callee-saved");
    TEST_CHECK(recomp_runtime.registers.eax == 0x00ea6090u &&
        recomp_runtime.registers.ecx == gr_node(2u, 2u, 1u),
        "full regs eax=0x%x", recomp_runtime.registers.eax);
    TEST_CHECK(test_read_u32(TEST_SIM_STACK + 4u) == ((GR_REC & 0xffffff00u) | 5u),
        "last bone byte");
    {
        static const uint32_t loads[4][2] = {
            { TEST_SIM_INV_PAL + 128u, 0x0004fa36u }, { TEST_SIM_FWD_PAL + 128u, 0x0004fb3eu },
            { TEST_SIM_INV_PAL + 320u, 0x0004fa36u }, { TEST_SIM_FWD_PAL + 320u, 0x0004fb3eu },
        };
        static const unsigned pairs[4][3] = {
            { 2, 0, 0 }, { 2, 0, 1 }, { 0, 1, 0 }, { 1, 2, 0 },
        };
        unsigned li = 0u, hi = 0u, ti = 0u;
        for (unsigned i = 0u; i < test_ncalls; ++i) {
            const TestCall *c = &test_calls[i];
            if (c->addr == 0x00283ea0u) {
                TEST_CHECK(li < 4u && c->ecx == loads[li][0] && c->ret == loads[li][1],
                    "load %u", li);
                ++li;
            } else if (c->addr == 0x00284260u) {
                TEST_CHECK(c->ecx == GR_NODES + (ti % 6u) * 0x40u &&
                    c->ret == ((ti / 6u) % 2u == 0u ? 0x0004fa57u : 0x0004fb59u),
                    "transform %u", ti);
                ++ti;
            } else {
                const unsigned entry = hi / 4u;
                const unsigned *p = pairs[hi % 4u];
                const uint32_t na = gr_node(2u, p[0], p[2]);
                TEST_CHECK(c->addr == (entry == 1u ? 0x00770004u : 0x00770003u),
                    "handler %u kind", hi);
                TEST_CHECK(c->ret == 0x0004fad1u && c->esp == TEST_SIM_STACK - 0x38u &&
                    c->arg[0] == na &&
                    c->arg[1] == gr_node(2u, p[1], p[2]) &&
                    c->arg[2] == GR_SHAPES + 0x1cu * entry + 4u, "handler %u args", hi);
                TEST_CHECK(test_same_f32_any_nan(c->pa[0],
                    (float)p[0] + (entry < 2u ? 10.0f : 0.0f)) &&
                    test_same_f32_any_nan(c->pa[2], 0.5f + (entry == 2u ? 4.0f : 0.0f)),
                    "handler %u space", hi);
                ++hi;
            }
        }
        TEST_CHECK(li == 4u && ti == 24u && hi == 12u, "counts %u %u %u", li, ti, hi);
    }
    for (unsigned c = 0u; c < 3u; ++c) {
        for (unsigned k = 0u; k < 2u; ++k) {
            TEST_CHECK(test_vec3_any_nan_is(gr_node(2u, c, k), (float)c, (float)k, 0.5f),
                "node %u %u restored", c, k);
        }
    }

    /* Open 2 x 1 grid on shared bone 0x81. */
    test_fill(GR_SHAPES, 0u, 0x40u);
    shape(GR_SHAPES, 0x81u, 3u);
    test_write_u8(GR_SHAPES + 0x1du, 0xffu);
    grid_rec(GR_REC, 2u, 1u, 0, GR_SHAPES);
    call2(0x0004f9a0u, GR_REC, 0u);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_count_calls(0x00770003u) == 1u,
        "open grid");
    TEST_CHECK(test_nth_call(0x00770003u, 0u)->arg[0] == gr_node(1u, 0u, 0u) &&
        test_nth_call(0x00770003u, 0u)->arg[1] == gr_node(1u, 1u, 0u), "open pair");
    TEST_CHECK(test_nth_call(0x00283ea0u, 0u)->ecx == TEST_SIM_AXIS_INV + 0x40u &&
        test_nth_call(0x00283ea0u, 1u)->ecx == TEST_SIM_AXIS_FWD + 0x40u, "shared matrices");
    return 1;
}

static int test_point_collide(void)
{
    /* Null list and a list starting at the terminator. */
    call2(0x0004fb80u, 0u, GR_PT);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_ncalls == 0u &&
        recomp_runtime.registers.eax == TEST_SIM_EAX &&
        test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_ESI,
        "null list");
    test_fill(GR_SHAPES, 0u, 0x100u);
    test_write_u8(GR_SHAPES + 1u, 0xffu);
    call2(0x0004fb80u, GR_SHAPES, GR_PT);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_ncalls == 0u &&
        recomp_runtime.registers.eax == ((TEST_SIM_EAX & ~0xffu) | 0xffu) &&
        test_read_u32(TEST_SIM_STACK - 8u) == TEST_SIM_EBX, "terminator");

    /* [bone 2 kind 1][bone 2 kind 5][bone 7 kind 1][end]. */
    test_mat_translate(TEST_SIM_INV_PAL + 7u * 64u, 0.0f, 3.0f, 0.0f);
    test_mat_translate(TEST_SIM_FWD_PAL + 7u * 64u, 0.0f, -3.0f, 0.0f);
    test_write_u32(0x0064c79cu + 1u * 4u, 0x00770101u);
    test_write_u32(0x0064c79cu + 5u * 4u, 0x00770105u);
    shape(GR_SHAPES, 2u, 1u);
    shape(GR_SHAPES + 0x1cu, 2u, 5u);
    shape(GR_SHAPES + 0x38u, 7u, 1u);
    test_write_u8(GR_SHAPES + 0x55u, 0xffu);
    test_write_vec4(GR_PT, 1.0f, 2.0f, 3.0f, 1.0f);
    call2(0x0004fb80u, GR_SHAPES, GR_PT);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "callee-saved");
    {
        static const struct { uint32_t addr, ret, ecx; } want[] = {
            { 0x00283ea0u, 0x0004fbd2u, TEST_SIM_INV_PAL + 128u },
            { 0x00284260u, 0x0004fbd9u, GR_PT },
            { 0x00770101u, 0x0004fbe9u, 0 }, { 0x00770105u, 0x0004fbe9u, 0 },
            { 0x00283ea0u, 0x0004fc23u, TEST_SIM_FWD_PAL + 128u },
            { 0x00284260u, 0x0004fc2au, GR_PT },
            { 0x00283ea0u, 0x0004fbd2u, TEST_SIM_INV_PAL + 448u },
            { 0x00284260u, 0x0004fbd9u, GR_PT },
            { 0x00770101u, 0x0004fbe9u, 0 },
            { 0x00283ea0u, 0x0004fc23u, TEST_SIM_FWD_PAL + 448u },
            { 0x00284260u, 0x0004fc2au, GR_PT },
        };
        static const uint32_t params[3] = {
            GR_SHAPES + 4u, GR_SHAPES + 0x20u, GR_SHAPES + 0x3cu,
        };
        unsigned h = 0u;
        TEST_CHECK(test_ncalls == 11u, "calls %u", test_ncalls);
        for (unsigned i = 0u; i < 11u; ++i) {
            const TestCall *c = &test_calls[i];
            TEST_CHECK(c->addr == want[i].addr && c->ret == want[i].ret, "call %u 0x%x", i,
                c->addr);
            if ((c->addr & 0xffffff00u) == 0x00770100u) {
                TEST_CHECK(c->esp == TEST_SIM_STACK - 0x18u && c->arg[0] == GR_PT &&
                    c->arg[1] == params[h],
                    "handler %u", h);
                TEST_CHECK(h < 2u ? test_same_f32_any_nan(c->pa[0], 11.0f) :
                    test_same_f32_any_nan(c->pa[1], 5.0f), "handler %u space", h);
                ++h;
            } else {
                TEST_CHECK(c->ecx == want[i].ecx, "call %u ecx", i);
            }
        }
    }
    TEST_CHECK(test_vec3_any_nan_is(GR_PT, 1.0f, 2.0f, 3.0f), "point restored");
    TEST_CHECK(recomp_runtime.registers.eax == 0x00ea6090u, "eax 0x%x",
        recomp_runtime.registers.eax);
    for (unsigned i = 0u; i < 3u; ++i) {
        static const unsigned bones[3] = { 2u, 5u, 7u };
        test_mat_identity(TEST_SIM_INV_PAL + bones[i] * 64u);
        test_mat_identity(TEST_SIM_FWD_PAL + bones[i] * 64u);
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 0x57550 fighter_cloth_grid_update                                   */
/* ------------------------------------------------------------------ */

#define GU_FRAME (((TEST_SIM_STACK - 4u) & 0xfffffff0u) - 0x74u - 0x0cu)
#define GU_ROWREST (TEST_SIM_DATA + 0x4400u)
#define GU_IMP (TEST_SIM_DATA + 0x4500u)
#define GU_INODES (TEST_SIM_DATA + 0x7000u)

static void gu_rec(unsigned cols, unsigned rows, int closed)
{
    grid_rec(GR_REC, cols, rows, closed, 0u);
    test_write_u32(GR_REC + 0x4cu, GU_ROWREST);
    for (unsigned c = 0u; c < cols; ++c) {
        test_write_u32(GR_COLS + 0x1cu * c + 0x18u, 0x00c01000u + c);
    }
    for (unsigned k = 0u; k < 8u; ++k) test_write_f32(GU_ROWREST + 4u * k, 100.0f);
    /* Nodes at rest: previous position = position, no velocity. */
    for (unsigned c = 0u; c < cols; ++c) {
        for (unsigned k = 0u; k < rows; ++k) {
            const uint32_t n = gr_node(rows, c, k);
            test_write_vec4(n + 0x30u, test_read_f32(n), test_read_f32(n + 4u),
                test_read_f32(n + 8u), 1.0f);
        }
    }
}

static void gu_run(uint32_t records, int32_t count)
{
    call2(0x00057550u, records, (uint32_t)count);
}

static int gu_exit_ok(void)
{
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK),
        "callee-saved esp=0x%x", recomp_runtime.registers.esp);
    TEST_CHECK(test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_EBP &&
        test_read_u32(GU_FRAME + 8u) == TEST_SIM_EBX &&
        test_read_u32(GU_FRAME + 4u) == TEST_SIM_ESI &&
        test_read_u32(GU_FRAME) == TEST_SIM_EDI, "saves");
    return 1;
}

static int test_grid_update_gates(void)
{
    /* Tasks suspended. */
    gu_rec(1u, 1u, 0);
    test_write_u8(0x008783c9u, 1u);
    gu_run(GR_REC, 1);
    test_write_u8(0x008783c9u, 0u);
    if (!gu_exit_ok()) return 0;
    TEST_CHECK(test_ncalls == 0u &&
        recomp_runtime.registers.eax == ((TEST_SIM_EAX & ~0xffu) | 1u) &&
        test_read_u32(TEST_SIM_STACK + 8u) == 1u, "suspended");

    /* No records. */
    gu_run(GR_REC, 0);
    if (!gu_exit_ok()) return 0;
    TEST_CHECK(test_ncalls == 0u && recomp_runtime.registers.eax == 0u, "count 0");
    gu_run(GR_REC, -1);
    TEST_CHECK(test_ncalls == 0u && recomp_runtime.registers.eax == 0xffffffffu, "count -1");

    /* Skipped records keep the wind ring: rows 0, valid, bone 0x80 without
       the alternate matrices, columns 0. */
    gu_rec(1u, 1u, 0);
    for (uint32_t off = 0x7cu; off <= 0x174u; off += 0x7cu) {
        memcpy(recomp_memory(GR_REC + off, 0x7cu), recomp_memory(GR_REC, 0x7cu), 0x7cu);
    }
    test_write_u8(GR_REC + 6u, 0u);
    test_write_u8(GR_REC + 0xf8u + 2u, 0x80u);
    test_write_u8(GR_REC + 0x174u + 5u, 0u);
    test_write_u8(0x008503e4u, 0u);
    gu_run(GR_REC, 4);
    if (!gu_exit_ok()) return 0;
    TEST_CHECK(test_count_calls(0x0026bb80u) == 1u &&
        test_nth_call(0x0026bb80u, 0u)->arg[1] == 0u, "wind once");
    TEST_CHECK(test_count_calls(0x0004f9a0u) == 1u &&
        test_nth_call(0x0004f9a0u, 0u)->arg[0] == GR_REC + 0x7cu, "only the valid record");
    TEST_CHECK(test_read_u32(TEST_SIM_STACK + 8u) == 0u && recomp_runtime.registers.eax == 0u,
        "count written back");
    TEST_CHECK(test_read_u32(GU_FRAME + 0x4cu) == 3u, "wind delay slot");
    return 1;
}

static int test_grid_update_nodes(void)
{
    const uint32_t f = GU_FRAME;

    /* Five rows in one open column: frozen, bone pin, copy pin, free, NaN. */
    gu_rec(1u, 5u, 0);
    test_mat_translate(TEST_SIM_FWD_PAL, 4.0f, 5.0f, 6.0f);
    test_mat_translate(TEST_SIM_FWD_PAL + 3u * 64u, 1.0f, 2.0f, 3.0f);
    test_write_f32(GR_REC + 0x14u, 0.5f);
    test_write_f32(GR_REC + 0x18u, 1.0f);
    test_write_f32(GR_REC + 0x1cu, 2.0f);
    test_write_f32(GR_REC + 0x30u, 1.0f);
    mock_wind[0] = 0.25f; mock_wind[1] = 0.5f; mock_wind[2] = 0.0f;
    {
        const uint32_t n0 = gr_node(5u, 0u, 0u), n1 = gr_node(5u, 0u, 1u);
        const uint32_t n2 = gr_node(5u, 0u, 2u);
        const uint32_t n3 = gr_node(5u, 0u, 3u), n4 = gr_node(5u, 0u, 4u);
        test_write_f32(n0 + 0x20u, 900.0f);
        test_write_f32(n1 + 0x20u, 901.0f);
        test_write_u8(n1 + 0x24u, 3u);
        test_write_u32(n1 + 0x28u, TEST_SIM_DATA + 0x4800u);
        test_write_vec4(TEST_SIM_DATA + 0x4800u, 0.5f, 0.5f, 0.5f, 1.0f);
        test_write_f32(n2 + 0x20u, 902.0f);
        test_write_u32(n2 + 0x28u, TEST_SIM_DATA + 0x4810u);
        test_write_vec4(TEST_SIM_DATA + 0x4810u, 7.0f, 8.0f, 9.0f, 1.0f);
        test_write_vec4(n3, 1.0f, 2.0f, 3.0f, 1.0f);
        test_write_vec4(n3 + 0x30u, 1.0f, 2.0f, 3.0f, 1.0f);
        test_write_f32(n3 + 0x20u, 0.5f);
        test_write_vec4(n4, 1.0f, 2.0f, 3.0f, 1.0f);
        test_write_vec4(n4 + 0x30u, 1.0f, 2.0f, 3.0f, 1.0f);
        test_write_f32(n4 + 0x20u, NAN);
        gu_run(GR_REC, 1);
        test_mat_identity(TEST_SIM_FWD_PAL);
        test_mat_identity(TEST_SIM_FWD_PAL + 3u * 64u);
        if (!gu_exit_ok()) return 0;
        TEST_CHECK(test_vec3_any_nan_is(n0, 0.0f, 0.0f, 0.5f) &&
            test_read_f32(n0 + 0x20u) == 900.0f, "frozen");
        TEST_CHECK(test_vec3_any_nan_is(n1, 1.5f, 2.5f, 3.5f), "bone pin (%g %g %g)",
            test_read_f32(n1), test_read_f32(n1 + 4u), test_read_f32(n1 + 8u));
        TEST_CHECK(test_vec3_any_nan_is(n2, 7.0f, 8.0f, 9.0f), "copy pin");
        TEST_CHECK(test_vec3_any_nan_is(n3, 1.75f, 2.25f, 3.0f) &&
            test_vec3_any_nan_is(n3 + 0x20u, 0.75f, 0.25f, 0.0f) &&
            test_vec3_any_nan_is(n3 + 0x30u, 1.0f, 2.0f, 3.0f), "free node");
        TEST_CHECK(isnan(test_read_f32(n4)) &&
            test_same_f32_any_nan(test_read_f32(n4 + 4u), 2.25f) &&
            test_same_f32_any_nan(test_read_f32(n4 + 8u), 3.0f) &&
            test_vec3_any_nan_is(n4 + 0x30u, 1.0f, 2.0f, 3.0f), "NaN marker integrates");
        {
            const TestCall *ld = test_nth_ret(0x00283ea0u, 0x000576ecu, 0u);
            const TestCall *tp = test_nth_ret(0x002842c0u, 0x000576f6u, 0u);
            TEST_CHECK(test_count_ret(0x00283ea0u, 0x000576ecu) == 1u &&
                ld->ecx == TEST_SIM_FWD_PAL + 3u * 64u, "pin matrix");
            TEST_CHECK(tp->ecx == TEST_SIM_DATA + 0x4800u && tp->edx == n1, "pin transform");
        }
    }
    TEST_CHECK(test_read_f32(f + 0x20u) == 1.0f && test_read_f32(f + 0x24u) == 0.25f &&
        test_read_u32(f + 0x4cu) == 3u, "frame slots");
    TEST_CHECK(test_vec3_any_nan_is(0x008504f4u, 0.25f, 0.5f, 0.0f), "vertex offset");
    {
        const TestCall *w = test_nth_call(0x0026bb80u, 0u);
        const TestCall *g = test_nth_call(0x00146920u, 0u);
        const TestCall *gc = test_nth_call(0x0004f9a0u, 0u);
        TEST_CHECK(test_nth_ret(0x00283ea0u, 0x000575ecu, 0u)->ecx == TEST_SIM_FWD_PAL,
            "record matrix");
        TEST_CHECK(test_nth_ret(0x00283fb0u, 0x000575f5u, 0u)->ecx == f + 0x70u, "translation");
        TEST_CHECK(w->ret == 0x00057605u && w->arg[0] == 0x008504f4u && w->arg[1] == 0u &&
            w->arg[2] == f + 0x70u && w->esp == f - 0x10u, "wind");
        TEST_CHECK(g->ret == 0x00057f3cu && g->arg[0] == 0x00e0d690u &&
            g->arg[1] == test_f32_bits(4.0f) && g->arg[2] == test_f32_bits(6.0f), "ground");
        TEST_CHECK(gc->ret == 0x0005810eu && gc->arg[0] == GR_REC && gc->esp == f - 8u,
            "grid collide");
    }
    /* Distance passes: the column both ways, then each row both ways. */
    TEST_CHECK(test_count_calls(0x0004ed80u) == 12u, "distance passes %u",
        test_count_calls(0x0004ed80u));
    {
        const TestCall *c0 = test_nth_ret(0x0004ed80u, 0x00057b87u, 0u);
        const TestCall *c1 = test_nth_ret(0x0004ed80u, 0x00057ba4u, 0u);
        TEST_CHECK(c0->arg[0] == GR_NODES && c0->arg[1] == 1u && c0->arg[2] == 4u &&
            c0->arg[3] == 0x00c01000u, "column forward");
        TEST_CHECK(c1->arg[0] == GR_NODES + 4u * 0x40u && c1->arg[1] == 0xffffffffu &&
            c1->arg[2] == 4u && c1->arg[3] == 0x00c01000u, "column backward");
        for (unsigned j = 0u; j < 5u; ++j) {
            const TestCall *r0 = test_nth_ret(0x0004ed80u, 0x00057bd4u, j);
            const TestCall *r1 = test_nth_ret(0x0004ed80u, 0x00057bfau, j);
            TEST_CHECK(r0->arg[0] == GR_NODES + j * 0x40u && r0->arg[1] == 5u &&
                r0->arg[2] == 0u && r0->arg[3] == test_f32_bits(100.0f), "row %u forward", j);
            TEST_CHECK(r1->arg[0] == GR_NODES + j * 0x40u && r1->arg[1] == 0xfffffffbu &&
                r1->arg[2] == 0u, "row %u backward", j);
        }
    }
    TEST_CHECK(test_count_calls(0x0004fb80u) == 0u, "point collide without flag 4");
    return 1;
}

static int test_grid_update_impulses(void)
{
    static const struct {
        uint8_t bone; int8_t step; uint8_t count; float dir[3]; float scale;
    } e[5] = {
        { 0u, 1, 3u, { 1, 2, 4 }, 0.5f },
        { 0u, 1, 4u, { 1, 0, 0 }, 0.5f },
        { 1u, 1, 5u, { 0, 1, 0 }, 2.0f },
        { 1u, -1, 8u, { 0, 0, 1 }, 0.5f },
        { 1u, 1, 0u, { 9, 9, 9 }, 0.5f },
    };
    const uint32_t f = GU_FRAME;

    gu_rec(1u, 1u, 0);
    test_write_f32(gr_node(1u, 0u, 0u) + 0x20u, 900.0f);
    test_mat_translate(TEST_SIM_FWD_PAL + 64u, 5.0f, 5.0f, 5.0f);
    test_fill(GU_IMP, 0u, 0x1cu * 6u);
    test_fill(GU_INODES, 0u, 0x40u * 40u);
    for (unsigned i = 0u; i < 5u; ++i) {
        const uint32_t ent = GU_IMP + 0x1cu * i;
        const uint32_t base = GU_INODES + 0x200u * i;
        test_write_u8(ent, e[i].bone);
        test_write_u8(ent + 1u, (uint8_t)e[i].step);
        test_write_u8(ent + 2u, e[i].count);
        test_write_u32(ent + 4u, e[i].step < 0 ? base + 7u * 0x40u : base);
        test_write_vec4(ent + 8u, e[i].dir[0], e[i].dir[1], e[i].dir[2], 0.0f);
        test_write_f32(ent + 0x18u, e[i].scale);
        for (unsigned k = 0u; k < 8u; ++k) {
            test_write_vec4(base + k * 0x40u, (float)k, 0.0f, 0.0f, 1.0f);
        }
    }
    test_write_f32(GU_INODES + 0x400u + 2u * 0x40u + 0x20u, 900.0f);
    test_write_u8(GU_IMP + 0x1cu * 5u, 0xffu);
    test_write_u32(GR_REC + 0x78u, GU_IMP);
    gu_run(GR_REC, 1);
    test_mat_identity(TEST_SIM_FWD_PAL + 64u);
    if (!gu_exit_ok()) return 0;
    for (unsigned i = 0u; i < 5u; ++i) {
        const uint32_t base = GU_INODES + 0x200u * i;
        float s = 1.0f;
        for (unsigned k = 0u; k < 8u; ++k) {
            const unsigned node = e[i].step < 0 ? 7u - k : k;
            const uint32_t n = base + node * 0x40u;
            const int moved = k < e[i].count && !(i == 2u && node == 2u);
            if (moved) {
                TEST_CHECK(test_vec3_any_nan_is(n, (float)node + e[i].dir[0] * s,
                    e[i].dir[1] * s, e[i].dir[2] * s), "entry %u node %u (%g %g %g)", i, node,
                    test_read_f32(n), test_read_f32(n + 4u), test_read_f32(n + 8u));
            } else {
                TEST_CHECK(test_vec3_any_nan_is(n, (float)node, 0.0f, 0.0f),
                    "entry %u node %u untouched", i, node);
            }
            if (k < e[i].count) s = s * e[i].scale;
        }
    }
    TEST_CHECK(test_count_ret(0x00283ea0u, 0x000578a3u) == 2u &&
        test_nth_ret(0x00283ea0u, 0x000578a3u, 0u)->ecx == TEST_SIM_FWD_PAL &&
        test_nth_ret(0x00283ea0u, 0x000578a3u, 1u)->ecx == TEST_SIM_FWD_PAL + 64u,
        "impulse matrices");
    TEST_CHECK(test_count_ret(0x00284370u, 0x000578afu) == 5u, "impulse directions");
    for (unsigned i = 0u; i < 5u; ++i) {
        const TestCall *d = test_nth_ret(0x00284370u, 0x000578afu, i);
        TEST_CHECK(d->ecx == GU_IMP + 0x1cu * i + 8u && d->edx == f + 0x50u, "direction %u", i);
    }
    TEST_CHECK(test_read_u8(f + 0x13u) == 1u, "bone cache");
    return 1;
}

static int test_grid_update_close_and_floor(void)
{
    const uint32_t f = GU_FRAME;

    /* Closed 2-column grid, five rows: both free and stretched, b pinned,
       a pinned, not stretched, both pinned. */
    gu_rec(2u, 5u, 1);
    test_write_u8(GR_REC, 0u);
    {
        static const float a[5][3] = {
            { 0, 0, 0 }, { 0, 1, 0 }, { 0, 2, 0 }, { 0, 3, 0 }, { 0, 4, 0 },
        };
        static const float b[5][3] = {
            { 4, 0, 0 }, { 0, 1, 4 }, { 3, 2, 0 }, { 1, 3, 0 }, { 5, 4, 0 },
        };
        static const float rest[5] = { 2, 2, 1, 5, 1 };
        float ea[5][3], eb[5][3];
        for (unsigned j = 0u; j < 5u; ++j) {
            const uint32_t na = gr_node(5u, 0u, j), nb = gr_node(5u, 1u, j);
            test_write_vec4(na, a[j][0], a[j][1], a[j][2], 1.0f);
            test_write_vec4(na + 0x30u, a[j][0], a[j][1], a[j][2], 1.0f);
            test_write_vec4(nb, b[j][0], b[j][1], b[j][2], 1.0f);
            test_write_vec4(nb + 0x30u, b[j][0], b[j][1], b[j][2], 1.0f);
            test_write_f32(GU_ROWREST + 4u * j, rest[j]);
            memcpy(ea[j], a[j], sizeof ea[j]);
            memcpy(eb[j], b[j], sizeof eb[j]);
        }
        test_write_f32(gr_node(5u, 1u, 1u) + 0x20u, 900.0f);
        test_write_f32(gr_node(5u, 0u, 2u) + 0x20u, 900.0f);
        test_write_f32(gr_node(5u, 0u, 4u) + 0x20u, 900.0f);
        test_write_f32(gr_node(5u, 1u, 4u) + 0x20u, 900.0f);
        {
            /* row 0: both share half of the correction */
            const float d = test_ref_fast_sqrt(16.0f);
            const float x0 = ((d - 2.0f) / d) * 0.5f;
            const float x2 = x0 * -4.0f;
            ea[0][0] = 0.0f - x2;
            eb[0][0] = 4.0f + x2;
        }
        {
            /* row 1: a takes all of it along z */
            const float d = test_ref_fast_sqrt(16.0f);
            const float s = (d - 2.0f) / d;
            ea[1][2] = 0.0f - s * -4.0f;
        }
        {
            /* row 2: b takes all of it along x */
            const float d = test_ref_fast_sqrt(9.0f);
            const float s = (d - 1.0f) / d;
            eb[2][0] = 3.0f - s * 3.0f;
        }
        gu_run(GR_REC, 1);
        if (!gu_exit_ok()) return 0;
        for (unsigned j = 0u; j < 5u; ++j) {
            const uint32_t na = gr_node(5u, 0u, j);
            TEST_CHECK(test_vec3_any_nan_is(na, ea[j][0], ea[j][1], ea[j][2]),
                "row %u a (%g %g %g)", j, test_read_f32(na), test_read_f32(na + 4u),
                test_read_f32(na + 8u));
            TEST_CHECK(test_vec3_any_nan_is(gr_node(5u, 1u, j), eb[j][0], eb[j][1], eb[j][2]),
                "row %u b", j);
        }
        TEST_CHECK(test_count_ret(0x00282ef0u, 0x00057cccu) == 2u &&
            test_count_ret(0x00282ef0u, 0x00057dabu) == 1u &&
            test_count_ret(0x00282ef0u, 0x00057e90u) == 1u, "edge sqrt kinds");
        TEST_CHECK(test_read_f32(f + 0x14u) == 1.0f, "rest slot");
    }

    /* One column (+5 == 1): the edge pairs a node with itself, dist 0 reads
       as 1 and nothing moves. */
    gu_rec(1u, 2u, 1);
    test_write_u8(GR_REC, 0u);
    test_write_f32(GU_ROWREST, -1.0f);
    test_write_f32(GU_ROWREST + 4u, -1.0f);
    gu_run(GR_REC, 1);
    if (!gu_exit_ok()) return 0;
    TEST_CHECK(test_count_ret(0x00282ef0u, 0x00057cccu) == 2u &&
        test_read_f32(f + 0x1cu) == 0.0f, "self edge");
    TEST_CHECK(test_vec3_any_nan_is(gr_node(2u, 0u, 0u), 0.0f, 0.0f, 0.5f) &&
        test_vec3_any_nan_is(gr_node(2u, 0u, 1u), 0.0f, 1.0f, 0.5f), "self edge moved");

    /* Floor: 3 rows (remainder loop) and 6 rows (4-wide + remainder),
       each node 0.001 lower down the column, open flag 4 point collisions. */
    for (unsigned rows = 3u; rows <= 6u; rows += 3u) {
        float h0;
        gu_rec(2u, rows, 0);
        test_write_u32(GR_REC + 0x0cu, 4u);
        test_write_f32(GR_REC + 0x1cu, 2.0f);
        for (unsigned c = 0u; c < 2u; ++c) {
            for (unsigned k = 0u; k < rows; ++k) {
                const uint32_t n = gr_node(rows, c, k);
                test_write_vec4(n, (float)c, -1000.0f, 0.5f, 1.0f);
                test_write_vec4(n + 0x20u, 0.5f, 0.5f, 0.5f, 0.0f);
                test_write_vec4(n + 0x30u, (float)c, -1000.0f, 0.5f, 1.0f);
            }
        }
        test_write_f32(gr_node(rows, 1u, 1u) + 0x20u, 900.0f);
        mock_ground = 1.0f;
        gu_run(GR_REC, 1);
        mock_ground = -100.0f;
        if (!gu_exit_ok()) return 0;
        h0 = (float)((double)1.0f + (double)0.002f);
        TEST_CHECK(test_same_f32_any_nan(test_read_f32(f + 0x18u), h0), "floor slot");
        for (unsigned c = 0u; c < 2u; ++c) {
            float h = h0;
            for (unsigned k = 0u; k < rows; ++k) {
                const uint32_t n = gr_node(rows, c, k);
                if (c == 1u && k == 1u) {
                    TEST_CHECK(test_read_f32(n + 4u) == -1000.0f &&
                        test_read_f32(n + 0x20u) == 900.0f, "pinned floor");
                } else {
                    TEST_CHECK(test_same_f32_any_nan(test_read_f32(n + 4u), h) &&
                        test_vec3_any_nan_is(n + 0x20u, 0.0f, 0.0f, 0.0f),
                        "rows %u node %u %u y=%.9g want %.9g", rows, c, k,
                        test_read_f32(n + 4u), h);
                }
                h = h - 0.001f;
            }
        }
        TEST_CHECK(test_count_calls(0x0004fb80u) == 2u * rows, "point collides");
        for (unsigned k = 0u; k < rows; ++k) {
            const TestCall *p0 = test_nth_ret(0x0004fb80u, 0x000580eau, k);
            const TestCall *p1 = test_nth_ret(0x0004fb80u, 0x000580f4u, k);
            TEST_CHECK(p0->arg[0] == 0u && p0->arg[1] == gr_node(rows, 0u, k) &&
                p1->arg[1] == gr_node(rows, 1u, k), "point collide %u", k);
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 0x59c90 fighter_rope_update                                         */
/* ------------------------------------------------------------------ */

#define RP (TEST_SIM_DATA + 0x8000u)
#define RP_NODES (TEST_SIM_DATA + 0x8200u)
#define RP_IDS (TEST_SIM_DATA + 0x8100u)
#define RP_FRAME (((TEST_SIM_STACK - 4u) & 0xfffffff0u) - 0x54u - 0x0cu)

static void rope_setup(unsigned n, float rest)
{
    test_fill(RP, 0u, 0xa0u);
    test_fill(RP_NODES, 0u, 0x40u * 8u);
    test_write_u8(RP, (uint8_t)n);
    test_write_u8(RP + 4u, 0u);
    test_write_vec4(RP + 8u, 0.0f, 0.0f, 0.0f, 1.0f);
    test_write_u8(RP + 0x38u, 0u);
    test_write_vec4(RP + 0x3cu, 0.0f, -6.0f, 0.0f, 1.0f);
    test_write_f32(RP + 0x6cu, rest);
    test_write_f32(RP + 0x74u, 1.0f);
    test_write_f32(RP + 0x78u, 1.0f);
    test_write_u32(RP + 0x88u, 0x00c4a100u);
    test_write_u32(RP + 0x8cu, RP_IDS);
    test_write_u32(RP + 0x9cu, RP_NODES);
    test_write_u16(RP_IDS, 0x1234u);
}

static void rope_node(unsigned i, float x, float y, float z)
{
    test_write_vec4(RP_NODES + 0x40u * i, x, y, z, 1.0f);
    test_write_vec4(RP_NODES + 0x40u * i + 0x30u, x, y, z, 1.0f);
}

static void rope_run(void)
{
    call2(0x00059c90u, RP, 0u);
}

/* Pull point p toward/away from anchor q to the rest length when farther. */
static void rope_pull(float p[3], const float q[3], float rest)
{
    const float dz = p[2] - q[2], dy = p[1] - q[1], dx = p[0] - q[0];
    const float d = test_ref_fast_sqrt((dz * dz + dy * dy) + dx * dx);
    if (d > rest) {
        const float s = (d == 0.0f ? (1.0f - rest) / 1.0f : (d - rest) / d);
        p[0] = p[0] - s * dx;
        p[1] = p[1] - s * dy;
        p[2] = p[2] - s * dz;
    }
}

static int test_rope(void)
{
    const uint32_t f = RP_FRAME;

    /* An empty rope does nothing, not even the skin. */
    rope_setup(0u, 1.0f);
    test_write_u16(RP_IDS, 0xffffu);
    rope_run();
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) && test_ncalls == 0u &&
        recomp_runtime.registers.eax == TEST_SIM_EAX, "empty");

    /* Suspended: skin only for ids 0xffff / 0xfffe. */
    {
        static const uint16_t ids[3] = { 0xffffu, 0xfffeu, 0x1234u };
        test_write_u8(0x008783c9u, 1u);
        for (unsigned i = 0u; i < 3u; ++i) {
            rope_setup(3u, 1.5f);
            test_write_u16(RP_IDS, ids[i]);
            rope_run();
            TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK) &&
                test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_EBP,
                "suspended %u frame", i);
            TEST_CHECK(test_read_u32(f + 0x0cu) == test_f32_bits(1.5f), "rest slot");
            TEST_CHECK(recomp_runtime.registers.eax == ((RP_IDS & 0xffff0000u) | ids[i]),
                "id eax 0x%x", recomp_runtime.registers.eax);
            TEST_CHECK(test_ncalls == (i < 2u ? 1u : 0u), "suspended %u calls %u", i, test_ncalls);
            if (i < 2u) {
                TEST_CHECK(test_calls[0].addr == 0x00057010u && test_calls[0].ret == 0x0005a238u &&
                    test_calls[0].arg[0] == RP && test_calls[0].esp == f - 8u, "skin call");
            }
        }
        rope_setup(3u, 1.5f);
        test_write_u32(RP + 0x8cu, 0u);
        rope_run();
        TEST_CHECK(test_ncalls == 0u && recomp_runtime.registers.eax == 0u, "no id list");
        test_write_u8(0x008783c9u, 0u);
    }

    /* Three nodes, forward and backward pulls, chain calls, skin for 0xfffe. */
    {
        float n[3][3] = { { 0, -2, 0 }, { 0, -3, 0 }, { 0, -4, 0 } };
        const float a[3] = { 0, 0, 0 }, b[3] = { 0, -6, 0 };
        rope_setup(3u, 1.5f);
        test_write_u16(RP_IDS, 0xfffeu);
        for (unsigned i = 0u; i < 3u; ++i) rope_node(i, n[i][0], n[i][1], n[i][2]);
        rope_pull(n[0], a, 1.5f);
        rope_pull(n[1], n[0], 1.5f);
        rope_pull(n[2], n[1], 1.5f);
        rope_pull(n[2], b, 1.5f);
        rope_pull(n[1], n[2], 1.5f);
        rope_pull(n[0], n[1], 1.5f);
        {
            const float *from = a;
            for (unsigned i = 0u; i < 3u; ++i) {
                float seg[3];
                for (unsigned k = 0u; k < 3u; ++k) seg[k] = n[i][k] - from[k];
                for (unsigned k = 0u; k < 3u; ++k) n[i][k] = from[k] + seg[k];
                from = n[i];
            }
        }
        rope_run();
        TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "sim callee-saved");
        for (unsigned i = 0u; i < 3u; ++i) {
            const uint32_t nd = RP_NODES + 0x40u * i;
            TEST_CHECK(test_vec3_any_nan_is(nd, n[i][0], n[i][1], n[i][2]),
                "node %u (%.9g %.9g %.9g) want %.9g", i, test_read_f32(nd),
                test_read_f32(nd + 4u), test_read_f32(nd + 8u), n[i][1]);
        }
        TEST_CHECK(test_vec3_any_nan_is(RP + 0x28u, 0.0f, 0.0f, 0.0f) &&
            test_vec3_any_nan_is(RP + 0x5cu, 0.0f, -6.0f, 0.0f), "anchors");
        TEST_CHECK(test_count_ret(0x00283ea0u, 0x00059cfau) == 2u &&
            test_nth_ret(0x00283ea0u, 0x00059cfau, 0u)->ecx == TEST_SIM_FWD_PAL, "anchor matrices");
        TEST_CHECK(test_nth_ret(0x002842c0u, 0x00059d05u, 0u)->ecx == RP + 8u &&
            test_nth_ret(0x002842c0u, 0x00059d05u, 0u)->edx == RP + 0x28u &&
            test_nth_ret(0x002842c0u, 0x00059d05u, 1u)->ecx == RP + 0x3cu &&
            test_nth_ret(0x002842c0u, 0x00059d05u, 1u)->edx == RP + 0x5cu, "anchor points");
        TEST_CHECK(test_nth_ret(0x00284370u, 0x00059d18u, 0u)->ecx == RP + 0x18u &&
            test_nth_ret(0x00284370u, 0x00059d18u, 0u)->edx == f + 0x30u &&
            test_nth_ret(0x00284370u, 0x00059d18u, 1u)->ecx == RP + 0x4cu &&
            test_nth_ret(0x00284370u, 0x00059d18u, 1u)->edx == f + 0x20u, "anchor directions");
        {
            const TestCall *g = test_nth_call(0x00146920u, 0u);
            TEST_CHECK(g->ret == 0x00059d4au && g->arg[0] == 0x00e0d690u && g->arg[1] == 0u &&
                g->arg[2] == 0u, "ground");
        }
        TEST_CHECK(test_count_ret(0x0026bb80u, 0x00059e75u) == 3u &&
            test_count_ret(0x00282ef0u, 0x0005a026u) == 3u &&
            test_count_ret(0x00282ef0u, 0x0005a126u) == 3u &&
            test_count_ret(0x0004bfe0u, 0x0005a1efu) == 3u, "per-node calls");
        for (unsigned i = 0u; i < 3u; ++i) {
            const TestCall *w = test_nth_ret(0x0026bb80u, 0x00059e75u, i);
            const TestCall *ch = test_nth_ret(0x0004bfe0u, 0x0005a1efu, i);
            TEST_CHECK(w->arg[0] == f + 0x40u && w->arg[1] == 0u &&
                w->arg[2] == RP_NODES + 0x40u * i, "wind %u", i);
            TEST_CHECK(ch->arg[0] == 0x00c4a100u && ch->arg[1] == test_f32_bits(1.5f) &&
                ch->arg[2] == (i == 0u ? RP + 0x28u : RP_NODES + 0x40u * (i - 1u)) &&
                ch->arg[3] == RP_NODES + 0x40u * i + 0x10u, "chain %u", i);
        }
        TEST_CHECK(test_count_calls(0x00057010u) == 1u, "skin");
        TEST_CHECK(test_same_f32_any_nan(test_read_f32(f + 0x20u), 0.0f * 0.5f), "anchor step");
    }

    /* Two nodes: anchor step (dirA - dirB) / 1, floor clamp zeroes velocity. */
    {
        float n1[3];
        rope_setup(2u, 100.0f);
        test_write_vec4(RP + 0x18u, 1.0f, 0.0f, 0.0f, 0.0f);
        rope_node(0u, 0.0f, -1.0f, 0.0f);
        test_write_vec4(RP_NODES + 0x20u, 0.25f, 0.25f, 0.25f, 0.0f);
        rope_node(1u, 0.0f, 5.0f, 0.0f);
        mock_ground = 0.0f;
        rope_run();
        mock_ground = -100.0f;
        TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "floor callee-saved");
        {
            const float floor = (float)((double)0.0f + (double)0.003f);
            TEST_CHECK(test_vec3_any_nan_is(RP_NODES, 1.25f, floor, 0.25f),
                "floored node (%g %g %g)", test_read_f32(RP_NODES),
                test_read_f32(RP_NODES + 4u), test_read_f32(RP_NODES + 8u));
            TEST_CHECK(test_vec3_any_nan_is(RP_NODES + 0x20u, 0.0f, 0.0f, 0.0f),
                "velocity zeroed");
            for (unsigned k = 0u; k < 3u; ++k) {
                const float from = test_read_f32(RP_NODES + 4u * k);
                const float p = k == 1u ? 5.0f : 0.0f;
                n1[k] = from + (p - from);
            }
            TEST_CHECK(test_vec3_any_nan_is(RP_NODES + 0x40u, n1[0], n1[1], n1[2]),
                "second node");
        }
        TEST_CHECK(test_read_f32(f + 0x20u) == 1.0f && test_read_f32(f + 0x30u) == -1.0f,
            "anchor step %g %g %g %g", test_read_f32(f + 0x20u), test_read_f32(f + 0x24u),
            test_read_f32(f + 0x30u), test_read_f32(f + 0x34u));
    }

    /* One node: 1 / (n - 1) = +inf. */
    rope_setup(1u, 100.0f);
    test_write_vec4(RP + 0x18u, 1.0f, 0.0f, 0.0f, 0.0f);
    rope_node(0u, 0.0f, -1.0f, 0.0f);
    rope_run();
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK), "one node");
    TEST_CHECK(test_read_f32(f + 0x20u) == INFINITY && isnan(test_read_f32(f + 0x24u)) &&
        isnan(test_read_f32(f + 0x28u)), "inf step");
    TEST_CHECK(test_read_f32(f + 0x30u) == -INFINITY && isnan(test_read_f32(f + 0x34u)),
        "running offset");
    TEST_CHECK(test_vec3_any_nan_is(RP_NODES, 1.0f, -1.0f, 0.0f),
        "node offset by the first anchor");
    return 1;
}

static int run_suite(void)
{
    test_init_sim_ram();
    reset_mocks();
    return test_grid_collide() &&
        test_point_collide() &&
        test_grid_update_gates() &&
        test_grid_update_nodes() &&
        (reset_mocks(), test_grid_update_impulses()) &&
        test_grid_update_close_and_floor() &&
        test_rope();
}

int main(void)
{
    return test_run_ram_modes(run_suite, "game_cloth_grid_rope_test");
}
