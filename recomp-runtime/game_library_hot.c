/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hand-decompiled hot library routines at 0x30bf90, 0x30c280, 0x2bffba and
   0x3354e0. Each replacement keeps the lifted function's guest RAM writes,
   register results and float rounding, so rollback peers and SyncTest see the
   same state. The dispatcher at 0x30c280 is bound too because its tail jumps
   go straight to the lifted bodies, so binding the decoder alone never ran. */
#include "game_decomp.h"
#include "kernel_abi.h"

#include <limits.h>
#include <math.h>
#include <string.h>

static inline uint8_t *fast_mem(uint32_t address, size_t width)
{
    uint8_t *ram = recomp_memory_ram(address, width);
    return ram != NULL ? ram : recomp_memory(address, width);
}

static inline double ftol2_x87_round(double value)
{
    const double magnitude = fabs(value);
    int exponent;

    if ((recomp_runtime.fpu_control_word & 0x300u) != 0u) return value;
    if ((magnitude <= 3.4028234663852886e38 && magnitude >= 1.1754943508222875e-38) ||
        magnitude == 0.0 || value != value || magnitude == INFINITY) {
        return (double)(float)value;
    }
    value = frexp(value, &exponent);
    return ldexp((double)(float)value, exponent);
}

static inline int64_t ftol2_fist64(double value, uint16_t control)
{
    double rounded;
    const double limit = 9223372036854775808.0; /* 2^63 */

    if (!isfinite(value)) return INT64_MIN;
    switch ((control >> 10) & 3u) {
    case 1u: rounded = floor(value); break;
    case 2u: rounded = ceil(value); break;
    case 3u: rounded = trunc(value); break;
    default: {
        const double low = floor(value);
        const double fraction = value - low;

        rounded = low;
        if (fraction > 0.5 || (fraction == 0.5 && fmod(low, 2.0) != 0.0)) {
            rounded = low + 1.0;
        }
        break;
    }
    }
    if (!isfinite(rounded) || rounded < -limit || rounded >= limit) {
        return INT64_MIN;
    }
    return (int64_t)rounded;
}

/* 0x0030bc30, the mono-downmix decoder, stays lifted: the dispatcher below
   tail jumps into its body, so calling it directly has the same effect. */
extern void sub_0030BC30(void);

/* Guest table 0x00494420: the signed value of a 4-bit ADPCM nibble. */
static const int32_t adpcm_nibble[16] = {
    0, 1, 2, 3, 4, 5, 6, 7, -8, -7, -6, -5, -4, -3, -2, -1
};

/* Every ADX prediction saturates to a signed 16-bit sample. */
static int32_t adpcm_saturate(int32_t value)
{
    if (value > 0x7fff) return 0x7fff;
    if (value < -0x8000) return -0x8000;
    return value;
}

static uint16_t byte_swap(uint16_t value)
{
    return (uint16_t)((value >> 8) | (value << 8));
}

/* CRI ADX (Sofdec) sound decoder, 0x0030bf90. Its arguments, all on the
   stack, are: the frame data, the frame count (halved here), the left and
   right output buffers, their two 2-sample histories, the two predictor
   coefficients, a rolling decryption key and that key's linear feedback
   terms. One frame is 0x24 bytes: for each channel a 2-byte big endian
   header whose low 13 bits, after undoing the key, give the block scale, then
   16 bytes of nibble-packed samples. Each nibble is scaled and added to a
   two-tap prediction from the channel's two previous samples.
   The lifted body returns the frame-count argument (its epilogue reloads it
   after popping EDI), or twice the number of frames decoded when a header is
   the end marker, and its caller stores that word at object+0x10, so the
   return value is reproduced as it stands. */
static void adx_decode_stereo_frames(void)
{
    const uint32_t frames_address = kernel_arg(1);
    const uint32_t frame_count_argument = kernel_arg(2);
    const int32_t frame_count = (int32_t)frame_count_argument / 2;
    const uint32_t left_output_address = kernel_arg(3);
    const uint32_t left_history_address = kernel_arg(4);
    const uint32_t right_output_address = kernel_arg(5);
    const uint32_t right_history_address = kernel_arg(6);
    const int32_t coefficient1 = (int16_t)kernel_arg(7);
    const int32_t coefficient2 = (int16_t)kernel_arg(8);
    const uint32_t key_address = kernel_arg(9);
    const uint32_t key_multiplier = kernel_arg(10);
    const uint32_t key_increment = kernel_arg(11);

    int16_t *const left_history = (int16_t *)recomp_memory(left_history_address, 4u);
    int16_t *const right_history = (int16_t *)recomp_memory(right_history_address, 4u);
    uint16_t *const key = (uint16_t *)recomp_memory(key_address, 2u);
    /* history[0] is the newest sample, history[1] the one before it. */
    int32_t left_newest = left_history[0];
    int32_t left_older = left_history[1];
    int32_t right_newest = right_history[0];
    int32_t right_older = right_history[1];

    int32_t decoded_frames = 0;
    for (; decoded_frames < frame_count; ++decoded_frames) {
        const uint8_t *const frame = recomp_memory(
            frames_address + 0x24u * (uint32_t)decoded_frames, 0x24u);
        int16_t *const left_output = (int16_t *)recomp_memory(
            left_output_address + 0x40u * (uint32_t)decoded_frames, 0x40u);
        int16_t *const right_output = (int16_t *)recomp_memory(
            right_output_address + 0x40u * (uint32_t)decoded_frames, 0x40u);
        const uint16_t left_header = (uint16_t)(frame[0] | frame[1] << 8);

        if ((left_header & 0x80u) != 0u) {
            kernel_return_caller_cleanup((uint32_t)(2 * decoded_frames));
            return;
        }
        uint32_t rolling_key = *key;
        const int32_t left_scale =
            (int32_t)(((rolling_key ^ byte_swap(left_header)) & 0x1fffu) + 1u);
        rolling_key = (rolling_key * key_multiplier + key_increment) & 0x7fffu;
        *key = (uint16_t)rolling_key;

        const uint16_t right_header = (uint16_t)(frame[0x12] | frame[0x13] << 8);
        if ((right_header & 0x80u) != 0u) {
            kernel_return_caller_cleanup((uint32_t)(2 * decoded_frames));
            return;
        }
        const int32_t right_scale =
            (int32_t)(((rolling_key ^ byte_swap(right_header)) & 0x1fffu) + 1u);
        rolling_key = (rolling_key * key_multiplier + key_increment) & 0x7fffu;
        *key = (uint16_t)rolling_key;

        for (unsigned i = 0; i < 16u; ++i) {
            const int32_t left_byte = (int8_t)frame[2u + i];
            const int32_t right_byte = (int8_t)frame[0x14u + i];
            /* High nibble first: predict from the two previous samples. */
            const int32_t left_first = adpcm_saturate(
                ((coefficient1 * left_newest + coefficient2 * left_older) >> 12) +
                (left_byte >> 4) * left_scale);
            const int32_t right_first = adpcm_saturate(
                ((coefficient1 * right_newest + coefficient2 * right_older) >> 12) +
                (right_byte >> 4) * right_scale);
            left_output[2u * i] = (int16_t)left_first;
            right_output[2u * i] = (int16_t)right_first;
            /* Low nibble: predict from that sample and the previous one. */
            const int32_t left_second = adpcm_saturate(
                ((coefficient1 * left_first + coefficient2 * left_newest) >> 12) +
                adpcm_nibble[left_byte & 0xf] * left_scale);
            const int32_t right_second = adpcm_saturate(
                ((coefficient1 * right_first + coefficient2 * right_newest) >> 12) +
                adpcm_nibble[right_byte & 0xf] * right_scale);
            left_output[2u * i + 1u] = (int16_t)left_second;
            right_output[2u * i + 1u] = (int16_t)right_second;
            left_older = left_first;
            left_newest = left_second;
            right_older = right_first;
            right_newest = right_second;
        }
    }

    left_history[0] = (int16_t)left_newest;
    left_history[1] = (int16_t)left_older;
    right_history[1] = (int16_t)right_older;
    right_history[0] = (int16_t)right_newest;
    kernel_return_caller_cleanup(frame_count_argument);
}

/* ADX frame decode dispatch, 0x0030c280: one 32-bit load of the mono-downmix
   flag and a conditional tail jump. A tail jump keeps the caller's return
   address and arguments, so calling a decoder body directly is equivalent -
   it reads the same stack arguments and pops that return address itself, and
   the dispatcher then returns without touching the stack again. */
static void adx_decode_frames(void)
{
    if (*recomp_memory_u32(0x00f2bc34u) == 0u) {
        adx_decode_stereo_frames();
        return;
    }
    sub_0030BC30();
}

/* Row-major 4x4 matrix product, 0x002bffba: out = a * b, stdcall with the
   output first, the way D3DXMatrixMultiply takes them. Unlike the D3DX8 copy
   in the D3DX section, this one works on aligned 16-byte rows with SSE, has
   no aliasing guard, and sums each element left to right, so the products
   stay single-precision and in that order instead of reassociating. */
static void matrix_4x4_multiply(void)
{
    const uint32_t output_address = kernel_arg(1);
    const uint32_t left_address = kernel_arg(2);
    const uint32_t right_address = kernel_arg(3);
    float left[16];
    float right[16];
    float product[16];

    memcpy(left, recomp_memory(left_address, sizeof left), sizeof left);
    memcpy(right, recomp_memory(right_address, sizeof right), sizeof right);

    for (unsigned row = 0u; row < 4u; ++row) {
        const float a0 = left[row * 4u];
        const float a1 = left[row * 4u + 1u];
        const float a2 = left[row * 4u + 2u];
        const float a3 = left[row * 4u + 3u];
        for (unsigned column = 0u; column < 4u; ++column) {
            /* mulps then addps in this order: (((a0*b0 + a1*b1) + a2*b2) + a3*b3). */
            float sum = a0 * right[column];
            sum = sum + a1 * right[4u + column];
            sum = sum + a2 * right[8u + column];
            sum = sum + a3 * right[12u + column];
            product[row * 4u + column] = sum;
        }
    }

    memcpy(fast_mem(output_address, sizeof product), product, sizeof product);
    kernel_return(3u, output_address);
}

/* MSVC CRT __ftol2, 0x003354e0: converts x87 ST(0) to a truncated 64-bit
   signed integer in EDX:EAX and pops ST(0), without touching the x87 control
   word. It rounds via FISTP qword, subtracts the integer back from ST(0) in
   x87 precision, and adjusts the 64-bit result by +/-1 when the single-
   precision residual overshot away from zero. The stack frame spills and
   scratch registers (ECX, FPU slots) match the lifted body so leftover stack
   and rollback RAM checks stay identical. */
static void crt_ftol2(void)
{
    const uint32_t entry_esp = recomp_runtime.registers.esp;
    const uint32_t frame_address = (entry_esp - 0x24u) & 0xfffffff0u;
    const uint32_t top0 = recomp_runtime.fpu_top;
    const uint32_t prev_slot = (top0 - 1u) & 7u;
    const double x = recomp_runtime.fpu_stack[top0];
    const float fx = (float)x;
    const int64_t q = ftol2_fist64(x, recomp_runtime.fpu_control_word);
    uint32_t u_fx;
    uint32_t eax_out = (uint32_t)(uint64_t)q;
    uint32_t edx_out = (uint32_t)((uint64_t)q >> 32);
    uint32_t sign_word;

    memcpy(&u_fx, &fx, sizeof u_fx);
    *recomp_memory_u32(entry_esp - 4u) = recomp_runtime.registers.ebp;
    memcpy(fast_mem(frame_address + 0x10u, sizeof q), &q, sizeof q);
    memcpy(fast_mem(frame_address + 0x18u, sizeof u_fx), &u_fx, sizeof u_fx);
    recomp_runtime.fpu_stack[prev_slot] = (double)q;

    sign_word = u_fx;
    if (eax_out == 0u) {
        sign_word = edx_out;
        if ((edx_out & 0x7fffffffu) == 0u) {
            recomp_runtime.fpu_top = (top0 + 1u) & 7u;
            recomp_runtime.registers.edx = edx_out;
            kernel_return_caller_cleanup(eax_out);
            return;
        }
    }

    {
        const double diff = ftol2_x87_round(x - (double)q);
        const float fdiff = (float)diff;
        uint32_t u_fdiff;
        uint64_t adjusted;

        memcpy(&u_fdiff, &fdiff, sizeof u_fdiff);
        memcpy(fast_mem(frame_address, sizeof u_fdiff), &u_fdiff, sizeof u_fdiff);
        recomp_runtime.fpu_stack[top0] = diff;
        recomp_runtime.fpu_top = (top0 + 1u) & 7u;

        if ((int32_t)sign_word < 0) {
            const uint32_t flipped = u_fdiff ^ 0x80000000u;
            const uint32_t carry = flipped > 0x80000000u ? 1u : 0u;

            recomp_runtime.registers.ecx = flipped + 0x7fffffffu;
            adjusted = (uint64_t)q + carry;
        } else {
            const uint32_t borrow = u_fdiff > 0x80000000u ? 1u : 0u;

            recomp_runtime.registers.ecx = u_fdiff + 0x7fffffffu;
            adjusted = (uint64_t)q - borrow;
        }
        eax_out = (uint32_t)adjusted;
        edx_out = (uint32_t)(adjusted >> 32);
    }

    recomp_runtime.registers.edx = edx_out;
    kernel_return_caller_cleanup(eax_out);
}

/* Temporary seam: CRI ADX, the SDK's matrix multiply and CRT __ftol2 are
   library code, which AGENTS.md replaces wholesale rather than decompiles. No
   native replacement exists yet, and all three are hot in rollback re-runs, so
   these exact copies stand in until one does; that replacement must keep
   their guest RAM writes. sub_0030BC30 is the lifted mono decoder the
   dispatcher reaches by a tail jump, so it binds to the lifter's name. */
RecompFunction recomp_library_hot_lookup_manual(uint32_t address)
{
    switch (address) {
    case 0x0030c280u: return adx_decode_frames;
    case 0x0030bf90u: return adx_decode_stereo_frames;
    case 0x002bffbau: return matrix_4x4_multiply;
    case 0x003354e0u: return crt_ftol2;
    default: return NULL;
    }
}
