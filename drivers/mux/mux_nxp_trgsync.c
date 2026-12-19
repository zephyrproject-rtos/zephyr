/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_imx_rt2660_trgsync

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/mux.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/util.h>

#include <fsl_trgsync.h>

LOG_MODULE_REGISTER(mux_nxp_trgsync, CONFIG_MUX_LOG_LEVEL);

struct trgsync_channel {
	uint8_t index;
	trgsync_channel_config_t config;
};

struct trgsync_config {
	TRGSYNC_Type *base;
	const struct trgsync_channel *channels;
	size_t num_channels;
	uint8_t channel_count;
};

static bool trgsync_control_valid(const struct device *dev, const struct mux_control *control)
{
	const struct trgsync_config *config = dev->config;

	if (control == NULL || control->len != 1U || control->cells == NULL ||
	    control->cells[0] >= config->channel_count) {
		LOG_ERR("%s: invalid channel specifier", dev->name);
		return false;
	}

	return true;
}

static int trgsync_set(const struct device *dev, const struct mux_control *control, uint32_t state)
{
	const struct trgsync_config *config = dev->config;
	struct k_spinlock *lock = dev->data;
	k_spinlock_key_t key;
	uint32_t index, reg;

	if (state > 1U) {
		LOG_ERR("%s: invalid channel state %u", dev->name, state);
		return -EINVAL;
	}

	if (!trgsync_control_valid(dev, control)) {
		return -EINVAL;
	}

	index = control->cells[0];
	key = k_spin_lock(lock);
	reg = config->base->CHANNEL[index];
	if ((reg & TRGSYNC_CHANNEL_LOCK_MASK) != 0U) {
		k_spin_unlock(lock, key);
		LOG_ERR("%s: channel %u is locked", dev->name, index);
		return -EACCES;
	}

	if (state == 1U && (reg & TRGSYNC_CHANNEL_FUNC_CK_ENA_MASK) == 0U) {
		k_spin_unlock(lock, key);
		LOG_ERR("%s: channel %u functional clock is disabled", dev->name, index);
		return -EIO;
	}

	WRITE_BIT(reg, TRGSYNC_CHANNEL_CH_ENA_SHIFT, state != 0U);
	config->base->CHANNEL[index] = reg;
	k_spin_unlock(lock, key);

	return 0;
}

static int trgsync_get_state(const struct device *dev, const struct mux_control *control,
			     uint32_t *state)
{
	const struct trgsync_config *config = dev->config;

	if (!trgsync_control_valid(dev, control)) {
		return -EINVAL;
	}

	*state = (config->base->CHANNEL[control->cells[0]] & TRGSYNC_CHANNEL_CH_ENA_MASK) != 0U;

	return 0;
}

static DEVICE_API(mux_control, trgsync_driver_api) = {
	.set = trgsync_set,
	.get_state = trgsync_get_state,
};

static int trgsync_init(const struct device *dev)
{
	const struct trgsync_config *config = dev->config;

	TRGSYNC_Init(config->base);

	for (size_t i = 0; i < config->num_channels; i++) {
		uint8_t index = config->channels[i].index;

		if ((config->base->CHANNEL[index] & TRGSYNC_CHANNEL_LOCK_MASK) != 0U) {
			LOG_ERR("%s: channel %u is locked", dev->name, index);
			return -EACCES;
		}
	}

	for (size_t i = 0; i < config->num_channels; i++) {
		const struct trgsync_channel *channel = &config->channels[i];

		TRGSYNC_ConfigureChannel(config->base, channel->index, &channel->config);
	}

	return 0;
}

#define TRGSYNC_CHANNEL_LIMIT(node_id)                                                             \
	FSL_FEATURE_TRGSYNC_CHANNEL_COUNTn((TRGSYNC_Type *)DT_REG_ADDR(node_id))

#define TRGSYNC_CHANNEL_CHECK(node_id)                                                             \
	BUILD_ASSERT(DT_REG_ADDR_RAW(node_id) < TRGSYNC_CHANNEL_LIMIT(DT_PARENT(node_id)),         \
		     "Invalid TRGSYNC channel: " DT_NODE_PATH(node_id));                           \
	BUILD_ASSERT(                                                                              \
		DT_PROP(node_id, start_disabled) || DT_PROP(node_id, enable_functional_clock),     \
		"TRGSYNC channel enabled without a functional clock: " DT_NODE_PATH(node_id));

/* The hardware outputs one more functional clock cycle than the width field value. */
#define TRGSYNC_CHANNEL(node_id)                                                                   \
	{                                                                                          \
		.index = DT_REG_ADDR_RAW(node_id),                                                 \
		.config =                                                                          \
			{                                                                          \
				.enableChannel = !DT_PROP(node_id, start_disabled),                \
				.enableFunctionalClock =                                           \
					DT_PROP(node_id, enable_functional_clock),                 \
				.polarity = DT_PROP(node_id, invert_polarity)                      \
						    ? kTRGSYNC_PolarityActiveLow                   \
						    : kTRGSYNC_PolarityActiveHigh,                 \
				.stretchWidth = DT_PROP(node_id, stretch_cycles) - 1U,             \
				.funcClockSource = DT_PROP(node_id, functional_clock_source),      \
			},                                                                         \
	},

#define TRGSYNC_DEFINE(inst)                                                                       \
	BUILD_ASSERT(TRGSYNC_CHANNEL_LIMIT(DT_DRV_INST(inst)) > 0,                                 \
		     "Invalid TRGSYNC instance: " DT_NODE_PATH(DT_DRV_INST(inst)));                \
	DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, TRGSYNC_CHANNEL_CHECK)                             \
	static const struct trgsync_channel trgsync_channels_##inst[] = {                          \
		DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, TRGSYNC_CHANNEL)};                         \
	static const struct trgsync_config trgsync_config_##inst = {                               \
		.base = (TRGSYNC_Type *)DT_INST_REG_ADDR(inst),                                    \
		.channels = trgsync_channels_##inst,                                               \
		.num_channels = ARRAY_SIZE(trgsync_channels_##inst),                               \
		.channel_count = TRGSYNC_CHANNEL_LIMIT(DT_DRV_INST(inst)),                         \
	};                                                                                         \
	static struct k_spinlock trgsync_lock_##inst;                                              \
	DEVICE_DT_INST_DEFINE(inst, trgsync_init, NULL, &trgsync_lock_##inst,                      \
			      &trgsync_config_##inst, POST_KERNEL, CONFIG_MUX_INIT_PRIORITY,       \
			      &trgsync_driver_api);

DT_INST_FOREACH_STATUS_OKAY(TRGSYNC_DEFINE)
