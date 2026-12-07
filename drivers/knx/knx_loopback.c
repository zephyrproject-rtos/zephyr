/*
 * Copyright (c) 2026 Fabien Proriol
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_knx_loopback

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/knx/knx_l1.h>

LOG_MODULE_REGISTER(knx_loopback, CONFIG_KNX_PHY_LOG_LEVEL);

/* Shortest valid KNX frame: standard header (6) + TPCI/APCI (1) is 7 octets, FCS included. */
#define KNX_LOOPBACK_MIN_FRAME_LEN 7

struct knx_loopback_data {
	const struct knx_phy_callbacks *callbacks;
};

static int loopback_send_frame(const struct device *dev, const uint8_t *frame, uint16_t len)
{
	struct knx_loopback_data *data = dev->data;

	if (len < KNX_LOOPBACK_MIN_FRAME_LEN) {
		return -EMSGSIZE;
	}
	if (data->callbacks == NULL) {
		return -ENODEV;
	}

	LOG_HEXDUMP_DBG(frame, len, "LOOPBACK TX:");

	/* Replay the complete frame, FCS included: L2 validates both the length and
	 * the checksum against the last octet.
	 */
	data->callbacks->data_ind(dev, KNX_PH_IND_START_OF_FRAME, frame[0]);
	for (uint16_t i = 1; i < len; i++) {
		data->callbacks->data_ind(dev, KNX_PH_IND_INNER_FRAME_CHAR, frame[i]);
	}
	data->callbacks->data_ind(dev, KNX_PH_IND_END_OF_FRAME, 0);

	return 0;
}

static void loopback_reset_req(const struct device *dev)
{
	struct knx_loopback_data *data = dev->data;

	if (data->callbacks != NULL) {
		data->callbacks->reset_con(dev, KNX_PH_STATUS_OK);
	}
}

static void loopback_set_address_req(const struct device *dev, uint8_t addr_low,
				     uint8_t addr_high)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(addr_low);
	ARG_UNUSED(addr_high);
}

static void loopback_set_callbacks(const struct device *dev,
				   const struct knx_phy_callbacks *callbacks)
{
	struct knx_loopback_data *data = dev->data;

	data->callbacks = callbacks;
}

static DEVICE_API(knx_phy, knx_loopback_api) = {
	.reset_req = loopback_reset_req,
	.set_address_req = loopback_set_address_req,
	.send_frame = loopback_send_frame,
	.set_callbacks = loopback_set_callbacks,
};

#define KNX_LOOPBACK_INIT(inst)                                                                    \
	static struct knx_loopback_data knx_loopback_data_##inst;                                  \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, &knx_loopback_data_##inst, NULL, POST_KERNEL,      \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &knx_loopback_api);

DT_INST_FOREACH_STATUS_OKAY(KNX_LOOPBACK_INIT)
