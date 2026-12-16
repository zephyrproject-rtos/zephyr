/*
 * Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Helpers shared by the transports of the "silabs,ncp" device. The including
 * file must have registered its log module.
 */

#ifndef ZEPHYR_DRIVERS_MFD_MFD_SILABS_NCP_H_
#define ZEPHYR_DRIVERS_MFD_MFD_SILABS_NCP_H_

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mfd/silabs_ncp.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "sl_cpc.h"
#include "sl_cpc_bus.h"
#include "sl_cpc_config.h"
#include "sli_cpc_bus.h"
#include "sli_cpc_drv.h"
#include "sli_cpc_frame.h"
#include "sli_cpc_frame_list.h"
#include "sli_cpc_hdr.h"
#include "sli_cpc_memory.h"

/* Wake line of the co-processor, driven by the host (device-wake-gpios) */
struct mfd_silabs_ncp_wake_config {
	/* Unset (NULL port) when the device has no wake line */
	struct gpio_dt_spec gpio;
	/* Time between the assertion of the line and the first frame */
	uint32_t delay_us;
	/* Time the line stays asserted after the last frame */
	uint32_t hold_us;
};

/* Initializer of the wake configuration of a "silabs,ncp" instance */
#define MFD_SILABS_NCP_WAKE_CONFIG_INST(inst)                                                      \
	{                                                                                          \
		.gpio = GPIO_DT_SPEC_INST_GET_OR(inst, device_wake_gpios, {0}),                    \
		.delay_us = DT_INST_PROP(inst, device_wake_delay_us),                              \
		.hold_us = DT_INST_PROP(inst, device_wake_hold_us),                                \
	}

/*
 * State of the wake line. Without a wake line, the co-processor is always
 * awake. The transports only touch the state from their work queue, where the
 * wake work also runs, so it needs no lock.
 */
enum mfd_silabs_ncp_wake_state {
	/* The line is released, the co-processor may sleep */
	MFD_SILABS_NCP_WAKE_RELEASED,
	/* The line is asserted, the wake delay runs */
	MFD_SILABS_NCP_WAKE_WAKING,
	/* The line is asserted, the co-processor is awake */
	MFD_SILABS_NCP_WAKE_AWAKE,
};

/*
 * Data shared by the transports. Must be the first member of the data of every
 * transport, so that the common data is at the start of the device data.
 */
struct mfd_silabs_ncp_transport {
	struct mfd_silabs_ncp_data common;
	const struct device *dev;
	/* Runs the transport on the work queue of the device */
	struct k_work_delayable work;
	/* The CPC bus is started */
	bool running;
	/* Frames submitted by the core, waiting for transmission */
	sli_cpc_frame_list_t tx_queue;
	/* Frames sent on the wire, waiting to be handed back to the core */
	sli_cpc_frame_list_t tx_done;
	/* Pre-allocated RX frames */
	sli_cpc_frame_list_t rx_free;
	/* Received frames, waiting to be read by the core */
	sli_cpc_frame_list_t rx_pending;
	/* Wake line of the co-processor */
	const struct mfd_silabs_ncp_wake_config *wake;
	enum mfd_silabs_ncp_wake_state wake_state;
	/* Ends the wake delay, then the hold time after the last transmission */
	struct k_work_delayable wake_work;
};

/*
 * Initialize the shared data of a "silabs,ncp" device and start its work
 * queue, with the given work handler. Called by the transports at the
 * beginning of their device initialization, before anything can schedule
 * work.
 */
static inline int mfd_silabs_ncp_common_init(const struct device *dev,
					     struct mfd_silabs_ncp_transport *xport,
					     k_work_handler_t handler)
{
	const struct k_work_queue_config cfg = {
		.name = dev->name,
	};

	xport->dev = dev;
	sli_cpc_frame_list_init(&xport->tx_queue);
	sli_cpc_frame_list_init(&xport->tx_done);
	sli_cpc_frame_list_init(&xport->rx_free);
	sli_cpc_frame_list_init(&xport->rx_pending);
	k_work_init_delayable(&xport->work, handler);
	k_work_queue_init(&xport->common.wq);
	k_work_queue_start(&xport->common.wq, xport->common.wq_stack,
			   K_KERNEL_STACK_SIZEOF(xport->common.wq_stack),
			   K_PRIO_COOP(CONFIG_MFD_SILABS_NCP_WQ_PRIORITY), &cfg);

	return 0;
}

/* Run the transport after the given delay, replacing a pending delay */
static inline int mfd_silabs_ncp_reschedule(struct mfd_silabs_ncp_transport *xport,
					    k_timeout_t delay)
{
	return mfd_silabs_ncp_wq_reschedule(xport->dev, &xport->work, delay);
}

/* Run the transport after the given delay, unless a run is already pending */
static inline int mfd_silabs_ncp_schedule(struct mfd_silabs_ncp_transport *xport,
					  k_timeout_t delay)
{
	return mfd_silabs_ncp_wq_schedule(xport->dev, &xport->work, delay);
}

/* Run the transport as soon as possible */
static inline void mfd_silabs_ncp_wakeup(struct mfd_silabs_ncp_transport *xport)
{
	mfd_silabs_ncp_reschedule(xport, K_NO_WAIT);
}

/*
 * End of the wake delay: run the transport, which has frames to send. End of
 * the hold time: the transport had nothing left to send, let the co-processor
 * sleep. A transmission in between cancelled this work.
 */
static inline void mfd_silabs_ncp_wake_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct mfd_silabs_ncp_transport *xport =
		CONTAINER_OF(dwork, struct mfd_silabs_ncp_transport, wake_work);

	switch (xport->wake_state) {
	case MFD_SILABS_NCP_WAKE_WAKING:
		LOG_DBG("%s: co-processor awake", xport->dev->name);
		xport->wake_state = MFD_SILABS_NCP_WAKE_AWAKE;
		mfd_silabs_ncp_wakeup(xport);
		break;
	case MFD_SILABS_NCP_WAKE_AWAKE:
		LOG_DBG("%s: co-processor may sleep", xport->dev->name);
		gpio_pin_set_dt(&xport->wake->gpio, 0);
		xport->wake_state = MFD_SILABS_NCP_WAKE_RELEASED;
		break;
	default:
		break;
	}
}

/*
 * Take the wake line of the co-processor and keep it asserted. Called by the
 * transports before they reset or enumerate the co-processor.
 */
static inline int mfd_silabs_ncp_wake_init(struct mfd_silabs_ncp_transport *xport,
					   const struct mfd_silabs_ncp_wake_config *cfg)
{
	xport->wake = cfg;
	xport->wake_state = MFD_SILABS_NCP_WAKE_AWAKE;
	k_work_init_delayable(&xport->wake_work, mfd_silabs_ncp_wake_work_handler);
	if (!cfg->gpio.port) {
		return 0;
	}

	return gpio_pin_configure_dt(&cfg->gpio, GPIO_OUTPUT_ACTIVE);
}

/*
 * The transport has frames to send. Returns true when the co-processor is
 * awake. Otherwise, asserts the wake line if needed and returns false: the
 * transport runs again when the wake delay elapsed.
 */
static inline bool mfd_silabs_ncp_wake_ready(struct mfd_silabs_ncp_transport *xport)
{
	const struct mfd_silabs_ncp_wake_config *cfg = xport->wake;

	if (!cfg->gpio.port) {
		return true;
	}
	switch (xport->wake_state) {
	case MFD_SILABS_NCP_WAKE_AWAKE:
		/* Keep the line until the next idle period */
		k_work_cancel_delayable(&xport->wake_work);
		return true;
	case MFD_SILABS_NCP_WAKE_WAKING:
		return false;
	default:
		LOG_DBG("%s: waking the co-processor up", xport->dev->name);
		gpio_pin_set_dt(&cfg->gpio, 1);
		if (cfg->delay_us == 0) {
			xport->wake_state = MFD_SILABS_NCP_WAKE_AWAKE;
			return true;
		}
		xport->wake_state = MFD_SILABS_NCP_WAKE_WAKING;
		mfd_silabs_ncp_wq_schedule(xport->dev, &xport->wake_work, K_USEC(cfg->delay_us));
		return false;
	}
}

/*
 * The transport has nothing left to send. Lets the co-processor sleep once
 * the hold time elapsed, unless something is sent in between. Idempotent:
 * does not extend a hold time already running.
 */
static inline void mfd_silabs_ncp_wake_idle(struct mfd_silabs_ncp_transport *xport)
{
	if (!xport->wake->gpio.port || xport->wake_state != MFD_SILABS_NCP_WAKE_AWAKE) {
		return;
	}
	mfd_silabs_ncp_wq_schedule(xport->dev, &xport->wake_work, K_USEC(xport->wake->hold_us));
}

/*
 * The bus stops: keep the co-processor awake, so that it answers a new
 * initialization. Called by the transports from their deinit operation,
 * outside of the work queue.
 */
static inline void mfd_silabs_ncp_wake_stop(struct mfd_silabs_ncp_transport *xport)
{
	if (!xport->wake->gpio.port) {
		return;
	}
	k_work_cancel_delayable_sync(&xport->wake_work, &(struct k_work_sync){});
	gpio_pin_set_dt(&xport->wake->gpio, 1);
	xport->wake_state = MFD_SILABS_NCP_WAKE_AWAKE;
}

/*
 * Give the wake line of the co-processor up. Called by the transports when
 * their initialization fails after mfd_silabs_ncp_wake_init(): a device that
 * never runs must not hold the line, which another transport may share.
 */
static inline void mfd_silabs_ncp_wake_deinit(struct mfd_silabs_ncp_transport *xport)
{
	if (!xport->wake->gpio.port) {
		return;
	}
	k_work_cancel_delayable_sync(&xport->wake_work, &(struct k_work_sync){});
	gpio_pin_set_dt(&xport->wake->gpio, 0);
	xport->wake_state = MFD_SILABS_NCP_WAKE_RELEASED;
}

/*
 * Initialize and start the CPC bus of a "silabs,ncp" device with the given
 * driver operations. Called by the transports at the end of their device
 * initialization.
 */
static inline int mfd_silabs_ncp_bus_start(const struct device *dev, const sli_cpc_drv_ops_t *ops)
{
	sl_cpc_bus_t *bus = mfd_silabs_ncp_cpc_bus(dev);
	const sl_cpc_bus_config_t cfg = {
		.is_secondary = false,
		.rx_frame_pool_count = CONFIG_MFD_SILABS_NCP_RX_FRAME_POOL_COUNT,
		.tx_frame_pool_count = CONFIG_MFD_SILABS_NCP_TX_FRAME_POOL_COUNT,
	};
	int status;

	status = sli_cpc_bus_init(bus, &cfg, ops);
	if (status) {
		LOG_ERR("%s: CPC bus init failed: %d", dev->name, status);
		return -EIO;
	}

	status = sl_cpc_bus_start(bus);
	if (status) {
		LOG_ERR("%s: CPC bus start failed: %d", dev->name, status);
		sli_cpc_bus_deinit(bus);
		return -EIO;
	}

	return 0;
}

/*
 * Drop a RX frame after sli_cpc_alloc_rx_payload() was attempted on it: give
 * the payload chain back to the endpoint, release the endpoint reference and
 * free the frame. The core then calls on_rx_frame_free().
 */
static inline void mfd_silabs_ncp_drop_rx_frame(sl_cpc_frame_t *frame)
{
	if (frame->ep && frame->payload) {
		sli_cpc_buffer_chain_release(&frame->ep->rx_buffer_queue, frame->payload,
					     frame->ep->mtu);
		frame->payload = NULL;
	}
	sli_cpc_frame_put_ref(&frame);
}

/* Copy a contiguous buffer into a payload chain */
static inline void mfd_silabs_ncp_copy_to_chain(sl_cpc_buf_t *payload, const uint8_t *src,
						uint16_t len)
{
	sl_cpc_buf_t *buf = payload;

	while (buf && len > 0) {
		uint16_t chunk = MIN(buf->len, len);

		memcpy(buf->ptr, src, chunk);
		src += chunk;
		len -= chunk;
		buf = (sl_cpc_buf_t *)buf->node.node;
	}
}

/* Copy a payload chain into a contiguous buffer */
static inline void mfd_silabs_ncp_copy_from_chain(uint8_t *dst, const sl_cpc_buf_t *payload,
						  uint16_t len)
{
	const sl_cpc_buf_t *buf = payload;

	while (buf && len > 0) {
		uint16_t chunk = MIN(buf->len, len);

		memcpy(dst, buf->ptr, chunk);
		dst += chunk;
		len -= chunk;
		buf = (const sl_cpc_buf_t *)buf->node.node;
	}
}

#endif /* ZEPHYR_DRIVERS_MFD_MFD_SILABS_NCP_H_ */
