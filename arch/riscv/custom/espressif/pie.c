/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/arch/riscv/csr.h>
#include <kernel_arch_func.h>
#include <pie_context.h>

/* Thread whose registers are live in the PIE unit, read on exception exit */
struct k_thread *z_riscv_esp_pie_owner;

/* esp.lp.* instructions (custom-1, funct3 0 to 5), or a CSR instruction on a loop register */
static bool is_hwlp_instruction(uint32_t insn)
{
	uint32_t opcode = insn & 0x7FU;
	uint32_t csr = insn >> 20;

	if (opcode == 0x2BU) {
		return ((insn >> 12) & 0x7U) <= 5U;
	}

	return (opcode == 0x73U) && (((insn >> 12) & 0x3U) != 0U) && (csr >= ESP_CSR_LOOP0_START) &&
	       (csr <= ESP_CSR_LOOP1_COUNT);
}

bool z_riscv_custom_fault_handler(struct arch_esf *esf)
{
	unsigned long mcause = csr_read(mcause) & CONFIG_RISCV_MCAUSE_EXCEPTION_MASK;
	struct k_thread *owner;
	unsigned long ext_ill;
	uint32_t insn;

	if (mcause != RISCV_EXC_ILLEGAL_INSTR) {
		return false;
	}

	ext_ill = csr_swap(ESP_CSR_EXT_ILL, 0);

	if (arch_is_in_isr()) {
		return false;
	}

	insn = (uint32_t)csr_read(mtval);

	if ((esf->soc_context.hwlp_state == ESP_COPROC_STATE_OFF) && is_hwlp_instruction(insn)) {
		esf->soc_context.hwlp_state = ESP_COPROC_STATE_CLEAN;
		esf->soc_context.loop0_start = 0U;
		esf->soc_context.loop0_end = 0U;
		esf->soc_context.loop0_count = 0U;
		esf->soc_context.loop1_start = 0U;
		esf->soc_context.loop1_end = 0U;
		esf->soc_context.loop1_count = 0U;

		return true;
	}

	if ((esf->soc_context.pie_state != ESP_COPROC_STATE_OFF) ||
	    ((ext_ill & ESP_EXT_ILL_PIE) == 0U)) {
		return false;
	}

	if (IS_ENABLED(CONFIG_USERSPACE) && k_thread_is_user_thread(_current) &&
	    ((esf->mstatus & RV_STATUS_PP) != RV_STATUS_PP_U)) {
		return false;
	}

	owner = z_riscv_esp_pie_owner;

	csr_write(ESP_CSR_PIE_STATE, ESP_COPROC_STATE_INITIAL);

	if (owner != _current) {
		if (owner != NULL) {
			z_riscv_esp_pie_save(&owner->arch.esp_pie_context);
		}
		z_riscv_esp_pie_restore(&_current->arch.esp_pie_context);
		z_riscv_esp_pie_owner = _current;
	}

	esf->soc_context.pie_state = ESP_COPROC_STATE_INITIAL;

	return true;
}

void z_riscv_custom_thread_init(struct k_thread *thread)
{
	__ASSERT(IS_ALIGNED(&thread->arch.esp_pie_context, 16),
		 "PIE save area of thread %p not 16-byte aligned", thread);

	(void)memset(&thread->arch.esp_pie_context, 0, sizeof(thread->arch.esp_pie_context));
}

void z_riscv_custom_thread_abort(struct k_thread *thread)
{
	unsigned int key = arch_irq_lock();

	if (z_riscv_esp_pie_owner == thread) {
		z_riscv_esp_pie_owner = NULL;
	}

	arch_irq_unlock(key);
}
