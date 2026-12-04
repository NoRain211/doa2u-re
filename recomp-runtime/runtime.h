#ifndef DOAXBV_RECOMP_RUNTIME_H
#define DOAXBV_RECOMP_RUNTIME_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* An XMM register is 128 bits wide. The union keeps both views because the
   bitwise ops implement sign-mask and select idioms that are only correct on
   the integer lanes, while the arithmetic ops need the float lanes. */
typedef union RecompXmm {
    float f[4];
    double d[2];
    uint32_t u[4];
} RecompXmm;

/* An MMX register: one 64-bit value read as bytes, words or dwords. */
typedef union RecompMmx {
    int8_t b[8];
    uint8_t ub[8];
    int16_t w[4];
    uint16_t uw[4];
    int32_t d[2];
    uint32_t ud[2];
    uint64_t q;
} RecompMmx;

typedef struct RecompRegisters {
    uint32_t eax;
    uint32_t ecx;
    uint32_t edx;
    uint32_t ebx;
    uint32_t esi;
    uint32_t edi;
    uint32_t ebp;
    uint32_t esp;
} RecompRegisters;

typedef struct RecompMemoryRegion {
    uint32_t address;
    size_t size;
    uint8_t *data;
} RecompMemoryRegion;

typedef struct RecompMemoryAccess {
    uint32_t address;
    uint32_t width;
} RecompMemoryAccess;

typedef void (*RecompFunction)(void);
typedef RecompFunction (*RecompFunctionLookup)(uint32_t guest_address);

typedef struct RecompFunctionEntry {
    uint32_t address;
    RecompFunction function;
} RecompFunctionEntry;

/* The per-thread floating-point context. Hardware gives every thread its own
   x87 stack and SSE register file and preserves them across a context
   switch; the runtime keeps them global so a value can straddle the several
   C bodies one guest routine is split into. Anything that switches guest
   execution contexts must therefore save and restore this explicitly. */
typedef struct RecompFpuContext {
    RecompXmm xmm[8];
    RecompMmx mmx[8];
    uint16_t fpu_status_cc;
    int direction_flag;
    uint32_t arithmetic_flags;
    double fpu_stack[8];
    uint32_t fpu_top;
    uint16_t fpu_control_word;
    int fpu_compare;
} RecompFpuContext;

typedef struct RecompRuntime {
    RecompRegisters registers;
    /* XMM is architectural state, not a scratch local. The lifter splits one
       guest routine into several C functions, so a value produced in one
       block and read in the next - a return value in xmm0, or a spill
       straddling a branch - is lost if these live on the C stack. The x87
       stack below is global for exactly the same reason. */
    RecompXmm xmm[8];
    RecompMmx mmx[8];
    double fpu_stack[8];
    uint32_t fpu_top;
    /* x87 control word. FNSTCW/FLDCW read and write this; the CRT's
       _control87 tests its mask bits to decide whether to raise. */
    uint16_t fpu_control_word;
    /* Result of the last x87 compare: -1, 0, or 1. The hardware keeps this
       in the status word, and the lifter splits one guest routine into
       several C functions, so a compare and the FNSTSW that reads it can
       land in different bodies. */
    int fpu_compare;
    /* x87 status-word condition bits (C0, C2, C3) as FNSTSW reads them. */
    uint16_t fpu_status_cc;
    /* EFLAGS.DF: string instructions step backwards when set. */
    int direction_flag;
    uint32_t arithmetic_flags;
    const RecompMemoryRegion *memory_regions;
    size_t memory_region_count;
    RecompMemoryAccess *accesses;
    size_t access_count;
    size_t access_capacity;
    size_t undeclared_access_count;
    const RecompFunctionEntry *functions;
    size_t function_count;
    RecompFunctionLookup lookup;
} RecompRuntime;

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RecompDispatchFrame {
    uint32_t guest_address;
    const char *member;
    int line;
} RecompDispatchFrame;

typedef struct RecompDispatchContext {
    RecompDispatchFrame frames[64];
    size_t depth;
    uint32_t last_address;
} RecompDispatchContext;

void recomp_dispatch_context_save(RecompDispatchContext *context);
void recomp_dispatch_context_clear(void);
void recomp_dispatch_context_restore(const RecompDispatchContext *context);
extern RecompRuntime recomp_runtime;

void recomp_runtime_init(
    const RecompMemoryRegion *memory_regions,
    size_t memory_region_count,
    RecompMemoryAccess *accesses,
    size_t access_capacity,
    const RecompFunctionEntry *functions,
    size_t function_count);
void recomp_runtime_set_lookup(RecompFunctionLookup lookup);
/* Resolve a complete guest span through the normal checked memory path. */
uint8_t *recomp_memory(uint32_t guest_address, size_t width);
uint32_t *recomp_memory_u32_checked(uint32_t guest_address);
/* Env-gated diagnostic; see RECOMP_WATCHDOG_MS in runtime.c. */
void recomp_watchdog_start(void);
/* Guest RAM and the two windows that alias it. */
#define RECOMP_XBOX_RAM_SIZE 0x04000000u
#define RECOMP_XBOX_CACHED_ALIAS 0x80000000u
#define RECOMP_XBOX_PHYSICAL_ALIAS 0xf0000000u
/* Guest RAM while plain accesses need no watch, access log or pending device
   write; NULL otherwise. Owned by runtime.c. */
extern uint8_t *recomp_fast_ram;
/* Keep scalar and packed RAM accesses inline. The shared gate is disabled
   for watches, access logging and pending device writes. */
static inline uint8_t *recomp_memory_ram(uint32_t guest_address, size_t width)
{
    const uint32_t window = guest_address & ~(RECOMP_XBOX_RAM_SIZE - 1u);
    const uint32_t offset = guest_address & (RECOMP_XBOX_RAM_SIZE - 1u);

    if (recomp_fast_ram != NULL && width <= RECOMP_XBOX_RAM_SIZE - offset &&
        (window == 0u || window == RECOMP_XBOX_CACHED_ALIAS ||
         window == RECOMP_XBOX_PHYSICAL_ALIAS)) {
        return recomp_fast_ram + offset;
    }
    return NULL;
}

static inline uint8_t *recomp_memory_fast(uint32_t guest_address, size_t width)
{
    uint8_t *memory = recomp_memory_ram(guest_address, width);
    return memory != NULL ? memory : recomp_memory(guest_address, width);
}

static inline uint32_t *recomp_memory_u32(uint32_t guest_address)
{
    uint8_t *memory = recomp_memory_ram(guest_address, sizeof(uint32_t));
    return memory != NULL ? (uint32_t *)(void *)memory
                          : recomp_memory_u32_checked(guest_address);
}

#define RECOMP_RAM_ACCESSOR(name, type) \
    static inline type *name(uint32_t guest_address) \
    { \
        uint8_t *memory = recomp_memory_ram(guest_address, sizeof(type)); \
        return (type *)(void *)(memory != NULL ? memory \
            : recomp_memory(guest_address, sizeof(type))); \
    }

RECOMP_RAM_ACCESSOR(recomp_memory_u64, uint64_t)
RECOMP_RAM_ACCESSOR(recomp_memory_u16, uint16_t)
RECOMP_RAM_ACCESSOR(recomp_memory_i8, int8_t)
#undef RECOMP_RAM_ACCESSOR
void recomp_guest_memcpy(
    uint32_t destination,
    uint32_t source,
    size_t size);
void recomp_guest_memset(
    uint32_t destination,
    int value,
    size_t size);
/* Wide transfers between guest memory and a host local, used by the packed
   SSE lifting. The guest side keeps the usual address translation; the host
   side is a plain pointer because an XMM register is not guest memory. */
void recomp_guest_load(void *destination, uint32_t source, size_t size);
void recomp_guest_store(uint32_t destination, const void *source, size_t size);
uint32_t *recomp_ebp_register(void);
uint32_t *recomp_esp_register(void);
bool recomp_dispatch(uint32_t guest_address);
void recomp_dispatch_indirect(uint32_t guest_address, uint32_t saved_esp);
void recomp_dispatch_indirect_site(
    uint32_t guest_address,
    uint32_t saved_esp,
    const char *member,
    int line);
void recomp_generated_breakpoint(const char *member, int line);
const char *recomp_kernel_ordinal_name(uint32_t ordinal);
/* Reads one frame of the live indirect-dispatch stack, 0 being the
   innermost. Returns false when the depth is not populated. The site strings
   point at static storage owned by the runtime and stay valid for the run.
   This exists so a probe can name the guest caller of an adapter without
   guessing at stack layout: the lifter pushes a literal 0 where hardware
   would have pushed a return address, so the guest frame carries no usable
   return address, but the dispatch site does carry __FILE__ and __LINE__. */
bool recomp_dispatch_frame_at(
    size_t depth,
    uint32_t *guest_address,
    const char **member,
    int *line);
/* Copies the live floating-point context out of / into the runtime. These
   are plain functions over plain state so a scheduler can use them without
   knowing how the guest call was intercepted. */
void recomp_fpu_context_save(RecompFpuContext *context);
void recomp_fpu_context_restore(const RecompFpuContext *context);
/* Whole guest CPU context for a frame snapshot. The pointer fields of
   RecompRuntime stay with the host. */
size_t recomp_runtime_state_size(void);
void recomp_runtime_state_save(void *state);
void recomp_runtime_state_restore(const void *state);
/* At a frame boundary only eax and esp are defined by the adapter; the other
   registers and the FPU hold caller-saved scratch. */
bool recomp_runtime_state_equal(const void *left, const void *right, size_t size);

extern uint32_t recomp_last_dispatch_address;

/* x87 precision control (control word bits 8-9). PC=0 (24-bit precision)
   rounds every arithmetic result to float precision while keeping the double
   exponent range. Shared by generated code (recomp_types.h) and hand-decompiled
   game routines (game_decomp.h). */
static inline double recomp_fp_round24(double x)
{
    double ax = fabs(x);
    int e;

    if ((ax <= 3.4028234663852886e38 && ax >= 1.1754943508222875e-38) ||
        ax == 0.0 || x != x || ax == INFINITY) {
        return (double)(float)x;
    }
    x = frexp(x, &e);
    return ldexp((double)(float)x, e);
}

#ifdef __cplusplus
}
#endif

#if defined(RECOMP_GENERATED_CODE) && \
    !defined(RECOMP_RUNTIME_NO_GENERATED_MACROS)
#define eax recomp_runtime.registers.eax
#define ecx recomp_runtime.registers.ecx
#define edx recomp_runtime.registers.edx
#define ebx recomp_runtime.registers.ebx
#define esi recomp_runtime.registers.esi
#define edi recomp_runtime.registers.edi
/* ponytail: global EBP preserves register state across split generated blocks. */
#define ebp (*recomp_ebp_register())
#define g_esp (*recomp_esp_register())
#define esp (*recomp_esp_register())
#define g_seh_ebp (*recomp_ebp_register())
#define MEM32(address) (*recomp_memory_u32((uint32_t)(address)))
#define MEM16(address) (*recomp_memory_u16((uint32_t)(address)))
#define MEM8(address) \
    (*(uint8_t *)(void *)recomp_memory_i8((uint32_t)(address)))
#define SMEM16(address) \
    (*(int16_t *)(void *)recomp_memory_u16((uint32_t)(address)))
#define SMEM8(address) (*recomp_memory_i8((uint32_t)(address)))
#define XBOX_PTR(address) ((void *)(uintptr_t)(uint32_t)(address))
#undef memcpy
#define memcpy(destination, source, size) \
    recomp_guest_memcpy( \
        (uint32_t)(uintptr_t)(destination), \
        (uint32_t)(uintptr_t)(source), \
        (size_t)(size))
#define ZX8(value) ((uint32_t)(uint8_t)(value))
#define ZX16(value) ((uint32_t)(uint16_t)(value))
#define SX8(value) ((uint32_t)(int32_t)(int8_t)(uint8_t)(value))
#define LO8(value) ((uint8_t)((value) & 0xffu))
#define HI8(value) ((uint8_t)(((value) >> 8) & 0xffu))
#define LO16(value) ((uint16_t)((value) & 0xffffu))
#define SET_HI8(value, high) \
    ((value) = ((value) & 0xffff00ffu) | \
               ((uint32_t)(uint8_t)(high) << 8))
#define SET_LO8(value, low) \
    ((value) = ((value) & 0xffffff00u) | (uint32_t)(uint8_t)(low))
#define SET_LO16(value, low) \
    ((value) = ((value) & 0xffff0000u) | ((uint32_t)(uint16_t)(low)))
#define CMP_EQ(a, b) ((uint32_t)(a) == (uint32_t)(b))
#define CMP_NE(a, b) ((uint32_t)(a) != (uint32_t)(b))
#define CMP_L(a, b) ((int32_t)(a) < (int32_t)(b))
#define CMP_LE(a, b) ((int32_t)(a) <= (int32_t)(b))
#define CMP_GE(a, b) ((int32_t)(a) >= (int32_t)(b))
#define CMP_G(a, b) ((int32_t)(a) > (int32_t)(b))
#define CMP_A(a, b) ((uint32_t)(a) > (uint32_t)(b))
#define CMP_AE(a, b) ((uint32_t)(a) >= (uint32_t)(b))
#define CMP_BE(a, b) ((uint32_t)(a) <= (uint32_t)(b))
#define TEST_Z(a, b) (((uint32_t)(a) & (uint32_t)(b)) == 0u)
#define TEST_NZ(a, b) (((uint32_t)(a) & (uint32_t)(b)) != 0u)
#define TEST_S(a, b) ((int32_t)((uint32_t)(a) & (uint32_t)(b)) < 0)
#define PUSH32(sp, value) do { \
    uint32_t push_value = (uint32_t)(value); \
    (sp) -= 4u; \
    MEM32(sp) = push_value; \
} while (0)
#define POP32(sp, value) do { \
    (value) = MEM32(sp); \
    (sp) += 4u; \
} while (0)
#define RECOMP_ICALL_SAFE(address, saved_esp) do { \
    recomp_dispatch_indirect_site( \
        (uint32_t)(address), (uint32_t)(saved_esp), __FILE__, __LINE__); \
} while (0)
#define RECOMP_ITAIL(address) do { \
    recomp_dispatch_indirect_site( \
        (uint32_t)(address), g_esp, __FILE__, __LINE__); \
} while (0)
#endif

#endif
