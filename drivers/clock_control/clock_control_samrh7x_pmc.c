/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 CisLunar Industries
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT microchip_samrh7x_pmc

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/atmel_sam_pmc.h>
#include <zephyr/irq.h>
#include <soc.h>

static void samrh7x_pmc_peripheral_enable(uint32_t id)
{
	PMC_REGS->PMC_PCR = PMC_PCR_EN_Msk | PMC_PCR_CMD_Msk | PMC_PCR_PID(id);
}

static void samrh7x_pmc_peripheral_disable(uint32_t id)
{
	PMC_REGS->PMC_PCR = PMC_PCR_CMD_Msk | PMC_PCR_PID(id);
}

static bool samrh7x_pmc_peripheral_is_enabled(uint32_t id)
{
	unsigned int key = irq_lock();
	uint32_t pcr;

	/* Writing without CMD selects the peripheral to read back */
	PMC_REGS->PMC_PCR = PMC_PCR_PID(id);
	pcr = PMC_REGS->PMC_PCR;

	irq_unlock(key);

	return (pcr & PMC_PCR_EN_Msk) != 0;
}

static int samrh7x_clock_control_on(const struct device *dev, clock_control_subsys_t sys)
{
	ARG_UNUSED(dev);

	const struct atmel_sam_pmc_config *cfg = (const struct atmel_sam_pmc_config *)sys;

	if (cfg == NULL) {
		return -ENXIO;
	}

	switch (cfg->clock_type) {
	case PMC_TYPE_PERIPHERAL:
		samrh7x_pmc_peripheral_enable(cfg->peripheral_id);
		break;
	default:
		return -ENODEV;
	}

	return 0;
}

static int samrh7x_clock_control_off(const struct device *dev, clock_control_subsys_t sys)
{
	ARG_UNUSED(dev);

	const struct atmel_sam_pmc_config *cfg = (const struct atmel_sam_pmc_config *)sys;

	if (cfg == NULL) {
		return -ENXIO;
	}

	switch (cfg->clock_type) {
	case PMC_TYPE_PERIPHERAL:
		samrh7x_pmc_peripheral_disable(cfg->peripheral_id);
		break;
	default:
		return -ENODEV;
	}

	return 0;
}

static int samrh7x_clock_control_get_rate(const struct device *dev, clock_control_subsys_t sys,
					  uint32_t *rate)
{
	ARG_UNUSED(dev);

	const struct atmel_sam_pmc_config *cfg = (const struct atmel_sam_pmc_config *)sys;

	if (cfg == NULL) {
		return -ENXIO;
	}

	switch (cfg->clock_type) {
	case PMC_TYPE_PERIPHERAL:
		/* Peripheral clocks run at MCK, which is HCLK / MDIV */
		*rate = CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC / CONFIG_SOC_SAMRH7X_MDIV;
		break;
	default:
		return -ENODEV;
	}

	return 0;
}

static enum clock_control_status samrh7x_clock_control_get_status(const struct device *dev,
								  clock_control_subsys_t sys)
{
	ARG_UNUSED(dev);

	const struct atmel_sam_pmc_config *cfg = (const struct atmel_sam_pmc_config *)sys;

	if (cfg == NULL) {
		return CLOCK_CONTROL_STATUS_UNKNOWN;
	}

	switch (cfg->clock_type) {
	case PMC_TYPE_PERIPHERAL:
		return samrh7x_pmc_peripheral_is_enabled(cfg->peripheral_id)
			       ? CLOCK_CONTROL_STATUS_ON
			       : CLOCK_CONTROL_STATUS_OFF;
	default:
		return CLOCK_CONTROL_STATUS_UNKNOWN;
	}
}

static DEVICE_API(clock_control, samrh7x_clock_control_api) = {
	.on = samrh7x_clock_control_on,
	.off = samrh7x_clock_control_off,
	.get_rate = samrh7x_clock_control_get_rate,
	.get_status = samrh7x_clock_control_get_status,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, PRE_KERNEL_1, CONFIG_CLOCK_CONTROL_INIT_PRIORITY,
		      &samrh7x_clock_control_api);
