/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_rng

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/entropy.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
#include <zephyr/drivers/clock_control.h>

BUILD_ASSERT(CONFIG_CLOCK_CONTROL_INIT_PRIORITY <= CONFIG_ENTROPY_INIT_PRIORITY,
	     "The RNG clock must initialize before the entropy driver");
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks) */

LOG_MODULE_REGISTER(entropy_meson_rng, CONFIG_ENTROPY_LOG_LEVEL);

struct meson_rng_config {
	DEVICE_MMIO_ROM;
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
	const struct device *clk_dev;
	clock_control_subsys_t clock_id;
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks) */
};

struct meson_rng_data {
	DEVICE_MMIO_RAM;
};

static int meson_rng_get_entropy(const struct device *dev, uint8_t *buffer, uint16_t length)
{
	if ((buffer == NULL) && (length != 0U)) {
		return -EINVAL;
	}

	/* Each 32-bit data register read returns a word without a status handshake. */
	while (length > 0U) {
		uint32_t word = sys_read32(DEVICE_MMIO_GET(dev));
		size_t count = MIN((size_t)length, sizeof(word));

		(void)memcpy(buffer, &word, count);
		buffer += count;
		length -= (uint16_t)count;
	}

	return 0;
}

static int meson_rng_get_entropy_isr(const struct device *dev, uint8_t *buffer, uint16_t length,
				     uint32_t flags)
{
	ARG_UNUSED(flags);

	int ret = meson_rng_get_entropy(dev, buffer, length);

	return (ret == 0) ? (int)length : ret;
}

static int meson_rng_init(const struct device *dev)
{
#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
	const struct meson_rng_config *config = dev->config;

	if (config->clk_dev != NULL) {
		if (!device_is_ready(config->clk_dev)) {
			LOG_ERR_DEVICE_NOT_READY(config->clk_dev);
			return -ENODEV;
		}

		int ret = clock_control_on(config->clk_dev, config->clock_id);

		if ((ret != 0) && (ret != -EALREADY)) {
			LOG_ERR("Failed to enable RNG clock: %d", ret);
			return ret;
		}
	}
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks) */

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static DEVICE_API(entropy, meson_rng_api) = {
	.get_entropy = meson_rng_get_entropy,
	.get_entropy_isr = meson_rng_get_entropy_isr,
};

#if DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks)
#define MESON_RNG_CLOCK_INIT(n)                                                                    \
	.clk_dev = DEVICE_DT_GET_OR_NULL(DT_INST_CLOCKS_CTLR(n)),                                  \
	.clock_id = UINT_TO_POINTER(DT_INST_PHA_BY_IDX_OR(n, clocks, 0, id, 0)),
#define MESON_RNG_CLK_ASSERT(n)                                                                    \
	BUILD_ASSERT(DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR(n)) != 0,                         \
		     "RNG requires an enabled clock");                                             \
	BUILD_ASSERT(DT_PHA_NUM_CELLS_BY_IDX(DT_DRV_INST(n), clocks, 0) ==                         \
			     DT_INST_PHA_HAS_CELL(n, clocks, id),                                  \
		     "RNG clock requires an id or no cells");
#define MESON_RNG_CHECK_CLOCK(n) IF_ENABLED(DT_INST_CLOCKS_HAS_IDX(n, 0), (MESON_RNG_CLK_ASSERT(n)))
#else
#define MESON_RNG_CLOCK_INIT(n)
#define MESON_RNG_CHECK_CLOCK(n)
#endif /* DT_ANY_INST_HAS_PROP_STATUS_OKAY(clocks) */

#define MESON_RNG_DEFINE(n)                                                                        \
	BUILD_ASSERT(((uint64_t)DT_INST_REG_ADDR(n) % 4ULL == 0ULL) &&                             \
			     ((size_t)DT_INST_REG_SIZE(n) >= sizeof(uint32_t)),                    \
		     "The RNG requires an aligned 32-bit data register");                          \
	BUILD_ASSERT(DT_INST_PROP_LEN_OR(n, clocks, 0) == DT_INST_CLOCKS_HAS_IDX(n, 0),            \
		     "RNG requires a valid clock specifier");                                      \
	BUILD_ASSERT(DT_INST_PROP_LEN_OR(n, clock_names, 0) <= DT_INST_PROP_LEN_OR(n, clocks, 0),  \
		     "RNG clock names require a clock");                                           \
	MESON_RNG_CHECK_CLOCK(n)                                                                   \
	static const struct meson_rng_config meson_rng_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)), MESON_RNG_CLOCK_INIT(n)};                    \
	static struct meson_rng_data meson_rng_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, meson_rng_init, NULL, &meson_rng_data_##n, &meson_rng_config_##n, \
			      PRE_KERNEL_1, CONFIG_ENTROPY_INIT_PRIORITY, &meson_rng_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_RNG_DEFINE)
