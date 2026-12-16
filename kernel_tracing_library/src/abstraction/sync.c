// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include "abstraction/sync.h"
#include <linux/irqflags.h>
#include <linux/mutex.h>
#include <linux/preempt.h>
#include <linux/spinlock.h>

// Memory mutexes live in mmapped, shared memory and are taken from tracepoints, which can fire from
// any context, so they must never sleep. spinlock_t grows beyond sync_mutex_t (64 bytes) with
// CONFIG_DEBUG_SPINLOCK / lockdep, hence the plain arch_spinlock_t.
struct save_lock {
	arch_spinlock_t lock;
	unsigned long flags;
};
static_assert(sizeof(sync_mutex_t) >= sizeof(struct save_lock),
			  "struct save_lock must not exceed sync_mutex_t");

// The global lock is held during tracebuffer init/deinit, which opens files and therefore sleeps,
// so it is a mutex and must only be taken from process context.
static struct {
	struct mutex global_lock;
} context = {
	.global_lock = __MUTEX_INITIALIZER(context.global_lock),
};

static inline void save_lock_acquire(struct save_lock *const lock)
{
	unsigned long flags;
	local_irq_save(flags);
	preempt_disable();
	arch_spin_lock(&lock->lock);
	lock->flags = flags;
}

static inline void save_lock_release(struct save_lock *const lock)
{
	const unsigned long flags = lock->flags;
	arch_spin_unlock(&lock->lock);
	preempt_enable();
	local_irq_restore(flags);
}

syn_lock_object_t sync_global_lock_get(void)
{
	mutex_lock(&context.global_lock);
	return (syn_lock_object_t){&context.global_lock, true, ""};
}

void syn_global_lock_release(syn_lock_object_t *const ptr)
{
	struct mutex *lock = (struct mutex *)ptr->internal;
	mutex_unlock(lock);
}

void sync_memory_mutex_init(sync_mutex_t *const ptr)
{
	struct save_lock *lock = (struct save_lock *)ptr;
	lock->lock = (arch_spinlock_t)__ARCH_SPIN_LOCK_UNLOCKED;
	lock->flags = 0;
}

syn_lock_object_t sync_memory_mutex_get(sync_mutex_t *const ptr)
{
	struct save_lock *lock = (struct save_lock *)ptr;
	save_lock_acquire(lock);
	return (syn_lock_object_t){lock, true, ""};
}

void sync_memory_mutex_release(syn_lock_object_t *const ptr)
{
	struct save_lock *lock = (struct save_lock *)ptr->internal;
	save_lock_release(lock);
}
