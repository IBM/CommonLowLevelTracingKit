// Copyright (c) 2026, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

/// KUnit suites for the kernel-only code of clltk_kernel_tracing.ko.
///
/// Built INTO the module, only when the module is built with CLLTK_KUNIT=1, so
/// the tests can reach the kernel abstraction (sync, file) and the module
/// registration (initialization.c) directly. Release builds do not contain
/// this file.
///
/// These tests define no rules of their own: they drive the code through the
/// paths and contexts it is used in, and the kernel's own checkers
/// (lockdep, DEBUG_ATOMIC_SLEEP, KASAN, kmemleak, ...) report violations.

#if defined(__CHECKER__) // sparse/smatch: no __has_include; they check against current kernels
#include <kunit/run-in-irq-context.h>
#elif __has_include(<kunit/run-in-irq-context.h>)
#include <kunit/run-in-irq-context.h>
#else
#include "kunit_irq_compat.h" // kernels before 6.18 (tests/kunit)
#endif
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/elf.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>

#include "CommonLowLevelTracingKit/tracing/tracing.h"
#include "abstraction/error.h"
#include "abstraction/file.h"
#include "abstraction/sync.h"

void _clltk_init_tracing_for_this_module(const struct mod_kallsyms *const allsyms);
void _clltk_deinit_tracing_for_this_module(const struct mod_kallsyms *const allsyms);

// must match the layout used by _kernel_tracing.h
typedef struct {
	_clltk_tracebuffer_handler_t *const tracebuffer;
	bool added_to_elf;
	uint64_t in_section_offset;
	const struct {
		const void *const ptr;
		const size_t size;
	} meta;
} test_meta_proxy_t;

// ---------------------------------------------------------------------------
// clltk_sync: the lock abstraction in every context it is used in
// ---------------------------------------------------------------------------

static void sync_global_lock_process_context(struct kunit *test)
{
	SYNC_GLOBAL_LOCK(lock);
	KUNIT_EXPECT_TRUE(test, lock.locked);
}

static void sync_memory_mutex_process_context(struct kunit *test)
{
	sync_mutex_t *const mutex = kunit_kzalloc(test, sizeof(*mutex), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mutex);
	sync_memory_mutex_init(mutex);
	{
		SYNC_MEMORY_LOCK(lock, mutex);
		KUNIT_EXPECT_TRUE(test, lock.locked);
	}
	// lock again: catches a release that does not release
	{
		SYNC_MEMORY_LOCK(lock, mutex);
		KUNIT_EXPECT_TRUE(test, lock.locked);
	}
}

struct memory_mutex_irq_state {
	sync_mutex_t mutex;
	uint64_t protected_counter; // only touched under the mutex
	atomic64_t shadow_counter;
};

static bool memory_mutex_irq_func(void *data)
{
	struct memory_mutex_irq_state *const state = data;
	SYNC_MEMORY_LOCK(lock, &state->mutex);
	if (!lock.locked)
		return false;
	state->protected_counter++;
	atomic64_inc(&state->shadow_counter);
	return true;
}

/// The ringbuffer and stack mutexes are taken from tracepoints, which may run
/// in task, softirq and hardirq context, interleaved on one CPU.
static void sync_memory_mutex_all_contexts(struct kunit *test)
{
	struct memory_mutex_irq_state *const state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, state);
	sync_memory_mutex_init(&state->mutex);
	kunit_run_irq_test(test, memory_mutex_irq_func, 50000, state);
	KUNIT_EXPECT_EQ(test, state->protected_counter,
					(uint64_t)atomic64_read(&state->shadow_counter));
}

struct global_atomic_irq_state {
	uint64_t protected_counter; // only touched under the atomic global lock
	atomic64_t shadow_counter;
};

static bool global_atomic_irq_func(void *data)
{
	struct global_atomic_irq_state *const state = data;
	SYNC_GLOBAL_ATOMIC_LOCK(lock);
	if (!lock.locked)
		return false;
	state->protected_counter++;
	atomic64_inc(&state->shadow_counter);
	return true;
}

/// The atomic global lock guards one-time init reached from tracepoints.
static void sync_global_atomic_lock_all_contexts(struct kunit *test)
{
	struct global_atomic_irq_state *const state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, state);
	kunit_run_irq_test(test, global_atomic_irq_func, 50000, state);
	KUNIT_EXPECT_EQ(test, state->protected_counter,
					(uint64_t)atomic64_read(&state->shadow_counter));
}

/// The sleepable memory lock guards stack updates, which allocate and write
/// the file while holding it.
static void sync_memory_mutex_sleepable_process_context(struct kunit *test)
{
	sync_mutex_t *const mutex = kunit_kzalloc(test, sizeof(*mutex), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, mutex);
	sync_memory_mutex_init(mutex);
	{
		SYNC_MEMORY_LOCK_SLEEPABLE(lock, mutex);
		KUNIT_EXPECT_TRUE(test, lock.locked);
		void *const allocated = kmalloc(64, GFP_KERNEL); // may sleep: allowed here
		kfree(allocated);
	}
	{
		SYNC_MEMORY_LOCK_SLEEPABLE(lock, mutex);
		KUNIT_EXPECT_TRUE(test, lock.locked);
	}
}

static struct kunit_case clltk_sync_cases[] = {
	KUNIT_CASE(sync_global_lock_process_context),
	KUNIT_CASE(sync_memory_mutex_process_context),
	KUNIT_CASE(sync_memory_mutex_all_contexts),
	KUNIT_CASE(sync_global_atomic_lock_all_contexts),
	KUNIT_CASE(sync_memory_mutex_sleepable_process_context),
	{},
};

static struct kunit_suite clltk_sync_suite = {
	.name = "clltk_sync",
	.test_cases = clltk_sync_cases,
};

// ---------------------------------------------------------------------------
// clltk_file: the VFS backed file abstraction
// ---------------------------------------------------------------------------

static void file_try_get_missing_returns_null(struct kunit *test)
{
	file_t *const file = file_try_get("clltk_kunit_file_does_not_exist");
	KUNIT_EXPECT_NULL(test, file);
}

static void file_create_write_read_reopen(struct kunit *test)
{
	static const char name[] = "clltk_kunit_file_roundtrip";
	static const char pattern[] = "clltk kunit file roundtrip pattern";
	char readback[sizeof(pattern)] = {0};

	file_t *temp = file_create_temp(name, 3000);
	KUNIT_ASSERT_NOT_NULL(test, temp);
	file_t *file = file_temp_to_final(&temp);
	KUNIT_ASSERT_NOT_NULL(test, file);

	// size is page aligned
	KUNIT_EXPECT_EQ(test, file_get_size(file) % PAGE_SIZE, 0);
	KUNIT_EXPECT_GE(test, file_get_size(file), (size_t)3000);
	KUNIT_EXPECT_EQ(test, file_mmap_size(file), file_get_size(file));

	KUNIT_EXPECT_EQ(test, file_pwrite(file, pattern, sizeof(pattern), 100), sizeof(pattern));
	KUNIT_EXPECT_EQ(test, file_pread(file, readback, sizeof(readback), 100), sizeof(pattern));
	KUNIT_EXPECT_MEMEQ(test, readback, pattern, sizeof(pattern));

	// writes through the file must be visible through the mapping
	const char *const mapped = file_mmap_ptr(file);
	KUNIT_ASSERT_NOT_NULL(test, mapped);
	KUNIT_EXPECT_MEMEQ(test, &mapped[100], pattern, sizeof(pattern));

	// an already open file is returned again
	file_t *again = file_try_get(name);
	KUNIT_EXPECT_PTR_EQ(test, again, file);

	file_drop(&again);
	file_drop(&file);
}

static struct kunit_case clltk_file_cases[] = {
	KUNIT_CASE(file_try_get_missing_returns_null),
	KUNIT_CASE(file_create_write_read_reopen),
	{},
};

static struct kunit_suite clltk_file_suite = {
	.name = "clltk_file",
	.test_cases = clltk_file_cases,
};

// ---------------------------------------------------------------------------
// clltk_init: module registration from a module's symbol table
// ---------------------------------------------------------------------------

/// A fake module symbol table, as the module notifier/constructor sees it.
struct fake_kallsyms {
	struct mod_kallsyms kallsyms;
	Elf_Sym symtab[8];
	char strtab[256];
	size_t strtab_used;
};

static void fake_add_symbol(struct fake_kallsyms *fake, const char *name, const void *ptr)
{
	const size_t len = strlen(name) + 1;
	Elf_Sym *const sym = &fake->symtab[fake->kallsyms.num_symtab++];
	BUG_ON(fake->kallsyms.num_symtab > ARRAY_SIZE(fake->symtab));
	BUG_ON(fake->strtab_used + len > sizeof(fake->strtab));
	memcpy(&fake->strtab[fake->strtab_used], name, len);
	sym->st_name = fake->strtab_used;
	sym->st_value = (unsigned long)ptr;
	fake->strtab_used += len;
}

static struct fake_kallsyms *fake_create(struct kunit *test)
{
	struct fake_kallsyms *const fake = kunit_kzalloc(test, sizeof(*fake), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fake);
	fake->kallsyms.symtab = fake->symtab;
	fake->kallsyms.strtab = fake->strtab;
	fake->strtab_used = 1; // index 0 is the empty name
	return fake;
}

static const char init_meta_a[] = "{clltk-kunit-meta-a}";
static const char init_meta_b[] = "{clltk-kunit-meta-b-longer}";

static void init_registers_tracebuffer_and_tracepoints(struct kunit *test)
{
	static _clltk_tracebuffer_handler_t tb = {
		{"clltk_kunit_init", 4096}, {NULL, NULL}, {NULL, _clltk_file_offset_unset}};
	static test_meta_proxy_t tp_a = {
		&tb, false, _clltk_file_offset_unset, {init_meta_a, sizeof(init_meta_a)}};
	static test_meta_proxy_t tp_b = {
		&tb, false, _clltk_file_offset_unset, {init_meta_b, sizeof(init_meta_b)}};

	struct fake_kallsyms *const fake = fake_create(test);
	fake_add_symbol(fake, "_clltktb_clltk_kunit_init", &tb);
	// the two ways compilers name a function-local static
	fake_add_symbol(fake, "_clltktp.17", &tp_a);			  // gcc
	fake_add_symbol(fake, "some_function._clltktp.3", &tp_b); // clang
	fake_add_symbol(fake, "unrelated_symbol", NULL);

	_clltk_init_tracing_for_this_module(&fake->kallsyms);

	KUNIT_EXPECT_NOT_NULL(test, tb.runtime.tracebuffer);
	KUNIT_EXPECT_TRUE(test, _CLLTK_FILE_OFFSET_IS_STATIC(tb.runtime.file_offset));
	KUNIT_EXPECT_TRUE(test, tp_a.added_to_elf);
	KUNIT_EXPECT_TRUE(test, tp_b.added_to_elf);
	// both metas share one section: a first, b directly behind it
	KUNIT_EXPECT_EQ(test, tp_a.in_section_offset, 0);
	KUNIT_EXPECT_EQ(test, tp_b.in_section_offset, sizeof(init_meta_a));

	// a second registration (constructor AND notifier on CONFIG_CONSTRUCTORS
	// kernels) must change nothing
	const _clltk_file_offset_t offset = tb.runtime.file_offset;
	_clltk_init_tracing_for_this_module(&fake->kallsyms);
	KUNIT_EXPECT_EQ(test, tb.runtime.file_offset, offset);
	KUNIT_EXPECT_EQ(test, tp_b.in_section_offset, sizeof(init_meta_a));

	_clltk_deinit_tracing_for_this_module(&fake->kallsyms);
	KUNIT_EXPECT_NULL(test, tb.runtime.tracebuffer);
}

/// A module may define a tracebuffer without any tracepoint of its own.
static void init_tracebuffer_without_tracepoints(struct kunit *test)
{
	static _clltk_tracebuffer_handler_t tb = {
		{"clltk_kunit_init_empty", 4096}, {NULL, NULL}, {NULL, _clltk_file_offset_unset}};

	struct fake_kallsyms *const fake = fake_create(test);
	// defined inside a function, as clang names it
	fake_add_symbol(fake, "some_function._clltktb_clltk_kunit_init_empty", &tb);

	_clltk_init_tracing_for_this_module(&fake->kallsyms);
	KUNIT_EXPECT_NOT_NULL(test, tb.runtime.tracebuffer);
	_clltk_deinit_tracing_for_this_module(&fake->kallsyms);
}

static void init_module_without_clltk_symbols(struct kunit *test)
{
	struct fake_kallsyms *const fake = fake_create(test);
	fake_add_symbol(fake, "some_function", NULL);
	fake_add_symbol(fake, "_clltk", NULL); // shorter than the 8 byte prefix
	_clltk_init_tracing_for_this_module(&fake->kallsyms);
	_clltk_deinit_tracing_for_this_module(&fake->kallsyms);
}

static struct kunit_case clltk_init_cases[] = {
	KUNIT_CASE(init_registers_tracebuffer_and_tracepoints),
	KUNIT_CASE(init_tracebuffer_without_tracepoints),
	KUNIT_CASE(init_module_without_clltk_symbols),
	{},
};

static struct kunit_suite clltk_init_suite = {
	.name = "clltk_init",
	.test_cases = clltk_init_cases,
};

// ---------------------------------------------------------------------------
// clltk_dynamic: runtime tracebuffer API. Not exported to other kernel modules
// (no EXPORT_SYMBOL), so it is tested from inside the module.
// ---------------------------------------------------------------------------

static void dynamic_create_trace_clear(struct kunit *test)
{
	static const char name[] = "clltk_kunit_internal_dyn";
	clltk_dynamic_tracebuffer_creation(name, 64 * 1024);
	// creating an existing tracebuffer again must be harmless
	clltk_dynamic_tracebuffer_creation(name, 64 * 1024);
	CLLTK_DYN_TRACEPOINT(name, "dynamic %d", 1);
	clltk_dynamic_tracebuffer_clear(name);
	// clearing a tracebuffer that does not exist must be harmless
	clltk_dynamic_tracebuffer_clear("clltk_kunit_internal_dyn_missing");
	KUNIT_SUCCEED(test);
}

static struct kunit_case clltk_dynamic_cases[] = {
	KUNIT_CASE(dynamic_create_trace_clear),
	{},
};

static struct kunit_suite clltk_dynamic_suite = {
	.name = "clltk_dynamic",
	.test_cases = clltk_dynamic_cases,
};

// ---------------------------------------------------------------------------
// clltk_error: overriding the handler for unrecoverable errors
// ---------------------------------------------------------------------------

/// kernel_test_report.py ignores kernel log lines carrying this marker
#define EXPECTED_IN_TEST "[expected in test]"

static struct {
	struct completion done;
	char message[512];
} handled;

static void recording_handler(const char *message)
{
	strscpy(handled.message, message, sizeof(handled.message));
	// a handler must not return: end the thread that hit the error
	kthread_complete_and_exit(&handled.done, 0);
}

static int trigger_unrecoverable_error(void *data)
{
	(void)data;
	ERROR_AND_EXIT("unrecoverable error %d " EXPECTED_IN_TEST, 42);
}

static void error_registered_handler_is_called(struct kunit *test)
{
	init_completion(&handled.done);
	handled.message[0] = '\0';
	clltk_set_unrecoverable_error_handler(recording_handler);

	struct task_struct *const task =
		kthread_run(trigger_unrecoverable_error, NULL, "clltk_kunit_error");
	KUNIT_ASSERT_FALSE(test, IS_ERR(task));
	const unsigned long left = wait_for_completion_timeout(&handled.done, 10 * HZ);
	clltk_set_unrecoverable_error_handler(NULL);

	KUNIT_ASSERT_GT_MSG(test, left, 0UL, "handler was not called");
	KUNIT_EXPECT_NOT_NULL(test, strstr(handled.message, "unrecoverable error 42"));
}

static struct kunit_case clltk_error_cases[] = {
	KUNIT_CASE(error_registered_handler_is_called),
	{},
};

static struct kunit_suite clltk_error_suite = {
	.name = "clltk_error",
	.test_cases = clltk_error_cases,
};

kunit_test_suites(&clltk_sync_suite, &clltk_file_suite, &clltk_init_suite, &clltk_dynamic_suite,
				  &clltk_error_suite);
