/*
 * Copyright (c) 2020 Nuvoton Technology Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _NUVOTON_NPCX_SOC_ESPI_H_
#define _NUVOTON_NPCX_SOC_ESPI_H_

#include <zephyr/device.h>
#include <zephyr/sys/util.h>
#include <soc.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Clear RSTBUFHEADS, FLASH_ACC_TX_AVAIL, and FLASH_ACC_NP_FREE */
#define NPCX_FLASHCTL_ACCESS_MASK     (~(BIT(NPCX_FLASHCTL_RSTBUFHEADS) |   \
					 BIT(NPCX_FLASHCTL_FLASH_NP_FREE) | \
					 BIT(NPCX_FLASHCTL_FLASH_ACC_TX_AVAIL)))

/*
 * Safe read-modify-write of FLASHCTL.
 *
 * FLASH_ACC_NP_FREE reads back as 1 during automatic reads, and FLASH_ACC_TX_AVAIL
 * reads back as 1 while a packet is pending. Writing those back would make the HW
 * release NP_FREE (or re-enqueue a packet) without checking the queue state,
 * so the host could issue an extra flash read. Always strip the status/W1
 * bits before applying the requested changes.
 */
static inline void npcx_flashctl_update(struct espi_reg *inst, uint32_t clr, uint32_t set)
{
	uint32_t tmp = inst->FLASHCTL & NPCX_FLASHCTL_ACCESS_MASK;

	tmp &= ~clr;
	tmp |= set;
	inst->FLASHCTL = tmp;
}

/*
 * Configure eSPI TAF automatic read mode according to CONFIG_ESPI_TAF_AUTO_MODE.
 * Writes FLASHCTL only when the bit actually changes, to avoid needless
 * read-modify-write cycles.
 */
static inline void npcx_flashctl_config_taf_auto_read(struct espi_reg *inst)
{
#if defined(CONFIG_ESPI_TAF_AUTO_MODE)
	if (!IS_BIT_SET(inst->FLASHCTL, NPCX_FLASHCTL_SAF_AUTO_READ)) {
		npcx_flashctl_update(inst, 0, BIT(NPCX_FLASHCTL_SAF_AUTO_READ));
	}
#else
	if (IS_BIT_SET(inst->FLASHCTL, NPCX_FLASHCTL_SAF_AUTO_READ)) {
		npcx_flashctl_update(inst, BIT(NPCX_FLASHCTL_SAF_AUTO_READ), 0);
	}
#endif
}

/**
 * @brief Turn on all interrupts of eSPI host interface module.
 *
 * @param dev Pointer to structure device of eSPI module
 */
void npcx_espi_enable_interrupts(const struct device *dev);

/**
 * @brief Turn off all interrupts of eSPI host interface module.
 *
 * @param dev Pointer to structure device of eSPI module
 */
void npcx_espi_disable_interrupts(const struct device *dev);

#ifdef __cplusplus
}
#endif

#endif /* _NUVOTON_NPCX_SOC_ESPI_H_ */
