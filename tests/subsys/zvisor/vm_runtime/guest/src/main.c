/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/arm64/arm-smccc.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/drivers/interrupt_controller/gic.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>

#include "../../src/mailbox.h"

#define PSCI_VERSION		0x84000000U
#define PSCI_CPU_SUSPEND	0xc4000001U
#define PSCI_CPU_OFF		0x84000002U
#define PSCI_CPU_ON		0xc4000003U
#define PSCI_AFFINITY_INFO	0xc4000004U
#define PSCI_SYSTEM_OFF		0x84000008U
#define PSCI_SYSTEM_RESET	0x84000009U

static struct guest_mailbox *mailbox;

static unsigned long psci(unsigned long function, unsigned long arg1, unsigned long arg2,
			  unsigned long arg3)
{
	struct arm_smccc_res res;

	arm_smccc_hvc(function, arg1, arg2, arg3, 0, 0, 0, 0, &res);

	return res.a0;
}

static void run_on(unsigned int slot, unsigned int cpu, k_thread_entry_t fn, void *arg)
{
	static K_THREAD_STACK_ARRAY_DEFINE(stacks, 4, 4096);
	static struct k_thread threads[ARRAY_SIZE(stacks)];
	k_tid_t tid = k_thread_create(&threads[slot], stacks[slot],
				      K_THREAD_STACK_SIZEOF(stacks[slot]), fn, arg, NULL, NULL,
				      K_PRIO_PREEMPT(1), 0, K_FOREVER);

	(void)k_thread_cpu_pin(tid, cpu);
	k_thread_start(tid);
}

static void tick(void *ticks, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		atomic_inc(ticks);
		k_msleep(5);
	}
}

/* Entry point of a restarted CPU: call the PSCI function given as context ID */
void restart_entry(void);
__asm__(".text\n"
	"restart_entry: hvc #0\n"
	"b .\n");

/* Runs on CPU 0. The kernel timer may be the one of the CPU that is off, so do not sleep. */
static void restart_cpu(void *id, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);
	while (psci(PSCI_AFFINITY_INFO, POINTER_TO_UINT(id), 0, 0) != 1U) {
	}

	(void)psci(PSCI_CPU_ON, POINTER_TO_UINT(id), (uintptr_t)restart_entry, PSCI_SYSTEM_OFF);
}

/* The timer interrupt is masked in the guest, but has to end the suspend call */
static bool suspend(void)
{
	const uint64_t end = k_cycle_get_64() + k_ms_to_cyc_ceil64(20);
	unsigned int key = irq_lock();
	uint64_t ctl = read_cntv_ctl_el0();
	unsigned int calls = 0;
	uint64_t iar, iar2, spurious;
	bool pass = true;

	write_cntv_cval_el0(end);
	while (k_cycle_get_64() < end) {
		pass = pass && psci(PSCI_CPU_SUSPEND, 0, 0, 0) == 0U;
		calls++;
	}

	/* An HVC before reading IAR must not lose the pending hardware PPI */
	(void)psci(PSCI_VERSION, 0, 0, 0);
	iar = read_sysreg(ICC_IAR1_EL1);

	/* Completing EOI while the timer remains asserted must re-inject the PPI */
	write_sysreg(iar, ICC_EOIR1_EL1);
	barrier_isync_fence_full();
	(void)psci(PSCI_VERSION, 0, 0, 0);
	iar2 = read_sysreg(ICC_IAR1_EL1);

	/* Stopping the timer and completing EOI must prevent a repeated interrupt */
	zero_cntv_ctl_el0();
	barrier_isync_fence_full();
	write_sysreg(iar2, ICC_EOIR1_EL1);
	barrier_isync_fence_full();
	(void)psci(PSCI_VERSION, 0, 0, 0);
	spurious = read_sysreg(ICC_IAR1_EL1);
	write_cntv_ctl_el0(ctl);
	barrier_isync_fence_full();
	irq_unlock(key);

	/* Interrupts of the host can end a few calls early */
	return pass && calls < 100U && iar == ARM_TIMER_VIRTUAL_IRQ &&
	       iar2 == ARM_TIMER_VIRTUAL_IRQ && spurious == 1023U;
}

static bool fp_preserved(void)
{
	const uint64_t pattern = 0x0123456789abcdefULL;
	const uint64_t fpcr_test = BIT64(22); /* RP rounding mode */
	const uint64_t fpsr_test = BIT64(0);  /* IOC cumulative flag */
	const uint64_t end = k_cycle_get_64() + k_ms_to_cyc_ceil64(50);
	unsigned int key = irq_lock();
	uint64_t orig_fpcr, orig_fpsr, fpcr_out, fpsr_out, first, callee0, callee1, last;

	/* Exercise caller-saved, callee-saved, FPCR, and FPSR across HVC, MMIO, and preemption */
	__asm__ volatile("mrs %0, fpcr\n"
			 "mrs %1, fpsr\n"
			 "msr fpcr, %9\n"
			 "msr fpsr, %10\n"
			 "dup v0.2d, %8\n"
			 "dup v8.2d, %8\n"
			 "dup v15.2d, %8\n"
			 "dup v31.2d, %8\n"
			 "1:\n"
			 "mov x0, %12\n"
			 "hvc #0\n"
			 "ldr w1, [%13]\n"
			 "mrs x2, cntvct_el0\n"
			 "cmp x2, %11\n"
			 "b.lo 1b\n"
			 "mov %4, v0.d[1]\n"
			 "mov %5, v8.d[0]\n"
			 "mov %6, v15.d[1]\n"
			 "mov %7, v31.d[0]\n"
			 "mrs %2, fpcr\n"
			 "mrs %3, fpsr\n"
			 "msr fpcr, %0\n"
			 "msr fpsr, %1\n"
			 : "=&r"(orig_fpcr), "=&r"(orig_fpsr), "=&r"(fpcr_out), "=&r"(fpsr_out),
			   "=&r"(first), "=&r"(callee0), "=&r"(callee1), "=&r"(last)
			 : "r"(pattern), "r"(fpcr_test), "r"(fpsr_test), "r"(end),
			   "r"((uint64_t)PSCI_VERSION), "r"((uintptr_t)GICD_TYPER)
			 : "x0", "x1", "x2", "x3", "v0", "v8", "v15", "v31", "cc");
	irq_unlock(key);

	return first == pattern && callee0 == pattern && callee1 == pattern && last == pattern &&
	       fpcr_out == fpcr_test && fpsr_out == fpsr_test;
}

#define BURST_IRQ_BASE	40
#define BURST_IRQS	5
#define TEST_SGI_IRQ	6U
#define GICR_SGI_BASE(cpu)                                                                         \
	(DT_REG_ADDR_BY_IDX(DT_INST(0, arm_gic), 1) + ((uint64_t)(cpu) * 0x20000U) + 0x10000U)
#define GICR_ISENABLER0(cpu)	(GICR_SGI_BASE(cpu) + 0x100U)
#define GICR_ICENABLER0(cpu)	(GICR_SGI_BASE(cpu) + 0x180U)
#define GICR_ISPENDR0(cpu)	(GICR_SGI_BASE(cpu) + 0x200U)
#define GICR_ICPENDR0(cpu)	(GICR_SGI_BASE(cpu) + 0x280U)

static void burst_isr(const void *count)
{
	(*(volatile unsigned int *)count)++;
}

/* Make more interrupts pending at once than the CPU has list registers (4 -> 1 -> 0) */
static bool irq_burst(void)
{
	static volatile unsigned int counts[BURST_IRQS];
	static volatile unsigned int sgi_count;
	unsigned int cpu = arch_curr_cpu()->id;
	uint64_t sgi_val = ((uint64_t)TEST_SGI_IRQ << 24) | BIT64(cpu);
	unsigned int key;
	bool sgi_seen_pending;
	bool sgi_cleared;

#define BURST_CONNECT(i, _)                                                                        \
	IRQ_CONNECT(BURST_IRQ_BASE + (i), IRQ_DEFAULT_PRIORITY, burst_isr, &counts[i],             \
		    IRQ_TYPE_LEVEL)
	LISTIFY(BURST_IRQS, BURST_CONNECT, (;));
	IRQ_CONNECT(TEST_SGI_IRQ, IRQ_DEFAULT_PRIORITY, burst_isr, &sgi_count, IRQ_TYPE_EDGE);

	key = irq_lock();
	for (unsigned int i = 0; i < BURST_IRQS; i++) {
		counts[i] = 0U;
		irq_enable(BURST_IRQ_BASE + i);
		arm_gic_irq_set_pending(BURST_IRQ_BASE + i);
	}
	irq_unlock(key);
	k_msleep(20);

	ARRAY_FOR_EACH(counts, i) {
		if (counts[i] != 1U) {
			return false;
		}
	}

	/* Lockless SGI visibility in GICR_ISPENDR0 / ICPENDR0 and delivery */
	sgi_count = 0U;
	sys_write32(BIT(TEST_SGI_IRQ), GICR_ICENABLER0(cpu));
	write_sysreg(sgi_val, S3_0_C12_C11_5);
	barrier_isync_fence_full();
	sgi_seen_pending = (sys_read32(GICR_ISPENDR0(cpu)) & BIT(TEST_SGI_IRQ)) != 0U;
	sys_write32(BIT(TEST_SGI_IRQ), GICR_ICPENDR0(cpu));
	sgi_cleared = (sys_read32(GICR_ISPENDR0(cpu)) & BIT(TEST_SGI_IRQ)) == 0U;
	sys_write32(BIT(TEST_SGI_IRQ), GICR_ISENABLER0(cpu));
	k_msleep(5);
	if (!sgi_seen_pending || !sgi_cleared || sgi_count != 0U) {
		return false;
	}

	write_sysreg(sgi_val, S3_0_C12_C11_5);
	barrier_isync_fence_full();
	k_msleep(5);

	return sgi_count == 1U;
}

#define ROUTE_IRQ	48U

static atomic_t route_stage;
static atomic_t route_peer_ready;
static atomic_t route_cpu_seen[2];

static void route_isr(const void *arg)
{
	unsigned int cpu = arch_curr_cpu()->id;

	ARG_UNUSED(arg);

	atomic_inc(&route_cpu_seen[cpu]);
	if (cpu == 1U) {
		/* While active on CPU 1, reroute to CPU 0 and re-pend before EOI */
		arm_gic_irq_set_affinity(ROUTE_IRQ, 0U);
		arm_gic_irq_set_pending(ROUTE_IRQ);
		atomic_set(&route_stage, 2);
	}
}

/* Runs on CPU 0: hammer CPU 1's GICR during idle HVCs, then wake suspended CPU 1 */
static void route_trigger_peer(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	atomic_set(&route_peer_ready, 1);
	while (atomic_get(&route_stage) == 0) {
		(void)sys_read32(GICR_ISPENDR0(1));
	}
	/* Let CPU 1 enter PSCI_CPU_SUSPEND before kicking it with an SPI */
	k_busy_wait(5000);
	arm_gic_irq_set_affinity(ROUTE_IRQ, 1U);
	arm_gic_irq_set_pending(ROUTE_IRQ);

	while (atomic_get(&route_stage) != 2) {
	}
	/* Wait for CPU 0 to take the SPI once CPU 1 completes EOI */
	for (unsigned int i = 0; i < 100U && atomic_get(&route_cpu_seen[0]) == 0; i++) {
		k_busy_wait(1000);
	}
	atomic_set(&route_stage, 3);
}

static bool route_and_wake(void)
{
	unsigned int key;
	uint64_t ctl;
	bool ok;

	atomic_clear(&route_stage);
	atomic_clear(&route_peer_ready);
	atomic_clear(&route_cpu_seen[0]);
	atomic_clear(&route_cpu_seen[1]);

	IRQ_CONNECT(ROUTE_IRQ, IRQ_DEFAULT_PRIORITY, route_isr, NULL, IRQ_TYPE_LEVEL);
	irq_enable(ROUTE_IRQ);

	run_on(3, 0, route_trigger_peer, NULL);
	while (atomic_get(&route_peer_ready) == 0) {
	}

	/* Repeated idle exits while peer CPU reads our GICR must never livelock */
	for (unsigned int i = 0; i < 200U; i++) {
		(void)psci(PSCI_VERSION, 0, 0, 0);
	}

	/* Mask virtual timer and enter PSCI_CPU_SUSPEND on CPU 1 until ROUTE_IRQ wakes it */
	key = irq_lock();
	ctl = read_cntv_ctl_el0();
	zero_cntv_ctl_el0();
	barrier_isync_fence_full();
	atomic_set(&route_stage, 1);
	ok = psci(PSCI_CPU_SUSPEND, 0, 0, 0) == 0U;
	write_cntv_ctl_el0(ctl);
	barrier_isync_fence_full();
	irq_unlock(key);

	for (unsigned int i = 0; i < 100U && atomic_get(&route_stage) != 3; i++) {
		k_msleep(1);
	}

	return ok && atomic_get(&route_cpu_seen[1]) == 1 && atomic_get(&route_cpu_seen[0]) == 1;
}

#define RTC_NODE	DT_INST(0, arm_pl031)
#define RTC_DR		0x00
#define RTC_MR		0x04
#define RTC_IMSC	0x10
#define RTC_ICR		0x1c

#if DT_NODE_EXISTS(RTC_NODE)
static mm_reg_t rtc;
static struct k_sem rtc_sem;

static void rtc_isr(const void *arg)
{
	ARG_UNUSED(arg);

	sys_write32(1, rtc + RTC_ICR);
	k_sem_give(&rtc_sem);
}

/* The alarm fires at once when the match value is the current time */
static bool rtc_interrupts(void)
{
	device_map(&rtc, DT_REG_ADDR(RTC_NODE), DT_REG_SIZE(RTC_NODE), K_MEM_CACHE_NONE);
	if (k_sem_init(&rtc_sem, 0, K_SEM_MAX_LIMIT) != 0) {
		return false;
	}
	IRQ_CONNECT(DT_IRQN(RTC_NODE), DT_IRQ(RTC_NODE, priority), rtc_isr, NULL,
		    DT_IRQ(RTC_NODE, flags));
	irq_enable(DT_IRQN(RTC_NODE));
	sys_write32(1, rtc + RTC_IMSC);

	for (unsigned int i = 0; i < 3; i++) {
		sys_write32(sys_read32(rtc + RTC_DR), rtc + RTC_MR);
		if (k_sem_take(&rtc_sem, K_SECONDS(3)) != 0) {
			return false;
		}
	}

	/* One interrupt for each alarm */
	return k_sem_take(&rtc_sem, K_MSEC(20)) != 0;
}
#elif DT_NODE_EXISTS(DT_INST(0, ns16550))
/* Each transmitted character triggers an interrupt of the assigned UART */
static void uart_tx_callback(const struct device *dev, void *count)
{
	atomic_t *irqs = count;
	const uint8_t byte = 'U';

	uart_irq_update(dev);
	if (uart_irq_tx_ready(dev) != 0) {
		if (atomic_inc(irqs) + 1 == 3) {
			uart_irq_tx_disable(dev);
		} else {
			(void)uart_fifo_fill(dev, &byte, 1);
		}
	}
}

static bool rtc_interrupts(void)
{
	const struct device *const uart = DEVICE_DT_GET(DT_INST(0, ns16550));
	static atomic_t irqs;

	atomic_clear(&irqs);
	if (!device_is_ready(uart) ||
	    uart_irq_callback_user_data_set(uart, uart_tx_callback, &irqs) != 0) {
		return false;
	}

	uart_irq_tx_enable(uart);
	k_msleep(50);
	uart_irq_tx_disable(uart);
	(void)uart_irq_callback_user_data_set(uart, NULL, NULL);

	return atomic_get(&irqs) == 3;
}
#else
static bool rtc_interrupts(void)
{
	return false;
}
#endif

static void increment_shared(void)
{
	mm_reg_t shared;

	device_map(&shared, DT_REG_ADDR(DT_CHOSEN(zephyr_ipc_shm)), KB(4), K_MEM_CACHE_WB);
	atomic_inc((atomic_t *)shared);
}

static void exec_shared(void)
{
	uint8_t *va;
	void (*fn)(void);

	/* Map read-only + executable at stage 1 so instruction fetch reaches stage 2 XN */
	k_mem_map_phys_bare(&va, DT_REG_ADDR(DT_CHOSEN(zephyr_ipc_shm)), KB(4),
			    K_MEM_CACHE_WB | K_MEM_PERM_EXEC);
	fn = (void (*)(void))va;
	fn();
}

/* Runs on the last CPU */
static void execute(void *p1, void *p2, void *p3)
{
	unsigned int cpu = arch_num_cpus() - 1U;
	mm_reg_t unmapped;
	atomic_val_t command;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		command = atomic_clear(&mailbox->command);

		switch (command) {
		case CMD_SPIN:
			(void)irq_lock();
			atomic_set(&mailbox->result, RESULT_PASS);
			while (true) {
			}
		case CMD_SUSPEND:
			atomic_set(&mailbox->result, suspend() ? RESULT_PASS : RESULT_FAIL);
			break;
		case CMD_HOTPLUG:
			run_on(3, 0, restart_cpu, UINT_TO_POINTER(cpu));
			(void)arch_irq_lock();
			(void)psci(PSCI_CPU_OFF, 0, 0, 0);
			CODE_UNREACHABLE;
		case CMD_FP:
			atomic_set(&mailbox->result, fp_preserved() ? RESULT_PASS : RESULT_FAIL);
			break;
		case CMD_IRQ_BURST:
			atomic_set(&mailbox->result, irq_burst() ? RESULT_PASS : RESULT_FAIL);
			break;
		case CMD_ROUTE_WAKE:
			atomic_set(&mailbox->result, route_and_wake() ? RESULT_PASS : RESULT_FAIL);
			break;
		case CMD_RTC:
			atomic_set(&mailbox->result, rtc_interrupts() ? RESULT_PASS : RESULT_FAIL);
			break;
		case CMD_SHARED:
			increment_shared();
			atomic_set(&mailbox->result, RESULT_PASS);
			break;
		case CMD_SHARED_EXEC:
			exec_shared();
			atomic_set(&mailbox->result, RESULT_FAIL);
			break;
		case CMD_RESET:
			(void)psci(PSCI_SYSTEM_RESET, 0, 0, 0);
			break;
		case CMD_OFF:
			(void)psci(PSCI_SYSTEM_OFF, 0, 0, 0);
			break;
		case CMD_FAULT:
			device_map(&unmapped, UNMAPPED_ADDR, KB(4), K_MEM_CACHE_NONE);
			(void)sys_read32(unmapped);
			break;
		default:
			k_msleep(1);
			break;
		}
	}
}

int main(void)
{
	mm_reg_t addr;

	device_map(&addr, DT_REG_ADDR(DT_CHOSEN(zephyr_sram)) + MAILBOX_OFFSET, KB(4),
		   K_MEM_CACHE_WB);
	mailbox = (struct guest_mailbox *)addr;

	for (unsigned int i = 0; i < arch_num_cpus(); i++) {
		run_on(i, i, tick, &mailbox->ticks[i]);
	}
	run_on(2, arch_num_cpus() - 1U, execute, NULL);

	return 0;
}
