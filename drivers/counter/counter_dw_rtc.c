/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT snps_dw_apb_rtc

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>

LOG_MODULE_REGISTER(counter_dw_rtc, CONFIG_COUNTER_LOG_LEVEL);

/* LPRTC register offsets. Not the DesignWare APB timer map. */
#define LPRTC_CCVR 0x00
#define LPRTC_CMR  0x04
#define LPRTC_CLR  0x08
#define LPRTC_CCR  0x0c
#define LPRTC_STAT  0x10
#define LPRTC_RSTAT 0x14
#define LPRTC_EOI   0x18
#define LPRTC_CPSR  0x20
#define LPRTC_CPCVR 0x24

#define LPRTC_CCR_IEN      0
#define LPRTC_CCR_MASK     1
#define LPRTC_CCR_EN       2
#define LPRTC_CCR_WEN      3
#define LPRTC_CCR_PSCLR_EN 4

#define LPRTC_STAT_INT 0

struct counter_dw_rtc_config {
	struct counter_config_info info;
	DEVICE_MMIO_NAMED_ROM(regs);
	const struct device *clk_dev;
	clock_control_subsys_t clkid;
	uint32_t load_value;
	uint32_t prescaler;
	bool wrap_enable;
	void (*irq_config)(void);
};

struct counter_dw_rtc_data {
	DEVICE_MMIO_NAMED_RAM(regs);
	struct k_spinlock lock;
	uint32_t freq;
	uint32_t ccr;
	counter_alarm_callback_t alarm_cb;
	void *user_data;
};

#define DEV_CFG(_dev) ((const struct counter_dw_rtc_config *)(_dev)->config)
#define DEV_DATA(_dev) ((struct counter_dw_rtc_data *)(_dev)->data)

static void counter_dw_rtc_write_ccr(const struct device *dev)
{
	const struct counter_dw_rtc_data *data = dev->data;
	uintptr_t base = DEVICE_MMIO_NAMED_GET(dev, regs);

	sys_write32(data->ccr, base + LPRTC_CCR);
}

static int counter_dw_rtc_start(const struct device *dev)
{
	struct counter_dw_rtc_data *data = dev->data;
	k_spinlock_key_t key;
	bool started = false;

	key = k_spin_lock(&data->lock);

	/* A counter that is already running keeps its VBAT count. */
	if ((data->ccr & BIT(LPRTC_CCR_EN)) == 0U) {
		data->ccr |= BIT(LPRTC_CCR_EN);
		counter_dw_rtc_write_ccr(dev);
		started = true;
	}

	k_spin_unlock(&data->lock, key);

	if (started) {
		LOG_DBG("counter started");
	} else {
		LOG_DBG("counter already running");
	}

	return 0;
}

static int counter_dw_rtc_stop(const struct device *dev)
{
	struct counter_dw_rtc_data *data = dev->data;
	k_spinlock_key_t key;
	bool stopped = false;

	key = k_spin_lock(&data->lock);

	if ((data->ccr & BIT(LPRTC_CCR_EN)) != 0U) {
		data->ccr &= ~BIT(LPRTC_CCR_EN);
		counter_dw_rtc_write_ccr(dev);
		stopped = true;
	}

	k_spin_unlock(&data->lock, key);

	if (stopped) {
		LOG_DBG("counter stopped");
	}

	return 0;
}

static int counter_dw_rtc_get_value(const struct device *dev, uint32_t *ticks)
{
	uintptr_t base = DEVICE_MMIO_NAMED_GET(dev, regs);

	*ticks = sys_read32(base + LPRTC_CCVR);

	return 0;
}

static uint32_t counter_dw_rtc_get_top_value(const struct device *dev)
{
	const struct counter_dw_rtc_config *cfg = dev->config;

	if (cfg->wrap_enable && (cfg->load_value != 0U)) {
		return cfg->load_value;
	}

	return UINT32_MAX;
}

static int counter_dw_rtc_set_top_value(const struct device *dev,
					const struct counter_top_cfg *cfg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(cfg);

	return -ENOTSUP;
}

static uint32_t counter_dw_rtc_get_pending_int(const struct device *dev)
{
	uintptr_t base = DEVICE_MMIO_NAMED_GET(dev, regs);

	if ((sys_read32(base + LPRTC_STAT) & BIT(LPRTC_STAT_INT)) != 0U) {
		return 1U;
	}

	return 0U;
}

static uint32_t counter_dw_rtc_get_freq(const struct device *dev)
{
	struct counter_dw_rtc_data *data = dev->data;

	return data->freq;
}

static int counter_dw_rtc_set_alarm(const struct device *dev, uint8_t chan_id,
				    const struct counter_alarm_cfg *alarm_cfg)
{
	struct counter_dw_rtc_data *data = dev->data;
	uintptr_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	k_spinlock_key_t key;
	uint32_t ticks;

	if (chan_id != 0U) {
		return -ENOTSUP;
	}

	if ((alarm_cfg == NULL) || (alarm_cfg->callback == NULL)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	if (data->alarm_cb != NULL) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	if ((alarm_cfg->flags & COUNTER_ALARM_CFG_ABSOLUTE) != 0U) {
		ticks = alarm_cfg->ticks;
	} else {
		ticks = sys_read32(base + LPRTC_CCVR) + alarm_cfg->ticks;
	}

	/* Drop a stale match before arming the new one. */
	sys_read32(base + LPRTC_EOI);
	sys_write32(ticks, base + LPRTC_CMR);

	data->alarm_cb = alarm_cfg->callback;
	data->user_data = alarm_cfg->user_data;
	data->ccr |= BIT(LPRTC_CCR_IEN);
	data->ccr &= ~BIT(LPRTC_CCR_MASK);
	counter_dw_rtc_write_ccr(dev);

	k_spin_unlock(&data->lock, key);

	LOG_DBG("alarm set to %u", ticks);

	return 0;
}

static int counter_dw_rtc_cancel_alarm(const struct device *dev, uint8_t chan_id)
{
	struct counter_dw_rtc_data *data = dev->data;
	k_spinlock_key_t key;

	if (chan_id != 0U) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);

	data->ccr &= ~BIT(LPRTC_CCR_IEN);
	counter_dw_rtc_write_ccr(dev);
	data->alarm_cb = NULL;
	data->user_data = NULL;

	k_spin_unlock(&data->lock, key);

	LOG_DBG("alarm cancelled");

	return 0;
}

static void counter_dw_rtc_isr(const struct device *dev)
{
	struct counter_dw_rtc_data *data = dev->data;
	uintptr_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	counter_alarm_callback_t alarm_cb;
	void *user_data;
	uint32_t ticks;
	k_spinlock_key_t key;

	key = k_spin_lock(&data->lock);

	sys_read32(base + LPRTC_EOI);
	data->ccr &= ~BIT(LPRTC_CCR_IEN);
	counter_dw_rtc_write_ccr(dev);

	alarm_cb = data->alarm_cb;
	user_data = data->user_data;
	data->alarm_cb = NULL;
	ticks = sys_read32(base + LPRTC_CCVR);

	k_spin_unlock(&data->lock, key);

	if (alarm_cb != NULL) {
		alarm_cb(dev, 0, ticks, user_data);
	}
}

/* Update prescaler, load and wrap only. Never write the count. */
static void counter_dw_rtc_match_dt(const struct device *dev)
{
	const struct counter_dw_rtc_config *cfg = dev->config;
	struct counter_dw_rtc_data *data = dev->data;
	uintptr_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	uint32_t ccr = sys_read32(base + LPRTC_CCR);
	uint32_t clr = sys_read32(base + LPRTC_CLR);
	bool was_enabled = (ccr & BIT(LPRTC_CCR_EN)) != 0U;
	bool rewrite = false;

	if (cfg->prescaler != 0U) {
		if ((sys_read32(base + LPRTC_CPSR) != cfg->prescaler) ||
		    ((ccr & BIT(LPRTC_CCR_PSCLR_EN)) == 0U)) {
			rewrite = true;
		}
	} else if ((ccr & BIT(LPRTC_CCR_PSCLR_EN)) != 0U) {
		rewrite = true;
	}

	if (clr != cfg->load_value) {
		rewrite = true;
	}

	if (cfg->wrap_enable) {
		if ((ccr & BIT(LPRTC_CCR_WEN)) == 0U) {
			rewrite = true;
		}
	} else if ((ccr & BIT(LPRTC_CCR_WEN)) != 0U) {
		rewrite = true;
	}

	if (!rewrite) {
		data->ccr = ccr;
		LOG_DBG("counter already matches devicetree");
		return;
	}

	if (was_enabled) {
		ccr &= ~BIT(LPRTC_CCR_EN);
		sys_write32(ccr, base + LPRTC_CCR);
	}

	if (clr != cfg->load_value) {
		sys_write32(cfg->load_value, base + LPRTC_CLR);
	}

	if (cfg->prescaler != 0U) {
		sys_write32(cfg->prescaler, base + LPRTC_CPSR);
		ccr |= BIT(LPRTC_CCR_PSCLR_EN);
	} else {
		ccr &= ~BIT(LPRTC_CCR_PSCLR_EN);
	}

	if (cfg->wrap_enable) {
		ccr |= BIT(LPRTC_CCR_WEN);
	} else {
		ccr &= ~BIT(LPRTC_CCR_WEN);
	}

	if (was_enabled) {
		ccr |= BIT(LPRTC_CCR_EN);
	}

	sys_write32(ccr, base + LPRTC_CCR);
	data->ccr = ccr;
	LOG_DBG("counter programmed from devicetree");
}

static int counter_dw_rtc_init(const struct device *dev)
{
	const struct counter_dw_rtc_config *cfg = dev->config;
	struct counter_dw_rtc_data *data = dev->data;
	int ret;

	DEVICE_MMIO_NAMED_MAP(dev, regs, K_MEM_CACHE_NONE);

	if (!device_is_ready(cfg->clk_dev)) {
		LOG_DBG("clock controller not ready");
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clk_dev, cfg->clkid);
	if ((ret != 0) && (ret != -ENOSYS) && (ret != -EALREADY)) {
		LOG_DBG("failed to enable counter clock (%d)", ret);
		return ret;
	}

	ret = clock_control_get_rate(cfg->clk_dev, cfg->clkid, &data->freq);
	if (ret != 0) {
		LOG_DBG("failed to read counter clock rate (%d)", ret);
		return ret;
	}

	if (cfg->prescaler != 0U) {
		if ((cfg->prescaler > UINT16_MAX) || (data->freq < cfg->prescaler)) {
			return -EINVAL;
		}

		data->freq /= cfg->prescaler;
	}

	if (data->freq == 0U) {
		return -EINVAL;
	}

	data->alarm_cb = NULL;
	counter_dw_rtc_match_dt(dev);
	cfg->irq_config();

	return 0;
}

static DEVICE_API(counter, counter_dw_rtc_api) = {
	.start = counter_dw_rtc_start,
	.stop = counter_dw_rtc_stop,
	.get_value = counter_dw_rtc_get_value,
	.set_alarm = counter_dw_rtc_set_alarm,
	.cancel_alarm = counter_dw_rtc_cancel_alarm,
	.set_top_value = counter_dw_rtc_set_top_value,
	.get_top_value = counter_dw_rtc_get_top_value,
	.get_pending_int = counter_dw_rtc_get_pending_int,
	.get_freq = counter_dw_rtc_get_freq,
};

#define COUNTER_DW_RTC_INIT(inst)							\
	static void counter_dw_rtc_irq_config_##inst(void);				\
											\
	static struct counter_dw_rtc_data counter_dw_rtc_data_##inst;			\
											\
	static const struct counter_dw_rtc_config counter_dw_rtc_config_##inst = {	\
		DEVICE_MMIO_NAMED_ROM_INIT(regs, DT_DRV_INST(inst)),			\
		.info = {								\
			.max_top_value = UINT32_MAX,					\
			.flags = COUNTER_CONFIG_INFO_COUNT_UP,				\
			.channels = 1,							\
		},									\
		.clk_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),			\
		.clkid = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(inst, clkid),	\
		.load_value = DT_INST_PROP_OR(inst, load_value, 0),			\
		.prescaler = DT_INST_PROP_OR(inst, prescaler, 0),			\
		.wrap_enable = DT_INST_NODE_HAS_PROP(inst, wrap_enable),		\
		.irq_config = counter_dw_rtc_irq_config_##inst,				\
	};										\
											\
	DEVICE_DT_INST_DEFINE(inst, counter_dw_rtc_init, NULL,				\
			      &counter_dw_rtc_data_##inst,				\
			      &counter_dw_rtc_config_##inst, POST_KERNEL,		\
			      CONFIG_COUNTER_INIT_PRIORITY, &counter_dw_rtc_api);	\
											\
	static void counter_dw_rtc_irq_config_##inst(void)				\
	{										\
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority),		\
			    counter_dw_rtc_isr, DEVICE_DT_INST_GET(inst), 0);		\
		irq_enable(DT_INST_IRQN(inst));						\
	}

DT_INST_FOREACH_STATUS_OKAY(COUNTER_DW_RTC_INIT)
