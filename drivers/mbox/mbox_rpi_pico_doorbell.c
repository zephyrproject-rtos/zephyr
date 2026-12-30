/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/mbox.h>
#include <zephyr/irq.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/util.h>

/* pico-sdk includes */
#include <hardware/structs/sio.h>

#define DT_DRV_COMPAT raspberrypi_pico_doorbell

#define DOORBELL_MAX_CHANNELS 8U
#define DOORBELL_ALL_MASK     BIT_MASK(DOORBELL_MAX_CHANNELS)

#define doorbell_sio_hw ((sio_hw_t *)DT_REG_ADDR(DT_INST_PARENT(0)))

struct rpi_pico_doorbell_data {
	mbox_callback_t cb[DOORBELL_MAX_CHANNELS];
	void *user_data[DOORBELL_MAX_CHANNELS];
	uint32_t enabled_mask;
	uint32_t pending_mask;
	struct k_spinlock lock;
};

static inline bool is_channel_valid(mbox_channel_id_t channel)
{
	return channel < DOORBELL_MAX_CHANNELS;
}

static int rpi_pico_doorbell_send(const struct device *dev, mbox_channel_id_t channel,
				  const struct mbox_msg *msg)
{
	ARG_UNUSED(dev);

	if (msg != NULL) {
		return -EMSGSIZE;
	}

	if (!is_channel_valid(channel)) {
		return -EINVAL;
	}

	doorbell_sio_hw->doorbell_out_set = BIT(channel);

	return 0;
}

static int rpi_pico_doorbell_register_callback(const struct device *dev, mbox_channel_id_t channel,
					       mbox_callback_t cb, void *user_data)
{
	struct rpi_pico_doorbell_data *data = dev->data;
	k_spinlock_key_t key;

	if (!is_channel_valid(channel)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	data->cb[channel] = cb;
	data->user_data[channel] = (cb != NULL) ? user_data : NULL;
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int rpi_pico_doorbell_mtu_get(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static uint32_t rpi_pico_doorbell_max_channels_get(const struct device *dev)
{
	ARG_UNUSED(dev);

	return DOORBELL_MAX_CHANNELS;
}

static int rpi_pico_doorbell_set_enabled(const struct device *dev, mbox_channel_id_t channel,
					 bool enable)
{
	struct rpi_pico_doorbell_data *data = dev->data;
	k_spinlock_key_t key;

	if (!is_channel_valid(channel)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	if (((data->enabled_mask & BIT(channel)) != 0U) == enable) {
		k_spin_unlock(&data->lock, key);
		return -EALREADY;
	}

	if (enable) {
		data->enabled_mask |= BIT(channel);
		if ((data->pending_mask & BIT(channel)) != 0U) {
			data->pending_mask &= ~BIT(channel);
			/*
			 * Re-assert locally so pending signals latched while
			 * disabled are delivered from ISR context.
			 */
			doorbell_sio_hw->doorbell_in_set = BIT(channel);
		}
	} else {
		data->enabled_mask &= ~BIT(channel);
	}
	k_spin_unlock(&data->lock, key);

	return 0;
}

static void rpi_pico_doorbell_isr(const struct device *dev)
{
	struct rpi_pico_doorbell_data *data = dev->data;
	uint32_t raw = doorbell_sio_hw->doorbell_in_clr & DOORBELL_ALL_MASK;
	uint32_t active;
	k_spinlock_key_t key;

	/*
	 * Clear all hardware bits immediately to deassert the level-triggered
	 * IRQ, then latch rings on disabled channels in pending_mask.
	 */
	doorbell_sio_hw->doorbell_in_clr = raw;

	key = k_spin_lock(&data->lock);
	active = raw & data->enabled_mask;
	data->pending_mask |= raw & ~data->enabled_mask;
	k_spin_unlock(&data->lock, key);

	while (active != 0U) {
		mbox_channel_id_t ch = (mbox_channel_id_t)u32_count_trailing_zeros(active);

		active &= ~BIT(ch);

		if (data->cb[ch] != NULL) {
			data->cb[ch](dev, ch, data->user_data[ch], NULL);
		}
	}
}

static int rpi_pico_doorbell_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	/* Clear any stale pending doorbell bits */
	doorbell_sio_hw->doorbell_in_clr = DOORBELL_ALL_MASK;

	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), rpi_pico_doorbell_isr,
		    DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));

	return 0;
}

static DEVICE_API(mbox, rpi_pico_doorbell_driver_api) = {
	.send = rpi_pico_doorbell_send,
	.register_callback = rpi_pico_doorbell_register_callback,
	.mtu_get = rpi_pico_doorbell_mtu_get,
	.max_channels_get = rpi_pico_doorbell_max_channels_get,
	.set_enabled = rpi_pico_doorbell_set_enabled,
};

static struct rpi_pico_doorbell_data doorbell_data;

DEVICE_DT_INST_DEFINE(0, rpi_pico_doorbell_init, NULL, &doorbell_data, NULL, POST_KERNEL,
		      CONFIG_MBOX_INIT_PRIORITY, &rpi_pico_doorbell_driver_api);
