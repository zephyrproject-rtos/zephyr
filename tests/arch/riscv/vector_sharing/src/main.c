/*
 * Copyright (c) 2026 Yuzuki Tsuru
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Exercise the on-demand vector unit access and the vector context switching
 * implemented in arch/riscv/core/vector.c.
 */

#include <zephyr/irq_offload.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#define VREGS_SIZE (32 * CONFIG_RISCV_VECTOR_VLEN_MAX / 8)

/* e16, m2, ta, ma */
#define TEST_VTYPE 0xc9U
#define TEST_VL    5U

#define NUM_WORKERS       (2 * CONFIG_MP_MAX_NUM_CPUS + 1)
#define WORKER_LOOPS      100
#define WORKER_STACK_SIZE (2048 + CONFIG_TEST_EXTRA_STACK_SIZE)

extern void vector_regs_load(const uint8_t *buf, size_t vl, size_t vtype, size_t vcsr);
extern void vector_regs_store(uint8_t *buf);
extern uint32_t vector_fp_add(uint32_t a, uint32_t b);

static inline unsigned long vector_state(void)
{
	return z_riscv_status_read() & MSTATUS_VS;
}

static void fill_pattern(uint8_t *buf, uint8_t seed)
{
	for (size_t i = 0; i < VREGS_SIZE; i++) {
		buf[i] = (uint8_t)(seed + i + (i >> 8));
	}
}

static void load_context(uint8_t *buf, uint8_t seed)
{
	fill_pattern(buf, seed);
	vector_regs_load(buf, TEST_VL, TEST_VTYPE, seed & 0x7U);
}

/* Compare the live registers with what load_context() put there. */
static bool context_is_intact(uint8_t *buf, uint8_t seed)
{
	size_t size = 32 * csr_read(CSR_VLENB);

	if (csr_read(CSR_VL) != TEST_VL || csr_read(CSR_VTYPE) != TEST_VTYPE ||
	    csr_read(CSR_VCSR) != (seed & 0x7U)) {
		return false;
	}

	vector_regs_store(buf);
	for (size_t i = 0; i < size; i++) {
		if (buf[i] != (uint8_t)(seed + i + (i >> 8))) {
			return false;
		}
	}

	return true;
}

ZTEST(riscv_vector_sharing, test_access_state)
{
	static uint8_t buf[VREGS_SIZE];

	/* nothing has used the vector unit in this thread yet */
	zassert_equal(vector_state(), MSTATUS_VS_OFF);

	/* reading does not modify the context, which starts out as zero */
	vector_regs_store(buf);
	zassert_not_equal(vector_state(), MSTATUS_VS_OFF);
	for (size_t i = 0; i < 32 * csr_read(CSR_VLENB); i++) {
		zassert_equal(buf[i], 0, "byte %zu is 0x%02x", i, buf[i]);
	}

	load_context(buf, 1);
	zassert_equal(vector_state(), MSTATUS_VS_DIRTY);
	zassert_true(context_is_intact(buf, 1));
}

static void clobber_vectors(const void *arg)
{
	static uint8_t buf[VREGS_SIZE];

	ARG_UNUSED(arg);

	zassert_equal(vector_state(), MSTATUS_VS_OFF, "exceptions must start without access");
	load_context(buf, 0xf5);
	zassert_equal(z_riscv_status_read() & RV_STATUS_IE, 0, "IRQs must be disabled");
	zassert_true(context_is_intact(buf, 0xf5));
}

ZTEST(riscv_vector_sharing, test_exception)
{
	static uint8_t buf[VREGS_SIZE];

	load_context(buf, 0x20);
	irq_offload(clobber_vectors, NULL);
	zassert_not_equal(z_riscv_status_read() & RV_STATUS_IE, 0, "IRQs must be enabled");
	zassert_true(context_is_intact(buf, 0x20));
}

/* vstart is not zero when a vector instruction is interrupted halfway */
ZTEST(riscv_vector_sharing, test_vstart)
{
	static uint8_t buf[VREGS_SIZE];
	unsigned long vstart;

	load_context(buf, 0x31);
	csr_write(CSR_VSTART, 3);
	irq_offload(clobber_vectors, NULL);
	vstart = csr_read(CSR_VSTART);
	csr_write(CSR_VSTART, 0);

	zassert_equal(vstart, 3, "vstart is %lu", vstart);
	zassert_true(context_is_intact(buf, 0x31));
}

ZTEST(riscv_vector_sharing, test_vector_fp)
{
	/* make the vector instruction the one that claims the FPU */
	zassert_ok(k_float_disable(k_current_get()));

	/* 1.5f + 2.25f == 3.75f */
	zassert_equal(vector_fp_add(0x3fc00000U, 0x40100000U), 0x40700000U);
}

ZTEST_USER(riscv_vector_sharing, test_user)
{
	uint8_t buf[VREGS_SIZE];

	load_context(buf, 0x42);
	for (int i = 0; i < 10; i++) {
		k_msleep(1);
		zassert_true(context_is_intact(buf, 0x42));
	}
}

static K_THREAD_STACK_ARRAY_DEFINE(worker_stacks, NUM_WORKERS, WORKER_STACK_SIZE);
static struct k_thread workers[NUM_WORKERS];
static atomic_t num_corrupted;
static atomic_t num_timer_irqs;

static void timer_isr(struct k_timer *timer)
{
	static uint8_t buf[VREGS_SIZE];

	ARG_UNUSED(timer);

	load_context(buf, 0xe7);
	atomic_inc(&num_timer_irqs);
}

static void worker(void *p1, void *p2, void *p3)
{
	static uint8_t bufs[NUM_WORKERS][VREGS_SIZE];
	unsigned int id = POINTER_TO_UINT(p1);

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	for (unsigned int i = 0; i < WORKER_LOOPS; i++) {
		uint8_t seed = (uint8_t)(id * 37U + i);

		load_context(bufs[id], seed);
		/* alternate between being preempted and blocking */
		if ((i % 4U) == 0U) {
			k_msleep(1);
		} else {
			k_busy_wait(1500);
		}
		if (!context_is_intact(bufs[id], seed)) {
			atomic_inc(&num_corrupted);
		}
	}
}

/*
 * More threads than CPUs, so that they preempt each other and move between
 * CPUs, with a timer interrupt handler that uses the vector unit as well.
 */
ZTEST(riscv_vector_sharing, test_preemption)
{
	struct k_timer timer;

	atomic_clear(&num_corrupted);
	k_timer_init(&timer, timer_isr, NULL);
	k_timer_start(&timer, K_MSEC(2), K_MSEC(2));

	for (unsigned int i = 0; i < NUM_WORKERS; i++) {
		k_thread_create(&workers[i], worker_stacks[i], WORKER_STACK_SIZE, worker,
				UINT_TO_POINTER(i), NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	}
	for (unsigned int i = 0; i < NUM_WORKERS; i++) {
		zassert_ok(k_thread_join(&workers[i], K_FOREVER));
	}
	k_timer_stop(&timer);

	zassert_equal(atomic_get(&num_corrupted), 0, "%ld corrupted contexts",
		      atomic_get(&num_corrupted));
	zassert_true(atomic_get(&num_timer_irqs) > 0);
}

#ifdef CONFIG_SCHED_CPU_MASK
static K_SEM_DEFINE(migrate_sem, 0, 1);
static K_SEM_DEFINE(migrated_sem, 0, 1);

static void migrating_thread(void *p1, void *p2, void *p3)
{
	static uint8_t buf[VREGS_SIZE];

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/* CPU 0, then CPU 1 with another content, then CPU 0 again */
	for (uint8_t i = 0; i < 3; i++) {
		k_sem_take(&migrate_sem, K_FOREVER);
		if (i > 0 && !context_is_intact(buf, i)) {
			atomic_inc(&num_corrupted);
		}
		load_context(buf, i + 1);
		k_sem_give(&migrated_sem);
	}
}

/*
 * A thread that returns to a CPU must not take the registers it left there for
 * its current context.
 */
ZTEST(riscv_vector_sharing, test_migration)
{
	static const int cpus[] = {0, 1, 0};

	atomic_clear(&num_corrupted);
	k_thread_create(&workers[0], worker_stacks[0], WORKER_STACK_SIZE, migrating_thread,
			NULL, NULL, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	for (size_t i = 0; i < ARRAY_SIZE(cpus); i++) {
		/* fails until the thread is waiting for the semaphore */
		zassert_true(WAIT_FOR(k_thread_cpu_pin(&workers[0], cpus[i]) == 0, 1000000,
				      k_msleep(1)));
		k_sem_give(&migrate_sem);
		zassert_ok(k_sem_take(&migrated_sem, K_SECONDS(1)));
	}
	zassert_ok(k_thread_join(&workers[0], K_SECONDS(1)));

	zassert_equal(atomic_get(&num_corrupted), 0);
}
#endif /* CONFIG_SCHED_CPU_MASK */

ZTEST_SUITE(riscv_vector_sharing, NULL, NULL, NULL, NULL, NULL);
