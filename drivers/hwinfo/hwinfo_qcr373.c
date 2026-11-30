/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/irq.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <qualcomm/qcr373/bflb_soc.h>
#include <qualcomm/qcr373/glb_reg.h>

/* Source bits within the GLB top reset recorder. */
#define QCR373_RESET_ANA_POWER  BIT(0)
#define QCR373_RESET_EXT_PIN    BIT(1)
#define QCR373_RESET_PDS        BIT(2)
#define QCR373_RESET_WDT        BIT(3)
#define QCR373_RESET_CPU_POR    BIT(4)
#define QCR373_RESET_SYS        BIT(5)
#define QCR373_RESET_CPU_SYSREQ BIT(6)

static uint32_t qcr373_reset_cause(uint32_t recorder)
{
	uint32_t cause = 0U;

	if ((recorder & QCR373_RESET_ANA_POWER) != 0U) {
		cause |= RESET_POR;
	}
	if ((recorder & QCR373_RESET_EXT_PIN) != 0U) {
		cause |= RESET_PIN;
	}
	if ((recorder & QCR373_RESET_PDS) != 0U) {
		cause |= RESET_LOW_POWER_WAKE;
	}
	if ((recorder & QCR373_RESET_WDT) != 0U) {
		cause |= RESET_WATCHDOG;
	}
	/* These two signals identify the reset domains. */
	if ((recorder & (QCR373_RESET_CPU_POR | QCR373_RESET_SYS)) != 0U) {
		cause |= RESET_HARDWARE;
	}
	if ((recorder & QCR373_RESET_CPU_SYSREQ) != 0U) {
		cause |= RESET_SOFTWARE;
	}

	return cause;
}

int z_impl_hwinfo_get_reset_cause(uint32_t *cause)
{
	uint32_t status = sys_read32(GLB_BASE + GLB_RESET_STS0_OFFSET);

	*cause = qcr373_reset_cause(FIELD_GET(GLB_TOP_RESET_RECORDER_MSK, status));
	return 0;
}

int z_impl_hwinfo_clear_reset_cause(void)
{
	const uintptr_t address = GLB_BASE + GLB_RESET_STS0_OFFSET;
	unsigned int key = irq_lock();

	/* The recorder clears on the rising edge of the clear bit. */
	sys_clear_bits(address, GLB_CLR_TOP_RESET_RECORDER_MSK);
	sys_set_bits(address, GLB_CLR_TOP_RESET_RECORDER_MSK);
	sys_clear_bits(address, GLB_CLR_TOP_RESET_RECORDER_MSK);
	irq_unlock(key);
	return 0;
}

int z_impl_hwinfo_get_supported_reset_cause(uint32_t *supported)
{
	*supported = qcr373_reset_cause(BIT_MASK(GLB_TOP_RESET_RECORDER_LEN));
	return 0;
}
