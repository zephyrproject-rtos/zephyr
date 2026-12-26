/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/arch/perf_counter.h>
#include <zephyr/arch/arm64/pmuv3.h>
#include <zephyr/profiling/perf_counter_sampling.h>

#define SAMPLE_HZ   1000U
#define RUN_SECONDS 5

/* Big enough for CONFIG_MP_MAX_NUM_CPUS full rings (header + 24 bytes/sample). */
static uint8_t blob[64 * 1024];

static K_THREAD_STACK_ARRAY_DEFINE(worker_stacks, CONFIG_MP_MAX_NUM_CPUS, 1024);
static struct k_thread workers[CONFIG_MP_MAX_NUM_CPUS];
static volatile bool workers_run = true;

static void burn_cpu(void *a, void *b, void *c)
{
	volatile uint64_t x = 0;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);

	while (workers_run) {
		for (int i = 0; i < 100000; i++) {
			x += i;
		}
	}
}

/* Emit the blob in Zephyr shell_hexdump format so zephyr-perf-decode.py parses it. */
static void dump_hexdump(const uint8_t *buf, size_t len)
{
	for (size_t off = 0; off < len; off += 16) {
		printk("%08zx: ", off);
		for (size_t i = 0; i < 16; i++) {
			if (off + i < len) {
				printk("%02x ", buf[off + i]);
			} else {
				printk("   ");
			}
		}
		printk("|\n");
	}
}

int main(void)
{
	struct perf_counter_sampling_start_cfg cfg = {
		.event = PMU_EVT_CPU_CYCLES,
		.auto_stop_s = RUN_SECONDS,
	};
	struct perf_counter_sampling_stats stats;
	unsigned int ncpu = arch_num_cpus();
	int ret;

	printk("=== PMU PC sampling demo ===\n");

	if (perf_counter_init() != 0) {
		printk("no PMU on this CPU; nothing to sample\n");
		printk("PERF_COUNTER_SAMPLING_DEMO_COMPLETE\n");
		return 0;
	}

	ret = perf_counter_sampling_init();
	if (ret != 0) {
		printk("sampling_init failed: %d (check the arm,armv8-pmu DT node)\n", ret);
		printk("PERF_COUNTER_SAMPLING_DEMO_COMPLETE\n");
		return 0;
	}

	ret = perf_counter_sampling_period_from_hz(SAMPLE_HZ, &cfg.period_events);
	if (ret != 0) {
		printk("period_from_hz failed: %d\n", ret);
		printk("PERF_COUNTER_SAMPLING_DEMO_COMPLETE\n");
		return 0;
	}

	/* One busy thread per CPU so SMP captures samples on every core. */
	for (unsigned int i = 0; i < ncpu && i < CONFIG_MP_MAX_NUM_CPUS; i++) {
		k_tid_t tid = k_thread_create(&workers[i], worker_stacks[i],
					      K_THREAD_STACK_SIZEOF(worker_stacks[i]),
					      burn_cpu, NULL, NULL, NULL,
					      K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
		if (IS_ENABLED(CONFIG_SCHED_CPU_MASK) && IS_ENABLED(CONFIG_SMP)) {
			(void)k_thread_cpu_pin(tid, i);
		}
	}

	printk("sampling CPU_CYCLES at %u Hz (period=%u) for %d s on %u CPU(s)\n",
	       SAMPLE_HZ, cfg.period_events, RUN_SECONDS, ncpu);

	ret = perf_counter_sampling_start_cfg(&cfg);
	if (ret != 0) {
		printk("perf_counter_sampling_start failed: %d\n", ret);
		workers_run = false;
		printk("PERF_COUNTER_SAMPLING_DEMO_COMPLETE\n");
		return 0;
	}

	while (perf_counter_sampling_is_active()) {
		k_msleep(100);
	}
	workers_run = false;

	perf_counter_sampling_get_stats(&stats);
	printk("stored samples: %zu\n", stats.stored_samples);
	printk("lost samples:   %zu\n", stats.lost_samples);
	printk("high water:     %u%%\n", stats.buffer_high_water_pct);

	ret = perf_counter_sampling_export_zperf(blob, sizeof(blob));
	if (ret < 0) {
		printk("export failed: %d\n", ret);
	} else {
		printk("zperf v1: %d bytes\n", ret);
		dump_hexdump(blob, (size_t)ret);
	}

	printk("PERF_COUNTER_SAMPLING_DEMO_COMPLETE\n");
	return 0;
}
