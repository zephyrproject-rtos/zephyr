/*
 * Copyright (c) 2026 Hamza Bahri
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file  uhc_stm32.c
 * @brief STM32 USB host controller (UHC) driver for the USB_DRD_FS IP.
 *
 * Bus level: init() powers and initializes the HAL HCD, enable() starts it
 * and unmasks the IRQ, and the HAL connect/disconnect/port-enabled callbacks
 * are translated into UHC events (connect/disconnect debounced).
 *
 * Transfer engine: event driven, one transfer in flight per host channel.
 * ep_enqueue() appends a transfer and wakes the worker thread, which starts
 * every queued transfer whose channel is free. Completions arrive through
 * HAL_HCD_HC_NotifyURBChange_Callback() as per-channel event bits; the
 * thread then advances the transfer (next control stage, NAK retry, or
 * completion). Control transfers own the fixed EP0 channel pair and are
 * serialised; bulk and interrupt endpoints keep a channel of their own while
 * the device is attached, so the HAL data-toggle state persists across
 * transfers. Isochronous endpoints are not supported (-ENOTSUP).
 */

#include <soc.h>
#include <stm32cube_hal.h>
#include <string.h>
#include <stm32_usb_common.h>
#include <zephyr/kernel.h>
#include <zephyr/irq.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/drivers/pinctrl.h>
#include <zephyr/drivers/clock_control/stm32_clock_control.h>
#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/usb/usb_ch9.h>

#include "uhc_common.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(uhc_stm32, CONFIG_UHC_DRIVER_LOG_LEVEL);

#define DT_DRV_COMPAT st_stm32_usb_drd

/*
 * ch_num 0/1 are reserved by the HAL for control transfers.
 * Values starting from 2 can be used for any other endpoint.
 *
 * Each of the num-bidir-endpoints channel registers holds an OUT and an IN
 * physical channel; HAL_HCD_HC_Init() binds a ch_num to a free one. Its
 * check for pairing the IN and OUT halves of one endpoint in a register
 * never matches (the endpoint number is compared unshifted), so each data
 * ch_num occupies a whole register.
 */
#define UHC_STM32_CTRL_OUT_CHNUM  0U
#define UHC_STM32_CTRL_IN_CHNUM   1U
#define UHC_STM32_FIRST_APP_CHNUM 2U

/* Size of the HAL ch_num table (HCD_HandleTypeDef.hc[]). */
#define UHC_STM32_MAX_NUM_CHANNELS 16U

/* HAL_HCD_HC_SubmitRequest() token and direction arguments. */
#define HC_TOKEN_SETUP 0U
#define HC_TOKEN_DATA  1U
#define HC_DIR_OUT     0U
#define HC_DIR_IN      1U

/* Worker thread event bits: one per channel, plus queue and port events. */
#define UHC_STM32_EVT_CH(ch_num) BIT(ch_num)
#define UHC_STM32_EVT_XFER       BIT(UHC_STM32_MAX_NUM_CHANNELS)
#define UHC_STM32_EVT_CONN       BIT(UHC_STM32_MAX_NUM_CHANNELS + 1U)
#define UHC_STM32_EVT_SUSPEND    BIT(UHC_STM32_MAX_NUM_CHANNELS + 2U)
#define UHC_STM32_EVT_RESUME     BIT(UHC_STM32_MAX_NUM_CHANNELS + 3U)

/* Delay before re-sending a transaction the device NAKed (OUT) or that hit a
 * recoverable error; interrupt IN polls use the endpoint's bInterval instead.
 */
#define UHC_STM32_NAK_RETRY K_MSEC(1)

/* Post-reset recovery: USB 2.0 (9.2.6.2) grants the device 10 ms after reset
 * before it must respond; the ST reference host waits 100 ms. The host stack
 * enumerates immediately after bus_reset() returns, so the wait lives here.
 * A transaction sent too early gets no handshake, which the DRD IP reports
 * only via ISTR_ERR (no URB state change) -- i.e. a silent timeout.
 */
#define UHC_STM32_RESET_RECOVERY K_MSEC(100)

/* Largest wMaxPacketSize of a full-speed bulk or interrupt endpoint. */
#define UHC_STM32_FS_MAX_MPS 64U

struct uhc_stm32_chan {
	/* Transfer in flight, NULL when idle */
	struct uhc_transfer *xfer;

	/* Delayed resubmit after NAK */
	struct k_timer retry_timer;

	/* Bytes of the OUT transfer in flight already ACKed by the device */
	uint16_t out_offset;

	/* Index of this channel in uhc_stm32_data.ch[] */
	uint8_t idx;

	/* Endpoint bound to this channel (data channels) */
	uint8_t ep;

	/* Next channel event resubmits instead of completing */
	bool retry;
};

/* Per-instance mutable state. The HAL handle is embedded so we can recover
 * the driver state from a HAL callback via CONTAINER_OF.
 */
struct uhc_stm32_data {
	HCD_HandleTypeDef hcd;
	const struct device *dev;
	struct k_thread thread;

	/* Channel completions, queue and port events */
	struct k_event events;

	/* Connect/disconnect debounce */
	struct k_timer conn_timer;

	/* Per-channel metadata */
	struct uhc_stm32_chan ch[UHC_STM32_MAX_NUM_CHANNELS];

	/* Data channels opened by HAL_HCD_HC_Init(); their toggle state is live.
	 * Only accessed with the driver lock held.
	 */
	uint32_t used_channels;

	/* Disconnect edge not yet reported to the host stack */
	atomic_t removal_pending;

	/* Bus suspended by bus_suspend() and not resumed since */
	bool suspended;

	/* Number of usable ch_num values */
	uint8_t num_channels;

	/* EP0 channel running the current control stage */
	uint8_t ctrl_ch;
};

/* Per-instance constant configuration. */
struct uhc_stm32_config {
	HCD_TypeDef *base;
	const struct pinctrl_dev_config *pcfg;
	const struct stm32_pclken *pclken;
	size_t num_clocks;
	k_thread_stack_t *stack;
	size_t stack_size;
	void (*irq_connect)(void);
	unsigned int irqn;
	uint8_t num_bidir_eps;
};

#define hhcd2data(hhcd) CONTAINER_OF(hhcd, struct uhc_stm32_data, hcd)

/*
 * ---- Clock --------------------------------------------------------------
 */

static int uhc_stm32_clock_enable(const struct device *dev)
{
	const struct uhc_stm32_config *cfg = dev->config;
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);
	int ret;

	if (!device_is_ready(clk)) {
		LOG_ERR("clock control device not ready");
		return -ENODEV;
	}

	if (cfg->num_clocks > 1U) {
		ret = clock_control_configure(clk, (clock_control_subsys_t)&cfg->pclken[1], NULL);
		if (ret != 0) {
			LOG_ERR("Could not select USB domain clock");
			return -EIO;
		}
	}

	if (clock_control_on(clk, (clock_control_subsys_t)&cfg->pclken[0]) != 0) {
		LOG_ERR("Unable to enable USB clock");
		return -EIO;
	}

	return 0;
}

static int uhc_stm32_clock_disable(const struct device *dev)
{
	const struct uhc_stm32_config *cfg = dev->config;
	const struct device *const clk = DEVICE_DT_GET(STM32_CLOCK_CONTROL_NODE);

	if (clock_control_off(clk, (clock_control_subsys_t)&cfg->pclken[0]) != 0) {
		LOG_ERR("Unable to disable USB clock");
		return -EIO;
	}

	return 0;
}

/*
 * ---- HAL callbacks (HAL -> us), run in ISR context ----------------------
 *
 * uhc_submit_event() forwards to the host stack, whose callback only does a
 * k_msgq_put(K_NO_WAIT), so calling it from the ISR is safe.
 *
 * Connect/disconnect are debounced: the line bounces on plug events, so we
 * only act once it has been stable for the debounce delay. A disconnect
 * inside that window is still reported before the reconnect.
 */

static void uhc_stm32_conn_timer_expired(struct k_timer *timer)
{
	struct uhc_stm32_data *priv = CONTAINER_OF(timer, struct uhc_stm32_data, conn_timer);

	k_event_post(&priv->events, UHC_STM32_EVT_CONN);
}

/* Unarms all channels manually, as must be done on disconnect. */
static void uhc_stm32_halt_phy_channels(struct uhc_stm32_data *priv)
{
	for (uint8_t phy = 0U; phy < priv->hcd.Init.Host_channels; phy++) {
		(void)USB_HC_IN_Halt(priv->hcd.Instance, phy);
		(void)USB_HC_OUT_Halt(priv->hcd.Instance, phy);
	}
}

void HAL_HCD_Connect_Callback(HCD_HandleTypeDef *hhcd)
{
	struct uhc_stm32_data *priv = hhcd2data(hhcd);

	k_timer_start(&priv->conn_timer, K_MSEC(CONFIG_UHC_STM32_DEBOUNCE_DELAY_MS), K_NO_WAIT);
}

void HAL_HCD_Disconnect_Callback(HCD_HandleTypeDef *hhcd)
{
	struct uhc_stm32_data *priv = hhcd2data(hhcd);

	uhc_stm32_halt_phy_channels(priv);
	atomic_set(&priv->removal_pending, 1);
	k_timer_start(&priv->conn_timer, K_MSEC(CONFIG_UHC_STM32_DEBOUNCE_DELAY_MS), K_NO_WAIT);
}

void HAL_HCD_PortEnabled_Callback(HCD_HandleTypeDef *hhcd)
{
	struct uhc_stm32_data *priv = hhcd2data(hhcd);

	/* Fires on the first SOF after reset: proof SOF generation is running. */
	LOG_INF("port enabled, SOF active");
	uhc_submit_event(priv->dev, UHC_EVT_RESETED, 0);
}

void HAL_HCD_HC_NotifyURBChange_Callback(HCD_HandleTypeDef *hhcd, uint8_t chnum,
					 HCD_URBStateTypeDef urb_state)
{
	struct uhc_stm32_data *priv = hhcd2data(hhcd);

	LOG_DBG("URB cb ch%u state%u", chnum, urb_state);

	/* chnum 0xff: the ISR could not map the physical channel back to a
	 * ch_num (HAL bookkeeping lost); nothing we can attribute it to.
	 */
	if (chnum >= priv->num_channels) {
		LOG_WRN("URB event on unmapped channel (state %u)", urb_state);
		return;
	}

	k_event_post(&priv->events, UHC_STM32_EVT_CH(chnum));
}

/* Delayed NAK/interrupt-poll retry: hand the channel back to the thread. */
static void uhc_stm32_retry_timer_expired(struct k_timer *timer)
{
	struct uhc_stm32_chan *chan = CONTAINER_OF(timer, struct uhc_stm32_chan, retry_timer);
	struct uhc_stm32_data *priv = CONTAINER_OF(chan, struct uhc_stm32_data, ch[chan->idx]);

	k_event_post(&priv->events, UHC_STM32_EVT_CH(chan->idx));
}

/*
 * ---- Transfer engine ----------------------------------------------------
 *
 * All functions below run in the worker thread with the driver lock held,
 * except where noted. They never block on the bus.
 */

static uint8_t uhc_stm32_zephyr_to_hal_speed(enum usb_device_speed speed)
{
	if (speed == USB_SPEED_SPEED_LS) {
		return HCD_DEVICE_SPEED_LOW;
	}

	return HCD_DEVICE_SPEED_FULL;
}

static uint8_t uhc_stm32_zephyr_to_hal_ep_type(uint8_t type)
{
	switch (type) {
	case USB_EP_TYPE_CONTROL:
		return EP_TYPE_CTRL;
	case USB_EP_TYPE_INTERRUPT:
		return EP_TYPE_INTR;
	case USB_EP_TYPE_ISO:
		return EP_TYPE_ISOC;
	default:
		return EP_TYPE_BULK;
	}
}

/* Open (or re-open) a host channel. */
static int uhc_stm32_ch_open(struct uhc_stm32_data *priv, uint8_t ch_num, uint8_t epaddr,
			     uint8_t dev_addr, enum usb_device_speed speed, uint8_t type,
			     uint16_t mps)
{
	if (HAL_HCD_HC_Init(&priv->hcd, ch_num, epaddr, dev_addr,
			    uhc_stm32_zephyr_to_hal_speed(speed),
			    uhc_stm32_zephyr_to_hal_ep_type(type), mps) != HAL_OK) {
		LOG_ERR("no free host channel for ep 0x%02x", epaddr);
		return -ENOMEM;
	}

	return 0;
}

/* Drop a channel's endpoint binding and fail its transfer, if any. */
static void uhc_stm32_ch_release(const struct device *dev, uint8_t ch_num)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_stm32_chan *chan = &priv->ch[ch_num];
	struct uhc_transfer *xfer = chan->xfer;

	k_timer_stop(&chan->retry_timer);
	chan->retry = false;
	chan->ep = 0U;
	chan->xfer = NULL;
	priv->used_channels &= ~BIT(ch_num);

	if (xfer != NULL) {
		uhc_xfer_return(dev, xfer, -ECONNRESET);
	}
}

/* Start one transaction on a channel; the result arrives later as a channel
 * event. The HAL handles multi-packet transfers itself.
 */
static int uhc_stm32_submit(struct uhc_stm32_data *priv, uint8_t ch_num, uint8_t dir,
			    uint8_t ep_type, uint8_t token, uint8_t *buf, uint16_t len)
{
	if (HAL_HCD_HC_SubmitRequest(&priv->hcd, ch_num, dir, ep_type, token, buf, len, 0) !=
	    HAL_OK) {
		return -EIO;
	}

	return 0;
}

/* Re-send after the delay. An OUT transfer continues after the packets the
 * device already ACKed: the HAL counts them in xfer_count, which the next
 * HAL_HCD_HC_SubmitRequest() resets.
 */
static void uhc_stm32_ch_schedule_retry(struct uhc_stm32_data *priv, uint8_t ch_num, bool is_in,
					k_timeout_t delay)
{
	struct uhc_stm32_chan *chan = &priv->ch[ch_num];

	if (!is_in) {
		chan->out_offset += (uint16_t)HAL_HCD_HC_GetXferCount(&priv->hcd, ch_num);
	}

	chan->retry = true;
	k_timer_start(&chan->retry_timer, delay, K_NO_WAIT);
}

/* Whether a URB_NOTREADY on this channel needs a software resubmit.
 *
 * On the DRD the hardware keeps a channel armed after a NAK or a recoverable
 * transaction error and retries by itself (which is how the HAL can count up
 * to 3 errors without help), with two exceptions where the HAL disables the
 * channel and software must re-send: an OUT NAK, and an interrupt-IN NAK.
 *
 * Only in those two cases is hc->state stable enough to read: a control or
 * bulk IN reports NOTREADY on a NAK and then keeps going, so by the time the
 * thread looks, hc->state may already reflect a later packet of the SAME
 * transfer -- resubmitting there restarts the HAL byte count mid-transfer
 * and corrupts the data (seen as "Configuration descriptor read mismatch").
 */
static bool uhc_stm32_needs_resubmit(struct uhc_stm32_data *priv, uint8_t ch_num, bool is_in)
{
	const USB_DRD_HCTypeDef *hc = &priv->hcd.hc[ch_num];

	if (is_in && hc->ep_type != EP_TYPE_INTR) {
		return false;
	}

	return hc->state == HC_NAK;
}

static bool uhc_stm32_xfer_is_active(struct uhc_stm32_data *priv, const struct uhc_transfer *xfer)
{
	for (uint8_t ch_num = 0U; ch_num < priv->num_channels; ch_num++) {
		if (priv->ch[ch_num].xfer == xfer) {
			return true;
		}
	}

	return false;
}

/*
 * ---- Control transfers (EP0 channel pair, one at a time) ----------------
 */

/* Submit the transaction for the transfer's current stage and remember which
 * EP0 channel it runs on. The status stage runs opposite to the data stage
 * and IN when there was no data stage.
 */
static int uhc_stm32_ctrl_submit_stage(struct uhc_stm32_data *priv, struct uhc_transfer *xfer)
{
	const struct usb_setup_packet *setup = (const void *)xfer->setup_pkt;
	const bool data_in = usb_reqtype_is_to_host(setup);
	struct uhc_stm32_chan *out_chan = &priv->ch[UHC_STM32_CTRL_OUT_CHNUM];

	switch (xfer->stage) {
	case UHC_CONTROL_STAGE_SETUP:
		priv->ctrl_ch = UHC_STM32_CTRL_OUT_CHNUM;
		return uhc_stm32_submit(priv, UHC_STM32_CTRL_OUT_CHNUM, HC_DIR_OUT, EP_TYPE_CTRL,
					HC_TOKEN_SETUP, xfer->setup_pkt,
					sizeof(struct usb_setup_packet));
	case UHC_CONTROL_STAGE_DATA:
		if (data_in) {
			/* Ask for wLength exactly: asking for more never ends a
			 * full-length reply that has no short packet.
			 */
			priv->ctrl_ch = UHC_STM32_CTRL_IN_CHNUM;
			return uhc_stm32_submit(priv, UHC_STM32_CTRL_IN_CHNUM, HC_DIR_IN,
						EP_TYPE_CTRL, HC_TOKEN_DATA,
						net_buf_tail(xfer->buf),
						sys_le16_to_cpu(setup->wLength));
		}

		priv->ctrl_ch = UHC_STM32_CTRL_OUT_CHNUM;
		return uhc_stm32_submit(priv, UHC_STM32_CTRL_OUT_CHNUM, HC_DIR_OUT, EP_TYPE_CTRL,
					HC_TOKEN_DATA, xfer->buf->data + out_chan->out_offset,
					xfer->buf->len - out_chan->out_offset);
	case UHC_CONTROL_STAGE_STATUS:
	default:
		if (xfer->buf != NULL && data_in) {
			priv->ctrl_ch = UHC_STM32_CTRL_OUT_CHNUM;
			return uhc_stm32_submit(priv, UHC_STM32_CTRL_OUT_CHNUM, HC_DIR_OUT,
						EP_TYPE_CTRL, HC_TOKEN_DATA, NULL, 0);
		}

		priv->ctrl_ch = UHC_STM32_CTRL_IN_CHNUM;
		return uhc_stm32_submit(priv, UHC_STM32_CTRL_IN_CHNUM, HC_DIR_IN, EP_TYPE_CTRL,
					HC_TOKEN_DATA, NULL, 0);
	}
}

static void uhc_stm32_ctrl_finish(const struct device *dev, int err)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_stm32_chan *out_chan = &priv->ch[UHC_STM32_CTRL_OUT_CHNUM];
	struct uhc_stm32_chan *in_chan = &priv->ch[UHC_STM32_CTRL_IN_CHNUM];
	struct uhc_transfer *xfer = out_chan->xfer;

	out_chan->xfer = NULL;
	out_chan->retry = false;
	in_chan->retry = false;
	uhc_xfer_return(dev, xfer, err);
}

/* The control transfer in flight is tracked on the OUT channel. */
static int uhc_stm32_ctrl_start(const struct device *dev, struct uhc_transfer *xfer)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_stm32_chan *chan = &priv->ch[UHC_STM32_CTRL_OUT_CHNUM];
	const uint8_t addr = xfer->udev->addr;
	const enum usb_device_speed speed = xfer->udev->speed;
	int err;

	if (chan->xfer != NULL) {
		return -EBUSY;
	}

	/* EP0 channels must be re-initialized before each transfer to ensure the
	 * device address and bMaxPacketSize0 are correct, as well as to reset
	 * the HAL bookkeeping. Order matters here: the HAL expects the IN EP0
	 * to be opened before the OUT EP0.
	 */
	err = uhc_stm32_ch_open(priv, UHC_STM32_CTRL_IN_CHNUM, USB_EP_DIR_IN, addr, speed,
				USB_EP_TYPE_CONTROL, xfer->mps);
	if (err != 0) {
		return err;
	}

	err = uhc_stm32_ch_open(priv, UHC_STM32_CTRL_OUT_CHNUM, USB_EP_DIR_OUT, addr, speed,
				USB_EP_TYPE_CONTROL, xfer->mps);
	if (err != 0) {
		return err;
	}

	xfer->stage = UHC_CONTROL_STAGE_SETUP;
	chan->out_offset = 0U;
	chan->xfer = xfer;

	err = uhc_stm32_ctrl_submit_stage(priv, xfer);
	if (err != 0) {
		chan->xfer = NULL;
	}

	return err;
}

/* Channel event on one of the EP0 channels: advance the control transfer. */
static void uhc_stm32_ctrl_handle_event(const struct device *dev, uint8_t ch_num)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_stm32_chan *out_chan = &priv->ch[UHC_STM32_CTRL_OUT_CHNUM];
	struct uhc_transfer *xfer = out_chan->xfer;
	const bool is_in = (ch_num == UHC_STM32_CTRL_IN_CHNUM);
	HCD_URBStateTypeDef urb_state;
	int err;

	urb_state = HAL_HCD_HC_GetURBState(&priv->hcd, ch_num);
	switch (urb_state) {
	case URB_IDLE:
		return;
	case URB_NOTREADY:
		if (uhc_stm32_needs_resubmit(priv, ch_num, is_in)) {
			uhc_stm32_ch_schedule_retry(priv, ch_num, is_in, UHC_STM32_NAK_RETRY);
		}
		return;
	case URB_DONE:
		break;
	case URB_STALL:
		LOG_DBG("control STALL, stage %u", xfer->stage);
		uhc_stm32_ctrl_finish(dev, -EPIPE);
		return;
	default:
		LOG_ERR("control error ch%u stage%u urb%u ErrCnt%u", ch_num, xfer->stage, urb_state,
			priv->hcd.hc[ch_num].ErrCnt);
		uhc_stm32_ctrl_finish(dev, -EIO);
		return;
	}

	switch (xfer->stage) {
	case UHC_CONTROL_STAGE_SETUP:
		if (xfer->buf != NULL) {
			xfer->stage = UHC_CONTROL_STAGE_DATA;
			break;
		}

		if (xfer->no_status) {
			uhc_stm32_ctrl_finish(dev, 0);
			return;
		}

		xfer->stage = UHC_CONTROL_STAGE_STATUS;
		break;
	case UHC_CONTROL_STAGE_DATA:
		if (is_in) {
			net_buf_add(xfer->buf, MIN(HAL_HCD_HC_GetXferCount(&priv->hcd, ch_num),
						   net_buf_tailroom(xfer->buf)));
		}

		if (xfer->no_status) {
			uhc_stm32_ctrl_finish(dev, 0);
			return;
		}

		xfer->stage = UHC_CONTROL_STAGE_STATUS;
		break;
	case UHC_CONTROL_STAGE_STATUS:
	default:
		uhc_stm32_ctrl_finish(dev, 0);
		return;
	}

	out_chan->out_offset = 0U;
	err = uhc_stm32_ctrl_submit_stage(priv, xfer);
	if (err != 0) {
		uhc_stm32_ctrl_finish(dev, err);
	}
}

/*
 * ---- Bulk and interrupt transfers (one channel per endpoint) ------------
 */

/* Find the channel bound to xfer->ep, allocating a free one on first use.
 * The channel stays open until the device is removed or the bus is reset,
 * because the device's endpoint toggle keeps advancing across transfers:
 * reopening at DATA0 between two transfers would desynchronize it.
 */
static int uhc_stm32_allocate_data_channel(struct uhc_stm32_data *priv, struct uhc_transfer *xfer)
{
	for (uint8_t ch_num = UHC_STM32_FIRST_APP_CHNUM; ch_num < priv->num_channels; ch_num++) {
		if ((priv->used_channels & BIT(ch_num)) != 0U && priv->ch[ch_num].ep == xfer->ep) {
			return ch_num;
		}
	}

	if (xfer->mps == 0U || xfer->mps > UHC_STM32_FS_MAX_MPS) {
		LOG_ERR("Invalid MPS %u for ep 0x%02x", xfer->mps, xfer->ep);
		return -EINVAL;
	}

	for (uint8_t ch_num = UHC_STM32_FIRST_APP_CHNUM; ch_num < priv->num_channels; ch_num++) {
		int err;

		if ((priv->used_channels & BIT(ch_num)) != 0U) {
			continue;
		}

		err = uhc_stm32_ch_open(priv, ch_num, xfer->ep, xfer->udev->addr, xfer->udev->speed,
					xfer->type, xfer->mps);
		if (err != 0) {
			return err;
		}

		/* HC_Init keeps the toggles of the channel's previous owner. */
		priv->hcd.hc[ch_num].toggle_in = 0U;
		priv->hcd.hc[ch_num].toggle_out = 0U;
		priv->used_channels |= BIT(ch_num);
		priv->ch[ch_num].ep = xfer->ep;
		return ch_num;
	}

	return -ENOMEM;
}

static int uhc_stm32_data_submit(struct uhc_stm32_data *priv, uint8_t ch_num,
				 struct uhc_transfer *xfer)
{
	const uint8_t ep_type = uhc_stm32_zephyr_to_hal_ep_type(xfer->type);
	const uint16_t offset = priv->ch[ch_num].out_offset;

	if (USB_EP_DIR_IS_IN(xfer->ep)) {
		return uhc_stm32_submit(priv, ch_num, HC_DIR_IN, ep_type, HC_TOKEN_DATA,
					net_buf_tail(xfer->buf), net_buf_tailroom(xfer->buf));
	}

	return uhc_stm32_submit(priv, ch_num, HC_DIR_OUT, ep_type, HC_TOKEN_DATA,
				xfer->buf->data + offset, xfer->buf->len - offset);
}

static void uhc_stm32_data_finish(const struct device *dev, struct uhc_stm32_chan *chan, int err)
{
	struct uhc_transfer *xfer = chan->xfer;

	chan->xfer = NULL;
	chan->retry = false;
	uhc_xfer_return(dev, xfer, err);
}

static int uhc_stm32_data_start(const struct device *dev, struct uhc_transfer *xfer)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_stm32_chan *chan;
	int ch_num, err;

	ch_num = uhc_stm32_allocate_data_channel(priv, xfer);
	if (ch_num < 0) {
		return ch_num;
	}

	chan = &priv->ch[ch_num];
	if (chan->xfer != NULL) {
		return -EBUSY;
	}

	chan->out_offset = 0U;
	chan->xfer = xfer;
	err = uhc_stm32_data_submit(priv, ch_num, xfer);
	if (err != 0) {
		chan->xfer = NULL;
	}

	return err;
}

static void uhc_stm32_data_handle_event(const struct device *dev, uint8_t ch_num)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_stm32_chan *chan = &priv->ch[ch_num];
	struct uhc_transfer *xfer = chan->xfer;
	const bool is_in = USB_EP_DIR_IS_IN(xfer->ep);
	HCD_URBStateTypeDef urb_state;

	urb_state = HAL_HCD_HC_GetURBState(&priv->hcd, ch_num);
	switch (urb_state) {
	case URB_IDLE:
		return;
	case URB_NOTREADY:
		if (uhc_stm32_needs_resubmit(priv, ch_num, is_in)) {
			/* Interrupt endpoints are polled at their bInterval
			 * (frames, i.e. ms at full speed).
			 */
			k_timeout_t delay = (xfer->type == USB_EP_TYPE_INTERRUPT)
						    ? K_MSEC(MAX(xfer->interval, 1U))
						    : UHC_STM32_NAK_RETRY;

			uhc_stm32_ch_schedule_retry(priv, ch_num, is_in, delay);
		}
		return;
	case URB_DONE:
		if (is_in) {
			net_buf_add(xfer->buf, MIN(HAL_HCD_HC_GetXferCount(&priv->hcd, ch_num),
						   net_buf_tailroom(xfer->buf)));
		}
		uhc_stm32_data_finish(dev, chan, 0);
		return;
	case URB_STALL:
		LOG_DBG("ep 0x%02x STALL", xfer->ep);
		uhc_stm32_data_finish(dev, chan, -EPIPE);
		return;
	default:
		LOG_ERR("ep 0x%02x error ch%u urb%u ErrCnt%u", xfer->ep, ch_num, urb_state,
			priv->hcd.hc[ch_num].ErrCnt);
		uhc_stm32_data_finish(dev, chan, -EIO);
		return;
	}
}

/*
 * ---- Worker thread ------------------------------------------------------
 */

static void uhc_stm32_ch_handle_event(const struct device *dev, uint8_t ch_num)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_stm32_chan *chan = &priv->ch[ch_num];
	const bool is_ctrl = (ch_num < UHC_STM32_FIRST_APP_CHNUM);
	struct uhc_transfer *xfer;
	int err;

	/* The control transfer in flight is tracked on the OUT EP0 channel; an
	 * event on the EP0 channel not running the current stage is spurious.
	 */
	if (is_ctrl) {
		xfer = priv->ch[UHC_STM32_CTRL_OUT_CHNUM].xfer;
		if (ch_num != priv->ctrl_ch) {
			xfer = NULL;
		}
	} else {
		xfer = chan->xfer;
	}

	if (xfer == NULL) {
		chan->retry = false;
		return;
	}

	if (chan->retry) {
		chan->retry = false;

		if (is_ctrl) {
			err = uhc_stm32_ctrl_submit_stage(priv, xfer);
			if (err != 0) {
				uhc_stm32_ctrl_finish(dev, err);
			}
		} else {
			err = uhc_stm32_data_submit(priv, ch_num, xfer);
			if (err != 0) {
				uhc_stm32_data_finish(dev, chan, err);
			}
		}

		return;
	}

	if (is_ctrl) {
		uhc_stm32_ctrl_handle_event(dev, ch_num);
	} else {
		uhc_stm32_data_handle_event(dev, ch_num);
	}
}

/* Halt the channel(s) running a transfer, so a late completion cannot be
 * credited to it, and detach the transfer from them.
 */
static void uhc_stm32_xfer_cancel(struct uhc_stm32_data *priv, const struct uhc_transfer *xfer)
{
	for (uint8_t ch_num = 0U; ch_num < priv->num_channels; ch_num++) {
		struct uhc_stm32_chan *chan = &priv->ch[ch_num];

		if (chan->xfer != xfer) {
			continue;
		}

		/* Control stages may run on the other EP0 channel. */
		(void)HAL_HCD_HC_Halt(
			&priv->hcd, (ch_num == UHC_STM32_CTRL_OUT_CHNUM) ? priv->ctrl_ch : ch_num);
		k_timer_stop(&chan->retry_timer);
		chan->retry = false;
		chan->xfer = NULL;
	}
}

/* Return the transfers marked by ep_dequeue() and start every queued
 * transfer whose channel is free.
 */
static void uhc_stm32_service_queue(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_data *data = dev->data;
	struct uhc_transfer *xfer, *tmp;
	int err;

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&data->ctrl_xfers, xfer, tmp, node) {
		if (xfer->err == -ECONNRESET) {
			uhc_stm32_xfer_cancel(priv, xfer);
			uhc_xfer_return(dev, xfer, -ECONNRESET);
			continue;
		}

		if (uhc_stm32_xfer_is_active(priv, xfer)) {
			continue;
		}

		switch (xfer->type) {
		case USB_EP_TYPE_CONTROL:
			err = uhc_stm32_ctrl_start(dev, xfer);
			break;
		case USB_EP_TYPE_BULK:
		case USB_EP_TYPE_INTERRUPT:
			err = uhc_stm32_data_start(dev, xfer);
			break;
		default:
			err = -ENOTSUP;
			break;
		}

		/* Channel busy: stays queued, retried on the next event. */
		if (err == -EBUSY) {
			continue;
		}

		if (err != 0) {
			LOG_ERR("cannot start xfer ep 0x%02x (%d)", xfer->ep, err);
			uhc_xfer_return(dev, xfer, err);
		}
	}
}

/* Device gone (debounced disconnect, or controller disabled): the HAL has
 * released the physical channels and reset the PMA. Fail everything
 * outstanding for the device, drop our channel bindings, then tell the host
 * stack. The transfer completions are queued to the stack before the removal
 * event so class drivers see them while the device object still exists.
 */
static void uhc_stm32_handle_removed(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_data *data = dev->data;
	struct uhc_transfer *xfer, *tmp;

	for (uint8_t ch_num = 0U; ch_num < priv->num_channels; ch_num++) {
		uhc_stm32_ch_release(dev, ch_num);
	}

	/* A NAK retry may have re-armed a channel during the debounce window. */
	uhc_stm32_halt_phy_channels(priv);

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&data->ctrl_xfers, xfer, tmp, node) {
		uhc_xfer_return(dev, xfer, -ECONNRESET);
	}

	uhc_submit_event(dev, UHC_EVT_DEV_REMOVED, 0);
}

static void uhc_stm32_handle_connected(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	enum uhc_event_type type;

	if (HAL_HCD_GetCurrentSpeed(&priv->hcd) == HCD_DEVICE_SPEED_LOW) {
		type = UHC_EVT_DEV_CONNECTED_LS;
	} else {
		type = UHC_EVT_DEV_CONNECTED_FS;
	}

	LOG_INF("USB device connected (%s)",
		type == UHC_EVT_DEV_CONNECTED_LS ? "low speed" : "full speed");
	uhc_submit_event(dev, type, 0);
}

/* The line has been stable for the debounce delay: report a pending removal
 * first, then the settled line state.
 */
static void uhc_stm32_handle_conn(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);

	if (atomic_clear(&priv->removal_pending) != 0) {
		LOG_INF("USB device removed");
		uhc_stm32_handle_removed(dev);
	}

	/* A connect debounced just before disable() must not be reported. */
	if (!uhc_is_enabled(dev)) {
		return;
	}

	if ((priv->hcd.Instance->ISTR & USB_ISTR_DCON_STAT) != 0U) {
		/* As HCD_Port_IRQHandler() does, so the next ResetPort() reports
		 * the port enabled again.
		 */
		priv->hcd.HostState = HCD_HCD_STATE_CONNECTED;
		uhc_stm32_handle_connected(dev);
	}
}

static void uhc_stm32_handle_suspend(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);

	if (HAL_HCD_Suspend(&priv->hcd) != HAL_OK) {
		LOG_ERR("Bus suspend failed");
		priv->suspended = false;
		uhc_submit_event(dev, UHC_EVT_ERROR, -EIO);
		return;
	}

	uhc_submit_event(dev, UHC_EVT_SUSPENDED, 0);
}

static void uhc_stm32_handle_resume(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);

	/* Drives resume signaling for 30 ms, then ends it. */
	if (HAL_HCD_ResumePort(&priv->hcd) != HAL_OK) {
		LOG_ERR("Bus resume failed");
		uhc_submit_event(dev, UHC_EVT_ERROR, -EIO);
		return;
	}

	priv->suspended = false;
	uhc_submit_event(dev, UHC_EVT_RESUMED, 0);
}

static void uhc_stm32_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	uint32_t events, ch_events;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		events = k_event_wait_safe(&priv->events, UINT32_MAX, false, K_FOREVER);

		uhc_lock_internal(dev, K_FOREVER);

		if ((events & UHC_STM32_EVT_CONN) != 0U) {
			uhc_stm32_handle_conn(dev);
		}

		if ((events & UHC_STM32_EVT_SUSPEND) != 0U) {
			uhc_stm32_handle_suspend(dev);
		}

		if ((events & UHC_STM32_EVT_RESUME) != 0U) {
			uhc_stm32_handle_resume(dev);
		}

		ch_events = events & BIT_MASK(priv->num_channels);
		while (ch_events != 0U) {
			uint8_t ch_num = find_lsb_set(ch_events) - 1U;

			ch_events &= ~BIT(ch_num);
			uhc_stm32_ch_handle_event(dev, ch_num);
		}

		uhc_stm32_service_queue(dev);

		uhc_unlock_internal(dev);
	}
}

/*
 * ---- API entry points, in struct uhc_driver_api order ------------------
 */

static int uhc_stm32_lock(const struct device *dev)
{
	return uhc_lock_internal(dev, K_FOREVER);
}

static int uhc_stm32_unlock(const struct device *dev)
{
	return uhc_unlock_internal(dev);
}

static int uhc_stm32_init(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	const struct uhc_stm32_config *cfg = dev->config;
	HAL_StatusTypeDef status;
	int ret;

	ret = stm32_usb_pwr_enable();
	if (ret != 0) {
		LOG_ERR("Error enabling USB power: %d", ret);
		return ret;
	}

	ret = uhc_stm32_clock_enable(dev);
	if (ret != 0) {
		(void)stm32_usb_pwr_disable();
		return ret;
	}

	memset(&priv->hcd, 0, sizeof(priv->hcd));
	priv->hcd.Instance = cfg->base;
	priv->hcd.Init.Host_channels = cfg->num_bidir_eps;
	priv->hcd.Init.speed = HCD_SPEED_FULL;
	priv->hcd.Init.phy_itface = HCD_PHY_EMBEDDED;

	status = HAL_HCD_Init(&priv->hcd);
	if (status != HAL_OK) {
		LOG_ERR("HAL_HCD_Init failed (%d)", (int)status);
		(void)uhc_stm32_clock_disable(dev);
		(void)stm32_usb_pwr_disable();
		return -EIO;
	}

	LOG_DBG("HCD initialized");

	return 0;
}

static int uhc_stm32_enable(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	const struct uhc_stm32_config *cfg = dev->config;
	HAL_StatusTypeDef status;

	status = HAL_HCD_Start(&priv->hcd);
	if (status != HAL_OK) {
		LOG_ERR("HAL_HCD_Start failed (%d)", (int)status);
		return -EIO;
	}

	irq_enable(cfg->irqn);

	/* DCON only fires on line changes, and DCON_STAT is not meaningful
	 * until the IP has left power-down: read the attach state once the
	 * debounce delay has elapsed, for a device left attached across
	 * disable().
	 */
	k_timer_start(&priv->conn_timer, K_MSEC(CONFIG_UHC_STM32_DEBOUNCE_DELAY_MS), K_NO_WAIT);

	LOG_DBG("HCD started");

	return 0;
}

static int uhc_stm32_disable(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	const struct uhc_stm32_config *cfg = dev->config;
	HAL_StatusTypeDef status;

	k_timer_stop(&priv->conn_timer);
	irq_disable(cfg->irqn);

	atomic_clear(&priv->removal_pending);
	priv->suspended = false;
	uhc_stm32_handle_removed(dev);

	status = HAL_HCD_Stop(&priv->hcd);
	if (status != HAL_OK) {
		LOG_ERR("HAL_HCD_Stop failed (%d)", (int)status);
		return -EIO;
	}

	return 0;
}

static int uhc_stm32_shutdown(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	int clk_ret, pwr_ret;

	HAL_HCD_DeInit(&priv->hcd);

	clk_ret = uhc_stm32_clock_disable(dev);

	pwr_ret = stm32_usb_pwr_disable();
	if (pwr_ret != 0) {
		LOG_ERR("Error disabling USB power: %d", pwr_ret);
	}

	return (clk_ret != 0) ? clk_ret : pwr_ret;
}

static int uhc_stm32_bus_reset(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	HAL_StatusTypeDef status;

	/* The reset puts every device endpoint back to DATA0 (and the device
	 * to address 0): close the data channels so their next use reopens
	 * them with fresh toggles and address, and fail what was in flight.
	 */
	for (uint8_t ch_num = UHC_STM32_FIRST_APP_CHNUM; ch_num < priv->num_channels; ch_num++) {
		if ((priv->used_channels & BIT(ch_num)) != 0U) {
			(void)HAL_HCD_HC_Close(&priv->hcd, ch_num);
			uhc_stm32_ch_release(dev, ch_num);
		}
	}

	status = HAL_HCD_ResetPort(&priv->hcd);
	if (status != HAL_OK) {
		LOG_ERR("HAL_HCD_ResetPort failed (%d)", (int)status);
		return -EIO;
	}

	k_sleep(UHC_STM32_RESET_RECOVERY);

	return 0;
}

static int uhc_stm32_sof_enable(const struct device *dev)
{
	/* The DRD IP starts SOF generation itself once the port is enabled
	 * after a bus reset; there is nothing to do here.
	 */
	ARG_UNUSED(dev);

	return 0;
}

static int uhc_stm32_bus_suspend(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);

	if (priv->suspended) {
		return -EALREADY;
	}

	priv->suspended = true;
	k_event_post(&priv->events, UHC_STM32_EVT_SUSPEND);

	return 0;
}

static int uhc_stm32_bus_resume(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);

	if (!priv->suspended) {
		return -EALREADY;
	}

	k_event_post(&priv->events, UHC_STM32_EVT_RESUME);

	return 0;
}

/* Called by the host stack with the driver lock held. */
static int uhc_stm32_ep_enqueue(const struct device *dev, struct uhc_transfer *xfer)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);

	uhc_xfer_append(dev, xfer);
	k_event_post(&priv->events, UHC_STM32_EVT_XFER);

	return 0;
}

/* Called by the host stack with the driver lock held: mark the transfer and
 * let the thread cancel it (it owns the channel state).
 */
static int uhc_stm32_ep_dequeue(const struct device *dev, struct uhc_transfer *xfer)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	struct uhc_data *data = dev->data;
	struct uhc_transfer *tmp;

	SYS_DLIST_FOR_EACH_CONTAINER(&data->ctrl_xfers, tmp, node) {
		if (tmp == xfer) {
			tmp->err = -ECONNRESET;
			k_event_post(&priv->events, UHC_STM32_EVT_XFER);
			break;
		}
	}

	return 0;
}

/*
 * ---- Bring-up -----------------------------------------------------------
 */

static int uhc_stm32_driver_preinit(const struct device *dev)
{
	struct uhc_stm32_data *priv = uhc_get_private(dev);
	const struct uhc_stm32_config *cfg = dev->config;
	struct uhc_data *data = dev->data;
	int ret;

	priv->dev = dev;
	priv->num_channels = 2U * cfg->num_bidir_eps;
	k_mutex_init(&data->mutex);
	k_event_init(&priv->events);
	k_timer_init(&priv->conn_timer, uhc_stm32_conn_timer_expired, NULL);

	for (uint8_t ch_num = 0U; ch_num < priv->num_channels; ch_num++) {
		priv->ch[ch_num].idx = ch_num;
		k_timer_init(&priv->ch[ch_num].retry_timer, uhc_stm32_retry_timer_expired, NULL);
	}

	ret = pinctrl_apply_state(cfg->pcfg, PINCTRL_STATE_DEFAULT);
	if (ret < 0) {
		LOG_ERR("USB pinctrl setup failed (%d)", ret);
		return ret;
	}

	k_thread_create(&priv->thread, cfg->stack, cfg->stack_size, uhc_stm32_thread,
			(void *)dev, NULL, NULL,
			K_PRIO_COOP(CONFIG_UHC_STM32_THREAD_PRIORITY), 0,
			K_NO_WAIT);
	k_thread_name_set(&priv->thread, dev->name);

	cfg->irq_connect();

	LOG_DBG("STM32 UHC pre-initialized");

	return 0;
}

static DEVICE_API(uhc, uhc_stm32_api) = {
	.lock = uhc_stm32_lock,
	.unlock = uhc_stm32_unlock,
	.init = uhc_stm32_init,
	.enable = uhc_stm32_enable,
	.disable = uhc_stm32_disable,
	.shutdown = uhc_stm32_shutdown,

	.bus_reset = uhc_stm32_bus_reset,
	.sof_enable = uhc_stm32_sof_enable,
	.bus_suspend = uhc_stm32_bus_suspend,
	.bus_resume = uhc_stm32_bus_resume,

	.ep_enqueue = uhc_stm32_ep_enqueue,
	.ep_dequeue = uhc_stm32_ep_dequeue,
};

#define UHC_STM32_DEVICE_DEFINE(n)                                                                 \
	BUILD_ASSERT(2U * DT_INST_PROP(n, num_bidir_endpoints) <= UHC_STM32_MAX_NUM_CHANNELS,      \
		     "num-bidir-endpoints exceeds the HAL channel table");                         \
                                                                                                   \
	PINCTRL_DT_INST_DEFINE(n);                                                                 \
	K_KERNEL_STACK_DEFINE(uhc_stm32_stack_##n, CONFIG_UHC_STM32_STACK_SIZE);                   \
                                                                                                   \
	static const struct stm32_pclken uhc_stm32_pclken_##n[] = STM32_DT_INST_CLOCKS(n);         \
                                                                                                   \
	static struct uhc_stm32_data uhc_stm32_priv_##n;                                           \
                                                                                                   \
	static void uhc_stm32_irq_connect_##n(void)                                                \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQ_BY_NAME(n, usb, irq),                                      \
			    DT_INST_IRQ_BY_NAME(n, usb, priority), HAL_HCD_IRQHandler,             \
			    &uhc_stm32_priv_##n.hcd, 0);                                           \
	}                                                                                          \
                                                                                                   \
	static const struct uhc_stm32_config uhc_stm32_config_##n = {                              \
		.base = (HCD_TypeDef *)DT_INST_REG_ADDR(n),                                        \
		.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(n),                                         \
		.pclken = uhc_stm32_pclken_##n,                                                    \
		.num_clocks = DT_INST_NUM_CLOCKS(n),                                               \
		.stack = uhc_stm32_stack_##n,                                                      \
		.stack_size = K_KERNEL_STACK_SIZEOF(uhc_stm32_stack_##n),                          \
		.irq_connect = uhc_stm32_irq_connect_##n,                                          \
		.irqn = DT_INST_IRQ_BY_NAME(n, usb, irq),                                          \
		.num_bidir_eps = DT_INST_PROP(n, num_bidir_endpoints),                             \
	};                                                                                         \
                                                                                                   \
	static struct uhc_data uhc_stm32_data_##n = {                                              \
		.priv = &uhc_stm32_priv_##n,                                                       \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, uhc_stm32_driver_preinit, NULL, &uhc_stm32_data_##n,              \
			      &uhc_stm32_config_##n, POST_KERNEL,                                  \
			      CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &uhc_stm32_api);

DT_INST_FOREACH_STATUS_OKAY(UHC_STM32_DEVICE_DEFINE)
