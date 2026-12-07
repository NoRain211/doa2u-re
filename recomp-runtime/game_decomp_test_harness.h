/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared guest-RAM runtime and fixture harness for hand-decompiled unit test
   executables. Provides the 64 MiB guest RAM backing store, recomp_memory*
   entry points, typed RAM accessors, explicit bit-exact vs any-NaN float
   comparisons, register/math fixtures, and the cloth/sim call log so each
   domain test file only defines its own call mocks and test cases. */
#ifndef RECOMP_GAME_DECOMP_TEST_HARNESS_H
#define RECOMP_GAME_DECOMP_TEST_HARNESS_H

#include "game_decomp.h"

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

RecompRuntime recomp_runtime;
uint8_t *recomp_fast_ram;
static uint8_t *test_ram;

/* Stub the two D3D-coupled groups not linked into standalone decomp tests. */
RecompFunction recomp_render_state_lookup_manual(uint32_t address)
{
    (void)address;
    return NULL;
}

RecompFunction recomp_render_draw_lookup_manual(uint32_t address)
{
    (void)address;
    return NULL;
}

void sub_0030BC30(void) {}

static inline uint32_t test_phys_addr(uint32_t address)
{
    return address & (RECOMP_XBOX_RAM_SIZE - 1u);
}

uint8_t *recomp_memory(uint32_t address, size_t width)
{
    const uint32_t off = test_phys_addr(address);

    if (test_ram == NULL || width > RECOMP_XBOX_RAM_SIZE - off) abort();
    return test_ram + off;
}

uint32_t *recomp_memory_u32_checked(uint32_t address)
{
    return (uint32_t *)(void *)recomp_memory(address, sizeof(uint32_t));
}

void recomp_guest_memcpy(uint32_t dst, uint32_t src, size_t size)
{
    memmove(recomp_memory(dst, size), recomp_memory(src, size), size);
}

void recomp_guest_load(void *dst, uint32_t src, size_t size)
{
    memcpy(dst, recomp_memory(src, size), size);
}

void recomp_guest_store(uint32_t dst, const void *src, size_t size)
{
    memcpy(recomp_memory(dst, size), src, size);
}

/* ---- Typed guest RAM helpers -------------------------------------------- */

static inline void test_write_f32(uint32_t a, float v)
{
    memcpy(recomp_memory(a, 4u), &v, 4u);
}

static inline float test_read_f32(uint32_t a)
{
    float v;

    memcpy(&v, recomp_memory(a, 4u), 4u);
    return v;
}

static inline void test_write_u32(uint32_t a, uint32_t v)
{
    memcpy(recomp_memory(a, 4u), &v, 4u);
}

static inline uint32_t test_read_u32(uint32_t a)
{
    uint32_t v;

    memcpy(&v, recomp_memory(a, 4u), 4u);
    return v;
}

static inline void test_write_u16(uint32_t a, uint16_t v)
{
    memcpy(recomp_memory(a, 2u), &v, 2u);
}

static inline uint16_t test_read_u16(uint32_t a)
{
    uint16_t v;

    memcpy(&v, recomp_memory(a, 2u), 2u);
    return v;
}

static inline void test_write_u8(uint32_t a, uint8_t v)
{
    *recomp_memory(a, 1u) = v;
}

static inline uint8_t test_read_u8(uint32_t a)
{
    return *recomp_memory(a, 1u);
}

static inline void test_fill(uint32_t a, uint8_t value, size_t size)
{
    memset(recomp_memory(a, size), value, size);
}

static inline uint32_t test_f32_bits(float v)
{
    uint32_t b;

    memcpy(&b, &v, 4u);
    return b;
}

static inline uint64_t test_f64_bits(double v)
{
    uint64_t b;

    memcpy(&b, &v, 8u);
    return b;
}

static inline float test_bits_f32(uint32_t b)
{
    float v;

    memcpy(&v, &b, 4u);
    return v;
}

/* Exact bit-pattern float/double compares (distinguishes NaN payloads). */
static inline bool test_same_f32_bits(float a, float b)
{
    return test_f32_bits(a) == test_f32_bits(b);
}

static inline bool test_same_f64_bits(double a, double b)
{
    return test_f64_bits(a) == test_f64_bits(b);
}

/* Bit-exact for finite/infinite/zero; treats any two NaNs as equal. */
static inline bool test_same_f32_any_nan(float a, float b)
{
    return (isnan(a) && isnan(b)) || test_f32_bits(a) == test_f32_bits(b);
}

static inline void test_write_vec(uint32_t a, const float *v, unsigned n)
{
    for (unsigned i = 0u; i < n; ++i) test_write_f32(a + i * 4u, v[i]);
}

static inline void test_write_vec4(uint32_t a, float x, float y, float z,
    float w)
{
    test_write_f32(a, x);
    test_write_f32(a + 4u, y);
    test_write_f32(a + 8u, z);
    test_write_f32(a + 12u, w);
}

static inline bool test_vec_bits_is(uint32_t a, const float *v, unsigned n)
{
    return memcmp(recomp_memory(a, n * 4u), v, n * 4u) == 0;
}

static inline bool test_vec3_any_nan_is(uint32_t a, float x, float y, float z)
{
    return test_same_f32_any_nan(test_read_f32(a), x) &&
        test_same_f32_any_nan(test_read_f32(a + 4u), y) &&
        test_same_f32_any_nan(test_read_f32(a + 8u), z);
}

static inline void test_mat_write(uint32_t a, const float m[16])
{
    memcpy(recomp_memory(a, 64u), m, 64u);
}

static inline void test_mat_translate(uint32_t a, float x, float y, float z)
{
    const float m[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        x, y, z, 1.0f,
    };

    test_mat_write(a, m);
}

static inline void test_mat_identity(uint32_t a)
{
    test_mat_translate(a, 0.0f, 0.0f, 0.0f);
}

static inline void test_x87_push(double v)
{
    recomp_runtime.fpu_top = (recomp_runtime.fpu_top - 1u) & 7u;
    recomp_runtime.fpu_stack[recomp_runtime.fpu_top] = v;
}

static inline RecompFunction test_lookup_decomp(uint32_t address)
{
    return recomp_game_decomp_lookup_unfiltered(address);
}

/* ---- Math / pose register fixture --------------------------------------- */

#define TEST_FIX_ESP 0x00100100u
#define TEST_FIX_EAX 0xaabbccddu
#define TEST_FIX_ECX 0x0c0c0c0cu
#define TEST_FIX_EDX 0x0d0d0d0du
#define TEST_FIX_EBX 0x0b0b0b0bu
#define TEST_FIX_ESI 0x05050505u
#define TEST_FIX_EDI 0x0e0e0e0eu
#define TEST_FIX_EBP 0x11223344u

static inline void test_reset_regs(uint16_t control_word)
{
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.registers.esp = TEST_FIX_ESP;
    recomp_runtime.registers.eax = TEST_FIX_EAX;
    recomp_runtime.registers.ecx = TEST_FIX_ECX;
    recomp_runtime.registers.edx = TEST_FIX_EDX;
    recomp_runtime.registers.ebx = TEST_FIX_EBX;
    recomp_runtime.registers.esi = TEST_FIX_ESI;
    recomp_runtime.registers.edi = TEST_FIX_EDI;
    recomp_runtime.registers.ebp = TEST_FIX_EBP;
    recomp_runtime.fpu_control_word = control_word;
    test_fill(TEST_FIX_ESP - 0x100u, 0xa5u, 0x200u);
}

static inline bool test_regs_are(uint32_t eax, uint32_t ecx, uint32_t edx)
{
    return recomp_runtime.registers.eax == eax &&
        recomp_runtime.registers.ecx == ecx &&
        recomp_runtime.registers.edx == edx &&
        recomp_runtime.registers.esp == TEST_FIX_ESP + 4u &&
        recomp_runtime.registers.ebx == TEST_FIX_EBX &&
        recomp_runtime.registers.esi == TEST_FIX_ESI &&
        recomp_runtime.registers.edi == TEST_FIX_EDI &&
        recomp_runtime.registers.ebp == TEST_FIX_EBP;
}

static inline uint32_t test_with_ah(uint32_t eax, uint32_t ah)
{
    return (eax & 0xffff00ffu) | (ah << 8);
}

/* Runs bound 0x282f50 (fast_rsqrt) and returns the refined result at E-8. */
static inline float test_call_fast_rsqrt(float value)
{
    test_reset_regs(0x037fu);
    test_write_f32(TEST_FIX_ESP + 4u, value);
    recomp_render_mesh_lookup_manual(0x00282f50u)();
    return test_read_f32(TEST_FIX_ESP - 8u);
}

/* Runs bound 0x282ef0 (fast_sqrt); restores registers only (uses guest scratch
   RAM at 0x0001007c..0x00010087). */
static inline float test_ref_fast_sqrt(float value)
{
    const RecompRuntime saved = recomp_runtime;
    float out;

    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x037fu;
    recomp_runtime.registers.esp = 0x00010080u;
    test_write_f32(0x00010084u, value);
    recomp_render_mesh_lookup_manual(0x00282ef0u)();
    out = (float)recomp_runtime.fpu_stack[recomp_runtime.fpu_top];
    recomp_runtime = saved;
    return out;
}

/* With RECOMP_DECOMP unset, verify the shared lookup binds the same function. */
static inline RecompFunction test_bound_fn(RecompFunction fn, uint32_t address)
{
    if (fn != NULL && getenv("RECOMP_DECOMP") == NULL &&
        recomp_game_decomp_lookup_manual(address) != fn) {
        fprintf(stderr, "FAIL game_decomp lookup 0x%08x\n", address);
        return NULL;
    }
    return fn;
}

/* ---- Cloth / sim call log & RAM fixture --------------------------------- */

#define TEST_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); return 0; \
} } while (0)

typedef struct TestCall {
    uint32_t addr, esp, ret;
    uint32_t eax, ecx, edx, ebx, esi, edi, ebp;
    uint32_t arg[6];
    float pa[3], pb[3];
} TestCall;

#define TEST_MAX_CALLS 2048u
static TestCall test_calls[TEST_MAX_CALLS];
static unsigned test_ncalls;

static inline TestCall *test_log_call(uint32_t address)
{
    const RecompRegisters *const r = &recomp_runtime.registers;
    const uint32_t sp = r->esp;

    if (test_ncalls >= TEST_MAX_CALLS) return NULL;
    {
        TestCall *const c = &test_calls[test_ncalls++];

        c->addr = address;
        c->esp = sp;
        c->ret = test_read_u32(sp);
        c->eax = r->eax; c->ecx = r->ecx; c->edx = r->edx; c->ebx = r->ebx;
        c->esi = r->esi; c->edi = r->edi; c->ebp = r->ebp;
        for (unsigned i = 0u; i < 6u; ++i) {
            c->arg[i] = test_read_u32(sp + 4u + 4u * i);
        }
        return c;
    }
}

static inline unsigned test_count_calls(uint32_t addr)
{
    unsigned n = 0u;

    for (unsigned i = 0u; i < test_ncalls; ++i) n += test_calls[i].addr == addr;
    return n;
}

static inline unsigned test_count_ret(uint32_t addr, uint32_t ret)
{
    unsigned n = 0u;

    for (unsigned i = 0u; i < test_ncalls; ++i) {
        n += test_calls[i].addr == addr && test_calls[i].ret == ret;
    }
    return n;
}

static inline const TestCall *test_nth_call(uint32_t addr, unsigned nth)
{
    for (unsigned i = 0u; i < test_ncalls; ++i) {
        if (test_calls[i].addr == addr && nth-- == 0u) return &test_calls[i];
    }
    return NULL;
}

static inline const TestCall *test_nth_ret(uint32_t addr, uint32_t ret,
    unsigned nth)
{
    for (unsigned i = 0u; i < test_ncalls; ++i) {
        if (test_calls[i].addr == addr && test_calls[i].ret == ret && nth-- == 0u) {
            return &test_calls[i];
        }
    }
    return NULL;
}

/* Standard cloth/sim RAM layout: stack, .rdata constants, identity matrix,
   bone palettes (inverse at 0x80b7a0 / 0x849e40, forward at 0x850504 /
   0x84a0c0), and shape handler tables. */
#define TEST_SIM_STACK   0x00100800u
#define TEST_SIM_EAX     0xaaaa1111u
#define TEST_SIM_ECX     0xcccc2222u
#define TEST_SIM_EDX     0xdddd3333u
#define TEST_SIM_EBX     0x11112222u
#define TEST_SIM_ESI     0x33334444u
#define TEST_SIM_EDI     0x55556666u
#define TEST_SIM_EBP     0x77778888u
#define TEST_SIM_INV_PAL  0x00200000u /* pointed to by 0x80b7a0 (inverse) */
#define TEST_SIM_FWD_PAL  0x00210000u /* pointed to by 0x850504 (forward) */
#define TEST_SIM_MSTACK   0x00220400u
#define TEST_SIM_DATA     0x00300000u
#define TEST_SIM_AXIS_INV 0x00849e40u /* shared limb-axis inverses (>= 0x80) */
#define TEST_SIM_AXIS_FWD 0x0084a0c0u /* shared limb-axis forwards (>= 0x80) */
#define TEST_REF_ESP      0x00170000u /* scratch stack of reference helpers */
#define TEST_REF_VEC      0x00170100u /* scratch vec4 of reference helpers */

static inline void test_init_sim_ram(void)
{
    memset(test_ram, 0, RECOMP_XBOX_RAM_SIZE);
    test_write_f32(0x003c1a40u, 0.5f);
    test_write_f32(0x003c1a44u, 1.0f);
    test_write_f32(0x003c2a10u, 0.0f);
    test_write_f32(0x003c2d84u, 0.001f);
    test_write_f32(0x003c2e58u, 901.0f);
    test_write_f32(0x003c2e5cu, 902.0f);
    test_write_f32(0x003c2e60u, 900.0f);
    test_write_f32(0x003c2e68u, 0.002f);
    test_write_f32(0x003c2e88u, 0.003f);
    test_mat_identity(0x007afdc0u);
    test_mat_identity(RECOMP_GAME_MATRIX_CURRENT);
    test_write_u32(0x00ea60c0u, TEST_SIM_MSTACK);
    test_write_u32(0x0080b7a0u, TEST_SIM_INV_PAL);
    test_write_u32(0x00850504u, TEST_SIM_FWD_PAL);
    for (unsigned i = 0u; i < 8u; ++i) {
        test_mat_identity(TEST_SIM_INV_PAL + i * 0x40u);
        test_mat_identity(TEST_SIM_FWD_PAL + i * 0x40u);
        test_mat_identity(0x00849e40u + i * 0x40u);
        test_mat_identity(0x0084a0c0u + i * 0x40u);
    }
    test_write_u32(0x0064c7c0u + 2u * 4u, 0x0004d290u);
    test_write_u32(0x0064c7c0u + 3u * 4u, 0x0004d4e0u);
    test_write_u32(0x0064c7c0u + 4u * 4u, 0x0004d6d0u);
    test_write_u32(0x0064c7c0u + 7u * 4u, 0x0004d920u);
    test_write_u32(0x0064c79cu + 0u * 4u, 0x0004c140u);
    test_write_u32(0x0064c79cu + 3u * 4u, 0x0004c8b0u);
    test_write_u32(0x0064c79cu + 5u * 4u, 0x0004c450u);
    test_ncalls = 0u;
}

static inline void test_reset_sim_cpu(uint32_t sp)
{
    memset(&recomp_runtime, 0, sizeof recomp_runtime);
    recomp_runtime.fpu_control_word = 0x037fu;
    recomp_runtime.registers.esp = sp;
    recomp_runtime.registers.eax = TEST_SIM_EAX;
    recomp_runtime.registers.ecx = TEST_SIM_ECX;
    recomp_runtime.registers.edx = TEST_SIM_EDX;
    recomp_runtime.registers.ebx = TEST_SIM_EBX;
    recomp_runtime.registers.esi = TEST_SIM_ESI;
    recomp_runtime.registers.edi = TEST_SIM_EDI;
    recomp_runtime.registers.ebp = TEST_SIM_EBP;
    test_ncalls = 0u;
}

/* Standard sim entry: reset CPU at TEST_SIM_STACK, 0xcc-fill frame below it,
   and zero the argument area. */
static inline void test_sim_enter(void)
{
    test_reset_sim_cpu(TEST_SIM_STACK);
    test_fill(TEST_SIM_STACK - 0x1000u, 0xccu, 0x1000u);
    test_fill(TEST_SIM_STACK, 0u, 0x40u);
}

/* Runs bound 0x283b80 (vec3_set_length) in place; restores registers only. */
static inline void test_ref_set_length(float v[3], float length)
{
    const RecompRuntime saved = recomp_runtime;

    test_write_vec4(TEST_REF_VEC, v[0], v[1], v[2], 0.0f);
    recomp_runtime.registers.esp = TEST_REF_ESP;
    test_write_u32(TEST_REF_ESP + 4u, TEST_REF_VEC);
    test_write_f32(TEST_REF_ESP + 8u, length);
    recomp_render_mesh_lookup_manual(0x00283b80u)();
    for (unsigned i = 0u; i < 3u; ++i) v[i] = test_read_f32(TEST_REF_VEC + 4u * i);
    recomp_runtime = saved;
}

/* Populates the u16-angle sine table read by 0x2835b0/0x2835c0 (exact at
   quarter turns). */
static inline void test_init_sine_table(void)
{
    for (uint32_t i = 0u; i < 0x10000u; ++i) {
        float s = (float)sin((double)i * (6.283185307179586 / 65536.0));
        if (i == 0u || i == 0x8000u) s = 0.0f;
        if (i == 0x4000u) s = 1.0f;
        if (i == 0xc000u) s = -1.0f;
        test_write_f32(0x00e65f68u + i * 4u, s);
    }
}

static inline bool test_sim_callee_saved(uint32_t entry)
{
    const RecompRegisters *const r = &recomp_runtime.registers;

    return r->ebx == TEST_SIM_EBX && r->esi == TEST_SIM_ESI &&
        r->edi == TEST_SIM_EDI && r->ebp == TEST_SIM_EBP &&
        r->esp == entry + 4u && recomp_runtime.fpu_top == 0u;
}

static inline void test_sim_run(uint32_t addr, uint32_t sp,
    const uint32_t *args, unsigned count)
{
    RecompFunction fn = test_lookup_decomp(addr);

    test_write_u32(sp, 0x00cafe00u);
    for (unsigned i = 0u; i < count; ++i) {
        test_write_u32(sp + 4u + 4u * i, args[i]);
    }
    fn();
}

static inline int test_run_ram_modes(int (*suite)(void), const char *label)
{
    test_ram = (uint8_t *)calloc(1u, RECOMP_XBOX_RAM_SIZE);
    if (test_ram == NULL) {
        fprintf(stderr, "%s: failed to allocate guest RAM\n", label);
        return 1;
    }
    for (int fast = 0; fast < 2; ++fast) {
        memset(test_ram, 0, RECOMP_XBOX_RAM_SIZE);
        recomp_fast_ram = fast ? test_ram : NULL;
        if (!suite()) {
            fprintf(stderr, "%s: failed (fast_ram=%d)\n", label, fast);
            free(test_ram);
            test_ram = NULL;
            recomp_fast_ram = NULL;
            return 1;
        }
    }
    free(test_ram);
    test_ram = NULL;
    recomp_fast_ram = NULL;
    printf("%s: all passed\n", label);
    return 0;
}

#endif
