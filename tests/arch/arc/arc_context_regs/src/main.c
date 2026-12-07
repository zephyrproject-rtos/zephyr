/*
 * Copyright (c) 2026 MIPS Holding Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Each checking thread puts its own value in all its registers, waits until
 * the test stops, then stores its registers for the test thread to check.
 * While it waits, the timer interrupt and the thread switch hooks put their
 * own value in the caller-saved registers, the ones that C code may change,
 * and the kernel switches threads. The callee-saved registers get other
 * values only from the other checking threads, in test_time_slice and
 * test_syscall. A checking thread does not write its value again while it
 * waits, so a value that the kernel loses is still wrong at the end.
 *
 * Every byte of a value is the same: 0x11, 0x22 and 0x33 for the checking
 * threads, 0x44 for the preempting thread, 0xaa for the timer interrupt, 0xbb
 * for the switched-out hook and 0xcc for the switched-in hook.
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#ifdef CONFIG_TRACING_USER
#include <tracing_user.h>
#endif

#include "regs.h"

#define NUM_THREADS 3
#define STACK_SIZE  2048
#define PRIO        5
#define HIGH_PRIO   4
/* The test stops after this many timer interrupts */
#define TICKS       100

#define VALUE(byte) ((uintptr_t)(byte) * (UINTPTR_MAX / 0xffU))
/* The value of checking thread i */
#define THREAD_VALUE(i) VALUE(0x11U * ((i) + 1U))

/* With FPU, DSP or AGU register sharing, a switch also saves these registers */
#define SHARING_OPTIONS (K_FP_REGS | K_DSP_REGS | K_AGU_REGS)
/* With CONFIG_USERSPACE, the checking threads run in user mode */
#define CHECK_OPTIONS ((IS_ENABLED(CONFIG_USERSPACE) ? K_USER : 0) | SHARING_OPTIONS)

/* In the order regs_spin() stores them */
static const char *const names[] = {
	"r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12", "r13",
	"r14", "r15", "r16", "r17", "r18", "r19", "r20", "r21", "r22", "r23", "r24", "r25",
#ifndef REGS_R26_IS_TP
	"r26",
#endif
	"fp", "blink",
#ifndef REGS_R30_IS_TP
	"r30",
#endif
#ifdef CONFIG_ARC_HAS_ACCL_REGS
	"r58",
#ifndef CONFIG_64BIT
	"r59",
#endif
#endif
#ifdef CONFIG_ARC_HAS_ZOL
	"lp_count",
#endif
#ifdef REGS_R26_IS_TP
	"r26 (thread pointer)",
#endif
#ifdef REGS_R30_IS_TP
	"r30 (thread pointer)",
#endif
};

static K_THREAD_STACK_ARRAY_DEFINE(stacks, NUM_THREADS, STACK_SIZE);
static struct k_thread threads[NUM_THREADS];
/* The registers of each checking thread, stored by regs_spin() */
static ZTEST_BMEM uintptr_t regs[NUM_THREADS][ARRAY_SIZE(names)];

ZTEST_DMEM volatile uint32_t regs_stop;
ZTEST_DMEM volatile uint32_t regs_yield;
static atomic_t switches;
static uint32_t timer_calls;

static void check_regs_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p3);

	regs_spin((uintptr_t)p1, p2);
}

static void preempt_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (regs_stop == 0U) {
		k_sleep(K_TICKS(1));
		regs_fill_caller_saved((uintptr_t)p1);
	}
}

static void timer_fn(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	timer_calls++;
	if (timer_calls == TICKS) {
		regs_stop = 1U;
	}

	regs_fill_caller_saved(VALUE(0xaa));
}

static K_TIMER_DEFINE(timer, timer_fn, NULL);

#ifdef CONFIG_TRACING_USER
/* Override the __weak hooks of subsys/tracing/user */
void sys_trace_thread_switched_out_user(void)
{
	regs_fill_caller_saved(VALUE(0xbb));
}

void sys_trace_thread_switched_in_user(void)
{
	atomic_inc(&switches);
	regs_fill_caller_saved(VALUE(0xcc));
}
#endif

static void start_thread(size_t i, k_thread_entry_t entry, uintptr_t value, int prio,
			 uint32_t options)
{
	k_thread_create(&threads[i], stacks[i], STACK_SIZE, entry, (void *)value, regs[i], NULL,
			prio, options, K_FOREVER);
#ifdef CONFIG_SCHED_CPU_MASK
	/* The threads switch only if they run on the same CPU */
	zassert_ok(k_thread_cpu_pin(&threads[i], 0));
#endif
	k_thread_start(&threads[i]);
}

static void join_threads(size_t num)
{
	for (size_t i = 0; i < num; i++) {
		zassert_ok(k_thread_join(&threads[i], K_FOREVER));
	}
}

/* The value that register j of checking thread i must hold */
static uintptr_t expected_value(size_t i, size_t j)
{
#if defined(REGS_R26_IS_TP) || defined(REGS_R30_IS_TP)
	/* regs_spin() stores the thread pointer last */
	if (j == ARRAY_SIZE(names) - 1U) {
		return threads[i].tls;
	}
#endif
	return THREAD_VALUE(i);
}

static void check_regs(size_t num)
{
	uint32_t errors = 0U;

	for (size_t i = 0; i < num; i++) {
		for (size_t j = 0; j < ARRAY_SIZE(names); j++) {
			if (regs[i][j] != expected_value(i, j)) {
				printk("%s is 0x%lx, expected 0x%lx\n", names[j],
				       (unsigned long)regs[i][j],
				       (unsigned long)expected_value(i, j));
				errors++;
			}
		}
	}

	zassert_equal(errors, 0U, "registers did not keep their value");
}

static void check_switches(void)
{
	/* Only the switched-in hook counts the switches */
	if (IS_ENABLED(CONFIG_TRACING_USER)) {
		zassert_true(atomic_get(&switches) > TICKS / 2, "threads did not switch");
	}
}

ZTEST(arc_context_regs, test_irq)
{
	/* The timer interrupt returns to the same thread */
	start_thread(0, check_regs_thread, THREAD_VALUE(0), PRIO, CHECK_OPTIONS);
	join_threads(1);
	check_regs(1);
}

ZTEST(arc_context_regs, test_preempt)
{
	/* The timer interrupt wakes a higher priority thread, which then sleeps again */
	start_thread(0, check_regs_thread, THREAD_VALUE(0), PRIO, CHECK_OPTIONS);
	start_thread(1, preempt_thread, VALUE(0x44), HIGH_PRIO, 0);
	join_threads(2);
	check_regs(1);
	check_switches();
}

ZTEST(arc_context_regs, test_time_slice)
{
	/* The timer interrupt switches between threads of the same priority */
	k_sched_time_slice_set(1, PRIO);

	for (size_t i = 0; i < NUM_THREADS; i++) {
		start_thread(i, check_regs_thread, THREAD_VALUE(i), PRIO, CHECK_OPTIONS);
	}
	join_threads(NUM_THREADS);
	check_regs(NUM_THREADS);
	check_switches();
}

ZTEST(arc_context_regs, test_syscall)
{
	/* The user threads switch to each other in k_yield() system calls */
	Z_TEST_SKIP_IFNDEF(CONFIG_USERSPACE);

	regs_yield = 1U;
	for (size_t i = 0; i < NUM_THREADS; i++) {
		start_thread(i, check_regs_thread, THREAD_VALUE(i), PRIO, K_USER | SHARING_OPTIONS);
	}
	join_threads(NUM_THREADS);
	check_regs(NUM_THREADS);
	check_switches();
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	regs_stop = 0U;
	regs_yield = 0U;
	atomic_clear(&switches);
	timer_calls = 0U;
	k_timer_start(&timer, K_TICKS(1), K_TICKS(1));
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	k_timer_stop(&timer);
	k_sched_time_slice_set(CONFIG_TIMESLICE_SIZE, CONFIG_TIMESLICE_PRIORITY);
}

ZTEST_SUITE(arc_context_regs, NULL, NULL, before, after, NULL);
