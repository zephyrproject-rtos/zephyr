/*
 * Copyright (c) 2025 Linumiz GmbH
 * Copyright (c) 2026 Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/sys/byteorder.h>
#include <string.h>

/*
 * FACTORYREGION - read-only OTP region containing factory-programmed device
 * identity data. Base address differs per SoC family; resolved via syscon
 * device bound to DT_NODELABEL(factoryregion).
 *
 *   MSPM0:   0x41C40000
 *   MSPM33C: 0x80111000
 *   AM13E:   0x60111000
 */
#define MSPM0_FACTORYREGION_TRACEID_OFS  0x00U
#define MSPM0_FACTORYREGION_DEVICEID_OFS 0x04U
#define MSPM0_FACTORYREGION_USERID_OFS   0x08U

/*
 * SYSCTL RSTCAUSE - records the cause of the last reset.
 * IMPORTANT: the ID field [4:0] is READ-TO-CLEAR. Reading it clears the
 * register. The value must be cached after the first read.
 *
 * SYSCTL base and RSTCAUSE offset are identical across MSPM0, MSPM33, AM13.
 */
#define MSPM0_SYSCTL_RSTCAUSE_OFS	0x1220U
#define MSPM0_RSTCAUSE_ID_MASK		0x0000001FU

/* RSTCAUSE.ID field values - TRM SYSCTL chapter */
#define MSPM0_RSTCAUSE_PORHWFAIL	0x01U /* POR hardware failure          */
#define MSPM0_RSTCAUSE_POREXNRST	0x02U /* NRST > 1s triggered POR       */
#define MSPM0_RSTCAUSE_PORSW		0x03U /* Software triggered POR        */
#define MSPM0_RSTCAUSE_BORSUPPLY	0x04U /* BOR0 supply violation         */
#define MSPM0_RSTCAUSE_BORWAKESHUTDN	0x05U /* Wake from SHUTDOWN mode       */
#define MSPM0_RSTCAUSE_BOOTPARITY	0x08U /* Non-PMU trim parity fault     */
#define MSPM0_RSTCAUSE_BOOTCLKFAIL	0x09U /* Fatal clock failure           */
#define MSPM0_RSTCAUSE_BOOTEXNRST	0x0CU /* NRST < 1s triggered BOOTRST   */
#define MSPM0_RSTCAUSE_BOOTSW		0x0DU /* Software triggered BOOTRST    */
#define MSPM0_RSTCAUSE_SYSWWDT0		0x0EU /* WWDT0 window violation        */
#define MSPM0_RSTCAUSE_SYSBSLEXIT	0x10U /* BSL exit                      */
#define MSPM0_RSTCAUSE_SYSBSLENTRY	0x11U /* BSL entry                     */
#define MSPM0_RSTCAUSE_SYSWWDT1		0x13U /* WWDT1 window violation        */
#define MSPM0_RSTCAUSE_SYSFLASHECC	0x14U /* Flash uncorrectable ECC error */
#define MSPM0_RSTCAUSE_SYSCPULOCK	0x15U /* CPU lockup                    */
#define MSPM0_RSTCAUSE_SYSDBG		0x1AU /* Debug triggered SYSRST        */
#define MSPM0_RSTCAUSE_SYSSW		0x1BU /* Software triggered SYSRST     */
#define MSPM0_RSTCAUSE_CPUDBG		0x1CU /* Debug triggered CPURST        */
#define MSPM0_RSTCAUSE_CPUSW		0x1DU /* Software triggered CPURST     */

/* Cached reset cause - RSTCAUSE register is read-to-clear */
static uint32_t reset_cause;

static const struct device *const sysctl_dev =
	DEVICE_DT_GET(DT_NODELABEL(sysctl));
static const struct device *const factoryregion_dev =
	DEVICE_DT_GET(DT_NODELABEL(factoryregion));

ssize_t z_impl_hwinfo_get_device_id(uint8_t *buffer, size_t length)
{
	/* TRACEID first: DEVICEID and USERID are the same on every part of a SKU */
	static const uint32_t offsets[] = {
		MSPM0_FACTORYREGION_TRACEID_OFS,
		MSPM0_FACTORYREGION_DEVICEID_OFS,
		MSPM0_FACTORYREGION_USERID_OFS,
	};
	uint8_t id[ARRAY_SIZE(offsets) * sizeof(uint32_t)];
	uint32_t val;
	int ret;

	if (!device_is_ready(factoryregion_dev)) {
		return -ENODEV;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(offsets); i++) {
		ret = syscon_read_reg(factoryregion_dev, offsets[i], &val);
		if (ret < 0) {
			return ret;
		}
		sys_put_be32(val, &id[i * sizeof(uint32_t)]);
	}

	length = MIN(length, sizeof(id));
	memcpy(buffer, id, length);

	return (ssize_t)length;
}

int z_impl_hwinfo_get_reset_cause(uint32_t *cause)
{
	uint32_t reason;
	uint32_t raw;
	int ret;

	if (reset_cause != 0) {
		*cause = reset_cause;
		return 0;
	}

	if (!device_is_ready(sysctl_dev)) {
		return -ENODEV;
	}

	ret = syscon_read_reg(sysctl_dev, MSPM0_SYSCTL_RSTCAUSE_OFS, &raw);
	if (ret < 0) {
		return ret;
	}

	reason = raw & MSPM0_RSTCAUSE_ID_MASK;
	switch (reason) {
	case MSPM0_RSTCAUSE_PORHWFAIL:
		*cause = RESET_POR;
		break;
	case MSPM0_RSTCAUSE_POREXNRST:
		__fallthrough;
	case MSPM0_RSTCAUSE_BOOTEXNRST:
		*cause = RESET_PIN;
		break;
	case MSPM0_RSTCAUSE_PORSW:
		__fallthrough;
	case MSPM0_RSTCAUSE_BOOTSW:
		__fallthrough;
	case MSPM0_RSTCAUSE_SYSSW:
		__fallthrough;
	case MSPM0_RSTCAUSE_CPUSW:
		*cause = RESET_SOFTWARE;
		break;
	case MSPM0_RSTCAUSE_BORSUPPLY:
		*cause = RESET_BROWNOUT;
		break;
	case MSPM0_RSTCAUSE_BORWAKESHUTDN:
		*cause = RESET_LOW_POWER_WAKE;
		break;
	case MSPM0_RSTCAUSE_BOOTPARITY:
		*cause = RESET_PARITY;
		break;
	case MSPM0_RSTCAUSE_BOOTCLKFAIL:
		*cause = RESET_CLOCK;
		break;
	case MSPM0_RSTCAUSE_SYSBSLEXIT:
		__fallthrough;
	case MSPM0_RSTCAUSE_SYSBSLENTRY:
		*cause = RESET_BOOTLOADER;
		break;
	case MSPM0_RSTCAUSE_SYSWWDT0:
		__fallthrough;
	case MSPM0_RSTCAUSE_SYSWWDT1:
		*cause = RESET_WATCHDOG;
		break;
	case MSPM0_RSTCAUSE_SYSFLASHECC:
		*cause = RESET_FLASH;
		break;
	case MSPM0_RSTCAUSE_SYSCPULOCK:
		*cause = RESET_CPU_LOCKUP;
		break;
	case MSPM0_RSTCAUSE_SYSDBG:
		__fallthrough;
	case MSPM0_RSTCAUSE_CPUDBG:
		*cause = RESET_DEBUG;
		break;
	default:
		*cause = 0;
		break;
	}

	reset_cause = *cause;

	return 0;
}

int z_impl_hwinfo_clear_reset_cause(void)
{
	reset_cause = 0;

	return 0;
}

int z_impl_hwinfo_get_supported_reset_cause(uint32_t *supported)
{
	*supported = RESET_POR
		   | RESET_PIN
		   | RESET_SOFTWARE
		   | RESET_BROWNOUT
		   | RESET_LOW_POWER_WAKE
		   | RESET_PARITY
		   | RESET_CLOCK
		   | RESET_BOOTLOADER
		   | RESET_WATCHDOG
		   | RESET_FLASH
		   | RESET_CPU_LOCKUP
		   | RESET_DEBUG;

	return 0;
}
