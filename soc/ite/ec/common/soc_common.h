/*
 * Copyright (c) 2017 Jean-Paul Etienne <fractalclone@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file configuration macros for riscv SOCs supporting the riscv
 *       privileged architecture specification
 */

#ifndef __SOC_COMMON_H_
#define __SOC_COMMON_H_

#include "chip_chipregs.h"

#ifndef _ASMLANGUAGE

#include <zephyr/sys/sys_io.h>

struct ite_clk_cfg {
	uint8_t ctrl;
	uint8_t bits;
};

/**
 * @brief Extended-control register configuration.
 *
 * Describes the register address and bitmaps used to enable and disable.
 */
struct ite_extend_control {
	/** The extend_control register address. */
	mm_reg_t addr;
	/** Bitmap of bits to enable. */
	uint8_t enable_bitmap;
	/** Bitmap of bits to disable. */
	uint8_t disable_bitmap;
};

#ifdef CONFIG_HAS_ITE_INTC

#if CONFIG_NUM_IRQS <= 255
typedef uint8_t ite_irq_t;
#else
BUILD_ASSERT(!IS_ENABLED(CONFIG_SOC_SERIES_IT8XXX2),
	     "it8xxx2 SoC series only support 8-bit irq number size");
typedef uint16_t ite_irq_t;
#endif /* CONFIG_NUM_IRQS <= 255 */

/*
 * Save current interrupt state of soc-level into ier_setting[] with
 * disabling interrupt.
 */
void ite_intc_save_and_disable_interrupts(void);
/* Restore interrupt state of soc-level from ier_setting[], use with care. */
void ite_intc_restore_interrupts(void);

extern void ite_intc_irq_enable(unsigned int irq);
extern void ite_intc_irq_disable(unsigned int irq);
extern ite_irq_t ite_intc_get_irq_num(void);
extern int ite_intc_irq_is_enable(unsigned int irq);
extern void ite_intc_irq_polarity_set(unsigned int irq, unsigned int flags);
#define IT8XXX2_INTC_GROUP_CNT 24

struct ite_intc_pending_snapshot {
	uint8_t pending[IT8XXX2_INTC_GROUP_CNT];
};

extern void ite_intc_isr_clear(unsigned int irq);
void ite_intc_snapshot_pending_irqs(struct ite_intc_pending_snapshot *snapshot);
void ite_intc_log_pending_irqs(const struct ite_intc_pending_snapshot *snapshot);
void ite_intc_init(void);
bool ite_intc_no_irq(void);
#endif /* CONFIG_HAS_ITE_INTC */

#ifdef CONFIG_SOC_IT8XXX2_PLL_FLASH_48M
void timer_5ms_one_shot(void);
#endif

uint32_t chip_get_pll_freq(void);
void chip_pll_ctrl(enum chip_pll_mode mode);
void riscv_idle(enum chip_pll_mode mode, unsigned int key);

/* Functions for managing the CPU idle state */
void chip_permit_idle(void);
void chip_block_idle(void);
bool cpu_idle_not_allowed(void);

/**
 * @brief Apply extend-control register configurations.
 *
 * @param extend_ctrl Extend-control configuration array.
 * @param cnt Number of entries.
 */
void ite_apply_extend_control(const struct ite_extend_control *extend_ctrl, const size_t cnt);

#endif /* !_ASMLANGUAGE */

#endif /* __SOC_COMMON_H_ */
