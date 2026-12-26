/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_wdt

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* The value that the count starts down from. A write restarts the count. */
#define WDT_LOAD   0x000
#define WDT_CTRL   0x008
/* A write clears the interrupt and restarts the count */
#define WDT_INTCLR 0x00c
#define WDT_MIS    0x014
/* All other registers take writes only after a write of the key to this one */
#define WDT_LOCK   0xc00

/* Count, and raise the interrupt when the count reaches zero */
#define WDT_CTRL_INTEN BIT(0)
/* Reset the chip when the count reaches zero while the interrupt is raised */
#define WDT_CTRL_RESEN BIT(1)

#define WDT_MIS_INT BIT(0)

#define WDT_LOCK_KEY 0x1acce551U

struct bao1x_wdt_config {
	DEVICE_MMIO_ROM;
	void (*irq_config)(void);
	uint32_t clock_frequency;
	uint32_t irq;
};

struct bao1x_wdt_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
	wdt_callback_t callback;
	uint32_t load;
	bool installed;
	bool enabled;
	bool reset;
};

static void bao1x_wdt_write(const struct device *dev, uint32_t reg, uint32_t val)
{
	mm_reg_t base = DEVICE_MMIO_GET(dev);

	sys_write32(WDT_LOCK_KEY, base + WDT_LOCK);
	sys_write32(val, base + reg);
	sys_write32(0, base + WDT_LOCK);
}

static int bao1x_wdt_setup(const struct device *dev, uint8_t options)
{
	const struct bao1x_wdt_config *cfg = dev->config;
	struct bao1x_wdt_data *data = dev->data;
	k_spinlock_key_t key;

	if (options != 0U) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);

	if (data->enabled) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	if (!data->installed) {
		k_spin_unlock(&data->lock, key);
		return -EINVAL;
	}

	bao1x_wdt_write(dev, WDT_INTCLR, 1);
	bao1x_wdt_write(dev, WDT_LOAD, data->load);
	bao1x_wdt_write(dev, WDT_CTRL, WDT_CTRL_INTEN | (data->reset ? WDT_CTRL_RESEN : 0U));
	data->enabled = true;
	irq_enable(cfg->irq);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_wdt_disable(const struct device *dev)
{
	const struct bao1x_wdt_config *cfg = dev->config;
	struct bao1x_wdt_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	if (!data->enabled) {
		k_spin_unlock(&data->lock, key);
		return -EFAULT;
	}

	irq_disable(cfg->irq);
	bao1x_wdt_write(dev, WDT_CTRL, 0);
	bao1x_wdt_write(dev, WDT_INTCLR, 1);
	data->enabled = false;
	data->installed = false;

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_wdt_install_timeout(const struct device *dev, const struct wdt_timeout_cfg *cfg)
{
	const struct bao1x_wdt_config *config = dev->config;
	struct bao1x_wdt_data *data = dev->data;
	uint8_t reset = cfg->flags & WDT_FLAG_RESET_MASK;
	k_spinlock_key_t key;
	uint64_t load;

	if ((cfg->window.min != 0U) || (cfg->window.max == 0U)) {
		return -EINVAL;
	}

	if ((reset != WDT_FLAG_RESET_NONE) && (reset != WDT_FLAG_RESET_SOC)) {
		return -ENOTSUP;
	}

	load = ((uint64_t)cfg->window.max * config->clock_frequency) / MSEC_PER_SEC;
	if ((load == 0U) || (load > UINT32_MAX)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	if (data->enabled) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	if (data->installed) {
		k_spin_unlock(&data->lock, key);
		return -ENOMEM;
	}

	data->load = (uint32_t)load;
	data->callback = cfg->callback;
	data->reset = (reset == WDT_FLAG_RESET_SOC);
	data->installed = true;

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_wdt_feed(const struct device *dev, int channel_id)
{
	struct bao1x_wdt_data *data = dev->data;
	k_spinlock_key_t key;

	if (channel_id != 0) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	if (!data->enabled) {
		k_spin_unlock(&data->lock, key);
		return -EINVAL;
	}

	bao1x_wdt_write(dev, WDT_INTCLR, 1);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static void bao1x_wdt_isr(const struct device *dev)
{
	const struct bao1x_wdt_config *cfg = dev->config;
	struct bao1x_wdt_data *data = dev->data;

	if ((sys_read32(DEVICE_MMIO_GET(dev) + WDT_MIS) & WDT_MIS_INT) == 0U) {
		return;
	}

	if (data->callback != NULL) {
		data->callback(dev, 0);
	}

	if (data->reset) {
		/*
		 * The watchdog resets the chip when its count reaches zero again with
		 * the interrupt still raised, a whole timeout from now. Count from one
		 * to reset at once, and take no more of the raised interrupt.
		 */
		irq_disable(cfg->irq);
		bao1x_wdt_write(dev, WDT_LOAD, 1);
	} else {
		bao1x_wdt_write(dev, WDT_INTCLR, 1);
	}
}

static int bao1x_wdt_init(const struct device *dev)
{
	const struct bao1x_wdt_config *cfg = dev->config;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	cfg->irq_config();

	return 0;
}

static DEVICE_API(wdt, bao1x_wdt_api) = {
	.setup = bao1x_wdt_setup,
	.disable = bao1x_wdt_disable,
	.install_timeout = bao1x_wdt_install_timeout,
	.feed = bao1x_wdt_feed,
};

#define BAO1X_WDT_INIT(n)                                                                          \
	static void bao1x_wdt_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, bao1x_wdt_isr, DEVICE_DT_INST_GET(n), 0);          \
	}                                                                                          \
                                                                                                   \
	static struct bao1x_wdt_data bao1x_wdt_data_##n;                                           \
                                                                                                   \
	static const struct bao1x_wdt_config bao1x_wdt_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.irq_config = bao1x_wdt_irq_config_##n,                                            \
		.clock_frequency = DT_INST_PROP(n, clock_frequency),                               \
		.irq = DT_INST_IRQN(n),                                                            \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, bao1x_wdt_init, NULL, &bao1x_wdt_data_##n, &bao1x_wdt_config_##n, \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &bao1x_wdt_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_WDT_INIT)
