/*
 * Copyright (c) 2026 Process Mission
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_timer

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(counter_meson, CONFIG_COUNTER_LOG_LEVEL);

#define TIMER_ENABLE(n)   (1U << (16U + (n)))
#define TIMER_PERIODIC(n) (1U << (12U + (n)))
#define TIMER_TIMEBASE(n) (3U << (2U * (n)))
#define TIMER_COUNT(n)    (4U + (4U * (n)))

struct meson_bank_config {
	DEVICE_MMIO_ROM;
};

struct meson_timer_bank {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

struct meson_timer_config {
	struct counter_config_info info;
	const struct device *bank;
	void (*connect)(void);
	unsigned int irq;
	uint32_t index;
};

struct meson_timer_data {
	struct counter_top_cfg top;
	uint64_t first_expiry;
	bool reload_pending;
	bool running;
};

/* The four down-counters in each bank share a control register. */
static void meson_timer_program(const struct device *dev, bool run)
{
	const struct meson_timer_config *cfg = dev->config;
	struct meson_timer_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(cfg->bank);
	uint32_t control = sys_read32(base) & ~TIMER_ENABLE(cfg->index);

	irq_disable(cfg->irq);
	sys_write32(control, base);
	(void)sys_read32(base);
	k_irq_clear_pending(cfg->irq);
	data->running = run;
	if (run) {
		data->reload_pending = false;
		/* Timebase zero selects one microsecond per tick. */
		control &= ~TIMER_TIMEBASE(cfg->index);
		control |= TIMER_PERIODIC(cfg->index) | TIMER_ENABLE(cfg->index);
		sys_write32(data->top.ticks, base + TIMER_COUNT(cfg->index));
		data->first_expiry = k_cycle_get_64() + k_us_to_cyc_floor64(data->top.ticks);
		sys_write32(control, base);
		if (data->top.callback != NULL) {
			irq_enable(cfg->irq);
		}
	}
}

static int meson_timer_start(const struct device *dev)
{
	const struct meson_timer_config *cfg = dev->config;
	struct meson_timer_bank *bank = cfg->bank->data;
	struct meson_timer_data *data = dev->data;

	K_SPINLOCK(&bank->lock) {
		if (!data->running) {
			meson_timer_program(dev, true);
		}
	}

	return 0;
}

static int meson_timer_stop(const struct device *dev)
{
	const struct meson_timer_config *cfg = dev->config;
	struct meson_timer_bank *bank = cfg->bank->data;

	K_SPINLOCK(&bank->lock) {
		meson_timer_program(dev, false);
	}

	return 0;
}

static int meson_timer_read(const struct device *dev, uint32_t *ticks)
{
	const struct meson_timer_config *cfg = dev->config;
	struct meson_timer_bank *bank = cfg->bank->data;
	const struct meson_timer_data *data = dev->data;

	K_SPINLOCK(&bank->lock) {
		/* A stopped timer loads its new top on the next start. */
		if (data->reload_pending) {
			*ticks = data->top.ticks;
		} else {
			mm_reg_t base = DEVICE_MMIO_GET(cfg->bank);

			*ticks = sys_read32(base + TIMER_COUNT(cfg->index)) >> 16U;
		}
	}

	return 0;
}

/* The userspace verifier requires both operations even for zero channels. */
static int meson_timer_set_alarm(const struct device *dev, uint8_t chan_id,
				 const struct counter_alarm_cfg *alarm_cfg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(chan_id);
	ARG_UNUSED(alarm_cfg);

	return -ENOTSUP;
}

static int meson_timer_cancel_alarm(const struct device *dev, uint8_t chan_id)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(chan_id);

	return -ENOTSUP;
}

static int meson_timer_set_top(const struct device *dev, const struct counter_top_cfg *top)
{
	const struct meson_timer_config *cfg = dev->config;
	struct meson_timer_bank *bank = cfg->bank->data;
	struct meson_timer_data *data = dev->data;

	if ((top == NULL) || (top->ticks == 0U) || (top->ticks > UINT16_MAX)) {
		return -EINVAL;
	}

	/* A write to the reload register also restarts the countdown. */
	if ((top->flags & COUNTER_TOP_CFG_DONT_RESET) != 0U) {
		return -ENOTSUP;
	}

	K_SPINLOCK(&bank->lock) {
		data->top = *top;
		if (data->running) {
			meson_timer_program(dev, true);
		} else {
			data->reload_pending = true;
		}
	}

	return 0;
}

static uint32_t meson_timer_get_top(const struct device *dev)
{
	const struct meson_timer_config *cfg = dev->config;
	struct meson_timer_bank *bank = cfg->bank->data;
	const struct meson_timer_data *data = dev->data;
	uint32_t ticks;

	K_SPINLOCK(&bank->lock) {
		ticks = data->top.ticks;
	}

	return ticks;
}

static uint32_t meson_timer_pending(const struct device *dev)
{
	const struct meson_timer_config *cfg = dev->config;

	return k_irq_is_pending(cfg->irq) ? 1U : 0U;
}

static void meson_timer_isr(const void *arg)
{
	const struct device *dev = arg;
	const struct meson_timer_config *cfg = dev->config;
	struct meson_timer_bank *bank = cfg->bank->data;
	const struct meson_timer_data *data = dev->data;
	struct counter_top_cfg top = {0};

	/* A nested ISR or another CPU may restart the timer after IRQ acknowledgment. */
	uint64_t arrival = k_cycle_get_64();

	K_SPINLOCK(&bank->lock) {
		if (arrival < data->first_expiry) {
			K_SPINLOCK_BREAK;
		}
		if (data->running) {
			top = data->top;
		}
	}

	if (top.callback != NULL) {
		top.callback(dev, top.user_data);
	}
}

static int meson_timer_init(const struct device *dev)
{
	const struct meson_timer_config *cfg = dev->config;

	if (!device_is_ready(cfg->bank)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->bank);
		return -ENODEV;
	}

	irq_disable(cfg->irq);
	cfg->connect();
	return meson_timer_stop(dev);
}

static DEVICE_API(counter, meson_timer_api) = {
	.start = meson_timer_start,
	.stop = meson_timer_stop,
	.get_value = meson_timer_read,
	.set_alarm = meson_timer_set_alarm,
	.cancel_alarm = meson_timer_cancel_alarm,
	.set_top_value = meson_timer_set_top,
	.get_top_value = meson_timer_get_top,
	.get_pending_int = meson_timer_pending,
};

static int meson_bank_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	return 0;
}

#define MESON_BANK_DEFINE(n)                                                                       \
	BUILD_ASSERT(DT_INST_REG_SIZE(n) >= 0x14U, "Timer bank requires five registers");          \
	static struct meson_timer_bank bank_##n;                                                   \
	static const struct meson_bank_config bank_config_##n = {                                  \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, meson_bank_init, NULL, &bank_##n, &bank_config_##n, POST_KERNEL,  \
			      CONFIG_COUNTER_INIT_PRIORITY, NULL);

#define MESON_BANK_DEFINE_IF_USED(n)                                                               \
	COND_CODE_0(DT_INST_CHILD_NUM_STATUS_OKAY(n), (), (MESON_BANK_DEFINE(n)))

DT_INST_FOREACH_STATUS_OKAY(MESON_BANK_DEFINE_IF_USED)

#undef DT_DRV_COMPAT
#define DT_DRV_COMPAT amlogic_meson_g12a_counter

#define MESON_TIMER_DEFINE(n)                                                                      \
	BUILD_ASSERT(DT_NODE_HAS_COMPAT(DT_INST_PARENT(n), amlogic_meson_g12a_timer) != 0,         \
		     "Expected a Meson timer bank");                                               \
	static void meson_timer_connect_##n(void)                                                  \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), meson_timer_isr,            \
			    DEVICE_DT_INST_GET(n), DT_INST_IRQ(n, flags));                         \
	}                                                                                          \
	static struct meson_timer_data timer_data_##n = {.top.ticks = UINT16_MAX};                 \
	static const struct meson_timer_config timer_config_##n = {                                \
		.info = {.freq = 1000000U, .max_top_value = UINT16_MAX},                           \
		.bank = DEVICE_DT_GET(DT_INST_PARENT(n)),                                          \
		.connect = meson_timer_connect_##n,                                                \
		.irq = (unsigned int)DT_INST_IRQN(n),                                              \
		.index = (uint32_t)DT_INST_REG_ADDR(n),                                            \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, meson_timer_init, NULL, &timer_data_##n, &timer_config_##n,       \
			      POST_KERNEL, CONFIG_COUNTER_INIT_PRIORITY, &meson_timer_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_TIMER_DEFINE)
