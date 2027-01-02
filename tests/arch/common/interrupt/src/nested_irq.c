/*
 * Copyright (c) 2020 Stephanos Ioannidis <root@stephanos.io>
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/interrupt_util.h>
#include <zephyr/irq_multilevel.h>
#include <zephyr/irq_offload.h>

/*
 * Run the nested interrupt test for the supported platforms only.
 */
#if defined(CONFIG_CPU_CORTEX_M) || defined(CONFIG_ARC) || \
	defined(CONFIG_GIC) || \
	(defined(CONFIG_RISCV_NESTED_INTERRUPTS) && \
	 !(defined(CONFIG_RISCV_S_MODE) && defined(CONFIG_SMP)))
#define TEST_NESTED_ISR
#endif

#define DURATION	5

#define ISR0_TOKEN	0xDEADBEEF
#define ISR1_TOKEN	0xCAFEBABE

#if defined(CONFIG_RISCV_CORE_NORDIC_VPR)
/* Software-triggerable VEVIF task lines of a Nordic VPR core, see below. */
#define VPR_VEVIF_NODE		DT_INST(0, nordic_nrf_vevif_task_rx)
#define VPR_VEVIF_IRQ(idx)	DT_IRQ_BY_IDX(VPR_VEVIF_NODE, idx, irq)
#define VPR_VEVIF_LAST_IDX	UTIL_DEC(DT_NUM_IRQS(VPR_VEVIF_NODE))
#endif

/*
 * This test uses two IRQ lines selected within the range of available IRQs on
 * the target SoC.  These IRQs are platform and interrupt controller-specific,
 * and must be specified for every supported platform.
 *
 * In terms of priority, the IRQ1 is triggered from the ISR of the IRQ0;
 * therefore, the priority of IRQ1 must be greater than that of the IRQ0.
 */
#if defined(CONFIG_CPU_CORTEX_M)
/*
 * For Cortex-M NVIC, unused and available IRQs are automatically detected when
 * the test is run.
 *
 * The IRQ priorities start at 1 because the priority 0 is reserved for the
 * SVCall exception and Zero-Latency IRQs (see `_EXCEPTION_RESERVED_PRIO`).
 */
#define IRQ0_PRIO	2
#define IRQ1_PRIO	1
#ifdef CONFIG_BOARD_QEMU_CORTEX_M3
#define IRQ0_LINE	42
#define IRQ1_LINE	41
#endif
#elif defined(CONFIG_GIC)
/*
 * For platforms that use Arm's GIC, use the SGI (software generated
 * interrupt) lines 6 and 7 for testing.
 * SGI 0-2 are used by Zephyr for SMP IPIs.
 * SGI 8-15 are unaccessible from Non-Secure state.
 */
#define IRQ0_LINE	6
#define IRQ1_LINE	7

/*
 * Choose lower prio for IRQ0 and higher priority for IRQ1
 * Minimum legal value of GICC BPR is '3' ie  <gggg.ssss>
 * Hence choosing default priority and highest possible priority
 * '0x0' as the priorities so that the preemption rule applies
 * generically to all GIC versions and security states.
 */
#define IRQ0_PRIO	IRQ_DEFAULT_PRIORITY
#define IRQ1_PRIO	0x0
#elif defined(CONFIG_RISCV_CORE_NORDIC_VPR) && DT_NODE_EXISTS(VPR_VEVIF_NODE)
/*
 * On Nordic VPR cores, the VEVIF task lines are the only CLIC lines that are not
 * wired to a peripheral, so use the two highest ones.  The VEVIF mailbox is not
 * enabled in this test, meaning its driver does not claim these lines.
 */
#define IRQ0_LINE	VPR_VEVIF_IRQ(VPR_VEVIF_LAST_IDX)
#define IRQ1_LINE	VPR_VEVIF_IRQ(UTIL_DEC(VPR_VEVIF_LAST_IDX))

#define IRQ0_PRIO	1
#define IRQ1_PRIO	2
#elif defined(CONFIG_RISCV_NESTED_INTERRUPTS) && defined(CONFIG_PLIC_SUPPORTS_SOFT_INTERRUPT)
/*
 * PLIC sources are second level interrupts behind the machine external
 * interrupt. A larger priority number is more urgent.
 */
#define IRQ0_LINE	(IRQ_TO_L2(14) | RISCV_IRQ_MEXT)
#define IRQ1_LINE	(IRQ_TO_L2(15) | RISCV_IRQ_MEXT)

#define IRQ0_PRIO	1
#define IRQ1_PRIO	2
#elif defined(CONFIG_RISCV_NESTED_INTERRUPTS) && defined(CONFIG_RISCV_S_MODE)
/*
 * An S-mode kernel uses the supervisor timer interrupt itself, and software
 * can only set the supervisor software interrupt pending. So isr0 runs from
 * a kernel timer expiry function, in the timer ISR with interrupts enabled,
 * and triggers the software interrupt, which ranks above the timer interrupt
 * and is not used as an IPI without SMP.
 */
#define IRQ1_LINE	IRQ_S_SOFT
#define IRQ1_PRIO	0

#define ISR0_FROM_TIMER
#elif defined(CONFIG_RISCV_NESTED_INTERRUPTS) && defined(CONFIG_CLIC)
/*
 * The CLIC lines that software can trigger depend on the SoC. The test is
 * skipped on other SoCs. A larger priority gives a higher level, which
 * preempts a lower one.
 */
#if defined(CONFIG_SOC_AE350_INTERRUPT_TYPE_CLIC)
#define IRQ0_LINE	19
#define IRQ1_LINE	20
#endif

#define IRQ0_PRIO	1
#define IRQ1_PRIO	2
#elif defined(CONFIG_RISCV_NESTED_INTERRUPTS) && defined(CONFIG_RISCV_HAS_AIA)
/*
 * In AIA a smaller number is more urgent. MSI mode orders by identity only,
 * so IRQ1 gets both the smaller priority and the smaller source number.
 */
#define IRQ0_LINE	(IRQ_TO_L2(10) | CONFIG_2ND_LVL_INTR_00_OFFSET)
#define IRQ1_LINE	(IRQ_TO_L2(9) | CONFIG_2ND_LVL_INTR_00_OFFSET)

#define IRQ0_PRIO	2
#define IRQ1_PRIO	1
#elif defined(CONFIG_RISCV_NESTED_INTERRUPTS)
/*
 * Otherwise use the supervisor software and timer interrupts, which an
 * M-mode kernel leaves unused and can set pending in mip. They are ordered
 * by the specification, which ranks the software interrupt above the timer
 * interrupt, so the priorities are not used.
 */
#define IRQ0_LINE	IRQ_S_TIMER
#define IRQ1_LINE	IRQ_S_SOFT

#define IRQ0_PRIO	0
#define IRQ1_PRIO	0

/*
 * A local interrupt has no controller driver to enable interrupts for its
 * ISR, so isr0 does it itself.
 */
#define ISR0_UNLOCK_IRQ()	arch_irq_unlock(RV_STATUS_IE)
#define ISR0_LOCK_IRQ()		((void)arch_irq_lock())
#else
/*
 * For all the other platforms, use the last two available IRQ lines for
 * testing.
 */
#define IRQ0_LINE	(CONFIG_NUM_IRQS - 1)
#define IRQ1_LINE	(CONFIG_NUM_IRQS - 2)

#define IRQ0_PRIO	1
#define IRQ1_PRIO	0
#endif

/*
 * A CLIC only lets software set the pending bit of an edge triggered
 * interrupt, the one of a level triggered interrupt follows its input.
 * An APLIC source is edge triggered, so that software can set it pending.
 */
#if defined(CONFIG_RISCV_HAS_CLIC)
#define IRQ_TRIG_FLAGS	1 /* rising edge */
#elif defined(CONFIG_RISCV_HAS_AIA)
#include <zephyr/drivers/interrupt_controller/riscv_aplic.h>
#define IRQ_TRIG_FLAGS	APLIC_SM_EDGE_RISE
#else
#define IRQ_TRIG_FLAGS	0
#endif

/* Everywhere else an ISR runs with interrupts already enabled */
#ifndef ISR0_UNLOCK_IRQ
#define ISR0_UNLOCK_IRQ()
#define ISR0_LOCK_IRQ()
#endif

#ifdef TEST_NESTED_ISR
#ifndef ISR0_FROM_TIMER
static uint32_t irq_line_0;
#endif
static uint32_t irq_line_1;

static volatile uint32_t isr0_result;
static volatile uint32_t isr1_result;

void isr1(const void *param)
{
	ARG_UNUSED(param);

	k_str_out_count("ISR1: Enter\n");

	/* Set verification token */
	isr1_result = ISR1_TOKEN;

	k_str_out_count("ISR1: Leave\n");
}

void isr0(const void *param)
{
	ARG_UNUSED(param);

	k_str_out_count("ISR0: Enter\n");

	/* Set verification token */
	isr0_result = ISR0_TOKEN;

	ISR0_UNLOCK_IRQ();

	/* Trigger nested IRQ 1 */
	trigger_irq(irq_line_1);

	/* Wait for interrupt */
	k_busy_wait(DURATION * USEC_PER_MSEC);

	/* Validate nested ISR result token */
	zassert_equal(isr1_result, ISR1_TOKEN, "isr1 did not execute");

	ISR0_LOCK_IRQ();

	k_str_out_count("ISR0: Leave\n");
}

#ifdef ISR0_FROM_TIMER
static void timer0_expiry(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	isr0(NULL);
}
#endif /* ISR0_FROM_TIMER */

/**
 * @brief Test interrupt nesting
 *
 * @ingroup kernel_interrupt_tests
 *
 * This routine tests the interrupt nesting feature, which allows an ISR to be
 * preempted in mid-execution if a higher priority interrupt is signaled. The
 * lower priority ISR resumes execution once the higher priority ISR has
 * completed its processing.
 *
 * The expected control flow for this test is as follows:
 *
 * 1. [thread] Trigger IRQ 0 (lower priority)
 * 2. [isr0] Set ISR 0 result token and trigger IRQ 1 (higher priority)
 * 3. [isr1] Set ISR 1 result token and return
 * 4. [isr0] Validate ISR 1 result token and return
 * 5. [thread] Validate ISR 0 result token
 */
ZTEST(interrupt_feature, test_nested_isr)
{
#ifdef ISR0_FROM_TIMER
	static struct k_timer timer0;

	irq_line_1 = IRQ1_LINE;
	IRQ_CONNECT(IRQ1_LINE, IRQ1_PRIO, isr1, 0, 0);
	irq_enable(irq_line_1);

	/* Run isr0 from the timer ISR */
	k_timer_init(&timer0, timer0_expiry, NULL);
	k_timer_start(&timer0, K_MSEC(1), K_NO_WAIT);
	k_msleep(2 * DURATION);
	k_timer_stop(&timer0);
#else
	/* Resolve test IRQ line numbers */
#if defined(IRQ0_LINE) && defined(IRQ1_LINE)
	irq_line_0 = IRQ0_LINE;
	irq_line_1 = IRQ1_LINE;
#elif defined(CONFIG_CPU_CORTEX_M) && defined(CONFIG_DYNAMIC_INTERRUPTS)
#ifdef CONFIG_2ND_LVL_ISR_TBL_OFFSET
	irq_line_0 = get_available_nvic_line(CONFIG_2ND_LVL_ISR_TBL_OFFSET);
#else
	irq_line_0 = get_available_nvic_line(CONFIG_NUM_IRQS);
#endif
	irq_line_1 = get_available_nvic_line(irq_line_0);
#else
	ztest_test_skip();
#endif

	/* Connect and enable test IRQs */
#if defined(IRQ0_LINE) && defined(IRQ1_LINE)
	IRQ_CONNECT(IRQ0_LINE, IRQ0_PRIO, isr0, 0, IRQ_TRIG_FLAGS);
	IRQ_CONNECT(IRQ1_LINE, IRQ1_PRIO, isr1, 0, IRQ_TRIG_FLAGS);
#else
	arch_irq_connect_dynamic(irq_line_0, IRQ0_PRIO, isr0, NULL, 0);
	arch_irq_connect_dynamic(irq_line_1, IRQ1_PRIO, isr1, NULL, 0);
#endif

	irq_enable(irq_line_0);
	irq_enable(irq_line_1);

	/* Trigger test IRQ 0 */
	trigger_irq(irq_line_0);

	/* Wait for interrupt */
	k_busy_wait(DURATION * USEC_PER_MSEC);
#endif /* ISR0_FROM_TIMER */

	/* Validate ISR result token */
	zassert_equal(isr0_result, ISR0_TOKEN, "isr0 did not execute");
}
#else
ZTEST(interrupt_feature, test_nested_isr)
{
	ztest_test_skip();
}
#endif /* TEST_NESTED_ISR */

#if defined(CONFIG_CPU_CORTEX_M) && defined(CONFIG_DYNAMIC_INTERRUPTS) &&                          \
	defined(CONFIG_IRQ_OFFLOAD_NESTED)
static volatile bool offload_isr_ran;
static volatile bool nested_offload_ran;

static void nested_offload_fn(const void *param)
{
	ARG_UNUSED(param);

	nested_offload_ran = true;
}

static void offload_isr(const void *param)
{
	ARG_UNUSED(param);

	offload_isr_ran = true;
	irq_offload(nested_offload_fn, NULL);
}

/**
 * @brief Test irq_offload() from an ISR at IRQ priority 0
 *
 * @ingroup kernel_interrupt_tests
 *
 * On Cortex-M, irq_offload() raises an SVC, which must be able to preempt the
 * running ISR. Priority 0 is the hardest case: on ARMv6-M/ARMv8-M Baseline an
 * IRQ at priority 0 shares exception priority level 0 with SVC, so the SVC
 * escalates to a HardFault. CONFIG_IRQ_OFFLOAD_NESTED must therefore not be
 * enabled there.
 */
ZTEST(interrupt_feature, test_nested_irq_offload_prio0)
{
#if defined(IRQ1_LINE)
	/* Stay below the lines test_nested_isr connects statically */
	uint32_t irq = get_available_nvic_line(MIN(IRQ0_LINE, IRQ1_LINE));
#elif defined(CONFIG_2ND_LVL_ISR_TBL_OFFSET)
	uint32_t irq = get_available_nvic_line(CONFIG_2ND_LVL_ISR_TBL_OFFSET);
#else
	uint32_t irq = get_available_nvic_line(CONFIG_NUM_IRQS);
#endif

	arch_irq_connect_dynamic(irq, 0, offload_isr, NULL, 0);
	irq_enable(irq);

	trigger_irq(irq);

	/* Wait for interrupt */
	k_busy_wait(DURATION * USEC_PER_MSEC);

	irq_disable(irq);

	zassert_true(offload_isr_ran, "test ISR did not run");
	zassert_true(nested_offload_ran, "nested irq_offload() did not run");
}
#else
ZTEST(interrupt_feature, test_nested_irq_offload_prio0)
{
	ztest_test_skip();
}
#endif
