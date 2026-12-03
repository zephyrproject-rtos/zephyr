/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/sys/util.h>

/* UG585, SLCR REBOOT_STATUS. Flags accumulate until cleared or power is removed. */
#define REBOOT_STATUS       0x258
#define REBOOT_SWDT         BIT(16)
#define REBOOT_AWDT0        BIT(17)
#define REBOOT_AWDT1        BIT(18)
#define REBOOT_SOFT         BIT(19)
#define REBOOT_DEBUG        BIT(20)
#define REBOOT_PIN          BIT(21)
#define REBOOT_POR          BIT(22)
#define REBOOT_CAUSE_MASK   GENMASK(22, 16)

static const struct device *const slcr = DEVICE_DT_GET(DT_NODELABEL(slcr));

int z_impl_hwinfo_get_reset_cause(uint32_t *cause)
{
	uint32_t status;
	uint32_t flags = 0;
	int ret;

	if (!device_is_ready(slcr)) {
		return -ENODEV;
	}

	ret = syscon_read_reg(slcr, REBOOT_STATUS, &status);
	if (ret < 0) {
		return ret;
	}

	if (status & REBOOT_POR) {
		flags |= RESET_POR;
	}
	if (status & REBOOT_PIN) {
		flags |= RESET_PIN;
	}
	if (status & REBOOT_DEBUG) {
		flags |= RESET_DEBUG;
	}
	if (status & REBOOT_SOFT) {
		flags |= RESET_SOFTWARE;
	}
	if (status & (REBOOT_AWDT0 | REBOOT_AWDT1 | REBOOT_SWDT)) {
		flags |= RESET_WATCHDOG;
	}
	*cause = flags;

	return 0;
}

int z_impl_hwinfo_clear_reset_cause(void)
{
	uint32_t status;
	int ret;

	if (!device_is_ready(slcr)) {
		return -ENODEV;
	}

	/* SoC initialization unlocks the SLCR. Preserve the bootloader scratch field. */
	ret = syscon_update_bits(slcr, REBOOT_STATUS, REBOOT_CAUSE_MASK, 0);
	if (ret < 0) {
		return ret;
	}
	ret = syscon_read_reg(slcr, REBOOT_STATUS, &status);
	if (ret < 0) {
		return ret;
	}

	return (status & REBOOT_CAUSE_MASK) ? -EIO : 0;
}

int z_impl_hwinfo_get_supported_reset_cause(uint32_t *supported)
{
	*supported = RESET_POR | RESET_PIN | RESET_DEBUG | RESET_SOFTWARE | RESET_WATCHDOG;

	return 0;
}
