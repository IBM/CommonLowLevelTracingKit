// Copyright (c) 2024, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#include <linux/module.h>
#include <linux/notifier.h>

#include "CommonLowLevelTracingKit/tracing/tracing.h"
#include "abstraction/kernel.h"

// resolved once at load, see file_root_init()
static char *tracing_path = "/tmp/";
module_param(tracing_path, charp, 0000);
MODULE_PARM_DESC(tracing_path, "path where to write the traces");

static uint entry_buffer_size = 4096;
module_param(entry_buffer_size, uint, 0444);
MODULE_PARM_DESC(entry_buffer_size,
				 "bytes per CPU and context level for building big trace entries (default 4096); "
				 "bigger entries are dropped in atomic context");

// Registration of a traced module's tracebuffers/tracepoints runs from a C
// constructor injected into that module (see _kernel_tracing.h). The kernel
// only calls module constructors when CONFIG_CONSTRUCTORS is enabled, which is
// off in most production kernels - so on those the constructor never fires and
// tracing silently does nothing.
//
// A module notifier does the same work on any kernel and needs no cooperation
// from the traced module: the kernel calls it as each module is (un)loaded.
// Both paths are idempotent, so on a CONFIG_CONSTRUCTORS kernel the constructor
// and the notifier simply agree.
void _clltk_init_tracing_for_this_module(const struct mod_kallsyms *);
void _clltk_deinit_tracing_for_this_module(const struct mod_kallsyms *);

static int clltk_module_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	struct module *const mod = data;
	(void)nb;
	// mod->kallsyms is RCU protected because the kernel switches it to the
	// core symbol table once the module is live. Here it is stable: while
	// COMING the switch has not happened yet, while GOING it is long done,
	// and both run in the thread that loads or unloads the module.
	const struct mod_kallsyms *const kallsyms = rcu_dereference_protected(mod->kallsyms, true);
	switch (action) {
	case MODULE_STATE_COMING: // linked, before the module runs its own init
		_clltk_init_tracing_for_this_module(kallsyms);
		break;
	case MODULE_STATE_GOING: // being removed
		_clltk_deinit_tracing_for_this_module(kallsyms);
		break;
	default:
		break;
	}
	return NOTIFY_OK;
}

static struct notifier_block clltk_module_nb = {
	.notifier_call = clltk_module_notify,
};

static int __init init_clltk_kf(void)
{
	// module init runs in the loading process: resolve the trace directory
	// here, against the filesystem root user space sees. Tracebuffers may
	// later be created from kernel threads, which cannot resolve it.
	sync_init();
	if (entry_buffer_size > U16_MAX)
		entry_buffer_size = U16_MAX; // the biggest possible trace entry
	int rc = memory_init(entry_buffer_size);
	if (rc != 0)
		return rc;
	rc = file_root_init(tracing_path);
	if (rc != 0) {
		memory_release();
		return rc;
	}
	rc = register_module_notifier(&clltk_module_nb);
	if (rc != 0) {
		file_root_release();
		memory_release();
	}
	return rc;
}

static void __exit exit_clltk_kf(void)
{
	unregister_module_notifier(&clltk_module_nb);
	dynamic_release();
	file_release_all();
	file_root_release();
	memory_release();
}

module_init(init_clltk_kf);
module_exit(exit_clltk_kf);
MODULE_LICENSE("Dual BSD/GPL");
MODULE_DESCRIPTION("Common Low Level Tracing Kit (CLLTK) kernel tracing module");
