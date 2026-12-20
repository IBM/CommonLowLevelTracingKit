// Copyright (c) 2026, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

// kernel log messages carry the module name (errors carry "CommonLowLevelTracingKit:")
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

/// Dynamic tracebuffers in the kernel.
///
/// User space opens and closes a dynamic tracebuffer on every
/// CLLTK_DYN_TRACEPOINT. In the kernel that is not possible: a dynamic
/// tracepoint may run in any context, and opening a tracebuffer takes the
/// global mutex and does file I/O. So the kernel keeps every dynamic tracebuffer
/// open in a table from first use until module unload. Looking a buffer up only
/// takes the atomic global lock; creating one needs a caller that may sleep.
/// In atomic context an entry for a tracebuffer that does not exist yet is
/// dropped - create it beforehand with clltk_dynamic_tracebuffer_creation().

#include <linux/atomic.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "CommonLowLevelTracingKit/tracing/tracing.h"
#include "abstraction/kernel.h"
#include "abstraction/sync.h"
#include "tracebuffer.h"

#define DYNAMIC_SLOTS 64
#define DYNAMIC_DEFAULT_SIZE (10 * 1024)

static _clltk_tracebuffer_handler_t *slots[DYNAMIC_SLOTS];
static unsigned int slot_count; // only grows until dynamic_release
static atomic64_t dropped = ATOMIC64_INIT(0);

/// Find an open dynamic tracebuffer; any context. Handlers stay valid until
/// module unload, so the result can be used after the lock is released.
static _clltk_tracebuffer_handler_t *lookup(const char *name)
{
	SYNC_GLOBAL_ATOMIC_LOCK(lock);
	if (!lock.locked)
		return NULL;
	for (unsigned int i = 0; i < slot_count; i++) {
		if (strcmp(slots[i]->definition.name, name) == 0)
			return slots[i];
	}
	return NULL;
}

static void handler_free(_clltk_tracebuffer_handler_t *handler)
{
	kfree(handler->definition.name);
	kfree(handler);
}

/// Open a dynamic tracebuffer and add it to the table. May sleep.
static _clltk_tracebuffer_handler_t *create(const char *name, size_t size)
{
	might_sleep();
	char *const name_copy = kstrdup(name, GFP_KERNEL);
	_clltk_tracebuffer_handler_t *const handler = kzalloc(sizeof(*handler), GFP_KERNEL);
	if (name_copy == NULL || handler == NULL) {
		kfree(name_copy);
		kfree(handler);
		return NULL;
	}
	const _clltk_tracebuffer_handler_t init = {{name_copy, size}, {NULL, NULL}, {NULL, 0}};
	memcpy(handler, &init, sizeof(init));
	if (!_clltk_tracebuffer_init(handler)) {
		handler_free(handler);
		return NULL;
	}

	_clltk_tracebuffer_handler_t *existing = NULL;
	bool added = false;
	{
		SYNC_GLOBAL_ATOMIC_LOCK(lock);
		for (unsigned int i = 0; i < slot_count && existing == NULL; i++) {
			if (strcmp(slots[i]->definition.name, name) == 0)
				existing = slots[i];
		}
		if (existing == NULL && slot_count < DYNAMIC_SLOTS) {
			slots[slot_count] = handler;
			slot_count++;
			added = true;
		}
	}
	if (added)
		return handler;

	// another task created it first, or the table is full
	_clltk_tracebuffer_deinit(handler);
	handler_free(handler);
	if (existing == NULL)
		pr_warn_once("more than %d dynamic tracebuffers, \"%s\" not created\n", DYNAMIC_SLOTS,
					 name);
	return existing;
}

void dynamic_tracebuffer_prepare(const char *name)
{
	// before the entry is built: a per-CPU entry buffer holds off preemption,
	// and creating a tracebuffer sleeps
	if (lookup(name) == NULL && context_may_sleep())
		create(name, DYNAMIC_DEFAULT_SIZE);
}

void dynamic_add_to_ringbuffer(const char *name, const void *entry, size_t size)
{
	// only looks up: dynamic_tracebuffer_prepare created the tracebuffer if
	// the caller may sleep
	_clltk_tracebuffer_handler_t *const handler = lookup(name);
	if (handler == NULL) {
		atomic64_inc(&dropped);
		pr_warn_once("dynamic tracebuffer \"%s\" does not exist and cannot be "
					 "created in atomic context; entry dropped\n",
					 name);
		return;
	}
	add_to_ringbuffer(handler, entry, size);
}

void clltk_dynamic_tracebuffer_creation(const char *buffer_name, size_t size)
{
	if (lookup(buffer_name) == NULL)
		create(buffer_name, size);
}
EXPORT_SYMBOL(clltk_dynamic_tracebuffer_creation);

void dynamic_release(void)
{
	unsigned int count;
	{
		SYNC_GLOBAL_ATOMIC_LOCK(lock);
		count = slot_count;
		slot_count = 0;
	}
	for (unsigned int i = 0; i < count; i++) {
		_clltk_tracebuffer_deinit(slots[i]);
		handler_free(slots[i]);
		slots[i] = NULL;
	}
	const s64 lost = atomic64_read(&dropped);
	if (lost > 0)
		pr_info("%lld dynamic tracepoint entries dropped in atomic context\n", lost);
}
