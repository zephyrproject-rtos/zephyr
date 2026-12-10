/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <soc.h>
#include <zephyr/arch/riscv/sys_io.h>
#include <zephyr/cache.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/interrupt_controller/riscv_clic.h>
#include <zephyr/init.h>

#if defined(CONFIG_SOC_QCR373_AP) && (defined(CONFIG_REBOOT) || defined(CONFIG_RESET_QCR373))
#include <zephyr/dt-bindings/reset/qcr373-reset.h>
#include <zephyr/irq.h>
#include <zephyr/linker/sections.h>
#include <zephyr/sys/reboot.h>

#include <qualcomm/qcr373/aon_reg.h>
#include <qualcomm/qcr373/glb_reg.h>
#include <qualcomm/qcr373/hbn_reg.h>
#endif

#define QCR373_CORE_ID_AP 0xa900a900U
#define QCR373_CORE_ID_NP 0xf900f900U

uint8_t qcr373_get_core_type(void)
{
	const uintptr_t core_id_addr = DT_REG_ADDR(DT_NODELABEL(core_id));

	switch (sys_read32(core_id_addr)) {
		case QCR373_CORE_ID_AP:
			return QCR373_CORE_AP;
		case QCR373_CORE_ID_NP:
			return QCR373_CORE_NP;
		default:
			return QCR373_CORE_MAX;
	}
}

#if defined(CONFIG_SOC_QCR373_AP) && defined(CONFIG_CLIC) && \
	defined(CONFIG_RISCV_MACHINE_TIMER) && (CONFIG_CLIC_PARAMETER_MNLBITS > 0)
static int qcr373_system_timer_priority_init(void)
{
	/* Keep the system clock above the levels assigned to peripheral IRQs. */
	riscv_clic_irq_priority_set(DT_IRQN(DT_NODELABEL(mtimer)), UINT32_MAX, 0U);
	return 0;
}

/* The machine timer sets its initial priority in PRE_KERNEL_2. */
SYS_INIT(qcr373_system_timer_priority_init, POST_KERNEL, 0);
#endif

#ifdef CONFIG_ARCH_CACHE
void arch_cache_init(void)
{
	sys_cache_instr_enable();
	sys_cache_data_enable();
	(void)sys_cache_data_flush_all();
	(void)sys_cache_instr_invd_all();
}
#endif

#if defined(CONFIG_SOC_QCR373_AP) && (defined(CONFIG_REBOOT) || defined(CONFIG_RESET_QCR373))
/* The RC32M 8 MHz selection occupies bit 25 in CTRL1. */
#define QCR373_RC32M_SPEED_8M BIT(25)
#define QCR373_REBOOT_DIV_TIMEOUT 1024U

/* Run from SRAM while switching the AP clock during XIP reboot. */
static FUNC_NORETURN void __ramfunc qcr373_reset_ap_from_sram(uint32_t id)
{
	const uintptr_t div_ctrl = GLB_BASE + GLB_SYS_CFG1_OFFSET;
	const uintptr_t reset_ctrl = GLB_BASE + GLB_SWRST_CFG2_OFFSET;
	uint32_t reset_mask = GLB_REG_CTRL_CPU_RESET_MSK;

	if (id == QCR373_RESET_CHIP) {
		reset_mask = GLB_REG_CTRL_PWRON_RST_MSK;
	} else if (id == QCR373_RESET_SYSTEM) {
		reset_mask |= GLB_REG_CTRL_SYS_RESET_MSK;
	}

	/* Restore the 32 MHz oscillator and select it as the AP root. */
	sys_clear_bits(AON_BASE + AON_RC32M_CTRL1_AON_OFFSET,
		       QCR373_RC32M_SPEED_8M);
	sys_set_bits(AON_BASE + AON_RC32M_CTRL2_AON_OFFSET,
		     AON_RC32M_EXT_CODE_SEL_MSK);
	sys_clear_bits(HBN_BASE + HBN_GLB_OFFSET, HBN_ROOT_CLK_SEL_MSK);

	/* Set CPU and BCLK to divide by one before asserting reset. */
	sys_clear_bits(GLB_BASE + GLB_SYS_CFG0_OFFSET,
		       GLB_REG_MAIN_FCLK_DIV_MSK | GLB_REG_BCLK_DIV_MSK);
	sys_set_bits(div_ctrl, GLB_REG_BCLK_DIV_ACT_PULSE_MSK);
	for (uint32_t i = 0U; i < QCR373_REBOOT_DIV_TIMEOUT; i++) {
		if ((sys_read32(div_ctrl) & GLB_STS_BCLK_PROT_DONE_MSK) != 0U) {
			break;
		}
	}

	sys_clear_bits(reset_ctrl, reset_mask);
	sys_set_bits(reset_ctrl, reset_mask);
	if (id != QCR373_RESET_SYSTEM) {
		sys_clear_bits(reset_ctrl, reset_mask);
	}
	__asm__ volatile("fence iorw, iorw" ::: "memory");

	for (;;) {
	}
}

#ifdef CONFIG_RESET_QCR373
FUNC_NORETURN void qcr373_reset_ap(uint32_t id)
{
	(void)irq_lock();
	if (IS_ENABLED(CONFIG_DCACHE)) {
		sys_cache_data_disable();
	}
	if (IS_ENABLED(CONFIG_ICACHE)) {
		sys_cache_instr_disable();
	}
	qcr373_reset_ap_from_sram(id);
}
#endif

#ifdef CONFIG_REBOOT
void sys_arch_reboot(int type)
{
	qcr373_reset_ap_from_sram(type == SYS_REBOOT_WARM ? QCR373_RESET_AP : QCR373_RESET_SYSTEM);
}
#endif
#endif
