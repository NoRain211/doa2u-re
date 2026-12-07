/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled stage height queries: the rounded ground height 0x146920
   and the bilinear floor height 0x146e90. Each replacement keeps the lifted
   function's guest RAM writes, register results, stack image and x87
   rounding, so rollback peers and SyncTest see the same state. */
#include "game_decomp_abi.h"

/* ── stage height grids ─────────────────────────────────────────────────
   A grid has a cell size, a height scale and base, x/z bounds, a row stride
   and u16 cells: the low 12 bits are the height, and a top nibble of 0xe on
   the special grid at 0xe0d64c marks a tile at the special height. The stage
   kind byte (0x87cfa4 indexed by the stage at 0x8783a9) routes kind 0x37 and,
   for the ground table 0xe0d690 without a grid, kind 0x39 to their own
   routines. */
#define STAGE_SPECIAL_GRID 0x00e0d64cu
#define STAGE_EDGE_GRID 0x00e0d6e8u
#define STAGE_SPECIAL_HEIGHT 10000.0f /* 0x3c2c00 */

typedef struct StageHeightGrid {
    float cell;          /* +0x00 */
    float scale;         /* +0x04: a cell's height is h / scale + base */
    float base;          /* +0x08 */
    float min_x;         /* +0x0c */
    float min_z;         /* +0x10 */
    float max_x;         /* +0x14 */
    float max_z;         /* +0x18 */
    uint32_t reserved_1c;
    uint32_t stride;     /* +0x20: cells per row */
    uint32_t cells;      /* +0x24: guest address of the u16 cells, 0 = none */
} StageHeightGrid;

static uint16_t stage_cell(uint32_t cells, uint32_t index)
{
    return game_guest_read_u16(cells + index * 2u);
}

static uint8_t stage_kind(uint32_t index)
{
    return game_guest_read_u8(GAME_GUEST_STAGE_IDS + index);
}

/* The common head of 0x146920 and 0x146e90: no grid, or a point outside it.
   Returns 1 when it settled the query. For the kind 0x39 call the original's
   stack is "frame" bytes below the entry. */
static int stage_height_edge(const StageHeightGrid *grid, uint32_t table,
    float x, float z, uint32_t frame, uint32_t call_return)
{
    const uint32_t entry = recomp_runtime.registers.esp;

    if (grid->cells == 0u) {
        recomp_runtime.registers.eax = table;
        recomp_runtime.registers.ecx = 0u;
        if (table == GAME_GUEST_STAGE_GROUND) {
            const uint32_t index = game_guest_read_u8(GAME_GUEST_STAGE_SLOT);

            recomp_runtime.registers.eax = index;
            if (stage_kind(index) == 0x39u) {
                uint32_t arguments[2];

                memcpy(&arguments[0], &x, sizeof x);
                memcpy(&arguments[1], &z, sizeof z);
                recomp_runtime.registers.ecx = arguments[1];
                recomp_runtime.registers.edx = arguments[0];
                recomp_runtime.registers.esp = entry - frame;
                kernel_call_guest_at(call_return, 0x00149e20u, arguments, 2u);
                recomp_runtime.registers.esp = entry;
                return 1;
            }
        }
        game_x87_push(1.0);
        return 1;
    }
    /* COMISS/JA: a NaN coordinate counts as inside. */
    if (grid->min_x > x || x > grid->max_x || grid->min_z > z || z > grid->max_z) {
        const uint32_t edge = *recomp_memory_u32(STAGE_EDGE_GRID);

        recomp_runtime.registers.eax = table;
        recomp_runtime.registers.ecx = grid->cells;
        recomp_runtime.registers.edx = edge;
        game_x87_push(game_x87_round((double)grid->base +
            (edge == grid->cells ? 1.0 : (double)STAGE_SPECIAL_HEIGHT)));
        return 1;
    }
    return 0;
}

/* ── 0x146920: ground height under (x, z), rounded to the nearest cell ───
   cdecl (table *, float x, float z), ret 0, result in st(0). Stage kind 0x37
   tail-jumps to 0x146890 with the same stack. The plain cell height is built
   from the cell word stored over the table argument slot. */
static void stage_ground_height(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    const uint32_t table = kernel_arg(1u);
    const float x = game_kernel_arg_f32(2u);
    const float z = game_kernel_arg_f32(3u);
    StageHeightGrid grid;
    uint32_t index;
    float inverse;
    int32_t ix;
    int32_t iz;
    uint32_t cell;

    memcpy(&grid, game_guest_memory(table, sizeof grid), sizeof grid);
    if (stage_height_edge(&grid, table, x, z, 0u, 0x00146951u)) {
        kernel_return_caller_cleanup(recomp_runtime.registers.eax);
        return;
    }
    index = game_guest_read_u8(GAME_GUEST_STAGE_SLOT);
    if (stage_kind(index) == 0x37u) {
        *recomp_memory_u32(entry + 4u) = table;
        recomp_runtime.registers.eax = table;
        recomp_runtime.registers.ecx = grid.cells;
        recomp_runtime.registers.edx = index;
        /* JMP: 0x146890 returns to our caller and pops the return address. */
        recomp_dispatch_indirect_site(0x00146890u, entry, __FILE__, __LINE__);
        return;
    }

    inverse = 1.0f / grid.cell;
    ix = game_cvttss2si((x - grid.min_x) * inverse + 0.5f);
    iz = game_cvttss2si((z - grid.min_z) * inverse + 0.5f);
    /* PUSH ESI, PUSH EDI. */
    *recomp_memory_u32(entry - 4u) = recomp_runtime.registers.esi;
    *recomp_memory_u32(entry - 8u) = recomp_runtime.registers.edi;
    recomp_runtime.registers.eax = table;
    recomp_runtime.registers.edx = (uint32_t)ix;
    cell = stage_cell(grid.cells, grid.stride * (uint32_t)ix + (uint32_t)iz);
    if (*recomp_memory_u32(STAGE_SPECIAL_GRID) == grid.cells &&
        (cell & 0xf000u) == 0xe000u) {
        recomp_runtime.registers.ecx = grid.cells;
        game_x87_push(game_x87_round((double)grid.base + (double)STAGE_SPECIAL_HEIGHT));
        kernel_return_caller_cleanup(table);
        return;
    }
    cell &= 0xfffu;
    *recomp_memory_u32(entry + 4u) = cell;
    recomp_runtime.registers.ecx = cell;
    {
        double height = game_x87_round((double)(int32_t)cell / (double)grid.scale);

        height = game_x87_round(height + (double)grid.base);
        game_x87_push(game_x87_round(height + 1.0));
    }
    kernel_return_caller_cleanup(table);
}

/* ── 0x146e90: floor height at (x, z), bilinear between four cells ──────
   cdecl (table *, float x, float z), ret 0, result in st(0). Stage kind 0x37
   asks 0x146bf0 first and, when that misses, lets 0x1466d0 rewrite the three
   arguments in place, then samples without checking the bounds again. The
   x87 sum runs in the original's order; the registers it pops keep their last
   values. Leaves EAX = table, ECX = the (x+1, z) cell and EDX = stride. */
static void stage_floor_height_at(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    uint32_t table = kernel_arg(1u);
    float x = game_kernel_arg_f32(2u);
    float z = game_kernel_arg_f32(3u);
    StageHeightGrid grid;
    uint32_t index;
    float inverse;
    int32_t ix;
    int32_t iz;
    uint32_t cell;

    memcpy(&grid, game_guest_memory(table, sizeof grid), sizeof grid);
    if (stage_height_edge(&grid, table, x, z, 0x10u, 0x00146ec4u)) {
        kernel_return_caller_cleanup(recomp_runtime.registers.eax);
        return;
    }
    index = game_guest_read_u8(GAME_GUEST_STAGE_SLOT);
    recomp_runtime.registers.ecx = index;
    if (stage_kind(index) == 0x37u) {
        uint32_t arguments[4];

        arguments[0] = entry - 8u;
        arguments[1] = table;
        memcpy(&arguments[2], &x, sizeof x);
        memcpy(&arguments[3], &z, sizeof z);
        recomp_runtime.registers.eax = table;
        recomp_runtime.registers.ecx = arguments[2];
        recomp_runtime.registers.edx = entry - 8u;
        recomp_runtime.registers.esp = entry - 0x10u;
        kernel_call_guest_at(0x00146f36u, 0x00146bf0u, arguments, 4u);
        recomp_runtime.registers.esp = entry;
        if (recomp_runtime.registers.eax != 0u) {
            game_x87_push((double)game_guest_read_f32(entry - 8u));
            kernel_return_caller_cleanup(recomp_runtime.registers.eax);
            return;
        }
        arguments[0] = entry + 4u;
        arguments[1] = entry + 8u;
        arguments[2] = entry + 0x0cu;
        recomp_runtime.registers.eax = entry + 0x0cu;
        recomp_runtime.registers.ecx = entry + 8u;
        recomp_runtime.registers.edx = entry + 4u;
        recomp_runtime.registers.esp = entry - 0x10u;
        kernel_call_guest_at(0x00146f59u, 0x001466d0u, arguments, 3u);
        recomp_runtime.registers.esp = entry;
        z = game_kernel_arg_f32(3u);
        x = game_kernel_arg_f32(2u);
        table = kernel_arg(1u);
        memcpy(&grid, game_guest_memory(table, sizeof grid), sizeof grid);
    }

    inverse = 1.0f / grid.cell;
    ix = game_cvttss2si((x - grid.min_x) * inverse);
    iz = game_cvttss2si((z - grid.min_z) * inverse);
    /* PUSH ESI, PUSH EDI. */
    *recomp_memory_u32(entry - 0x14u) = recomp_runtime.registers.esi;
    *recomp_memory_u32(entry - 0x18u) = recomp_runtime.registers.edi;
    recomp_runtime.registers.eax = table;
    cell = grid.stride * (uint32_t)ix + (uint32_t)iz;
    if (*recomp_memory_u32(STAGE_SPECIAL_GRID) == grid.cells &&
        (stage_cell(grid.cells, cell) & 0xf000u) == 0xe000u) {
        recomp_runtime.registers.ecx = grid.cells;
        recomp_runtime.registers.edx = 0xe000u;
        game_x87_push(game_x87_round((double)grid.base + (double)STAGE_SPECIAL_HEIGHT));
        kernel_return_caller_cleanup(table);
        return;
    }

    *recomp_memory_u32(entry - 0x1cu) = recomp_runtime.registers.ebx; /* PUSH EBX */
    {
        const uint32_t h00 = stage_cell(grid.cells, cell) & 0xfffu;
        const uint32_t h01 = stage_cell(grid.cells, cell + 1u) & 0xfffu;
        const uint32_t h11 = stage_cell(grid.cells, cell + 1u + grid.stride) & 0xfffu;
        const uint32_t h10 = stage_cell(grid.cells, cell + grid.stride) & 0xfffu;
        const float fx = (x - ((float)ix * grid.cell + grid.min_x)) * inverse;
        const float fz = (z - ((float)iz * grid.cell + grid.min_z)) * inverse;
        const float rest_x = 1.0f - fx;
        const float rest_z = 1.0f - fz;
        const uint32_t top = recomp_runtime.fpu_top;
        double *const st = recomp_runtime.fpu_stack;
        const uint32_t s1 = (top - 1u) & 7u;
        const uint32_t s2 = (top - 2u) & 7u;
        const uint32_t s3 = (top - 3u) & 7u;
        const uint32_t s4 = (top - 4u) & 7u;

        /* The frame as the original leaves it: the last word written to each
           slot (h00 and h01 pass through +4 before fx lands there). */
        game_guest_write_f32(entry + 4u, fx);
        *recomp_memory_u32(entry - 4u) = h10;
        game_guest_write_f32(entry - 8u, rest_x);
        game_guest_write_f32(entry - 0x0cu, rest_z);
        game_guest_write_f32(entry - 0x10u, fz);

        st[s1] = (double)(int32_t)h00;
        st[s2] = (double)(int32_t)h01;
        st[s3] = game_x87_round((double)(int32_t)h11 * (double)fz);
        st[s3] = game_x87_round(st[s3] * (double)fx);
        st[s4] = game_x87_round((double)(int32_t)h10 * (double)rest_z);
        st[s4] = game_x87_round(st[s4] * (double)fx);
        st[s3] = game_x87_round(st[s3] + st[s4]);
        st[s4] = game_x87_round((double)fz * (double)rest_x);
        st[s4] = game_x87_round(st[s4] * st[s2]);
        st[s3] = game_x87_round(st[s3] + st[s4]);
        st[s4] = game_x87_round((double)rest_z * (double)rest_x);
        st[s4] = game_x87_round(st[s4] * st[s1]);
        st[s3] = game_x87_round(st[s3] + st[s4]);
        st[s3] = game_x87_round(st[s3] / (double)grid.scale);
        st[s3] = game_x87_round(st[s3] + (double)grid.base);
        st[s3] = game_x87_round(st[s3] + 1.0);
        st[s1] = st[s3]; /* FSTP ST2, then FSTP ST0 */
        recomp_runtime.fpu_top = s1;

        recomp_runtime.registers.ecx = h10;
        recomp_runtime.registers.edx = grid.stride;
    }
    kernel_return_caller_cleanup(table);
}

RecompFunction recomp_stage_height_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x00146920u: return stage_ground_height;
    case 0x00146e90u: return stage_floor_height_at;
    default: return NULL;
    }
}
