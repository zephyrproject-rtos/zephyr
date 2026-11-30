/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT qcom_qcr373_reset

#include <soc.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/dt-bindings/reset/qcr373-reset.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define QCR373_RESET_LINES_PER_REG 32U
#define QCR373_RESET_BIT(id)       BIT((id) % QCR373_RESET_LINES_PER_REG)
#define QCR373_NP_RESET_MASK       BIT(8)

struct qcr373_reset_config {
	uintptr_t glb;
	uintptr_t wl;
};

static struct k_spinlock qcr373_reset_lock;

static bool qcr373_reset_is_ap(uint32_t id)
{
	return id == QCR373_RESET_AP || id == QCR373_RESET_SYSTEM || id == QCR373_RESET_CHIP;
}

static int qcr373_reset_get_line(const struct device *dev, uint32_t id, uintptr_t *addr,
				 uint32_t *mask)
{
	const struct qcr373_reset_config *config = dev->config;
	static const uint32_t valid_lines[] = {
		QCR373_RESET_BIT(QCR373_RESET_WIFI) | QCR373_RESET_BIT(QCR373_RESET_BTDM) |
		QCR373_RESET_BIT(QCR373_RESET_ZIGBEE) | QCR373_RESET_BIT(QCR373_RESET_BLE2) |
		QCR373_RESET_BIT(QCR373_RESET_ZIGBEE2) | QCR373_RESET_BIT(QCR373_RESET_USB) |
		QCR373_RESET_BIT(QCR373_RESET_MIX2) | QCR373_RESET_BIT(QCR373_RESET_AUDIO) |
		QCR373_RESET_BIT(QCR373_RESET_SDH) | QCR373_RESET_BIT(QCR373_RESET_EMAC) |
		QCR373_RESET_BIT(QCR373_RESET_DMA2),
		QCR373_RESET_BIT(QCR373_RESET_GPIP) | QCR373_RESET_BIT(QCR373_RESET_SEC_ENG) |
		QCR373_RESET_BIT(QCR373_RESET_DMA) | QCR373_RESET_BIT(QCR373_RESET_SDU) |
		QCR373_RESET_BIT(QCR373_RESET_UART0) | QCR373_RESET_BIT(QCR373_RESET_UART1) |
		QCR373_RESET_BIT(QCR373_RESET_SPI) | QCR373_RESET_BIT(QCR373_RESET_I2C0) |
		QCR373_RESET_BIT(QCR373_RESET_PWM) | QCR373_RESET_BIT(QCR373_RESET_TIMER) |
		QCR373_RESET_BIT(QCR373_RESET_IR) | QCR373_RESET_BIT(QCR373_RESET_CHECKSUM) |
		QCR373_RESET_BIT(QCR373_RESET_DBI) | QCR373_RESET_BIT(QCR373_RESET_I2C1) |
		QCR373_RESET_BIT(QCR373_RESET_I2S) | QCR373_RESET_BIT(QCR373_RESET_AUSOLO),
	};
	uint32_t reg = id / QCR373_RESET_LINES_PER_REG;

	if (id == QCR373_RESET_NP) {
		*addr = config->wl;
		*mask = QCR373_NP_RESET_MASK;
		return 0;
	}
	if (qcr373_reset_is_ap(id)) {
		return -ENOTSUP;
	}
	if (reg >= ARRAY_SIZE(valid_lines) || (valid_lines[reg] & QCR373_RESET_BIT(id)) == 0U) {
		return -EINVAL;
	}

	*addr = config->glb + reg * sizeof(uint32_t);
	*mask = QCR373_RESET_BIT(id);
	return 0;
}

static int qcr373_reset_update(uintptr_t addr, uint32_t mask, bool asserted)
{
	uint32_t old = sys_read32(addr);
	uint32_t value = asserted ? old | mask : old & ~mask;

	if (value != old) {
		sys_write32(value, addr);
	}
	return ((sys_read32(addr) & mask) != 0U) == asserted ? 0 : -EIO;
}

static int qcr373_reset_set_state(const struct device *dev, uint32_t id, bool asserted)
{
	uintptr_t addr;
	uint32_t mask;
	int ret = qcr373_reset_get_line(dev, id, &addr, &mask);

	if (ret < 0) {
		return ret;
	}
	K_SPINLOCK(&qcr373_reset_lock) {
		ret = qcr373_reset_update(addr, mask, asserted);
	}
	return ret;
}

static int qcr373_reset_status(const struct device *dev, uint32_t id, uint8_t *status)
{
	uintptr_t addr;
	uint32_t mask;
	int ret = qcr373_reset_get_line(dev, id, &addr, &mask);

	if (ret < 0) {
		return ret;
	}
	K_SPINLOCK(&qcr373_reset_lock) {
		*status = (sys_read32(addr) & mask) != 0U;
	}
	return 0;
}

static int qcr373_reset_line_assert(const struct device *dev, uint32_t id)
{
	return qcr373_reset_set_state(dev, id, true);
}

static int qcr373_reset_line_deassert(const struct device *dev, uint32_t id)
{
	return qcr373_reset_set_state(dev, id, false);
}

static void qcr373_reset_pulse_delay(void)
{
	/* The SDK spaces the writes of the reset pulse by four NOPs. */
	for (uint32_t i = 0; i < 4U; i++) {
		arch_nop();
	}
}

static int qcr373_reset_line_toggle(const struct device *dev, uint32_t id)
{
	uintptr_t addr;
	uint32_t mask;
	int ret;

	if (qcr373_reset_is_ap(id)) {
		qcr373_reset_ap(id);
	}
	ret = qcr373_reset_get_line(dev, id, &addr, &mask);
	if (ret < 0) {
		return ret;
	}
	if (id == QCR373_RESET_NP) {
		ret = -EBUSY;
		K_SPINLOCK(&qcr373_reset_lock) {
			/* Leave an NP already held in reset for an explicit release. */
			if ((sys_read32(addr) & mask) == 0U) {
				ret = qcr373_reset_update(addr, mask, true);
				if (ret == 0) {
					qcr373_reset_pulse_delay();
					ret = qcr373_reset_update(addr, mask, false);
				}
			}
		}
		return ret;
	}
	K_SPINLOCK(&qcr373_reset_lock) {
		sys_clear_bits(addr, mask);
		qcr373_reset_pulse_delay();
		sys_set_bits(addr, mask);
		qcr373_reset_pulse_delay();
		sys_clear_bits(addr, mask);
		(void)sys_read32(addr);
	}
	return 0;
}

static DEVICE_API(reset, qcr373_reset_api) = {
	.status = qcr373_reset_status,
	.line_assert = qcr373_reset_line_assert,
	.line_deassert = qcr373_reset_line_deassert,
	.line_toggle = qcr373_reset_line_toggle,
};

static const struct qcr373_reset_config qcr373_reset_config = {
	.glb = DT_INST_REG_ADDR_BY_NAME(0, glb),
	.wl = DT_INST_REG_ADDR_BY_NAME(0, wl),
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, &qcr373_reset_config, PRE_KERNEL_1,
		      CONFIG_RESET_INIT_PRIORITY, &qcr373_reset_api);
