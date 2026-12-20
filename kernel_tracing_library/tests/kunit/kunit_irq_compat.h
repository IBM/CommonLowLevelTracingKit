// Copyright (c) 2026, International Business Machines
// SPDX-License-Identifier: BSD-2-Clause-Patent

#pragma once

/// kunit_run_irq_test() for kernels without <kunit/run-in-irq-context.h>
/// (before 6.18), so the KUnit suites also run on older longterm kernels.
///
/// Same contract as the kernel's helper: calls func in task context up to
/// max_iterations times while an hrtimer calls it in hard interrupt context
/// and a tasklet in softirq context, interleaved on the same CPU. The test
/// fails if any call returns false or one of the contexts was never reached.

#include <kunit/test.h>
#include <linux/atomic.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/ktime.h>
#include <linux/sched.h>

struct clltk_kunit_irq_test {
	bool (*func)(void *data);
	void *data;
	struct hrtimer timer;
	struct tasklet_struct tasklet;
	atomic_t hardirq_calls;
	atomic_t softirq_calls;
	atomic_t failures;
	atomic_t stop;
};

static enum hrtimer_restart clltk_kunit_irq_timer(struct hrtimer *timer)
{
	struct clltk_kunit_irq_test *const t = container_of(timer, struct clltk_kunit_irq_test, timer);
	if (!t->func(t->data))
		atomic_inc(&t->failures);
	atomic_inc(&t->hardirq_calls);
	tasklet_schedule(&t->tasklet);
	if (atomic_read(&t->stop))
		return HRTIMER_NORESTART;
	hrtimer_forward_now(timer, ns_to_ktime(5 * NSEC_PER_USEC));
	return HRTIMER_RESTART;
}

static void clltk_kunit_irq_tasklet(struct tasklet_struct *tasklet)
{
	struct clltk_kunit_irq_test *const t = from_tasklet(t, tasklet, tasklet);
	if (!t->func(t->data))
		atomic_inc(&t->failures);
	atomic_inc(&t->softirq_calls);
}

static inline void kunit_run_irq_test(struct kunit *test, bool (*func)(void *), int max_iterations,
									  void *data)
{
	struct clltk_kunit_irq_test *const t = kunit_kzalloc(test, sizeof(*t), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, t);
	t->func = func;
	t->data = data;
	hrtimer_init(&t->timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL_HARD);
	t->timer.function = clltk_kunit_irq_timer;
	tasklet_setup(&t->tasklet, clltk_kunit_irq_tasklet);

	hrtimer_start(&t->timer, ns_to_ktime(5 * NSEC_PER_USEC), HRTIMER_MODE_REL_HARD);
	for (int i = 0; i < max_iterations; i++) {
		if (!func(data))
			atomic_inc(&t->failures);
		if ((i % 64) == 0)
			cond_resched();
	}
	atomic_set(&t->stop, 1);
	hrtimer_cancel(&t->timer);
	tasklet_kill(&t->tasklet);

	KUNIT_EXPECT_EQ_MSG(test, atomic_read(&t->failures), 0, "func returned false");
	KUNIT_EXPECT_GT_MSG(test, atomic_read(&t->hardirq_calls), 0, "never ran in hardirq context");
	KUNIT_EXPECT_GT_MSG(test, atomic_read(&t->softirq_calls), 0, "never ran in softirq context");
}
