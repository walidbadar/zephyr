/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/percpu_counter.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define NUM_THREADS		4
#define INCS_PER_THREAD		10000U
#define STACK_SIZE		(1024 + CONFIG_TEST_EXTRA_STACK_SIZE)

enum {
	COUNTER_A,
	COUNTER_B,
	COUNTER_NUM,
};

static K_THREAD_STACK_ARRAY_DEFINE(stacks, NUM_THREADS, STACK_SIZE);

static void inc_entry(void *p1, void *p2, void *p3)
{
	struct sys_percpu_counter *counter = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (uint32_t i = 0U; i < INCS_PER_THREAD; i++) {
		sys_percpu_counter_inc(counter, COUNTER_A);
	}
}

/* Counters start at zero and each index is counted on its own. */
ZTEST(percpu_counter, test_add_get)
{
	SYS_PERCPU_COUNTER_DEFINE(counter, COUNTER_NUM);

	zassert_equal(sys_percpu_counter_get(&counter, COUNTER_A), 0U);
	zassert_equal(sys_percpu_counter_get(&counter, COUNTER_B), 0U);

	sys_percpu_counter_add(&counter, COUNTER_A, 5U);
	sys_percpu_counter_inc(&counter, COUNTER_A);
	sys_percpu_counter_add(&counter, COUNTER_B, 100U);

	zassert_equal(sys_percpu_counter_get(&counter, COUNTER_A), 6U);
	zassert_equal(sys_percpu_counter_get(&counter, COUNTER_B), 100U);
}

/* A counter wraps modulo 2^32. */
ZTEST(percpu_counter, test_wrap)
{
	SYS_PERCPU_COUNTER_DEFINE(counter, COUNTER_NUM);

	sys_percpu_counter_add(&counter, COUNTER_A, UINT32_MAX);
	sys_percpu_counter_add(&counter, COUNTER_A, 2U);

	zassert_equal(sys_percpu_counter_get(&counter, COUNTER_A), 1U);
}

/* No update is lost when threads on all CPUs count concurrently. */
ZTEST(percpu_counter, test_concurrent)
{
	SYS_PERCPU_COUNTER_DEFINE(counter, COUNTER_NUM);
	static struct k_thread threads[NUM_THREADS];

	for (size_t i = 0; i < NUM_THREADS; i++) {
		k_thread_create(&threads[i], stacks[i], STACK_SIZE, inc_entry, &counter, NULL,
				NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	}

	for (size_t i = 0; i < NUM_THREADS; i++) {
		zassert_ok(k_thread_join(&threads[i], K_FOREVER));
	}

	zassert_equal(sys_percpu_counter_get(&counter, COUNTER_A),
		      NUM_THREADS * INCS_PER_THREAD);
	zassert_equal(sys_percpu_counter_get(&counter, COUNTER_B), 0U);
}

ZTEST_SUITE(percpu_counter, NULL, NULL, NULL, NULL, NULL);
