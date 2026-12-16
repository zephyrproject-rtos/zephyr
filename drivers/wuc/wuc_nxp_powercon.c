/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_powercon_wuc

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/wuc.h>
#include <zephyr/dt-bindings/wuc/wuc_nxp_powercon.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util.h>

#include <fsl_power.h>

/*
 * The binding names the available sources. The WUC API also accepts a raw
 * uint32_t. Check only the path and its index range before the HAL extracts
 * the low 9 IRQ bits or 6 DMA bits. Otherwise IRQ 512 would select IRQ 0.
 */
static bool powercon_wuc_in_range(uint32_t id)
{
	uint32_t index = id & BIT_MASK(NXP_POWERCON_WUC_PATH_POS);

	switch (id >> NXP_POWERCON_WUC_PATH_POS) {
	case NXP_POWERCON_WUC_PATH_IRQ:
		return index < POWERCON_CMC_CTRL_IRQ_WAKEUP_MASK_COUNT * 32U;
	case NXP_POWERCON_WUC_PATH_MAIN_DMA:
		return index < POWERCON_CMC_CTRL_DMA_WAKEUP_MASK_COUNT * 32U;
	case NXP_POWERCON_WUC_PATH_WAKE_DMA:
		/* CMC2 uses only indices 31 through 43 of the two DMA mask words. */
		return IN_RANGE(index, 31U, 43U);
	default:
		return false;
	}
}

static int powercon_wuc_update(uint32_t id, bool enable)
{
	unsigned int key;

	if (!powercon_wuc_in_range(id)) {
		return -EINVAL;
	}

	/*
	 * The HAL updates a shadow mask and applies it at low-power entry.
	 * Protect the read-modify-write when a timer ISR and a thread change
	 * different wakeup sources in the same word.
	 */
	key = irq_lock();
	if (enable) {
		POWER_EnableWakeupSource((power_wakeup_source_t)id);
	} else {
		POWER_DisableWakeupSource((power_wakeup_source_t)id);
	}
	irq_unlock(key);
	return 0;
}

static int powercon_wuc_enable(const struct device *dev, uint32_t id)
{
	ARG_UNUSED(dev);

	return powercon_wuc_update(id, true);
}

static int powercon_wuc_disable(const struct device *dev, uint32_t id)
{
	ARG_UNUSED(dev);

	return powercon_wuc_update(id, false);
}

static DEVICE_API(wuc, powercon_wuc_api) = {
	.enable = powercon_wuc_enable,
	.disable = powercon_wuc_disable,
};

#define POWERCON_WUC_DEFINE(inst)                                                                  \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, NULL, NULL, PRE_KERNEL_1,                          \
			      CONFIG_WUC_INIT_PRIORITY, &powercon_wuc_api);

DT_INST_FOREACH_STATUS_OKAY(POWERCON_WUC_DEFINE)
