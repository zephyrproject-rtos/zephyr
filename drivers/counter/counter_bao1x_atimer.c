/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_atimer_counter

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* The registers of the unit, one of each for either counter */
#define ATIMER_CFG(i) (0x00 + (4U * (i)))
#define ATIMER_CNT(i) (0x08 + (4U * (i)))
#define ATIMER_CMP(i) (0x10 + (4U * (i)))

#define ATIMER_CFG_EN    BIT(0)
/* Clears the count and the prescaler, then clears itself */
#define ATIMER_CFG_RST   BIT(1)
/* Raise the interrupt while the count equals the compare value */
#define ATIMER_CFG_IRQEN BIT(2)
#define ATIMER_CFG_PEN   BIT(6)
/* Count the edges of the reference clock in place of the cycles of the bus clock */
#define ATIMER_CFG_CCFG  BIT(7)
#define ATIMER_CFG_PVAL  GENMASK(15, 8)

/*
 * The register of the always-on domain that lets its interrupts through to the
 * CPU, and the bit of the timer unit of that domain
 */
#define AO_INTEN       0x08
#define AO_INTEN_TIMER BIT(2)

struct bao1x_atimer_config {
	struct counter_config_info info;
	DEVICE_MMIO_NAMED_ROM(regs);
	const struct device *ao_sysctrl;
	void (*irq_config)(void);
	uint32_t cfg;
	/* Ticks between a read of the count and a write that sets a compare value after it */
	uint32_t margin;
	uint8_t index;
};

struct bao1x_atimer_data {
	DEVICE_MMIO_NAMED_RAM(regs);
	struct k_spinlock lock;
	counter_alarm_callback_t alarm_callback;
	void *alarm_user_data;
	uint32_t alarm_ticks;
	uint32_t guard_period;
};

#define DEV_CFG(dev)  ((const struct bao1x_atimer_config *)(dev)->config)
#define DEV_DATA(dev) ((struct bao1x_atimer_data *)(dev)->data)

static void bao1x_atimer_update_cfg(const struct device *dev, uint32_t clear, uint32_t set)
{
	const struct bao1x_atimer_config *cfg = dev->config;
	mm_reg_t reg = DEVICE_MMIO_NAMED_GET(dev, regs) + ATIMER_CFG(cfg->index);

	sys_write32((sys_read32(reg) & ~clear) | set, reg);
}

static int bao1x_atimer_start(const struct device *dev)
{
	struct bao1x_atimer_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	bao1x_atimer_update_cfg(dev, 0, ATIMER_CFG_EN);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_atimer_stop(const struct device *dev)
{
	struct bao1x_atimer_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	bao1x_atimer_update_cfg(dev, ATIMER_CFG_EN, 0);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_atimer_get_value(const struct device *dev, uint32_t *ticks)
{
	const struct bao1x_atimer_config *cfg = dev->config;

	*ticks = sys_read32(DEVICE_MMIO_NAMED_GET(dev, regs) + ATIMER_CNT(cfg->index));

	return 0;
}

static int bao1x_atimer_reset(const struct device *dev)
{
	struct bao1x_atimer_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	bao1x_atimer_update_cfg(dev, 0, ATIMER_CFG_RST);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_atimer_set_alarm(const struct device *dev, uint8_t chan_id,
				  const struct counter_alarm_cfg *alarm_cfg)
{
	const struct bao1x_atimer_config *cfg = dev->config;
	struct bao1x_atimer_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_NAMED_GET(dev, regs);
	bool absolute = (alarm_cfg->flags & COUNTER_ALARM_CFG_ABSOLUTE) != 0U;
	uint32_t ticks = alarm_cfg->ticks;
	k_spinlock_key_t key;
	uint32_t now;
	int ret = 0;

	ARG_UNUSED(chan_id);

	if (alarm_cfg->callback == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);

	if (data->alarm_callback != NULL) {
		k_spin_unlock(&data->lock, key);
		return -EBUSY;
	}

	now = sys_read32(base + ATIMER_CNT(cfg->index));

	if (absolute) {
		if ((ticks - 1U - now) > (UINT32_MAX - data->guard_period)) {
			/* The count is at the alarm or passed it less than the guard period ago */
			ret = -ETIME;
			if ((alarm_cfg->flags & COUNTER_ALARM_CFG_EXPIRE_WHEN_LATE) == 0U) {
				k_spin_unlock(&data->lock, key);
				return ret;
			}
			ticks = now + cfg->margin;
		}
	} else {
		ticks += now;
	}

	/*
	 * The interrupt is the match itself, which lasts one tick and leaves no
	 * flag behind, so the compare value has to be ahead of the count once the
	 * interrupt is enabled.
	 */
	if ((ticks - now) < cfg->margin) {
		ticks = now + cfg->margin;
	}

	data->alarm_callback = alarm_cfg->callback;
	data->alarm_user_data = alarm_cfg->user_data;
	data->alarm_ticks = ticks;

	sys_write32(ticks, base + ATIMER_CMP(cfg->index));
	bao1x_atimer_update_cfg(dev, 0, ATIMER_CFG_IRQEN);

	k_spin_unlock(&data->lock, key);

	return ret;
}

static int bao1x_atimer_cancel_alarm(const struct device *dev, uint8_t chan_id)
{
	struct bao1x_atimer_data *data = dev->data;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	ARG_UNUSED(chan_id);

	bao1x_atimer_update_cfg(dev, ATIMER_CFG_IRQEN, 0);
	data->alarm_callback = NULL;
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_atimer_set_top_value(const struct device *dev, const struct counter_top_cfg *cfg)
{
	/* The compare register is the alarm, so the count always wraps at 32 bits */
	if ((cfg->ticks != UINT32_MAX) || (cfg->callback != NULL)) {
		return -ENOTSUP;
	}

	if ((cfg->flags & COUNTER_TOP_CFG_DONT_RESET) == 0U) {
		return bao1x_atimer_reset(dev);
	}

	return 0;
}

static uint32_t bao1x_atimer_get_pending_int(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* The unit has no interrupt flag */
	return 0;
}

static uint32_t bao1x_atimer_get_top_value(const struct device *dev)
{
	ARG_UNUSED(dev);

	return UINT32_MAX;
}

static uint32_t bao1x_atimer_get_guard_period(const struct device *dev, uint32_t flags)
{
	struct bao1x_atimer_data *data = dev->data;

	ARG_UNUSED(flags);

	return data->guard_period;
}

static int bao1x_atimer_set_guard_period(const struct device *dev, uint32_t guard, uint32_t flags)
{
	struct bao1x_atimer_data *data = dev->data;

	ARG_UNUSED(flags);

	data->guard_period = guard;

	return 0;
}

static void bao1x_atimer_isr(const struct device *dev)
{
	const struct bao1x_atimer_config *cfg = dev->config;
	struct bao1x_atimer_data *data = dev->data;
	counter_alarm_callback_t callback;
	void *user_data;
	uint32_t ticks;
	uint32_t now;
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	callback = data->alarm_callback;
	user_data = data->alarm_user_data;
	ticks = data->alarm_ticks;

	/*
	 * The counters of the always-on domain share their interrupt with each other
	 * and with the other devices of that domain, so see whether this alarm is due.
	 */
	now = sys_read32(DEVICE_MMIO_NAMED_GET(dev, regs) + ATIMER_CNT(cfg->index));
	if ((callback == NULL) || ((now - ticks) > (UINT32_MAX / 2U))) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	bao1x_atimer_update_cfg(dev, ATIMER_CFG_IRQEN, 0);
	data->alarm_callback = NULL;
	k_spin_unlock(&data->lock, key);

	callback(dev, 0, ticks, user_data);
}

static int bao1x_atimer_init(const struct device *dev)
{
	const struct bao1x_atimer_config *cfg = dev->config;
	mm_reg_t base;

	DEVICE_MMIO_NAMED_MAP(dev, regs, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_NAMED_GET(dev, regs);

	sys_write32(cfg->cfg | ATIMER_CFG_RST, base + ATIMER_CFG(cfg->index));
	sys_write32(UINT32_MAX, base + ATIMER_CMP(cfg->index));

	if (cfg->ao_sysctrl != NULL) {
		int ret;

		if (!device_is_ready(cfg->ao_sysctrl)) {
			return -ENODEV;
		}

		ret = syscon_update_bits(cfg->ao_sysctrl, AO_INTEN, AO_INTEN_TIMER, AO_INTEN_TIMER);
		if (ret < 0) {
			return ret;
		}
	}

	cfg->irq_config();

	return 0;
}

static DEVICE_API(counter, bao1x_atimer_api) = {
	.start = bao1x_atimer_start,
	.stop = bao1x_atimer_stop,
	.get_value = bao1x_atimer_get_value,
	.reset = bao1x_atimer_reset,
	.set_alarm = bao1x_atimer_set_alarm,
	.cancel_alarm = bao1x_atimer_cancel_alarm,
	.set_top_value = bao1x_atimer_set_top_value,
	.get_pending_int = bao1x_atimer_get_pending_int,
	.get_top_value = bao1x_atimer_get_top_value,
	.get_guard_period = bao1x_atimer_get_guard_period,
	.set_guard_period = bao1x_atimer_set_guard_period,
};

#define BAO1X_ATIMER_UNIT(n) DT_INST_PARENT(n)

/* The rate of the clock that the counter counts, before its prescaler */
#define BAO1X_ATIMER_CLOCK(n)                                                                      \
	COND_CODE_1(DT_INST_PROP(n, baochip_reference_clock),                                      \
		    (DT_PROP_OR(BAO1X_ATIMER_UNIT(n), reference_clock_frequency, 0)),              \
		    (DT_PROP_OR(BAO1X_ATIMER_UNIT(n), clock_frequency, 0)))

#define BAO1X_ATIMER_FREQ(n) (BAO1X_ATIMER_CLOCK(n) / DT_INST_PROP(n, prescaler))

#define BAO1X_ATIMER_INIT(n)                                                                       \
	BUILD_ASSERT(DT_INST_REG_ADDR(n) < 2, "A timer unit has two counters");                    \
	BUILD_ASSERT(BAO1X_ATIMER_CLOCK(n) > 0, "The unit lacks the rate of the counted clock");   \
	BUILD_ASSERT((DT_INST_PROP(n, prescaler) >= 1) && (DT_INST_PROP(n, prescaler) <= 256),     \
		     "The prescaler divides by 1 to 256");                                         \
                                                                                                   \
	static void bao1x_atimer_irq_config_##n(void)                                              \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), 0, bao1x_atimer_isr, DEVICE_DT_INST_GET(n), 0);       \
		irq_enable(DT_INST_IRQN(n));                                                       \
	}                                                                                          \
                                                                                                   \
	static struct bao1x_atimer_data bao1x_atimer_data_##n;                                     \
                                                                                                   \
	static const struct bao1x_atimer_config bao1x_atimer_config_##n = {                        \
		.info =                                                                            \
			{                                                                          \
				.max_top_value = UINT32_MAX,                                       \
				.freq = BAO1X_ATIMER_FREQ(n),                                      \
				.flags = COUNTER_CONFIG_INFO_COUNT_UP,                             \
				.channels = 1,                                                     \
			},                                                                         \
		DEVICE_MMIO_NAMED_ROM_INIT(regs, BAO1X_ATIMER_UNIT(n)),                            \
		.ao_sysctrl = DEVICE_DT_GET_OR_NULL(                                               \
			DT_PHANDLE(BAO1X_ATIMER_UNIT(n), baochip_ao_sysctrl)),                     \
		.irq_config = bao1x_atimer_irq_config_##n,                                         \
		.cfg = FIELD_PREP(ATIMER_CFG_PVAL, DT_INST_PROP(n, prescaler) - 1) |               \
		       ((DT_INST_PROP(n, prescaler) > 1) ? ATIMER_CFG_PEN : 0U) |                  \
		       (DT_INST_PROP(n, baochip_reference_clock) ? ATIMER_CFG_CCFG : 0U),          \
		.margin = 2U + (BAO1X_ATIMER_FREQ(n) / 500000U),                                   \
		.index = DT_INST_REG_ADDR(n),                                                      \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, bao1x_atimer_init, NULL, &bao1x_atimer_data_##n,                  \
			      &bao1x_atimer_config_##n, POST_KERNEL, CONFIG_COUNTER_INIT_PRIORITY, \
			      &bao1x_atimer_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_ATIMER_INIT)
