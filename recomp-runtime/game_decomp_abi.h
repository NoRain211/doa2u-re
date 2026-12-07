/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared guest-ABI primitives for hand-decompiled game_*.c modules.
   Centralises the recomp_types.h macro hygiene, typed guest RAM loads/stores,
   x86 register/stack/call helpers, SSE UCOMISS/LAHF and CVTTSS2SI semantics,
   Intel RSQRTSS Newton refinement, x87 stack helpers, cloth pull helpers, and
   shared fighter/stage guest addresses so individual decomp modules do not
   duplicate them. */
#ifndef RECOMP_GAME_DECOMP_ABI_H
#define RECOMP_GAME_DECOMP_ABI_H

#include "game_decomp.h"
#include "kernel_abi.h"
#include "recomp_types.h"

#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

/* recomp_types.h maps guest register names onto recomp_runtime.registers and
   redirects memcpy/memset to guest-memory copies for generated code. Drop
   both sets once here so every hand-decompiled module uses standard C names. */
#undef memcpy
#undef memset
#undef eax
#undef ecx
#undef edx
#undef ebx
#undef esi
#undef edi
#undef esp
#undef ebp
#undef g_esp
#undef g_ebp
#undef g_seh_ebp

/* Shared guest RAM addresses used across fighter pose, cloth, rope, accessory
   and stage-terrain decomp modules.
   Bone matrix convention (verified from 0x4b8a0 / 0x4b905 / 0x4bfe0):
     - Forward (bone-local -> world): per-fighter palette pointer at 0x850504,
       shared limb-axis table (>= 0x80) at 0x84a0c0.
     - Inverse (world -> bone-local): per-fighter palette pointer at 0x80b7a0,
       shared limb-axis table (>= 0x80) at 0x849e40. */
enum {
    GAME_GUEST_BONE_INVERSE_PALETTE_PTR = 0x0080b7a0u,
    GAME_GUEST_FIGHTER_OBJECTS = 0x0080b7a4u,
    GAME_GUEST_LIMB_AXIS_INVERSES = 0x00849e40u,
    GAME_GUEST_LIMB_AXIS_FORWARDS = 0x0084a0c0u,
    GAME_GUEST_CLOTH_ROOTS = 0x0084a348u,
    GAME_GUEST_CLOTH_VECTORS = 0x0084a508u,
    GAME_GUEST_CLOTH_REST = 0x0084a6c8u,
    GAME_GUEST_SKIN_MATRIX_STACK = 0x00850350u,
    GAME_GUEST_CLOTH_ALWAYS_PULL = 0x00850348u,
    GAME_GUEST_ALT_MATRIX_DRAW = 0x008503e4u,
    GAME_GUEST_FIGHTER_RENDER_OPTIONS = 0x008504ecu,
    GAME_GUEST_VERTEX_OFFSET = 0x008504f4u,
    GAME_GUEST_BONE_FORWARD_PALETTE_PTR = 0x00850504u,
    GAME_GUEST_FIGHTER_BONE_MATRICES = 0x00875c20u,
    GAME_GUEST_STAGE_SLOT = 0x008783a9u,
    GAME_GUEST_TASKS_SUSPENDED = 0x008783c9u,
    /* Per-fighter 32 x vec4 bone world-position/sphere table (2 slots, 0x400
       bytes: 0x8793f0..0x8797f0), read by cloth yaw limits and accessory
       collision. */
    GAME_GUEST_FIGHTER_BONE_SPHERES = 0x008793f0u,
    GAME_GUEST_FIGHTER_BONE_SPHERES_END = 0x008797f0u,
    GAME_GUEST_STAGE_IDS = 0x0087cfa4u,
    GAME_GUEST_STAGE_GROUND = 0x00e0d690u,
    GAME_GUEST_POINT_SHAPE_HANDLERS = 0x0064c79cu,
    GAME_GUEST_SEGMENT_SHAPE_HANDLERS = 0x0064c7c0u,
    GAME_GUEST_MATRIX_STACK_TOP = 0x00ea60c0u,
    /* Guest .rdata float constant addresses (distinct from float values). */
    GAME_GUEST_F32_HALF_ADDR = 0x003c1a40u,
    GAME_GUEST_F32_ONE_ADDR = 0x003c1a44u,
    GAME_GUEST_F32_ZERO_ADDR = 0x003c2a10u,
    GAME_GUEST_F32_FLOOR_STEP_ADDR = 0x003c2d84u,
    GAME_GUEST_F32_FLOOR_BIAS_ADDR = 0x003c2e68u
};

/* Commonly called guest routines across decomp modules. */
enum {
    GAME_FN_FAST_SQRT = 0x00282ef0u,
    GAME_FN_SIN_U16 = 0x002835b0u,
    GAME_FN_COS_U16 = 0x002835c0u,
    GAME_FN_ATAN2_U16 = 0x002836c0u,
    GAME_FN_VEC3_NORMALIZE = 0x00283840u,
    GAME_FN_VEC3_CROSS = 0x00283ac0u,
    GAME_FN_VEC3_LENGTH = 0x00283b20u,
    GAME_FN_VEC3_SET_LENGTH = 0x00283b80u,
    GAME_FN_MATRIX_LOAD_IDENTITY = 0x00283e50u,
    GAME_FN_MATRIX_LOAD = 0x00283ea0u,
    GAME_FN_MATRIX_STORE = 0x00283ed0u,
    GAME_FN_MATRIX_GET_TRANSLATION = 0x00283fb0u,
    GAME_FN_MATRIX_TRANSLATE_VEC3 = 0x00284070u,
    GAME_FN_MATRIX_PUSH = 0x002840d0u,
    GAME_FN_MATRIX_POP = 0x00284140u,
    GAME_FN_MATRIX_TRANSFORM_IN_PLACE = 0x00284260u,
    GAME_FN_MATRIX_TRANSFORM_POINT = 0x002842c0u,
    GAME_FN_MATRIX_TRANSFORM_DIRECTION_TO = 0x00284370u,
    GAME_FN_MATRIX_LOAD_RIGID_INVERSE = 0x00284570u,
    GAME_FN_MATRIX_STACK_INVERT = 0x002847f0u,
    GAME_FN_MATRIX_INVERT_SSE = 0x00284e10u,
    GAME_FN_MATRIX_PREMULTIPLY = 0x00285240u,
    GAME_FN_MATRIX_ROTATE_X = 0x002852c0u,
    GAME_FN_MATRIX_ROTATE_Y = 0x002853e0u,
    GAME_FN_MATRIX_ROTATE_Z = 0x00285500u,
    GAME_FN_MODEL_DRAW = 0x00288aa0u,
    GAME_FN_WIND_SAMPLE = 0x0026bb80u,
    GAME_FN_GROUND_HEIGHT = 0x00146920u,
    GAME_FN_VB_LOCK = 0x00346190u,
    GAME_FN_FLOOR_CLAMP = 0x0004bde0u,
    GAME_FN_POSE_CONSTRAINTS = 0x0004bfe0u,
    GAME_FN_SEGMENT_COLLIDE = 0x0004ce80u,
    GAME_FN_TWIST_LIMIT = 0x0004df20u,
    GAME_FN_GRID_DISTANCE = 0x0004ed80u,
    GAME_FN_GRID_COLLIDE = 0x0004f9a0u,
    GAME_FN_POINT_COLLIDE = 0x0004fb80u,
    GAME_FN_CHAIN_CONSTRAIN = 0x0004fd00u,
    GAME_FN_STRAND_SKIN = 0x00050940u,
    GAME_FN_STRAND_SKIN_ALT = 0x00050a50u,
    GAME_FN_ROPE_SKIN = 0x00057010u
};

/* ---- Guest RAM helpers -------------------------------------------------- */

static inline void game_guest_write_u32(uint32_t address, uint32_t value)
{
    *recomp_memory_u32(address) = value;
}

static inline void game_guest_write_u16(uint32_t address, uint16_t value)
{
    memcpy(game_guest_memory(address, sizeof value), &value, sizeof value);
}

static inline void game_guest_write_u8(uint32_t address, uint8_t value)
{
    *game_guest_memory(address, 1u) = value;
}

static inline void game_guest_read_vec4(uint32_t address, float out[4])
{
    memcpy(out, game_guest_memory(address, 4u * sizeof(float)),
        4u * sizeof(float));
}

static inline void game_guest_write_vec4(uint32_t address, const float in[4])
{
    memcpy(game_guest_memory(address, 4u * sizeof(float)), in,
        4u * sizeof(float));
}

static inline void game_guest_add_f32(uint32_t out, uint32_t first,
    uint32_t second)
{
    game_guest_write_f32(out,
        game_guest_read_f32(first) + game_guest_read_f32(second));
}

static inline void game_guest_sub_f32(uint32_t out, uint32_t first,
    uint32_t second)
{
    game_guest_write_f32(out,
        game_guest_read_f32(first) - game_guest_read_f32(second));
}

static inline void game_guest_inc_f32(uint32_t address, float delta)
{
    game_guest_write_f32(address, game_guest_read_f32(address) + delta);
}

static inline void game_guest_dec_f32(uint32_t address, float delta)
{
    game_guest_write_f32(address, game_guest_read_f32(address) - delta);
}

static inline void game_guest_vec4_op(uint32_t out, uint32_t a, uint32_t b,
    bool subtract)
{
    float va[4], vb[4], vr[4];

    game_guest_read_vec4(a, va);
    game_guest_read_vec4(b, vb);
    for (unsigned i = 0u; i < 4u; ++i) {
        vr[i] = subtract ? va[i] - vb[i] : va[i] + vb[i];
    }
    game_guest_write_vec4(out, vr);
}

/* ---- Float bit casts, x86 flags & CVTTSS2SI ----------------------------- */

static inline uint32_t game_f32_to_bits(float value)
{
    uint32_t bits;

    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static inline float game_bits_to_f32(uint32_t bits)
{
    float value;

    memcpy(&value, &bits, sizeof value);
    return value;
}

static inline float game_kernel_arg_f32(unsigned index)
{
    return game_bits_to_f32(kernel_arg(index));
}

static inline uint32_t game_set_low8(uint32_t reg, uint32_t value)
{
    return (reg & 0xffffff00u) | (value & 0xffu);
}

static inline uint32_t game_set_low16(uint32_t reg, uint32_t value)
{
    return (reg & 0xffff0000u) | (value & 0xffffu);
}

/* AH after UCOMISS left, right; LAHF: bit 1 always set (0x02), ZF=0x40,
   PF=0x04, CF=0x01. Unordered (NaN) sets ZF|PF|CF -> 0x47. */
static inline uint32_t game_ucomiss_ah(float left, float right)
{
    if (!(left == left) || !(right == right)) return 0x47u;
    if (left == right) return 0x42u;
    return left < right ? 0x03u : 0x02u;
}

static inline uint32_t game_set_ah(uint32_t eax, uint32_t ah)
{
    return (eax & 0xffff00ffu) | ((ah & 0xffu) << 8);
}

/* x86 CVTTSS2SI: truncates finite floats in [-2^31, 2^31) to int32_t; returns
   0x80000000 (INT32_MIN) for NaN or out-of-range inputs without C UB. */
static inline int32_t game_cvttss2si(float value)
{
    if (!(value >= -2147483648.0f && value < 2147483648.0f)) return INT32_MIN;
    return (int32_t)value;
}

/* ---- Intel RSQRTSS Newton refinement (0x282ef0 / 0x282f50) -------------- */

static inline float game_rsqrt_refined(float value)
{
    const float estimate = recomp_rsqrtss(value);
    const float cube = value * estimate * estimate * estimate;
    const float correction = cube * 0.5f;
    const float scaled = estimate * 1.5f;

    return scaled - correction;
}

static inline float game_sqrt_refined(float value)
{
    if (value == 0.0f) return 0.0f;
    return game_rsqrt_refined(value) * value;
}

/* ---- x87 & guest stack / call helpers ----------------------------------- */

static inline double game_x87_st0(void)
{
    return recomp_runtime.fpu_stack[recomp_runtime.fpu_top];
}

static inline void game_x87_set_st0(double value)
{
    recomp_runtime.fpu_stack[recomp_runtime.fpu_top] = value;
}

static inline void game_x87_push(double value)
{
    const uint32_t top = (recomp_runtime.fpu_top + 7u) & 7u;

    recomp_runtime.fpu_top = top;
    recomp_runtime.fpu_stack[top] = value;
}

static inline double game_x87_pop(void)
{
    const double value = recomp_runtime.fpu_stack[recomp_runtime.fpu_top];

    recomp_runtime.fpu_top = (recomp_runtime.fpu_top + 1u) & 7u;
    return value;
}

static inline void game_x87_fstp_f32(uint32_t address)
{
    game_guest_write_f32(address, (float)game_x87_pop());
}

/* FCOMIP ST(0), ST(1); FSTP ST(0): pops both operands, returns ST(0) > ST(1). */
static inline bool game_x87_fcomip_pop2(void)
{
    const double st0 = game_x87_st0();
    const double st1 = recomp_runtime.fpu_stack[(recomp_runtime.fpu_top + 1u) & 7u];

    recomp_runtime.fpu_top = (recomp_runtime.fpu_top + 2u) & 7u;
    return st0 > st1;
}

static inline void game_guest_push32(uint32_t value)
{
    recomp_runtime.registers.esp -= 4u;
    game_guest_write_u32(recomp_runtime.registers.esp, value);
}

static inline uint32_t game_guest_pop32(void)
{
    const uint32_t value = game_guest_read_u32(recomp_runtime.registers.esp);

    recomp_runtime.registers.esp += 4u;
    return value;
}

/* CALL target with arguments already pushed onto the guest stack. */
static inline void game_call_pushed(uint32_t return_address, uint32_t target)
{
    kernel_call_guest_at(return_address, target, NULL, 0u);
}

/* CALL target with ESP set to `esp` before pushing `arguments[0..count-1]`. */
static inline void game_call_at(uint32_t esp, uint32_t return_address,
    uint32_t target, const uint32_t *arguments, unsigned count)
{
    recomp_runtime.registers.esp = esp;
    kernel_call_guest_at(return_address, target, arguments, count);
}

static inline void game_call_arg1(uint32_t esp, uint32_t return_address,
    uint32_t target, uint32_t argument)
{
    game_call_at(esp, return_address, target, &argument, 1u);
}

/* CALL with explicit stack/ECX/EDX, restoring ESP afterwards and returning EAX. */
static inline uint32_t game_call_from(uint32_t return_address,
    uint32_t stack, uint32_t target, uint32_t ecx, uint32_t edx,
    const uint32_t *arguments, unsigned count)
{
    const uint32_t saved = recomp_runtime.registers.esp;
    uint32_t result;

    recomp_runtime.registers.esp = stack;
    recomp_runtime.registers.ecx = ecx;
    recomp_runtime.registers.edx = edx;
    kernel_call_guest_at(return_address, target, arguments, count);
    result = recomp_runtime.registers.eax;
    recomp_runtime.registers.esp = saved;
    return result;
}

/* 0x2842c0 / 0x284370 with ECX = in, EDX = out at explicit guest ESP. */
static inline void game_transform_at(uint32_t esp, uint32_t return_address,
    uint32_t target, uint32_t in, uint32_t out)
{
    recomp_runtime.registers.ecx = in;
    recomp_runtime.registers.edx = out;
    game_call_at(esp, return_address, target, NULL, 0u);
}

/* Call 0x282ef0 (fast_sqrt) at the current guest ESP and pop its float result. */
static inline float game_guest_sqrtf(uint32_t return_address, float value)
{
    const uint32_t argument = game_f32_to_bits(value);

    kernel_call_guest_at(return_address, GAME_FN_FAST_SQRT, &argument, 1u);
    return (float)game_x87_pop();
}

/* Bone matrix address from bone index: indices < 0x80 dereference the
   per-fighter palette pointer (storing it into *scratch if non-NULL, mirroring
   MOV reg, [palette_ptr]); indices >= 0x80 index the shared limb-axis table. */
static inline uint32_t game_bone_matrix_select(uint32_t index, bool inverse,
    uint32_t *scratch)
{
    if (index < 0x80u) {
        const uint32_t base = game_guest_read_u32(inverse
            ? GAME_GUEST_BONE_INVERSE_PALETTE_PTR
            : GAME_GUEST_BONE_FORWARD_PALETTE_PTR);

        if (scratch != NULL) *scratch = base;
        return base + (index << 6);
    }
    return (inverse ? GAME_GUEST_LIMB_AXIS_INVERSES : GAME_GUEST_LIMB_AXIS_FORWARDS)
        + ((index - 0x80u) << 6);
}

/* ---- Shared cloth distance-pull helpers (0x57550 / 0x59c90) ------------- */

static inline bool game_cloth_sqrt_exceeds(uint32_t return_address, float sum,
    uint32_t dist_slot, uint32_t rest_slot)
{
    game_guest_push32(recomp_runtime.registers.ecx);
    game_guest_write_f32(recomp_runtime.registers.esp, sum);
    game_call_pushed(return_address, GAME_FN_FAST_SQRT);
    game_x87_fstp_f32(dist_slot);
    game_x87_push((double)game_guest_read_f32(rest_slot));
    recomp_runtime.registers.esp += 4u;
    game_x87_push((double)game_guest_read_f32(dist_slot));
    return game_x87_fcomip_pop2();
}

static inline float game_cloth_pull_scale(uint32_t dist_slot,
    uint32_t rest_slot)
{
    float dist = game_guest_read_f32(dist_slot);

    recomp_runtime.registers.eax =
        game_set_ah(recomp_runtime.registers.eax, game_ucomiss_ah(dist, 0.0f));
    if (dist == 0.0f) dist = 1.0f;
    return (dist - game_guest_read_f32(rest_slot)) / dist;
}

static inline void game_cloth_pull_point(uint32_t point, float scale,
    uint32_t dx_slot, uint32_t dy_slot, uint32_t dz_slot)
{
    float x2 = game_guest_read_f32(point);
    float x1 = scale * game_guest_read_f32(dx_slot);
    float x0;

    x2 = x2 - x1;
    game_guest_write_f32(point, x2);
    x2 = game_guest_read_f32(point + 4u);
    x1 = scale * game_guest_read_f32(dy_slot);
    x0 = scale * game_guest_read_f32(dz_slot);
    x2 = x2 - x1;
    x1 = game_guest_read_f32(point + 8u);
    x1 = x1 - x0;
    game_guest_write_f32(point + 4u, x2);
    game_guest_write_f32(point + 8u, x1);
}

#endif
