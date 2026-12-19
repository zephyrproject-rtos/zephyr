/*
 * Copyright (c) 2026 Process Mission
 *
 * Demand paging must preserve domain-private partition mappings: a
 * partition added to a memory domain with user permissions must remain
 * user-accessible after the kernel pages its backing frames out and
 * back in.
 *
 * Boot image pages are pinned at boot (kernel/mmu.c: z_mem_manage_init()),
 * so the partition is placed over a page-aligned static buffer that
 * k_mem_unpin() makes evictable.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/app_memory/mem_domain.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/kernel/mm/demand_paging.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <kernel_arch_interface.h>

#include "common.h"

static char part_page[CONFIG_MMU_PAGE_SIZE] __aligned(CONFIG_MMU_PAGE_SIZE);
K_MEM_PARTITION_DEFINE(test_part, part_page, sizeof(part_page), K_MEM_PARTITION_P_RW_U_RW);

static void domain_sync_before(void *data)
{
	struct k_mem_domain *domain = k_current_get()->mem_domain_info.mem_domain;

	ARG_UNUSED(data);

	zassert_not_null(domain, "test thread has no memory domain");

	/* write a marker so we can verify the contents survive the cycle */
	part_page[0] = 0x5a;

	/* hand the page to the test domain as a private U_RW partition */
	zassert_equal(k_mem_domain_add_partition(domain, &test_part), 0,
		      "k_mem_domain_add_partition failed");

	/* boot pages are pinned; make this one evictable */
	k_mem_unpin(part_page, CONFIG_MMU_PAGE_SIZE);

	/* simulate an eviction + refill cycle, as demand paging would do */
	zassert_equal(k_mem_page_out(part_page, CONFIG_MMU_PAGE_SIZE), 0, "k_mem_page_out failed");
	k_mem_page_in(part_page, CONFIG_MMU_PAGE_SIZE);
}

ZTEST_USER(demand_paging_domain_sync, test_partition_perms_after_page_out_in)
{
	/* the private U_RW mapping must still be there */
	zassert_equal(part_page[0], 0x5a, "partition contents lost, got 0x%hhx", part_page[0]);

	part_page[1] = 0xa5;
	zassert_equal(part_page[1], (char)0xa5, "partition no longer writable");

	part_page[0] = 0;
	part_page[1] = 0;
}

ZTEST_SUITE(demand_paging_domain_sync, NULL, NULL, domain_sync_before, NULL, NULL);

static char ro_part_page[CONFIG_MMU_PAGE_SIZE] __aligned(CONFIG_MMU_PAGE_SIZE);
K_MEM_PARTITION_DEFINE(ro_test_part, ro_part_page, sizeof(ro_part_page),
		       K_MEM_PARTITION_P_RO_U_RO);
K_THREAD_STACK_DEFINE(ro_bad_stack, 2048);
static struct k_thread ro_bad_thread;
static volatile bool ro_write_succeeded;

static void ro_bad_entry(void *p1, void *p2, void *p3)
{
	volatile char *page = p1;

#if defined(CONFIG_ARM64) && defined(CONFIG_USERSPACE)
	if (p2 != NULL) {
		/*
		 * Simulate the cross-CPU domain-migration window after
		 * arch_mem_domain_thread_add() updates thread->arch.ptables
		 * before z_arm64_mem_cfg_ipi() switches hardware TTBR0_EL1.
		 */
		k_current_get()->arch.ptables = p2;
	}
#else
	ARG_UNUSED(p2);
#endif
	ARG_UNUSED(p3);

	(void)page[0];
	page[1] = 0xa5;
	ro_write_succeeded = true;
}

static void read_only_before(void *data)
{
	struct k_mem_domain *domain = k_current_get()->mem_domain_info.mem_domain;
	static bool ro_part_initialized;

	ARG_UNUSED(data);

	if (!ro_part_initialized) {
		ro_part_page[0] = 0x5a;
		zassert_equal(k_mem_domain_add_partition(domain, &ro_test_part), 0,
			      "k_mem_domain_add_partition failed");

		k_mem_unpin(ro_part_page, CONFIG_MMU_PAGE_SIZE);
		ro_part_initialized = true;
	}
	zassert_equal(k_mem_page_out(ro_part_page, CONFIG_MMU_PAGE_SIZE), 0,
		      "k_mem_page_out failed");
	k_mem_page_in(ro_part_page, CONFIG_MMU_PAGE_SIZE);
}

static void run_ro_write_fault_test(uint32_t thread_options, void *stale_ptables)
{
	struct k_mem_domain *domain = k_current_get()->mem_domain_info.mem_domain;
	int join_ret;

	zassert_not_null(domain, "test thread has no memory domain");
	k_thread_create(&ro_bad_thread, ro_bad_stack, K_THREAD_STACK_SIZEOF(ro_bad_stack),
			ro_bad_entry, ro_part_page, stale_ptables, NULL, K_PRIO_PREEMPT(1),
			thread_options, K_FOREVER);
	zassert_equal(k_mem_domain_add_thread(domain, &ro_bad_thread), 0,
		      "k_mem_domain_add_thread failed");

#if defined(CONFIG_ARM64)
	last_fault_reason = UINT_MAX;
	last_fault_spsr = 0ULL;
	last_fault_far = 0ULL;
#endif
	ro_write_succeeded = false;
	expect_fault = true;
	k_thread_start(&ro_bad_thread);
	join_ret = k_thread_join(&ro_bad_thread, K_SECONDS(10));
	expect_fault = false;
	if (join_ret != 0) {
		k_thread_abort(&ro_bad_thread);
		(void)k_thread_join(&ro_bad_thread, K_SECONDS(10));
	}
	zassert_ok(join_ret, "faulting thread was not aborted");
	zassert_false(ro_write_succeeded, "read-only partition accepted a write");

#if defined(CONFIG_ARM64)
	zassert_equal(last_fault_reason, K_ERR_CPU_EXCEPTION, "unexpected fatal reason %u",
		      last_fault_reason);
	if ((thread_options & K_USER) != 0U) {
		zassert_equal(last_fault_spsr & SPSR_MODE_MASK, SPSR_MODE_EL0T,
			      "expected EL0 fault, got SPSR %#llx",
			      (unsigned long long)last_fault_spsr);
	} else {
		zassert_not_equal(last_fault_spsr & SPSR_MODE_MASK, SPSR_MODE_EL0T,
				  "expected EL1 fault, got SPSR %#llx",
				  (unsigned long long)last_fault_spsr);
	}
	zassert_equal(last_fault_far, (uint64_t)(uintptr_t)&ro_part_page[1],
		      "unexpected fault FAR %#llx (expected write at %p)",
		      (unsigned long long)last_fault_far, (void *)&ro_part_page[1]);
	zassert_false(arch_page_info_get(ro_part_page, NULL, false) & ARCH_DATA_PAGE_DIRTY,
		      "read-only partition write marked the page dirty");
#endif
}

ZTEST(demand_paging_read_only, test_user_write_to_read_only_partition_is_fatal)
{
	run_ro_write_fault_test(K_USER, NULL);
}

ZTEST(demand_paging_read_only, test_el1_write_to_read_only_partition_is_fatal)
{
	if (!IS_ENABLED(CONFIG_ARM64)) {
		/* x86 supervisor mode does not trap ring-0 writes on P_RO_U_RO partitions. */
		ztest_test_skip();
	}

	run_ro_write_fault_test(0U, NULL);
}

ZTEST(demand_paging_read_only, test_el1_write_uses_hw_ttbr0_over_stale_ptables)
{
#if defined(CONFIG_ARM64) && defined(CONFIG_USERSPACE)
	static struct k_mem_domain alt_domain;

	zassert_ok(k_mem_domain_init(&alt_domain, 0U, NULL), "k_mem_domain_init failed");
	run_ro_write_fault_test(0U, &alt_domain.arch.ptables);
	zassert_ok(k_mem_domain_deinit(&alt_domain), "k_mem_domain_deinit failed");
#else
	ztest_test_skip();
#endif
}

#if defined(CONFIG_ARM64) && defined(CONFIG_USERSPACE)
static char hw_rw_part_page[CONFIG_MMU_PAGE_SIZE] __aligned(CONFIG_MMU_PAGE_SIZE);
K_MEM_PARTITION_DEFINE(hw_rw_part, hw_rw_part_page, sizeof(hw_rw_part_page),
		       K_MEM_PARTITION_P_RW_U_RW);
K_MEM_PARTITION_DEFINE(hw_ro_stale_part, hw_rw_part_page, sizeof(hw_rw_part_page),
		       K_MEM_PARTITION_P_RO_U_RO);

static void hw_ttbr0_recover_entry(void *p1, void *p2, void *p3)
{
	volatile char *page = p1;
	void *orig_ptables = k_current_get()->arch.ptables;

	ARG_UNUSED(p3);

	k_current_get()->arch.ptables = p2;
	page[1] = 0x5c;
	k_current_get()->arch.ptables = orig_ptables;
	ro_write_succeeded = true;
}
#endif

ZTEST(demand_paging_read_only, test_el1_write_recovers_with_hw_ttbr0_over_ro_ptables)
{
#if defined(CONFIG_ARM64) && defined(CONFIG_USERSPACE)
	static struct k_mem_domain rw_domain;
	static struct k_mem_domain ro_stale_domain;
	struct k_mem_partition *rw_ptn = &hw_rw_part;
	struct k_mem_partition *ro_ptn = &hw_ro_stale_part;
	int join_ret;

	zassert_ok(k_mem_domain_init(&rw_domain, 1U, &rw_ptn), "rw k_mem_domain_init failed");
	zassert_ok(k_mem_domain_init(&ro_stale_domain, 1U, &ro_ptn), "ro k_mem_domain_init failed");

	hw_rw_part_page[0] = 0x5a;
	hw_rw_part_page[1] = 0;
	k_mem_unpin(hw_rw_part_page, CONFIG_MMU_PAGE_SIZE);
	zassert_equal(k_mem_page_out(hw_rw_part_page, CONFIG_MMU_PAGE_SIZE), 0,
		      "k_mem_page_out failed");
	k_mem_page_in(hw_rw_part_page, CONFIG_MMU_PAGE_SIZE);

	k_thread_create(&ro_bad_thread, ro_bad_stack, K_THREAD_STACK_SIZEOF(ro_bad_stack),
			hw_ttbr0_recover_entry, hw_rw_part_page, &ro_stale_domain.arch.ptables,
			NULL, K_PRIO_COOP(0), 0U, K_FOREVER);
	zassert_equal(k_mem_domain_add_thread(&rw_domain, &ro_bad_thread), 0,
		      "k_mem_domain_add_thread failed");

	last_fault_reason = UINT_MAX;
	ro_write_succeeded = false;
	expect_fault = false;
	k_thread_start(&ro_bad_thread);
	join_ret = k_thread_join(&ro_bad_thread, K_SECONDS(10));
	if (join_ret != 0) {
		k_thread_abort(&ro_bad_thread);
		(void)k_thread_join(&ro_bad_thread, K_SECONDS(10));
	}

	zassert_ok(k_mem_domain_deinit(&rw_domain), "rw k_mem_domain_deinit failed");
	zassert_ok(k_mem_domain_deinit(&ro_stale_domain), "ro k_mem_domain_deinit failed");

	zassert_ok(join_ret, "EL1 write recovery thread failed to join");
	zassert_true(ro_write_succeeded, "EL1 write did not recover via active hardware TTBR0_EL1");
	zassert_equal(last_fault_reason, UINT_MAX, "unexpected fatal fault (%u)",
		      last_fault_reason);
	zassert_equal(hw_rw_part_page[1], 0x5c, "written byte lost (%#x)",
		      (unsigned int)(uint8_t)hw_rw_part_page[1]);
	zassert_true((arch_page_info_get(hw_rw_part_page, NULL, false) & ARCH_DATA_PAGE_DIRTY) !=
			     0U,
		     "recovered EL1 write did not mark the page dirty");
#else
	ztest_test_skip();
#endif
}

#if defined(CONFIG_ARM64)
static void sttr_bad_entry(void *p1, void *p2, void *p3)
{
	volatile uint32_t *target = p1;
	uint32_t val = 0xa5U;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	__asm__ volatile("sttr %w0, [%1]" : : "r"(val), "r"(target) : "memory");
	ro_write_succeeded = true;
}

static void stale_syscall_oops_entry(void *p1, void *p2, void *p3)
{
	volatile char *page = p1;
	struct arch_esf dummy_esf = {0};

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/*
	 * Trigger a valid EL1 demand page fault first so ESR_EL1 and FAR_EL1
	 * retain that resolved abort when arch_syscall_oops() runs.
	 */
	(void)page[0];
	arch_syscall_oops(&dummy_esf);
}
#endif

ZTEST(demand_paging_read_only, test_el1_sttr_to_kernel_only_page_is_fatal)
{
#if defined(CONFIG_ARM64)
	char *sttr_page = k_mem_map(CONFIG_MMU_PAGE_SIZE, K_MEM_PERM_RW);
	int join_ret;
	uint32_t written;

	zassert_not_null(sttr_page, "k_mem_map failed");
	sttr_page[0] = 0x5a;
	*(volatile uint32_t *)&sttr_page[4] = 0U;

	k_thread_create(&ro_bad_thread, ro_bad_stack, K_THREAD_STACK_SIZEOF(ro_bad_stack),
			sttr_bad_entry, &sttr_page[4], NULL, NULL, K_PRIO_PREEMPT(1), 0U,
			K_FOREVER);

	last_fault_reason = UINT_MAX;
	last_fault_spsr = 0ULL;
	last_fault_far = 0ULL;
	ro_write_succeeded = false;
	expect_fault = true;
	k_thread_start(&ro_bad_thread);
	join_ret = k_thread_join(&ro_bad_thread, K_SECONDS(10));
	expect_fault = false;
	if (join_ret != 0) {
		k_thread_abort(&ro_bad_thread);
		(void)k_thread_join(&ro_bad_thread, K_SECONDS(10));
	}

	written = *(volatile uint32_t *)&sttr_page[4];
	k_mem_unmap(sttr_page, CONFIG_MMU_PAGE_SIZE);

	zassert_ok(join_ret, "STTR faulting thread was not aborted");
	zassert_false(ro_write_succeeded, "STTR to EL1-only resident page succeeded");
	zassert_equal(written, 0U, "STTR modified target word");
	zassert_equal(last_fault_reason, K_ERR_CPU_EXCEPTION, "unexpected fatal reason %u",
		      last_fault_reason);
	zassert_not_equal(last_fault_spsr & SPSR_MODE_MASK, SPSR_MODE_EL0T,
			  "expected EL1 fault, got SPSR %#llx",
			  (unsigned long long)last_fault_spsr);
	zassert_equal(last_fault_far, (uint64_t)(uintptr_t)&sttr_page[4],
		      "unexpected STTR fault FAR %#llx", (unsigned long long)last_fault_far);
#else
	ztest_test_skip();
#endif
}

ZTEST(demand_paging_read_only, test_el1_perm_fault_retry_decode)
{
#if defined(CONFIG_ARM64)
	/* Normal EL1 stores that must retry when AP_RO was already cleared. */
	const uint32_t retry_insns[] = {
		sys_cpu_to_le32(0xb9000020U), /* str w0, [x1] */
		sys_cpu_to_le32(0xf8226820U), /* str x0, [x1, x2] */
		sys_cpu_to_le32(0xf8010020U), /* stur x0, [x1, #16] */
		sys_cpu_to_le32(0xf8010c20U), /* str x0, [x1, #16]! */
	};
	/* Unprivileged stores (STTR*) that must remain fatal. */
	const uint32_t unpriv_insns[] = {
		sys_cpu_to_le32(0x38000820U), /* sttrb w0, [x1] */
		sys_cpu_to_le32(0x78000820U), /* sttrh w0, [x1] */
		sys_cpu_to_le32(0xb8000820U), /* sttr w0, [x1] */
		sys_cpu_to_le32(0xf8100820U), /* sttr x0, [x1, #-256] */
	};
	const uint64_t esr_el1_write_perm = (0x25ULL << ESR_EC_SHIFT) | BIT64(6) | 0x0fULL;
	char *page = k_mem_map(CONFIG_MMU_PAGE_SIZE, K_MEM_PERM_RW);
	char *elr_page = k_mem_map(CONFIG_MMU_PAGE_SIZE, K_MEM_PERM_RW);
	struct arch_esf esf = {0};
	unsigned int irq_key;
	bool ret;

	zassert_not_null(page, "k_mem_map failed");
	zassert_not_null(elr_page, "k_mem_map failed");
	page[0] = 0x5a;
	*(volatile uint32_t *)elr_page = unpriv_insns[0];

	for (size_t i = 0U; i < ARRAY_SIZE(retry_insns); i++) {
		esf.elr = (uint64_t)(uintptr_t)&retry_insns[i];
		irq_key = arch_irq_lock();
		ret = z_arm64_do_demand_paging(&esf, esr_el1_write_perm, (uint64_t)(uintptr_t)page);
		arch_irq_unlock(irq_key);
		zassert_true(ret, "normal EL1 store %zu was not retried", i);
	}

	for (size_t i = 0U; i < ARRAY_SIZE(unpriv_insns); i++) {
		esf.elr = (uint64_t)(uintptr_t)&unpriv_insns[i];
		irq_key = arch_irq_lock();
		ret = z_arm64_do_demand_paging(&esf, esr_el1_write_perm, (uint64_t)(uintptr_t)page);
		arch_irq_unlock(irq_key);
		zassert_false(ret, "unprivileged store %zu was unexpectedly retried", i);
	}

	irq_key = arch_irq_lock();
	ret = z_arm64_do_demand_paging(NULL, esr_el1_write_perm, (uint64_t)(uintptr_t)page);
	arch_irq_unlock(irq_key);
	zassert_false(ret, "NULL ESF was unexpectedly retried");

	esf.elr = (uint64_t)(uintptr_t)&retry_insns[0] + 2ULL;
	irq_key = arch_irq_lock();
	ret = z_arm64_do_demand_paging(&esf, esr_el1_write_perm, (uint64_t)(uintptr_t)page);
	arch_irq_unlock(irq_key);
	zassert_false(ret, "unaligned ELR was unexpectedly retried");

	esf.elr = (uint64_t)(uintptr_t)elr_page;
	zassert_ok(k_mem_page_out(elr_page, CONFIG_MMU_PAGE_SIZE), "k_mem_page_out failed");
	irq_key = arch_irq_lock();
	ret = z_arm64_do_demand_paging(&esf, esr_el1_write_perm, (uint64_t)(uintptr_t)page);
	arch_irq_unlock(irq_key);
	zassert_true(ret, "paged-out ELR was not retried");

	k_mem_page_in(elr_page, CONFIG_MMU_PAGE_SIZE);
	zassert_equal(arch_page_info_get(elr_page, NULL, true) & ARCH_DATA_PAGE_ACCESSED,
		      ARCH_DATA_PAGE_ACCESSED, "ELR page was not accessed");
	irq_key = arch_irq_lock();
	ret = z_arm64_do_demand_paging(&esf, esr_el1_write_perm, (uint64_t)(uintptr_t)page);
	arch_irq_unlock(irq_key);
	zassert_true(ret, "ELR page without AF was not retried");

	k_mem_unmap(elr_page, CONFIG_MMU_PAGE_SIZE);
	k_mem_unmap(page, CONFIG_MMU_PAGE_SIZE);
#else
	ztest_test_skip();
#endif
}

ZTEST(demand_paging_read_only, test_syscall_oops_with_stale_paging_regs)
{
#if defined(CONFIG_ARM64)
	char *oops_page = k_mem_map(CONFIG_MMU_PAGE_SIZE, K_MEM_PERM_RW);
	int join_ret;

	zassert_not_null(oops_page, "k_mem_map failed");
	oops_page[0] = 0x5a;
	zassert_equal(k_mem_page_out(oops_page, CONFIG_MMU_PAGE_SIZE), 0, "k_mem_page_out failed");

	k_thread_create(&ro_bad_thread, ro_bad_stack, K_THREAD_STACK_SIZEOF(ro_bad_stack),
			stale_syscall_oops_entry, oops_page, NULL, NULL, K_PRIO_PREEMPT(1), 0U,
			K_FOREVER);

	last_fault_reason = UINT_MAX;
	expect_fault = true;
	k_thread_start(&ro_bad_thread);
	join_ret = k_thread_join(&ro_bad_thread, K_SECONDS(10));
	expect_fault = false;
	if (join_ret != 0) {
		k_thread_abort(&ro_bad_thread);
		(void)k_thread_join(&ro_bad_thread, K_SECONDS(10));
	}

	k_mem_unmap(oops_page, CONFIG_MMU_PAGE_SIZE);

	zassert_ok(join_ret, "arch_syscall_oops thread was not aborted");
	zassert_equal(last_fault_reason, K_ERR_KERNEL_OOPS, "expected K_ERR_KERNEL_OOPS, got %u",
		      last_fault_reason);
#else
	ztest_test_skip();
#endif
}

#if defined(CONFIG_ARM64) && defined(CONFIG_SMP) && (CONFIG_MP_MAX_NUM_CPUS >= 2) &&               \
	defined(CONFIG_SCHED_CPU_MASK)
#define SMP_CLEAN_WRITE_ITERS      200U
#define SMP_CLEAN_WRITE_TIMEOUT_MS 10000

K_THREAD_STACK_DEFINE(smp_clean_write_stack_0, 2048);
K_THREAD_STACK_DEFINE(smp_clean_write_stack_1, 2048);
static struct k_thread smp_clean_write_thread_0;
static struct k_thread smp_clean_write_thread_1;

struct smp_clean_write_ctx {
	uint8_t *page;
	struct k_sem start_sem;
	struct k_sem ready_sem;
	struct k_sem done_sem;
	atomic_t stop;
	atomic_t go;
	atomic_t active[2];
	atomic_t overlaps;
	atomic_t cpu[2];
	volatile uint8_t marker[2];
};

static void smp_clean_write_entry(void *p1, void *p2, void *p3)
{
	struct smp_clean_write_ctx *ctx = p1;
	int id = (int)(intptr_t)p2;
	atomic_val_t seq = 1;

	ARG_UNUSED(p3);

	atomic_set(&ctx->cpu[id], (atomic_val_t)arch_curr_cpu()->id);

	for (;;) {
		(void)k_sem_take(&ctx->start_sem, K_FOREVER);
		if (atomic_get(&ctx->stop) != 0) {
			return;
		}
		k_sem_give(&ctx->ready_sem);
		while (atomic_get(&ctx->go) < seq) {
			if (atomic_get(&ctx->stop) != 0) {
				return;
			}
			arch_nop();
		}
		atomic_set(&ctx->active[id], 1);
		if (atomic_get(&ctx->active[1 - id]) != 0) {
			atomic_inc(&ctx->overlaps);
		}
		ctx->page[4U + (size_t)id] = ctx->marker[id];
		atomic_set(&ctx->active[id], 0);
		k_sem_give(&ctx->done_sem);
		seq++;
	}
}

static void smp_clean_write_join(struct smp_clean_write_ctx *ctx)
{
	atomic_set(&ctx->stop, 1);
	k_sem_give(&ctx->start_sem);
	k_sem_give(&ctx->start_sem);
	zassert_ok(k_thread_join(&smp_clean_write_thread_0, K_SECONDS(10)),
		   "writer 0 thread did not terminate");
	zassert_ok(k_thread_join(&smp_clean_write_thread_1, K_SECONDS(10)),
		   "writer 1 thread did not terminate");
}
#endif

ZTEST(demand_paging_read_only, test_smp_concurrent_el1_write_clean_page)
{
#if defined(CONFIG_ARM64) && defined(CONFIG_SMP) && (CONFIG_MP_MAX_NUM_CPUS >= 2) &&               \
	defined(CONFIG_SCHED_CPU_MASK)
	struct smp_clean_write_ctx ctx;
	uint8_t *page = k_mem_map(CONFIG_MMU_PAGE_SIZE, K_MEM_PERM_RW);
	uintptr_t flags;

	if (arch_num_cpus() < 2U) {
		ztest_test_skip();
	}

	zassert_not_null(page, "k_mem_map failed");
	page[4] = 0U;
	page[5] = 0U;

	ctx.page = page;
	k_sem_init(&ctx.start_sem, 0U, 2U);
	k_sem_init(&ctx.ready_sem, 0U, 2U);
	k_sem_init(&ctx.done_sem, 0U, 2U);
	atomic_set(&ctx.stop, 0);
	atomic_set(&ctx.go, 0);
	atomic_set(&ctx.active[0], 0);
	atomic_set(&ctx.active[1], 0);
	atomic_set(&ctx.overlaps, 0);
	atomic_set(&ctx.cpu[0], -1);
	atomic_set(&ctx.cpu[1], -1);

	k_thread_create(&smp_clean_write_thread_0, smp_clean_write_stack_0,
			K_THREAD_STACK_SIZEOF(smp_clean_write_stack_0), smp_clean_write_entry, &ctx,
			(void *)(intptr_t)0, NULL, K_PRIO_PREEMPT(0), 0U, K_FOREVER);
	k_thread_create(&smp_clean_write_thread_1, smp_clean_write_stack_1,
			K_THREAD_STACK_SIZEOF(smp_clean_write_stack_1), smp_clean_write_entry, &ctx,
			(void *)(intptr_t)1, NULL, K_PRIO_PREEMPT(0), 0U, K_FOREVER);
	zassert_ok(k_thread_cpu_pin(&smp_clean_write_thread_0, 0), "failed to pin writer 0");
	zassert_ok(k_thread_cpu_pin(&smp_clean_write_thread_1, 1), "failed to pin writer 1");
	k_thread_start(&smp_clean_write_thread_0);
	k_thread_start(&smp_clean_write_thread_1);

	for (uint32_t i = 0U; i < SMP_CLEAN_WRITE_ITERS; i++) {
		atomic_val_t seq = (atomic_val_t)(i + 1U);

		ctx.marker[0] = (uint8_t)(0x40U + (i & 0x3fU));
		ctx.marker[1] = (uint8_t)(0x80U + (i & 0x3fU));

		zassert_ok(k_mem_page_out(page, CONFIG_MMU_PAGE_SIZE),
			   "k_mem_page_out failed at iter %u", i);
		k_mem_page_in(page, CONFIG_MMU_PAGE_SIZE);

		flags = arch_page_info_get(page, NULL, false);
		zassert_true((flags & ARCH_DATA_PAGE_LOADED) != 0U, "page not loaded at iter %u",
			     i);
		zassert_true((flags & ARCH_DATA_PAGE_ACCESSED) != 0U,
			     "clean page not accessed at iter %u", i);
		zassert_equal(flags & ARCH_DATA_PAGE_DIRTY, 0U,
			      "clean page unexpectedly dirty at iter %u", i);

		k_sem_give(&ctx.start_sem);
		k_sem_give(&ctx.start_sem);
		zassert_ok(k_sem_take(&ctx.ready_sem, K_MSEC(SMP_CLEAN_WRITE_TIMEOUT_MS)),
			   "writer ready timeout at iter %u", i);
		zassert_ok(k_sem_take(&ctx.ready_sem, K_MSEC(SMP_CLEAN_WRITE_TIMEOUT_MS)),
			   "writer ready timeout at iter %u", i);

		atomic_set(&ctx.go, seq);

		zassert_ok(k_sem_take(&ctx.done_sem, K_MSEC(SMP_CLEAN_WRITE_TIMEOUT_MS)),
			   "writer done timeout at iter %u", i);
		zassert_ok(k_sem_take(&ctx.done_sem, K_MSEC(SMP_CLEAN_WRITE_TIMEOUT_MS)),
			   "writer done timeout at iter %u", i);

		zassert_equal(page[4], ctx.marker[0], "write 0 lost at iter %u", i);
		zassert_equal(page[5], ctx.marker[1], "write 1 lost at iter %u", i);
		flags = arch_page_info_get(page, NULL, false);
		zassert_true((flags & ARCH_DATA_PAGE_DIRTY) != 0U,
			     "concurrent writes did not dirty page at iter %u", i);
	}

	smp_clean_write_join(&ctx);
	zassert_not_equal(atomic_get(&ctx.cpu[0]), atomic_get(&ctx.cpu[1]),
			  "writers ran on the same CPU (%ld)", (long)atomic_get(&ctx.cpu[0]));
	zassert_true(atomic_get(&ctx.overlaps) > 0,
		     "no concurrent write overlap between CPUs observed");

	k_mem_unmap(page, CONFIG_MMU_PAGE_SIZE);
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(demand_paging_read_only, NULL, NULL, read_only_before, NULL, NULL);
