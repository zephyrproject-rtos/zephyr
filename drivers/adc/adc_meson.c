/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_saradc

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/arch/common/ffs.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#define ADC_CONTEXT_USES_KERNEL_TIMER
#include "adc_common.h"
#include "adc_context.h"

LOG_MODULE_REGISTER(adc_meson, CONFIG_ADC_LOG_LEVEL);

#define SAR_CTRL      0x00U
#define SAR_LIST      0x04U
#define SAR_AVERAGE   0x08U
#define SAR_ANALOG    0x0cU
#define SAR_TIMING    0x10U
#define SAR_FIFO      0x18U
#define SAR_AUX_MUX   0x1cU
#define SAR_PAIR_MUX  0x20U
#define SAR_IDLE      0x24U
#define SAR_REFERENCE 0x2cU

#define SAR_BIT(n)     ((uint32_t)BIT(n))
#define SAR_MASK(h, l) ((uint32_t)GENMASK(h, l))

#define CTRL_BUSY           SAR_MASK(30, 28)
#define CTRL_COUNT          SAR_MASK(25, 21)
#define CTRL_BIAS           SAR_MASK(20, 19)
#define CTRL_STOP           SAR_BIT(14)
#define CTRL_THRESHOLD      SAR_MASK(8, 4)
#define CTRL_IRQ            SAR_BIT(3)
#define CTRL_START          SAR_BIT(2)
#define CTRL_ENABLE         SAR_BIT(0)
#define LIST_LAST           SAR_MASK(26, 24)
#define LIST_ENTRY(i)       (SAR_MASK(2, 0) << (3U * (i)))
#define AVG_MODE(ch)        (SAR_MASK(17, 16) << (2U * (ch)))
#define AVG_COUNT(ch)       (SAR_MASK(1, 0) << (2U * (ch)))
#define ANALOG_USE_SC_DELAY SAR_BIT(31)
#define ANALOG_RING         SAR_BIT(27)
#define ANALOG_PHASE        SAR_BIT(26)
#define ANALOG_INPUT7       SAR_MASK(25, 23)
#define ANALOG_DETECT       SAR_BIT(22)
#define ANALOG_ENABLE       SAR_BIT(21)
#define ANALOG_BLOCK_DELAY  SAR_MASK(9, 0)
#define TIMING_INPUT_UNIT   SAR_MASK(25, 24)
#define TIMING_INPUT_COUNT  SAR_MASK(23, 16)
#define TIMING_SAMPLE_UNIT  SAR_MASK(9, 8)
#define TIMING_SAMPLE_COUNT SAR_MASK(7, 0)
#define FIFO_CHANNEL        SAR_MASK(14, 12)
#define FIFO_VALUE          SAR_MASK(11, 0)
#define SWITCH_OPEN         (SAR_BIT(3) | SAR_BIT(2))
#define SWITCH_PAIR         (SWITCH_OPEN | (SWITCH_OPEN << 16U))
#define PAIR_INPUT1         SAR_MASK(25, 23)
#define AUX_INPUT(ch)       (SAR_MASK(10, 8) << (3U * ((ch) - 2U)))
#define REF_BANDGAP         SAR_BIT(13)
#define REF_COMMON_MODE     SAR_BIT(6)
#define REF_VOLTAGE         SAR_BIT(5)
#define REF_EOC             SAR_BIT(1)
#define REF_VDDA            SAR_BIT(0)

#define SAR_CLOCK_HZ    1200000U
#define SAR_CHANNELS    4U
#define SAR_CAL_CHANNEL 7U
#define SAR_TIMEOUT_US  10000U
#define SAR_ISR_STOP_US 50U
#define SAR_DELAY_US    11U
#define SAR_AVG(ch, exponent)                                                                      \
	(FIELD_PREP(AVG_MODE(ch), 1U) | FIELD_PREP(AVG_COUNT(ch), (uint32_t)(exponent)))

struct meson_adc_config {
	DEVICE_MMIO_ROM;
	const struct device *core;
	const struct device *adc_clk;
	clock_control_subsys_t core_id;
	clock_control_subsys_t adc_clk_id;
	unsigned int irq;
	void (*irq_config)(void);
};

struct meson_adc_data {
	DEVICE_MMIO_RAM;
	struct adc_context ctx;
	struct k_timer timeout;
	struct k_spinlock lock;
	bool sampling;
	const struct device *dev;
	atomic_t configured_channels;
	uint16_t *buffer;
	int32_t quarter;
	int32_t span;
	uint32_t control;
	uint32_t start_cycles;
};

static int meson_adc_channel_setup(const struct device *dev, const struct adc_channel_cfg *cfg)
{
	struct meson_adc_data *data = dev->data;

	if ((cfg == NULL) || (cfg->channel_id >= SAR_CHANNELS)) {
		return -EINVAL;
	}
	if ((cfg->differential != 0U) || (cfg->gain != ADC_GAIN_1) ||
	    (cfg->reference != ADC_REF_VDD_1) || (cfg->acquisition_time != ADC_ACQ_TIME_DEFAULT)) {
		return -ENOTSUP;
	}
	atomic_set_bit(&data->configured_channels, (int)cfg->channel_id);
	return 0;
}

static void meson_adc_flush(mm_reg_t base)
{
	uint32_t count = FIELD_GET(CTRL_COUNT, sys_read32(base + SAR_CTRL));

	for (uint32_t i = 0U; i < count; i++) {
		(void)sys_read32(base + SAR_FIFO);
	}
}

static void meson_adc_clear_pending(const struct device *dev)
{
#ifdef CONFIG_ARCH_HAS_IRQ_PENDING_OPS
	const struct meson_adc_config *config = dev->config;

	/* Complete the peripheral IRQ disable before clearing the latched edge. */
	(void)sys_read32(DEVICE_MMIO_GET(dev) + SAR_CTRL);
	barrier_dsync_fence_full();
	k_irq_clear_pending(config->irq);
#else
	ARG_UNUSED(dev);
#endif /* CONFIG_ARCH_HAS_IRQ_PENDING_OPS */
}

static void meson_adc_request_stop(mm_reg_t base, uint32_t bias)
{
	sys_write32(bias | CTRL_STOP | CTRL_ENABLE, base + SAR_CTRL);
}

static int meson_adc_stop(mm_reg_t base, uint32_t timeout_us)
{
	uint32_t bias = sys_read32(base + SAR_CTRL) & CTRL_BIAS;

	meson_adc_request_stop(base, bias);
	/* Allow the stop request to cross into the 1.2 MHz clock domain. */
	k_busy_wait(1U);
	if (!WAIT_FOR((sys_read32(base + SAR_CTRL) & CTRL_BUSY) == 0U, timeout_us,
		      k_busy_wait(1U))) {
		return -ETIMEDOUT;
	}
	sys_write32(bias, base + SAR_CTRL);
	/* Let the disable settle before a zero-interval sequence restarts in the ISR. */
	k_busy_wait(1U);
	meson_adc_flush(base);
	return 0;
}

static int meson_adc_reference(mm_reg_t base, uint32_t tap, int32_t *sample)
{
	uint32_t value = sys_read32(base + SAR_ANALOG) & ~ANALOG_INPUT7;
	uint32_t ctrl = sys_read32(base + SAR_CTRL) & CTRL_BIAS;
	int ret = -ETIMEDOUT;
	int stop_ret;

	sys_write32(value | FIELD_PREP(ANALOG_INPUT7, tap), base + SAR_ANALOG);
	k_busy_wait(15U);
	sys_write32(ctrl | CTRL_ENABLE, base + SAR_CTRL);
	sys_write32(ctrl | CTRL_ENABLE | CTRL_START, base + SAR_CTRL);
	if (WAIT_FOR((sys_read32(base + SAR_CTRL) & CTRL_COUNT) != 0U, SAR_TIMEOUT_US,
		     k_busy_wait(1U))) {
		uint32_t word = sys_read32(base + SAR_FIFO);

		if (FIELD_GET(FIFO_CHANNEL, word) == SAR_CAL_CHANNEL) {
			*sample = (int32_t)(word & FIFO_VALUE);
			ret = 0;
		} else {
			ret = -EIO;
		}
	}
	stop_ret = meson_adc_stop(base, SAR_TIMEOUT_US);
	return (stop_ret == 0) ? ret : stop_ret;
}

static int meson_adc_calibrate(const struct device *dev)
{
	struct meson_adc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t analog = sys_read32(base + SAR_ANALOG);
	int32_t low;
	int32_t high;
	int ret;

	/* The two internal taps correspond to codes 1024 and 3072 at 12 bits. */
	meson_adc_flush(base);
	sys_write32(SAR_CAL_CHANNEL, base + SAR_LIST);
	sys_write32(SAR_AVG(SAR_CAL_CHANNEL, 3U), base + SAR_AVERAGE);
	ret = meson_adc_reference(base, 1U, &low);
	if (ret == 0) {
		ret = meson_adc_reference(base, 3U, &high);
	}
	sys_write32(analog, base + SAR_ANALOG);
	if (ret != 0) {
		return ret;
	}
	if ((low >= 2048) || (high <= 2048)) {
		return -EIO;
	}

	data->quarter = low;
	data->span = high - low;
	LOG_DBG("Calibration codes %" PRId32 ", %" PRId32, low, high);
	return 0;
}

static void adc_context_start_sampling(struct adc_context *ctx)
{
	struct meson_adc_data *data = CONTAINER_OF(ctx, struct meson_adc_data, ctx);
	mm_reg_t base = DEVICE_MMIO_GET(data->dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);

	/* Bound each scan independently of the requested sampling interval. */
	k_timer_start(&data->timeout, K_USEC(SAR_TIMEOUT_US), K_NO_WAIT);
	data->sampling = true;
	sys_write32(data->control, base + SAR_CTRL);
	sys_write32(data->control | CTRL_START, base + SAR_CTRL);
	data->start_cycles = k_cycle_get_32();
	k_spin_unlock(&data->lock, key);
}

static void adc_context_update_buffer_pointer(struct adc_context *ctx, bool repeat_sampling)
{
	struct meson_adc_data *data = CONTAINER_OF(ctx, struct meson_adc_data, ctx);

	if (repeat_sampling) {
		data->buffer -= (size_t)POPCOUNT(ctx->sequence.channels);
	}
}

static int meson_adc_read_fifo(struct meson_adc_data *data, mm_reg_t base)
{
	uint32_t channels = data->ctx.sequence.channels;

	while (channels != 0U) {
		uint32_t word = sys_read32(base + SAR_FIFO);
		uint32_t channel = find_lsb_set(channels) - 1U;
		int32_t raw = (int32_t)(word & FIFO_VALUE);
		int32_t corrected;

		if (FIELD_GET(FIFO_CHANNEL, word) != channel) {
			return -EIO;
		}
		corrected = 1024 + DIV_ROUND_CLOSEST((raw - data->quarter) * 2048, data->span);
		*data->buffer++ = (uint16_t)CLAMP(corrected, 0, 4095);
		channels &= channels - 1U;
	}
	return 0;
}

static void meson_adc_isr(const struct device *dev)
{
	struct meson_adc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t expected;
	uint32_t count;
	int ret;
	int stop_ret;

	if (!data->sampling) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	/* A stale edge can arrive before the new scan asserts BUSY. */
	expected = FIELD_GET(CTRL_THRESHOLD, data->control);
	count = FIELD_GET(CTRL_COUNT, sys_read32(base + SAR_CTRL));
	if (count < expected) {
		k_spin_unlock(&data->lock, key);
		return;
	}
	data->sampling = false;
	k_spin_unlock(&data->lock, key);
	k_timer_stop(&data->timeout);

	ret = (count == expected) ? meson_adc_read_fifo(data, base) : -EIO;
	stop_ret = meson_adc_stop(base, SAR_ISR_STOP_US);
	if (stop_ret != 0) {
		meson_adc_clear_pending(dev);
		ret = stop_ret;
	}
	if (ret != 0) {
		adc_context_complete(&data->ctx, ret);
	} else {
		adc_context_on_sampling_done(&data->ctx, dev);
	}
}

static void meson_adc_timeout(struct k_timer *timer)
{
	struct meson_adc_data *data = CONTAINER_OF(timer, struct meson_adc_data, timeout);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t elapsed_us;

	/* A new scan resets the timer status before a late expiry can claim it. */
	if (!data->sampling || (k_timer_status_get(timer) == 0U)) {
		k_spin_unlock(&data->lock, key);
		return;
	}

	/* A delayed interval callback arms the timer relative to its scheduled time. */
	elapsed_us = k_cyc_to_us_floor32(k_cycle_get_32() - data->start_cycles);
	if (elapsed_us < SAR_TIMEOUT_US) {
		k_timer_start(timer, K_USEC(SAR_TIMEOUT_US - elapsed_us), K_NO_WAIT);
		k_spin_unlock(&data->lock, key);
		return;
	}
	data->sampling = false;
	k_spin_unlock(&data->lock, key);

	/* Leave the idle wait and FIFO drain to the next reader. */
	meson_adc_request_stop(DEVICE_MMIO_GET(data->dev), data->control & CTRL_BIAS);
	meson_adc_clear_pending(data->dev);
	adc_context_complete(&data->ctx, -ETIMEDOUT);
}

static int meson_adc_read_sequence(const struct device *dev, const struct adc_sequence *seq,
				   bool async, struct k_poll_signal *poll_signal)
{
	struct meson_adc_data *data = dev->data;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	uint32_t list = 0U;
	uint32_t average = 0U;
	uint32_t count = 0U;
	int ret;

	if ((seq == NULL) || (seq->buffer == NULL) || (seq->channels == 0U) ||
	    ((seq->channels & ~(uint32_t)atomic_get(&data->configured_channels)) != 0U)) {
		return -EINVAL;
	}
	/* The result and the number of conversions must each fit in 32 bits. */
	if ((seq->resolution == 0U) || (seq->resolution > 32U) || (seq->oversampling >= 32U)) {
		return -EINVAL;
	}
	if ((seq->resolution != 12U) || (seq->oversampling > 3U)) {
		return -ENOTSUP;
	}
	for (uint32_t ch = 0U; ch < SAR_CHANNELS; ch++) {
		if ((seq->channels & SAR_BIT(ch)) != 0U) {
			list |= FIELD_PREP(LIST_ENTRY(count), ch);
			count++;
			if (seq->oversampling != 0U) {
				average |= SAR_AVG(ch, seq->oversampling);
			}
		}
	}
	ret = adc_sequence_validate_buffer(seq, (uint8_t)count, sizeof(uint16_t));
	if (ret != 0) {
		return ret;
	}

	adc_context_lock(&data->ctx, async, poll_signal);
	/* A timed-out stop leaves the engine enabled until it goes idle. */
	if ((sys_read32(base + SAR_CTRL) & (CTRL_ENABLE | CTRL_BUSY)) != 0U) {
		ret = meson_adc_stop(base, SAR_TIMEOUT_US);
		if (ret != 0) {
			goto release;
		}
	}
	if (seq->calibrate) {
		ret = meson_adc_calibrate(dev);
		if (ret != 0) {
			goto release;
		}
	}

	data->buffer = seq->buffer;
	data->control = (sys_read32(base + SAR_CTRL) & CTRL_BIAS) |
			FIELD_PREP(CTRL_THRESHOLD, count) | CTRL_IRQ | CTRL_ENABLE;
	sys_write32(list | FIELD_PREP(LIST_LAST, count - 1U), base + SAR_LIST);
	sys_write32(average, base + SAR_AVERAGE);
	adc_context_start_read(&data->ctx, seq);
	/* Asynchronous completion may already have handed the context to another reader. */
	if (async) {
		return 0;
	}
	ret = adc_context_wait_for_completion(&data->ctx);
release:
	adc_context_release(&data->ctx, ret);
	return ret;
}

static int meson_adc_read(const struct device *dev, const struct adc_sequence *seq)
{
	return meson_adc_read_sequence(dev, seq, false, NULL);
}

#ifdef CONFIG_ADC_ASYNC
static int meson_adc_read_async(const struct device *dev, const struct adc_sequence *seq,
				struct k_poll_signal *poll_signal)
{
	return meson_adc_read_sequence(dev, seq, true, poll_signal);
}
#endif /* CONFIG_ADC_ASYNC */

static int meson_adc_power_down(const struct device *dev)
{
	const struct meson_adc_config *config = dev->config;
	mm_reg_t base = DEVICE_MMIO_GET(dev);
	int ret;

	ret = clock_control_off(config->adc_clk, config->adc_clk_id);
	sys_write32(sys_read32(base + SAR_ANALOG) & ~ANALOG_ENABLE, base + SAR_ANALOG);
	sys_write32(sys_read32(base + SAR_REFERENCE) & ~REF_BANDGAP, base + SAR_REFERENCE);
	return (ret == -EALREADY) ? 0 : ret;
}

static int meson_adc_init(const struct device *dev)
{
	const struct meson_adc_config *config = dev->config;
	struct meson_adc_data *data = dev->data;
	mm_reg_t base;
	uint32_t value;
	int ret;
	int err;

	if (!device_is_ready(config->core)) {
		LOG_ERR_DEVICE_NOT_READY(config->core);
		return -ENODEV;
	}
	if (!device_is_ready(config->adc_clk)) {
		LOG_ERR_DEVICE_NOT_READY(config->adc_clk);
		return -ENODEV;
	}
	ret = clock_control_on(config->core, config->core_id);
	if ((ret < 0) && (ret != -EALREADY)) {
		return ret;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	base = DEVICE_MMIO_GET(dev);
	irq_disable(config->irq);

	/* Drain any firmware conversion before gating the clock to change its source. */
	ret = meson_adc_stop(base, SAR_TIMEOUT_US);
	if (ret != 0) {
		goto power_down;
	}
	ret = meson_adc_power_down(dev);
	if (ret != 0) {
		goto disable_core;
	}
	ret = clock_control_set_rate(config->adc_clk, config->adc_clk_id,
				     UINT_TO_POINTER(SAR_CLOCK_HZ));
	if (ret != 0) {
		goto disable_core;
	}

	/* Open the touchscreen switches and route each input to its own channel. */
	sys_write32(SWITCH_PAIR | FIELD_PREP(PAIR_INPUT1, 1U), base + SAR_PAIR_MUX);
	value = SWITCH_OPEN;
	for (uint32_t ch = 2U; ch <= SAR_CAL_CHANNEL; ch++) {
		value |= FIELD_PREP(AUX_INPUT(ch), ch);
	}
	sys_write32(value, base + SAR_AUX_MUX);
	sys_write32(SWITCH_PAIR, base + SAR_IDLE);

	/* Both delays count N + 1 ticks, with different selectors for 1 us ticks. */
	value = sys_read32(base + SAR_TIMING) & ~(TIMING_INPUT_UNIT | TIMING_INPUT_COUNT |
						  TIMING_SAMPLE_UNIT | TIMING_SAMPLE_COUNT);
	value |= FIELD_PREP(TIMING_INPUT_UNIT, 1U) | FIELD_PREP(TIMING_SAMPLE_UNIT, 0U) |
		 FIELD_PREP(TIMING_INPUT_COUNT, SAR_DELAY_US - 1U) |
		 FIELD_PREP(TIMING_SAMPLE_COUNT, SAR_DELAY_US - 1U);
	sys_write32(value, base + SAR_TIMING);
	value = sys_read32(base + SAR_REFERENCE) & ~(REF_COMMON_MODE | REF_VOLTAGE);
	sys_write32(value | REF_BANDGAP | REF_EOC | REF_VDDA, base + SAR_REFERENCE);
	value = sys_read32(base + SAR_ANALOG) &
		~(ANALOG_PHASE | ANALOG_DETECT | ANALOG_INPUT7 | ANALOG_BLOCK_DELAY);
	sys_write32(value | ANALOG_USE_SC_DELAY | ANALOG_RING | ANALOG_ENABLE, base + SAR_ANALOG);
	k_busy_wait(5U);
	ret = clock_control_on(config->adc_clk, config->adc_clk_id);
	if ((ret < 0) && (ret != -EALREADY)) {
		goto power_down;
	}
	ret = meson_adc_calibrate(dev);
	if (ret != 0) {
		LOG_ERR("Calibration failed (%d)", ret);
		goto power_down;
	}

	data->dev = dev;
	k_timer_init(&data->timeout, meson_adc_timeout, NULL);
	config->irq_config();
	meson_adc_clear_pending(dev);
	irq_enable(config->irq);
	adc_context_unlock_unconditionally(&data->ctx);
	return 0;

power_down:
	err = meson_adc_power_down(dev);
	if (err != 0) {
		LOG_ERR("Failed to disable conversion clock (%d)", err);
	}
disable_core:
	err = clock_control_off(config->core, config->core_id);
	if ((err != 0) && (err != -EALREADY)) {
		LOG_ERR("Failed to disable bus clock (%d)", err);
	}
	return ret;
}

static DEVICE_API(adc, meson_adc_api) = {
	.channel_setup = meson_adc_channel_setup,
	.read = meson_adc_read,
#ifdef CONFIG_ADC_ASYNC
	.read_async = meson_adc_read_async,
#endif /* CONFIG_ADC_ASYNC */
};

#define MESON_ADC_DEFINE(n)                                                                        \
	BUILD_ASSERT((size_t)DT_INST_REG_SIZE(n) >= ((size_t)SAR_REFERENCE + (size_t)4U),          \
		     "Incomplete SAR ADC registers");                                              \
	BUILD_ASSERT(                                                                              \
		(DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(n, core)) != 0) &&            \
			(DT_NODE_HAS_STATUS_OKAY(DT_INST_CLOCKS_CTLR_BY_NAME(n, adc_clk)) != 0),   \
		"SAR ADC requires enabled bus and conversion clocks");                             \
	static void meson_adc_irq_config_##n(void)                                                 \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(n), DT_INST_IRQ(n, priority), meson_adc_isr,              \
			    DEVICE_DT_INST_GET(n), DT_INST_IRQ(n, flags));                         \
	}                                                                                          \
	static struct meson_adc_data meson_adc_data_##n = {                                        \
		ADC_CONTEXT_INIT_TIMER(meson_adc_data_##n, ctx),                                   \
		ADC_CONTEXT_INIT_LOCK(meson_adc_data_##n, ctx),                                    \
		ADC_CONTEXT_INIT_SYNC(meson_adc_data_##n, ctx),                                    \
	};                                                                                         \
	static const struct meson_adc_config meson_adc_config_##n = {                              \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.core = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(n, core)),                       \
		.adc_clk = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR_BY_NAME(n, adc_clk)),                 \
		.core_id = UINT_TO_POINTER(DT_INST_CLOCKS_CELL_BY_NAME(n, core, id)),              \
		.adc_clk_id = UINT_TO_POINTER(DT_INST_CLOCKS_CELL_BY_NAME(n, adc_clk, id)),        \
		.irq = (unsigned int)DT_INST_IRQN(n),                                              \
		.irq_config = meson_adc_irq_config_##n,                                            \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, meson_adc_init, NULL, &meson_adc_data_##n, &meson_adc_config_##n, \
			      POST_KERNEL, CONFIG_ADC_INIT_PRIORITY, &meson_adc_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_ADC_DEFINE)
