/*
 * Copyright (c) 2026 Mario Paja
 * Copyright (c) 2026 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * STM32 IPCC as an MBOX controller, signalling only. Channel N works in both
 * directions: each processor has its own flag per channel, so a send on
 * channel N rings the other processor on its channel N.
 */

#define DT_DRV_COMPAT st_mbox_stm32_ipcc

#include <soc.h>
#include <stm32_ll_ipcc.h>
#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/irq.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>

LOG_MODULE_REGISTER(mbox_stm32_ipcc, CONFIG_MBOX_LOG_LEVEL);

/* LL call on this core's side of the IPCC (st,proc-id), or on the peer's side */
#define IPCC_LL(cfg, fn, ...)                                                                      \
	(((cfg)->proc_id == 1U) ? LL_C1_IPCC_##fn((cfg)->ipcc, ##__VA_ARGS__)                      \
				: LL_C2_IPCC_##fn((cfg)->ipcc, ##__VA_ARGS__))
#define IPCC_PEER_LL(cfg, fn, ...)                                                                 \
	(((cfg)->proc_id == 1U) ? LL_C2_IPCC_##fn((cfg)->ipcc, ##__VA_ARGS__)                      \
				: LL_C1_IPCC_##fn((cfg)->ipcc, ##__VA_ARGS__))

struct mbox_stm32_ipcc_chan {
	mbox_callback_t cb;
	void *user_data;
};

struct mbox_stm32_ipcc_config {
	IPCC_TypeDef *ipcc;
	struct stm32_pclken pclken;
	bool has_clock;
	uint8_t proc_id;
	uint32_t num_ch;
	void (*irq_config)(void);
};

struct mbox_stm32_ipcc_data {
	struct k_spinlock lock; /* channel callbacks and RX channel enable */
	struct mbox_stm32_ipcc_chan *chans;
};

static void mbox_stm32_ipcc_rx_isr(const struct device *dev)
{
	const struct mbox_stm32_ipcc_config *cfg = dev->config;
	struct mbox_stm32_ipcc_data *data = dev->data;

	for (uint32_t ch = 0; ch < cfg->num_ch; ch++) {
		if ((IPCC_LL(cfg, IsEnabledReceiveChannel, BIT(ch)) == 0U) ||
		    (IPCC_PEER_LL(cfg, IsActiveFlag_CHx, BIT(ch)) == 0U)) {
			continue;
		}

		if (data->chans[ch].cb != NULL) {
			data->chans[ch].cb(dev, ch, data->chans[ch].user_data, NULL);
		}
		/* free the channel only now: the peer may reuse a shared buffer once it is free */
		IPCC_LL(cfg, ClearFlag_CHx, BIT(ch));
	}
}

static int mbox_stm32_ipcc_send(const struct device *dev, uint32_t channel,
				const struct mbox_msg *msg)
{
	const struct mbox_stm32_ipcc_config *cfg = dev->config;

	if (channel >= cfg->num_ch) {
		return -EINVAL;
	}
	if ((msg != NULL) && (msg->size > 0)) {
		LOG_WRN("Sending data not supported, signalling only");
	}
	if (IPCC_LL(cfg, IsActiveFlag_CHx, BIT(channel)) != 0U) {
		return -EBUSY;
	}

	IPCC_LL(cfg, SetFlag_CHx, BIT(channel));

	return 0;
}

static int mbox_stm32_ipcc_register_callback(const struct device *dev, uint32_t channel,
					     mbox_callback_t cb, void *user_data)
{
	const struct mbox_stm32_ipcc_config *cfg = dev->config;
	struct mbox_stm32_ipcc_data *data = dev->data;
	k_spinlock_key_t key;
	int ret = 0;

	if (channel >= cfg->num_ch) {
		return -EINVAL;
	}

	/* a NULL cb unregisters, a second cb on a registered channel is refused */
	key = k_spin_lock(&data->lock);
	if ((cb != NULL) && (data->chans[channel].cb != NULL)) {
		ret = -EBUSY;
	} else {
		data->chans[channel].cb = cb;
		data->chans[channel].user_data = user_data;
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int mbox_stm32_ipcc_mtu_get(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static uint32_t mbox_stm32_ipcc_max_channels_get(const struct device *dev)
{
	const struct mbox_stm32_ipcc_config *cfg = dev->config;

	return cfg->num_ch;
}

static int mbox_stm32_ipcc_set_enabled(const struct device *dev, uint32_t channel, bool enable)
{
	const struct mbox_stm32_ipcc_config *cfg = dev->config;
	struct mbox_stm32_ipcc_data *data = dev->data;
	k_spinlock_key_t key;
	int ret = 0;

	if (channel >= cfg->num_ch) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	if ((IPCC_LL(cfg, IsEnabledReceiveChannel, BIT(channel)) != 0U) == enable) {
		ret = -EALREADY;
	} else if (enable) {
		IPCC_LL(cfg, EnableReceiveChannel, BIT(channel));
	} else {
		IPCC_LL(cfg, DisableReceiveChannel, BIT(channel));
	}
	k_spin_unlock(&data->lock, key);

	return ret;
}

static int mbox_stm32_ipcc_init(const struct device *dev)
{
	const struct mbox_stm32_ipcc_config *cfg = dev->config;
	uint32_t hw_num_ch;

	if (cfg->has_clock && clock_control_on(DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE),
					       (clock_control_subsys_t)&cfg->pclken) != 0) {
		return -EIO;
	}

	hw_num_ch = LL_IPCC_GetChannelNumber(cfg->ipcc);
	if (cfg->num_ch > hw_num_ch) {
		LOG_ERR("st,channels-count %u exceeds the %u hardware channels", cfg->num_ch,
			hw_num_ch);
		return -EINVAL;
	}

	/*
	 * All channels start masked. Flags already set by the peer are kept: they
	 * are delivered when the channel is enabled, so no doorbell is lost.
	 */
	IPCC_LL(cfg, DisableIT_TXF);
	IPCC_LL(cfg, DisableReceiveChannel, BIT_MASK(cfg->num_ch));
	IPCC_LL(cfg, EnableIT_RXO);
	cfg->irq_config();

	return 0;
}

static DEVICE_API(mbox, mbox_stm32_ipcc_driver_api) = {
	.send = mbox_stm32_ipcc_send,
	.register_callback = mbox_stm32_ipcc_register_callback,
	.mtu_get = mbox_stm32_ipcc_mtu_get,
	.max_channels_get = mbox_stm32_ipcc_max_channels_get,
	.set_enabled = mbox_stm32_ipcc_set_enabled,
};

#define MBOX_STM32_IPCC_INIT(n)                                                                    \
	BUILD_ASSERT(DT_INST_PROP(n, st_channels_count) > 0, "st,channels-count must not be 0");   \
	static void mbox_stm32_ipcc_irq_config_##n(void)                                           \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(n, rxo, irq),                                      \
			    DT_INST_IRQ_BY_NAME(n, rxo, priority), mbox_stm32_ipcc_rx_isr,         \
			    DEVICE_DT_INST_GET(n), 0);                                             \
		irq_enable(DT_INST_IRQ_BY_NAME(n, rxo, irq));                                      \
	}                                                                                          \
	static const struct mbox_stm32_ipcc_config mbox_stm32_ipcc_config_##n = {                  \
		.ipcc = (IPCC_TypeDef *)DT_INST_REG_ADDR(n),                                       \
		.pclken = COND_CODE_1(DT_INST_CLOCKS_HAS_IDX(n, 0),                                \
				      (STM32_DT_INST_CLOCK_INFO(n)), ({0})),                       \
		.has_clock = DT_INST_CLOCKS_HAS_IDX(n, 0),                                         \
		.proc_id = DT_INST_PROP(n, st_proc_id),                                            \
		.num_ch = DT_INST_PROP(n, st_channels_count),                                      \
		.irq_config = mbox_stm32_ipcc_irq_config_##n,                                      \
	};                                                                                         \
	static struct mbox_stm32_ipcc_chan                                                         \
		mbox_stm32_ipcc_chans_##n[DT_INST_PROP(n, st_channels_count)];                     \
	static struct mbox_stm32_ipcc_data mbox_stm32_ipcc_data_##n = {                            \
		.chans = mbox_stm32_ipcc_chans_##n,                                                \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(n, mbox_stm32_ipcc_init, NULL, &mbox_stm32_ipcc_data_##n,            \
			      &mbox_stm32_ipcc_config_##n, POST_KERNEL, CONFIG_MBOX_INIT_PRIORITY, \
			      &mbox_stm32_ipcc_driver_api);

DT_INST_FOREACH_STATUS_OKAY(MBOX_STM32_IPCC_INIT)
