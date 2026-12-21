/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_rtc

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* The count of seconds */
#define RTC_DR   0x00
/* The count at which the interrupt is raised */
#define RTC_MR   0x04
/* A write sets the count */
#define RTC_LR   0x08
#define RTC_CR   0x0c
#define RTC_IMSC 0x10
#define RTC_MIS  0x18
#define RTC_ICR  0x1c

#define RTC_CR_START BIT(0)
/* The one interrupt, of the count matching RTC_MR, in RTC_IMSC, RTC_MIS and RTC_ICR */
#define RTC_INT      BIT(0)

/*
 * Registers of the system controller of the always-on domain: the number of
 * cycles of the 32 kHz clock, less one, in half a period of the clock that
 * the RTC counts, and the interrupts of the domain that reach the CPU
 */
#define AO_CLK1HZFD     0x04
#define AO_CLK1HZFD_MAX 0x3fffU
#define AO_INTEN        0x08
#define AO_INTEN_RTC    BIT(1)

struct bao1x_rtc_config {
	struct counter_config_info info;
	DEVICE_MMIO_NAMED_ROM(regs);
	const struct device *ao_sysctrl;
	void (*irq_config)(void);
	/* Whether the devicetree has the rate of the 32 kHz clock, and the divider for it */
	bool set_clk1hzfd;
	uint32_t clk1hzfd;
};

struct bao1x_rtc_data {
	DEVICE_MMIO_NAMED_RAM(regs);
	struct k_spinlock lock;
	counter_alarm_callback_t alarm_callback;
	void *alarm_user_data;
	uint32_t alarm_ticks;
};

#define DEV_CFG(dev)  ((const struct bao1x_rtc_config *)(dev)->config)
#define DEV_DATA(dev) ((struct bao1x_rtc_data *)(dev)->data)

static int bao1x_rtc_start(const struct device *dev)
{
	struct bao1x_rtc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/* Starting a running RTC again would clear its count */
	if ((sys_read32(base + RTC_CR) & RTC_CR_START) == 0U) {
		sys_write32(RTC_CR_START, base + RTC_CR);
	}

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_rtc_stop(const struct device *dev)
{
	sys_write32(0, DEVICE_MMIO_NAMED_GET(dev, regs) + RTC_CR);

	return 0;
}

static int bao1x_rtc_get_value(const struct device *dev, uint32_t *ticks)
{
	*ticks = sys_read32(DEVICE_MMIO_NAMED_GET(dev, regs) + RTC_DR);

	return 0;
}

static int bao1x_rtc_set_value(const struct device *dev, uint32_t ticks)
{
	sys_write32(ticks, DEVICE_MMIO_NAMED_GET(dev, regs) + RTC_LR);

	return 0;
}

static int bao1x_rtc_set_alarm(const struct device *dev, uint8_t chan_id,
			       const struct counter_alarm_cfg *alarm_cfg)
{
	struct bao1x_rtc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	uint32_t ticks = alarm_cfg->ticks;
	k_spinlock_key_t key;

	ARG_UNUSED(chan_id);

	if (alarm_cfg->callback == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	if (data->alarm_callback != NULL) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	if ((alarm_cfg->flags & COUNTER_ALARM_CFG_ABSOLUTE) == 0U) {
		/* The interrupt is the match of a second that is yet to begin */
		ticks = sys_read32(base + RTC_DR) + MAX(ticks, 1U);
	}

	data->alarm_callback = alarm_cfg->callback;
	data->alarm_user_data = alarm_cfg->user_data;
	data->alarm_ticks = ticks;

	sys_write32(ticks, base + RTC_MR);
	sys_write32(RTC_INT, base + RTC_ICR);
	sys_write32(RTC_INT, base + RTC_IMSC);

	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_rtc_cancel_alarm(const struct device *dev, uint8_t chan_id)
{
	struct bao1x_rtc_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	ARG_UNUSED(chan_id);

	sys_write32(0, DEVICE_MMIO_NAMED_GET(dev, regs) + RTC_IMSC);
	data->alarm_callback = NULL;
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_rtc_set_top_value(const struct device *dev, const struct counter_top_cfg *cfg)
{
	/* The match register is the alarm, so the count always wraps at 32 bits */
	if ((cfg->ticks != UINT32_MAX) || (cfg->callback != NULL)) {
		return -ENOTSUP;
	}

	if ((cfg->flags & COUNTER_TOP_CFG_DONT_RESET) == 0U) {
		return bao1x_rtc_set_value(dev, 0);
	}

	return 0;
}

static uint32_t bao1x_rtc_get_pending_int(const struct device *dev)
{
	return sys_read32(DEVICE_MMIO_NAMED_GET(dev, regs) + RTC_MIS) & RTC_INT;
}

static uint32_t bao1x_rtc_get_top_value(const struct device *dev)
{
	ARG_UNUSED(dev);

	return UINT32_MAX;
}

static void bao1x_rtc_isr(const struct device *dev)
{
	struct bao1x_rtc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	counter_alarm_callback_t callback;
	void *user_data;
	uint32_t ticks;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/* The devices of the always-on domain share the interrupt */
	if ((sys_read32(base + RTC_MIS) & RTC_INT) == 0U) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	sys_write32(0, base + RTC_IMSC);
	sys_write32(RTC_INT, base + RTC_ICR);

	callback = data->alarm_callback;
	user_data = data->alarm_user_data;
	ticks = data->alarm_ticks;
	data->alarm_callback = NULL;
	k_spin_unlock(&data->lock, key);

	if (callback != NULL) {
		callback(dev, 0, ticks, user_data);
	}
}

static int bao1x_rtc_init(const struct device *dev)
{
	const struct bao1x_rtc_config *cfg = dev->config;
	mm_reg_t base;
	int ret;

	if (!device_is_ready(cfg->ao_sysctrl)) {
		return -ENODEV;
	}

	DEVICE_MMIO_NAMED_MAP(dev, regs, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_NAMED_GET(dev, regs);

	sys_write32(0, base + RTC_IMSC);
	sys_write32(RTC_INT, base + RTC_ICR);

	if (cfg->set_clk1hzfd) {
		ret = syscon_write_reg(cfg->ao_sysctrl, AO_CLK1HZFD, cfg->clk1hzfd);
		if (ret < 0) {
			return ret;
		}
	}

	ret = syscon_update_bits(cfg->ao_sysctrl, AO_INTEN, AO_INTEN_RTC, AO_INTEN_RTC);
	if (ret < 0) {
		return ret;
	}

	cfg->irq_config();

	return 0;
}

static DEVICE_API(counter, bao1x_rtc_api) = {
	.start = bao1x_rtc_start,
	.stop = bao1x_rtc_stop,
	.get_value = bao1x_rtc_get_value,
	.set_value = bao1x_rtc_set_value,
	.set_alarm = bao1x_rtc_set_alarm,
	.cancel_alarm = bao1x_rtc_cancel_alarm,
	.set_top_value = bao1x_rtc_set_top_value,
	.get_pending_int = bao1x_rtc_get_pending_int,
	.get_top_value = bao1x_rtc_get_top_value,
};

/* The divider for the rate of the 32 kHz clock, or the one after reset without a rate */
#define BAO1X_RTC_CLK1HZFD(n)                                                                      \
	((DT_INST_PROP_OR(n, clock_frequency, 2 * (AO_CLK1HZFD_MAX + 1)) / 2) - 1)

#define BAO1X_RTC_INIT(n)                                                                          \
	BUILD_ASSERT(BAO1X_RTC_CLK1HZFD(n) <= AO_CLK1HZFD_MAX,                                     \
		     "No divider makes seconds of this clock");                                    \
                                                                                                   \
	static void bao1x_rtc_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, bao1x_rtc_isr, DEVICE_DT_INST_GET(n), 0);          \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static struct bao1x_rtc_data bao1x_rtc_data_##n;                                           \
                                                                                                   \
	static const struct bao1x_rtc_config bao1x_rtc_config_##n = {                              \
		.info =                                                                            \
			{                                                                          \
				.max_top_value = UINT32_MAX,                                       \
				.freq = 1,                                                         \
				.flags = COUNTER_CONFIG_INFO_COUNT_UP,                             \
				.channels = 1,                                                     \
			},                                                                         \
		DEVICE_MMIO_NAMED_ROM_INIT(regs, DT_DRV_INST(n)),                                  \
		.ao_sysctrl = DEVICE_DT_GET(DT_INST_PHANDLE(n, baochip_ao_sysctrl)),               \
		.irq_config = bao1x_rtc_irq_config_##n,                                            \
		.set_clk1hzfd = DT_INST_NODE_HAS_PROP(n, clock_frequency),                         \
		.clk1hzfd = BAO1X_RTC_CLK1HZFD(n),                                                 \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, bao1x_rtc_init, NULL, &bao1x_rtc_data_##n, &bao1x_rtc_config_##n, \
			      POST_KERNEL, CONFIG_COUNTER_INIT_PRIORITY, &bao1x_rtc_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_RTC_INIT)
