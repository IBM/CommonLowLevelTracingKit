// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

// kernel log messages carry the module name (errors carry "CommonLowLevelTracingKit:")
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include "abstraction/memory.h"
#include "abstraction/error.h"
#include "kernel.h"

#include <linux/kernel.h>
#include <linux/percpu.h>
#include <linux/slab.h>
#include <linux/types.h>

void *memcpy_and_flush(void *dest, const void *src, size_t count)
{
	void *restult_dest;
	restult_dest = memcpy(dest, src, count);

#ifdef __aarch64__
	for (uintptr_t ptr = (uintptr_t)dest; ptr < ((uintptr_t)dest + count); ptr += 64) {
		__asm__ volatile("dc cvac, %0" : : "r"(ptr) : "memory");
	}
	__asm__ volatile("dsb ish" : : : "memory");
	__asm__ volatile("isb" : : : "memory");
#else
	(void)(uintptr_t)0; // prevent the removal of header for uintptr_t
#endif
	return restult_dest;
}

// The heap functions are used by registration and stack updates only, which
// run in task context: GFP_KERNEL is right, and a failed allocation is fatal,
// as in user space (the header promises non-NULL).
void *memory_heap_allocation(size_t size)
{
	might_sleep();
	void *const ptr = kzalloc(size, GFP_KERNEL);
	if (ptr == NULL)
		ERROR_AND_EXIT("memory_heap_allocation of %zu bytes failed", size);
	return ptr;
}

void *memory_heap_realloc(void *old_ptr, size_t new_size)
{
	might_sleep();
	void *const ptr = krealloc(old_ptr, new_size, GFP_KERNEL);
	if (ptr == NULL && new_size > 0)
		ERROR_AND_EXIT("memory_heap_realloc to %zu bytes failed", new_size);
	return ptr;
}

void memory_heap_free(const void *ptr)
{
	kfree(ptr);
}

size_t memory_get_page_size(void)
{
	return PAGE_SIZE;
}

// Entry buffers: tracepoints run in any context, where allocating is not
// allowed (in hard interrupts not even with GFP_ATOMIC on PREEMPT_RT). Each CPU
// has one preallocated buffer per context level - task, softirq, hardirq, NMI -
// because a higher level can interrupt a lower one on the same CPU, but never
// itself. Preemption stays disabled while a buffer is in use, so the task that
// holds a CPU's task-level buffer cannot migrate or be replaced.

enum { LEVEL_TASK, LEVEL_SOFTIRQ, LEVEL_HARDIRQ, LEVEL_NMI, LEVELS };

struct entry_buffers {
	void *buffer[LEVELS];
	bool in_use[LEVELS];
};

static DEFINE_PER_CPU(struct entry_buffers, entry_buffers);
static size_t entry_buffer_size;

static unsigned int context_level(void)
{
	if (in_nmi())
		return LEVEL_NMI;
	if (in_hardirq())
		return LEVEL_HARDIRQ;
	if (in_serving_softirq())
		return LEVEL_SOFTIRQ;
	return LEVEL_TASK;
}

int memory_init(size_t size)
{
	unsigned int cpu;
	entry_buffer_size = size;
	for_each_possible_cpu(cpu)
	{
		struct entry_buffers *const buffers = per_cpu_ptr(&entry_buffers, cpu);
		for (unsigned int level = 0; level < LEVELS; level++) {
			buffers->buffer[level] = kmalloc_node(size, GFP_KERNEL, cpu_to_node(cpu));
			if (buffers->buffer[level] == NULL) {
				memory_release();
				return -ENOMEM;
			}
		}
	}
	return 0;
}

void memory_release(void)
{
	unsigned int cpu;
	for_each_possible_cpu(cpu)
	{
		struct entry_buffers *const buffers = per_cpu_ptr(&entry_buffers, cpu);
		for (unsigned int level = 0; level < LEVELS; level++) {
			kfree(buffers->buffer[level]);
			buffers->buffer[level] = NULL;
		}
	}
}

void *memory_entry_buffer_get(size_t size)
{
	if (likely(size <= entry_buffer_size)) {
		preempt_disable(); // re-enabled in memory_entry_buffer_put
		struct entry_buffers *const buffers = this_cpu_ptr(&entry_buffers);
		const unsigned int level = context_level();
		if (likely(!buffers->in_use[level] && buffers->buffer[level] != NULL)) {
			buffers->in_use[level] = true;
			return buffers->buffer[level];
		}
		preempt_enable();
	}
	// bigger than the per-CPU buffers: only a caller that may sleep can get one
	if (context_may_sleep())
		return kmalloc(size, GFP_KERNEL);
	pr_warn_once("dropped a %zu byte entry in atomic context; entry_buffer_size is %zu\n", size,
				 entry_buffer_size);
	return NULL;
}

void memory_entry_buffer_put(void *buffer)
{
	// raw_cpu_ptr: a heap buffer comes back with preemption enabled, where
	// this_cpu_ptr is not allowed. Still exact: a per-CPU buffer is returned
	// with preemption disabled (on the CPU it came from), and a heap buffer
	// equals no per-CPU buffer, whichever CPU is compared.
	struct entry_buffers *const buffers = raw_cpu_ptr(&entry_buffers);
	const unsigned int level = context_level();
	if (buffer == buffers->buffer[level]) {
		buffers->in_use[level] = false;
		preempt_enable();
		return;
	}
	kfree(buffer);
}
