/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/sys/util.h>

#include <hal_ch32fun.h>

/* R8_RESET_STATUS bit 2: local reset by waking, the low two bits hold the last reset. */
#define HWINFO_WCH_CH5XX_LRW_FLAG 0x04

int z_impl_hwinfo_get_reset_cause(uint32_t *cause)
{
	uint8_t flag = R8_RESET_STATUS & RB_RESET_FLAG;

	*cause = 0;
	if (flag == RST_FLAG_GPWSM) {
		*cause = RESET_LOW_POWER_WAKE;
		return 0;
	}

	if ((flag & HWINFO_WCH_CH5XX_LRW_FLAG) != 0) {
		*cause |= RESET_LOW_POWER_WAKE;
	}

	switch (flag & 0x03) {
	case RST_FLAG_SW:
		*cause |= RESET_SOFTWARE;
		break;
	case RST_FLAG_RPOR:
		*cause |= RESET_POR;
		break;
	case RST_FLAG_WTR:
		*cause |= RESET_WATCHDOG;
		break;
	case RST_FLAG_MR:
		*cause |= RESET_PIN;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

int z_impl_hwinfo_clear_reset_cause(void)
{
	/* R8_RESET_STATUS is read-only; the flags are replaced by the next reset. */
	return -ENOTSUP;
}

int z_impl_hwinfo_get_supported_reset_cause(uint32_t *supported)
{
	*supported = RESET_WATCHDOG | RESET_PIN | RESET_POR | RESET_SOFTWARE | RESET_LOW_POWER_WAKE;

	return 0;
}
