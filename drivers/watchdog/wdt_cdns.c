/*
 * Copyright (c) 2026 David Paul-Beier
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Cadence watchdog timer (r1p2), e.g. the Zynq-7000 System Watchdog Timer.
 *
 * The 24-bit down-counter is loaded with {CRV, 12'hfff} and decremented at the
 * input clock divided by the CLKSEL prescaler. On expiry the block can drive
 * a system reset and an interrupt, both at the same zero count, so a callback
 * is only offered without reset. MODE, CONTROL and RESTART writes need a key.
 */

#define DT_DRV_COMPAT cdns_wdt_r1p2

#include <zephyr/device.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(wdt_cdns, CONFIG_WDT_LOG_LEVEL);

#define CDNS_WDT_MODE    0x00U
#define CDNS_WDT_CONTROL 0x04U
#define CDNS_WDT_RESTART 0x08U
#define CDNS_WDT_STATUS  0x0CU

#define CDNS_WDT_MODE_WDEN      BIT(0)
#define CDNS_WDT_MODE_RSTEN     BIT(1)
#define CDNS_WDT_MODE_IRQEN     BIT(2)
/*
 * IRQLN [8:7] and RSTLN [6:4]: keep the reset values. With RSTLN = 0 the
 * reset pulse is too short and no reset happens.
 */
#define CDNS_WDT_MODE_PULSE_LEN 0x1C0U
#define CDNS_WDT_MODE_ZKEY      FIELD_PREP(GENMASK(23, 12), 0xABCU)

#define CDNS_WDT_CONTROL_CLKSEL  GENMASK(1, 0)
#define CDNS_WDT_CONTROL_CRV     GENMASK(13, 2)
#define CDNS_WDT_CONTROL_CKEY    FIELD_PREP(GENMASK(25, 14), 0x248U)
#define CDNS_WDT_CONTROL_CRV_MAX 0xFFFU

#define CDNS_WDT_RESTART_KEY 0x1999U

/* Set when the counter reaches zero, cleared by a restart */
#define CDNS_WDT_STATUS_WDZ BIT(0)

/* One CRV step is 4096 prescaled clock cycles */
#define CDNS_WDT_CRV_UNIT 4096U

static const uint32_t cdns_wdt_prescaler[] = {8U, 64U, 512U, 4096U};

struct wdt_cdns_config {
	DEVICE_MMIO_ROM;
	uint32_t clk_freq;
	void (*irq_config_func)(void);
};

struct wdt_cdns_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	wdt_callback_t callback;
	uint32_t control;
	bool reset_soc;
	bool installed;
	bool enabled;
};

/* Finest prescaler whose CRV range reaches the timeout, rounded up */
static int wdt_cdns_calc_control(const struct device *dev, uint32_t timeout_ms, uint32_t *control)
{
	const struct wdt_cdns_config *config = dev->config;
	uint64_t ticks = (uint64_t)config->clk_freq * timeout_ms;

	for (size_t sel = 0; sel < ARRAY_SIZE(cdns_wdt_prescaler); sel++) {
		uint64_t steps = DIV_ROUND_UP(ticks, (uint64_t)cdns_wdt_prescaler[sel] *
							     CDNS_WDT_CRV_UNIT * MSEC_PER_SEC);

		/* The counter runs for CRV + 1 steps */
		if (steps <= CDNS_WDT_CONTROL_CRV_MAX + 1U) {
			*control = CDNS_WDT_CONTROL_CKEY |
				   FIELD_PREP(CDNS_WDT_CONTROL_CRV, (uint32_t)(steps - 1U)) |
				   FIELD_PREP(CDNS_WDT_CONTROL_CLKSEL, (uint32_t)sel);
			return 0;
		}
	}

	return -EINVAL;
}

static int wdt_cdns_install_timeout(const struct device *dev, const struct wdt_timeout_cfg *cfg)
{
	const struct wdt_cdns_config *config = dev->config;
	struct wdt_cdns_data *data = dev->data;
	uint32_t flags = cfg->flags & WDT_FLAG_RESET_MASK;
	uint32_t control;
	k_spinlock_key_t key;
	int ret;

	if ((flags != WDT_FLAG_RESET_SOC) && (flags != WDT_FLAG_RESET_NONE)) {
		return -ENOTSUP;
	}

	if ((cfg->callback != NULL) &&
	    ((flags != WDT_FLAG_RESET_NONE) || (config->irq_config_func == NULL))) {
		return -ENOTSUP;
	}

	if ((cfg->window.min != 0U) || (cfg->window.max == 0U)) {
		return -EINVAL;
	}

	ret = wdt_cdns_calc_control(dev, cfg->window.max, &control);
	if (ret < 0) {
		LOG_ERR("Timeout %u ms out of range", cfg->window.max);
		return ret;
	}

	key = k_spin_lock(&data->lock);

	if (data->enabled) {
		ret = -EBUSY;
	} else if (data->installed) {
		ret = -ENOMEM;
	} else {
		data->control = control;
		data->reset_soc = (flags == WDT_FLAG_RESET_SOC);
		data->callback = cfg->callback;
		data->installed = true;
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int wdt_cdns_setup(const struct device *dev, uint8_t options)
{
	struct wdt_cdns_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t mode = CDNS_WDT_MODE_ZKEY | CDNS_WDT_MODE_PULSE_LEN | CDNS_WDT_MODE_WDEN;
	k_spinlock_key_t key;
	int ret = 0;

	if (options != 0U) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);

	if (!data->installed) {
		ret = -EINVAL;
	} else if (data->enabled) {
		ret = -EBUSY;
	} else {
		if (data->reset_soc) {
			mode |= CDNS_WDT_MODE_RSTEN;
		}

		if (data->callback != NULL) {
			mode |= CDNS_WDT_MODE_IRQEN;
		}

		sys_write32(data->control, base + CDNS_WDT_CONTROL);
		sys_write32(mode, base + CDNS_WDT_MODE);
		sys_write32(CDNS_WDT_RESTART_KEY, base + CDNS_WDT_RESTART);
		data->enabled = true;
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int wdt_cdns_disable(const struct device *dev)
{
	struct wdt_cdns_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	int ret = 0;

	key = k_spin_lock(&data->lock);

	if (!data->enabled) {
		ret = -EFAULT;
	} else {
		sys_write32(CDNS_WDT_MODE_ZKEY | CDNS_WDT_MODE_PULSE_LEN, base + CDNS_WDT_MODE);
		data->enabled = false;
	}

	/* A timeout installed without setup is dropped as well */
	data->installed = false;
	data->callback = NULL;

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int wdt_cdns_feed(const struct device *dev, int channel_id)
{
	struct wdt_cdns_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	int ret = 0;

	if (channel_id != 0) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	if (!data->enabled) {
		ret = -EINVAL;
	} else {
		sys_write32(CDNS_WDT_RESTART_KEY, base + CDNS_WDT_RESTART);
	}

	k_spin_unlock(&data->lock, key);

	return ret;
}

static void __maybe_unused wdt_cdns_isr(const struct device *dev)
{
	struct wdt_cdns_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	wdt_callback_t callback = NULL;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);

	/*
	 * Only an expiry of the current setup counts: with SMP, the interrupt of
	 * an earlier one can arrive after another CPU disabled the watchdog and
	 * set it up again, whose restart cleared WDZ.
	 */
	if (data->enabled && ((sys_read32(base + CDNS_WDT_STATUS) & CDNS_WDT_STATUS_WDZ) != 0U)) {
		callback = data->callback;
	}

	k_spin_unlock(&data->lock, key);

	/* Called without the lock, so that it can feed the watchdog */
	if (callback != NULL) {
		callback(dev, 0);
	}
}

static DEVICE_API(wdt, wdt_cdns_api) = {
	.setup = wdt_cdns_setup,
	.disable = wdt_cdns_disable,
	.install_timeout = wdt_cdns_install_timeout,
	.feed = wdt_cdns_feed,
};

static int wdt_cdns_init(const struct device *dev)
{
	const struct wdt_cdns_config *config = dev->config;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	if (IS_ENABLED(CONFIG_WDT_DISABLE_AT_BOOT)) {
		sys_write32(CDNS_WDT_MODE_ZKEY | CDNS_WDT_MODE_PULSE_LEN,
			    DEVICE_MMIO_GET(dev) + CDNS_WDT_MODE);
	}

	if (config->irq_config_func != NULL) {
		config->irq_config_func();
	}

	return 0;
}

#define WDT_CDNS_IRQ_CONFIG(n)                                                                     \
	static void wdt_cdns_irq_config_##n(void)                                                  \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), wdt_cdns_isr,               \
			    DEVICE_DT_INST_GET(n),                                                 \
			    COND_CODE_1(DT_INST_IRQ_HAS_CELL(n, flags),                            \
					(DT_INST_IRQ(n, flags)), (0)));                            \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}

#define WDT_CDNS_INIT(n)                                                                           \
	BUILD_ASSERT(DT_INST_PROP(n, clock_frequency) > 0, "clock-frequency must be non-zero");    \
	IF_ENABLED(DT_INST_IRQ_HAS_IDX(n, 0), (WDT_CDNS_IRQ_CONFIG(n)))                            \
	static struct wdt_cdns_data wdt_cdns_data_##n;                                             \
	static const struct wdt_cdns_config wdt_cdns_config_##n = {                                \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.clk_freq = DT_INST_PROP(n, clock_frequency),                                      \
		.irq_config_func = COND_CODE_1(DT_INST_IRQ_HAS_IDX(n, 0),                          \
					       (wdt_cdns_irq_config_##n), (NULL)),                 \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, wdt_cdns_init, NULL, &wdt_cdns_data_##n, &wdt_cdns_config_##n,    \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &wdt_cdns_api);

DT_INST_FOREACH_STATUS_OKAY(WDT_CDNS_INIT)
