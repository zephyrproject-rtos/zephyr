/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#define WORKER_STACK_SIZE 2048U
#define OWNER_FPU_PATTERN     0x1122334455667788ULL
#define REQUESTER_FPU_PATTERN 0x8877665544332211ULL

struct flush_ctx {
	k_tid_t owner_tid;
	atomic_t owner_ready;
	atomic_t owner_ok;
	atomic_t requester_ok;
};

static K_THREAD_STACK_DEFINE(owner_stack, WORKER_STACK_SIZE);
static K_THREAD_STACK_DEFINE(requester_stack, WORKER_STACK_SIZE);

static void fpu_owner_entry(void *p1, void *p2, void *p3)
{
	struct flush_ctx *ctx = p1;
	uint64_t expected = OWNER_FPU_PATTERN;
	uint64_t fpu_after = 0;
	void *owner_before;
	void *owner_after;
	uint32_t start;
	uint32_t timeout;
	unsigned int key;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/*
	 * Load a known pattern into a callee-saved FP register so it lives in
	 * the hardware FPU across the IRQ-locked arch_spin_relax() flush and
	 * must be restored from saved_fp_context on the read after unlock.
	 */
	__asm__ volatile ("fmov d8, %x0" : : "r" (expected) : "d8", "memory");

	/*
	 * Hold an IRQ lock on CPU 0 while owning live FPU state and service
	 * CPU 1's k_float_disable() flush request through arch_spin_relax().
	 */
	timeout = sys_clock_hw_cycles_per_sec();
	key = arch_irq_lock();
	owner_before = atomic_ptr_get(&arch_curr_cpu()->arch.fpu_owner);
	atomic_set(&ctx->owner_ready, 1);

	/*
	 * k_float_disable() on CPU 1 returns as soon as the flush request is
	 * published and the SGI is raised, without waiting for CPU 0. Keep
	 * calling arch_spin_relax() until the local FPU owner is cleared.
	 */
	start = k_cycle_get_32();
	do {
		arch_spin_relax();
		owner_after = atomic_ptr_get(&arch_curr_cpu()->arch.fpu_owner);
	} while ((owner_after != NULL) && ((k_cycle_get_32() - start) < timeout));

	arch_irq_unlock(key);

	__asm__ volatile ("fmov %x0, d8" : "=r" (fpu_after) : : "memory");

	zassert_equal(owner_before, ctx->owner_tid,
		      "Expected owner thread to own local FPU before flush");
	zassert_is_null(owner_after,
			"arch_spin_relax() did not flush local FPU owner");
	zassert_equal(fpu_after, expected,
		      "Owner FPU register value corrupted after flush");
	atomic_set(&ctx->owner_ok, 1);
}

static void flush_requester_entry(void *p1, void *p2, void *p3)
{
	struct flush_ctx *ctx = p1;
	uint64_t expected = REQUESTER_FPU_PATTERN;
	uint64_t fpu_after = 0;
	uint32_t start;
	uint32_t timeout;
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	__asm__ volatile ("fmov d8, %x0" : : "r" (expected) : "d8", "memory");

	timeout = sys_clock_hw_cycles_per_sec();
	start = k_cycle_get_32();
	while ((atomic_get(&ctx->owner_ready) == 0) &&
	       ((k_cycle_get_32() - start) < timeout)) {
		k_busy_wait(50U);
	}
	zassert_equal(atomic_get(&ctx->owner_ready), 1, "Owner thread did not become ready");

	ret = k_float_disable(ctx->owner_tid);
	zassert_equal(ret, 0, "k_float_disable() failed");

	__asm__ volatile ("fmov %x0, d8" : "=r" (fpu_after) : : "memory");
	zassert_equal(fpu_after, expected, "Requester FPU register value corrupted");
	atomic_set(&ctx->requester_ok, 1);
}

ZTEST(arm64_fpu_sharing, test_spin_relax_irq_locked_flushes_fpu)
{
	static struct flush_ctx ctx;
	static struct k_thread owner_thread;
	static struct k_thread requester_thread;
	k_tid_t requester_tid;
	int ret;

	zassert_true(arch_num_cpus() >= 2U, "SMP test requires at least 2 CPUs");

	atomic_clear(&ctx.owner_ready);
	atomic_clear(&ctx.owner_ok);
	atomic_clear(&ctx.requester_ok);

	ctx.owner_tid = k_thread_create(&owner_thread, owner_stack,
					K_THREAD_STACK_SIZEOF(owner_stack),
					fpu_owner_entry, &ctx, NULL, NULL,
					K_PRIO_PREEMPT(0), 0, K_FOREVER);
	requester_tid = k_thread_create(&requester_thread, requester_stack,
					K_THREAD_STACK_SIZEOF(requester_stack),
					flush_requester_entry, &ctx, NULL, NULL,
					K_PRIO_PREEMPT(0), 0, K_FOREVER);

	ret = k_thread_cpu_pin(ctx.owner_tid, 0);
	zassert_equal(ret, 0, "Failed to pin owner thread to CPU 0");
	ret = k_thread_cpu_pin(requester_tid, 1);
	zassert_equal(ret, 0, "Failed to pin requester thread to CPU 1");

	k_thread_start(ctx.owner_tid);
	k_thread_start(requester_tid);

	ret = k_thread_join(ctx.owner_tid, K_SECONDS(2));
	zassert_equal(ret, 0, "Owner thread did not finish");
	ret = k_thread_join(requester_tid, K_SECONDS(2));
	zassert_equal(ret, 0, "Requester thread did not finish");
	zassert_equal(atomic_get(&ctx.owner_ok), 1, "Owner thread checks failed");
	zassert_equal(atomic_get(&ctx.requester_ok), 1, "Requester thread checks failed");
}

ZTEST_SUITE(arm64_fpu_sharing, NULL, NULL, NULL, NULL, NULL);
