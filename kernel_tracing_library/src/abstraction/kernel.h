// Copyright (c) 2026, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#pragma once

/// Kernel-only parts of the abstraction layer, used by the module entry code.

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
