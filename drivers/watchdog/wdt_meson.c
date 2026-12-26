/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_gxbb_wdt

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define MESON_WDT_CONTROL 0x00U
#define MESON_WDT_COUNT   0x08U
#define MESON_WDT_FEED    0x0cU

#define MESON_WDT_DIVIDER      ((uint32_t)GENMASK(17, 0))
#define MESON_WDT_ENABLE       ((uint32_t)BIT(18))
#define MESON_WDT_SYSTEM_RESET ((uint32_t)BIT(21))
#define MESON_WDT_CLOCK_ENABLE ((uint32_t)BIT(24))
#define MESON_WDT_TICK_ENABLE  ((uint32_t)BIT(25))
#define MESON_WDT_TIMEOUT_MAX  ((uint32_t)UINT16_MAX)

struct meson_wdt_config {
	DEVICE_MMIO_ROM;
	uint32_t divider;
};

struct meson_wdt_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	uint32_t timeout;
};

static int meson_wdt_install_timeout(const struct device *dev, const struct wdt_timeout_cfg *cfg)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct meson_wdt_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret = 0;

	if ((cfg == NULL) || (cfg->window.min != 0U) || (cfg->window.max == 0U) ||
	    (cfg->window.max > MESON_WDT_TIMEOUT_MAX)) {
		return -EINVAL;
	}

	if ((cfg->flags != WDT_FLAG_RESET_SOC) || (cfg->callback != NULL)) {
		return -ENOTSUP;
	}
#ifdef CONFIG_WDT_MULTISTAGE
	if (cfg->next != NULL) {
		return -ENOTSUP;
	}
#endif

	K_SPINLOCK(&data->lock) {
		if ((sys_read32(base + MESON_WDT_CONTROL) & MESON_WDT_ENABLE) != 0U) {
			ret = -EBUSY;
		} else if (data->timeout != 0U) {
			ret = -ENOMEM;
		} else {
			data->timeout = cfg->window.max;
		}
	}

	return ret;
}

static int meson_wdt_setup(const struct device *dev, uint8_t options)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct meson_wdt_config *config = dev->config;
	struct meson_wdt_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret = 0;

	if (options != 0U) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&data->lock) {
		if ((sys_read32(base + MESON_WDT_CONTROL) & MESON_WDT_ENABLE) != 0U) {
			ret = -EBUSY;
		} else if (data->timeout == 0U) {
			ret = -EINVAL;
		} else {
			uint32_t ctrl = config->divider | MESON_WDT_SYSTEM_RESET |
					MESON_WDT_CLOCK_ENABLE | MESON_WDT_TICK_ENABLE;

			/* Establish the millisecond tick before starting the counter. */
			sys_write32(ctrl, base + MESON_WDT_CONTROL);
			sys_write32(data->timeout, base + MESON_WDT_COUNT);
			sys_write32(0U, base + MESON_WDT_FEED);
			sys_write32(ctrl | MESON_WDT_ENABLE, base + MESON_WDT_CONTROL);
			(void)sys_read32(base + MESON_WDT_CONTROL);
		}
	}

	return ret;
}

static int meson_wdt_disable(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct meson_wdt_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret = 0;

	K_SPINLOCK(&data->lock) {
		if ((sys_read32(base + MESON_WDT_CONTROL) & MESON_WDT_ENABLE) == 0U) {
			ret = -EFAULT;
		} else {
			/* Stop the timer and gate its clocks. */
			sys_write32(0U, base + MESON_WDT_CONTROL);
			(void)sys_read32(base + MESON_WDT_CONTROL);
			data->timeout = 0U;
		}
	}

	return ret;
}

static int meson_wdt_feed(const struct device *dev, int channel_id)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	struct meson_wdt_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret = 0;

	if (channel_id != 0) {
		return -EINVAL;
	}

	K_SPINLOCK(&data->lock) {
		if ((data->timeout == 0U) ||
		    ((sys_read32(base + MESON_WDT_CONTROL) & MESON_WDT_ENABLE) == 0U)) {
			ret = -EINVAL;
		} else {
			sys_write32(0U, base + MESON_WDT_FEED);
			(void)sys_read32(base + MESON_WDT_CONTROL);
		}
	}

	return ret;
}

static int meson_wdt_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	/* Preserve any firmware-started watchdog unless explicitly disabled. */
	if (IS_ENABLED(CONFIG_WDT_DISABLE_AT_BOOT)) {
		mm_reg_t base = DEVICE_MMIO_GET(dev);

		sys_write32(0U, base + MESON_WDT_CONTROL);
		(void)sys_read32(base + MESON_WDT_CONTROL);
	}

	return 0;
}

static DEVICE_API(wdt, meson_wdt_api) = {
	.install_timeout = meson_wdt_install_timeout,
	.setup = meson_wdt_setup,
	.disable = meson_wdt_disable,
	.feed = meson_wdt_feed,
};

#define MESON_WDT_CLOCK_HZ(n) DT_PROP_OR(DT_INST_CLOCKS_CTLR(n), clock_frequency, 0)

#define MESON_WDT_DEFINE(n)                                                                        \
	BUILD_ASSERT((size_t)DT_INST_REG_SIZE(n) >= (size_t)0x10U,                                 \
		     "Meson watchdog register window too small");                                  \
	BUILD_ASSERT((DT_NODE_HAS_COMPAT(DT_INST_CLOCKS_CTLR(n), fixed_clock) != 0) &&             \
			     (DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR(n)) != 0),               \
		     "Meson watchdog requires a fixed oscillator clock");                          \
	BUILD_ASSERT(((uint32_t)MESON_WDT_CLOCK_HZ(n) >= 1000U) &&                                 \
			     ((uint32_t)MESON_WDT_CLOCK_HZ(n) <= MESON_WDT_DIVIDER * 1000U) &&     \
			     (((uint32_t)MESON_WDT_CLOCK_HZ(n) % 1000U) == 0U),                    \
		     "Meson watchdog oscillator must support a 1 kHz tick");                       \
	static const struct meson_wdt_config meson_wdt_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.divider = (uint32_t)MESON_WDT_CLOCK_HZ(n) / 1000U,                                \
	};                                                                                         \
	static struct meson_wdt_data meson_wdt_data_##n;                                           \
	DEVICE_DT_INST_DEFINE(n, meson_wdt_init, NULL, &meson_wdt_data_##n, &meson_wdt_config_##n, \
			      PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &meson_wdt_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_WDT_DEFINE)
