/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Header file for per-CPU counters.
 * @ingroup sys_percpu_counter
 */

#ifndef ZEPHYR_INCLUDE_SYS_PERCPU_COUNTER_H_
#define ZEPHYR_INCLUDE_SYS_PERCPU_COUNTER_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/toolchain.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup sys_percpu_counter Per-CPU counters
 * @ingroup utilities
 * @version 0.1.0
 * @{
 */

/**
 * @cond INTERNAL_HIDDEN
 *
 * Alignment of the block of counters owned by one CPU. On SMP each block
 * gets its own cache lines, so that CPUs do not write to a shared line.
 */
#if defined(CONFIG_SMP) && defined(CONFIG_DCACHE_LINE_SIZE)
#define Z_SYS_PERCPU_COUNTER_ALIGN	CONFIG_DCACHE_LINE_SIZE
#else
#define Z_SYS_PERCPU_COUNTER_ALIGN	sizeof(uint32_t)
#endif
/** @endcond */

/**
 * @brief Set of per-CPU counters
 *
 * A set of statistics counters with one copy per CPU. An update writes only
 * the copy of the CPU it runs on, without taking a lock shared with other
 * CPUs; a read sums the copies of all CPUs.
 *
 * The counters are 32 bits wide and wrap on overflow. A read is not a
 * snapshot of a single instant: updates made by other CPUs while it runs may
 * or may not be included. Use the counters for statistics only, never for a
 * value that program logic depends on.
 *
 * The functions of this API cannot be called from user mode.
 *
 * Define a set with @ref SYS_PERCPU_COUNTER_DEFINE.
 */
struct sys_percpu_counter {
	/** @cond INTERNAL_HIDDEN */
	/* One block of @a stride words per CPU */
	uint32_t *slots;
	/* Distance in words between the blocks of two consecutive CPUs */
	size_t stride;
	/* Number of counters in the set */
	size_t count;
	/** @endcond */
};

/**
 * @brief Define a set of per-CPU counters.
 *
 * The counters start at zero and are identified by an index from 0 to
 * @p num - 1. All counters of one CPU share a block of memory that is
 * aligned to the data cache line size on SMP, so grouping related counters
 * in one set costs less memory than one set per counter.
 *
 * @param name Name of the @ref sys_percpu_counter object.
 * @param num Number of counters in the set.
 */
#define SYS_PERCPU_COUNTER_DEFINE(name, num)					\
	static struct {								\
		uint32_t value[(num)];						\
	} __aligned(Z_SYS_PERCPU_COUNTER_ALIGN)					\
	_CONCAT(name, _slots)[CONFIG_MP_MAX_NUM_CPUS];				\
	struct sys_percpu_counter name = {					\
		.slots = &_CONCAT(name, _slots)[0].value[0],			\
		.stride = sizeof(_CONCAT(name, _slots)[0]) / sizeof(uint32_t),	\
		.count = (num),							\
	}

/**
 * @brief Add a value to a per-CPU counter.
 *
 * Can be called from threads and ISRs. Interrupts are locked on the current
 * CPU for the duration of the update.
 *
 * @param counter Counter set.
 * @param idx Index of the counter in the set.
 * @param value Value to add.
 */
static inline void sys_percpu_counter_add(struct sys_percpu_counter *counter, size_t idx,
					  uint32_t value)
{
	unsigned int key;

	__ASSERT(idx < counter->count, "Counter index %zu out of range", idx);

	/* With interrupts locked the caller stays on this CPU and no ISR
	 * can update the same copy in the middle of the addition.
	 */
	key = arch_irq_lock();
	counter->slots[(_current_cpu->id * counter->stride) + idx] += value;
	arch_irq_unlock(key);
}

/**
 * @brief Increment a per-CPU counter by one.
 *
 * @param counter Counter set.
 * @param idx Index of the counter in the set.
 */
static inline void sys_percpu_counter_inc(struct sys_percpu_counter *counter, size_t idx)
{
	sys_percpu_counter_add(counter, idx, 1U);
}

/**
 * @brief Read the total of a per-CPU counter.
 *
 * Sums the copies of all CPUs. Updates made by other CPUs during the call
 * may or may not be included.
 *
 * @param counter Counter set.
 * @param idx Index of the counter in the set.
 *
 * @return Sum of the counter over all CPUs, modulo 2^32.
 */
static inline uint32_t sys_percpu_counter_get(const struct sys_percpu_counter *counter,
					      size_t idx)
{
	uint32_t sum = 0U;

	__ASSERT(idx < counter->count, "Counter index %zu out of range", idx);

	for (unsigned int cpu = 0U; cpu < arch_num_cpus(); cpu++) {
		sum += counter->slots[(cpu * counter->stride) + idx];
	}

	return sum;
}

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_SYS_PERCPU_COUNTER_H_ */
