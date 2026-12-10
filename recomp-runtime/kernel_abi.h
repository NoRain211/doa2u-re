#ifndef DOAXBV_RECOMP_KERNEL_ABI_H
#define DOAXBV_RECOMP_KERNEL_ABI_H

#include "runtime.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Shared calling-convention helpers for kernel import adapters.
 *
 * A kernel adapter is entered with the guest stack exactly as the CALL left
 * it: the return address at ESP, then the arguments. Adapters read their
 * arguments with kernel_arg() and finish with kernel_return(), which applies
 * the callee cleanup the XDK's stdcall imports expect.
 *
 * Check the convention before writing an adapter. Most xboxkrnl exports are
 * stdcall, the Kf* ones are fastcall, and DbgPrint is cdecl varargs. Getting
 * this wrong corrupts ESP and the failure appears somewhere else entirely.
 */

/* Argument 1 sits just past the return address. */
static inline uint32_t kernel_arg(unsigned index)
{
    return *recomp_memory_u32(
        recomp_runtime.registers.esp + 4u * index);
}

/* stdcall: pop the return address and the callee's arguments. */
static inline void kernel_return(unsigned argument_count, uint32_t result)
{
    recomp_runtime.registers.esp += 4u + 4u * argument_count;
    recomp_runtime.registers.eax = result;
}

/* cdecl and fastcall: the caller owns the arguments, so pop only the
   return address. Fastcall arguments arrive in ECX and EDX. */
static inline void kernel_return_caller_cleanup(uint32_t result)
{
    recomp_runtime.registers.esp += 4u;
    recomp_runtime.registers.eax = result;
}

/* Calls back into guest code with stdcall arguments, pushing return_address
   where the CALL's would be. ESP is restored afterwards rather than trusted,
   because a generated callee that mismanages its own cleanup would otherwise
   corrupt the caller silently. A replacement of game code passes the original
   CALL's return address: the word stays below ESP, and game code reads such
   leftover stack back into guest RAM that netplay peers compare. */
static inline void kernel_call_guest_at(
    uint32_t return_address,
    uint32_t guest_address,
    const uint32_t *arguments,
    unsigned count)
{
    uint32_t saved_esp = recomp_runtime.registers.esp;

    for (unsigned i = count; i > 0u; --i) {
        recomp_runtime.registers.esp -= 4u;
        *recomp_memory_u32(recomp_runtime.registers.esp) = arguments[i - 1u];
    }
    recomp_runtime.registers.esp -= 4u;
    *recomp_memory_u32(recomp_runtime.registers.esp) = return_address;
    recomp_dispatch_indirect_site(
        guest_address, saved_esp, __FILE__, __LINE__);
    recomp_runtime.registers.esp = saved_esp;
}

/* kernel_call_guest_at for adapters, whose callers never read the word. */
static inline void kernel_call_guest(
    uint32_t guest_address,
    const uint32_t *arguments,
    unsigned count)
{
    kernel_call_guest_at(0u, guest_address, arguments, count);
}

/* Calls a lifted function directly, past the manual hooks, with cdecl
   arguments; returns EAX. ESP is restored as in kernel_call_guest. */
static inline uint32_t kernel_call_lifted(
    RecompFunction function,
    const uint32_t *arguments,
    unsigned count)
{
    uint32_t saved_esp = recomp_runtime.registers.esp;

    for (unsigned i = count; i > 0u; --i) {
        recomp_runtime.registers.esp -= 4u;
        *recomp_memory_u32(recomp_runtime.registers.esp) = arguments[i - 1u];
    }
    recomp_runtime.registers.esp -= 4u;
    *recomp_memory_u32(recomp_runtime.registers.esp) = 0u;
    function();
    recomp_runtime.registers.esp = saved_esp;
    return recomp_runtime.registers.eax;
}

/* Resolves an encoded kernel thunk (0x8000xxxx) to its adapter. Declare this
   wherever it is called: an implicit declaration returns int and silently
   truncates the function pointer on a 64-bit host. */
RecompFunction recomp_lookup_kernel(uint32_t guest_address);

/* Filesystem root supplied by the runner for disc-file resolution. */
extern const char *recomp_disc_root_path;
/* Host path of a D: path on the game disc; false for other devices. */
bool recomp_kernel_disc_host_path(const char *guest_path, char *host_path, size_t host_path_size);

/* Each subsystem exposes one of these; kernel_dispatch.c chains them. */
RecompFunction recomp_kernel_config(uint32_t ordinal);
RecompFunction recomp_kernel_crypto(uint32_t ordinal);
RecompFunction recomp_kernel_debug(uint32_t ordinal);
RecompFunction recomp_kernel_device(uint32_t ordinal);
RecompFunction recomp_kernel_interrupt(uint32_t ordinal);
RecompFunction recomp_kernel_memory(uint32_t ordinal);
RecompFunction recomp_kernel_rtl(uint32_t ordinal);
RecompFunction recomp_kernel_startup(uint32_t ordinal);
RecompFunction recomp_kernel_thread(uint32_t ordinal);
uint32_t recomp_kernel_current_thread_id(void);
uint32_t recomp_kernel_close_thread_handle(uint32_t handle);
void recomp_kernel_run_threads(void);
void recomp_kernel_wait_for_vblank(uint64_t deadline_ns);
/* Blocks the current guest thread until done(context) is true, running the
   other guest threads meanwhile. done runs on the guest thread. Returns false
   without waiting before the scheduler starts. */
bool recomp_kernel_wait_host(bool (*done)(void *context), void *context);
/* Offer a scheduler slice while any recomp_kernel_wait_host is pending. */
void recomp_kernel_poll_host_waits(void);
/* Threads blocked on host work. A host read worker may still be writing guest
   RAM, so a frame snapshot is not rewound across one. */
unsigned recomp_kernel_host_waits(void);
void recomp_kernel_thread_times(char *out, size_t size);
/* Guest-visible scheduler state for a frame snapshot: thread records, wait
   objects, events and armed timers. Host profiler counters stay live. */
size_t recomp_kernel_thread_state_size(void);
void recomp_kernel_thread_state_save(void *state);
void recomp_kernel_thread_state_restore(const void *state);
/* The snapshot packs the used slots; the equal functions skip the stale rest. */
bool recomp_kernel_thread_state_equal(const void *left, const void *right, size_t size);
/* False when the frame boundary runs on another guest thread, or a thread's
   native fiber changed since the save. */
bool recomp_kernel_thread_state_restorable(const void *state);
/* Each parked guest thread's native continuation, beside its guest state. */
size_t recomp_kernel_thread_fiber_state_size(void);
void recomp_kernel_thread_fiber_state_save(void *state);
void recomp_kernel_thread_fiber_state_restore(const void *state);
bool recomp_kernel_thread_fiber_state_restorable(const void *state);
/* Guest-visible file positions, which a rewind has to put back. */
size_t recomp_kernel_file_state_size(void);
void recomp_kernel_file_state_save(void *state);
void recomp_kernel_file_state_restore(const void *state);
bool recomp_kernel_file_state_equal(const void *left, const void *right, size_t size);
/* True once after a restore found a saved handle the host had closed since. */
bool recomp_kernel_file_state_lost(void);
/* True while a UDATA or TDATA handle is open: a rewind that closes it, or a
   write on a frame the other player's pads prove wrong, cannot be undone. */
bool recomp_kernel_profile_files_open(void);
/* False when a saved handle has been closed since, so a restore would lose it. */
bool recomp_kernel_file_state_restorable(const void *state);
/* Reads finish inside the guest call instead of on a host worker, so no read
   is in flight at a frame boundary that a rewind may return to. */
void recomp_kernel_file_set_synchronous_reads(bool enabled);
/* Power-on state for an in-process reboot, run on a host fiber no guest
   thread owns. The file reset goes first: it waits out host reads, which
   write guest RAM and parked stacks. */
void recomp_kernel_file_reset(void);
void recomp_kernel_thread_reset(void);
void recomp_kernel_memory_reset(void);
void recomp_kernel_interrupt_reset(void);
void recomp_kernel_video_reset(void);
size_t recomp_kernel_memory_state_size(void);
void recomp_kernel_memory_state_save(void *state);
void recomp_kernel_memory_state_restore(const void *state);
bool recomp_kernel_memory_state_equal(const void *left, const void *right, size_t size);
/* Guest stacks owned by live kernel threads; stack contents are scratch. */
typedef struct RecompGuestStackRange {
    uint32_t base;
    uint32_t size;
} RecompGuestStackRange;
size_t recomp_kernel_memory_stack_ranges(RecompGuestStackRange *ranges, size_t capacity);
/* Stack range of each live guest thread, below its TLS block. */
size_t recomp_kernel_thread_stack_ranges(RecompGuestStackRange *ranges, size_t capacity);
RecompFunction recomp_kernel_video(uint32_t ordinal);
RecompFunction recomp_kernel_file(uint32_t ordinal);
bool recomp_kernel_save_handles_closed(uint32_t owner);
/* Counts opens, writes and metadata changes that may change save storage. */
uint32_t recomp_kernel_profile_mutations(void);
/* Optional host hook at each of those opens, before the host file changes. */
extern void (*recomp_kernel_profile_mutation_hook)(void);
/* Close native profile handles so a rollback can rebuild the tree. */
void recomp_kernel_release_profile_handles(void);
/* File close model shared by the import bridge and ownership checks. */
uint32_t recomp_kernel_close_file(uint32_t guest_handle, uint32_t owner);
/* Rewrites bytes after each guest read of a handle; offset is the file offset
   of bytes[0]. The host file is never written. */
typedef void (*RecompReadFilter)(uint64_t offset, uint8_t *bytes, uint32_t count);
/* Opens a host file read-only as an ordinary guest handle that the existing
   read, query, and close bridges serve. filter may be NULL. Returns 0 on
   failure. */
uint32_t recomp_kernel_open_readonly(const wchar_t *path, RecompReadFilter filter);
/* Optional host hook after each guest read that returned bytes; offset is
   the file offset of the first byte read. */
extern void (*recomp_kernel_read_hook)(const char *host_path, uint64_t offset);

/* Plain configuration model used by its import adapter. */
uint32_t recomp_kernel_query_nonvolatile_setting(
    uint32_t value_index,
    uint32_t type,
    uint32_t value,
    uint32_t value_length,
    uint32_t result_length);

/* The game's XC_VIDEO and XC_AUDIO. Its logic reads both, so a netplay
   session sets the host's here (1 or 0); -1 follows RECOMP_D3D_WIDESCREEN
   and RECOMP_AUDIO_SURROUND. */
extern int recomp_kernel_widescreen;
extern int recomp_kernel_surround;
uint32_t recomp_kernel_video_flags(void);
uint32_t recomp_kernel_audio_flags(void);
/* Width over height of a widescreen frame: RECOMP_D3D_WIDESCREEN's shape. */
float recomp_kernel_widescreen_aspect(void);

/* Plain RTL models used by their import adapters. */
uint32_t recomp_kernel_ntstatus_to_dos_error(uint32_t status);

/* An NT TIME_FIELDS is eight CSHORTs: year, month, day, hour, minute,
   second, millisecond, weekday. */
#define RECOMP_TIME_FIELD_COUNT 8u

/* Convert between an NT time - 100ns ticks since 1601-01-01 UTC - and the
   broken-down calendar fields. Both return zero and leave their output
   untouched when the value is outside the range the guest can represent. */
int recomp_kernel_time_to_time_fields(uint64_t time, uint16_t *fields);
int recomp_kernel_time_fields_to_time(const uint16_t *fields, uint64_t *time);

/* Plain SHA-1 model used by the XcSHA* import adapters. The Xbox exports
   ordinary FIPS 180-1 SHA-1, so this is testable against published vectors
   without any guest involvement. */
#define RECOMP_SHA_DIGEST_BYTES 20u
void recomp_kernel_hmac(const uint8_t *key, uint32_t key_bytes,
    const uint8_t *first, uint32_t first_bytes, const uint8_t *second,
    uint32_t second_bytes, uint8_t digest[RECOMP_SHA_DIGEST_BYTES]);

typedef struct RecompShaContext {
    uint32_t state[5];
    uint64_t bit_count;
    uint8_t buffer[64];
} RecompShaContext;

void recomp_kernel_sha_init(RecompShaContext *context);
void recomp_kernel_sha_update(
    RecompShaContext *context, const uint8_t *input, uint32_t length);
void recomp_kernel_sha_final(RecompShaContext *context, uint8_t *digest);

enum { RECOMP_RC4_CONTEXT_BYTES = 258u };
typedef struct RecompRc4Context {
    uint8_t state[256];
    uint8_t i, j;
} RecompRc4Context;
void recomp_kernel_rc4_key(RecompRc4Context *context,
    const uint8_t *key, uint32_t key_length);
void recomp_kernel_rc4_crypt(RecompRc4Context *context, uint8_t *input, uint32_t length);

/* Plain image-section model used by its import adapter. */
uint32_t recomp_kernel_load_section(uint32_t section);
uint32_t recomp_kernel_unload_section(uint32_t section);

/* Plain AV model used by its import adapter. */
uint32_t recomp_kernel_av_get_saved_data_address(void);
void recomp_kernel_av_set_saved_data_address(uint32_t address);
uint32_t recomp_kernel_av_send_tv_encoder_option(
    uint32_t register_base,
    uint32_t option,
    uint32_t parameter,
    uint32_t result);

/* Plain guest allocation operations shared by kernel models. */
uint32_t recomp_kernel_allocate_pool(uint32_t size);
uint32_t recomp_kernel_allocate_contiguous(
    uint32_t size, uint32_t highest_address, uint32_t alignment, uint32_t protect);
uint32_t recomp_kernel_query_memory_statistics(uint32_t *statistics);
void recomp_kernel_free_pool(uint32_t base);

/* Plain DPC model operations shared by interrupt and timer adapters. */
uint32_t recomp_kernel_queue_dpc(
    uint32_t dpc,
    uint32_t argument1,
    uint32_t argument2);
uint32_t recomp_kernel_remove_dpc(uint32_t dpc);
/* Queue an I/O completion APC for the next alertable wait. */
void recomp_kernel_queue_user_apc(
    uint32_t routine, uint32_t context, uint32_t io_status_block);
void recomp_kernel_drain_dpcs(void);
/* Service cooperative worker progress at native API clock-read boundaries. */
void recomp_kernel_poll(void);
/* Signal expired timers and queue their DPCs; returns the number queued. */
unsigned recomp_kernel_expire_timers(void);

#ifdef __cplusplus
}
#endif

#endif
