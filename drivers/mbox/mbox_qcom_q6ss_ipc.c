/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Mailbox driver for the QDSP6SS IPC register, which Hexagon subsystems
 * without an IPCC use as a doorbell. Setting bit n fires interrupt n at the
 * other processors. Incoming doorbells each have their own interrupt line,
 * so a TX channel is a bit number and an RX channel is an index into the
 * node's interrupts.
 */

#define DT_DRV_COMPAT qcom_q6ss_ipc

#include <zephyr/device.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define IPC_BITS 32U

struct mbox_q6ss_ipc_rx {
	const struct device *dev;
	mbox_channel_id_t channel;
	mbox_callback_t cb;
	void *user_data;
};

struct mbox_q6ss_ipc_config {
	DEVICE_MMIO_ROM;
	void (*irq_config)(void);
	const unsigned int *irqs;
	size_t num_rx;
};

struct mbox_q6ss_ipc_data {
	DEVICE_MMIO_RAM;
	struct mbox_q6ss_ipc_rx *rx;
};

static int mbox_q6ss_ipc_send(const struct device *dev, mbox_channel_id_t channel,
			      const struct mbox_msg *msg)
{
	if (channel >= IPC_BITS) {
		return -EINVAL;
	}

	if (msg != NULL && msg->size != 0) {
		return -EMSGSIZE;
	}

	/* Order shared memory writes before ringing the remote */
	barrier_dsync_fence_full();
	sys_write32(BIT(channel), DEVICE_MMIO_GET(dev));

	return 0;
}

static int mbox_q6ss_ipc_register_callback(const struct device *dev, mbox_channel_id_t channel,
					   mbox_callback_t cb, void *user_data)
{
	const struct mbox_q6ss_ipc_config *cfg = dev->config;
	struct mbox_q6ss_ipc_data *data = dev->data;
	unsigned int key;

	if (channel >= cfg->num_rx) {
		return -EINVAL;
	}

	key = irq_lock();
	data->rx[channel].user_data = user_data;
	data->rx[channel].cb = cb;
	irq_unlock(key);

	return 0;
}

static int mbox_q6ss_ipc_mtu_get(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static uint32_t mbox_q6ss_ipc_max_channels_get(const struct device *dev)
{
	ARG_UNUSED(dev);

	return IPC_BITS;
}

static int mbox_q6ss_ipc_set_enabled(const struct device *dev, mbox_channel_id_t channel,
				     bool enabled)
{
	const struct mbox_q6ss_ipc_config *cfg = dev->config;

	if (channel >= cfg->num_rx) {
		return -EINVAL;
	}

	if (enabled) {
		irq_enable(cfg->irqs[channel]);
	} else {
		irq_disable(cfg->irqs[channel]);
	}

	return 0;
}

static void mbox_q6ss_ipc_isr(const void *arg)
{
	const struct mbox_q6ss_ipc_rx *rx = arg;

	/* Edge triggered, and the arch unmasks the line once we return */
	if (rx->cb != NULL) {
		rx->cb(rx->dev, rx->channel, rx->user_data, NULL);
	}
}

static int mbox_q6ss_ipc_init(const struct device *dev)
{
	const struct mbox_q6ss_ipc_config *cfg = dev->config;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	cfg->irq_config();

	return 0;
}

static DEVICE_API(mbox, mbox_q6ss_ipc_api) = {
	.send = mbox_q6ss_ipc_send,
	.register_callback = mbox_q6ss_ipc_register_callback,
	.mtu_get = mbox_q6ss_ipc_mtu_get,
	.max_channels_get = mbox_q6ss_ipc_max_channels_get,
	.set_enabled = mbox_q6ss_ipc_set_enabled,
};

#define MBOX_Q6SS_IPC_IRQN(i, n) DT_INST_IRQN_BY_IDX(n, i)

#define MBOX_Q6SS_IPC_RX(i, n)                                                                     \
	{                                                                                          \
		.dev = DEVICE_DT_INST_GET(n),                                                      \
		.channel = i,                                                                      \
	}

#define MBOX_Q6SS_IPC_IRQ_CONNECT(i, n)                                                            \
	IRQ_CONNECT(DT_INST_IRQN_BY_IDX(n, i), 0, mbox_q6ss_ipc_isr, &mbox_q6ss_ipc_rx_##n[i], 0)

#define MBOX_Q6SS_IPC_INIT(n)                                                                      \
	static struct mbox_q6ss_ipc_rx mbox_q6ss_ipc_rx_##n[] = {                                  \
		LISTIFY(DT_NUM_IRQS(DT_DRV_INST(n)), MBOX_Q6SS_IPC_RX, (,), n)                     \
	};                                                                                         \
                                                                                                   \
	static const unsigned int mbox_q6ss_ipc_irqs_##n[] = {                                     \
		LISTIFY(DT_NUM_IRQS(DT_DRV_INST(n)), MBOX_Q6SS_IPC_IRQN, (,), n)                   \
	};                                                                                         \
                                                                                                   \
	static void mbox_q6ss_ipc_irq_config_##n(void)                                             \
	{                                                                                          \
		LISTIFY(DT_NUM_IRQS(DT_DRV_INST(n)), MBOX_Q6SS_IPC_IRQ_CONNECT, (;), n);           \
	}                                                                                          \
                                                                                                   \
	static const struct mbox_q6ss_ipc_config mbox_q6ss_ipc_config_##n = {                      \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.irq_config = mbox_q6ss_ipc_irq_config_##n,                                        \
		.irqs = mbox_q6ss_ipc_irqs_##n,                                                    \
		.num_rx = ARRAY_SIZE(mbox_q6ss_ipc_irqs_##n),                                      \
	};                                                                                         \
                                                                                                   \
	static struct mbox_q6ss_ipc_data mbox_q6ss_ipc_data_##n = {                                \
		.rx = mbox_q6ss_ipc_rx_##n,                                                        \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, mbox_q6ss_ipc_init, NULL, &mbox_q6ss_ipc_data_##n,                \
			      &mbox_q6ss_ipc_config_##n, PRE_KERNEL_1, CONFIG_MBOX_INIT_PRIORITY,  \
			      &mbox_q6ss_ipc_api);

DT_INST_FOREACH_STATUS_OKAY(MBOX_Q6SS_IPC_INIT)
