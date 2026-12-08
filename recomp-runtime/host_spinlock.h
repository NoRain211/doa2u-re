/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DOA2U_RECOMP_HOST_SPINLOCK_H
#define DOA2U_RECOMP_HOST_SPINLOCK_H

/* Tiny cross-thread spinlock for sub-kilobyte snapshot copies between the game
   thread and a presenter thread. MSVC's C lacks <stdatomic.h> by default, so
   Windows uses interlocked exchange while POSIX uses C11 atomic_flag. After
   a short spin a waiter yields its time slice, so a holder that was preempted
   can run instead of the waiter burning the slice. */
enum { RECOMP_HOST_SPINLOCK_SPINS = 64 };
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

typedef struct RecompHostSpinlock {
    volatile LONG state;
} RecompHostSpinlock;

#define RECOMP_HOST_SPINLOCK_INIT {0}

static inline void recomp_host_spinlock_lock(RecompHostSpinlock *lock)
{
    for (unsigned spins = 0u; InterlockedExchange(&lock->state, 1) != 0; ++spins) {
        if (spins < RECOMP_HOST_SPINLOCK_SPINS) YieldProcessor();
        else SwitchToThread();
    }
}

static inline void recomp_host_spinlock_unlock(RecompHostSpinlock *lock)
{
    InterlockedExchange(&lock->state, 0);
}
#else
#include <sched.h>
#include <stdatomic.h>

typedef struct RecompHostSpinlock {
    atomic_flag state;
} RecompHostSpinlock;

#define RECOMP_HOST_SPINLOCK_INIT {ATOMIC_FLAG_INIT}

static inline void recomp_host_spinlock_lock(RecompHostSpinlock *lock)
{
    for (unsigned spins = 0u;
         atomic_flag_test_and_set_explicit(&lock->state, memory_order_acquire); ++spins) {
        if (spins >= RECOMP_HOST_SPINLOCK_SPINS) {
            sched_yield();
            continue;
        }
#if defined(__x86_64__) || defined(__i386__)
        __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
        __asm__ volatile("yield" ::: "memory");
#else
        sched_yield();
#endif
    }
}

static inline void recomp_host_spinlock_unlock(RecompHostSpinlock *lock)
{
    atomic_flag_clear_explicit(&lock->state, memory_order_release);
}
#endif

#endif
