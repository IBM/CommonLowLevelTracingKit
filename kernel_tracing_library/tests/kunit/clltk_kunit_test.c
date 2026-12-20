// Copyright (c) 2026, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

/// KUnit suites that use clltk the way a traced kernel module does.
///
/// Every tracepoint kind is executed in every context it may be called from
/// (task, softirq, hardirq, concurrently on all CPUs). The tests check that
/// every call is recorded, by reading the ringbuffer counters back from the
/// trace file. Rule violations (sleeping in atomic context, lock inversions,
/// memory errors, leaks) are reported by the kernel's own checkers in a debug
/// kernel; the test runner scans the kernel log for them.

#if defined(__CHECKER__) // sparse/smatch: no __has_include; they check against current kernels
#include <kunit/run-in-irq-context.h>
#elif __has_include(<kunit/run-in-irq-context.h>)
#include <kunit/run-in-irq-context.h>
#else
#include "../kunit_irq_compat.h" // kernels before 6.18
#endif
#include <kunit/test.h>
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/fs.h>
#include <linux/fs_struct.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "CommonLowLevelTracingKit/tracing/tracing.h"

static char *tracing_path = "/tmp";
module_param(tracing_path, charp, 0444);
MODULE_PARM_DESC(tracing_path, "tracing_path given to clltk_kernel_tracing.ko");

CLLTK_TRACEBUFFER(clltk_kunit_api, 256 * 1024);
CLLTK_TRACEBUFFER(clltk_kunit_wrap, 4096);
CLLTK_TRACEBUFFER(clltk_kunit_ctx, 1024 * 1024);
CLLTK_TRACEBUFFER(clltk_kunit_smp, 1024 * 1024);

#define DYN_BUFFER "clltk_kunit_dyn"

/// Filesystem root of the insmod process, captured at module init. KUnit runs
/// tests in kernel threads, and kernel threads do not resolve paths against
/// the root of user space (on kernels with nullfs they see an empty root), so
/// the tests open trace files relative to this root instead of by plain path.
static struct path test_fs_root;

/// Payload bigger than the stack buffer threshold of the tracepoint path, so
/// the entry is built in heap memory (string > 1 KiB, dump > PAGE_SIZE / 4).
#define LARGE_PAYLOAD_SIZE 2048
static char large_string[LARGE_PAYLOAD_SIZE];

/// Payload bigger than clltk's per-CPU entry buffers (module parameter
/// entry_buffer_size, default 4096): in task context the entry is built in a
/// heap buffer instead.
#define HUGE_PAYLOAD_SIZE 8192
static char huge_string[HUGE_PAYLOAD_SIZE];

// ---------------------------------------------------------------------------
// helpers: read ringbuffer counters back from the trace file
// ---------------------------------------------------------------------------

struct rb_counters {
	u64 wrapped;
	u64 dropped;
	u64 entries;
};

/// file header: offset 32 = ringbuffer section offset.
/// ringbuffer head: wrapped at 80, dropped at 88, entries at 96.
static int read_rb_counters(const char *name, struct rb_counters *out)
{
	char *const path = kasprintf(GFP_KERNEL, "%s/%s.clltk_ktrace", tracing_path, name);
	if (!path)
		return -ENOMEM;
	struct file *const f = file_open_root(&test_fs_root, path, O_RDONLY, 0);
	kfree(path);
	if (IS_ERR(f))
		return PTR_ERR(f);

	u64 rb_offset = 0;
	loff_t pos = 32;
	int rc = 0;
	if (kernel_read(f, &rb_offset, sizeof(rb_offset), &pos) != sizeof(rb_offset)) {
		rc = -EIO;
	} else {
		pos = rb_offset + 80;
		if (kernel_read(f, out, sizeof(*out), &pos) != sizeof(*out))
			rc = -EIO;
	}
	filp_close(f, NULL);
	return rc;
}

static u64 entries_of(struct kunit *test, const char *name)
{
	struct rb_counters c = {0};
	KUNIT_ASSERT_EQ_MSG(test, read_rb_counters(name, &c), 0, "cannot read trace file of %s", name);
	return c.entries;
}

// ---------------------------------------------------------------------------
// one function per tracepoint kind; each records exactly one entry
// ---------------------------------------------------------------------------

static void emit_small(void)
{
	CLLTK_TRACEPOINT(clltk_kunit_ctx, "small %d %u %llx %s", -1, 2u, 0x3ull, "four");
}

static void emit_large_string(void)
{
	CLLTK_TRACEPOINT(clltk_kunit_ctx, "large %s", large_string);
}

static void emit_large_dump(void)
{
	CLLTK_TRACEPOINT_DUMP(clltk_kunit_ctx, "large dump", large_string, LARGE_PAYLOAD_SIZE);
}

static void emit_span(void)
{
	// two entries: begin and end
	const clltk_span_id_t id = CLLTK_SPAN_BEGIN(clltk_kunit_ctx, CLLTK_SPAN_NO_PARENT, "span");
	CLLTK_SPAN_END(clltk_kunit_ctx, id);
}

static void emit_dynamic(void)
{
	CLLTK_DYN_TRACEPOINT(DYN_BUFFER, "dynamic %d", 42);
}

// ---------------------------------------------------------------------------
// clltk_api: every tracepoint kind in task context
// ---------------------------------------------------------------------------

static void api_all_argument_types(struct kunit *test)
{
	const u64 before = entries_of(test, "clltk_kunit_api");
	CLLTK_TRACEPOINT(clltk_kunit_api, "no arguments");
	CLLTK_TRACEPOINT(clltk_kunit_api, "s8 %hhd u8 %hhu", (s8)-8, (u8)8);
	CLLTK_TRACEPOINT(clltk_kunit_api, "s16 %hd u16 %hu", (s16)-16, (u16)16);
	CLLTK_TRACEPOINT(clltk_kunit_api, "s32 %d u32 %u", (s32)-32, (u32)32);
	CLLTK_TRACEPOINT(clltk_kunit_api, "s64 %lld u64 %llu", (s64)-64, (u64)64);
	CLLTK_TRACEPOINT(clltk_kunit_api, "ptr %p", (void *)test);
	CLLTK_TRACEPOINT(clltk_kunit_api, "str %s empty %s", "text", "");
	CLLTK_TRACEPOINT(clltk_kunit_api, "ten %d %d %d %d %d %d %d %d %d %d", 1, 2, 3, 4, 5, 6, 7, 8,
					 9, 10);
	KUNIT_EXPECT_EQ(test, entries_of(test, "clltk_kunit_api"), before + 8);
}

static void api_every_kind(struct kunit *test)
{
	const u64 before = entries_of(test, "clltk_kunit_ctx");
	emit_small();
	emit_large_string();
	emit_large_dump();
	emit_span();
	KUNIT_EXPECT_EQ(test, entries_of(test, "clltk_kunit_ctx"), before + 5);
}

static void api_ringbuffer_wraps(struct kunit *test)
{
	for (int i = 0; i < 2000; i++)
		CLLTK_TRACEPOINT(clltk_kunit_wrap, "wrap %d", i);
	struct rb_counters c = {0};
	KUNIT_ASSERT_EQ(test, read_rb_counters("clltk_kunit_wrap", &c), 0);
	KUNIT_EXPECT_GE(test, c.entries, (u64)2000);
	KUNIT_EXPECT_GT(test, c.wrapped, (u64)0);
	KUNIT_EXPECT_GT(test, c.dropped, (u64)0);
}

static void api_dynamic_tracepoint(struct kunit *test)
{
	// the buffer was created at module init
	const u64 before = entries_of(test, DYN_BUFFER);
	emit_dynamic();
	emit_dynamic();
	KUNIT_EXPECT_EQ(test, entries_of(test, DYN_BUFFER), before + 2);
}

/// The dynamic tracebuffer API is exported to other modules.
static void api_dynamic_creation_and_clear(struct kunit *test)
{
	static const char name[] = "clltk_kunit_dyn_api";
	clltk_dynamic_tracebuffer_creation(name, 64 * 1024);
	clltk_dynamic_tracebuffer_creation(name, 64 * 1024); // again: harmless
	CLLTK_DYN_TRACEPOINT(name, "into created buffer %d", 1);
	KUNIT_EXPECT_EQ(test, entries_of(test, name), (u64)1);

	clltk_dynamic_tracebuffer_clear(name);
	struct rb_counters c = {0};
	KUNIT_ASSERT_EQ(test, read_rb_counters(name, &c), 0);
	KUNIT_EXPECT_EQ(test, c.dropped, c.entries);
}

/// Entries bigger than the per-CPU entry buffers, from task context: every
/// tracepoint kind must record them (built in a heap buffer).
static void api_entries_bigger_than_entry_buffer(struct kunit *test)
{
	memset(huge_string, 'y', sizeof(huge_string) - 1);
	huge_string[sizeof(huge_string) - 1] = '\0';

	const u64 before = entries_of(test, "clltk_kunit_api");
	CLLTK_TRACEPOINT(clltk_kunit_api, "huge %s", huge_string);
	CLLTK_TRACEPOINT_DUMP(clltk_kunit_api, "huge dump", huge_string, HUGE_PAYLOAD_SIZE);
	KUNIT_EXPECT_EQ(test, entries_of(test, "clltk_kunit_api"), before + 2);

	const u64 dynamic_before = entries_of(test, DYN_BUFFER);
	CLLTK_DYN_TRACEPOINT(DYN_BUFFER, "huge %s", huge_string);
	KUNIT_EXPECT_EQ(test, entries_of(test, DYN_BUFFER), dynamic_before + 1);
}

/// The first entry of a dynamic tracepoint creates its tracebuffer (task
/// context); a big first entry must do so too, although it is built in a
/// per-CPU buffer, which holds off preemption while it is in use.
static void api_big_first_dynamic_entry_creates_buffer(struct kunit *test)
{
	static const char name[] = "clltk_kunit_dyn_big_first";
	memset(huge_string, 'z', 2047);
	huge_string[2047] = '\0'; // bigger than a page / 4: per-CPU buffer
	CLLTK_DYN_TRACEPOINT(name, "big first %s", huge_string);
	KUNIT_EXPECT_EQ(test, entries_of(test, name), (u64)1);
}

static struct kunit_case clltk_api_cases[] = {
	KUNIT_CASE(api_all_argument_types),
	KUNIT_CASE(api_every_kind),
	KUNIT_CASE(api_ringbuffer_wraps),
	KUNIT_CASE(api_dynamic_tracepoint),
	KUNIT_CASE(api_dynamic_creation_and_clear),
	KUNIT_CASE(api_entries_bigger_than_entry_buffer),
	KUNIT_CASE(api_big_first_dynamic_entry_creates_buffer),
	{},
};

static int clltk_api_suite_init(struct kunit_suite *suite)
{
	memset(large_string, 'x', sizeof(large_string) - 1);
	large_string[sizeof(large_string) - 1] = '\0';
	return 0;
}

static struct kunit_suite clltk_api_suite = {
	.name = "clltk_api",
	.suite_init = clltk_api_suite_init,
	.test_cases = clltk_api_cases,
};

// ---------------------------------------------------------------------------
// clltk_context: every tracepoint kind interleaved in task, softirq and
// hardirq context (kunit_run_irq_test)
// ---------------------------------------------------------------------------

struct ctx_test_state {
	void (*emit)(void);
	unsigned int entries_per_call;
	atomic64_t calls;
};

static bool ctx_func(void *data)
{
	struct ctx_test_state *const state = data;
	state->emit();
	atomic64_inc(&state->calls);
	return true;
}

static void run_in_all_contexts(struct kunit *test, const char *buffer, void (*emit)(void),
								unsigned int entries_per_call)
{
	struct ctx_test_state *const state = kunit_kzalloc(test, sizeof(*state), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, state);
	state->emit = emit;
	state->entries_per_call = entries_per_call;

	const u64 before = entries_of(test, buffer);
	kunit_run_irq_test(test, ctx_func, 2000, state);
	const u64 calls = atomic64_read(&state->calls);
	KUNIT_EXPECT_EQ(test, entries_of(test, buffer), before + calls * entries_per_call);
}

static void ctx_small(struct kunit *test)
{
	run_in_all_contexts(test, "clltk_kunit_ctx", emit_small, 1);
}

static void ctx_large_string(struct kunit *test)
{
	run_in_all_contexts(test, "clltk_kunit_ctx", emit_large_string, 1);
}

static void ctx_large_dump(struct kunit *test)
{
	run_in_all_contexts(test, "clltk_kunit_ctx", emit_large_dump, 1);
}

static void ctx_span(struct kunit *test)
{
	run_in_all_contexts(test, "clltk_kunit_ctx", emit_span, 2);
}

static void ctx_dynamic(struct kunit *test)
{
	// the buffer was created at module init: this tests tracing into an
	// existing buffer, not creating one from interrupt context
	run_in_all_contexts(test, DYN_BUFFER, emit_dynamic, 1);
}

static bool ctx_dynamic_missing_func(void *data)
{
	(void)data;
	// task context may create it, interrupts must drop the entry
	CLLTK_DYN_TRACEPOINT("clltk_kunit_dyn_missing", "maybe dropped %d", 7);
	return true;
}

/// A dynamic tracepoint into a buffer that does not exist yet, from every
/// context: nothing may sleep, hang or crash.
static void ctx_dynamic_missing_buffer(struct kunit *test)
{
	kunit_run_irq_test(test, ctx_dynamic_missing_func, 2000, NULL);
}

static struct kunit_case clltk_context_cases[] = {
	KUNIT_CASE(ctx_small),
	KUNIT_CASE(ctx_large_string),
	KUNIT_CASE(ctx_large_dump),
	KUNIT_CASE(ctx_span),
	KUNIT_CASE(ctx_dynamic),
	KUNIT_CASE(ctx_dynamic_missing_buffer),
	{},
};

static struct kunit_suite clltk_context_suite = {
	.name = "clltk_context",
	.suite_init = clltk_api_suite_init,
	.test_cases = clltk_context_cases,
};

// ---------------------------------------------------------------------------
// clltk_smp: concurrent tracing from one kthread per online CPU
// ---------------------------------------------------------------------------

#define SMP_TRACEPOINTS_PER_THREAD 5000

struct smp_worker {
	struct completion done;
	struct task_struct *task;
};

static int smp_worker_fn(void *data)
{
	struct smp_worker *const worker = data;
	for (int i = 0; i < SMP_TRACEPOINTS_PER_THREAD; i++) {
		CLLTK_TRACEPOINT(clltk_kunit_smp, "cpu %d iteration %d", raw_smp_processor_id(), i);
		if ((i % 512) == 0)
			cond_resched();
	}
	complete(&worker->done);
	return 0;
}

static void smp_all_cpus_concurrently(struct kunit *test)
{
	const unsigned int cpus = num_online_cpus();
	struct smp_worker *const workers =
		kunit_kcalloc(test, nr_cpu_ids, sizeof(*workers), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, workers);

	const u64 before = entries_of(test, "clltk_kunit_smp");
	unsigned int started = 0;
	unsigned int cpu;
	for_each_online_cpu(cpu)
	{
		init_completion(&workers[cpu].done);
		workers[cpu].task =
			kthread_create_on_cpu(smp_worker_fn, &workers[cpu], cpu, "clltk_kunit/%u");
		KUNIT_ASSERT_FALSE(test, IS_ERR(workers[cpu].task));
		wake_up_process(workers[cpu].task);
		started++;
	}
	for_each_online_cpu(cpu) wait_for_completion(&workers[cpu].done);

	KUNIT_EXPECT_EQ(test, started, cpus);
	KUNIT_EXPECT_EQ(test, entries_of(test, "clltk_kunit_smp"),
					before + (u64)started * SMP_TRACEPOINTS_PER_THREAD);
}

static struct kunit_case clltk_smp_cases[] = {
	KUNIT_CASE(smp_all_cpus_concurrently),
	{},
};

static struct kunit_suite clltk_smp_suite = {
	.name = "clltk_smp",
	.test_cases = clltk_smp_cases,
};

// ---------------------------------------------------------------------------
// clltk_kthread: creating a tracebuffer from a kernel thread. KUnit test cases
// run in kernel threads, so a dynamic tracepoint into a buffer that does not
// exist yet creates its trace file from kthread context.
// ---------------------------------------------------------------------------

static void kthread_dynamic_tracepoint_creates_buffer(struct kunit *test)
{
	CLLTK_DYN_TRACEPOINT("clltk_kunit_dyn_kthread", "created from kthread %d", 1);
	KUNIT_EXPECT_EQ(test, entries_of(test, "clltk_kunit_dyn_kthread"), (u64)1);
}

static struct kunit_case clltk_kthread_cases[] = {
	KUNIT_CASE(kthread_dynamic_tracepoint_creates_buffer),
	{},
};

static struct kunit_suite clltk_kthread_suite = {
	.name = "clltk_kthread",
	.test_cases = clltk_kthread_cases,
};

kunit_test_suites(&clltk_api_suite, &clltk_context_suite, &clltk_smp_suite, &clltk_kthread_suite);

static int __init clltk_kunit_test_init(void)
{
	// runs in the insmod process: its filesystem root is the one user space
	// sees, and the dynamic buffer is created in a valid context here
	get_fs_root(current->fs, &test_fs_root);
	CLLTK_DYN_TRACEPOINT(DYN_BUFFER, "created at module init %d", 0);
	return 0;
}

static void __exit clltk_kunit_test_exit(void)
{
	path_put(&test_fs_root);
}

module_init(clltk_kunit_test_init);
module_exit(clltk_kunit_test_exit);

MODULE_LICENSE("Dual BSD/GPL");
MODULE_DESCRIPTION("KUnit tests for clltk kernel tracing, used like a traced module");
