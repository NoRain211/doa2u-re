/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled fighter pose shapes: the limb axis matrix builders 0x4b8a0
   and 0x4b920, the pose constraint shape handlers 0x4c140, 0x4c290, 0x4c450,
   0x4c610, 0x4c8b0 and 0x4c9a0 (the 0x4c4d0/0x4c770 circles stay in
   game_fighter_pose.c), and the dead-zone approach step 0x2ece0. Each
   replacement keeps the lifted function's guest RAM writes, register results,
   stack image and float rounding, so rollback peers and SyncTest see the same
   state. */
#include "game_decomp_abi.h"

/* The guest register file the limb axis builders drive. */
static RecompRegisters *const cpu = &recomp_runtime.registers;

#define LIMB_AXIS_MATRIX_BUILD 0x0004b8a0u

/* ── 0x4b8a0: limb_axis_matrix_build(fighter, bone, slot, rx, ry, rz) ────
   Loads the fighter's bone matrix, rotates it by -rx, -ry, -rz (u16 angles,
   x then y then z), stores it to limb axis slot (slot - 0x80), inverts that
   copy into the current transform and tail-jumps to store the inverse to the
   matching inverse slot. cdecl; the tail jump returns to our caller. */
static void limb_axis_matrix_build(void)
{
    const uint32_t entry = cpu->esp;
    const uint32_t fighter = kernel_arg(1u);
    const uint32_t bone = kernel_arg(2u);

    cpu->edx = bone;
    cpu->ecx = (((fighter << 5) + bone) << 6) + GAME_GUEST_FIGHTER_BONE_MATRICES;
    game_guest_push32(cpu->esi);
    cpu->esi = game_guest_read_u32(entry + 0x0cu) - 0x80u;
    game_guest_push32(cpu->edi);
    game_call_pushed(0x0004b8c7u, GAME_FN_MATRIX_LOAD);
    cpu->eax = 0u - game_guest_read_u32(entry + 0x10u);
    game_guest_push32(cpu->eax);
    game_call_pushed(0x0004b8d3u, GAME_FN_MATRIX_ROTATE_X);
    cpu->ecx = 0u - game_guest_read_u32(entry + 0x14u);
    game_guest_push32(cpu->ecx);
    game_call_pushed(0x0004b8dfu, GAME_FN_MATRIX_ROTATE_Y);
    cpu->edx = 0u - game_guest_read_u32(entry + 0x18u);
    game_guest_push32(cpu->edx);
    game_call_pushed(0x0004b8ebu, GAME_FN_MATRIX_ROTATE_Z);
    cpu->esi <<= 6;
    cpu->edi = cpu->esi + GAME_GUEST_LIMB_AXIS_FORWARDS;
    cpu->esp += 0x0cu;
    cpu->ecx = cpu->edi;
    game_call_pushed(0x0004b8feu, GAME_FN_MATRIX_STORE);
    cpu->ecx = cpu->edi;
    game_call_pushed(0x0004b905u, GAME_FN_MATRIX_INVERT_SSE);
    cpu->edi = game_guest_pop32();
    cpu->ecx = cpu->esi + GAME_GUEST_LIMB_AXIS_INVERSES;
    cpu->esi = game_guest_pop32();
    recomp_dispatch_indirect_site(GAME_FN_MATRIX_STORE, entry, __FILE__, __LINE__);
}

/* ── 0x4b920: fighter_limb_axis_matrices_build(fighter) ──────────────────
   Pushes the current transform, builds the eight limb axis matrices and
   their inverses for one fighter, then tail-jumps to pop the transform back.
   The callee's arguments are cleaned up in batches of three, three and two
   calls, so later calls land lower on the stack. */
static const struct LimbAxis {
    uint32_t bone;
    uint32_t slot;
    uint32_t angle_x;
    uint32_t angle_y;
    uint32_t angle_z;
    uint32_t return_address;
} kLimbAxes[8] = {
    { 0x08u, 0x84u, 0x0000u, 0xffffc000u, 0x0000u, 0x0004b943u },
    { 0x04u, 0x85u, 0x0000u, 0x00004000u, 0x0000u, 0x0004b959u },
    { 0x06u, 0x82u, 0xffffc000u, 0x0000u, 0xffffc000u, 0x0004b972u },
    { 0x07u, 0x83u, 0xffffc000u, 0x8000u, 0x00004000u, 0x0004b991u },
    { 0x0eu, 0x88u, 0x0000u, 0x00004000u, 0x0000u, 0x0004b9a7u },
    { 0x0au, 0x89u, 0x0000u, 0xffffc000u, 0x0000u, 0x0004b9bdu },
    { 0x0cu, 0x86u, 0xffffc000u, 0x0000u, 0x00004000u, 0x0004b9d9u },
    { 0x0du, 0x87u, 0xffffc000u, 0x8000u, 0xffffc000u, 0x0004b9f5u },
};

static void fighter_limb_axis_matrices_build(void)
{
    const uint32_t entry = cpu->esp;

    game_guest_push32(cpu->esi);
    cpu->ecx = 0u;
    game_call_pushed(0x0004b928u, GAME_FN_MATRIX_PUSH);
    cpu->esi = game_guest_read_u8(entry + 4u);
    for (unsigned i = 0u; i < 8u; ++i) {
        const struct LimbAxis *const axis = &kLimbAxes[i];

        game_guest_push32(axis->angle_z);
        game_guest_push32(axis->angle_y);
        game_guest_push32(axis->angle_x);
        game_guest_push32(axis->slot);
        game_guest_push32(axis->bone);
        game_guest_push32(cpu->esi);
        game_call_pushed(axis->return_address, LIMB_AXIS_MATRIX_BUILD);
        if (i == 2u || i == 5u) cpu->esp += 0x48u;
    }
    cpu->esp += 0x30u;
    cpu->ecx = 1u;
    cpu->esi = game_guest_pop32();
    recomp_dispatch_indirect_site(GAME_FN_MATRIX_POP, entry, __FILE__, __LINE__);
}

/* The other handlers of the 0x64c79c table share the 0x4c4d0 contract:
   cdecl (float *position, const float *params), ret 0, EAX = 1 when the point
   moved. 0x4bfe0 reaches every one through kernel_call_guest_at, so binding
   them here is all the wiring they need. Each leaves the stack image of the
   original: saved registers, spilled terms, overwritten argument slots and
   the sqrt call's argument and return address. */

/* Shared sqrt + frame spill + stale x87 bound + push-out scale tail of
   0x4c290, 0x4c610, 0x4c8b0 and 0x4c9a0. */
static bool pose_radial_scale(uint32_t call_esp, uint32_t return_address,
    float dist_sq, uint8_t *frame, unsigned dist_slot, float radius,
    float *scale_out)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    float distance;

    recomp_runtime.registers.esp = call_esp;
    distance = game_guest_sqrtf(return_address, dist_sq);
    recomp_runtime.registers.esp = entry;
    game_guest_float_store(frame, dist_slot, distance);
    recomp_runtime.fpu_stack[(recomp_runtime.fpu_top - 2u) & 7u] = (double)radius;
    if (!(radius > distance)) return false;
    *scale_out = (distance == 0.0f) ? 1.0f : (radius - distance) / distance;
    return true;
}

/* ── 0x4c140: push the point out of a box through its nearest face ───────
   params: {min x, max x, min y, max y, min z, max z}. Any face the point is
   outside of returns 0; otherwise the smallest depth wins, the first one on a
   tie, with max z tested last against the running minimum. */
static void pose_box_push_out(void)
{
    const uint32_t point = kernel_arg(1u);
    uint8_t *const pt = game_guest_memory(point, 3u * sizeof(float));
    const uint8_t *const prm = game_guest_memory(kernel_arg(2u), 6u * sizeof(float));
    float depth[6];
    float best;
    unsigned side = 0u;
    uint32_t moved = 0u;

    recomp_runtime.registers.edx = point;
    depth[0] = game_guest_float_load(pt, 0u) - game_guest_float_load(prm, 0u);
    if (0.0f > depth[0]) goto done;
    /* PUSH ESI, which stays below ESP after the return. */
    *recomp_memory_u32(recomp_runtime.registers.esp - 4u) = recomp_runtime.registers.esi;
    depth[1] = game_guest_float_load(prm, 1u) - game_guest_float_load(pt, 0u);
    recomp_runtime.registers.ecx = point + 4u;
    if (0.0f > depth[1]) goto done;
    depth[2] = game_guest_float_load(pt, 1u) - game_guest_float_load(prm, 2u);
    if (0.0f > depth[2]) goto done;
    depth[3] = game_guest_float_load(prm, 3u) - game_guest_float_load(pt, 1u);
    recomp_runtime.registers.ecx = point + 8u;
    if (0.0f > depth[3]) goto done;
    depth[4] = game_guest_float_load(pt, 2u) - game_guest_float_load(prm, 4u);
    if (0.0f > depth[4]) goto done;
    depth[5] = game_guest_float_load(prm, 5u) - game_guest_float_load(pt, 2u);
    if (0.0f > depth[5]) goto done;

    best = depth[0];
    for (unsigned k = 1u; k < 5u; ++k) {
        if (best > depth[k]) {
            best = depth[k];
            side = k;
        }
    }
    if (best > depth[5]) {
        game_guest_float_store(pt, 2u, depth[5] + game_guest_float_load(pt, 2u));
    } else if ((side & 1u) != 0u) {
        /* Even sides are minimum faces, pushed down; odd ones maximum faces. */
        game_guest_float_store(pt, side >> 1, game_guest_float_load(pt, side >> 1) + best);
    } else {
        game_guest_float_store(pt, side >> 1, game_guest_float_load(pt, side >> 1) - best);
    }
    moved = 1u;
done:
    kernel_return_caller_cleanup(moved);
}

/* ── 0x4c290: push the point out of a box with rounded edges ────────────
   params as 0x4c140; the corner radius is half the z extent. A point strictly
   inside the box is measured from the box shrunk by that radius on x and y,
   and from its z floor plus the radius on z, and pushed out to the radius. */
static void pose_rounded_box_push_out(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    uint8_t *const pt = game_guest_memory(kernel_arg(1u), 3u * sizeof(float));
    const uint8_t *const prm = game_guest_memory(kernel_arg(2u), 6u * sizeof(float));
    /* SUB ESP,0xc and PUSH ESI: entry-0x10 ESI, -0xc distance, -8 radius,
       -4 dz; dy and dx go over the two argument slots. */
    uint8_t *const frame = game_guest_memory(entry - 0x10u, 0x1cu);
    float radius, limit, dz, scale;
    float dx = 0.0f, dy = 0.0f;

    memcpy(frame, &recomp_runtime.registers.esi, sizeof(uint32_t));
    if (!(game_guest_float_load(prm, 1u) > game_guest_float_load(pt, 0u) &&
          game_guest_float_load(pt, 0u) > game_guest_float_load(prm, 0u) &&
          game_guest_float_load(prm, 3u) > game_guest_float_load(pt, 1u) &&
          game_guest_float_load(pt, 1u) > game_guest_float_load(prm, 2u) &&
          game_guest_float_load(prm, 5u) > game_guest_float_load(pt, 2u) &&
          game_guest_float_load(pt, 2u) > game_guest_float_load(prm, 4u))) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    radius = (game_guest_float_load(prm, 5u) - game_guest_float_load(prm, 4u)) * 0.5f;
    game_guest_float_store(frame, 2u, radius);

    limit = game_guest_float_load(prm, 1u) - radius;
    game_guest_float_store(frame, 6u, 0.0f);
    if (game_guest_float_load(pt, 0u) > limit) {
        dx = game_guest_float_load(pt, 0u) - limit;
    } else {
        limit = game_guest_float_load(prm, 0u) + radius;
        if (limit > game_guest_float_load(pt, 0u)) dx = game_guest_float_load(pt, 0u) - limit;
    }
    game_guest_float_store(frame, 6u, dx);

    limit = game_guest_float_load(prm, 3u) - radius;
    game_guest_float_store(frame, 5u, 0.0f);
    if (game_guest_float_load(pt, 1u) > limit) {
        dy = game_guest_float_load(pt, 1u) - limit;
    } else {
        limit = game_guest_float_load(prm, 2u) + radius;
        if (limit > game_guest_float_load(pt, 1u)) dy = game_guest_float_load(pt, 1u) - limit;
    }
    game_guest_float_store(frame, 5u, dy);

    dz = game_guest_float_load(pt, 2u) - (game_guest_float_load(prm, 4u) + radius);
    game_guest_float_store(frame, 3u, dz);

    if (!pose_radial_scale(entry - 0x10u, 0x0004c3c3u, (dz * dz + dy * dy) + dx * dx,
            frame, 1u, radius, &scale)) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    game_guest_float_store(pt, 0u, scale * dx + game_guest_float_load(pt, 0u));
    game_guest_float_store(pt, 1u, scale * dy + game_guest_float_load(pt, 1u));
    game_guest_float_store(pt, 2u, scale * dz + game_guest_float_load(pt, 2u));
    kernel_return_caller_cleanup(1u);
}

/* ── 0x4c450: clamp the point into a box ────────────────────────────────
   params as 0x4c140. Bounds are copied as raw words, so the stored value is
   the bound's exact bit pattern. EDX keeps the point and ECX the params,
   except that clamping z up to its minimum leaves that bound's bits in ECX. */
static void pose_box_clamp(void)
{
    const uint32_t point = kernel_arg(1u);
    const uint32_t params = kernel_arg(2u);
    uint8_t *const pt = game_guest_memory(point, 3u * sizeof(float));
    const uint8_t *const prm = game_guest_memory(params, 6u * sizeof(float));
    uint32_t moved = 0u;

    recomp_runtime.registers.ecx = params;
    recomp_runtime.registers.edx = point;
    for (unsigned axis = 0u; axis < 3u; ++axis) {
        unsigned bound;

        if (game_guest_float_load(prm, 2u * axis) > game_guest_float_load(pt, axis)) {
            bound = 2u * axis;
            if (axis == 2u) {
                memcpy(&recomp_runtime.registers.ecx, prm + 4u * bound,
                    sizeof(uint32_t));
            }
        } else if (game_guest_float_load(pt, axis) >
                   game_guest_float_load(prm, 2u * axis + 1u)) {
            bound = 2u * axis + 1u;
        } else {
            continue;
        }
        memcpy(pt + 4u * axis, prm + 4u * bound, sizeof(uint32_t));
        moved = 1u;
    }
    kernel_return_caller_cleanup(moved);
}

/* ── 0x4c610: push the point out of a tapered capsule along z ───────────
   params: {centre x, centre y, radius at min z, radius at max z, min z,
   max z}. Past either end the point is measured from that end's centre with
   that end's radius; between them the radius is interpolated and only x and
   y count. The radius lands over the params argument slot, dz over the
   position one. */
static void pose_tapered_capsule_push_out(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    uint8_t *const pt = game_guest_memory(kernel_arg(1u), 3u * sizeof(float));
    const uint8_t *const prm = game_guest_memory(kernel_arg(2u), 6u * sizeof(float));
    /* SUB ESP,0xc, PUSH ESI, PUSH EDI: entry-0x14 EDI, -0x10 ESI,
       -0xc distance, -8 dx, -4 dy, then +4 dz and +8 radius. */
    uint8_t *const frame = game_guest_memory(entry - 0x14u, 0x20u);
    const float dx = game_guest_float_load(pt, 0u) - game_guest_float_load(prm, 0u);
    const float dy = game_guest_float_load(pt, 1u) - game_guest_float_load(prm, 1u);
    float dz, radius, scale;

    memcpy(frame + 4u, &recomp_runtime.registers.esi, sizeof(uint32_t));
    memcpy(frame, &recomp_runtime.registers.edi, sizeof(uint32_t));
    game_guest_float_store(frame, 3u, dx);
    game_guest_float_store(frame, 4u, dy);
    if (game_guest_float_load(pt, 2u) > game_guest_float_load(prm, 5u)) {
        radius = game_guest_float_load(prm, 3u);
        dz = game_guest_float_load(pt, 2u) - game_guest_float_load(prm, 5u);
    } else if (game_guest_float_load(prm, 4u) > game_guest_float_load(pt, 2u)) {
        radius = game_guest_float_load(prm, 2u);
        dz = game_guest_float_load(pt, 2u) - game_guest_float_load(prm, 4u);
    } else {
        const float t = (game_guest_float_load(pt, 2u) - game_guest_float_load(prm, 4u)) /
                        (game_guest_float_load(prm, 5u) - game_guest_float_load(prm, 4u));

        radius = t * (game_guest_float_load(prm, 3u) - game_guest_float_load(prm, 2u)) +
                 game_guest_float_load(prm, 2u);
        dz = 0.0f;
    }
    game_guest_float_store(frame, 7u, radius);
    game_guest_float_store(frame, 6u, dz);

    if (!pose_radial_scale(entry - 0x14u, 0x0004c6e9u, (dz * dz + dy * dy) + dx * dx,
            frame, 2u, radius, &scale)) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    game_guest_float_store(pt, 0u, scale * dx + game_guest_float_load(pt, 0u));
    game_guest_float_store(pt, 2u, scale * dz + game_guest_float_load(pt, 2u));
    game_guest_float_store(pt, 1u, scale * dy + game_guest_float_load(pt, 1u));
    kernel_return_caller_cleanup(1u);
}

/* ── 0x4c8b0: push the point out of a sphere ────────────────────────────
   params: {centre x, y, z, radius}. The distance lands over the position
   argument slot and dx over the params one. */
static void pose_sphere_push_out(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    uint8_t *const pt = game_guest_memory(kernel_arg(1u), 3u * sizeof(float));
    const uint8_t *const prm = game_guest_memory(kernel_arg(2u), 4u * sizeof(float));
    /* SUB ESP,8, PUSH EBX, ESI, EDI: entry-0x14 EDI, -0x10 ESI, -0xc EBX,
       -8 dy, -4 dz, then +4 distance and +8 dx. */
    uint8_t *const frame = game_guest_memory(entry - 0x14u, 0x20u);
    const float dz = game_guest_float_load(pt, 2u) - game_guest_float_load(prm, 2u);
    const float dy = game_guest_float_load(pt, 1u) - game_guest_float_load(prm, 1u);
    const float dx = game_guest_float_load(pt, 0u) - game_guest_float_load(prm, 0u);
    float scale;

    memcpy(frame + 8u, &recomp_runtime.registers.ebx, sizeof(uint32_t));
    memcpy(frame + 4u, &recomp_runtime.registers.esi, sizeof(uint32_t));
    memcpy(frame, &recomp_runtime.registers.edi, sizeof(uint32_t));
    game_guest_float_store(frame, 4u, dz);
    game_guest_float_store(frame, 3u, dy);
    game_guest_float_store(frame, 7u, dx);

    if (!pose_radial_scale(entry - 0x14u, 0x0004c916u, (dz * dz + dy * dy) + dx * dx,
            frame, 6u, game_guest_float_load(prm, 3u), &scale)) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    game_guest_float_store(pt, 0u, scale * dx + game_guest_float_load(pt, 0u));
    game_guest_float_store(pt, 1u, scale * dy + game_guest_float_load(pt, 1u));
    game_guest_float_store(pt, 2u, scale * dz + game_guest_float_load(pt, 2u));
    kernel_return_caller_cleanup(1u);
}

/* ── 0x4c9a0: push the point out of an axis-aligned ellipsoid ───────────
   params: {centre x, y, z, semi-axis x, y, z}. The offset is divided by the
   semi-axes, pushed out to the unit sphere and scaled back. The normalised x
   lands over the position argument slot and the distance over the params
   one. */
static void pose_ellipsoid_push_out(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    uint8_t *const pt = game_guest_memory(kernel_arg(1u), 3u * sizeof(float));
    const uint8_t *const prm = game_guest_memory(kernel_arg(2u), 6u * sizeof(float));
    /* SUB ESP,0x14, PUSH ESI, PUSH EDI: entry-0x1c EDI, -0x18 ESI,
       -0x14 axis x, -0x10 ny, -0xc axis y, -8 nz, -4 axis z, then +4 nx and
       +8 distance. */
    uint8_t *const frame = game_guest_memory(entry - 0x1cu, 0x28u);
    const float axis_x = game_guest_float_load(prm, 3u);
    const float axis_y = game_guest_float_load(prm, 4u);
    const float axis_z = game_guest_float_load(prm, 5u);
    const float nx = (game_guest_float_load(pt, 0u) - game_guest_float_load(prm, 0u)) / axis_x;
    const float ny = (game_guest_float_load(pt, 1u) - game_guest_float_load(prm, 1u)) / axis_y;
    const float nz = (game_guest_float_load(pt, 2u) - game_guest_float_load(prm, 2u)) / axis_z;
    float scale;

    memcpy(frame + 4u, &recomp_runtime.registers.esi, sizeof(uint32_t));
    memcpy(frame, &recomp_runtime.registers.edi, sizeof(uint32_t));
    game_guest_float_store(frame, 2u, axis_x);
    game_guest_float_store(frame, 4u, axis_y);
    game_guest_float_store(frame, 6u, axis_z);
    game_guest_float_store(frame, 5u, nz);
    game_guest_float_store(frame, 3u, ny);
    game_guest_float_store(frame, 8u, nx);

    if (!pose_radial_scale(entry - 0x1cu, 0x0004ca32u, (nz * nz + ny * ny) + nx * nx,
            frame, 9u, 1.0f, &scale)) {
        kernel_return_caller_cleanup(0u);
        return;
    }
    game_guest_float_store(pt, 0u, (scale * nx) * axis_x + game_guest_float_load(pt, 0u));
    game_guest_float_store(pt, 1u, (scale * ny) * axis_y + game_guest_float_load(pt, 1u));
    game_guest_float_store(pt, 2u, (scale * nz) * axis_z + game_guest_float_load(pt, 2u));
    kernel_return_caller_cleanup(1u);
}

/* ── 0x2ece0: move *v towards target past a dead zone, step capped ──────
   cdecl (float *v, float target, float dead, float divisor, float max_step),
   ret 0. A zero divisor or *v already at the target does nothing; inside the
   dead zone nothing moves; outside it the overshoot over the divisor is the
   step, capped at max_step and never reversing (a reversed step adds +0.0,
   which still turns a -0.0 *v into +0.0). AH keeps the last UCOMISS's LAHF,
   and ECX = v once the divisor passed. */
static void approach_with_deadzone(void)
{
    const uint32_t value = kernel_arg(1u);
    const float target = game_kernel_arg_f32(2u);
    const float dead = game_kernel_arg_f32(3u);
    const float divisor = game_kernel_arg_f32(4u);
    const float max_step = game_kernel_arg_f32(5u);
    uint32_t eax = game_set_ah(recomp_runtime.registers.eax,
        game_ucomiss_ah(0.0f, divisor));
    float current;
    float diff;
    float step;

    /* UCOMISS; LAHF; TEST AH,0x44; JNP: leaves only on an ordered equal. */
    if (0.0f == divisor) goto done;
    recomp_runtime.registers.ecx = value;
    current = game_guest_read_f32(value);
    eax = game_set_ah(eax, game_ucomiss_ah(current, target));
    if (current == target) goto done;

    diff = target - current;
    if (diff > dead) {
        step = (diff - dead) / divisor;
        if (step > max_step) {
            step = max_step;
        } else if (0.0f > step) {
            step = 0.0f;
        }
    } else if ((0.0f - dead) > diff) {
        const float floor_step = 0.0f - max_step;

        step = (diff + dead) / divisor;
        if (step > 0.0f) {
            step = 0.0f;
        } else if (floor_step > step) {
            step = floor_step;
        }
    } else {
        goto done;
    }
    game_guest_write_f32(value, game_guest_read_f32(value) + step);
done:
    kernel_return_caller_cleanup(eax);
}

RecompFunction recomp_pose_shapes_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x0002ece0u: return approach_with_deadzone;
    case 0x0004b8a0u: return limb_axis_matrix_build;
    case 0x0004b920u: return fighter_limb_axis_matrices_build;
    case 0x0004c140u: return pose_box_push_out;
    case 0x0004c290u: return pose_rounded_box_push_out;
    case 0x0004c450u: return pose_box_clamp;
    case 0x0004c610u: return pose_tapered_capsule_push_out;
    case 0x0004c8b0u: return pose_sphere_push_out;
    case 0x0004c9a0u: return pose_ellipsoid_push_out;
    default: return NULL;
    }
}
