/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Exercise the RAM tracing backend with representative kernel workloads.
 * Build with overlay-linear.conf or overlay-circular.conf to compare the
 * capture modes. The exported ram_tracing buffer can be inspected with a
 * debugger after the workload completes.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/time_units.h>

#define SEM_ITERS    2000U
#define YIELD_ITERS  2000U
#define MUTEX_ITERS  2000U
#define BURST_ITERS  20000U

static K_SEM_DEFINE(sem_a, 0, 1);
static K_SEM_DEFINE(sem_b, 0, 1);
static K_MUTEX_DEFINE(mtx);

#if defined(CONFIG_TRACING_BACKEND_RAM_MODE_CIRCULAR)
struct ram_tracing_state {
	uint32_t magic;
	uint32_t size;
	uint32_t head;
	uint32_t tail;
	uint32_t used;
	uint8_t wrapped;
};

extern struct ram_tracing_state ram_tracing_state;
#endif

static void bench_report(const char *label, uint32_t iters, uint32_t cycles)
{
	uint64_t ns_total = k_cyc_to_ns_floor64((uint64_t)cycles);
	uint64_t ns_each = (iters > 0U) ? (ns_total / iters) : 0ULL;

	printk("  %-16s iters=%-6u cycles=%-10u ns/iter=%llu\n", label, iters,
	       cycles, (unsigned long long)ns_each);
}

static void phase_sem(void)
{
	uint32_t t0 = k_cycle_get_32();

	for (uint32_t i = 0U; i < SEM_ITERS; i++) {
		k_sem_give(&sem_a);
		(void)k_sem_take(&sem_a, K_NO_WAIT);
	}
	bench_report("sem_give_take", SEM_ITERS, k_cycle_get_32() - t0);
}

static void phase_yield(void)
{
	uint32_t t0 = k_cycle_get_32();

	for (uint32_t i = 0U; i < YIELD_ITERS; i++) {
		k_yield();
	}
	bench_report("k_yield", YIELD_ITERS, k_cycle_get_32() - t0);
}

static void phase_mutex(void)
{
	uint32_t t0 = k_cycle_get_32();

	for (uint32_t i = 0U; i < MUTEX_ITERS; i++) {
		(void)k_mutex_lock(&mtx, K_FOREVER);
		(void)k_mutex_unlock(&mtx);
	}
	bench_report("mutex_lock_unlock", MUTEX_ITERS, k_cycle_get_32() - t0);
}

static void phase_burst(void)
{
	uint32_t t0 = k_cycle_get_32();

	for (uint32_t i = 0U; i < BURST_ITERS; i++) {
		k_sem_give(&sem_b);
		(void)k_sem_take(&sem_b, K_NO_WAIT);
	}
	bench_report("burst_sem", BURST_ITERS, k_cycle_get_32() - t0);
}

void __attribute__((noinline, used)) ram_trace_capture_ready(void)
{
	static volatile uint32_t spin;

	for (;;) {
		spin++;
	}
}

int main(void)
{
#if defined(CONFIG_TRACING_BACKEND_RAM_MODE_CIRCULAR)
	const char *mode = "CIRCULAR";
#else
	const char *mode = "LINEAR";
#endif
	printk("\n=== RAM backend profile ===\n");
	printk("mode           : %s\n", mode);
	printk("buffer size    : %u bytes\n",
	       (unsigned int)CONFIG_RAM_TRACING_BUFFER_SIZE);

	for (uint32_t i = 0U; i < 256U; i++) {
		k_sem_give(&sem_a);
		(void)k_sem_take(&sem_a, K_NO_WAIT);
	}

	phase_sem();
	phase_yield();
	phase_mutex();
	phase_burst();

#if defined(CONFIG_TRACING_BACKEND_RAM_MODE_CIRCULAR)
	printk("\npost-run ram_tracing_state:\n");
	printk("  magic  : 0x%08X\n", ram_tracing_state.magic);
	printk("  size   : %u\n", ram_tracing_state.size);
	printk("  head   : %u\n", ram_tracing_state.head);
	printk("  tail   : %u\n", ram_tracing_state.tail);
	printk("  used   : %u\n", ram_tracing_state.used);
	printk("  wrapped: %u\n", (unsigned int)ram_tracing_state.wrapped);
#endif
	printk("\n=== done ===\n");
	ram_trace_capture_ready();
	return 0;
}
