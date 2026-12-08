/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unit tests for the four renderer decompilation groups:
   game_render_xform.c, game_render_mesh.c, game_render_state.c and
   game_render_draw.c (21 bound functions). */
#include "game_decomp.h"
#include "game_render_state.h"
#include "live_session.h"

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;
uint32_t recomp_program_lookup_generation = 1u;

static uint8_t *test_ram;
static bool stub_skip_hidden_draw;

/* Stub the non-render groups not linked into this test executable. */
RecompFunction recomp_fighter_mesh_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_cloth_collide_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_fighter_cloth_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_fighter_cloth_grid_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_fighter_rope_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_fighter_accessory_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_fighter_pose_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_pose_shapes_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_stage_height_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_game_math_lookup_manual(uint32_t address) { (void)address; return NULL; }
RecompFunction recomp_library_hot_lookup_manual(uint32_t address) { (void)address; return NULL; }

bool recomp_live_skip_hidden_draw(void)
{
    return stub_skip_hidden_draw;
}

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

static void write_u8(uint32_t addr, uint8_t v)
{
    *recomp_memory(addr, 1u) = v;
}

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

static void write_floats(uint32_t addr, const float *values, size_t count)
{
    memcpy(recomp_memory(addr, count * sizeof(float)), values, count * sizeof(float));
}

static void read_floats(uint32_t addr, float *values, size_t count)
{
    memcpy(values, recomp_memory(addr, count * sizeof(float)), count * sizeof(float));
}

/* ---- Recorded guest/SDK call log for render_state & render_draw -------- */
typedef struct RecordedCall {
    uint32_t address;
    uint32_t return_address;
    uint32_t eax;
    uint32_t ecx;
    uint32_t edx;
    uint32_t ebx;
    uint32_t args[4];
    float observed_material_spec_power;
} RecordedCall;

#define MAX_CALLS 64u
static RecordedCall call_log[MAX_CALLS];
static unsigned call_count;
static uint32_t mock_sphere_visible_results[8];
static unsigned mock_sphere_visible_index;
static unsigned mock_sphere_visible_count;
static uint32_t mock_queue_next_block;

static void reset_calls(void)
{
    memset(call_log, 0, sizeof call_log);
    call_count = 0u;
    mock_sphere_visible_index = 0u;
    mock_sphere_visible_count = 0u;
    mock_queue_next_block = 0u;
}

static RecordedCall *record_call(uint32_t address)
{
    const uint32_t sp = recomp_runtime.registers.esp;
    if (call_count >= MAX_CALLS) abort();
    RecordedCall *rec = &call_log[call_count++];
    memset(rec, 0, sizeof *rec);
    rec->address = address;
    rec->return_address = read_u32(sp);
    rec->eax = recomp_runtime.registers.eax;
    rec->ecx = recomp_runtime.registers.ecx;
    rec->edx = recomp_runtime.registers.edx;
    rec->ebx = recomp_runtime.registers.ebx;
    for (unsigned i = 0u; i < 4u; ++i) {
        rec->args[i] = read_u32(sp + 4u * (i + 1u));
    }
    return rec;
}

/* Mock indirect dispatch used by game_render_state.c (kernel_call_guest_at). */
void recomp_dispatch_indirect_site(
    uint32_t address, uint32_t saved_esp, const char *member, int line)
{
    (void)saved_esp;
    (void)member;
    (void)line;
    RecordedCall *rec = record_call(address);

    switch (address) {
    case 0x003354e0u: { /* CRT_FTOL: x87 ST(0) -> EAX, pops ST(0) */
        const double val = recomp_runtime.fpu_stack[recomp_runtime.fpu_top];
        recomp_runtime.fpu_top = (recomp_runtime.fpu_top + 1u) & 7u;
        recomp_runtime.registers.eax = (uint32_t)(int32_t)val;
        recomp_runtime.registers.esp += 4u;
        return;
    }
    case 0x003443a0u: /* SDK_SET_MATERIAL(mat_ptr): observe specular power */
        rec->observed_material_spec_power = read_f32(rec->args[0] + 0x0cu);
        recomp_runtime.registers.esp += 8u;
        return;
    case 0x00346240u: /* SDK_SET_RENDER_STATE_SIMPLE (fastcall) */
        recomp_runtime.registers.esp += 4u;
        return;
    case 0x00346610u: /* SDK_SET_CULL_MODE(1) */
    case 0x00346700u: /* SDK_SET_TEXTURE_FACTOR(1) */
    case 0x00349320u: /* SDK_SET_VERTEX_SHADER(1) */
        recomp_runtime.registers.esp += 8u;
        return;
    case 0x00345490u: /* SDK_SET_TEXTURE(2) */
    case 0x00346ab0u: /* SDK_SET_TEXCOORD_INDEX(2) */
    case 0x00345700u: /* SDK_SET_INDICES(2) */
        recomp_runtime.registers.esp += 12u;
        return;
    case 0x00348f20u: /* SDK_SET_STREAM_SOURCE(3) */
    case 0x00348450u: /* SDK_DRAW_INDEXED(3) */
        recomp_runtime.registers.esp += 16u;
        return;
    default:
        fprintf(stderr, "unexpected indirect call 0x%08x\n", address);
        abort();
    }
}

/* Mock lookup targets for game_render_draw.c (recomp_program_lookup). */
static void mock_sphere_visible_fn(void)
{
    record_call(0x00286790u);
    uint32_t res = 1u;
    if (mock_sphere_visible_index < mock_sphere_visible_count) {
        res = mock_sphere_visible_results[mock_sphere_visible_index++];
    }
    recomp_runtime.registers.eax = res;
    recomp_runtime.registers.esp += 4u;
}
static void mock_apply_material_fn(void) { record_call(0x00286c00u); recomp_runtime.registers.esp += 8u; }
static void mock_bind_stages_fn(void) { record_call(0x00286d30u); recomp_runtime.registers.esp += 8u; }
static void mock_draw_record_fn(void) { record_call(0x00287000u); recomp_runtime.registers.esp += 8u; }
static void mock_queue_block_fn(void)
{
    record_call(0x002871c0u);
    recomp_runtime.registers.eax = mock_queue_next_block;
    recomp_runtime.registers.esp += 12u;
}
static void mock_queue_deferred_fn(void)
{
    record_call(0x00287440u);
    recomp_runtime.registers.eax = mock_queue_next_block;
    recomp_runtime.registers.esp += 4u;
}
static void mock_sort_list_fn(void) { record_call(0x00289500u); recomp_runtime.registers.esp += 8u; }
static void mock_promote_near_fn(void) { record_call(0x00286b70u); recomp_runtime.registers.esp += 4u; }
static void mock_submit_list_fn(void) { record_call(0x00288900u); recomp_runtime.registers.esp += 4u; }
static void mock_set_transform_fn(void) { record_call(0x00344210u); recomp_runtime.registers.esp += 12u; }
static void mock_kick_fn(void) { record_call(0x00344440u); recomp_runtime.registers.esp += 4u; }
static void mock_set_texture_fn(void) { record_call(0x00345490u); recomp_runtime.registers.esp += 12u; }
static void mock_set_indices_fn(void) { record_call(0x00345700u); recomp_runtime.registers.esp += 12u; }
static void mock_set_stream_fn(void) { record_call(0x00348f20u); recomp_runtime.registers.esp += 16u; }
static void mock_set_state_fn(void) { record_call(0x00346240u); recomp_runtime.registers.esp += 4u; }
static void mock_normalize_normals_fn(void) { record_call(0x003466c0u); recomp_runtime.registers.esp += 8u; }
static void mock_vertex_blend_fn(void) { record_call(0x00346a60u); recomp_runtime.registers.esp += 8u; }
static void mock_hook0_fn(void) { record_call(0x00100100u); recomp_runtime.registers.esp += 4u; }
static void mock_hook1_fn(void) { record_call(0x00100104u); recomp_runtime.registers.esp += 4u; }
static void mock_hook2_fn(void) { record_call(0x00100108u); recomp_runtime.registers.esp += 4u; }
static void mock_hook3_fn(void) { record_call(0x0010010cu); recomp_runtime.registers.esp += 4u; }
static void mock_hook4_fn(void) { record_call(0x00100110u); recomp_runtime.registers.esp += 4u; }
static void mock_hook5_fn(void) { record_call(0x00100114u); recomp_runtime.registers.esp += 4u; }

RecompFunction recomp_program_lookup(uint32_t guest_address)
{
    switch (guest_address) {
    case 0x00286790u: return mock_sphere_visible_fn;
    case 0x00286c00u: return mock_apply_material_fn;
    case 0x00286d30u: return mock_bind_stages_fn;
    case 0x00287000u: return mock_draw_record_fn;
    case 0x002871c0u: return mock_queue_block_fn;
    case 0x00287440u: return mock_queue_deferred_fn;
    case 0x00289500u: return mock_sort_list_fn;
    case 0x00286b70u: return mock_promote_near_fn;
    case 0x00288900u: return mock_submit_list_fn;
    case 0x00344210u: return mock_set_transform_fn;
    case 0x00344440u: return mock_kick_fn;
    case 0x00345490u: return mock_set_texture_fn;
    case 0x00345700u: return mock_set_indices_fn;
    case 0x00348f20u: return mock_set_stream_fn;
    case 0x00346240u: return mock_set_state_fn;
    case 0x003466c0u: return mock_normalize_normals_fn;
    case 0x00346a60u: return mock_vertex_blend_fn;
    case 0x00100100u: return mock_hook0_fn;
    case 0x00100104u: return mock_hook1_fn;
    case 0x00100108u: return mock_hook2_fn;
    case 0x0010010cu: return mock_hook3_fn;
    case 0x00100110u: return mock_hook4_fn;
    case 0x00100114u: return mock_hook5_fn;
    default: return NULL;
    }
}

static void reset_state(void)
{
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x037fu;
    recomp_runtime.registers.esp = 0x00200000u;
    recomp_runtime.registers.ebp = 0x00200100u;
    recomp_runtime.registers.ebx = 0x11112222u;
    recomp_runtime.registers.esi = 0x33334444u;
    recomp_runtime.registers.edi = 0x55556666u;
    memset(test_ram, 0, RECOMP_XBOX_RAM_SIZE);
    stub_skip_hidden_draw = false;
    reset_calls();
}

static void check(bool condition, const char *message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        exit(1);
    }
}

static void check_near(float actual, float expected, float eps, const char *message)
{
    if (fabsf(actual - expected) > eps) {
        fprintf(stderr, "FAIL: %s (got %.6g, want %.6g)\n", message, actual, expected);
        exit(1);
    }
}

/* ---- Group 1: game_render_xform.c -------------------------------------- */
static void test_render_xform(void)
{
    const uint32_t kMat = 0x00101000u;
    const uint32_t kPtIn = 0x00101100u;
    const uint32_t kPtOut = 0x00101140u;

    /* 1. matrix_stack_load (0x283ea0) */
    reset_state();
    const float m[16] = {
        2.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 3.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 4.0f, 0.0f,
        10.0f, 20.0f, 30.0f, 1.0f
    };
    write_floats(kMat, m, 16u);
    recomp_runtime.registers.ecx = kMat;
    const uint32_t sp0 = recomp_runtime.registers.esp;
    RecompFunction load_fn = recomp_render_xform_lookup_manual(0x00283ea0u);
    check(load_fn != NULL, "render_xform: matrix_stack_load bound");
    load_fn();
    check(recomp_runtime.registers.esp == sp0 + 4u, "matrix_stack_load esp");
    check(recomp_runtime.registers.eax == 0x00ea60b0u, "matrix_stack_load eax");
    float cur[16];
    read_floats(RECOMP_GAME_MATRIX_CURRENT, cur, 16u);
    for (int i = 0; i < 16; ++i) {
        check(cur[i] == m[i], "matrix_stack_load copied cell");
    }

    /* 2. matrix_stack_translate_local (0x283fc0) + leftover stack scrap */
    const uint32_t sp_tr = 0x00200018u;
    recomp_runtime.registers.esp = sp_tr;
    write_f32(sp_tr + 4u, 1.0f);
    write_f32(sp_tr + 8u, 2.0f);
    write_f32(sp_tr + 12u, 3.0f);
    RecompFunction tr_fn = recomp_render_xform_lookup_manual(0x00283fc0u);
    check(tr_fn != NULL, "render_xform: matrix_stack_translate_local bound");
    tr_fn();
    check(recomp_runtime.registers.esp == sp_tr + 4u, "translate_local esp");
    check(recomp_runtime.registers.eax == 0x00ea60b0u, "translate_local eax");
    read_floats(RECOMP_GAME_MATRIX_CURRENT, cur, 16u);
    check_near(cur[12], 12.0f, 1e-6f, "translate_local tx");
    check_near(cur[13], 26.0f, 1e-6f, "translate_local ty");
    check_near(cur[14], 42.0f, 1e-6f, "translate_local tz");
    check_near(cur[15], 1.0f, 1e-6f, "translate_local tw");
    const uint32_t frame = ((sp_tr - 4u) & 0xfffffff0u) - 0x20u;
    check(read_u32(sp_tr - 4u) == recomp_runtime.registers.ebp, "translate_local saved ebp");
    check_near(read_f32(frame + 0x0cu), 3.0f, 1e-6f, "translate_local scrap z");
    check_near(read_f32(frame + 0x10u), 2.0f, 1e-6f, "translate_local scrap moved[0]");

    /* 3. matrix_stack_transform_point (0x2842c0) */
    const float pt[3] = {1.0f, 2.0f, 3.0f};
    write_floats(kPtIn, pt, 3u);
    recomp_runtime.registers.ecx = kPtIn;
    recomp_runtime.registers.edx = kPtOut;
    recomp_runtime.registers.esp = sp0;
    recomp_render_xform_lookup_manual(0x002842c0u)();
    check(recomp_runtime.registers.eax == 0x00ea6090u, "stack_transform_point eax");
    float out4[4];
    read_floats(kPtOut, out4, 4u);
    check_near(out4[0], 14.0f, 1e-6f, "stack_transform_point x");
    check_near(out4[1], 32.0f, 1e-6f, "stack_transform_point y");
    check_near(out4[2], 54.0f, 1e-6f, "stack_transform_point z");
    check_near(out4[3], 1.0f, 1e-6f, "stack_transform_point w");

    /* 4. matrix_stack_transform_point_in_place (0x284260) */
    write_floats(kPtIn, pt, 3u);
    recomp_runtime.registers.ecx = kPtIn;
    recomp_runtime.registers.esp = sp0;
    recomp_render_xform_lookup_manual(0x00284260u)();
    check(recomp_runtime.registers.eax == 0x00ea6090u, "stack_transform_point_in_place eax");
    read_floats(kPtIn, out4, 4u);
    check_near(out4[0], 14.0f, 1e-6f, "in_place x");
    check_near(out4[2], 54.0f, 1e-6f, "in_place z");

    /* 5. matrix_transform_point (0x284480): preserves incoming EAX */
    write_floats(kPtIn, pt, 3u);
    recomp_runtime.registers.eax = 0xdeadbeefu;
    recomp_runtime.registers.ecx = kMat;
    recomp_runtime.registers.edx = kPtIn;
    recomp_runtime.registers.esp = sp0;
    recomp_render_xform_lookup_manual(0x00284480u)();
    check(recomp_runtime.registers.eax == 0xdeadbeefu, "matrix_transform_point preserves eax");
    read_floats(kPtIn, out4, 4u);
    check_near(out4[0], 12.0f, 1e-6f, "matrix_transform_point x");
    check_near(out4[1], 26.0f, 1e-6f, "matrix_transform_point y");
    check_near(out4[2], 42.0f, 1e-6f, "matrix_transform_point z");

    /* 6. matrix_transform_direction (0x284520): stdcall 1 arg, ignores translation */
    write_floats(kPtIn, pt, 3u);
    recomp_runtime.registers.ecx = kMat;
    recomp_runtime.registers.edx = kPtIn;
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kPtOut);
    recomp_render_xform_lookup_manual(0x00284520u)();
    check(recomp_runtime.registers.esp == sp0 + 8u, "matrix_transform_direction stdcall esp");
    check(recomp_runtime.registers.eax == kPtOut, "matrix_transform_direction eax == out");
    read_floats(kPtOut, out4, 4u);
    check_near(out4[0], 2.0f, 1e-6f, "matrix_transform_direction x");
    check_near(out4[1], 6.0f, 1e-6f, "matrix_transform_direction y");
    check_near(out4[2], 12.0f, 1e-6f, "matrix_transform_direction z");
    check_near(out4[3], 0.0f, 1e-6f, "matrix_transform_direction w");

    /* 7. matrix_stack_invert (0x2847f0): invertible + singular column + singular pivot */
    const float inv_in[16] = {
        0.0f, 2.0f, 0.0f, 0.0f,
        -1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 4.0f, 0.0f,
        5.0f, -6.0f, 8.0f, 1.0f
    };
    write_floats(kMat, inv_in, 16u);
    recomp_runtime.registers.ecx = kMat;
    recomp_runtime.registers.esp = sp0;
    recomp_render_xform_lookup_manual(0x002847f0u)();
    check(recomp_runtime.registers.esp == sp0 + 4u, "matrix_stack_invert esp");
    float inv_out[16];
    read_floats(RECOMP_GAME_MATRIX_CURRENT, inv_out, 16u);
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += inv_in[r * 4 + k] * inv_out[k * 4 + c];
            check_near(sum, r == c ? 1.0f : 0.0f, 1e-5f, "M * M^-1 == I");
        }
    }
    const uint32_t inv_base = ((sp0 - 4u) & 0xfffffff0u) - 0x60u;
    check(read_u32(inv_base + 0x18u) == 0x00ea60c0u, "invert done frame rows_left");
    check(read_u32(inv_base + 0x28u) == 4u, "invert done frame column");

    /* Singular column-of-zeros path */
    reset_state();
    float sing_col[16] = {0};
    sing_col[0] = 1.0f;
    sing_col[15] = 1.0f;
    write_floats(kMat, sing_col, 16u);
    write_f32(RECOMP_GAME_MATRIX_CURRENT + 60u, 99.0f);
    recomp_runtime.registers.ecx = kMat;
    recomp_runtime.registers.esp = sp0;
    recomp_render_xform_lookup_manual(0x002847f0u)();
    check_near(read_f32(RECOMP_GAME_MATRIX_CURRENT + 60u), 99.0f, 1e-6f,
        "singular zero column leaves current transform untouched");

    /* Singular zero-pivot path (no zero column, rank 2) */
    reset_state();
    const float sing_piv[16] = {
        1.0f, 2.0f, 3.0f, 4.0f,
        2.0f, 4.0f, 6.0f, 8.0f,
        1.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 1.0f
    };
    write_floats(kMat, sing_piv, 16u);
    recomp_runtime.registers.ecx = kMat;
    recomp_runtime.registers.esp = sp0;
    recomp_render_xform_lookup_manual(0x002847f0u)();
    check_near(read_f32(RECOMP_GAME_MATRIX_CURRENT + 60u), 1.0f, 1e-6f,
        "singular pivot wrote partial identity before aborting");
}

/* ---- Group 2: game_render_mesh.c --------------------------------------- */
static void test_render_mesh(void)
{
    const uint32_t sp0 = 0x00200020u;
    const uint32_t kV1 = 0x00102000u;
    const uint32_t kV2 = 0x00102020u;
    const uint32_t kV3 = 0x00102040u;

    /* 1. render_fast_sqrt (0x282ef0) & render_fast_rsqrt (0x282f50) */
    reset_state();
    recomp_runtime.registers.esp = sp0;
    write_f32(sp0 + 4u, 9.0f);
    recomp_render_mesh_lookup_manual(0x00282ef0u)();
    check(recomp_runtime.registers.esp == sp0 + 4u, "fast_sqrt esp");
    check_near((float)recomp_runtime.fpu_stack[recomp_runtime.fpu_top], 3.0f, 1e-4f, "fast_sqrt(9)");
    check_near(read_f32(sp0 + 4u), 3.0f, 1e-4f, "fast_sqrt spills result into arg slot");

    /* Zero input leaves positive zero */
    reset_state();
    recomp_runtime.registers.esp = sp0;
    write_f32(sp0 + 4u, 0.0f);
    recomp_render_mesh_lookup_manual(0x00282ef0u)();
    check(recomp_runtime.fpu_stack[recomp_runtime.fpu_top] == 0.0, "fast_sqrt(0) == 0");

    reset_state();
    recomp_runtime.registers.esp = sp0;
    write_f32(sp0 + 4u, 4.0f);
    recomp_render_mesh_lookup_manual(0x00282f50u)();
    check_near((float)recomp_runtime.fpu_stack[recomp_runtime.fpu_top], 0.5f, 1e-4f, "fast_rsqrt(4)");
    check_near(read_f32(sp0 - 8u), 0.5f, 1e-4f, "fast_rsqrt frame spill");

    /* 2. render_vec3_normalize (0x283840) */
    reset_state();
    const float v34[3] = {3.0f, 4.0f, 0.0f};
    write_floats(kV1, v34, 3u);
    recomp_runtime.registers.ecx = kV1;
    recomp_runtime.registers.esp = sp0;
    recomp_render_mesh_lookup_manual(0x00283840u)();
    check_near(read_f32(kV1 + 0u), 0.6f, 1e-4f, "normalize x");
    check_near(read_f32(kV1 + 4u), 0.8f, 1e-4f, "normalize y");
    check_near(read_f32(kV1 + 8u), 0.0f, 1e-6f, "normalize z");
    check_near(read_f32(sp0 - 4u), 25.0f, 1e-5f, "normalize length_sq spill");
    check(read_u32(sp0 - 16u) == 0x00283885u, "normalize return-addr spill");

    /* Zero vector left untouched */
    const float v0[3] = {0.0f, 0.0f, 0.0f};
    write_floats(kV1, v0, 3u);
    recomp_runtime.registers.ecx = kV1;
    recomp_runtime.registers.esp = sp0;
    recomp_render_mesh_lookup_manual(0x00283840u)();
    check(read_f32(kV1) == 0.0f && read_f32(kV1 + 4u) == 0.0f, "normalize zero stays zero");

    /* 3. render_vec3_dot (0x283aa0) */
    reset_state();
    const float a[3] = {1.0f, 2.0f, 3.0f};
    const float b[3] = {4.0f, -5.0f, 6.0f};
    write_floats(kV1, a, 3u);
    write_floats(kV2, b, 3u);
    recomp_runtime.registers.ecx = kV1;
    recomp_runtime.registers.edx = kV2;
    recomp_runtime.registers.esp = sp0;
    recomp_render_mesh_lookup_manual(0x00283aa0u)();
    check_near((float)recomp_runtime.fpu_stack[recomp_runtime.fpu_top], 12.0f, 1e-6f, "vec3_dot");

    /* 4. render_vec3_cross (0x283ac0): non-aliased + original store-order aliasing */
    reset_state();
    const float x_axis[3] = {1.0f, 0.0f, 0.0f};
    const float y_axis[3] = {0.0f, 1.0f, 0.0f};
    write_floats(kV1, x_axis, 3u);
    write_floats(kV2, y_axis, 3u);
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kV1);
    write_u32(sp0 + 8u, kV2);
    write_u32(sp0 + 12u, kV3);
    recomp_render_mesh_lookup_manual(0x00283ac0u)();
    check_near(read_f32(kV3 + 0u), 0.0f, 1e-6f, "vec3_cross x");
    check_near(read_f32(kV3 + 4u), 0.0f, 1e-6f, "vec3_cross y");
    check_near(read_f32(kV3 + 8u), 1.0f, 1e-6f, "vec3_cross z");

    /* Aliasing out == left matches original x86 store order: out[0] overwrites
       left[0] before out[2] reads it, so (1,0,0) x (0,1,0) -> (0,0,0). */
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kV1);
    write_u32(sp0 + 8u, kV2);
    write_u32(sp0 + 12u, kV1);
    recomp_render_mesh_lookup_manual(0x00283ac0u)();
    check_near(read_f32(kV1 + 0u), 0.0f, 1e-6f, "vec3_cross aliased x");
    check_near(read_f32(kV1 + 4u), 0.0f, 1e-6f, "vec3_cross aliased y");
    check_near(read_f32(kV1 + 8u), 0.0f, 1e-6f, "vec3_cross aliased z (store order)");

    /* 5. render_vec3_set_length (0x283b80) */
    reset_state();
    write_floats(kV1, v34, 3u);
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kV1);
    write_f32(sp0 + 8u, 10.0f);
    recomp_render_mesh_lookup_manual(0x00283b80u)();
    check_near(read_f32(kV1 + 0u), 6.0f, 1e-3f, "vec3_set_length x");
    check_near(read_f32(kV1 + 4u), 8.0f, 1e-3f, "vec3_set_length y");
    check_near(read_f32(sp0 + 4u), 25.0f, 1e-5f, "vec3_set_length spills length_sq");

    /* 6. render_vec4_remove_axis (0x283c60): removes projection and preserves stale w */
    reset_state();
    const float p4[4] = {3.0f, 4.0f, 0.0f, 7.5f};
    const float ax4[4] = {0.0f, 2.0f, 0.0f, 0.0f};
    write_floats(kV1, p4, 4u);
    write_floats(kV2, ax4, 4u);
    const uint32_t slot_addr = ((sp0 - 4u) & 0xfffffff0u) - 16u;
    write_f32(slot_addr + 12u, 2.5f); /* stale fourth lane */
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kV3);
    write_u32(sp0 + 8u, kV1);
    write_u32(sp0 + 12u, kV2);
    recomp_render_mesh_lookup_manual(0x00283c60u)();
    check_near(read_f32(kV3 + 0u), 3.0f, 1e-6f, "remove_axis x");
    check_near(read_f32(kV3 + 4u), 0.0f, 1e-6f, "remove_axis y");
    check_near(read_f32(kV3 + 8u), 0.0f, 1e-6f, "remove_axis z");
    check_near(read_f32(kV3 + 12u), 5.0f, 1e-6f, "remove_axis w = point.w - stale");

    /* Orthogonal case copies point unchanged */
    const float orth[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    write_floats(kV2, orth, 4u);
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kV3);
    write_u32(sp0 + 8u, kV1);
    write_u32(sp0 + 12u, kV2);
    recomp_render_mesh_lookup_manual(0x00283c60u)();
    check_near(read_f32(kV3 + 4u), 4.0f, 1e-6f, "remove_axis orthogonal copies y");
    check_near(read_f32(kV3 + 12u), 7.5f, 1e-6f, "remove_axis orthogonal copies w");
}

/* ---- Group 3: game_render_state.c -------------------------------------- */
static void test_render_state(void)
{
    const uint32_t sp0 = 0x00200040u;

    /* 1. sphere_in_view_cone (0x286790) */
    reset_state();
    const float ident[16] = {
        1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1
    };
    write_floats(RECOMP_GAME_MATRIX_CURRENT, ident, 16u);
    write_floats(0x00879c10u, ident, 16u); /* MATRIX_VIEW */
    write_f32(0x00879c00u, 1.0f);          /* VIEW_NEAR_LIMIT */
    write_f32(0x008783a4u, 100.0f);        /* VIEW_FAR_LIMIT */
    /* 45-degree half-angle cone */
    const float inv_s2 = 0.70710678f;
    write_f32(0x00877c6cu, inv_s2);        /* HALF_SIN_X */
    write_f32(0x00878300u, inv_s2);        /* HALF_SIN_Y */
    write_f32(0x00879bf4u, 1.0f);          /* HALF_TAN_X */
    write_f32(0x00877e9cu, 1.0f);          /* HALF_TAN_Y */
    write_f32(0x0087d228u, inv_s2);        /* HALF_COS_X */
    write_f32(0x0087839cu, inv_s2);        /* HALF_COS_Y */

    const uint32_t kSphere = 0x00103000u;
    RecompFunction cull_fn = recomp_render_state_lookup_manual(0x00286790u);
    check(cull_fn != NULL, "render_state: sphere_in_view_cone bound");

    /* Inside cone */
    const float s_in[4] = {0.0f, 0.0f, 10.0f, 1.0f};
    write_floats(kSphere, s_in, 4u);
    recomp_runtime.registers.ecx = kSphere;
    recomp_runtime.registers.esp = sp0;
    cull_fn();
    check(recomp_runtime.registers.eax == 1u, "sphere inside cone is visible");

    /* Past near plane */
    const float s_near[4] = {0.0f, 0.0f, -2.0f, 1.0f};
    write_floats(kSphere, s_near, 4u);
    recomp_runtime.registers.ecx = kSphere;
    recomp_runtime.registers.esp = sp0;
    cull_fn();
    check(recomp_runtime.registers.eax == 0u, "sphere behind near plane culled");

    /* Past far plane */
    const float s_far[4] = {0.0f, 0.0f, 105.0f, 1.0f};
    write_floats(kSphere, s_far, 4u);
    recomp_runtime.registers.ecx = kSphere;
    recomp_runtime.registers.esp = sp0;
    cull_fn();
    check(recomp_runtime.registers.eax == 0u, "sphere past far plane culled");

    /* Outside X side plane */
    const float s_side[4] = {20.0f, 0.0f, 10.0f, 1.0f};
    write_floats(kSphere, s_side, 4u);
    recomp_runtime.registers.ecx = kSphere;
    recomp_runtime.registers.esp = sp0;
    cull_fn();
    check(recomp_runtime.registers.eax == 0u, "sphere outside X plane culled");

    /* 2. bind_material (0x286c00): updates changed flags and fades specular power */
    reset_state();
    const uint32_t kMat = 0x00103100u;
    write_f32(0x003c1a44u, 1.0f);          /* MATERIAL_OPAQUE */
    write_f32(0x00ea66a8u, 0.5f);          /* MATERIAL_OPACITY (fading) */
    write_u32(0x007b0278u + 8u, 0x102u);   /* cull table entry 2 */
    write_u32(0x00ea670cu, 0u);            /* MATERIAL_FLAGS_BOUND */
    write_u32(0x00ea6708u, 0u);            /* RENDER_FLAGS_BOUND */
    write_u32(kMat + 0x0cu, 0x0eu);        /* fog=1, norm=1, cull=2 */
    write_u32(kMat + 0x68u, 0x03u);        /* lighting=1, specular=1 */
    write_f32(kMat + 0x2cu, 16.0f);        /* specular power */
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kMat);
    recomp_render_state_lookup_manual(0x00286c00u)();
    check(recomp_runtime.registers.esp == sp0 + 8u, "bind_material stdcall esp");
    check(read_u32(0x003553d0u) == 0u, "bind_material fog disabled when bit2=1");
    check(read_u32(0x00355360u) == 0u, "bind_material normalize disabled when bit3=1");
    check(read_u32(0x003553f8u) == 1u, "bind_material lighting enabled");
    check(read_u32(0x003553fcu) == 1u, "bind_material specular enabled");
    check_near(read_f32(kMat + 0x2cu), 16.0f, 1e-6f, "bind_material restores specular power");
    check(call_count == 3u, "bind_material calls normalize, cull, set_material");
    check(call_log[2].address == 0x003443a0u, "bind_material calls SDK_SET_MATERIAL");
    check_near(call_log[2].observed_material_spec_power, 8.0f, 1e-6f,
        "SDK_SET_MATERIAL observed faded specular power");

    /* 3. bind_material_stages (0x286d30): binds stage 0 with TFACTOR and resets stage 1..3 */
    reset_state();
    const uint32_t kStages = 0x00103200u;
    write_f32(0x00ea66a8u, 0.5f);          /* MATERIAL_OPACITY */
    write_f32(0x003c1de0u, 255.0f);        /* MATERIAL_OPACITY_255 */
    write_f32(0x003c2dd0u, -0.5f);         /* MIP_BIAS_SCALE */
    /* Mode 1 -> color_op 1, alpha_op 2 */
    write_u32(0x007affc8u + 8u, 1u);
    write_u32(0x007affc8u + 12u, 2u);
    /* Stage op 1 (color): kind=0x17 (BLEND_FACTOR_ALPHA), arg1=2, arg2=0 */
    write_u32(0x007b0078u + 12u, 0x17u);
    write_u32(0x007b0078u + 16u, 2u);
    write_u32(0x007b0078u + 20u, 0u);
    /* Stage op 2 (alpha): kind=4, arg1=3 (D3DTA_TFACTOR), arg2=2 */
    write_u32(0x007b0078u + 24u, 4u);
    write_u32(0x007b0078u + 28u, 3u);
    write_u32(0x007b0078u + 32u, 2u);
    /* Texcoord mode 1 -> stage=7, sdk=0x20000 */
    write_u32(0x007b018cu + 8u, 7u);
    write_u32(0x007b018cu + 12u, 0x20000u);
    /* Descriptor for stage 0 */
    write_u32(kStages + 0x00u, 0x12340000u); /* texture */
    write_u32(kStages + 0x08u, 1u);          /* mode */
    write_u8(kStages + 0x0du, 2u);           /* mip factor */
    write_u8(kStages + 0x0fu, 1u);           /* texcoord mode */
    /* Mark stage 1 as previously having a texture so reset clears it */
    write_u32(0x00ea6710u + 8u, 0x99990000u);
    recomp_runtime.registers.eax = kStages;
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, 1u); /* stage count = 1 */
    recomp_render_state_lookup_manual(0x00286d30u)();
    check(recomp_runtime.registers.esp == sp0 + 8u, "bind_material_stages stdcall esp");
    check(read_u32(0x00355060u + 0x34u) == 1u, "stage 0 blend_factor_alpha flag set");
    check(*recomp_memory(0x00ea6710u + 5u, 1u) == 0xffu, "stage 0 alpha_op invalidated for tfactor");
    check_near(read_f32(0x00355060u + 0x18u), -1.0f, 1e-6f, "stage 0 mip lod bias");
    check(read_u32(0x00ea6710u + 8u) == 0u, "stage 1 texture reset to 0");
    bool saw_tfactor = false;
    for (unsigned i = 0u; i < call_count; ++i) {
        if (call_log[i].address == 0x00346700u) {
            saw_tfactor = true;
            check(call_log[i].args[0] == ((127u << 24) | 0x00ffffffu), "tfactor arg packed");
        }
    }
    check(saw_tfactor, "bind_material_stages uploaded tfactor");

    /* 4. draw_mesh_chunk (0x287000): rebinds on id change, skips rebind on hit */
    reset_state();
    const uint32_t kStreamTable = 0x00103400u;
    const uint32_t kChunk = 0x00103500u;
    write_u32(0x00ea6660u, kStreamTable);      /* MESH_STREAM_TABLE */
    write_u32(0x00ea6664u, 0xffffffffu);       /* MESH_BOUND_ID */
    write_u32(0x00ea6668u, 1u);                /* MESH_SHADER_INDEX */
    write_u32(0x00355054u, 0x00500000u);       /* INDEX_DATA */
    /* binding id = 2 */
    write_u32(kStreamTable + 2u * 0x10u + 0x04u, 0x00600000u); /* stream data */
    write_u32(kStreamTable + 2u * 0x10u + 0x0cu, 0x00700000u); /* stream indices */
    write_u32(0x007b01b8u + 2u * 8u, 0x00000102u); /* id shader */
    write_u32(0x007b01bcu + 2u * 8u, 24u);         /* id offset */
    write_u32(0x007b0238u + 1u * 8u, 0x00000010u); /* shader handle */
    write_u32(0x007b023cu + 1u * 8u, 8u);          /* shader offset */
    write_u16(kChunk + 0x02u, 2u);                 /* binding */
    write_u32(kChunk + 0x04u, 10u);                /* index offset */
    write_u32(kChunk + 0x08u, 4u);                 /* vertex offset */

    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kChunk);
    recomp_render_state_lookup_manual(0x00287000u)();
    check(recomp_runtime.registers.esp == sp0 + 8u, "draw_mesh_chunk stdcall esp");
    check(read_u32(0x00ea6664u) == 2u, "draw_mesh_chunk cached binding id");
    check(call_count == 4u, "draw_mesh_chunk rebind emits 4 SDK calls");
    check(call_log[0].address == 0x00349320u && call_log[0].args[0] == 0x112u, "shader xor");
    check(call_log[1].address == 0x00348f20u && call_log[1].args[2] == 32u, "stream stride sum");
    check(call_log[3].address == 0x00348450u && call_log[3].args[0] == 6u &&
        call_log[3].args[1] == 6u && call_log[3].args[2] == 0x00500014u, "draw_indexed args");

    /* Second call with same binding id skips the 3 rebind calls */
    reset_calls();
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, kChunk);
    recomp_render_state_lookup_manual(0x00287000u)();
    check(call_count == 1u && call_log[0].address == 0x00348450u,
        "draw_mesh_chunk skips rebind when binding matches cache");

    /* 5. Direct C-core calls (Core + Thin Thunk contract, ADR 0002):
       do not touch guest ESP or spill stack scrap when spill_slot == 0. */
    reset_calls();
    recomp_runtime.registers.esp = sp0;
    write_u32(sp0 + 4u, 0x12345678u);
    write_floats(RECOMP_GAME_MATRIX_CURRENT, ident, 16u);
    write_floats(0x00879c10u, ident, 16u);
    write_f32(0x00879c00u, 1.0f);
    write_f32(0x008783a4u, 100.0f);
    write_f32(0x00877c6cu, inv_s2);
    write_f32(0x00878300u, inv_s2);
    write_f32(0x00879bf4u, 1.0f);
    write_f32(0x00877e9cu, 1.0f);
    write_f32(0x0087d228u, inv_s2);
    write_f32(0x0087839cu, inv_s2);
    write_floats(kSphere, s_in, 4u);
    check(game_render_sphere_in_view_cone(kSphere), "core sphere_in_view_cone true");
    write_floats(kSphere, s_side, 4u);
    check(!game_render_sphere_in_view_cone(kSphere), "core sphere_in_view_cone false");
    write_u32(0x00ea6664u, 2u); /* MESH_BOUND_ID: binding already cached */
    game_render_draw_mesh_chunk(kChunk);
    check(call_count == 1u && call_log[0].address == 0x00348450u, "core draw_mesh_chunk draws");
    check(recomp_runtime.registers.esp == sp0, "core calls leave guest ESP unchanged");
    check(read_u32(sp0 + 4u) == 0x12345678u, "core calls do not clobber guest stack");
}

/* ---- Group 4: game_render_draw.c --------------------------------------- */
static void test_render_draw(void)
{
    const uint32_t sp0 = 0x00200060u;

    /* 1. render_draw_flush_lists (0x288A00) */
    reset_state();
    ++recomp_program_lookup_generation;
    write_u32(0x00ea6690u, 1u); /* RENDER_PROMOTE_PENDING */
    for (uint32_t i = 0u; i < 6u; ++i) {
        write_u32(0x00ea6674u + 4u * i, 0x00100100u + 4u * i);
    }
    recomp_runtime.registers.esp = sp0;
    recomp_render_draw_lookup_manual(0x00288A00u)();
    check(recomp_runtime.registers.esp == sp0 + 4u, "flush_lists esp");
    check(recomp_runtime.registers.esi == 0x33334444u, "flush_lists preserves esi");
    /* Expect: sort, promote, hook0, submit0, bind_stages(0), hook1, submit1,
       hook2, hook3, hook4, submit2, hook5, kick, set_stream(0), set_indices(0), 4x set_texture(0) */
    check(call_count == 19u, "flush_lists call count");
    check(call_log[0].address == 0x00289500u, "flush_lists[0] sort");
    check(call_log[1].address == 0x00286b70u, "flush_lists[1] promote_near");
    check(call_log[2].address == 0x00100100u, "flush_lists[2] hook0");
    check(call_log[3].address == 0x00288900u, "flush_lists[3] submit0");
    check(call_log[12].address == 0x00344440u, "flush_lists[12] kick");
    check(call_log[18].address == 0x00345490u && call_log[18].args[0] == 3u && call_log[18].args[1] == 0u,
        "flush_lists unbinds texture stage 3");

    /* 2. render_draw_model (0x288AA0): hidden rollback draw skip */
    reset_state();
    stub_skip_hidden_draw = true;
    recomp_runtime.registers.ecx = 0x00104000u;
    recomp_runtime.registers.esp = sp0;
    recomp_render_draw_lookup_manual(0x00288AA0u)();
    check(recomp_runtime.registers.esp == sp0 + 4u, "draw_model skip esp");
    check(call_count == 0u, "draw_model skip makes zero calls");

    /* 3. render_draw_model (0x288AA0): draws block 0 immediately, queues block 1 */
    reset_state();
    const uint32_t kModel = 0x00104000u;
    write_u32(kModel + 4u, 2u); /* blend set */
    write_u32(kModel + 8u, 1u); /* group offset -> block at model + 0x20 + 0x20 = +0x40 */
    const uint32_t kBlock0 = kModel + 0x40u;
    const uint32_t kBlock1 = kBlock0 + 0x70u + 0x10u + 0x10u; /* 1 stage + draw record */
    const uint32_t kBlockEnd = kBlock1 + 0x20u;
    /* Block 0: ALWAYS_DRAW | type 0 (immediate draw), 1 stage */
    write_u32(kBlock0 + 0x00u, 0x40000000u);
    write_u32(kBlock0 + 0x64u, 1u);
    /* Block 1: ALWAYS_DRAW | type 1 (queue to RENDER_LIST0) */
    write_u32(kBlock1 + 0x00u, 0x40000001u);
    write_u32(kBlockEnd + 0x00u, 0u);
    mock_queue_next_block = kBlockEnd;

    recomp_runtime.registers.ecx = kModel;
    recomp_runtime.registers.esp = sp0;
    recomp_render_draw_lookup_manual(0x00288AA0u)();
    check(recomp_runtime.registers.esp == sp0 + 4u, "draw_model esp");
    check(read_u32(0x00ea6694u) == kModel, "draw_model sets RENDER_OBJECT");
    check(read_u32(0x00ea6668u) == 2u, "draw_model sets RENDER_BLEND_SET");
    check(call_count == 6u, "draw_model sphere + xform + mat + stages + draw + queue");
    check(call_log[0].address == 0x00286790u, "draw_model[0] sphere_visible");
    check(call_log[1].address == 0x00344210u, "draw_model[1] set_transform");
    check(call_log[2].address == 0x00286c00u && call_log[2].args[0] == kBlock0, "draw_model[2] material");
    check(call_log[3].address == 0x00286d30u && call_log[3].args[0] == 1u, "draw_model[3] stages");
    check(call_log[4].address == 0x00287000u, "draw_model[4] draw_record");
    check(call_log[5].address == 0x002871c0u && call_log[5].args[1] == 0x00ea66e4u, "draw_model[5] queue list0");

    /* 4. render_draw_model_faded (0x288E40): hidden rollback skip cleans 1 stack arg */
    reset_state();
    stub_skip_hidden_draw = true;
    recomp_runtime.registers.esp = sp0;
    write_f32(sp0 + 4u, 0.5f);
    recomp_render_draw_lookup_manual(0x00288E40u)();
    check(recomp_runtime.registers.esp == sp0 + 8u, "draw_model_faded skip stdcall esp");
    check(call_count == 0u, "draw_model_faded skip makes zero calls");

    /* 5. render_draw_model_faded (0x288E40): fade <= 0 exits early */
    reset_state();
    recomp_runtime.registers.ecx = kModel;
    recomp_runtime.registers.edx = 0u;
    recomp_runtime.registers.esp = sp0;
    write_f32(sp0 + 4u, 0.0f);
    recomp_render_draw_lookup_manual(0x00288E40u)();
    check(recomp_runtime.registers.esp == sp0 + 8u, "draw_model_faded fade=0 esp");
    check(call_count == 0u, "draw_model_faded fade=0 draws nothing");

    /* 6. render_draw_model_faded (0x288E40): faded + alpha test + normalize + blend=0 */
    reset_state();
    write_u32(kModel + 4u, 0u);
    write_u32(kModel + 8u, 1u);
    write_u32(kBlock0 + 0x00u, 0x40000000u); /* ALWAYS_DRAW | type 0 */
    write_u32(kBlock0 + 0x64u, 0u);          /* 0 stages */
    write_u32(kBlock0 + 0x70u + 0x10u, 0u);  /* terminator */
    write_u32(0x00ea6830u, 0x40u);           /* RENDER_ALPHA_REF */
    recomp_runtime.registers.ecx = kModel;
    recomp_runtime.registers.edx = 2u | 4u;  /* alpha test + normalize normals */
    recomp_runtime.registers.esp = sp0;
    write_f32(sp0 + 4u, 0.5f);
    recomp_render_draw_lookup_manual(0x00288E40u)();
    check(recomp_runtime.registers.esp == sp0 + 8u, "draw_model_faded full esp");
    check(read_u32(0x0035534cu) == 0u, "draw_model_faded restores blend shadow to 0");
    check(read_u32(0x00355354u) == 1u, "draw_model_faded restores alpha_ref shadow to 1");
    check(recomp_runtime.registers.ebx == 0x11112222u, "draw_model_faded preserves ebx");
    check(recomp_runtime.registers.esi == 0x33334444u, "draw_model_faded preserves esi");
    check(recomp_runtime.registers.edi == 0x55556666u, "draw_model_faded preserves edi");
    check(recomp_runtime.registers.ebp == 0x00200100u, "draw_model_faded preserves ebp");
    bool saw_blend_on = false, saw_blend_off = false;
    for (unsigned i = 0u; i < call_count; ++i) {
        if (call_log[i].address == 0x00346240u && call_log[i].ecx == 0x00040304u) {
            if (call_log[i].edx == 1u) saw_blend_on = true;
            if (call_log[i].edx == 0u) saw_blend_off = true;
        }
    }
    check(saw_blend_on && saw_blend_off, "draw_model_faded toggled blend enable on and off");
}

int main(void)
{
    test_ram = (uint8_t *)calloc(1u, RECOMP_XBOX_RAM_SIZE);
    if (test_ram == NULL) abort();
    recomp_fast_ram = test_ram;

    test_render_xform();
    test_render_mesh();
    test_render_state();
    test_render_draw();

    free(test_ram);
    return 0;
}
