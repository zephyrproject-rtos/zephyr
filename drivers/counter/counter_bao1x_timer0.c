/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_timer0

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* The value that the count takes while the timer is disabled */
#define TIMER0_LOAD         0x00
/* The value that the count takes after zero */
#define TIMER0_RELOAD       0x04
#define TIMER0_EN           0x08
/* A write latches the count into TIMER0_VALUE */
#define TIMER0_UPDATE_VALUE 0x0c
#define TIMER0_VALUE        0x10
#define TIMER0_EV_PENDING   0x18
#define TIMER0_EV_ENABLE    0x1c

/* The event of the count reaching zero */
#define TIMER0_EV_ZERO BIT(0)

struct bao1x_timer0_config {
	struct counter_config_info info;
	DEVICE_MMIO_NAMED_ROM(regs);
	void (*irq_config)(void);
};

struct bao1x_timer0_data {
	DEVICE_MMIO_NAMED_RAM(regs);
	struct k_spinlock lock;
	counter_top_callback_t top_callback;
	void *top_user_data;
};

#define DEV_CFG(dev)  ((const struct bao1x_timer0_config *)(dev)->config)
#define DEV_DATA(dev) ((struct bao1x_timer0_data *)(dev)->data)

static int bao1x_timer0_start(const struct device *dev)
{
	sys_write32(1, DEVICE_MMIO_NAMED_GET(dev, regs) + TIMER0_EN);

	return 0;
}

static int bao1x_timer0_stop(const struct device *dev)
{
	/* The count does not hold: it goes back to the top value */
	sys_write32(0, DEVICE_MMIO_NAMED_GET(dev, regs) + TIMER0_EN);

	return 0;
}

static int bao1x_timer0_get_value(const struct device *dev, uint32_t *ticks)
{
	struct bao1x_timer0_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(1, base + TIMER0_UPDATE_VALUE);
	*ticks = sys_read32(base + TIMER0_VALUE);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_timer0_set_top_value(const struct device *dev, const struct counter_top_cfg *cfg)
{
	struct bao1x_timer0_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	k_spinlock_key_t key;

	if (cfg->ticks == 0U) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	sys_write32(0, base + TIMER0_EV_ENABLE);
	data->top_callback = cfg->callback;
	data->top_user_data = cfg->user_data;

	/*
	 * The count takes the reload value when it next reaches zero, so a count
	 * that is not reset finishes the period that it is in.
	 */
	sys_write32(cfg->ticks, base + TIMER0_LOAD);
	sys_write32(cfg->ticks, base + TIMER0_RELOAD);

	if (((cfg->flags & COUNTER_TOP_CFG_DONT_RESET) == 0U) &&
	    (sys_read32(base + TIMER0_EN) != 0U)) {
		/* A disabled timer loads its count */
		sys_write32(0, base + TIMER0_EN);
		sys_write32(1, base + TIMER0_EN);
	}

	if (cfg->callback != NULL) {
		sys_write32(TIMER0_EV_ZERO, base + TIMER0_EV_PENDING);
		sys_write32(TIMER0_EV_ZERO, base + TIMER0_EV_ENABLE);
	}

	k_spin_unlock(&data->lock, key);

	return 0;
}

static uint32_t bao1x_timer0_get_pending_int(const struct device *dev)
{
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	uint32_t pending =
		sys_read32(base + TIMER0_EV_PENDING) & sys_read32(base + TIMER0_EV_ENABLE);

	return ((pending & TIMER0_EV_ZERO) != 0U) ? 1U : 0U;
}

static uint32_t bao1x_timer0_get_top_value(const struct device *dev)
{
	return sys_read32(DEVICE_MMIO_NAMED_GET(dev, regs) + TIMER0_RELOAD);
}

static void bao1x_timer0_isr(const struct device *dev)
{
	struct bao1x_timer0_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	counter_top_callback_t callback;
	void *user_data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	sys_write32(TIMER0_EV_ZERO, base + TIMER0_EV_PENDING);
	callback = data->top_callback;
	user_data = data->top_user_data;
	k_spin_unlock(&data->lock, key);

	if (callback != NULL) {
		callback(dev, user_data);
	}
}

static int bao1x_timer0_init(const struct device *dev)
{
	const struct bao1x_timer0_config *cfg = dev->config;
	mm_reg_t base;

	DEVICE_MMIO_NAMED_MAP(dev, regs, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_NAMED_GET(dev, regs);

	sys_write32(0, base + TIMER0_EN);
	sys_write32(0, base + TIMER0_EV_ENABLE);
	sys_write32(cfg->info.max_top_value, base + TIMER0_LOAD);
	sys_write32(cfg->info.max_top_value, base + TIMER0_RELOAD);
	sys_write32(TIMER0_EV_ZERO, base + TIMER0_EV_PENDING);

	cfg->irq_config();

	return 0;
}

static DEVICE_API(counter, bao1x_timer0_api) = {
	.start = bao1x_timer0_start,
	.stop = bao1x_timer0_stop,
	.get_value = bao1x_timer0_get_value,
	.set_top_value = bao1x_timer0_set_top_value,
	.get_pending_int = bao1x_timer0_get_pending_int,
	.get_top_value = bao1x_timer0_get_top_value,
};

#define BAO1X_TIMER0_INIT(n)                                                                       \
	static void bao1x_timer0_irq_config_##n(void)                                              \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, bao1x_timer0_isr, DEVICE_DT_INST_GET(n), 0);       \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static struct bao1x_timer0_data bao1x_timer0_data_##n;                                     \
                                                                                                   \
	static const struct bao1x_timer0_config bao1x_timer0_config_##n = {                        \
		.info =                                                                            \
			{                                                                          \
				.max_top_value = UINT32_MAX,                                       \
				.freq = DT_INST_PROP(n, clock_frequency),                          \
				.flags = 0,                                                        \
				.channels = 0,                                                     \
			},                                                                         \
		DEVICE_MMIO_NAMED_ROM_INIT(regs, DT_DRV_INST(n)),                                  \
		.irq_config = bao1x_timer0_irq_config_##n,                                         \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, bao1x_timer0_init, NULL, &bao1x_timer0_data_##n,                  \
			      &bao1x_timer0_config_##n, POST_KERNEL, CONFIG_COUNTER_INIT_PRIORITY, \
			      &bao1x_timer0_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_TIMER0_INIT)
