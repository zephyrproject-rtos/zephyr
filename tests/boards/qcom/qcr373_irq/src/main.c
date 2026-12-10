/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>

#include <zephyr/arch/riscv/csr.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/interrupt_controller/riscv_clic.h>
#include <zephyr/irq.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/ztest.h>

#define HIGH_NODE DT_NODELABEL(timer0)
#define LOW_NODE DT_NODELABEL(timer1)
#define HIGH_IRQ DT_IRQN(HIGH_NODE)
#define LOW_IRQ DT_IRQN(LOW_NODE)
#define HIGH_PRIORITY DT_IRQ(HIGH_NODE, priority)
#define LOW_PRIORITY DT_IRQ(LOW_NODE, priority)
#define CLOCK_IRQ DT_IRQN(DT_NODELABEL(mtimer))
#define ECLIC_BASE DT_REG_ADDR(DT_NODELABEL(eclic))
#define CLIC_CFG_OFFSET 0x0U
#define CLIC_INFO_OFFSET 0x4U
#define CLIC_CFG_NLBITS_MASK GENMASK(4, 1)
#define CLIC_INFO_INTCTLBITS_MASK GENMASK(24, 21)
#define CLIC_CTL_OFFSET(irq) (0x1003U + 4U * (irq))
#define ALARM_CHAN 0U
#define TIMEOUT K_MSEC(100)
#define LATENCY_SAMPLES 256U
#define LATENCY_LEAD_US 2000U

enum event {
	HIGH = 1,
	LOW_ENTER,
	LOW_EXIT,
};

static uint8_t nlbits;

static const struct device *const high_timer = DEVICE_DT_GET(HIGH_NODE);
static const struct device *const low_timer = DEVICE_DT_GET(LOW_NODE);

struct irq_run {
	struct k_sem done;
	atomic_t next_event;
	enum event events[3];
	unsigned long high_hart;
	unsigned long low_hart;
	unsigned long low_mstatus;
	uint32_t high_ticks;
	uint32_t high_target;
	uint32_t armed_at;
	uint32_t idle_at;
	uint32_t low_hold_us;
	int arm_error;
	bool arm_from_isr;
	bool measure_nested;
	bool low_active_at_high;
	bool entered_idle;
};

static void record_event(struct irq_run *run, enum event event)
{
	atomic_val_t index = atomic_inc(&run->next_event);

	if (index < (atomic_val_t)ARRAY_SIZE(run->events)) {
		run->events[index] = event;
	}
}

static int arm_alarm(const struct device *dev, uint32_t usec, counter_alarm_callback_t callback,
		     void *arg)
{
	const struct counter_alarm_cfg alarm = {
		.ticks = counter_us_to_ticks(dev, usec),
		.callback = callback,
		.user_data = arg,
	};

	return counter_set_channel_alarm(dev, ALARM_CHAN, &alarm);
}

static void high_alarm(const struct device *dev, uint8_t chan, uint32_t ticks, void *arg)
{
	struct irq_run *run = arg;

	ARG_UNUSED(dev);
	ARG_UNUSED(chan);
	run->high_ticks = ticks;
	run->high_hart = csr_read(mhartid);
	run->low_active_at_high = atomic_get(&run->next_event) == 1 && run->events[0] == LOW_ENTER;
	record_event(run, HIGH);
	k_sem_give(&run->done);
}

static int arm_latency_alarm(struct irq_run *run)
{
	struct counter_alarm_cfg alarm = {
		.flags = COUNTER_ALARM_CFG_ABSOLUTE,
		.callback = high_alarm,
		.user_data = run,
	};
	uint32_t now;
	int ret = counter_get_value(high_timer, &now);

	if (ret != 0) {
		return ret;
	}
	alarm.ticks = now + counter_us_to_ticks(high_timer, LATENCY_LEAD_US);
	run->high_target = alarm.ticks;
	ret = counter_set_channel_alarm(high_timer, ALARM_CHAN, &alarm);
	if (ret != 0) {
		return ret;
	}

	return counter_get_value(high_timer, &run->armed_at);
}

static void low_alarm(const struct device *dev, uint8_t chan, uint32_t ticks, void *arg)
{
	struct irq_run *run = arg;

	ARG_UNUSED(dev);
	ARG_UNUSED(chan);
	ARG_UNUSED(ticks);

	run->low_hart = csr_read(mhartid);
	run->low_mstatus = csr_read(mstatus);
	record_event(run, LOW_ENTER);
	if (run->arm_from_isr) {
		run->arm_error = arm_alarm(high_timer, 100U, high_alarm, run);
	} else if (run->measure_nested) {
		run->arm_error = arm_latency_alarm(run);
	}
	k_busy_wait(run->low_hold_us);
	record_event(run, LOW_EXIT);
	k_sem_give(&run->done);
}

static void check_route_and_order(bool nest, bool equal)
{
	const bool preempts = nest && !equal && nlbits >= 2U;
	struct irq_run run = {.arm_from_isr = nest, .low_hold_us = nest ? 600U : 0U};
	unsigned int key;
	int high_ret = 0;
	int low_ret;
	int first;
	int second;
	const enum event expected[3] = {
		nest ? LOW_ENTER : HIGH,
		preempts ? HIGH : (nest ? LOW_EXIT : LOW_ENTER),
		nest && !preempts ? HIGH : LOW_EXIT,
	};

	k_sem_init(&run.done, 0, 2);
	if (equal) {
		riscv_clic_irq_priority_set(HIGH_IRQ, nlbits == 1U ? 0U : LOW_PRIORITY, 0);
	}

	key = k_irq_lock();
	low_ret = arm_alarm(low_timer, 300U, low_alarm, &run);
	if (!nest) {
		high_ret = arm_alarm(high_timer, 300U, high_alarm, &run);
		/* Both levels must be pending before the controller arbitrates. */
		k_busy_wait(600U);
	}
	k_irq_unlock(key);

	first = k_sem_take(&run.done, TIMEOUT);
	second = k_sem_take(&run.done, TIMEOUT);
	zassert_ok(counter_cancel_channel_alarm(high_timer, ALARM_CHAN));
	zassert_ok(counter_cancel_channel_alarm(low_timer, ALARM_CHAN));
	if (equal) {
		riscv_clic_irq_priority_set(HIGH_IRQ, nlbits == 1U ? 0U : HIGH_PRIORITY, 0);
	}

	printk("order %u %u %u, IRQ %u hart %lu, IRQ %u hart %lu, low MIE %lu\n",
	       run.events[0], run.events[1], run.events[2], HIGH_IRQ, run.high_hart,
	       LOW_IRQ, run.low_hart, (unsigned long)((run.low_mstatus & MSTATUS_MIE) != 0U));
	zassert_ok(low_ret);
	zassert_ok(high_ret);
	zassert_ok(first);
	zassert_ok(second);
	zassert_ok(run.arm_error);
	zassert_equal(atomic_get(&run.next_event), ARRAY_SIZE(run.events));
	zassert_mem_equal(run.events, expected, sizeof(expected));
	zassert_equal(run.high_hart, csr_read(mhartid));
	zassert_equal(run.low_hart, csr_read(mhartid));
}

ZTEST(qcr373_irq, test_priority_and_ap_route)
{
	if (nlbits == 1U) {
		ztest_test_skip();
		return;
	}
	check_route_and_order(false, false);
}

ZTEST(qcr373_irq, test_nested_interrupt)
{
	check_route_and_order(true, false);
}

ZTEST(qcr373_irq, test_same_level)
{
	check_route_and_order(true, true);
}

ZTEST(qcr373_irq, test_mask_and_route)
{
	struct irq_run run = {0};
	int low_ret;
	int high_ret;
	int low_wait;
	int high_wait;
	atomic_val_t masked_count;
	atomic_val_t low_count;

	k_sem_init(&run.done, 0, 2);
	irq_disable(LOW_IRQ);
	irq_disable(HIGH_IRQ);
	low_ret = arm_alarm(low_timer, 300U, low_alarm, &run);
	high_ret = arm_alarm(high_timer, 300U, high_alarm, &run);
	k_busy_wait(600U);
	masked_count = atomic_get(&run.next_event);
	irq_enable(LOW_IRQ);
	low_wait = k_sem_take(&run.done, TIMEOUT);
	low_count = atomic_get(&run.next_event);
	irq_enable(HIGH_IRQ);
	high_wait = k_sem_take(&run.done, TIMEOUT);
	zassert_ok(counter_cancel_channel_alarm(high_timer, ALARM_CHAN));
	zassert_ok(counter_cancel_channel_alarm(low_timer, ALARM_CHAN));

	zassert_ok(low_ret);
	zassert_ok(high_ret);
	zassert_ok(low_wait);
	zassert_ok(high_wait);
	zassert_equal(masked_count, 0);
	zassert_equal(low_count, 2);
	zassert_equal(atomic_get(&run.next_event), 3);
	zassert_equal(run.events[0], LOW_ENTER);
	zassert_equal(run.events[1], LOW_EXIT);
	zassert_equal(run.events[2], HIGH);
	zassert_equal(run.low_hart, csr_read(mhartid));
	zassert_equal(run.high_hart, csr_read(mhartid));
}

static void clock_expiry(struct k_timer *timer)
{
	struct irq_run *run = k_timer_user_data_get(timer);

	record_event(run, HIGH);
	k_sem_give(&run->done);
}

static void clock_preemption_alarm(const struct device *dev, uint8_t chan, uint32_t ticks,
				   void *arg)
{
	struct k_timer *timer = arg;
	struct irq_run *run = k_timer_user_data_get(timer);

	ARG_UNUSED(dev);
	ARG_UNUSED(chan);
	ARG_UNUSED(ticks);

	record_event(run, LOW_ENTER);
	k_timer_start(timer, K_TICKS(1), K_NO_WAIT);
	k_busy_wait(k_ticks_to_us_ceil32(4));
	record_event(run, LOW_EXIT);
	k_sem_give(&run->done);
}

ZTEST(qcr373_irq, test_system_clock_preempts)
{
	struct irq_run run = {0};
	struct k_timer timer;
	const enum event expected[] = {
		LOW_ENTER,
		nlbits != 0U ? HIGH : LOW_EXIT,
		nlbits != 0U ? LOW_EXIT : HIGH,
	};
	int first;
	int second;

	k_sem_init(&run.done, 0, 2);
	k_timer_init(&timer, clock_expiry, NULL);
	k_timer_user_data_set(&timer, &run);
	/* Exercise the highest level assigned to peripherals. */
	riscv_clic_irq_priority_set(LOW_IRQ, nlbits != 0U ? BIT_MASK(nlbits) - 1U :
				   UINT8_MAX, 0U);
	zassert_ok(arm_alarm(low_timer, 300U, clock_preemption_alarm, &timer));
	first = k_sem_take(&run.done, TIMEOUT);
	second = k_sem_take(&run.done, TIMEOUT);
	k_timer_stop(&timer);
	riscv_clic_irq_priority_set(LOW_IRQ, nlbits == 1U ? 0U : LOW_PRIORITY, 0U);
	zassert_ok(counter_cancel_channel_alarm(low_timer, ALARM_CHAN));

	zassert_ok(first);
	zassert_ok(second);
	zassert_equal(atomic_get(&run.next_event), ARRAY_SIZE(expected));
	zassert_mem_equal(run.events, expected, sizeof(expected));
}

enum latency_mode {
	ACTIVE,
	NESTED,
	IDLE,
};

static int idle_until_alarm(struct irq_run *run, unsigned int key)
{
	bool clock_irq_enabled = irq_is_enabled(CLOCK_IRQ);
	int ret;

	/*
	 * Only the two peripheral alarms should wake WFI. The low timer is
	 * armed later as a backup in case the high timer interrupt is lost.
	 */
	irq_disable(CLOCK_IRQ);
	ret = counter_get_value(high_timer, &run->idle_at);
	if (ret == 0) {
		while (atomic_get(&run->next_event) == 0) {
			run->entered_idle = true;
			k_cpu_atomic_idle(key);
			key = irq_lock();
		}
	}
	if (clock_irq_enabled) {
		irq_enable(CLOCK_IRQ);
	}
	irq_unlock(key);
	return ret;
}

static uint32_t sample_latency(enum latency_mode mode)
{
	struct irq_run run = {
		.low_hold_us = mode == NESTED ? 4000U : 0U,
		.measure_nested = mode == NESTED,
	};
	int high_ret = 0;
	int low_ret = 0;
	int idle_ret = 0;
	int wait_ret;
	int nested_wait = 0;
	unsigned int key;

	k_sem_init(&run.done, 0, 2);
	key = irq_lock();
	if (mode != NESTED) {
		high_ret = arm_latency_alarm(&run);
	}
	if (mode == IDLE) {
		low_ret = arm_alarm(low_timer, 8000U, low_alarm, &run);
	} else if (mode == NESTED) {
		low_ret = arm_alarm(low_timer, 500U, low_alarm, &run);
	}
	if (mode == IDLE && high_ret == 0 && low_ret == 0) {
		idle_ret = idle_until_alarm(&run, key);
	} else {
		irq_unlock(key);
	}
	if (mode == ACTIVE) {
		k_busy_wait(4000U);
	}
	wait_ret = k_sem_take(&run.done, TIMEOUT);
	if (mode == NESTED) {
		nested_wait = k_sem_take(&run.done, TIMEOUT);
	}
	zassert_ok(counter_cancel_channel_alarm(high_timer, ALARM_CHAN));
	zassert_ok(counter_cancel_channel_alarm(low_timer, ALARM_CHAN));
	if (wait_ret != 0 || (run.events[0] == LOW_ENTER && mode == IDLE)) {
		printk("mode %d target %u armed_at %u fired %u first event %d\n",
		       mode, run.high_target, run.armed_at, run.high_ticks, run.events[0]);
	}
	zassert_ok(high_ret);
	zassert_ok(low_ret);
	zassert_ok(idle_ret);
	zassert_ok(wait_ret);
	zassert_ok(nested_wait);
	zassert_ok(run.arm_error);
	zassert_equal(run.high_hart, csr_read(mhartid));
	if (mode == IDLE) {
		zassert_true(run.entered_idle);
		zassert_true(run.high_target - run.idle_at <=
			     counter_us_to_ticks(high_timer, LATENCY_LEAD_US));
		zassert_equal(run.events[0], HIGH);
	}
	if (mode == NESTED) {
		zassert_true(run.low_active_at_high);
	}
	zassert_true(run.high_ticks - run.high_target < counter_us_to_ticks(high_timer, 1000U));
	return run.high_ticks - run.high_target;
}

static int compare_ticks(const void *left, const void *right)
{
	uint32_t a = *(const uint32_t *)left;
	uint32_t b = *(const uint32_t *)right;

	return (a > b) - (a < b);
}

static void measure_latency(enum latency_mode mode, const char *name)
{
	static uint32_t samples[LATENCY_SAMPLES];
	const size_t p99 = DIV_ROUND_UP(LATENCY_SAMPLES * 99U, 100U) - 1U;

	for (size_t i = 0; i < ARRAY_SIZE(samples); i++) {
		samples[i] = sample_latency(mode);
	}
	qsort(samples, ARRAY_SIZE(samples), sizeof(samples[0]), compare_ticks);
	printk("%s: n=%u freq=%u Hz min=%u median=%u p99=%u max=%u ticks\n",
	       name, LATENCY_SAMPLES, counter_get_frequency(high_timer), samples[0],
	       (samples[LATENCY_SAMPLES / 2U - 1U] + samples[LATENCY_SAMPLES / 2U]) / 2U,
	       samples[p99], samples[LATENCY_SAMPLES - 1U]);
}

ZTEST(qcr373_irq, test_latency)
{
	measure_latency(ACTIVE, "active");
	if (nlbits >= 2U) {
		measure_latency(NESTED, "nested");
	}
}

ZTEST(qcr373_irq, test_wfi_wake)
{
	measure_latency(IDLE, "WFI");
}

static void *setup(void)
{
	uint32_t cfg = sys_read32(ECLIC_BASE + CLIC_CFG_OFFSET);
	uint32_t info = sys_read32(ECLIC_BASE + CLIC_INFO_OFFSET);
	uint8_t width = FIELD_GET(CLIC_INFO_INTCTLBITS_MASK, info);
	uint8_t clock_ctl = sys_read8(ECLIC_BASE + CLIC_CTL_OFFSET(CLOCK_IRQ));

	nlbits = FIELD_GET(CLIC_CFG_NLBITS_MASK, cfg);
	zassert_equal(nlbits, MIN(CONFIG_CLIC_PARAMETER_MNLBITS, width));
	if (nlbits != 0U) {
		zassert_equal(clock_ctl >> (8U - nlbits), BIT_MASK(nlbits));
	} else {
		zassert_equal(clock_ctl >> (8U - width), 0U);
	}
	if (nlbits == 1U) {
		riscv_clic_irq_priority_set(HIGH_IRQ, 0U, 0U);
		riscv_clic_irq_priority_set(LOW_IRQ, 0U, 0U);
	}

	printk("ECLIC info=0x%08x cfg=0x%08x IRQ %u ctl=0x%02x IRQ %u ctl=0x%02x clock ctl=0x%02x hart=%lu\n",
	       info, cfg, HIGH_IRQ, sys_read8(ECLIC_BASE + CLIC_CTL_OFFSET(HIGH_IRQ)),
	       LOW_IRQ, sys_read8(ECLIC_BASE + CLIC_CTL_OFFSET(LOW_IRQ)), clock_ctl,
	       csr_read(mhartid));
	zassert_true(device_is_ready(high_timer));
	zassert_true(device_is_ready(low_timer));
	zassert_ok(counter_start(high_timer));
	zassert_ok(counter_start(low_timer));
	return NULL;
}

ZTEST_SUITE(qcr373_irq, NULL, setup, NULL, NULL, NULL);
