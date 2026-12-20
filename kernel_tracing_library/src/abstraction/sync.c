// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include "abstraction/sync.h"
#include "kernel.h"

#include <linux/hardirq.h>
#include <linux/hash.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/string.h>

// Lock kinds (see abstraction/sync.h):
//   sleepable -> struct mutex: task context only, may sleep
//   atomic    -> raw_spinlock_t with interrupts disabled: any context, never
//                sleeps, also correct on PREEMPT_RT (spinlock_t sleeps there)
//
// User space keeps its memory mutexes inside the mmapped trace file, so other
// processes can lock them. Kernel trace files are written by this module only,
// so the kernel keeps all lock state in kernel memory: the sync_mutex_t in the
// file only identifies the lock. Nothing a user can write to the file can
// corrupt a lock that is held with interrupts disabled, lock state does not
// depend on the size of spinlock_t (lockdep makes it bigger than the 64 bytes
// of sync_mutex_t), and lockdep sees every lock.
//
// The address of the sync_mutex_t selects one lock from a fixed table (lock
// striping), so no allocation is needed and any context can take it. Two trace
// files may share a stripe; that costs parallelism, not correctness, because no
// code path holds two memory locks of the same kind at once.

#define STRIPE_BITS 6
#define STRIPES (1u << STRIPE_BITS)

static DEFINE_MUTEX(global_lock);
static DEFINE_RAW_SPINLOCK(global_atomic_lock);
static raw_spinlock_t atomic_stripes[STRIPES];
static struct mutex sleepable_stripes[STRIPES];

void sync_init(void)
{
	for (unsigned int i = 0; i < STRIPES; i++) {
		raw_spin_lock_init(&atomic_stripes[i]);
		mutex_init(&sleepable_stripes[i]);
	}
}

static unsigned int stripe_of(const sync_mutex_t *const ptr)
{
	return hash_ptr(ptr, STRIPE_BITS);
}

/// Take a raw spinlock with interrupts disabled. In NMI context only try: the
/// NMI may have interrupted the holder on this CPU, and waiting would never end.
static syn_lock_object_t atomic_lock(raw_spinlock_t *const lock)
{
	syn_lock_object_t object = {.internal = lock, .locked = false, .error_msg = NULL};
	if (unlikely(in_nmi())) {
		if (!raw_spin_trylock_irqsave(lock, object.irq_flags))
			return object; // dropped on purpose, error_msg stays NULL
	} else {
		raw_spin_lock_irqsave(lock, object.irq_flags);
	}
	object.locked = true;
	object.error_msg = "";
	return object;
}

static void atomic_unlock(syn_lock_object_t *const object)
{
	if (!object->locked)
		return;
	raw_spin_unlock_irqrestore((raw_spinlock_t *)object->internal, object->irq_flags);
	object->locked = false;
}

syn_lock_object_t sync_global_lock_get(void)
{
	mutex_lock(&global_lock);
	return (syn_lock_object_t){&global_lock, true, "", 0};
}

void syn_global_lock_release(syn_lock_object_t *const ptr)
{
	if (!ptr->locked)
		return;
	mutex_unlock((struct mutex *)ptr->internal);
	ptr->locked = false;
}

syn_lock_object_t sync_global_atomic_lock_get(void)
{
	return atomic_lock(&global_atomic_lock);
}

void sync_global_atomic_lock_release(syn_lock_object_t *const ptr)
{
	atomic_unlock(ptr);
}

void sync_memory_mutex_init(sync_mutex_t *const ptr)
{
	// no lock state lives in the file, see above
	memset(ptr, 0, sizeof(*ptr));
}

syn_lock_object_t sync_memory_mutex_get(sync_mutex_t *const ptr)
{
	return atomic_lock(&atomic_stripes[stripe_of(ptr)]);
}

void sync_memory_mutex_release(syn_lock_object_t *const ptr)
{
	atomic_unlock(ptr);
}

syn_lock_object_t sync_memory_mutex_get_sleepable(sync_mutex_t *const ptr)
{
	struct mutex *const lock = &sleepable_stripes[stripe_of(ptr)];
	mutex_lock(lock);
	return (syn_lock_object_t){lock, true, "", 0};
}

void sync_memory_mutex_release_sleepable(syn_lock_object_t *const ptr)
{
	if (!ptr->locked)
		return;
	mutex_unlock((struct mutex *)ptr->internal);
	ptr->locked = false;
}
