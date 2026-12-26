/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT microchip_ac_g2_comparator

#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/mchp_clock_control.h>
#include <zephyr/drivers/comparator.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(comparator_mchp_ac_g2, CONFIG_COMPARATOR_LOG_LEVEL);

#define AC_NODE DT_INST_PARENT(0)

#define AC_MCHP_G2_COMPARATORS 2U

#define AC_MCHP_G2_DAC_LEVELS 128

/* Sync and start-up take microseconds: this only bounds a stopped GCLK_AC. */
#define AC_MCHP_G2_SYNC_TIMEOUT_US 10000U

/* DS60001916A 37.7.12: SUT = (20us / ((2^PRESCALER) x t(GCLK_AC))) */
#define AC_MCHP_G2_STARTUP_US 20U

struct comparator_mchp_ac_g2_config {
	ac_registers_t *regs;
	const struct pinctrl_dev_config *pcfg;
	const struct device *clock_dev;
	clock_control_subsys_t mclk_sys;
	clock_control_subsys_t gclk_sys;
	uint8_t channel;
	uint32_t compctrl;
};

struct comparator_mchp_ac_g2_data {
	comparator_callback_t callback;
	void *user_data;
	enum comparator_trigger trigger;
	bool pending;
	bool dispatch;
	bool busy;
	bool disarm;
};

static uint32_t ac_mchp_g2_sut;

/* DACCTRL is enable-protected: write it once, before CTRLA.ENABLE. */
#define AC_MCHP_G2_DACCTRL_FIELD(n)                                                               \
	| ((DT_INST_REG_ADDR(n) == 0U) ? AC_DACCTRL_VALUE0(DT_INST_PROP(n, dac_value))             \
				       : AC_DACCTRL_VALUE1(DT_INST_PROP(n, dac_value)))

static bool ac_mchp_g2_wait_sync(ac_registers_t *regs, uint32_t mask, const char *what)
{
	if (WAIT_FOR((regs->AC_SYNCBUSY & mask) == 0U, AC_MCHP_G2_SYNC_TIMEOUT_US,
		     k_busy_wait(1))) {
		return true;
	}

	LOG_ERR("timeout waiting for %s: SYNCBUSY reads 0x%08x, mask 0x%08x", what,
		regs->AC_SYNCBUSY, mask);
	return false;
}

/* COMPCTRL is write-protected while its ENABLE is set. */
static int comparator_mchp_ac_g2_apply(const struct device *dev, uint32_t compctrl)
{
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	ac_registers_t *regs = cfg->regs;
	uint32_t busy = BIT(AC_SYNCBUSY_COMPCTRL_Pos + cfg->channel);
	uint32_t value = (compctrl | AC_COMPCTRL_SUT(ac_mchp_g2_sut)) & ~AC_COMPCTRL_ENABLE_Msk;

	if (!ac_mchp_g2_wait_sync(regs, busy, "COMPCTRL idle")) {
		return -ETIMEDOUT;
	}

	regs->CHANNEL[0].AC_COMPCTRL[cfg->channel] &= ~AC_COMPCTRL_ENABLE_Msk;
	if (!ac_mchp_g2_wait_sync(regs, busy, "COMPCTRL disable")) {
		return -ETIMEDOUT;
	}

	regs->CHANNEL[0].AC_COMPCTRL[cfg->channel] = value;
	if (!ac_mchp_g2_wait_sync(regs, busy, "COMPCTRL write")) {
		return -ETIMEDOUT;
	}

	regs->CHANNEL[0].AC_COMPCTRL[cfg->channel] = value | AC_COMPCTRL_ENABLE_Msk;
	if (!ac_mchp_g2_wait_sync(regs, busy, "COMPCTRL enable")) {
		return -ETIMEDOUT;
	}

	if (!WAIT_FOR((regs->AC_STATUSB & BIT(AC_STATUSB_READY_Pos + cfg->channel)) != 0U,
		      AC_MCHP_G2_SYNC_TIMEOUT_US, k_busy_wait(1))) {
		LOG_ERR("comparator %u never became ready: STATUSB reads 0x%08x", cfg->channel,
			regs->AC_STATUSB);
		return -ETIMEDOUT;
	}

	return 0;
}

static int comparator_mchp_ac_g2_read_output(const struct device *dev)
{
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	const struct comparator_mchp_ac_g2_data *data = dev->data;
	ac_registers_t *regs = cfg->regs;

	if (data->busy) {
		return -EBUSY;
	}

	if ((regs->CHANNEL[0].AC_COMPCTRL[cfg->channel] & AC_COMPCTRL_ENABLE_Msk) == 0U) {
		return -EIO;
	}

	if ((regs->AC_STATUSB & BIT(AC_STATUSB_READY_Pos + cfg->channel)) == 0U) {
		return -EAGAIN;
	}

	return ((regs->AC_STATUSA & BIT(AC_STATUSA_STATE_Pos + cfg->channel)) != 0U) ? 1 : 0;
}

static int comparator_mchp_ac_g2_get_output(const struct device *dev)
{
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	ac_registers_t *regs = cfg->regs;
	unsigned int key;
	int ret;

	key = irq_lock();
	ret = comparator_mchp_ac_g2_read_output(dev);
	irq_unlock(key);

	if (ret != -EAGAIN) {
		return ret;
	}

	if (k_is_in_isr()) {
		return -EBUSY;
	}

	if (!WAIT_FOR((regs->AC_STATUSB & BIT(AC_STATUSB_READY_Pos + cfg->channel)) != 0U,
		      AC_MCHP_G2_SYNC_TIMEOUT_US, k_busy_wait(1))) {
		return -ETIMEDOUT;
	}

	key = irq_lock();
	ret = comparator_mchp_ac_g2_read_output(dev);
	irq_unlock(key);

	return (ret == -EAGAIN) ? -ETIMEDOUT : ret;
}

static int comparator_mchp_ac_g2_intsel(enum comparator_trigger trigger, uint32_t *intsel)
{
	switch (trigger) {
	case COMPARATOR_TRIGGER_NONE:
		*intsel = AC_COMPCTRL_INTSEL_TOGGLE_Val;
		break;
	case COMPARATOR_TRIGGER_RISING_EDGE:
		*intsel = AC_COMPCTRL_INTSEL_RISING_Val;
		break;
	case COMPARATOR_TRIGGER_FALLING_EDGE:
		*intsel = AC_COMPCTRL_INTSEL_FALLING_Val;
		break;
	case COMPARATOR_TRIGGER_BOTH_EDGES:
		*intsel = AC_COMPCTRL_INTSEL_TOGGLE_Val;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static void comparator_mchp_ac_g2_disarm(const struct device *dev)
{
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	struct comparator_mchp_ac_g2_data *data = dev->data;

	cfg->regs->AC_INTENCLR = BIT(cfg->channel);
	data->trigger = COMPARATOR_TRIGGER_NONE;
	data->pending = false;
	data->dispatch = false;
}

static void comparator_mchp_ac_g2_take_flag(const struct device *dev)
{
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	struct comparator_mchp_ac_g2_data *data = dev->data;
	ac_registers_t *regs = cfg->regs;
	uint32_t mask = BIT(cfg->channel);

	if ((data->callback == NULL) && (data->trigger != COMPARATOR_TRIGGER_NONE) &&
	    !data->busy) {
		if ((regs->AC_INTFLAG & mask) != 0U) {
			regs->AC_INTFLAG = mask;
			data->pending = true;
		}
	}
}

static int comparator_mchp_ac_g2_set_trigger(const struct device *dev,
					     enum comparator_trigger trigger)
{
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	struct comparator_mchp_ac_g2_data *data = dev->data;
	ac_registers_t *regs = cfg->regs;
	uint32_t intsel;
	uint32_t saved;
	unsigned int key;
	bool restored;
	bool armed;
	int ret;

	ret = comparator_mchp_ac_g2_intsel(trigger, &intsel);
	if (ret < 0) {
		return ret;
	}

	key = irq_lock();

	if (trigger == COMPARATOR_TRIGGER_NONE) {
		comparator_mchp_ac_g2_disarm(dev);
		data->disarm = data->busy;
		irq_unlock(key);
		return 0;
	}

	if (data->busy) {
		irq_unlock(key);
		return -EBUSY;
	}

	comparator_mchp_ac_g2_take_flag(dev);
	data->busy = true;
	data->disarm = false;
	regs->AC_INTENCLR = BIT(cfg->channel);
	saved = regs->CHANNEL[0].AC_COMPCTRL[cfg->channel];

	irq_unlock(key);

	ret = comparator_mchp_ac_g2_apply(dev, (cfg->compctrl & ~AC_COMPCTRL_INTSEL_Msk) |
						       AC_COMPCTRL_INTSEL(intsel));
	restored = false;
	if (ret < 0) {
		restored = comparator_mchp_ac_g2_apply(dev, saved) == 0;
	}

	key = irq_lock();

	data->busy = false;
	if (data->disarm) {
		armed = false;
	} else if (ret == 0) {
		data->trigger = trigger;
		data->pending = false;
		data->dispatch = false;
		armed = true;
	} else {
		armed = restored && (data->trigger != COMPARATOR_TRIGGER_NONE);
	}

	if (armed) {
		regs->AC_INTFLAG = BIT(cfg->channel);
		if (data->callback != NULL) {
			regs->AC_INTENSET = BIT(cfg->channel);
		}
	} else {
		comparator_mchp_ac_g2_disarm(dev);
	}

	irq_unlock(key);

	return ret;
}

static int comparator_mchp_ac_g2_set_trigger_callback(const struct device *dev,
						       comparator_callback_t callback,
						       void *user_data)
{
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	struct comparator_mchp_ac_g2_data *data = dev->data;
	ac_registers_t *regs = cfg->regs;
	uint32_t mask = BIT(cfg->channel);
	unsigned int key = irq_lock();

	regs->AC_INTENCLR = mask;
	comparator_mchp_ac_g2_take_flag(dev);
	data->callback = callback;
	data->user_data = user_data;

	if (callback == NULL) {
		if (data->dispatch) {
			data->dispatch = false;
			data->pending = true;
		}
		irq_unlock(key);
		return 0;
	}

	if (data->pending) {
		data->pending = false;
		irq_unlock(key);
		callback(dev, user_data);
		key = irq_lock();
		if ((data->callback != callback) || (data->user_data != user_data)) {
			irq_unlock(key);
			return 0;
		}
	}

	if ((data->trigger != COMPARATOR_TRIGGER_NONE) && !data->busy) {
		regs->AC_INTENSET = mask;
	}

	irq_unlock(key);
	return 0;
}

static int comparator_mchp_ac_g2_trigger_is_pending(const struct device *dev)
{
	struct comparator_mchp_ac_g2_data *data = dev->data;
	unsigned int key = irq_lock();
	bool pending;

	comparator_mchp_ac_g2_take_flag(dev);
	pending = data->pending;
	data->pending = false;

	irq_unlock(key);

	return pending ? 1 : 0;
}

static DEVICE_API(comparator, comparator_mchp_ac_g2_api) = {
	.get_output = comparator_mchp_ac_g2_get_output,
	.set_trigger = comparator_mchp_ac_g2_set_trigger,
	.set_trigger_callback = comparator_mchp_ac_g2_set_trigger_callback,
	.trigger_is_pending = comparator_mchp_ac_g2_trigger_is_pending,
};

static void comparator_mchp_ac_g2_isr(const void *arg)
{
	const struct device *const *devices = arg;
	ac_registers_t *regs = NULL;
	uint32_t flags;
	uint32_t enabled;
	uint32_t handled;
	unsigned int key;

	for (size_t i = 0; i < AC_MCHP_G2_COMPARATORS; i++) {
		if (devices[i] != NULL) {
			const struct comparator_mchp_ac_g2_config *cfg = devices[i]->config;

			regs = cfg->regs;
			break;
		}
	}

	if (regs == NULL) {
		return;
	}

	key = irq_lock();

	/* INTFLAG latches whether or not INTENSET is set, so mask it. */
	flags = regs->AC_INTFLAG;
	enabled = regs->AC_INTENSET;
	handled = flags & enabled;
	if (handled == 0U) {
		irq_unlock(key);
		return;
	}

	regs->AC_INTFLAG = handled;

	for (size_t i = 0; i < AC_MCHP_G2_COMPARATORS; i++) {
		if (devices[i] != NULL) {
			const struct comparator_mchp_ac_g2_config *cfg = devices[i]->config;
			struct comparator_mchp_ac_g2_data *data = devices[i]->data;

			if ((handled & BIT(cfg->channel)) == 0U) {
				data->dispatch = false;
			} else if (data->callback == NULL) {
				data->dispatch = false;
				data->pending = true;
			} else {
				data->dispatch = true;
			}
		}
	}

	irq_unlock(key);

	for (size_t i = 0; i < AC_MCHP_G2_COMPARATORS; i++) {
		const struct device *dev = devices[i];
		struct comparator_mchp_ac_g2_data *data;
		comparator_callback_t callback;
		void *user_data;
		bool dispatch;

		if (dev == NULL) {
			continue;
		}

		data = dev->data;

		key = irq_lock();
		dispatch = data->dispatch;
		data->dispatch = false;
		callback = data->callback;
		user_data = data->user_data;
		if (dispatch && (callback == NULL)) {
			data->pending = true;
		}
		irq_unlock(key);

		if (dispatch && (callback != NULL)) {
			callback(dev, user_data);
		}
	}
}

static const struct device *comparator_mchp_ac_g2_devices[AC_MCHP_G2_COMPARATORS];

static int ac_mchp_g2_startup_time(uint32_t rate, uint32_t *prescaler, uint32_t *sut)
{
	uint64_t cycles;

	if (rate == 0U) {
		return -EINVAL;
	}

	cycles = DIV_ROUND_UP((uint64_t)rate * AC_MCHP_G2_STARTUP_US, USEC_PER_SEC);

	for (uint32_t p = AC_CTRLC_PRESCALER_DIV1_Val; p <= AC_CTRLC_PRESCALER_DIV128_Val; p++) {
		uint64_t n = DIV_ROUND_UP(cycles, BIT64(p));

		if (n <= (AC_COMPCTRL_SUT_Msk >> AC_COMPCTRL_SUT_Pos)) {
			*prescaler = p;
			*sut = (uint32_t)n;
			return 0;
		}
	}

	return -ERANGE;
}

static int comparator_mchp_ac_g2_reset_block(const struct comparator_mchp_ac_g2_config *cfg)
{
	static const uint32_t ac_mchp_g2_dacctrl =
		0U DT_INST_FOREACH_STATUS_OKAY(AC_MCHP_G2_DACCTRL_FIELD);
	ac_registers_t *regs = cfg->regs;
	uint32_t prescaler;
	uint32_t rate;
	int ret;

	ret = clock_control_get_rate(cfg->clock_dev, cfg->gclk_sys, &rate);
	if (ret < 0) {
		LOG_ERR("failed to read the generic clock rate: %d", ret);
		return ret;
	}

	ret = ac_mchp_g2_startup_time(rate, &prescaler, &ac_mchp_g2_sut);
	if (ret < 0) {
		LOG_ERR("no start-up time fits a %u Hz generic clock", rate);
		return ret;
	}

	regs->AC_CTRLA = AC_CTRLA_SWRST_Msk;
	if (!ac_mchp_g2_wait_sync(regs, AC_SYNCBUSY_SWRST_Msk, "software reset")) {
		return -ETIMEDOUT;
	}

	regs->CHANNEL[0].AC_DACCTRL = ac_mchp_g2_dacctrl;
	regs->AC_CTRLC = AC_CTRLC_PRESCALER(prescaler);

	regs->AC_CTRLA = AC_CTRLA_ENABLE_Msk;
	if (!ac_mchp_g2_wait_sync(regs, AC_SYNCBUSY_ENABLE_Msk, "block enable")) {
		return -ETIMEDOUT;
	}

	return 0;
}

static void comparator_mchp_ac_g2_release_clocks(const struct comparator_mchp_ac_g2_config *cfg,
						 bool mclk, bool gclk)
{
	int ret;

	if (gclk) {
		ret = clock_control_off(cfg->clock_dev, cfg->gclk_sys);
		if (ret < 0) {
			LOG_WRN("failed to gate the generic clock off: %d", ret);
		}
	}

	if (mclk) {
		ret = clock_control_off(cfg->clock_dev, cfg->mclk_sys);
		if (ret < 0) {
			LOG_WRN("failed to gate the APB clock off: %d", ret);
		}
	}
}

static int comparator_mchp_ac_g2_bring_up(const struct comparator_mchp_ac_g2_config *cfg,
					  bool *mclk_turned_on, bool *gclk_turned_on)
{
	int ret;

	if (!device_is_ready(cfg->clock_dev)) {
		LOG_ERR("clock controller is not ready");
		return -ENODEV;
	}

	ret = clock_control_on(cfg->clock_dev, cfg->mclk_sys);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("failed to gate the APB clock on: %d", ret);
		return ret;
	}
	*mclk_turned_on = ret == 0;

	ret = clock_control_on(cfg->clock_dev, cfg->gclk_sys);
	if ((ret < 0) && (ret != -EALREADY)) {
		LOG_ERR("failed to gate the generic clock on: %d", ret);
		comparator_mchp_ac_g2_release_clocks(cfg, *mclk_turned_on, ret == -ETIMEDOUT);
		return ret;
	}
	*gclk_turned_on = ret == 0;

	ret = comparator_mchp_ac_g2_reset_block(cfg);
	if (ret < 0) {
		comparator_mchp_ac_g2_release_clocks(cfg, *mclk_turned_on, *gclk_turned_on);
		return ret;
	}

	IRQ_CONNECT(DT_IRQN(AC_NODE), DT_IRQ(AC_NODE, priority), comparator_mchp_ac_g2_isr,
		    comparator_mchp_ac_g2_devices, 0);
	irq_enable(DT_IRQN(AC_NODE));

	return 0;
}

static void comparator_mchp_ac_g2_shut_down(const struct comparator_mchp_ac_g2_config *cfg,
					    bool mclk_turned_on, bool gclk_turned_on)
{
	ac_registers_t *regs = cfg->regs;

	irq_disable(DT_IRQN(AC_NODE));

	regs->AC_CTRLA = AC_CTRLA_SWRST_Msk;
	if (!ac_mchp_g2_wait_sync(regs, AC_SYNCBUSY_SWRST_Msk, "software reset")) {
		LOG_WRN("gating the clocks off with the reset pending");
	}

	comparator_mchp_ac_g2_release_clocks(cfg, mclk_turned_on, gclk_turned_on);
}

static int comparator_mchp_ac_g2_setup(const struct device *dev)
{
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	ac_registers_t *regs = cfg->regs;
	int ret;

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if ((ret < 0) && (ret != -ENOENT)) {
		LOG_ERR("failed to apply the pin configuration: %d", ret);
		return ret;
	}

	regs->AC_INTENCLR = BIT(cfg->channel);

	ret = comparator_mchp_ac_g2_apply(dev, cfg->compctrl);
	if (ret < 0) {
		if (ac_mchp_g2_wait_sync(regs, BIT(AC_SYNCBUSY_COMPCTRL_Pos + cfg->channel),
					 "COMPCTRL idle")) {
			regs->CHANNEL[0].AC_COMPCTRL[cfg->channel] &= ~AC_COMPCTRL_ENABLE_Msk;
		}
	}

	return ret;
}

static bool comparator_mchp_ac_g2_block_in_use(void)
{
	for (size_t i = 0; i < AC_MCHP_G2_COMPARATORS; i++) {
		if (comparator_mchp_ac_g2_devices[i] != NULL) {
			return true;
		}
	}

	return false;
}

static int comparator_mchp_ac_g2_start(const struct device *dev)
{
	static bool ac_mchp_g2_block_started;
	static bool ac_mchp_g2_mclk_turned_on;
	static bool ac_mchp_g2_gclk_turned_on;
	const struct comparator_mchp_ac_g2_config *cfg = dev->config;
	int ret;

	if (!ac_mchp_g2_block_started) {
		ret = comparator_mchp_ac_g2_bring_up(cfg, &ac_mchp_g2_mclk_turned_on,
						     &ac_mchp_g2_gclk_turned_on);
		if (ret < 0) {
			return ret;
		}
		ac_mchp_g2_block_started = true;
	}

	ret = comparator_mchp_ac_g2_setup(dev);
	if (ret == 0) {
		comparator_mchp_ac_g2_devices[cfg->channel] = dev;
		return 0;
	}

	if (!comparator_mchp_ac_g2_block_in_use()) {
		comparator_mchp_ac_g2_shut_down(cfg, ac_mchp_g2_mclk_turned_on,
						ac_mchp_g2_gclk_turned_on);
		ac_mchp_g2_block_started = false;
	}

	return ret;
}

static int comparator_mchp_ac_g2_init(const struct device *dev)
{
	static K_MUTEX_DEFINE(ac_mchp_g2_init_lock);
	int unlock_ret;
	int ret;

	if (!IS_ENABLED(CONFIG_MULTITHREADING)) {
		return comparator_mchp_ac_g2_start(dev);
	}

	ret = k_mutex_lock(&ac_mchp_g2_init_lock, K_FOREVER);
	if (ret < 0) {
		return ret;
	}

	ret = comparator_mchp_ac_g2_start(dev);

	unlock_ret = k_mutex_unlock(&ac_mchp_g2_init_lock);
	if ((ret == 0) && (unlock_ret < 0)) {
		ret = unlock_ret;
	}

	return ret;
}

#define AC_MCHP_G2_MUXPOS(n) ((uint32_t)DT_INST_ENUM_IDX(n, positive_mux_input))

#define AC_MCHP_G2_MUXNEG(n) ((uint32_t)DT_INST_ENUM_IDX(n, negative_mux_input))

#define AC_MCHP_G2_COMPCTRL(n)                                                                    \
	(AC_COMPCTRL_MUXPOS(AC_MCHP_G2_MUXPOS(n)) | AC_COMPCTRL_MUXNEG(AC_MCHP_G2_MUXNEG(n)) |     \
	 AC_COMPCTRL_HYST(DT_INST_ENUM_IDX(n, hysteresis_level)) |                                 \
	 AC_COMPCTRL_FLEN(DT_INST_ENUM_IDX(n, filter_length)) |                                    \
	 (DT_INST_PROP(n, swap_inputs) ? AC_COMPCTRL_SWAP_Msk : 0U) |                              \
	 (DT_INST_PROP(n, low_speed) ? AC_COMPCTRL_SPEED_Msk : 0U) |                               \
	 (DT_INST_PROP(n, run_in_standby) ? AC_COMPCTRL_RUNSTDBY_Msk : 0U))

#define COMPARATOR_MCHP_AC_G2_DEFINE(n)                                                            \
	BUILD_ASSERT(DT_INST_REG_ADDR(n) < AC_MCHP_G2_COMPARATORS,                                 \
		     "comparator index must be 0 or 1");                                           \
	BUILD_ASSERT((DT_INST_PROP(n, dac_value) >= 0) &&                                          \
			     (DT_INST_PROP(n, dac_value) < AC_MCHP_G2_DAC_LEVELS),                 \
		     "dac-value must be between 0 and 127");                                       \
	BUILD_ASSERT(((AC_MCHP_G2_MUXPOS(n) > AC_COMPCTRL_MUXPOS_PIN3_Val) &&                      \
		      (AC_MCHP_G2_MUXNEG(n) > AC_COMPCTRL_MUXNEG_PIN3_Val)) ||                     \
			     DT_INST_PINCTRL_HAS_NAME(n, default),                                 \
		     "a comparator input on an AC_AIN pin needs a default pinctrl state");         \
	BUILD_ASSERT(!DT_INST_PROP(n, run_in_standby) ||                                           \
			     (DT_INST_ENUM_IDX(n, filter_length) == 0),                            \
		     "run-in-standby needs filter-length \"off\"");                                \
	BUILD_ASSERT(DT_SAME_NODE(DT_INST_PARENT(n), AC_NODE),                                     \
		     "every AC G2 comparator must be a child of the same block");                  \
	BUILD_ASSERT(DT_NODE_HAS_STATUS(AC_NODE, okay), "the AC G2 block must be enabled");        \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	static struct comparator_mchp_ac_g2_data comparator_mchp_ac_g2_data_##n;                   \
	static const struct comparator_mchp_ac_g2_config comparator_mchp_ac_g2_config_##n = {      \
		.regs = (ac_registers_t *)DT_REG_ADDR(AC_NODE),                                    \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.clock_dev = DEVICE_DT_GET(DT_NODELABEL(clock)),                                   \
		.mclk_sys =                                                                        \
			(clock_control_subsys_t)DT_CLOCKS_CELL_BY_NAME(AC_NODE, mclk, subsystem),  \
		.gclk_sys =                                                                        \
			(clock_control_subsys_t)DT_CLOCKS_CELL_BY_NAME(AC_NODE, gclk, subsystem),  \
		.channel = DT_INST_REG_ADDR(n),                                                    \
		.compctrl = AC_MCHP_G2_COMPCTRL(n),                                                \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, comparator_mchp_ac_g2_init, NULL,                                 \
			      &comparator_mchp_ac_g2_data_##n, &comparator_mchp_ac_g2_config_##n,  \
			      POST_KERNEL, CONFIG_COMPARATOR_INIT_PRIORITY,                        \
			      &comparator_mchp_ac_g2_api);

DT_INST_FOREACH_STATUS_OKAY(COMPARATOR_MCHP_AC_G2_DEFINE)
