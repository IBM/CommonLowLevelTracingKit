// Copyright (c) 2026, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#pragma once

/// Kernel-only parts of the abstraction layer, used by the module entry code.

#include <linux/hardirq.h>
#include <linux/irqflags.h>
#include <linux/preempt.h>
#include <linux/types.h>

/// True if the caller may sleep (allocate with GFP_KERNEL, take a mutex, do
/// file I/O). Without CONFIG_PREEMPT_COUNT the kernel cannot see held
/// spinlocks, so there this only rules out interrupts and disabled interrupts;
/// functions that may sleep also call might_sleep(), so debug kernels report a
/// caller in atomic context.
static inline bool context_may_sleep(void)
{
#ifdef CONFIG_PREEMPT_COUNT
	return preemptible() && in_task();
#else
	return in_task() && !irqs_disabled();
#endif
}

/// Allocate the per-CPU entry buffers (memory_entry_buffer_get). Called in
/// module init; returns 0 or -ENOMEM.
int memory_init(size_t entry_buffer_size);
void memory_release(void);

/// Initialize the lock tables. Called first in module init.
void sync_init(void);

/// Resolve the directory for trace files once, at module load.
///
/// Must run in the context of the loading process (module init): a path is
/// resolved against the filesystem root of the calling task, and kernel
/// threads, workqueues and interrupts do not see the root of user space. All
/// trace files are later opened relative to the directory resolved here, so
/// tracebuffers can be created from any task.
///
/// @return 0 or a negative errno (the directory does not exist)
int file_root_init(const char *directory);

/// Release the directory resolved by file_root_init(), at module unload.
void file_root_release(void);

/// Close every trace file still open, at module unload (after all users are
/// gone; normally none is left).
void file_release_all(void);

/// Release all dynamic tracebuffers at module unload (dynamic.c).
void dynamic_release(void);
