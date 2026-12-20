// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#pragma once
#ifdef __cplusplus
extern "C" {
#endif

#if defined(__KERNEL__)
#include <linux/types.h>
#else
#include <stdbool.h>
#endif

/// Result of taking a lock.
///
/// locked == false with error_msg == NULL means the lock was not taken on
/// purpose (kernel: NMI context and the lock was busy); the caller drops its
/// work without logging. Otherwise error_msg describes the failure.
typedef struct {
	void *internal;
	bool locked;
	const char *error_msg;
	unsigned long irq_flags; // kernel: saved interrupt state, unused in user space
} syn_lock_object_t;

#define CREATE_SYN_LOCK_OBJECT(_INTERNAL_, _LOCKED_, _MSG_) \
	(syn_lock_object_t){_INTERNAL_, _LOCKED_, _MSG_, 0}

#define SYNC_CLEANUP(_X_) __attribute__((unused, cleanup(_X_)))

// Every lock comes in one of two kinds, and the kind is part of the contract:
//
//   sleepable  long critical sections that do file I/O or allocate memory.
//              May sleep: only from task context, never from interrupts.
//              Kernel: struct mutex.
//   atomic     short critical sections on memory only. Never sleeps: usable
//              from any context, including softirq and hardirq.
//              Kernel: raw_spinlock_t with interrupts disabled.
//
// User space uses pthread mutexes for both kinds. In the kernel the kernel's
// own checkers (DEBUG_ATOMIC_SLEEP, lockdep) report a sleepable lock taken in
// atomic context, or anything sleeping under an atomic lock.

/// global lock, sleepable: tracebuffer registry, init and deinit
syn_lock_object_t sync_global_lock_get(void);
void syn_global_lock_release(syn_lock_object_t *const lock) __attribute__((nonnull));

#define SYNC_GLOBAL_LOCK(_NAME_) \
	syn_lock_object_t _NAME_ SYNC_CLEANUP(syn_global_lock_release) = sync_global_lock_get()

/// global lock, atomic: one-time initialization reached from tracepoints
syn_lock_object_t sync_global_atomic_lock_get(void);
void sync_global_atomic_lock_release(syn_lock_object_t *const lock) __attribute__((nonnull));

#define SYNC_GLOBAL_ATOMIC_LOCK(_NAME_)                                      \
	syn_lock_object_t _NAME_ SYNC_CLEANUP(sync_global_atomic_lock_release) = \
		sync_global_atomic_lock_get()

// mutex for inter process and thread synchronization via mmapped space
struct __attribute__((__packed__, aligned(8))) sync_mutex_t {
	unsigned char _internal[64];
};
typedef struct sync_mutex_t sync_mutex_t;
void sync_memory_mutex_init(sync_mutex_t *const);

/// memory mutex, atomic: ringbuffer updates from tracepoints
syn_lock_object_t sync_memory_mutex_get(sync_mutex_t *const);
void sync_memory_mutex_release(syn_lock_object_t *const lock) __attribute__((nonnull));

#define SYNC_MEMORY_LOCK(_NAME_, _PTR_) \
	syn_lock_object_t _NAME_ SYNC_CLEANUP(sync_memory_mutex_release) = sync_memory_mutex_get(_PTR_)

/// memory mutex, sleepable: stack updates, which write the file
syn_lock_object_t sync_memory_mutex_get_sleepable(sync_mutex_t *const);
void sync_memory_mutex_release_sleepable(syn_lock_object_t *const lock) __attribute__((nonnull));

#define SYNC_MEMORY_LOCK_SLEEPABLE(_NAME_, _PTR_)                                \
	syn_lock_object_t _NAME_ SYNC_CLEANUP(sync_memory_mutex_release_sleepable) = \
		sync_memory_mutex_get_sleepable(_PTR_)

#ifndef __cplusplus
_Static_assert(sizeof(sync_mutex_t) == 64, "sync_mutex_t must have size 64");
#else
static_assert(sizeof(sync_mutex_t) == 64, "sync_mutex_t must have size 64");
#endif

#ifdef __cplusplus
}
#endif
