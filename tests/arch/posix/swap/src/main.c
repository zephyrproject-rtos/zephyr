/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/ztest.h>

/* 31 is free in native_sim */
#define TEST_IRQ 31

#define H_PRIO K_PRIO_PREEMPT(1)
#define T_PRIO K_PRIO_PREEMPT(2)
#define L_PRIO K_PRIO_PREEMPT(3)

static K_SEM_DEFINE(s_h, 0, 1);
static K_SEM_DEFINE(s_l, 0, 1);
static K_SEM_DEFINE(s_t, 0, 1);
static K_SEM_DEFINE(t_finished, 0, 1);
static K_SEM_DEFINE(l_finished, 0, 1);

static struct k_thread h_thread;
static struct k_thread t_thread;
static struct k_thread l_thread;

K_THREAD_STACK_DEFINE(h_stack, CONFIG_ARCH_POSIX_RECOMMENDED_STACK_SIZE);
K_THREAD_STACK_DEFINE(t_stack, CONFIG_ARCH_POSIX_RECOMMENDED_STACK_SIZE);
K_THREAD_STACK_DEFINE(l_stack, CONFIG_ARCH_POSIX_RECOMMENDED_STACK_SIZE);

static int take_ret = 1; /* anything but zero */
static bool check_irq_exit;
static bool h_swap_locked;

void sys_trace_thread_switched_in_user(void)
{
	if (check_irq_exit) {
		check_irq_exit = false;
		h_swap_locked = !arch_cpu_irqs_are_enabled();
	}
}

/* Readies H, whose priority is above T's, from interrupt context. */
static void h_isr(const void *arg)
{
	ARG_UNUSED(arg);

	/* The next switch is to H on interrupt exit. */
	check_irq_exit = true;
	k_sem_give(&s_h);
}

static void h_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	ARCH_IRQ_CONNECT(TEST_IRQ, 1, h_isr, NULL, 0);
	irq_enable(TEST_IRQ);

	(void)k_sem_take(&s_h, K_FOREVER);
}

static void t_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&s_l);

	take_ret = k_sem_take(&s_t, K_FOREVER);
	k_sem_give(&t_finished);
}

static void l_entry(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	unsigned int key;

	/*
	 * Keep IRQs locked while creating T and while blocked on s_l, so the
	 * interrupt stays pending until T resumes and arch_swap() restores
	 * T's unlocked state.
	 */
	key = irq_lock();
	k_thread_create(&t_thread, t_stack, K_THREAD_STACK_SIZEOF(t_stack),
			t_entry, NULL, NULL, NULL, T_PRIO, 0, K_NO_WAIT);
	(void)k_sem_take(&s_l, K_FOREVER);

	/* Ready T, then switch to it without unlocking: the interrupt handler
	 * runs when T's arch_swap() restores T's interrupt state.
	 */
	k_irq_set_pending(TEST_IRQ);
	k_sem_give(&s_t);
	k_yield();

	irq_unlock(key);
	k_sem_give(&l_finished);
}

/**
 * @brief Verify arch_swap() returns the value stored before its unlock
 *
 * T is blocked on s_t. L readies T and yields to it while IRQs are locked
 * and TEST_IRQ is pending. When T resumes, arch_swap() unlocks, the ISR
 * readies the higher-priority H, which causes it to be scheduled right away,
 * and therefore during the ISR exit, T's arch_swap() is re-entered.
 * The value stored when s_t was given must still be returned.
 *
 * The ISR also arms the thread switch hook to sample the IRQ lock state
 * when arch_swap() switches from T to H on interrupt exit. Interrupts
 * must be locked at that point.
 */
ZTEST(arch_posix_swap, test_swap_keeps_waker_value)
{
	k_thread_create(&h_thread, h_stack, K_THREAD_STACK_SIZEOF(h_stack),
			h_entry, NULL, NULL, NULL, H_PRIO, 0, K_NO_WAIT);
	k_thread_create(&l_thread, l_stack, K_THREAD_STACK_SIZEOF(l_stack),
			l_entry, NULL, NULL, NULL, L_PRIO, 0, K_NO_WAIT);

	zassert_equal(k_sem_take(&t_finished, K_SECONDS(2)), 0,
		      "test threads did not complete");
	zassert_true(h_swap_locked, "IRQs enabled during switch to H on IRQ exit");
	zassert_equal(take_ret, 0,
		      "arch_swap() overwrote the waker's value: %d", take_ret);
	zassert_equal(k_sem_take(&l_finished, K_SECONDS(2)), 0,
		      "L did not complete");
}

/**
 * @brief Verify a real timeout still reports -EAGAIN
 */
static K_SEM_DEFINE(sem, 0, 1);

ZTEST(arch_posix_swap, test_timeout_returns_eagain)
{
	zassert_equal(k_sem_take(&sem, K_MSEC(10)), -EAGAIN,
		      "timeout did not return -EAGAIN");

	k_sem_give(&sem);
	zassert_equal(k_sem_take(&sem, K_MSEC(10)), 0,
		      "completed wait did not return 0");
}

ZTEST_SUITE(arch_posix_swap, NULL, NULL, NULL, NULL, NULL);
