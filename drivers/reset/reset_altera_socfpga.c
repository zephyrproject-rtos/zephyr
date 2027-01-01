/*
 * Copyright (c) 2022-2023, Intel Corporation.
 * Copyright (c) 2026 Altera Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT intel_socfpga_reset

#include <zephyr/device.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>

/** regwidth 4 for 32 bit register */
#define RESET_REG_WIDTH 4
#define RESET_ALTERA_SOCFPGA_BUSY_WAIT_US 10U

struct reset_socfpga_config {
	DEVICE_MMIO_ROM;
	/* check peripheral active low / active high */
	bool active_low;
};

struct reset_socfpga_data {
	DEVICE_MMIO_RAM;
};

static int32_t reset_socfpga_status(const struct device *dev, uint32_t id, uint8_t *status)
{
	const struct reset_socfpga_config *config =
		(const struct reset_socfpga_config *)dev->config;
	uintptr_t base_address = DEVICE_MMIO_GET(dev);
	uint32_t value;
	uint16_t offset;
	uint8_t regbit;

	regbit = (id & ((RESET_REG_WIDTH << (RESET_REG_WIDTH - 1)) - 1));
	offset = (id >> (RESET_REG_WIDTH + 1)) << (RESET_REG_WIDTH >> 1);
	value = sys_read32(base_address + offset);
	*status = !(value & BIT(regbit)) ^ config->active_low;
	return 0;
}

static void reset_socfpga_update(const struct device *dev, uint32_t id, bool assert_reset)
{
	const struct reset_socfpga_config *config =
		(const struct reset_socfpga_config *)dev->config;
	uintptr_t base_address = DEVICE_MMIO_GET(dev);
	uint16_t offset;
	uint8_t regbit;

	regbit = (id & ((RESET_REG_WIDTH << (RESET_REG_WIDTH - 1)) - 1));
	offset = (id >> (RESET_REG_WIDTH + 1)) << (RESET_REG_WIDTH >> 1);

	if (assert_reset ^ !config->active_low) {
		if (sys_test_bit(base_address + offset, regbit) == 0) {
			sys_set_bit(base_address + offset, regbit);
			k_busy_wait(RESET_ALTERA_SOCFPGA_BUSY_WAIT_US);
		}
	} else {
		if (sys_test_bit(base_address + offset, regbit) != 0) {
			sys_clear_bit(base_address + offset, regbit);
			k_busy_wait(RESET_ALTERA_SOCFPGA_BUSY_WAIT_US);
		}
	}
}

static int32_t reset_socfpga_line_assert(const struct device *dev, uint32_t id)
{
	reset_socfpga_update(dev, id, true);

	return 0;
}

static int32_t reset_socfpga_line_deassert(const struct device *dev, uint32_t id)
{
	reset_socfpga_update(dev, id, false);

	return 0;
}

static int32_t reset_socfpga_line_toggle(const struct device *dev, uint32_t id)
{
	(void)reset_socfpga_line_assert(dev, id);
	/* TODO: Add required delay once tested on Emulator/Hardware platform. */
	(void)reset_socfpga_line_deassert(dev, id);

	return 0;
}

static int32_t reset_socfpga_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static DEVICE_API(reset, reset_socfpga_driver_api) = {
	.status = reset_socfpga_status,
	.line_assert = reset_socfpga_line_assert,
	.line_deassert = reset_socfpga_line_deassert,
	.line_toggle = reset_socfpga_line_toggle,
};

#define SOCFPGA_RESET_INIT(_inst)                                                                  \
	static struct reset_socfpga_data reset_socfpga_data_##_inst; \
	static const struct reset_socfpga_config reset_socfpga_config_##_inst = {                  \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(_inst)),                                          \
		.active_low = DT_INST_PROP(_inst, active_low),                                     \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(_inst, reset_socfpga_init, NULL, &reset_socfpga_data_##_inst,        \
			      &reset_socfpga_config_##_inst, PRE_KERNEL_1,                         \
			      CONFIG_RESET_INIT_PRIORITY, &reset_socfpga_driver_api);

DT_INST_FOREACH_STATUS_OKAY(SOCFPGA_RESET_INIT);

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT altr_socfpga_reset

DT_INST_FOREACH_STATUS_OKAY(SOCFPGA_RESET_INIT);
