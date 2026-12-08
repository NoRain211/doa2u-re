/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled renderer transform and bounds math, 0x283d30-0x285240. Each
   replacement keeps the lifted function's guest RAM writes, register results
   and float rounding, so rollback peers and SyncTest see the same state. Two
   of them also reproduce the original's discarded stack frame: game code reads
   leftover stack bytes and a rollback comparison covers all of guest memory.

   The renderer keeps one current 4x4 transform in guest RAM (0x00ea6080,
   row-major, row 3 holding the translation) and transforms points as row
   vectors: p' = x*row0 + y*row1 + z*row2 + row3. The helpers here load, move
   and invert that matrix, and push and pop it on a downward stack of 4x4s
   whose top pointer sits just past it at 0x00ea60c0. */
#include "game_decomp_abi.h"

/* Guest 0x00ea5f70: the working copy matrix_stack_invert permutes in place. */
#define MATRIX_SCRATCH 0x00ea5f70u
/* Addresses the original leaves in EAX; two callers take the low byte of EAX
   from those calls, so keep the register result unchanged. */
#define MATRIX_TRANSLATION_ROW 0x00ea60b0u
#define MATRIX_ROW1 0x00ea6090u
#define MATRIX_ROW2 0x00ea60a0u
/* The identity matrix in writable .data that 0x283e50 copies from. */
#define MATRIX_IDENTITY 0x007afdc0u

/* The renderer's absolute value: negate unless the input is above zero, which
   is what the original's COMISS/SUBSS pair does. Keeping the shape matters for
   a negative zero and a NaN. */
static float render_abs(float value)
{
    return value > 0.0f ? value : 0.0f - value;
}

/* Loads the 4x4 at guest `address` into a host copy. */
static void load_matrix(uint32_t address, float matrix[16])
{
    memcpy(matrix, game_guest_memory(address, 16u * sizeof(float)),
        16u * sizeof(float));
}

/* Copies a 4x4 through a host copy, reading all of it before writing, as the
   original's four MOVAPS loads before four stores do. */
static void copy_matrix(uint32_t destination, uint32_t source)
{
    float matrix[16];

    load_matrix(source, matrix);
    memcpy(game_guest_memory(destination, sizeof matrix), matrix, sizeof matrix);
}

/* Guest 0x00283e50: loads the identity into the current transform. */
static void matrix_stack_load_identity(void)
{
    copy_matrix(RECOMP_GAME_MATRIX_CURRENT, MATRIX_IDENTITY);
    recomp_runtime.registers.ecx = MATRIX_TRANSLATION_ROW;
    recomp_runtime.registers.edx = MATRIX_ROW2;
    kernel_return_caller_cleanup(MATRIX_IDENTITY + 0x30u);
}

/* Guest 0x00283ed0: stores the current transform to the 4x4 at ECX. */
static void matrix_stack_store(void)
{
    copy_matrix(recomp_runtime.registers.ecx, RECOMP_GAME_MATRIX_CURRENT);
    recomp_runtime.registers.edx = RECOMP_GAME_MATRIX_CURRENT;
    kernel_return_caller_cleanup(MATRIX_TRANSLATION_ROW);
}

/* Guest 0x002840d0: pushes the current transform and, when ECX is not null,
   loads the 4x4 at ECX in its place. */
static void matrix_stack_push(void)
{
    const uint32_t source = recomp_runtime.registers.ecx;
    const uint32_t top = *recomp_memory_u32(GAME_GUEST_MATRIX_STACK_TOP) - 0x40u;

    *recomp_memory_u32(GAME_GUEST_MATRIX_STACK_TOP) = top;
    copy_matrix(top, RECOMP_GAME_MATRIX_CURRENT);
    if (source == 0u) {
        recomp_runtime.registers.edx = RECOMP_GAME_MATRIX_CURRENT;
        kernel_return_caller_cleanup(top);
        return;
    }
    copy_matrix(RECOMP_GAME_MATRIX_CURRENT, source);
    recomp_runtime.registers.ecx = MATRIX_ROW1;
    recomp_runtime.registers.edx = MATRIX_ROW2;
    kernel_return_caller_cleanup(MATRIX_TRANSLATION_ROW);
}

/* Guest 0x00284140(ECX = count): pops `count` entries, discarding all but the
   last, which becomes the current transform. A count below two (signed) pops
   one; the pointer arithmetic wraps like the original's. */
static void matrix_stack_pop(void)
{
    const int32_t skipped = (int32_t)(recomp_runtime.registers.ecx - 1u);
    uint32_t top = *recomp_memory_u32(GAME_GUEST_MATRIX_STACK_TOP);

    if (skipped > 0) top += (uint32_t)skipped << 6;
    *recomp_memory_u32(GAME_GUEST_MATRIX_STACK_TOP) = top + 0x40u;
    copy_matrix(RECOMP_GAME_MATRIX_CURRENT, top);
    recomp_runtime.registers.ecx = MATRIX_ROW1;
    recomp_runtime.registers.edx = MATRIX_ROW2;
    kernel_return_caller_cleanup(MATRIX_TRANSLATION_ROW);
}

/* Guest 0x00283fa0: sets the translation row from the 16 bytes at ECX. */
static void matrix_stack_set_translation(void)
{
    float row[4];

    memcpy(row, game_guest_memory(recomp_runtime.registers.ecx, sizeof row),
        sizeof row);
    memcpy(game_guest_memory(MATRIX_TRANSLATION_ROW, sizeof row), row, sizeof row);
    kernel_return_caller_cleanup(MATRIX_TRANSLATION_ROW);
}

/* Guest 0x00283fb0: copies the translation row to the 16 bytes at ECX. */
static void matrix_stack_get_translation(void)
{
    float row[4];

    memcpy(row, game_guest_memory(MATRIX_TRANSLATION_ROW, sizeof row), sizeof row);
    memcpy(game_guest_memory(recomp_runtime.registers.ecx, sizeof row), row,
        sizeof row);
    kernel_return_caller_cleanup(MATRIX_TRANSLATION_ROW);
}

/* Scales the first `rows` rows of the current transform, all four lanes, by
   the cdecl floats at ESP + 4. The original's PUSH EBP stays below ESP. */
static void scale_current_rows(unsigned rows)
{
    const uint32_t stack_pointer = recomp_runtime.registers.esp;
    float scale[3];
    float matrix[16];

    memcpy(scale, game_guest_memory(stack_pointer + 4u, rows * sizeof(float)),
        rows * sizeof(float));
    load_matrix(RECOMP_GAME_MATRIX_CURRENT, matrix);
    for (unsigned row = 0u; row < rows; ++row) {
        for (unsigned lane = 0u; lane < 4u; ++lane) {
            matrix[row * 4u + lane] = matrix[row * 4u + lane] * scale[row];
        }
    }
    memcpy(game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, rows * 16u), matrix,
        rows * 16u);
    *recomp_memory_u32(stack_pointer - 4u) = recomp_runtime.registers.ebp;
}

/* Guest 0x00283d30(sx, sy, sz): scales rows 0-2 in local space. ECX is left
   pointing at the sz argument. */
static void matrix_stack_scale_local(void)
{
    const uint32_t stack_pointer = recomp_runtime.registers.esp;

    scale_current_rows(3u);
    recomp_runtime.registers.ecx = stack_pointer + 0x0cu;
    recomp_runtime.registers.edx = MATRIX_ROW2;
    kernel_return_caller_cleanup(MATRIX_ROW1);
}

/* Guest 0x00283e00(sx, sy): scales rows 0 and 1. ECX is left pointing at the
   sy argument. */
static void matrix_stack_scale_local_2d(void)
{
    const uint32_t stack_pointer = recomp_runtime.registers.esp;

    scale_current_rows(2u);
    recomp_runtime.registers.ecx = stack_pointer + 0x08u;
    recomp_runtime.registers.edx = MATRIX_ROW1;
    kernel_return_caller_cleanup(RECOMP_GAME_MATRIX_CURRENT);
}

/* Guest 0x00285240(ECX = matrix): current = matrix * current, through the
   stdcall 4x4 multiply at 0x002bffba (output, left, right). That multiply
   reads both inputs before storing and sums each element left to right:
   (((a0*b0 + a1*b1) + a2*b2) + a3*b3). Its three arguments and return address
   stay below ESP. */
static void matrix_stack_premultiply(void)
{
    const uint32_t stack_pointer = recomp_runtime.registers.esp;
    const uint32_t left_address = recomp_runtime.registers.ecx;
    float left[16];
    float right[16];
    float product[16];

    *recomp_memory_u32(stack_pointer - 4u) = RECOMP_GAME_MATRIX_CURRENT;
    *recomp_memory_u32(stack_pointer - 8u) = left_address;
    *recomp_memory_u32(stack_pointer - 12u) = RECOMP_GAME_MATRIX_CURRENT;
    *recomp_memory_u32(stack_pointer - 16u) = 0x00285250u;
    load_matrix(left_address, left);
    load_matrix(RECOMP_GAME_MATRIX_CURRENT, right);
    for (unsigned row = 0u; row < 4u; ++row) {
        for (unsigned column = 0u; column < 4u; ++column) {
            float sum = left[row * 4u] * right[column];

            sum = sum + left[row * 4u + 1u] * right[4u + column];
            sum = sum + left[row * 4u + 2u] * right[8u + column];
            sum = sum + left[row * 4u + 3u] * right[12u + column];
            product[row * 4u + column] = sum;
        }
    }
    memcpy(game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, sizeof product), product,
        sizeof product);
    recomp_runtime.registers.ecx = RECOMP_GAME_MATRIX_CURRENT;
    kernel_return_caller_cleanup(RECOMP_GAME_MATRIX_CURRENT);
}

/* Transforms the direction at `direction_in` by rows 0-2 of the current
   transform into four lanes at `direction_out`, grouped as the original adds:
   row0*x + (row1*y + row2*z). The input is read before the store. */
static void transform_direction_current(uint32_t direction_in, uint32_t direction_out)
{
    float matrix[12];
    float direction[3];
    float result[4];

    memcpy(matrix, game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, sizeof matrix),
        sizeof matrix);
    memcpy(direction, game_guest_memory(direction_in, sizeof direction),
        sizeof direction);
    for (unsigned lane = 0u; lane < 4u; ++lane) {
        const float along_y_z =
            matrix[4u + lane] * direction[1] + matrix[8u + lane] * direction[2];

        result[lane] = matrix[lane] * direction[0] + along_y_z;
    }
    memcpy(game_guest_memory(direction_out, sizeof result), result, sizeof result);
}

/* Guest 0x00284320(ECX = direction): transforms a direction in place. */
static void matrix_stack_transform_direction_in_place(void)
{
    const uint32_t direction = recomp_runtime.registers.ecx;

    transform_direction_current(direction, direction);
    recomp_runtime.registers.edx = MATRIX_ROW1;
    kernel_return_caller_cleanup(RECOMP_GAME_MATRIX_CURRENT);
}

/* Guest 0x00284370(ECX = direction in, EDX = out). */
static void matrix_stack_transform_direction_to(void)
{
    transform_direction_current(recomp_runtime.registers.ecx,
        recomp_runtime.registers.edx);
    recomp_runtime.registers.ecx = RECOMP_GAME_MATRIX_CURRENT;
    kernel_return_caller_cleanup(MATRIX_ROW1);
}

/* Guest 0x002841f0(x, y, z, float *out): transforms a point passed by value.
   EDX is left pointing at the x argument and ECX at the output. */
static void matrix_stack_transform_point_args(void)
{
    const uint32_t stack_pointer = recomp_runtime.registers.esp;
    float point[3];
    float result[4];
    uint32_t out;

    memcpy(point, game_guest_memory(stack_pointer + 4u, sizeof point), sizeof point);
    out = *recomp_memory_u32(stack_pointer + 16u);
    game_pose_transform_point(point, result);
    memcpy(game_guest_memory(out, sizeof result), result, sizeof result);
    *recomp_memory_u32(stack_pointer - 4u) = recomp_runtime.registers.ebp;
    recomp_runtime.registers.ecx = out;
    recomp_runtime.registers.edx = stack_pointer + 4u;
    kernel_return_caller_cleanup(RECOMP_GAME_MATRIX_CURRENT);
}

/* Guest 0x00284570(ECX = rigid transform): loads its inverse, assuming an
   orthonormal basis: the transposed 3x3, then row 3 = -t * R^T with w = 1.
   Lane 3 of rows 0-2 is left as it was. ECX may be the current transform
   itself, so every cell is read and written in the original's order, through
   guest memory. Touches no general register. */
static void matrix_stack_load_rigid_inverse(void)
{
    const uint32_t source = recomp_runtime.registers.ecx;
    const uint8_t *const m = game_guest_memory(source, 16u * sizeof(float));
    uint8_t *const out =
        game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, 16u * sizeof(float));
    /* 0.0f - t rather than -t, as SUBSS from zero gives +0 for a zero. */
    const float t0 = 0.0f - game_guest_float_load(m, 12u);
    const float t2 = 0.0f - game_guest_float_load(m, 14u);
    const float t1 = 0.0f - game_guest_float_load(m, 13u);
    const float m4 = game_guest_float_load(m, 4u);
    const float m1 = game_guest_float_load(m, 1u);
    float m2;
    float m6;
    float d0;
    float d5;
    float d10;
    float sum;

    game_guest_float_store(out, 1u, m4);
    game_guest_float_store(out, 4u, m1);
    {
        const float m8 = game_guest_float_load(m, 8u);

        m2 = game_guest_float_load(m, 2u);
        game_guest_float_store(out, 2u, m8);
        game_guest_float_store(out, 8u, m2);
    }
    {
        const float m9 = game_guest_float_load(m, 9u);

        m6 = game_guest_float_load(m, 6u);
        game_guest_float_store(out, 6u, m9);
        game_guest_float_store(out, 9u, m6);
    }
    if (source != RECOMP_GAME_MATRIX_CURRENT) {
        d0 = game_guest_float_load(m, 0u);
        game_guest_float_store(out, 0u, d0);
        d5 = game_guest_float_load(m, 5u);
        game_guest_float_store(out, 5u, d5);
        d10 = game_guest_float_load(m, 10u);
        game_guest_float_store(out, 10u, d10);
    } else {
        d10 = game_guest_float_load(out, 10u);
        d5 = game_guest_float_load(out, 5u);
        d0 = game_guest_float_load(out, 0u);
    }

    sum = d0 * t0 + m2 * t2;
    sum = sum + game_guest_float_load(out, 4u) * t1;
    game_guest_float_store(out, 12u, sum);
    sum = d5 * t1 + game_guest_float_load(out, 1u) * t0;
    sum = sum + m6 * t2;
    game_guest_float_store(out, 13u, sum);
    {
        const float along_1 = game_guest_float_load(out, 6u) * t1;
        const float along_0 = game_guest_float_load(out, 2u) * t0;

        sum = d10 * t2 + along_1;
        sum = sum + along_0;
    }
    game_guest_float_store(out, 14u, sum);
    game_guest_float_store(out, 15u, 1.0f);
    kernel_return_caller_cleanup(recomp_runtime.registers.eax);
}

/* Guest 0x00283ea0: copies the 4x4 at ECX into the current transform. */
static void matrix_stack_load(void)
{
    float matrix[16];

    load_matrix(recomp_runtime.registers.ecx, matrix);
    memcpy(game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, sizeof matrix), matrix, sizeof matrix);
    kernel_return_caller_cleanup(MATRIX_TRANSLATION_ROW);
}

/* Guest 0x00283fc0(x, y, z) on the stack: moves the current transform by a
   local-space offset, translation row += x*row0 + y*row1 + z*row2. The
   original also keeps the offset it last broadcast and the running row sum in
   a 0x20-byte frame below a 16-byte-aligned stack pointer, and game code reads
   such leftover stack, so the same bytes are left behind here. `stack_pointer`
   is ESP at the routine's first instruction. EAX and ECX come back as the
   translation row and EDX as the row sum's slot. */
static void matrix_stack_translate_local_at(uint32_t stack_pointer)
{
    const uint32_t frame = ((stack_pointer - 4u) & 0xfffffff0u) - 0x20u;
    float offset[3];
    float moved[4];
    float matrix[16];

    memcpy(offset, game_guest_memory(stack_pointer + 4u, sizeof offset),
        sizeof offset);
    load_matrix(RECOMP_GAME_MATRIX_CURRENT, matrix);
    for (int lane = 0; lane < 4; ++lane) {
        float value = matrix[lane] * offset[0];

        value = value + matrix[4 + lane] * offset[1];
        moved[lane] = value + matrix[8 + lane] * offset[2];
        matrix[12 + lane] = matrix[12 + lane] + moved[lane];
    }
    memcpy(game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, sizeof matrix), matrix, sizeof matrix);

    /* Frame layout: the saved frame pointer sits just above the block, the
       broadcast offset at +0x0c and the row sum at +0x10. */
    {
        uint8_t *const slots = game_guest_memory(frame, 0x20u);

        *recomp_memory_u32(stack_pointer - 4u) = recomp_runtime.registers.ebp;
        game_guest_float_store(slots, 3u, offset[2]);
        for (int lane = 0; lane < 4; ++lane) {
            game_guest_float_store(slots, (size_t)(4 + lane), moved[lane]);
        }
    }
    recomp_runtime.registers.eax = MATRIX_TRANSLATION_ROW;
    recomp_runtime.registers.ecx = MATRIX_TRANSLATION_ROW;
    recomp_runtime.registers.edx = frame + 0x10u;
}

static void matrix_stack_translate_local(void)
{
    matrix_stack_translate_local_at(recomp_runtime.registers.esp);
    kernel_return_caller_cleanup(MATRIX_TRANSLATION_ROW);
}

/* Guest 0x00284070(ECX = float[3]): pushes z, y, x and calls 0x00283fc0, so
   those arguments and the return address stay below ESP too. */
static void matrix_stack_translate_local_vec3(void)
{
    const uint32_t stack_pointer = recomp_runtime.registers.esp;
    const uint32_t offset = recomp_runtime.registers.ecx;
    const uint32_t z = *recomp_memory_u32(offset + 8u);
    const uint32_t y = *recomp_memory_u32(offset + 4u);

    uint32_t x;

    *recomp_memory_u32(stack_pointer - 4u) = z;
    x = *recomp_memory_u32(offset);
    *recomp_memory_u32(stack_pointer - 8u) = y;
    *recomp_memory_u32(stack_pointer - 12u) = x;
    *recomp_memory_u32(stack_pointer - 16u) = 0x00284080u;
    matrix_stack_translate_local_at(stack_pointer - 16u);
    kernel_return_caller_cleanup(MATRIX_TRANSLATION_ROW);
}

/* Transforms the xyz point read from `point_in` by the 4x4 at `matrix_address`
   and writes all four lanes to `point_out`, in the original's grouping:
   ((row0*x + row1*y) + (row2*z + row3)). Every input is read before the
   result is stored, so the point may be transformed in place. */
static void transform_point(
    uint32_t matrix_address,
    uint32_t point_in,
    uint32_t point_out)
{
    float matrix[16];
    float point[3];
    float result[4];

    load_matrix(matrix_address, matrix);
    memcpy(point, game_guest_memory(point_in, sizeof point), sizeof point);
    game_transform_point_m4(matrix, point, result);
    memcpy(game_guest_memory(point_out, sizeof result), result, sizeof result);
}

/* Guest 0x002842c0(ECX = point in, EDX = point out): transforms a point by the
   current transform. */
static void matrix_stack_transform_point(void)
{
    transform_point(RECOMP_GAME_MATRIX_CURRENT, recomp_runtime.registers.ecx,
        recomp_runtime.registers.edx);
    kernel_return_caller_cleanup(MATRIX_ROW1);
}

/* Guest 0x00284260(ECX = point): the same transform in place. */
static void matrix_stack_transform_point_in_place(void)
{
    const uint32_t point = recomp_runtime.registers.ecx;

    transform_point(RECOMP_GAME_MATRIX_CURRENT, point, point);
    kernel_return_caller_cleanup(MATRIX_ROW1);
}

/* Guest 0x00284480(ECX = matrix, EDX = point): transforms the point by an
   explicit transform rather than the current one. The original touches no
   general register but the stack, so EAX keeps its incoming value. */
static void matrix_transform_point(void)
{
    const uint32_t result = recomp_runtime.registers.eax;

    transform_point(recomp_runtime.registers.ecx, recomp_runtime.registers.edx,
        recomp_runtime.registers.edx);
    kernel_return_caller_cleanup(result);
}

/* Guest 0x00284520(ECX = matrix, EDX = direction, stack = out): transforms a
   direction by an explicit transform, without the translation row, so it
   rotates and scales instead of moving the point. The original leaves the
   output pointer in EAX. */
static void matrix_transform_direction(void)
{
    const uint32_t direction_in = recomp_runtime.registers.edx;
    float matrix[12];
    float direction[3];
    float result[4];
    uint32_t direction_out;

    memcpy(matrix, game_guest_memory(recomp_runtime.registers.ecx, sizeof matrix),
        sizeof matrix);
    memcpy(direction, game_guest_memory(direction_in, sizeof direction),
        sizeof direction);
    game_transform_direction_m4(matrix, direction, result);
    memcpy(&direction_out,
        game_guest_memory(recomp_runtime.registers.esp + 4u, sizeof direction_out),
        sizeof direction_out);
    memcpy(game_guest_memory(direction_out, sizeof result), result, sizeof result);
    kernel_return(1u, direction_out);
}

/* Guest 0x002847f0 keeps its locals in a frame carved out below a 16-byte
   aligned stack pointer: a 0x54-byte block with the three callee-saved
   registers pushed under it, which is 0x60 bytes in all. The values stay in
   guest RAM after the call returns and some game code reads such leftover
   stack, so a replacement has to leave the same image even though it computes
   in host locals. Offsets are from the block base (the post-push stack
   pointer); the words the path never reaches are simply not written. */
enum {
    kInvertFrameEdi = 0x00 / 4,           /* pushed EDI */
    kInvertFrameEsi = 0x04 / 4,           /* pushed ESI */
    kInvertFrameEbx = 0x08 / 4,           /* pushed EBX */
    kInvertFrameRowsLeft = 0x18 / 4,      /* pivots the elimination has left */
    kInvertFrameOutputBack = 0x1c / 4,    /* inverse output row, from the end */
    kInvertFrameWriteCursor = 0x20 / 4,   /* out row / candidate index */
    kInvertFrameLastColumn = 0x24 / 4,    /* permutation entry of the last pass */
    kInvertFrameColumn = 0x28 / 4,        /* pass counter */
    kInvertFramePivot = 0x2c / 4,         /* pivot column */
    kInvertFrameRowOffset = 0x30 / 4,     /* byte offset of the output column */
    kInvertFrameSpan = 0x34 / 4,          /* columns left in the pass */
    kInvertFrameRows = 0x38 / 4,          /* output rows left */
    kInvertFrameFramePointer = 0x3c / 4,  /* the block base itself */
    kInvertFramePermutation = 0x40 / 4,   /* int[4], column order */
    kInvertFrameScale = 0x50 / 4,         /* float[4], 1 / largest |column| */
    kInvertFrameWords = 0x60 / 4
};

/* How far the original's passes got, which decides what its frame holds. */
typedef enum InvertPath {
    INVERT_PATH_COLUMNS, /* stopped in the column scan: only perm/scale so far */
    INVERT_PATH_PIVOT,   /* stopped on a zero pivot inside the elimination */
    INVERT_PATH_DONE     /* every pass ran and the inverse is complete */
} InvertPath;

/* Writes the frame image the original leaves for the path just taken.
   `columns` counts the scanned columns, `step` is the elimination pass that
   stopped, `pivot_column` its selected column. */
static void write_invert_frame(
    uint32_t stack_pointer,
    InvertPath path,
    const int *perm,
    const float *scale,
    int columns,
    int step,
    uint32_t pivot_column)
{
    const uint32_t base = ((stack_pointer - 4u) & 0xfffffff0u) -
        kInvertFrameWords * 4u;
    uint8_t *const block = game_guest_memory(base, kInvertFrameWords * 4u);
    uint32_t *const words = (uint32_t *)block;

    words[kInvertFrameEdi] = recomp_runtime.registers.edi;
    words[kInvertFrameEsi] = recomp_runtime.registers.esi;
    words[kInvertFrameEbx] = recomp_runtime.registers.ebx;
    /* The original pushes the frame pointer just above this block and pops it
       back unchanged: 1 / largest|column 3| ends four bytes below the block
       top, so the saved pointer is never overwritten. */
    *recomp_memory_u32(stack_pointer - 4u) = recomp_runtime.registers.ebp;

    for (int column = 0; column < columns; ++column) {
        words[kInvertFramePermutation + column] = (uint32_t)perm[column];
        game_guest_float_store(block, (size_t)(kInvertFrameScale + column),
            scale[column]);
    }
    if (path == INVERT_PATH_COLUMNS) return;

    if (path == INVERT_PATH_PIVOT) {
        /* The pivot column is written before the pivot test and the pass
           counter only after it passes, so on the very first pass those two
           cells still hold the incoming bytes and stay untouched. */
        words[kInvertFrameRowsLeft] = (uint32_t)(4 - step);
        words[kInvertFramePivot] = pivot_column;
        if (step > 0) {
            words[kInvertFrameColumn] = (uint32_t)step;
            words[kInvertFrameWriteCursor] = 4u;
        }
        return;
    }

    /* The build pass walked the output rows to the end, so the cursor sits one
       past the last row and every countdown has run out. */
    words[kInvertFrameRowsLeft] = RECOMP_GAME_MATRIX_CURRENT + 0x40u;
    words[kInvertFrameOutputBack] = 0u - (RECOMP_GAME_MATRIX_CURRENT + 0x40u);
    words[kInvertFrameWriteCursor] = RECOMP_GAME_MATRIX_CURRENT + 0x40u;
    words[kInvertFrameLastColumn] = (uint32_t)perm[0];
    words[kInvertFrameColumn] = 4u;
    words[kInvertFramePivot] = 4u;
    words[kInvertFrameRowOffset] = (uint32_t)-4;
    words[kInvertFrameSpan] = 0u;
    words[kInvertFrameRows] = 0u;
    words[kInvertFrameFramePointer] = base + kInvertFrameFramePointer * 4u;
}

/* Guest 0x002847f0: inverts the 4x4 at ECX into the current transform, working
   on the copy at 0x00ea5f70. The original runs Gauss-Jordan over the
   transposed matrix: a first pass records the permutation and the reciprocal
   of each column's largest absolute element, the pivoting pass then swaps the
   largest scaled pivot into place and eliminates that column below it, and the
   last pass turns the permuted, triangular matrix back into the inverse rows.
   A column of zeros, or a zero pivot, abandons the inversion after the writes
   made so far, which is why the partial identity below is written where it is.
   Reads ECX only and leaves no result. */
static void matrix_stack_invert(void)
{
    const uint32_t stack_pointer = recomp_runtime.registers.esp;
    float work[16];
    int perm[4];
    float scale[4];
    uint8_t *current;
    int columns = 0;
    int step = 0;
    uint32_t pivot_column = 0;
    bool inverted = true;

    load_matrix(recomp_runtime.registers.ecx, work);
    memcpy(game_guest_memory(MATRIX_SCRATCH, sizeof work), work, sizeof work);

    for (int column = 0; column < 4; ++column) {
        float largest = 0.0f;

        for (int row = 0; row < 4; ++row) {
            const float magnitude = render_abs(work[row * 4 + column]);

            if (magnitude > largest) largest = magnitude;
        }
        if (largest == 0.0f) { /* singular: the copy is all the original writes */
            write_invert_frame(stack_pointer, INVERT_PATH_COLUMNS, perm, scale,
                columns, 0, 0u);
            kernel_return_caller_cleanup(0u);
            return;
        }
        perm[column] = column;
        scale[column] = 1.0f / largest;
        columns = column + 1;
    }

    /* The cells of the output's identity the inverse pass never revisits: the
       original stores exactly these before it starts eliminating. */
    current = game_guest_memory(RECOMP_GAME_MATRIX_CURRENT, 16u * sizeof(float));
    game_guest_float_store(current, 3u, 0.0f);
    game_guest_float_store(current, 7u, 0.0f);
    game_guest_float_store(current, 11u, 0.0f);
    game_guest_float_store(current, 12u, 0.0f);
    game_guest_float_store(current, 13u, 0.0f);
    game_guest_float_store(current, 14u, 0.0f);
    game_guest_float_store(current, 15u, 1.0f);

    for (step = 0; step < 4; ++step) {
        float best_value = -1.0f;
        int best = 0;

        for (int candidate = step; candidate < 4; ++candidate) {
            const int column = perm[candidate];
            const float value =
                scale[column] * render_abs(work[step * 4 + column]);

            if (value > best_value) {
                best_value = value;
                best = candidate;
            }
        }
        pivot_column = (uint32_t)perm[best];
        const float pivot = work[step * 4 + (int)pivot_column];

        if (best != step) {
            perm[best] = perm[step];
            perm[step] = (int)pivot_column;
        }
        if (pivot == 0.0f) { /* singular: keep what the elimination reached */
            inverted = false;
            break;
        }
        if (step + 1 >= 4) break; /* last pivot: nothing left to eliminate */

        const float reciprocal = 1.0f / pivot;

        /* Scale the pivot row's remaining entries into the eliminated column. */
        for (int candidate = step + 1; candidate < 4; ++candidate) {
            const int column = perm[candidate];
            const float factor = reciprocal * work[step * 4 + column];

            work[step * 4 + column] = factor;
            for (int row = step + 1; row < 4; ++row) {
                const float scaled = work[row * 4 + (int)pivot_column] * factor;

                work[row * 4 + column] = work[row * 4 + column] - scaled;
            }
        }
    }

    if (inverted) {
        for (int row = 0; row < 4; ++row) {
            /* Forward substitution over the permuted columns. */
            for (int column = 0; column < 4; ++column) {
                const int source = perm[column];
                float value = source == row ? 1.0f : 0.0f;

                for (int i = 0; i < column; ++i) {
                    const float product =
                        game_guest_float_load(current, (size_t)(row * 4 + i)) *
                        work[i * 4 + source];

                    value = value - product;
                }
                game_guest_float_store(current, (size_t)(row * 4 + column),
                    value);
            }
            /* Back substitution for the columns the elimination transformed. */
            for (int column = 3; column >= 0; --column) {
                const int source = perm[column];
                float value =
                    game_guest_float_load(current, (size_t)(row * 4 + column));

                for (int i = column + 1; i < 4; ++i) {
                    const float product =
                        game_guest_float_load(current, (size_t)(row * 4 + i)) *
                        work[i * 4 + source];

                    value = value - product;
                }
                game_guest_float_store(current, (size_t)(row * 4 + column),
                    value / work[column * 4 + source]);
            }
        }
    }

    /* The eliminated matrix stays in memory; only the host copy is new. */
    memcpy(game_guest_memory(MATRIX_SCRATCH, sizeof work), work, sizeof work);
    write_invert_frame(stack_pointer,
        inverted ? INVERT_PATH_DONE : INVERT_PATH_PIVOT, perm, scale, columns,
        step, pivot_column);
    kernel_return_caller_cleanup(0u);
}

/* Guest 0x00284e10: inverts the 4x4 at ECX into the current transform. When
   any cell of rows 0-2 is non-zero (or NaN, by CMPNEQPS) it calls the
   Gauss-Jordan inverse 0x2847f0 with ECX unchanged; only an all-zero upper
   3x4 reaches the inline Cramer's-rule inverse of Intel's AP-928, which the
   guest kept as written.
   Both paths carve a 0xe0-byte frame below the 16-byte-aligned frame pointer
   and leave it behind, so the lanes below are kept exactly as the original
   computes and stores them. */
typedef struct Lanes {
    float f[4];
} Lanes;

/* x86 SSE NaN propagation: first NaN operand quieted, else 0xffc00000. */
static float sse_canon_nan(float a, float b, float r)
{
    uint32_t bits;
    if (!isnan(r)) return r;
    if (isnan(a)) { memcpy(&bits, &a, 4u); bits |= 0x00400000u; memcpy(&r, &bits, 4u); return r; }
    if (isnan(b)) { memcpy(&bits, &b, 4u); bits |= 0x00400000u; memcpy(&r, &bits, 4u); return r; }
    bits = 0xffc00000u; memcpy(&r, &bits, 4u); return r;
}

static Lanes lanes_mul(Lanes a, Lanes b)
{
    for (unsigned i = 0u; i < 4u; ++i) a.f[i] = sse_canon_nan(a.f[i], b.f[i], a.f[i] * b.f[i]);
    return a;
}

static Lanes lanes_add(Lanes a, Lanes b)
{
    for (unsigned i = 0u; i < 4u; ++i) a.f[i] = sse_canon_nan(a.f[i], b.f[i], a.f[i] + b.f[i]);
    return a;
}

static Lanes lanes_sub(Lanes a, Lanes b)
{
    for (unsigned i = 0u; i < 4u; ++i) a.f[i] = sse_canon_nan(a.f[i], b.f[i], a.f[i] - b.f[i]);
    return a;
}

/* SHUFPS a, b, imm: two lanes of a, then two lanes of b. */
static Lanes lanes_shuffle(Lanes a, Lanes b, unsigned imm)
{
    Lanes out;

    out.f[0] = a.f[imm & 3u];
    out.f[1] = a.f[(imm >> 2) & 3u];
    out.f[2] = b.f[(imm >> 4) & 3u];
    out.f[3] = b.f[(imm >> 6) & 3u];
    return out;
}

/* MOVLPS low; MOVHPS high: two guest float pairs. */
static Lanes lanes_load_pairs(uint32_t low, uint32_t high)
{
    Lanes out;

    memcpy(&out.f[0], game_guest_memory(low, 8u), 8u);
    memcpy(&out.f[2], game_guest_memory(high, 8u), 8u);
    return out;
}

static void lanes_store(uint32_t address, Lanes value)
{
    game_guest_write_vec4(address, value.f);
}

/* The frame's 16-byte slots, by offset / 16. */
enum {
    kInvSlot00 = 0, kInvSlot20 = 2, kInvSlot30, kInvSlot40, kInvSlot50,
    kInvSlot60, kInvSlot70, kInvSlot80, kInvSlot90, kInvSlotA0, kInvSlotB0,
    kInvSlotC0, kInvSlotD0, kInvSlots
};

static void matrix_invert_sse(void)
{
    const uint32_t entry = recomp_runtime.registers.esp;
    const uint32_t frame_pointer = entry - 4u;
    const uint32_t base = (frame_pointer & 0xfffffff0u) - 0xe0u;
    const uint32_t source = recomp_runtime.registers.ecx;
    Lanes slot[kInvSlots];
    Lanes x0, x1, x2, x3, x4, x5, x6, x7;
    float rows[12];
    uint32_t mask[4];

    game_guest_write_u32(frame_pointer, recomp_runtime.registers.ebp);
    game_guest_write_u32(base + 0x1cu, source);
    memcpy(rows, game_guest_memory(source, sizeof rows), sizeof rows);
    for (unsigned lane = 0u; lane < 4u; ++lane) {
        mask[lane] = (0.0f != rows[lane] || 0.0f != rows[4u + lane] ||
            0.0f != rows[8u + lane]) ? 0xffffffffu : 0u;
    }
    memcpy(game_guest_memory(base, sizeof mask), mask, sizeof mask);
    for (unsigned lane = 0u; lane < 4u; ++lane) {
        recomp_runtime.registers.eax = mask[lane];
        if (recomp_runtime.registers.eax == 0u) continue;
        /* CALL 0x2847f0; MOV ESP,EBP; POP EBP; RET */
        recomp_runtime.registers.ebp = frame_pointer;
        recomp_runtime.registers.esp = base;
        game_call_pushed(0x00285175u, GAME_FN_MATRIX_STACK_INVERT);
        recomp_runtime.registers.ebp = game_guest_read_u32(frame_pointer);
        recomp_runtime.registers.esp = entry + 4u;
        return;
    }

    /* Transpose into row0 = x0, row1 = x1, row2 = x3, row3 = x2. */
    x2 = lanes_load_pairs(source + 0x00u, source + 0x10u);
    x1 = lanes_load_pairs(source + 0x20u, source + 0x30u);
    x0 = lanes_shuffle(x2, x1, 0x88u);
    x1 = lanes_shuffle(x1, x2, 0xddu);
    x4 = lanes_load_pairs(source + 0x08u, source + 0x18u);
    x2 = lanes_load_pairs(source + 0x28u, source + 0x38u);
    x3 = lanes_shuffle(x4, x2, 0x88u);
    x2 = lanes_shuffle(x2, x4, 0xddu);

    /* Cofactors. */
    x4 = lanes_mul(x3, x2);
    x4 = lanes_shuffle(x4, x4, 0xb1u);
    x5 = lanes_mul(x1, x4);
    slot[kInvSlot00] = x5;
    x6 = lanes_mul(x0, x4);
    x4 = lanes_shuffle(x4, x4, 0x4eu);
    x5 = lanes_sub(lanes_mul(x1, x4), slot[kInvSlot00]);
    x7 = lanes_mul(x0, x4);
    slot[kInvSlotD0] = lanes_sub(x7, x6);

    x4 = lanes_mul(x1, x3);
    x4 = lanes_shuffle(x4, x4, 0xb1u);
    slot[kInvSlot50] = lanes_mul(x0, x4);
    x6 = lanes_mul(x2, x4);
    x4 = lanes_shuffle(x4, x4, 0x4eu);
    slot[kInvSlot40] = lanes_mul(x2, x4);
    x7 = lanes_mul(x0, x4);
    slot[kInvSlot50] = lanes_sub(x7, slot[kInvSlot50]);

    x4 = lanes_shuffle(x1, x1, 0x4eu);
    x4 = lanes_mul(x4, x2);
    x4 = lanes_shuffle(x4, x4, 0xb1u);
    x3 = lanes_shuffle(x3, x3, 0x4eu);
    slot[kInvSlot30] = lanes_mul(x3, x4);
    slot[kInvSlot70] = lanes_mul(x0, x4);
    x7 = lanes_shuffle(x4, x4, 0x4eu);
    slot[kInvSlot20] = x7;
    x7 = lanes_mul(x3, x7);
    x4 = slot[kInvSlot30];
    x6 = lanes_add(x6, x5);
    x6 = lanes_sub(x6, slot[kInvSlot40]);
    x4 = lanes_add(x4, x6);
    x4 = lanes_sub(x4, x7);
    slot[kInvSlot00] = x4;
    x4 = lanes_mul(x0, slot[kInvSlot20]);
    slot[kInvSlot70] = lanes_sub(x4, slot[kInvSlot70]);

    x4 = lanes_mul(x0, x1);
    x6 = x3;
    x4 = lanes_shuffle(x4, x4, 0xb1u);
    x5 = lanes_mul(x2, x4);
    x6 = lanes_mul(x6, x4);
    x4 = lanes_shuffle(x4, x4, 0x4eu);
    slot[kInvSlotA0] = lanes_mul(x2, x4);
    slot[kInvSlotB0] = lanes_mul(x3, x4);

    x4 = lanes_mul(x0, x2);
    x4 = lanes_shuffle(x4, x4, 0xb1u);
    slot[kInvSlot30] = lanes_mul(x3, x4);
    slot[kInvSlotC0] = lanes_mul(x1, x4);
    x4 = lanes_shuffle(x4, x4, 0x4eu);
    slot[kInvSlot40] = lanes_mul(x3, x4);
    x7 = lanes_mul(x1, x4);

    x4 = lanes_mul(x0, x3);
    x3 = lanes_shuffle(x4, x4, 0xb1u);
    x4 = lanes_mul(x2, x3);
    slot[kInvSlot90] = x7;
    x7 = lanes_mul(x1, x3);
    x3 = lanes_shuffle(x3, x3, 0x4eu);
    x2 = lanes_mul(x2, x3);
    slot[kInvSlot80] = x2;
    x1 = lanes_mul(x1, x3);
    slot[kInvSlot60] = x7;

    /* Determinant and its reciprocal: RCPSS plus one Newton step, scalar. */
    x7 = slot[kInvSlot00];
    x0 = lanes_mul(x0, x7);
    x2 = lanes_shuffle(x0, x0, 0x4eu);
    x3 = lanes_add(x2, x0);
    x0 = lanes_shuffle(x3, x3, 0xb1u);
    x0.f[0] = sse_canon_nan(x0.f[0], x3.f[0], x0.f[0] + x3.f[0]);
    slot[kInvSlot20] = x0;
    x2.f[0] = recomp_rcpss(x0.f[0]);
    slot[kInvSlot20].f[0] = x2.f[0];
    x3 = slot[kInvSlot20];
    x2 = x3;
    x2.f[0] = sse_canon_nan(x3.f[0], x3.f[0], x3.f[0] * x3.f[0]);
    x0.f[0] = sse_canon_nan(x0.f[0], x2.f[0], x0.f[0] * x2.f[0]);
    x2 = x0;
    x0 = x3;
    x0.f[0] = sse_canon_nan(x3.f[0], x3.f[0], x3.f[0] + x3.f[0]);
    x0.f[0] = sse_canon_nan(x0.f[0], x2.f[0], x0.f[0] - x2.f[0]);
    x2 = slot[kInvSlotD0];
    x0 = lanes_shuffle(x0, x0, 0x00u);

    lanes_store(RECOMP_GAME_MATRIX_CURRENT + 0x00u, lanes_mul(x0, x7));

    x3 = lanes_shuffle(x2, x2, 0x4eu);
    x3 = lanes_sub(x3, slot[kInvSlot30]);
    x2 = x3;
    x3 = lanes_add(slot[kInvSlot40], x2);
    x4 = lanes_add(x4, x3);
    x4 = lanes_sub(x4, slot[kInvSlot80]);
    lanes_store(RECOMP_GAME_MATRIX_CURRENT + 0x10u, lanes_mul(x0, x4));

    x2 = slot[kInvSlot70];
    x3 = lanes_shuffle(x2, x2, 0x4eu);
    x5 = lanes_add(x5, x3);
    x2 = lanes_sub(slot[kInvSlotA0], x5);
    x3 = x2;
    x2 = lanes_add(slot[kInvSlotC0], x3);
    x3 = lanes_sub(x2, slot[kInvSlot90]);
    lanes_store(RECOMP_GAME_MATRIX_CURRENT + 0x20u, lanes_mul(x0, x3));

    x2 = slot[kInvSlot50];
    x3 = lanes_shuffle(x2, x2, 0x4eu);
    x6 = lanes_sub(x6, x3);
    x6 = lanes_sub(x6, slot[kInvSlotB0]);
    x6 = lanes_sub(x6, slot[kInvSlot60]);
    x1 = lanes_add(x1, x6);
    lanes_store(RECOMP_GAME_MATRIX_CURRENT + 0x30u, lanes_mul(x0, x1));

    /* The frame image: every slot but 0x10, where only ECX at 0x1c lands. */
    for (unsigned i = 0u; i < kInvSlots; ++i) {
        if (i == 1u) continue;
        lanes_store(base + 16u * i, slot[i]);
    }
    recomp_runtime.registers.eax = RECOMP_GAME_MATRIX_CURRENT + 0x30u;
    recomp_runtime.registers.ecx = RECOMP_GAME_MATRIX_CURRENT + 0x38u;
    recomp_runtime.registers.edx = RECOMP_GAME_MATRIX_CURRENT + 0x28u;
    recomp_runtime.registers.ebp = game_guest_read_u32(frame_pointer);
    recomp_runtime.registers.esp = entry + 4u;
}

RecompFunction recomp_render_xform_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x002847f0u: return matrix_stack_invert;
    case 0x00284e10u: return matrix_invert_sse;
    case 0x002842c0u: return matrix_stack_transform_point;
    case 0x00284480u: return matrix_transform_point;
    case 0x00283ea0u: return matrix_stack_load;
    case 0x00283fc0u: return matrix_stack_translate_local;
    case 0x00284520u: return matrix_transform_direction;
    case 0x00284260u: return matrix_stack_transform_point_in_place;
    case 0x00283d30u: return matrix_stack_scale_local;
    case 0x00283e00u: return matrix_stack_scale_local_2d;
    case 0x00283e50u: return matrix_stack_load_identity;
    case 0x00283ed0u: return matrix_stack_store;
    case 0x00283fa0u: return matrix_stack_set_translation;
    case 0x00283fb0u: return matrix_stack_get_translation;
    case 0x00284070u: return matrix_stack_translate_local_vec3;
    case 0x002840d0u: return matrix_stack_push;
    case 0x00284140u: return matrix_stack_pop;
    case 0x002841f0u: return matrix_stack_transform_point_args;
    case 0x00284320u: return matrix_stack_transform_direction_in_place;
    case 0x00284370u: return matrix_stack_transform_direction_to;
    case 0x00284570u: return matrix_stack_load_rigid_inverse;
    case 0x00285240u: return matrix_stack_premultiply;
    default: return NULL;
    }
}
