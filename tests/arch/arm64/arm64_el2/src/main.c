/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/irq_offload.h>
#include <kernel_arch_interface.h>
#include <zephyr/arch/arm64/cpu.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/drivers/pm_cpu_ops/psci.h>
#include <zephyr/init.h>
#include <zephyr/sys/barrier.h>

static int el2_gic_initial_mode(void)
{
	uint64_t ctlr;

	/*
	 * Simulate firmware handing over EL2 with EOImode=1 so that
	 * gicv3_cpuif_init() is exercised clearing it back to EOImode=0.
	 */
	uint64_t sre = read_sysreg(ICC_SRE_EL1) | ICC_SRE_ELx_SRE_BIT;

	write_sysreg(sre, ICC_SRE_EL1);
	barrier_isync_fence_full();
	ctlr = read_sysreg(ICC_CTLR_EL1) | ICC_CTLR_EL1_EOI_MODE;
	write_sysreg(ctlr, ICC_CTLR_EL1);
	barrier_isync_fence_full();
	return 0;
}

SYS_INIT(el2_gic_initial_mode, EARLY, 0);

extern int arch_page_phys_get(void *virt, uintptr_t *phys);

#define EL2_IABT_CURRENT_EL_EC 0x21U
#define EL2_DABT_CURRENT_EL_EC 0x25U
#define EL2_FSC_PERM_MASK      0x3cU
#define EL2_FSC_PERM_FAULT     0x0cU

static volatile bool expect_fault;
static volatile uint32_t expected_fault_ec;
static volatile uintptr_t expected_fault_addr;

static bool wt_noexec_mapped;
static bool rw_exec_mapped;
static bool dev_noexec_mapped;
static bool ro_data_mapped;
static bool tlbi_alias_mapped;
static k_tid_t active_worker_tid;

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	if (expect_fault && reason == K_ERR_CPU_EXCEPTION && esf != NULL) {
		uint64_t esr = read_esr_el2();
		uint64_t far = read_far_el2();
		uint32_t ec = GET_ESR_EC(esr);
		bool valid_perm = (esr & EL2_FSC_PERM_MASK) == EL2_FSC_PERM_FAULT;
		bool valid_addr = (far == expected_fault_addr);
		bool valid_elr = (expected_fault_ec == EL2_DABT_CURRENT_EL_EC) ||
				 (esf->elr == expected_fault_addr);

		expect_fault = false;
		if (ec == expected_fault_ec && valid_perm && valid_addr && valid_elr) {
			ztest_test_pass();
			return;
		}
		printk("Unexpected EL2 fault syndrome: ec=%#x (want %#x) esr=%#llx "
		       "far=%#llx (want %#lx) elr=%#llx\n",
		       ec, expected_fault_ec, (unsigned long long)esr, (unsigned long long)far,
		       (unsigned long)expected_fault_addr, (unsigned long long)esf->elr);
	}

	printk("Unexpected fault during EL2 test (reason %u)\n", reason);
	k_fatal_halt(reason);
}

#define EL2_TEST_STACK_SIZE 2048U

K_THREAD_STACK_DEFINE(el2_test_stack, EL2_TEST_STACK_SIZE);
static struct k_thread el2_test_thread;
K_SEM_DEFINE(el2_worker_started, 0, 1);
K_SEM_DEFINE(el2_worker_release, 0, 1);
K_SEM_DEFINE(el2_worker_done, 0, 1);

#ifdef CONFIG_FPU_SHARING
static uint64_t el2_worker_d8;
static uint64_t el2_worker_d9;
static volatile uint64_t el2_isr_simd_result;
#endif
static uint8_t translation_anchor;

struct el2_irq_offload_obs {
	bool ran;
	bool in_isr;
	uint64_t current_el;
	uint64_t hcr_el2;
};

static struct el2_irq_offload_obs el2_offload_obs;

static void el2_irq_offload_handler(const void *arg)
{
	struct el2_irq_offload_obs *obs = (struct el2_irq_offload_obs *)arg;

	obs->in_isr = k_is_in_isr();
	obs->current_el = read_currentel();
	obs->hcr_el2 = read_hcr_el2();
	obs->ran = true;
}

#define EL2_EXEC_PAGE_SIZE   4096U
#define EL2_EXEC_ALIAS       0x70000000UL
#define EL2_WT_EXEC_ALIAS    0x70001000UL
#define EL2_WT_NOEXEC_ALIAS  0x70002000UL
#define EL2_RW_EXEC_ALIAS    0x70003000UL
#define EL2_DEV_NOEXEC_ALIAS 0x70004000UL
#define EL2_RO_DATA_ALIAS    0x70005000UL
#define EL2_TLBI_ALIAS       0x70006000UL

static const uint32_t el2_exec_code[EL2_EXEC_PAGE_SIZE / sizeof(uint32_t)]
	__aligned(EL2_EXEC_PAGE_SIZE) = {
		0x52800540U, /* mov w0, #42 */
		0xd65f03c0U, /* ret */
};

static uint32_t el2_ro_data_backing[EL2_EXEC_PAGE_SIZE / sizeof(uint32_t)]
	__aligned(EL2_EXEC_PAGE_SIZE) = {0x13572468U};

#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
static uint32_t el2_tlb_page_a[EL2_EXEC_PAGE_SIZE / sizeof(uint32_t)]
	__aligned(EL2_EXEC_PAGE_SIZE) = {0x11223344U};
static uint32_t el2_tlb_page_b[EL2_EXEC_PAGE_SIZE / sizeof(uint32_t)]
	__aligned(EL2_EXEC_PAGE_SIZE) = {0xaabbccddU};
static volatile uint32_t el2_tlb_before_val;
static volatile uint32_t el2_tlb_after_val;
static volatile int el2_tlb_cpu_before;
static volatile int el2_tlb_cpu_after;

struct el2_cpu_obs {
	uint64_t current_el;
	uint64_t hcr_el2;
	int cpu_id;
};

static struct el2_cpu_obs el2_secondary_obs;
#endif

static void el2_after(void *fixture)
{
	ARG_UNUSED(fixture);

	/* Restore zero virtual timer offset invariant even on test failure. */
	zero_cntvoff_el2();
	barrier_isync_fence_full();

	if (active_worker_tid != NULL) {
		k_thread_abort(active_worker_tid);
		(void)k_thread_join(active_worker_tid, K_MSEC(500));
		active_worker_tid = NULL;
	}

	if (wt_noexec_mapped) {
		(void)arch_mem_unmap((void *)EL2_WT_NOEXEC_ALIAS, EL2_EXEC_PAGE_SIZE);
		wt_noexec_mapped = false;
	}
	if (rw_exec_mapped) {
		(void)arch_mem_unmap((void *)EL2_RW_EXEC_ALIAS, EL2_EXEC_PAGE_SIZE);
		rw_exec_mapped = false;
	}
	if (dev_noexec_mapped) {
		(void)arch_mem_unmap((void *)EL2_DEV_NOEXEC_ALIAS, EL2_EXEC_PAGE_SIZE);
		dev_noexec_mapped = false;
	}
	if (ro_data_mapped) {
		(void)arch_mem_unmap((void *)EL2_RO_DATA_ALIAS, EL2_EXEC_PAGE_SIZE);
		ro_data_mapped = false;
	}
	if (tlbi_alias_mapped) {
		(void)arch_mem_unmap((void *)EL2_TLBI_ALIAS, EL2_EXEC_PAGE_SIZE);
		tlbi_alias_mapped = false;
	}
	expected_fault_addr = 0U;
	expected_fault_ec = 0U;
	expect_fault = false;
}

static void assert_el2_state_here(uint64_t el, uint64_t hcr)
{
	zassert_equal(GET_EL(el), MODE_EL2, "Expected EL2, got EL%llu",
		      (unsigned long long)GET_EL(el));
	zassert_equal(hcr & HCR_VM_BIT, 0ULL, "Stage-2 must remain disabled (HCR=%#llx)",
		      (unsigned long long)hcr);
	zassert_equal(hcr & HCR_E2H_BIT, 0ULL, "Expected non-VHE E2H=0 (HCR=%#llx)",
		      (unsigned long long)hcr);
	zassert_equal(hcr & HCR_TGE_BIT, 0ULL, "Expected TGE=0 (HCR=%#llx)",
		      (unsigned long long)hcr);
	zassert_equal(hcr & HCR_FMO_BIT, 0ULL, "Expected FMO=0 (HCR=%#llx)",
		      (unsigned long long)hcr);
	zassert_not_equal(hcr & HCR_IMO_BIT, 0ULL, "Expected IMO=1 (HCR=%#llx)",
			  (unsigned long long)hcr);
	zassert_not_equal(hcr & HCR_AMO_BIT, 0ULL, "Expected AMO=1 (HCR=%#llx)",
			  (unsigned long long)hcr);
	zassert_not_equal(hcr & HCR_RW_BIT, 0ULL, "Expected RW=1 (HCR=%#llx)",
			  (unsigned long long)hcr);
}

static void el2_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	k_sem_give(&el2_worker_started);
	(void)k_sem_take(&el2_worker_release, K_FOREVER);
	k_sem_give(&el2_worker_done);
}

#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
static void el2_cpu_probe_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	el2_secondary_obs.cpu_id = arch_curr_cpu()->id;
	el2_secondary_obs.current_el = read_currentel();
	el2_secondary_obs.hcr_el2 = read_hcr_el2();
	k_sem_give(&el2_worker_done);
}

static void el2_tlbi_worker(void *p1, void *p2, void *p3)
{
	volatile uint32_t *alias = (volatile uint32_t *)EL2_TLBI_ALIAS;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	el2_tlb_cpu_before = arch_curr_cpu()->id;
	el2_tlb_before_val = *alias;
	k_sem_give(&el2_worker_started);

	(void)k_sem_take(&el2_worker_release, K_FOREVER);
	el2_tlb_cpu_after = arch_curr_cpu()->id;
	el2_tlb_after_val = *alias;
	k_sem_give(&el2_worker_done);
}
#endif

#ifdef CONFIG_FPU_SHARING
#define EL2_FPU_WORKER_PAT8 0xdeadbeefcafebabeULL
#define EL2_FPU_WORKER_PAT9 0x0123456789abcdefULL

static void el2_fpu_worker(void *p1, void *p2, void *p3)
{
	const uint64_t pat8 = EL2_FPU_WORKER_PAT8;
	const uint64_t pat9 = EL2_FPU_WORKER_PAT9;
	uint64_t out8;
	uint64_t out9;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	/*
	 * Block mid-function before the compiler epilogue restores callee-saved
	 * d8/d9 so the main thread observes kernel FPU switching directly.
	 */
	__asm__ volatile("fmov d8, %0\n\tfmov d9, %1"
			 :
			 : "r"(pat8), "r"(pat9)
			 : "d8", "d9", "memory");
	k_sem_give(&el2_worker_started);
	(void)k_sem_take(&el2_worker_release, K_FOREVER);
	__asm__ volatile("fmov %0, d8\n\tfmov %1, d9" : "=r"(out8), "=r"(out9) : : "memory");
	el2_worker_d8 = out8;
	el2_worker_d9 = out9;
	k_sem_give(&el2_worker_done);
}

static void el2_fpu_isr_handler(const void *arg)
{
	const uint64_t a = 0x55555555aaaa0001ULL;
	const uint64_t b = 0x1111111100005555ULL;
	uint64_t res;

	ARG_UNUSED(arg);

	/* Exercise SIMD instructions directly inside exception context. */
	__asm__ volatile("fmov d0, %1\n\t"
			 "fmov d1, %2\n\t"
			 "eor v0.8b, v0.8b, v1.8b\n\t"
			 "fmov %0, d0"
			 : "=r"(res)
			 : "r"(a), "r"(b)
			 : "v0", "v1", "memory");
	el2_isr_simd_result = res;
}
#endif

ZTEST(arm64_el2, test_el2_current_el_and_hcr)
{
	assert_el2_state_here(read_currentel(), read_hcr_el2());

#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
	unsigned int num_cpus = arch_num_cpus();

	zassert_true(num_cpus > 1U, "SMP EL2 variant must bring up secondary CPUs");

	for (unsigned int cpu = 0U; cpu < num_cpus; cpu++) {
		k_tid_t tid;

		el2_secondary_obs.cpu_id = -1;
		el2_secondary_obs.current_el = 0ULL;
		el2_secondary_obs.hcr_el2 = ~0ULL;
		k_sem_reset(&el2_worker_done);

		tid = k_thread_create(&el2_test_thread, el2_test_stack,
				      K_THREAD_STACK_SIZEOF(el2_test_stack), el2_cpu_probe_worker,
				      NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_FOREVER);
		zassert_not_null(tid);
		zassert_ok(k_thread_cpu_pin(tid, (int)cpu));
		k_thread_start(tid);

		zassert_ok(k_sem_take(&el2_worker_done, K_MSEC(500)));
		zassert_ok(k_thread_join(tid, K_MSEC(500)));

		zassert_equal(el2_secondary_obs.cpu_id, (int)cpu);
		assert_el2_state_here(el2_secondary_obs.current_el, el2_secondary_obs.hcr_el2);
	}
#endif
}

ZTEST(arm64_el2, test_el2_gic_eoi_mode)
{
	zassert_equal(read_sysreg(ICC_CTLR_EL1) & ICC_CTLR_EL1_EOI_MODE, 0ULL,
		      "Standalone EL2 must initialize ICC_CTLR_EL1.EOImode=0");
	for (size_t i = 0; i < 3U; i++) {
		int64_t before = k_uptime_get();

		k_sleep(K_MSEC(2));
		zassert_true(k_uptime_get() > before);
	}
}

ZTEST(arm64_el2, test_el2_irq_offload_exception_return)
{
	el2_offload_obs.ran = false;
	el2_offload_obs.in_isr = false;
	el2_offload_obs.current_el = 0ULL;
	el2_offload_obs.hcr_el2 = ~0ULL;

	zassert_false(k_is_in_isr());
	irq_offload(el2_irq_offload_handler, &el2_offload_obs);

	zassert_true(el2_offload_obs.ran, "irq_offload handler did not run");
	zassert_true(el2_offload_obs.in_isr, "irq_offload handler was not in ISR context");
	assert_el2_state_here(el2_offload_obs.current_el, el2_offload_obs.hcr_el2);
	zassert_false(k_is_in_isr(), "Must return to thread context after exception return");
	assert_el2_state_here(read_currentel(), read_hcr_el2());
}

ZTEST(arm64_el2, test_el2_switches_threads_and_handles_timer)
{
	int64_t before;
	k_tid_t tid;

	k_sem_reset(&el2_worker_started);
	k_sem_reset(&el2_worker_release);
	k_sem_reset(&el2_worker_done);
	tid = k_thread_create(&el2_test_thread, el2_test_stack,
			      K_THREAD_STACK_SIZEOF(el2_test_stack), el2_worker, NULL, NULL, NULL,
			      K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_not_null(tid);
	zassert_ok(k_sem_take(&el2_worker_started, K_MSEC(500)));
	k_sem_give(&el2_worker_release);
	zassert_ok(k_sem_take(&el2_worker_done, K_MSEC(500)));
	zassert_ok(k_thread_join(tid, K_MSEC(500)));

	before = k_uptime_get();
	k_sleep(K_MSEC(2));
	zassert_true(k_uptime_get() > before);
}

ZTEST(arm64_el2, test_el2_timer_isolated_from_cntvoff)
{
	const uint64_t test_offset = 0x100000000ULL;
	uint64_t pct_before;
	uint64_t pct_after;
	uint64_t vct_during;
	int64_t up_before;
	int64_t up_after;

	zassert_equal(read_cntvoff_el2(), 0ULL, "CNTVOFF_EL2 must start at 0 under standalone EL2");

	pct_before = read_cntpct_el0();
	up_before = k_uptime_get();

	/*
	 * Inject a large non-zero CNTVOFF_EL2 and verify that the EL2 physical
	 * timer (CNTHP) and CNTPCT_EL0 timing path remain unaffected.
	 */
	write_cntvoff_el2(test_offset);
	barrier_isync_fence_full();

	vct_during = read_cntvct_el0();
	k_sleep(K_MSEC(5));
	pct_after = read_cntpct_el0();
	up_after = k_uptime_get();

	zero_cntvoff_el2();
	barrier_isync_fence_full();

	zassert_equal(read_cntvoff_el2(), 0ULL);
	zassert_true(pct_after > pct_before);
	zassert_true((pct_after - vct_during) >= (test_offset / 2ULL),
		     "CNTVCT_EL0 did not reflect non-zero CNTVOFF_EL2");
	zassert_true(up_after >= up_before + 5 && up_after < up_before + 2000,
		     "Uptime skewed under non-zero CNTVOFF_EL2: before=%lld after=%lld",
		     (long long)up_before, (long long)up_after);
}

ZTEST(arm64_el2, test_el2_shares_fpu_across_threads_and_isr)
{
#ifdef CONFIG_FPU_SHARING
	const uint64_t main_pat8 = 0x1122334455667788ULL;
	const uint64_t main_pat9 = 0x99aabbccddeeff00ULL;
	const uint64_t next_pat8 = ~main_pat8;
	const uint64_t next_pat9 = ~main_pat9;
	uint64_t fpcr_before;
	uint64_t fpcr_after;
	uint64_t out8;
	uint64_t out9;
	k_tid_t tid;

	el2_worker_d8 = 0U;
	el2_worker_d9 = 0U;
	el2_isr_simd_result = 0U;
	k_sem_reset(&el2_worker_started);
	k_sem_reset(&el2_worker_release);
	k_sem_reset(&el2_worker_done);

	__asm__ volatile("fmov d8, %1\n\tfmov d9, %2\n\tmrs %0, fpcr"
			 : "=r"(fpcr_before)
			 : "r"(main_pat8), "r"(main_pat9)
			 : "d8", "d9", "memory");

	/* Interleave SIMD access from ISR context while thread holds live FP state. */
	irq_offload(el2_fpu_isr_handler, NULL);
	zassert_equal(el2_isr_simd_result, 0x55555555aaaa0001ULL ^ 0x1111111100005555ULL);

	__asm__ volatile("fmov %0, d8\n\tfmov %1, d9\n\tmrs %2, fpcr"
			 : "=r"(out8), "=r"(out9), "=r"(fpcr_after)
			 :
			 : "memory");
	zassert_equal(out8, main_pat8);
	zassert_equal(out9, main_pat9);
	zassert_equal(fpcr_after, fpcr_before);

	tid = k_thread_create(&el2_test_thread, el2_test_stack,
			      K_THREAD_STACK_SIZEOF(el2_test_stack), el2_fpu_worker, NULL, NULL,
			      NULL, K_PRIO_COOP(1), 0, K_NO_WAIT);
	zassert_not_null(tid);
	zassert_ok(k_sem_take(&el2_worker_started, K_MSEC(500)));

	__asm__ volatile("fmov %0, d8\n\tfmov %1, d9" : "=r"(out8), "=r"(out9) : : "memory");
	zassert_equal(out8, main_pat8);
	zassert_equal(out9, main_pat9);

	__asm__ volatile("fmov d8, %0\n\tfmov d9, %1"
			 :
			 : "r"(next_pat8), "r"(next_pat9)
			 : "d8", "d9", "memory");
	k_sem_give(&el2_worker_release);
	zassert_ok(k_sem_take(&el2_worker_done, K_MSEC(500)));
	zassert_ok(k_thread_join(tid, K_MSEC(500)));

	__asm__ volatile("fmov %0, d8\n\tfmov %1, d9" : "=r"(out8), "=r"(out9) : : "memory");
	zassert_equal(out8, next_pat8);
	zassert_equal(out9, next_pat9);
	zassert_equal(el2_worker_d8, EL2_FPU_WORKER_PAT8);
	zassert_equal(el2_worker_d9, EL2_FPU_WORKER_PAT9);

#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
	/* Cross-CPU migration of a thread with live FPU context via SGI_FPU_IPI. */
	el2_worker_d8 = 0U;
	el2_worker_d9 = 0U;
	k_sem_reset(&el2_worker_started);
	k_sem_reset(&el2_worker_release);
	k_sem_reset(&el2_worker_done);

	tid = k_thread_create(&el2_test_thread, el2_test_stack,
			      K_THREAD_STACK_SIZEOF(el2_test_stack), el2_fpu_worker, NULL, NULL,
			      NULL, K_PRIO_PREEMPT(1), 0, K_FOREVER);
	zassert_not_null(tid);
	active_worker_tid = tid;
	zassert_ok(k_thread_cpu_pin(tid, 0));
	k_thread_start(tid);
	zassert_ok(k_sem_take(&el2_worker_started, K_MSEC(500)));

	/* Suspend the worker before re-pinning it to CPU 1, then resume and release. */
	k_thread_suspend(tid);
	zassert_ok(k_thread_cpu_pin(tid, 1));
	k_thread_resume(tid);
	k_sem_give(&el2_worker_release);
	zassert_ok(k_sem_take(&el2_worker_done, K_MSEC(500)));
	zassert_ok(k_thread_join(tid, K_MSEC(500)));
	active_worker_tid = NULL;
	zassert_equal(el2_worker_d8, EL2_FPU_WORKER_PAT8);
	zassert_equal(el2_worker_d9, EL2_FPU_WORKER_PAT9);
#endif
#else
	ztest_test_skip();
#endif
}

ZTEST(arm64_el2, test_el2_translates_kernel_memory)
{
	uintptr_t physical;

	zassert_ok(arch_page_phys_get(&translation_anchor, &physical));
	zassert_not_equal(physical, 0U);
}

ZTEST(arm64_el2, test_el2_reaches_psci_over_smc)
{
	uint32_t version = psci_version();
	uint32_t major = PSCI_VERSION_MAJOR(version);
	uint32_t minor = PSCI_VERSION_MINOR(version);

	/* A negative PSCI return value must not pass as a version. */
	zassert_equal(version & BIT(31), 0U, "PSCI version is an error return: %#x", version);
	zassert_true(major > 0U || minor >= 2U, "PSCI version is older than 0.2: %#x", version);
}

ZTEST(arm64_el2, test_el2_executes_dynamically_mapped_code)
{
	int (*code)(void) = (int (*)(void))EL2_EXEC_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get((void *)el2_exec_code, &physical));
	zassert_ok(arch_mem_map((void *)EL2_EXEC_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
				K_MEM_CACHE_WB | K_MEM_PERM_EXEC));
	zassert_equal(code(), 42);
	arch_mem_unmap((void *)EL2_EXEC_ALIAS, EL2_EXEC_PAGE_SIZE);
}

ZTEST(arm64_el2, test_el2_executes_wt_mapped_code)
{
	int (*code)(void) = (int (*)(void))EL2_WT_EXEC_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get((void *)el2_exec_code, &physical));
	zassert_ok(arch_mem_map((void *)EL2_WT_EXEC_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
				K_MEM_CACHE_WT | K_MEM_PERM_EXEC));
	zassert_equal(code(), 42);
	arch_mem_unmap((void *)EL2_WT_EXEC_ALIAS, EL2_EXEC_PAGE_SIZE);
}

ZTEST(arm64_el2, test_el2_wt_mapping_without_exec_is_not_executable)
{
	int (*code)(void) = (int (*)(void))EL2_WT_NOEXEC_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get((void *)el2_exec_code, &physical));
	zassert_ok(arch_mem_map((void *)EL2_WT_NOEXEC_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
				K_MEM_CACHE_WT));
	wt_noexec_mapped = true;
	expected_fault_ec = EL2_IABT_CURRENT_EL_EC;
	expected_fault_addr = EL2_WT_NOEXEC_ALIAS;
	expect_fault = true;
	(void)code();
	ztest_test_fail();
}

ZTEST(arm64_el2, test_el2_rw_exec_mapping_is_not_executable)
{
	int (*code)(void) = (int (*)(void))EL2_RW_EXEC_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get((void *)el2_exec_code, &physical));
	zassert_ok(arch_mem_map((void *)EL2_RW_EXEC_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
				K_MEM_CACHE_WB | K_MEM_PERM_RW | K_MEM_PERM_EXEC));
	rw_exec_mapped = true;
	expected_fault_ec = EL2_IABT_CURRENT_EL_EC;
	expected_fault_addr = EL2_RW_EXEC_ALIAS;
	expect_fault = true;
	(void)code();
	ztest_test_fail();
}

ZTEST(arm64_el2, test_el2_device_mapping_is_not_executable)
{
	int (*code)(void) = (int (*)(void))EL2_DEV_NOEXEC_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get((void *)el2_exec_code, &physical));
	zassert_ok(arch_mem_map((void *)EL2_DEV_NOEXEC_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
				K_MEM_CACHE_NONE | K_MEM_PERM_EXEC));
	dev_noexec_mapped = true;
	expected_fault_ec = EL2_IABT_CURRENT_EL_EC;
	expected_fault_addr = EL2_DEV_NOEXEC_ALIAS;
	expect_fault = true;
	(void)code();
	ztest_test_fail();
}

ZTEST(arm64_el2, test_el2_ro_mapping_write_faults)
{
	volatile uint32_t *ro_ptr = (volatile uint32_t *)EL2_RO_DATA_ALIAS;
	uintptr_t physical;

	zassert_ok(arch_page_phys_get(el2_ro_data_backing, &physical));
	zassert_ok(arch_mem_map((void *)EL2_RO_DATA_ALIAS, physical, EL2_EXEC_PAGE_SIZE,
				K_MEM_CACHE_WB));
	ro_data_mapped = true;
	zassert_equal(*ro_ptr, 0x13572468U);

	expected_fault_ec = EL2_DABT_CURRENT_EL_EC;
	expected_fault_addr = EL2_RO_DATA_ALIAS;
	expect_fault = true;
	*ro_ptr = 0xdeadbeefU;
	barrier_dsync_fence_full();
	ztest_test_fail();
}

ZTEST(arm64_el2, test_el2_smp_cross_cpu_tlbi)
{
#if defined(CONFIG_SMP) && defined(CONFIG_SCHED_CPU_MASK)
	uintptr_t phys_a;
	uintptr_t phys_b;
	int host_cpu;
	int remote_cpu;
	k_tid_t tid;

	zassert_true(arch_num_cpus() > 1U);
	host_cpu = arch_curr_cpu()->id;
	remote_cpu = (host_cpu == 0) ? 1 : 0;

	zassert_ok(arch_page_phys_get(el2_tlb_page_a, &phys_a));
	zassert_ok(arch_page_phys_get(el2_tlb_page_b, &phys_b));
	zassert_ok(
		arch_mem_map((void *)EL2_TLBI_ALIAS, phys_a, EL2_EXEC_PAGE_SIZE, K_MEM_CACHE_WB));
	tlbi_alias_mapped = true;

	el2_tlb_before_val = 0U;
	el2_tlb_after_val = 0U;
	el2_tlb_cpu_before = -1;
	el2_tlb_cpu_after = -1;
	k_sem_reset(&el2_worker_started);
	k_sem_reset(&el2_worker_release);
	k_sem_reset(&el2_worker_done);

	tid = k_thread_create(&el2_test_thread, el2_test_stack,
			      K_THREAD_STACK_SIZEOF(el2_test_stack), el2_tlbi_worker, NULL, NULL,
			      NULL, K_PRIO_PREEMPT(1), 0, K_FOREVER);
	zassert_not_null(tid);
	active_worker_tid = tid;
	zassert_ok(k_thread_cpu_pin(tid, remote_cpu));
	k_thread_start(tid);

	/* Wait until remote CPU has loaded the old mapping into its EL2 TLB. */
	zassert_ok(k_sem_take(&el2_worker_started, K_MSEC(500)));
	zassert_equal(el2_tlb_cpu_before, remote_cpu);
	zassert_equal(el2_tlb_before_val, 0x11223344U);

	/* Remap the same VA on the current CPU (broadcasting TLBI VAE2IS/ALLE2IS). */
	arch_mem_unmap((void *)EL2_TLBI_ALIAS, EL2_EXEC_PAGE_SIZE);
	zassert_ok(
		arch_mem_map((void *)EL2_TLBI_ALIAS, phys_b, EL2_EXEC_PAGE_SIZE, K_MEM_CACHE_WB));

	/* Release remote CPU and verify it observes the new physical backing. */
	k_sem_give(&el2_worker_release);
	zassert_ok(k_sem_take(&el2_worker_done, K_MSEC(500)));
	zassert_ok(k_thread_join(tid, K_MSEC(500)));
	active_worker_tid = NULL;
	zassert_equal(el2_tlb_cpu_after, remote_cpu);
	zassert_equal(el2_tlb_after_val, 0xaabbccddU);
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(arm64_el2, NULL, NULL, NULL, el2_after, NULL);
