/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for 0x284e10 matrix_invert_sse (game_render_xform.c), the
   0x4b8a0/0x4b920 limb-axis matrix builders (game_pose_shapes.c) and 0x53680
   fighter_accessory_item_update (game_fighter_accessory.c), plus lookup
   ownership and RECOMP_DECOMP enablement for every fighter cloth, grid,
   rope and accessory body.

   Guest calls go through recomp_dispatch_indirect_site, which logs every call
   (target, ESP, return address, registers and stack arguments). Unbound
   callees are mocked; bound matrix, math and shape callees run for real. */
#include "game_decomp_test_harness.h"

#define RET0 0x00cafe00u        /* return address written by test_sim_run */
#define CURRENT RECOMP_GAME_MATRIX_CURRENT
#define MATRIX_TOP 0x00ea60c0u

static float mock_ground, mock_stage_dist, mock_slope_height, mock_rest_height;
static uint32_t mock_eax_110470, mock_attach_matrix, mock_stage_code, mock_stage_angle;
static uint32_t mock_eax_145080, mock_eax_286790;
static int mock_invert;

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
    case 0x00146920u: test_x87_push((double)mock_ground); break; /* ground height */
    case 0x00110470u: r->eax = mock_eax_110470; break;
    case 0x0004b870u: r->eax = mock_attach_matrix; break;
    case 0x00146230u: /* stage query (0, angle*, dist*, x, z) */
        test_write_u32(test_read_u32(sp + 8u), mock_stage_angle);
        test_write_f32(test_read_u32(sp + 12u), mock_stage_dist);
        r->eax = mock_stage_code;
        break;
    case 0x00145080u: r->eax = mock_eax_145080; break;
    case 0x00286790u: r->eax = mock_eax_286790; break;
    case 0x0004b810u: test_x87_push((double)mock_slope_height); break;
    case 0x0004dc40u: test_x87_push((double)mock_rest_height); break;
    case 0x00285760u: /* matrix to angles: three u16 at EDX, +4, +8 */
        test_write_u16(r->edx, 0x0111u);
        test_write_u16(r->edx + 4u, 0x0222u);
        test_write_u16(r->edx + 8u, 0x0333u);
        break;
    case 0x00288aa0u: case 0x0004ba10u: case 0x00285260u: case 0x00144890u:
        break;
    default:
        if (address == 0x002847f0u && mock_invert) break;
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

/* A bound matrix routine with ECX and one stack argument. */
static void ref_matrix_call(uint32_t address, uint32_t ecx, uint32_t arg)
{
    const RecompRuntime saved = recomp_runtime;

    recomp_runtime.registers.esp = TEST_REF_ESP;
    recomp_runtime.registers.ecx = ecx;
    test_write_u32(TEST_REF_ESP + 4u, arg);
    test_lookup_decomp(address)();
    recomp_runtime = saved; /* registers only; the guest RAM result stays */
}

/* Sine table plus identity bone palettes past the eight test_init_sim_ram sets. */
static void init_ram_extras(void)
{
    test_init_sine_table();
    for (unsigned i = 8u; i < 32u; ++i) {
        test_mat_identity(TEST_SIM_INV_PAL + i * 64u);
        test_mat_identity(TEST_SIM_FWD_PAL + i * 64u);
        test_mat_identity(TEST_SIM_AXIS_INV + i * 64u);
        test_mat_identity(TEST_SIM_AXIS_FWD + i * 64u);
    }
}

static void reset_mocks(void)
{
    mock_ground = mock_rest_height = -100.0f;
    mock_stage_dist = mock_slope_height = 0.0f;
    mock_eax_110470 = mock_attach_matrix = mock_stage_code = mock_stage_angle = 0u;
    mock_eax_145080 = 0u;
    mock_eax_286790 = 1u;
    mock_invert = 0;
}

/* ------------------------------------------------------------------ */
/* Lookup and group enablement                                         */
/* ------------------------------------------------------------------ */

static int test_lookups(void)
{
    static const struct { uint32_t addr; RecompFunction (*lookup)(uint32_t); } owned[] = {
        { 0x4ce80u, recomp_cloth_collide_lookup_manual },
        { 0x4d290u, recomp_cloth_collide_lookup_manual },
        { 0x4d4e0u, recomp_cloth_collide_lookup_manual },
        { 0x4d6d0u, recomp_cloth_collide_lookup_manual },
        { 0x4d920u, recomp_cloth_collide_lookup_manual },
        { 0x4f9a0u, recomp_cloth_collide_lookup_manual },
        { 0x4fb80u, recomp_cloth_collide_lookup_manual },
        { 0x51f20u, recomp_fighter_cloth_lookup_manual },
        { 0x57550u, recomp_fighter_cloth_grid_lookup_manual },
        { 0x4bb60u, recomp_fighter_rope_lookup_manual },
        { 0x4bde0u, recomp_fighter_rope_lookup_manual },
        { 0x4df20u, recomp_fighter_rope_lookup_manual },
        { 0x4ed80u, recomp_fighter_rope_lookup_manual },
        { 0x59c90u, recomp_fighter_rope_lookup_manual },
        { 0x4b8a0u, recomp_pose_shapes_lookup_manual },
        { 0x4b920u, recomp_pose_shapes_lookup_manual },
        { 0x53680u, recomp_fighter_accessory_lookup_manual },
        { 0x284e10u, recomp_render_xform_lookup_manual },
    };
    const char *env = getenv("RECOMP_DECOMP");

    for (unsigned i = 0u; i < sizeof owned / sizeof owned[0]; ++i) {
        TEST_CHECK(owned[i].lookup(owned[i].addr) != NULL, "own 0x%x", owned[i].addr);
        TEST_CHECK(owned[i].lookup(owned[i].addr + 1u) == NULL, "own+1 0x%x", owned[i].addr);
        if (env == NULL) {
            TEST_CHECK(recomp_game_decomp_lookup_manual(owned[i].addr) != NULL, "top 0x%x",
                owned[i].addr);
        }
    }
    TEST_CHECK(recomp_fighter_cloth_lookup_manual(0x4ce80u) == NULL, "cloth moved 0x4ce80");
    TEST_CHECK(recomp_fighter_accessory_lookup_manual(0x284e10u) == NULL, "acc moved 0x284e10");
    TEST_CHECK(recomp_fighter_cloth_grid_lookup_manual(0x59c90u) == NULL, "grid moved 0x59c90");
    TEST_CHECK(recomp_fighter_mesh_lookup_manual(0x4bb60u) == NULL, "mesh moved 0x4bb60");
    TEST_CHECK(recomp_fighter_mesh_lookup_manual(0x4bde0u) == NULL, "mesh moved 0x4bde0");
    TEST_CHECK(recomp_fighter_mesh_lookup_manual(0x4df20u) == NULL, "mesh moved 0x4df20");
    TEST_CHECK(recomp_fighter_mesh_lookup_manual(0x4ed80u) == NULL, "mesh moved 0x4ed80");
    {
        static const struct { const char *list, *group; bool want; } cases[] = {
            { NULL, "fighter_cloth", true }, { "none", "fighter_cloth_grid", false },
            { "fighter_cloth", "fighter_cloth", true },
            { "fighter_cloth", "fighter_cloth_grid", false },
            { "fighter_cloth_grid", "fighter_cloth", false },
            { "fighter_cloth_grid", "fighter_cloth_grid", true },
            { "game_math,fighter_accessory", "fighter_accessory", true },
            { "fighter_accessory,game_math", "fighter_cloth", false },
            { "fighter_accessoryx", "fighter_accessory", false },
        };
        for (unsigned i = 0u; i < sizeof cases / sizeof cases[0]; ++i) {
            TEST_CHECK(recomp_game_decomp_enabled(cases[i].list, cases[i].group) == cases[i].want,
                "enabled case %u", i);
        }
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 0x284e10 matrix_invert_sse                                          */
/* ------------------------------------------------------------------ */

#define INV_SRC (TEST_SIM_DATA + 0x9000u)
#define INV_BASE (((TEST_SIM_STACK - 4u) & 0xfffffff0u) - 0xe0u)

static void invert_run(void)
{
    test_sim_enter();
    recomp_runtime.registers.ecx = INV_SRC;
    test_sim_run(0x00284e10u, TEST_SIM_STACK, NULL, 0u);
}

static int test_matrix_invert(void)
{
    const RecompRegisters *const r = &recomp_runtime.registers;
    /* Identity: rows 0-2 non-zero, Gauss-Jordan with ECX unchanged. */
    static const struct { float m[16]; uint32_t mask[4]; } cases[2] = {
        { { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 }, { ~0u, ~0u, ~0u, 0u } },
        { { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4 }, { 0u, 0u, 0u, ~0u } },
    };
    mock_invert = 1;
    for (unsigned i = 0u; i < 2u; ++i) {
        const TestCall *c = &test_calls[0];
        test_mat_write(INV_SRC, cases[i].m);
        if (i == 1u) test_write_f32(INV_SRC + 0x2cu, NAN);
        invert_run();
        TEST_CHECK(r->esp == TEST_SIM_STACK + 4u && r->ebp == TEST_SIM_EBP && r->ecx == INV_SRC,
            "case %u exit", i);
        TEST_CHECK(test_ncalls == 1u && c->addr == 0x002847f0u && c->ecx == INV_SRC &&
            c->eax == 0xffffffffu && c->esp == INV_BASE - 4u && c->ret == 0x00285175u &&
            c->ebp == TEST_SIM_STACK - 4u, "case %u call", i);
        TEST_CHECK(test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_EBP &&
            test_read_u32(INV_BASE + 0x1cu) == INV_SRC, "case %u frame", i);
        for (unsigned k = 0u; k < 4u; ++k) {
            TEST_CHECK(test_read_u32(INV_BASE + 4u * k) == cases[i].mask[k],
                "case %u mask %u", i, k);
        }
    }
    mock_invert = 0;

    /* All +-0 in rows 0-2: the inline Cramer path, det 0, every cell NaN. */
    {
        const float m[16] = { 0, -0.0f, 0, 0, -0.0f, 0, 0, -0.0f, 0, 0, -0.0f, 0, 1, 2, 3, 4 };
        test_mat_write(INV_SRC, m);
        invert_run();
        TEST_CHECK(test_ncalls == 0u, "cramer calls");
        TEST_CHECK(r->esp == TEST_SIM_STACK + 4u && r->ebp == TEST_SIM_EBP &&
            r->eax == 0x00ea60b0u &&
            r->ecx == 0x00ea60b8u && r->edx == 0x00ea60a8u, "cramer exit");
        for (unsigned k = 0u; k < 16u; ++k) {
            TEST_CHECK(isnan(test_read_f32(CURRENT + 4u * k)), "cramer cell %u", k);
        }
        TEST_CHECK(test_read_u32(INV_BASE + 0x10u) == 0xccccccccu &&
            test_read_u32(INV_BASE + 0x18u) == 0xccccccccu &&
            test_read_u32(INV_BASE + 0x1cu) == INV_SRC, "slot 0x10 kept");
        TEST_CHECK(isinf(test_read_f32(INV_BASE + 0x20u)), "reciprocal slot");
    }

    /* Real Gauss-Jordan: a translation inverts exactly. */
    test_mat_translate(INV_SRC, 1.0f, -2.0f, 3.0f);
    invert_run();
    TEST_CHECK(r->esp == TEST_SIM_STACK + 4u && r->ebp == TEST_SIM_EBP, "gj exit");
    TEST_CHECK(test_read_f32(CURRENT + 0x30u) == -1.0f && test_read_f32(CURRENT + 0x34u) == 2.0f &&
        test_read_f32(CURRENT + 0x38u) == -3.0f && test_read_f32(CURRENT) == 1.0f &&
        test_read_f32(CURRENT + 0x14u) == 1.0f && test_read_f32(CURRENT + 0x28u) == 1.0f,
        "gj inverse");
    return 1;
}

/* ------------------------------------------------------------------ */
/* 0x4b8a0 / 0x4b920 limb axis matrices                                */
/* ------------------------------------------------------------------ */

/* The reference: load the bone matrix, rotate by -x, -y, -z. */
static void limb_ref(uint32_t bone_matrix, uint32_t ax, uint32_t ay, uint32_t az,
    float out[16])
{
    float saved[16];
    memcpy(saved, recomp_memory(CURRENT, 64u), 64u);
    ref_matrix_call(0x00283ea0u, bone_matrix, 0u);
    ref_matrix_call(0x002852c0u, 0u, 0u - ax);
    ref_matrix_call(0x002853e0u, 0u, 0u - ay);
    ref_matrix_call(0x00285500u, 0u, 0u - az);
    memcpy(out, recomp_memory(CURRENT, 64u), 64u);
    memcpy(recomp_memory(CURRENT, 64u), saved, 64u);
}

static int mat_is(uint32_t a, const float m[16])
{
    for (unsigned i = 0u; i < 16u; ++i) {
        if (!test_same_f32_any_nan(test_read_f32(a + 4u * i), m[i])) return 0;
    }
    return 1;
}

/* M * inverse ~ identity. */
static int inverse_ok(uint32_t m, uint32_t inv)
{
    for (unsigned r = 0u; r < 4u; ++r) {
        for (unsigned c = 0u; c < 4u; ++c) {
            float s = 0.0f;
            for (unsigned k = 0u; k < 4u; ++k) {
                s += test_read_f32(m + (r * 4u + k) * 4u) * test_read_f32(inv + (k * 4u + c) * 4u);
            }
            if (fabsf(s - (r == c ? 1.0f : 0.0f)) > 1e-5f) return 0;
        }
    }
    return 1;
}

static int test_limb_axis_build(void)
{
    const RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t bone = 0x00875c20u + ((1u << 5) + 3u) * 64u;
    float want[16];

    test_mat_translate(bone, 1.0f, 2.0f, 3.0f);
    test_write_f32(bone + 4u, 0.5f);
    limb_ref(bone, 0x4000u, 0u, 0x1000u, want);
    test_sim_enter();
    test_sim_run(0x0004b8a0u, TEST_SIM_STACK,
        (const uint32_t[]){ 1u, 3u, 0x85u, 0x4000u, 0u, 0x1000u }, 6u);
    TEST_CHECK(r->esp == TEST_SIM_STACK + 4u && r->esi == TEST_SIM_ESI && r->edi == TEST_SIM_EDI &&
        r->ebp == TEST_SIM_EBP, "exit");
    TEST_CHECK(test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_ESI &&
        test_read_u32(TEST_SIM_STACK - 8u) == TEST_SIM_EDI &&
        test_read_u32(TEST_SIM_STACK - 0x0cu) == 0x0004b905u &&
        test_read_u32(TEST_SIM_STACK - 0x10u) == TEST_SIM_EBP,
        "frame");
    TEST_CHECK(mat_is(TEST_SIM_AXIS_FWD + 5u * 64u, want), "limb slot");
    TEST_CHECK(inverse_ok(TEST_SIM_AXIS_FWD + 5u * 64u, TEST_SIM_AXIS_INV + 5u * 64u),
        "inverse slot");
    {
        static const struct { uint32_t addr, ret, esp; } seq[] = {
            { 0x00283ea0u, 0x0004b8c7u, TEST_SIM_STACK - 0x0cu },
            { 0x002852c0u, 0x0004b8d3u, TEST_SIM_STACK - 0x10u },
            { 0x002853e0u, 0x0004b8dfu, TEST_SIM_STACK - 0x14u },
            { 0x00285500u, 0x0004b8ebu, TEST_SIM_STACK - 0x18u },
            { 0x00283ed0u, 0x0004b8feu, TEST_SIM_STACK - 0x0cu },
            { 0x00284e10u, 0x0004b905u, TEST_SIM_STACK - 0x0cu },
        };
        unsigned j = 0u;
        for (unsigned i = 0u; i < test_ncalls && j < 6u; ++i) {
            const TestCall *c = &test_calls[i];
            if (c->addr == 0x002847f0u) continue;
            TEST_CHECK(c->addr == seq[j].addr && c->ret == seq[j].ret && c->esp == seq[j].esp,
                "call %u 0x%x ret 0x%x esp 0x%x", j, c->addr, c->ret, c->esp);
            ++j;
        }
        TEST_CHECK(test_nth_call(0x00283ea0u, 0u)->ecx == bone &&
            test_nth_call(0x002852c0u, 0u)->arg[0] == 0xffffc000u &&
            test_nth_call(0x00285500u, 0u)->arg[0] == 0xfffff000u, "load and rotations");
        TEST_CHECK(test_nth_call(0x00283ed0u, 0u)->ecx == TEST_SIM_AXIS_FWD + 5u * 64u &&
            test_nth_call(0x00284e10u, 0u)->ecx == TEST_SIM_AXIS_FWD + 5u * 64u,
            "store and invert");
        {
            const TestCall *tail = test_nth_call(0x00283ed0u, 1u);
            TEST_CHECK(test_count_calls(0x00283ed0u) == 2u &&
                tail->ecx == TEST_SIM_AXIS_INV + 5u * 64u &&
                tail->esp == TEST_SIM_STACK && tail->ret == RET0, "tail store");
        }
    }
    return 1;
}

static int test_limb_axes_build(void)
{
    static const uint32_t args[8][5] = {
        { 0x08u, 0x84u, 0x0000u, 0xffffc000u, 0x0000u },
        { 0x04u, 0x85u, 0x0000u, 0x00004000u, 0x0000u },
        { 0x06u, 0x82u, 0xffffc000u, 0x0000u, 0xffffc000u },
        { 0x07u, 0x83u, 0xffffc000u, 0x8000u, 0x00004000u },
        { 0x0eu, 0x88u, 0x0000u, 0x00004000u, 0x0000u },
        { 0x0au, 0x89u, 0x0000u, 0xffffc000u, 0x0000u },
        { 0x0cu, 0x86u, 0xffffc000u, 0x0000u, 0x00004000u },
        { 0x0du, 0x87u, 0xffffc000u, 0x8000u, 0xffffc000u },
    };
    static const uint32_t rets[8] = { 0x0004b943u, 0x0004b959u, 0x0004b972u, 0x0004b991u,
        0x0004b9a7u, 0x0004b9bdu, 0x0004b9d9u, 0x0004b9f5u };
    static const uint32_t esps[8] = {
        TEST_SIM_STACK - 0x20u, TEST_SIM_STACK - 0x38u, TEST_SIM_STACK - 0x50u,
        TEST_SIM_STACK - 0x20u, TEST_SIM_STACK - 0x38u, TEST_SIM_STACK - 0x50u,
        TEST_SIM_STACK - 0x20u, TEST_SIM_STACK - 0x38u
    };
    float before[16];

    for (unsigned b = 0u; b < 32u; ++b) {
        test_mat_translate(0x00875c20u + ((1u << 5) + b) * 64u, (float)b, 1.0f, -2.0f);
    }
    test_mat_translate(CURRENT, 9.0f, 8.0f, 7.0f);
    memcpy(before, recomp_memory(CURRENT, 64u), 64u);
    test_write_u32(MATRIX_TOP, 0x00e9f000u);
    test_sim_enter();
    test_sim_run(0x0004b920u, TEST_SIM_STACK, (const uint32_t[]){ 0x00001201u }, 1u);
    TEST_CHECK(recomp_runtime.registers.esp == TEST_SIM_STACK + 4u &&
        recomp_runtime.registers.esi == TEST_SIM_ESI &&
        test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_ESI, "exit");
    TEST_CHECK(mat_is(CURRENT, before) && test_read_u32(MATRIX_TOP) == 0x00e9f000u,
        "matrix stack restored");
    {
        const TestCall *push = test_nth_call(0x002840d0u, 0u);
        const TestCall *pop = test_nth_call(0x00284140u, 0u);
        TEST_CHECK(test_count_calls(0x002840d0u) == 1u && push->ecx == 0u &&
            push->ret == 0x0004b928u && push->esp == TEST_SIM_STACK - 8u, "push");
        TEST_CHECK(test_count_calls(0x00284140u) == 1u && pop->ecx == 1u &&
            pop->esp == TEST_SIM_STACK &&
            pop->ret == RET0, "tail pop");
    }
    TEST_CHECK(test_count_calls(0x0004b8a0u) == 8u, "builds");
    for (unsigned i = 0u; i < 8u; ++i) {
        const TestCall *c = test_nth_call(0x0004b8a0u, i);
        const uint32_t slot = (args[i][1] - 0x80u) * 64u;
        float want[16];
        TEST_CHECK(c->ret == rets[i] && c->esp == esps[i] && c->arg[0] == 1u &&
            c->arg[1] == args[i][0] && c->arg[2] == args[i][1] && c->arg[3] == args[i][2] &&
            c->arg[4] == args[i][3] && c->arg[5] == args[i][4], "build %u", i);
        limb_ref(0x00875c20u + ((1u << 5) + args[i][0]) * 64u, args[i][2], args[i][3],
            args[i][4], want);
        TEST_CHECK(mat_is(TEST_SIM_AXIS_FWD + slot, want), "limb %u", i);
        TEST_CHECK(inverse_ok(TEST_SIM_AXIS_FWD + slot, TEST_SIM_AXIS_INV + slot), "inverse %u", i);
    }
    for (unsigned s = 0u; s < 32u; ++s) test_mat_identity(TEST_SIM_AXIS_FWD + s * 64u);
    for (unsigned s = 0u; s < 32u; ++s) test_mat_identity(TEST_SIM_AXIS_INV + s * 64u);
    test_mat_identity(CURRENT);
    return 1;
}

/* ------------------------------------------------------------------ */
/* 0x53680 fighter_accessory_item_update                               */
/* ------------------------------------------------------------------ */

#define IT (TEST_SIM_DATA + 0xa000u)
#define IT_MODELS (TEST_SIM_DATA + 0xa100u)
#define IT_MODEL (TEST_SIM_DATA + 0xa200u)
#define IT_ATTACH (TEST_SIM_DATA + 0xa300u)
#define IT_S (((TEST_SIM_STACK - 4u) & 0xfffffff0u) - 0xc4u - 0x0cu)
#define FIGHTER0 0x0087ae30u

static void item_setup(uint8_t mode, uint8_t state)
{
    test_fill(IT, 0u, 0x80u);
    test_write_u8(IT, mode);
    test_write_u8(IT + 1u, state);
    test_write_u16(IT + 0x0au, 1u);
    test_write_vec4(IT + 0x70u, 1.0f, 2.0f, 3.0f, 1.0f);
    test_write_u32(0x0080b7a4u, IT_MODELS);
    test_write_u32(IT_MODELS + 4u, IT_MODEL);
    test_write_u8(0x008783a9u, 2u);
    test_write_u8(0x0087cfa4u + 2u, 0x33u);
    test_write_u8(0x00877c20u, 0x44u);
    test_fill(FIGHTER0, 0u, 0x94u);
    test_write_u16(0x00df3e2cu, 0u);
    test_write_u8(0x008783c9u, 0u);
    test_write_u8(0x0087d225u, 0u);
    test_write_u32(0x008504ecu, 0u);
    test_write_u8(0x00850508u + 1u, 0x77u);
    test_mat_translate(IT_ATTACH, 1.0f, 2.0f, 3.0f);
    mock_attach_matrix = IT_ATTACH;
    test_fill(0x008793f0u, 0u, 0x400u);
    test_fill(0x0064c028u, 0u, 0x28u);
}

/* Fighter 0 in a pickup/snatch move at the given frame. */
static void fighter_move(uint16_t move, uint16_t frame)
{
    test_write_u8(FIGHTER0 + 1u, 6u);
    test_write_u16(FIGHTER0 + 0x32u, move);
    test_write_u8(FIGHTER0 + 0x37u, 0x0du);
    test_write_u16(0x00df3e2cu, frame);
}

/* Fighter 0 state shared by the held-item damage cases. */
static void fighter_hit(void)
{
    test_write_u8(FIGHTER0 + 0x37u, 9u);
    test_write_u8(FIGHTER0 + 0x4fu, 3u);
    test_write_u16(FIGHTER0 + 0x26u, 5u);
    test_write_u16(FIGHTER0 + 0x2cu, 3u);
}

static void item_run(void)
{
    test_sim_enter();
    test_sim_run(0x00053680u, TEST_SIM_STACK, (const uint32_t[]){ 0u, 1u, IT }, 3u);
}

static int item_exit_ok(void)
{
    const uint32_t slot60 = test_read_u32(IT_S + 0x60u);
    TEST_CHECK(test_sim_callee_saved(TEST_SIM_STACK),
        "callee-saved esp=0x%x", recomp_runtime.registers.esp);
    TEST_CHECK(test_read_u32(TEST_SIM_STACK - 4u) == TEST_SIM_EBP &&
        test_read_u32(IT_S + 8u) == TEST_SIM_EBX &&
        test_read_u32(IT_S + 4u) == TEST_SIM_ESI && test_read_u32(IT_S) == TEST_SIM_EDI &&
        (slot60 == 0u || slot60 == 0x99u), "frame");
    return 1;
}

/* The common prologue: identity, translate to +0x70, rotate z/y/x, store. */
static int item_prologue_ok(int flown)
{
    static const struct { uint32_t addr, ret; } seq[] = {
        { 0x00283e50u, 0x000536beu }, { 0x00284070u, 0x000536cau }, { 0x00285500u, 0x000536d4u },
        { 0x002853e0u, 0x000536deu }, { 0x002852c0u, 0x000536e8u }, { 0x00283ed0u, 0x000536f7u },
    };
    TEST_CHECK(test_ncalls >= 6u, "prologue calls");
    for (unsigned i = 0u; i < 6u; ++i) {
        TEST_CHECK(test_calls[i].addr == seq[i].addr && test_calls[i].ret == seq[i].ret,
            "prologue %u 0x%x", i, test_calls[i].addr);
    }
    TEST_CHECK(test_calls[1].ecx == IT + 0x70u && test_calls[5].ecx == IT_S + 0x80u,
        "prologue ecx");
    TEST_CHECK(test_read_u32(IT_S + 0x6cu) == IT + 0x70u &&
        test_read_u32(IT_S + 0x64u) == IT_MODEL &&
        (flown || (test_read_u32(IT_S + 0x10u) == 0u && test_read_u8(IT_S + 0x28u) == 0x33u)),
        "item slots");
    return 1;
}

/* The visible draw tail after `from` (index of the first draw call). */
static int item_draw_ok(unsigned from)
{
    static const uint32_t seq[4][2] = {
        { 0x00283ed0u, 0x00054007u }, { 0x00285760u, 0x0005401au },
        { 0x00283fb0u, 0x00054047u }, { 0x00288aa0u, 0x00054050u },
    };
    const TestCall *c = &test_calls[from];
    TEST_CHECK(test_ncalls == from + 4u, "draw calls %u want %u", test_ncalls, from + 4u);
    for (unsigned i = 0u; i < 4u; ++i) {
        TEST_CHECK(c[i].addr == seq[i][0] && c[i].ret == seq[i][1], "draw %u", i);
    }
    TEST_CHECK(c[0].ecx == IT_S + 0x80u && c[1].ecx == IT_S + 0x80u && c[1].edx == IT_S + 0xc4u &&
        c[2].ecx == IT + 0x70u && c[3].ecx == IT_MODEL, "draw ecx");
    TEST_CHECK(test_read_u16(IT + 0x12u) == 0x0111u && test_read_u16(IT + 0x14u) == 0x0222u &&
        test_read_u16(IT + 0x16u) == 0x0333u, "angles");
    return 1;
}

static int test_item_gates_and_resting(void)
{
    /* Disabled item. */
    item_setup(3u, 1u);
    item_run();
    if (!item_exit_ok()) return 0;
    TEST_CHECK(test_ncalls == 0u && test_read_u32(IT_S + 0x60u) == 0u, "disabled");

    /* Resting, picked up by move 0xd6 past frame 15. */
    item_setup(1u, 0u);
    fighter_move(0xd6u, 0x10u);
    mock_eax_110470 = 1u;
    item_run();
    if (!item_exit_ok() || !item_prologue_ok(0)) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 6u, "picked up");
    TEST_CHECK(test_calls[6].addr == 0x00110470u && test_calls[6].ret == 0x00054823u &&
        test_calls[6].arg[0] == FIGHTER0, "pickup check");
    if (!item_draw_ok(7u)) return 0;
    TEST_CHECK(test_vec3_any_nan_is(IT + 0x70u, 1.0f, 2.0f, 3.0f), "position");
    {
        static const float m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 1, 2, 3, 1 };
        TEST_CHECK(mat_is(IT_S + 0x80u, m), "item matrix");
    }
    /* Frame 15: stays at rest, and a resting item is not drawn. */
    item_setup(1u, 0u);
    fighter_move(0xd6u, 0x0fu);
    item_run();
    if (!item_exit_ok()) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 0u && test_ncalls == 7u, "frame 15 rest");
    /* Suspended: no pickup check. */
    item_setup(1u, 0u);
    test_write_u8(0x008783c9u, 1u);
    item_run();
    test_write_u8(0x008783c9u, 0u);
    TEST_CHECK(test_ncalls == 6u, "suspended rest");
    return 1;
}

static int test_item_held(void)
{
    /* Knocked off: damage reaches +4, state 2. */
    item_setup(1u, 1u);
    test_write_u8(IT + 2u, 9u);
    test_write_u8(IT + 4u, 8u);
    test_write_u8(IT + 5u, 1u);
    test_write_u8(IT + 6u, 1u);
    test_write_u16(IT + 0x0cu, 0x10u); test_write_u16(IT + 0x0eu, 0x20u);
    test_write_u16(IT + 0x10u, 0x30u);
    fighter_hit();
    item_run();
    if (!item_exit_ok() || !item_prologue_ok(0)) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 2u && test_read_u8(IT + 7u) == 0x33u &&
        test_read_u8(IT + 8u) == 0x44u, "knocked off");
    TEST_CHECK(test_read_u8(0x00850508u + 1u) == 0u, "airborne cleared");
    {
        static const struct { uint32_t addr, ret; } seq[] = {
            { 0x0004b870u, 0x0005374au }, { 0x00283ea0u, 0x00053754u },
            { 0x00284070u, 0x00053763u }, { 0x00285500u, 0x00053774u },
            { 0x002853e0u, 0x0005377eu }, { 0x002852c0u, 0x00053788u },
            { 0x00283ed0u, 0x00053797u },
        };
        const TestCall *c = test_calls;
        for (unsigned i = 0u; i < 7u; ++i) {
            TEST_CHECK(c[6u + i].addr == seq[i].addr && c[6u + i].ret == seq[i].ret,
                "held %u", i);
        }
        TEST_CHECK(c[6].arg[0] == 9u && c[7].ecx == IT_ATTACH && c[8].ecx == IT + 0x40u &&
            c[9].arg[0] == 0x30u && c[10].arg[0] == 0x20u && c[11].arg[0] == 0x10u &&
            c[12].ecx == IT_S + 0x80u, "held args");
        if (!item_draw_ok(13u)) return 0;
    }
    /* One short of the damage: stays held, remembers its position. */
    item_setup(1u, 1u);
    test_write_u8(IT + 4u, 9u);
    fighter_hit();
    item_run();
    TEST_CHECK(test_read_u8(IT + 1u) == 1u && test_count_calls(0x00283fb0u) == 1u,
        "not enough damage");
    /* Not hit: the position lands in +0x60. */
    item_setup(1u, 1u);
    item_run();
    TEST_CHECK(test_read_u8(IT + 1u) == 1u && test_vec3_any_nan_is(IT + 0x60u, 1.0f, 2.0f, 3.0f),
        "held position");
    TEST_CHECK(test_nth_ret(0x00283fb0u, 0x000539e3u, 0u)->ecx == IT + 0x60u, "held translation");
    /* Thrown with the holder (+0x5d == 1): velocity, spins, still state 1. */
    {
        const uint32_t motion = 0x008783f0u + (32u << 5);
        for (int clamp = 0; clamp < 2; ++clamp) {
            float vel[3] = { 0.5f, 0.0f, 0.0f };
            const float speed = clamp ? 0.075f :
                (float)((double)test_ref_fast_sqrt(0.25f) * (double)0.1f);
            item_setup(1u, 1u);
            test_write_u8(FIGHTER0 + 0x37u, 9u);
            test_write_u8(FIGHTER0 + 0x4fu, 3u);
            test_write_u8(FIGHTER0 + 0x5du, 1u);
            test_write_f32(IT + 0x28u, clamp ? 1.0f : 0.1f);
            test_write_vec4(IT + 0x60u, 1.0f, 2.0f, 3.0f, 0.0f);
            test_write_u8(0x00877ca4u + 1u, 0u);
            test_write_vec4(motion, 0.5f, 0.0f, 0.0f, 0.0f);
            test_write_vec4(motion + 0x10u, 0.0f, 0.0f, 0.0f, 0.0f);
            item_run();
            if (!item_exit_ok()) return 0;
            test_ref_set_length(vel, speed);
            TEST_CHECK(test_read_u8(IT + 1u) == 1u, "throw keeps state");
            TEST_CHECK(test_same_f32_any_nan(test_read_f32(IT_S + 0x10u), speed), "speed %.9g",
                test_read_f32(IT_S + 0x10u));
            TEST_CHECK(test_vec3_any_nan_is(IT + 0x50u, vel[0], vel[1], vel[2]),
                "throw velocity (%g %g %g)", test_read_f32(IT + 0x50u),
                test_read_f32(IT + 0x54u), test_read_f32(IT + 0x58u));
            TEST_CHECK(test_read_u32(IT + 0x18u) == 0x71cu && test_read_u32(IT + 0x1cu) == 0x222u &&
                test_read_u32(IT + 0x20u) == 0x222u, "spins");
            TEST_CHECK(test_vec3_any_nan_is(IT + 0x60u, 1.0f, 2.0f, 3.0f), "last position");
            TEST_CHECK(test_nth_call(0x00283b20u, 0u)->ret == 0x000538fau &&
                test_nth_call(0x00283b20u, 0u)->ecx == IT_S + 0x70u &&
                test_nth_call(0x00283b80u, 0u)->ret == 0x00053942u &&
                test_nth_call(0x00283b80u, 0u)->arg[0] == IT_S + 0x70u, "throw calls");
        }
    }
    /* Snatched by move 0xdc at frame 16: state 4. */
    item_setup(1u, 1u);
    fighter_move(0xdcu, 0x10u);
    mock_eax_110470 = 1u;
    item_run();
    mock_eax_110470 = 0u;
    if (!item_exit_ok()) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 4u, "snatched");
    TEST_CHECK(test_nth_ret(0x002840d0u, 0x000537feu, 0u)->ecx == 0u &&
        test_nth_ret(0x00285260u, 0x0005381eu, 0u)->ecx == TEST_SIM_INV_PAL + 0x2c0u &&
        test_nth_ret(0x00283ed0u, 0x00053830u, 0u)->ecx == 0x0080b6a0u + 64u &&
        test_nth_ret(0x00284140u, 0x0005383au, 0u)->ecx == 1u, "snatch matrices");
    /* Dropped by a holder that is gone: back to rest. */
    item_setup(2u, 1u);
    item_run();
    TEST_CHECK(test_read_u8(IT + 1u) == 0u, "dropped");
    item_setup(2u, 1u);
    test_write_u8(IT - 0x7fu, 1u);
    item_run();
    TEST_CHECK(test_read_u8(IT + 1u) == 1u, "dropped kept");
    test_write_u8(IT - 0x7fu, 0u);
    return 1;
}

static int test_item_snatched_and_picked(void)
{
    /* Snatched, frame 0x29: thrown (state 5) with half the motion. */
    item_setup(1u, 4u);
    test_write_u8(FIGHTER0 + 0x37u, 0x0du);
    test_write_u16(0x00df3e2cu, 0x29u);
    test_write_vec4(IT + 0x60u, 0.0f, 1.0f, 2.0f, 0.0f);
    item_run();
    if (!item_exit_ok()) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 5u && test_read_u8(IT + 7u) == 0x33u &&
        test_read_u8(IT + 8u) == 0x44u, "launched");
    TEST_CHECK(test_vec3_any_nan_is(IT + 0x50u, 0.5f, 0.5f, 0.5f) &&
        test_vec3_any_nan_is(IT + 0x60u, 1.0f, 2.0f, 3.0f), "launch motion");
    TEST_CHECK(test_read_u32(IT + 0x18u) == 0x38eu && test_read_u32(IT + 0x1cu) == 0x71cu &&
        test_read_u32(IT + 0x20u) == 0x16cu, "spins");
    TEST_CHECK(test_read_u8(0x00850508u + 1u) == 0u, "airborne");
    TEST_CHECK(test_nth_ret(0x00283ea0u, 0x000546cau, 0u)->ecx == TEST_SIM_FWD_PAL + 0x2c0u &&
        test_nth_ret(0x00285240u, 0x000546dau, 0u)->ecx == 0x0080b6a0u + 64u, "hand matrices");
    /* Frame 0x28: still in the hand. */
    item_setup(1u, 4u);
    test_write_u8(FIGHTER0 + 0x37u, 0x0du);
    test_write_u8(FIGHTER0 + 0x3eu, 1u);
    test_write_u16(0x00df3e2cu, 0x28u);
    item_run();
    TEST_CHECK(test_read_u8(IT + 1u) == 4u && test_vec3_any_nan_is(IT + 0x60u, 1.0f, 2.0f, 3.0f),
        "in hand");
    TEST_CHECK(test_nth_ret(0x00283ea0u, 0x000546cau, 0u)->ecx == TEST_SIM_FWD_PAL + 0x140u,
        "other hand");
    /* The snatcher left the move: dropped. */
    item_setup(1u, 4u);
    item_run();
    TEST_CHECK(test_read_u8(IT + 1u) == 2u && test_read_u8(IT + 7u) == 0x33u &&
        test_count_ret(0x00283ea0u, 0x00054691u) == 1u, "dropped");
    /* Suspended: reload only. */
    item_setup(1u, 4u);
    test_write_u8(0x008783c9u, 1u);
    item_run();
    test_write_u8(0x008783c9u, 0u);
    TEST_CHECK(test_read_u8(IT + 1u) == 4u && test_count_ret(0x00283ea0u, 0x000547a1u) == 1u &&
        test_read_f32(IT + 0x60u) == 0.0f, "suspended snatch");

    /* Picked up: held from frame 0x5e. */
    for (int frame = 0x5d; frame <= 0x5e; ++frame) {
        for (int hand = 0; hand < 2; ++hand) {
            const TestCall *load, *mul;
            item_setup(1u, 6u);
            test_write_u8(FIGHTER0 + 0x3eu, (uint8_t)hand);
            test_write_u16(0x00df3e2cu, (uint16_t)frame);
            item_run();
            if (!item_exit_ok()) return 0;
            load = test_nth_call(0x00283ea0u, 0u);
            mul = test_nth_call(0x00285240u, 0u);
            TEST_CHECK(test_read_u8(IT + 1u) == (frame == 0x5e ? 1u : 6u), "picked frame 0x%x",
                frame);
            TEST_CHECK(load->ecx == TEST_SIM_FWD_PAL + (hand ? 0x2c0u : 0x140u) &&
                load->ret == (hand ? 0x000547beu : 0x000547d0u) &&
                mul->ecx == (hand ? 0x0064c050u : 0x0064c090u) && mul->ret == 0x000547dau,
                "picked matrices");
        }
    }
    return 1;
}

static void flying_setup(uint8_t state)
{
    item_setup(1u, state);
    test_write_vec4(IT + 0x50u, 0.25f, 0.5f, -0.25f, 0.0f);
    test_write_f32(IT + 0x2cu, 0.125f);
    test_write_f32(IT + 0x30u, 0.5f);
    test_write_f32(IT + 0x34u, 0.5f);
    test_write_f32(IT + 0x38u, 0.1f);
}

/* The item's new position slot at IT_S + 0xb0, compared any-NaN. */
static int new_pos_is(float x, float y, float z)
{
    return test_vec3_any_nan_is(IT_S + 0xb0u, x, y, z);
}

static int test_item_flying(void)
{
    /* Reset flag: back to rest before anything moves. */
    flying_setup(2u);
    test_write_u8(0x0087d225u, 1u);
    item_run();
    if (!item_exit_ok()) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 0u && test_read_u8(0x00850508u + 1u) == 1u &&
        test_ncalls == 6u, "reset");

    /* Free fall with a z spin: visible, then hidden. */
    for (int hidden = 0; hidden < 2; ++hidden) {
        flying_setup(2u);
        test_write_u32(IT + 0x20u, 0x100u);
        test_write_u8(IT + 3u, (uint8_t)hidden);
        test_write_u32(0x008504ecu, hidden ? 0x00008000u : 0u);
        item_run();
        if (!item_exit_ok() || !item_prologue_ok(1)) return 0;
        TEST_CHECK(test_read_u8(IT + 1u) == 2u && test_read_u8(0x00850508u + 1u) == 1u,
            "falling state");
        TEST_CHECK(new_pos_is(1.25f, 2.5f, 2.75f), "new position");
        TEST_CHECK(test_same_f32_any_nan(test_read_f32(IT + 0x54u), 0.375f), "gravity");
        TEST_CHECK(test_count_calls(0x00282ef0u) == 1u &&
            test_nth_call(0x00282ef0u, 0u)->ret == 0x00053cfcu, "sqrt");
        TEST_CHECK(test_count_ret(0x00285500u, 0x00053c62u) == 1u &&
            test_nth_ret(0x00285500u, 0x00053c62u, 0u)->arg[0] == 0x100u &&
            test_count_ret(0x002853e0u, 0x00053c7fu) == 0u &&
            test_count_ret(0x002852c0u, 0x00053c9cu) == 0u, "spins");
        {
            const TestCall *q = test_nth_call(0x00146230u, 0u);
            const TestCall *g = test_nth_ret(0x00146920u, 0x00053f1cu, 0u);
            TEST_CHECK(q->ret == 0x00053d42u && q->esp == IT_S - 0x18u && q->arg[0] == 0u &&
                q->arg[1] == IT_S + 0x48u && q->arg[2] == IT_S + 0x44u &&
                q->arg[3] == test_f32_bits(1.25f) && q->arg[4] == test_f32_bits(2.75f),
                "stage query");
            TEST_CHECK(g != NULL && g->arg[0] == 0x00e0d690u, "ground");
            TEST_CHECK(test_count_ret(0x0004dc40u, 0x00053f2au) == 1u &&
                test_count_ret(0x00283ea0u, 0x00053f9eu) == 1u, "rest/reload");
        }
        TEST_CHECK(test_count_calls(0x00144890u) == 0u && test_count_calls(0x00286790u) == 0u,
            "no tail calls");
        if (hidden) {
            const TestCall *last = &test_calls[test_ncalls - 1u];
            TEST_CHECK(last->addr == 0x0004ba10u && last->ret == 0x00053febu, "hidden 0x4ba10");
            TEST_CHECK(test_count_calls(0x00288aa0u) == 0u &&
                test_vec3_any_nan_is(IT + 0x70u, 1.0f, 2.0f, 3.0f) &&
                test_read_u16(IT + 0x12u) == 0u, "hidden frame drew");
        } else {
            TEST_CHECK(test_count_calls(0x0004ba10u) == 0u, "no 0x4ba10");
            if (!item_draw_ok(test_ncalls - 4u)) return 0;
            TEST_CHECK(test_vec3_any_nan_is(IT + 0x70u, 1.25f, 2.5f, 2.75f), "drawn position");
        }
    }
    test_write_u32(0x008504ecu, 0u);

    /* Pushed out of fighter 0's first capsule. */
    flying_setup(2u);
    test_write_vec4(IT + 0x50u, 0.0f, 0.0f, 0.0f, 0.0f);
    test_write_f32(IT + 0x2cu, 0.0f);
    test_write_vec4(IT + 0x70u, 0.5f, 2.0f, 0.0f, 1.0f);
    test_write_u8(0x0064c028u, 0u);
    test_write_u8(0x0064c029u, 1u);
    test_write_f32(0x0064c02cu, 0.25f);
    test_write_vec4(0x008793f0u + 16u, 0.0f, 4.0f, 0.0f, 0.0f);
    item_run();
    if (!item_exit_ok()) return 0;
    {
        const float d = test_ref_fast_sqrt(0.25f);
        const float k = (0.75f - d) / d;
        TEST_CHECK(test_count_ret(0x00282ef0u, 0x00053b93u) == 1u, "capsule sqrt");
        TEST_CHECK(new_pos_is(0.5f - (-0.5f * k), 2.0f, 0.0f - 0.0f * k), "pushed (%g %g %g)",
            test_read_f32(IT_S + 0xb0u), test_read_f32(IT_S + 0xb4u), test_read_f32(IT_S + 0xb8u));
    }

    /* Stage wall: still item (push-out only), then moving (reflect). */
    for (int moving = 0; moving < 2; ++moving) {
        flying_setup(2u);
        test_write_f32(IT + 0x2cu, 0.0f);
        test_write_vec4(IT + 0x50u, moving ? 0.25f : 0.0f, 0.0f, moving ? 0.5f : 0.0f, 0.0f);
        mock_stage_code = 0x0fu;
        mock_stage_dist = 0.25f;
        mock_stage_angle = 0x4000u;
        item_run();
        mock_stage_code = 0u;
        if (!item_exit_ok()) return 0;
        if (moving) {
            static const struct { uint32_t addr, ret, esp; } seq[] = {
                { 0x002836c0u, 0x00053de9u, IT_S - 0x0cu },
                { 0x002835c0u, 0x00053df7u, IT_S - 0x10u },
                { 0x002835b0u, 0x00053e05u, IT_S - 0x14u },
                { 0x002835b0u, 0x00053e16u, IT_S - 0x18u },
                { 0x002835c0u, 0x00053e24u, IT_S - 0x1cu },
                { 0x002835b0u, 0x00053eb3u, IT_S - 8u },
                { 0x002835c0u, 0x00053eceu, IT_S - 0x0cu },
            };
            const TestCall *at = test_nth_call(0x002836c0u, 0u);
            TEST_CHECK(at != NULL && at->arg[0] == test_f32_bits(-0.25f) &&
                at->arg[1] == test_f32_bits(-0.5f), "atan2 args");
            for (unsigned i = 0u; i < 7u; ++i) {
                const TestCall *c = test_nth_ret(seq[i].addr, seq[i].ret, 0u);
                TEST_CHECK(c != NULL && c->esp == seq[i].esp, "wall call %u", i);
            }
            TEST_CHECK(fabsf(test_read_f32(IT + 0x50u)) < 0.6f &&
                fabsf(test_read_f32(IT + 0x58u)) < 0.6f && test_read_f32(IT + 0x54u) == 0.0f,
                "reflected velocity");
        } else {
            TEST_CHECK(test_count_calls(0x002836c0u) == 0u &&
                test_count_ret(0x002835b0u, 0x00053eb3u) == 1u &&
                test_count_ret(0x002835c0u, 0x00053eceu) == 1u &&
                test_count_calls(0x002835b0u) == 1u, "still wall");
            TEST_CHECK(test_nth_call(0x002835b0u, 0u)->arg[0] == 0x4000u, "wall angle");
            TEST_CHECK(new_pos_is(1.25f, 2.0f, 3.0f), "wall push (%g %g %g)",
                test_read_f32(IT_S + 0xb0u), test_read_f32(IT_S + 0xb4u),
                test_read_f32(IT_S + 0xb8u));
        }
    }

    /* Ground bounce on a NaN slope: the spin CVTTs give 0x80000000, a thrown
       item becomes a flying one. */
    flying_setup(5u);
    test_write_vec4(IT + 0x50u, 0.0f, 0.0f, 0.0f, 0.0f);
    test_write_u32(IT + 0x1cu, 300u);
    mock_ground = 2.5f;
    mock_slope_height = NAN;
    item_run();
    mock_ground = -100.0f;
    mock_slope_height = 0.0f;
    if (!item_exit_ok()) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 2u, "bounce state");
    /* The NaN slope reaches both atan2 calls, which return the integer
       indefinite; its low 16 bits are 0, so z = ((0 + 0x4000) * 0.5 + 0) *
       0.5 and x = 0. The gain at 0x10 comes from the finite down axis. */
    TEST_CHECK(isnan(test_read_f32(IT_S + 0x30u)) && isnan(test_read_f32(IT_S + 0x38u)) &&
        test_read_f32(IT_S + 0x10u) == 0.5f, "slope slots");
    TEST_CHECK(test_read_u32(IT + 0x18u) == 0u && test_read_u32(IT + 0x20u) == 0x1000u,
        "NaN slope spins 0x%x 0x%x", test_read_u32(IT + 0x18u), test_read_u32(IT + 0x20u));
    TEST_CHECK(test_read_u32(IT + 0x1cu) == 3u, "y spin damped");
    TEST_CHECK(test_count_ret(0x0004b810u, 0x00054143u) == 1u &&
        test_count_ret(0x0004b810u, 0x00054162u) == 1u &&
        test_count_ret(0x0004b810u, 0x00054193u) == 1u &&
        test_count_ret(0x0004b810u, 0x000541b1u) == 1u, "falling slope probes");
    TEST_CHECK(test_count_ret(0x00284570u, 0x00054250u) == 1u &&
        test_count_ret(0x00284370u, 0x0005425bu) == 1u &&
        test_count_ret(0x002836c0u, 0x000542a2u) == 1u &&
        test_count_ret(0x00282ef0u, 0x00054306u) == 1u &&
        test_count_ret(0x002836c0u, 0x00054313u) == 1u, "tilt calls");
    TEST_CHECK(test_count_calls(0x00286790u) == 0u, "bounced item left state 5");

    /* Thrown item leaving the view comes to rest; a stage hit code 0x21
       records the stage object. */
    flying_setup(5u);
    mock_eax_286790 = 0u;
    mock_stage_code = 0x21u;
    mock_eax_145080 = 0x99u;
    test_write_u8(IT + 8u, 0x12u);
    item_run();
    mock_eax_286790 = 1u;
    mock_stage_code = 0u;
    if (!item_exit_ok()) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 0u && test_read_u8(IT + 8u) == 0x44u &&
        test_read_u32(IT_S + 0x60u) == 0x99u, "off view");
    {
        const TestCall *so = test_nth_call(0x00145080u, 0u);
        TEST_CHECK(so->ret == 0x00053d77u && so->arg[0] == test_f32_bits(1.25f) &&
            so->arg[1] == test_f32_bits(2.75f) && so->arg[2] == 0x12u, "stage object");
        TEST_CHECK(test_count_ret(0x002840d0u, 0x00053fabu) == 1u &&
            test_nth_ret(0x00286790u, 0x00053fbau, 0u)->ecx == IT_MODEL + 0x80u &&
            test_count_ret(0x00284140u, 0x00053fcbu) == 1u &&
            test_count_ret(0x00144890u, 0x00053fd8u) == 1u, "tail calls");
        TEST_CHECK(test_count_calls(0x00288aa0u) == 0u, "resting item drawn");
    }

    /* Over a pit (code 0x16, negative distance) and well below the ground. */
    flying_setup(2u);
    mock_stage_code = 0x16u;
    mock_stage_dist = -1.0f;
    mock_ground = 10.0f;
    item_run();
    mock_stage_code = 0u;
    mock_ground = -100.0f;
    if (!item_exit_ok()) return 0;
    TEST_CHECK(test_read_u8(IT + 1u) == 0u && test_read_u32(IT_S + 0x40u) == 1u &&
        test_same_f32_any_nan(test_read_f32(IT + 0x54u), 0.375f), "pit");
    return 1;
}

static int run_suite(void)
{
    test_init_sim_ram();
    init_ram_extras();
    reset_mocks();
    return test_lookups() &&
        test_matrix_invert() &&
        test_limb_axis_build() &&
        test_limb_axes_build() &&
        test_item_gates_and_resting() &&
        test_item_held() &&
        test_item_snatched_and_picked() &&
        test_item_flying();
}

int main(void)
{
    return test_run_ram_modes(run_suite, "game_accessory_test");
}
