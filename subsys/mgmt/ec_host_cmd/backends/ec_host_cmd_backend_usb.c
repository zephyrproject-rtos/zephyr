/*
 * Copyright (c) 2025 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/mgmt/ec_host_cmd/backend.h>
#include <zephyr/mgmt/ec_host_cmd/ec_host_cmd.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbd.h>

LOG_MODULE_REGISTER(ec_host_cmd_usb, LOG_LEVEL_DBG);

BUILD_ASSERT((CONFIG_EC_HOST_CMD_HANDLER_BUFFER_ALIGN % UDC_BUF_ALIGN) == 0, "Buffers not aligned");

#define USB_SUBCLASS_GOOGLE_EC_HOST_CMD 0x5a
#define USB_PROTOCOL_GOOGLE_EC_HOST_CMD 0x00

/* Supported version of host commands protocol. */
#define EC_HOST_REQUEST_VERSION 3

#define EP_BULK_SIZE     64U
#define EP_INT_SIZE      4U

/* Bulk OUT buffers are always enqueued in multiples of EP_BULK_SIZE. */
BUILD_ASSERT((EP_BULK_SIZE % UDC_BUF_GRANULARITY) == 0,
	     "Bulk MPS must be a multiple of UDC buffer granularity");

/* Interrupt notifications are written with net_buf_add_le32(). */
BUILD_ASSERT(EP_INT_SIZE == sizeof(uint32_t), "Interrupt notification size mismatch");

#define INT_POOL_SIZE 4

/* Timeout for receiving entire request. */
#define OUT_TRANSFER_TIMEOUT_MS 100
/* Timeout for sending response, starting from notifying host that it is ready. */
#define IN_TRANSFER_TIMEOUT_MS  200
/*
 * Minimum delay after suspend detection before requesting remote wakeup.
 * Suspend is detected after 3 ms of bus idle, so 3 ms more exceeds USB 2.0
 * TWTRSM (5 ms idle minimum) while avoiding blocking the USB stack thread.
 */
#define REMOTE_WAKEUP_DELAY_MS  3

enum ec_host_cmd_usb_irq_type {
	USB_EC_HOST_CMD_IRQ_TYPE_EVENT = 0,
	USB_EC_HOST_CMD_IRQ_TYPE_RESP_READY = 1,
};

NET_BUF_POOL_DEFINE(ec_host_cmd_ep_pool, 2, 0, sizeof(struct udc_buf_info), NULL);
UDC_BUF_POOL_DEFINE(int_ep_pool, INT_POOL_SIZE, EP_INT_SIZE, sizeof(struct udc_buf_info), NULL);
UDC_STATIC_BUF_DEFINE(ec_host_cmd_rx_bounce_buf, EP_BULK_SIZE);

enum ec_host_cmd_usb_state {
	/*
	 * Host commands not enabled.
	 */
	USB_EC_HOST_CMD_STATE_DISABLED,

	/*
	 * USB interface is enabled and ready to receive host request.
	 * Once the response is sent, the current state is reset to this state to accept a next
	 * request.
	 */
	USB_EC_HOST_CMD_STATE_READY_TO_RX,

	/*
	 * Receiving ongoing. The first part of the host command request has been received,
	 * potentially waiting for the rest.
	 */
	USB_EC_HOST_CMD_STATE_RECEIVING,

	/*
	 * The host command request has been fully received and the command is being processed.
	 * The host command handler always has to send a respond, even if the request is invalid.
	 */
	USB_EC_HOST_CMD_STATE_PROCESSING,

	/*
	 * Processing is finished, the response is being sent.
	 */
	USB_EC_HOST_CMD_STATE_SENDING,
};

enum {
	EC_HOST_CMD_CLASS_ENABLED,
	EC_HOST_CMD_EVENT_PENDING,
	EC_HOST_CMD_REENABLED_IN_PROCESSING,
	EC_HOST_CMD_EVENT_ENQUEUED,
};

static const char *const state_name[] = {
	[USB_EC_HOST_CMD_STATE_DISABLED] = "DISABLED",
	[USB_EC_HOST_CMD_STATE_READY_TO_RX] = "READY_TO_RX",
	[USB_EC_HOST_CMD_STATE_RECEIVING] = "RECEIVING",
	[USB_EC_HOST_CMD_STATE_PROCESSING] = "PROCESSING",
	[USB_EC_HOST_CMD_STATE_SENDING] = "SENDING",
};

struct ec_host_cmd_desc {
	struct usb_if_descriptor if0;
	struct usb_ep_descriptor out_ep;
	struct usb_ep_descriptor in_bulk_ep;
	struct usb_ep_descriptor in_int_ep;
	struct usb_desc_header nil_desc;
};

struct ec_host_cmd_usb_ctx {
	struct usbd_class_data *c_data;
	struct ec_host_cmd_desc *const desc;
	const struct usb_desc_header *const *const fs_desc;
	struct ec_host_cmd_rx_ctx *rx_ctx;
	struct ec_host_cmd_tx_buf *tx_buf;
	struct net_buf *usb_tx_buf;
	struct net_buf *usb_int_event_buf;
	enum ec_host_cmd_usb_state state;
	atomic_t flags;
	/*
	 * Protects access to state and suspend_time/suspend_time_valid, and
	 * synchronizes state and flags transitions across USB callbacks,
	 * handler, and reset_work.
	 */
	struct k_spinlock state_lock;
	int64_t suspend_time;
	bool suspend_time_valid;
	struct k_work_delayable reset_work;
	struct k_work_delayable wakeup_work;
};

static inline enum ec_host_cmd_usb_state get_usb_state(struct ec_host_cmd_usb_ctx *ctx)
{
	k_spinlock_key_t key = k_spin_lock(&ctx->state_lock);
	enum ec_host_cmd_usb_state state = ctx->state;

	k_spin_unlock(&ctx->state_lock, key);
	return state;
}

static inline void set_usb_state(struct ec_host_cmd_usb_ctx *ctx,
				 enum ec_host_cmd_usb_state new_state)
{
	k_spinlock_key_t key = k_spin_lock(&ctx->state_lock);

	ctx->state = new_state;
	k_spin_unlock(&ctx->state_lock, key);
}

static size_t expected_request_len(const struct ec_host_cmd_request_header *header)
{
	/* Check host request version */
	if (header->prtcl_ver != EC_HOST_REQUEST_VERSION) {
		return 0;
	}

	/* Reserved byte should be 0 */
	if (header->reserved) {
		return 0;
	}

	return sizeof(*header) + header->data_len;
}

static inline uint8_t ec_host_cmd_get_out_ep(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	struct ec_host_cmd_desc *desc = ctx->desc;

	return desc->out_ep.bEndpointAddress;
}

static inline uint8_t ec_host_cmd_get_in_bulk_ep(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	struct ec_host_cmd_desc *desc = ctx->desc;

	return desc->in_bulk_ep.bEndpointAddress;
}

static inline uint8_t ec_host_cmd_get_in_int_ep(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	struct ec_host_cmd_desc *desc = ctx->desc;

	return desc->in_int_ep.bEndpointAddress;
}

static struct net_buf *ec_host_cmd_buf_alloc(const uint8_t ep, const size_t size, void *const data)
{
	struct net_buf *buf;
	struct udc_buf_info *bi;

	__ASSERT(IS_UDC_ALIGNED(data), "Application provided unaligned buffer");

	buf = net_buf_alloc_with_data(&ec_host_cmd_ep_pool, data, size, K_NO_WAIT);
	if (!buf) {
		return NULL;
	}

	bi = udc_get_buf_info(buf);
	bi->ep = ep;

	if (USB_EP_DIR_IS_OUT(ep)) {
		buf->len = 0;
	}

	return buf;
}

static struct net_buf *ec_host_cmd_buf_alloc_int(const uint8_t ep)
{
	struct net_buf *buf;
	struct udc_buf_info *bi;

	buf = net_buf_alloc(&int_ep_pool, K_NO_WAIT);
	if (!buf) {
		return NULL;
	}

	bi = udc_get_buf_info(buf);
	bi->ep = ep;

	return buf;
}

static int ec_host_cmd_signal_event(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	int ret;

	if (!atomic_test_bit(&ctx->flags, EC_HOST_CMD_EVENT_PENDING)) {
		return 0;
	}

	if (!atomic_test_bit(&ctx->flags, EC_HOST_CMD_CLASS_ENABLED)) {
		return -EACCES;
	}

	if (usbd_is_suspended(uds_ctx)) {
		return -EPERM;
	}

	if (atomic_test_and_set_bit(&ctx->flags, EC_HOST_CMD_EVENT_ENQUEUED)) {
		LOG_DBG("Event has been already signaled but not polled by the host");
		return 0;
	}

	atomic_clear_bit(&ctx->flags, EC_HOST_CMD_EVENT_PENDING);

	net_buf_reset(ctx->usb_int_event_buf);
	udc_get_buf_info(ctx->usb_int_event_buf)->ep = ec_host_cmd_get_in_int_ep(c_data);
	net_buf_add_le32(ctx->usb_int_event_buf, USB_EC_HOST_CMD_IRQ_TYPE_EVENT);
	ret = usbd_ep_enqueue(c_data, ctx->usb_int_event_buf);
	if (ret != 0) {
		atomic_set_bit(&ctx->flags, EC_HOST_CMD_EVENT_PENDING);
		atomic_clear_bit(&ctx->flags, EC_HOST_CMD_EVENT_ENQUEUED);
		if ((ret != -EPERM) || !usbd_is_suspended(uds_ctx)) {
			LOG_ERR("Failed to enqueue EP IN INT: %d", ret);
		}
		return ret;
	}

	return 0;
}

static void ec_host_cmd_event_done(struct usbd_class_data *const c_data, int err)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);

	if (err == -ECONNABORTED) {
		atomic_set_bit(&ctx->flags, EC_HOST_CMD_EVENT_PENDING);
	}

	atomic_clear_bit(&ctx->flags, EC_HOST_CMD_EVENT_ENQUEUED);

	/*
	 * If an enqueued EVENT was aborted (-ECONNABORTED, e.g. on USB reset or
	 * reconfiguration), the host never polled it, so re-mark it pending and
	 * re-signal (leaving EC_HOST_CMD_EVENT_PENDING set if the class is
	 * currently disabled, or re-enqueuing immediately if usbd_ep_dequeue()
	 * delivered the abort after re-enabling). On normal completion
	 * (err == 0), flush any new event that became pending while the buffer
	 * was in flight. Skip other errors to avoid tight retry loops.
	 */
	if ((err == -ECONNABORTED) || (err == 0)) {
		ec_host_cmd_signal_event(c_data);
	}
}

static int enqueue_rx_buf(struct usbd_class_data *const c_data,
			  const size_t size, void *const data)
{
	struct net_buf *usb_rx_buf;
	int ret;

	usb_rx_buf = ec_host_cmd_buf_alloc(ec_host_cmd_get_out_ep(c_data),
					   size, data);
	if (usb_rx_buf == NULL) {
		LOG_ERR("Failed to allocate buf OUT");
		return -ENOMEM;
	}

	ret = usbd_ep_enqueue(c_data, usb_rx_buf);
	if (ret != 0) {
		LOG_ERR("Failed to enqueue EP OUT: %d", ret);
		net_buf_unref(usb_rx_buf);
		return ret;
	}

	return 0;
}

static int arm_rx(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	int ret;

	set_usb_state(ctx, USB_EC_HOST_CMD_STATE_READY_TO_RX);

	/* Enqueue OUT transfer to receive a host command request. */
	ret = enqueue_rx_buf(c_data, EP_BULK_SIZE, ctx->rx_ctx->buf);
	if (ret != 0) {
		set_usb_state(ctx, USB_EC_HOST_CMD_STATE_DISABLED);
		return ret;
	}

	return 0;
}

static int handle_out_transfer(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	size_t expected_len =
		expected_request_len((struct ec_host_cmd_request_header *)ctx->rx_ctx->buf);

	/*
	 * Notify about a new command or response with a proper error code. An invalid header
	 * gives expected_len == 0, which the first check covers.
	 */
	if ((ctx->rx_ctx->len >= expected_len) || (expected_len > ctx->rx_ctx->len_max)) {
		k_work_cancel_delayable(&ctx->reset_work);
		if (ctx->rx_ctx->len > expected_len) {
			LOG_ERR("Received incorrect number of bytes, got: %zu, expected: %zu",
				ctx->rx_ctx->len, expected_len);
		}
		set_usb_state(ctx, USB_EC_HOST_CMD_STATE_PROCESSING);
		ec_host_cmd_rx_notify();
	}

	/* Enqueue OUT transfer if we are still receiving. */
	if (get_usb_state(ctx) == USB_EC_HOST_CMD_STATE_RECEIVING) {
		uint8_t *direct_buf = ctx->rx_ctx->buf + ctx->rx_ctx->len;
		size_t max_direct = MIN(ROUND_DOWN(ctx->rx_ctx->len_max - ctx->rx_ctx->len,
						   EP_BULK_SIZE),
					ROUND_DOWN(UINT16_MAX, EP_BULK_SIZE));
		size_t transfer_size = EP_BULK_SIZE;
		void *data = ec_host_cmd_rx_bounce_buf;

		/*
		 * Always enqueue a multiple of EP_BULK_SIZE so UDC DMA never
		 * receives a sub-MPS OUT buffer, and cap direct DMA to the
		 * largest packet multiple representable in net_buf::size.
		 * Use direct DMA into rx_ctx->buf whenever the destination
		 * pointer is aligned and at least one full packet fits; fall
		 * back to the packet-sized bounce buffer otherwise.
		 */
		if (IS_UDC_ALIGNED(direct_buf) && (max_direct > 0U)) {
			size_t needed = ROUND_UP(expected_len - ctx->rx_ctx->len, EP_BULK_SIZE);

			transfer_size = MIN(needed, max_direct);
			data = direct_buf;
		}

		if (enqueue_rx_buf(c_data, transfer_size, data) != 0) {
			k_work_reschedule(&ctx->reset_work, K_NO_WAIT);
			return 0;
		}
	}

	return 0;
}

static int ec_host_cmd_request(struct usbd_class_data *const c_data, struct net_buf *const buf,
			       int err)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	struct udc_buf_info *bi = udc_get_buf_info(buf);

	if (err != 0) {
		if (err == -ECONNABORTED) {
			LOG_WRN("Request EP 0x%02x cancelled", bi->ep);
		} else {
			LOG_ERR("Request EP 0x%02x failed: %d", bi->ep, err);
		}
	}

	if (buf == ctx->usb_int_event_buf) {
		ec_host_cmd_event_done(c_data, err);
		return 0;
	}

	if (bi->ep == ec_host_cmd_get_in_int_ep(c_data)) {
		(void)usbd_ep_buf_free(uds_ctx, buf);
		return 0;
	}

	if (bi->ep == ec_host_cmd_get_out_ep(c_data)) {
		uint16_t buf_len = buf->len;
		bool is_bounce = (buf->data == ec_host_cmd_rx_bounce_buf);

		(void)usbd_ep_buf_free(uds_ctx, buf);
		if (err != 0) {
			return 0;
		}

		k_spinlock_key_t key = k_spin_lock(&ctx->state_lock);

		if (ctx->state == USB_EC_HOST_CMD_STATE_READY_TO_RX) {
			if (buf_len < sizeof(struct ec_host_cmd_request_header)) {
				k_spin_unlock(&ctx->state_lock, key);
				LOG_ERR("First transfer less than header: %d", buf_len);
				k_work_schedule(&ctx->reset_work, K_NO_WAIT);
				return 0;
			}
			ctx->state = USB_EC_HOST_CMD_STATE_RECEIVING;
			k_spin_unlock(&ctx->state_lock, key);

			ctx->rx_ctx->len = 0;
			k_work_schedule(&ctx->reset_work, K_MSEC(OUT_TRANSFER_TIMEOUT_MS));
		} else {
			enum ec_host_cmd_usb_state state = ctx->state;

			k_spin_unlock(&ctx->state_lock, key);
			if (state != USB_EC_HOST_CMD_STATE_RECEIVING) {
				LOG_ERR("Unexpected transfer in state: %s", state_name[state]);
				return 0;
			}
		}

		if ((ctx->rx_ctx->len > ctx->rx_ctx->len_max) ||
		    (buf_len > (ctx->rx_ctx->len_max - ctx->rx_ctx->len))) {
			LOG_ERR("OUT transfer exceeds RX buffer: %zu + %u > %zu",
				ctx->rx_ctx->len, buf_len, ctx->rx_ctx->len_max);
			k_work_reschedule(&ctx->reset_work, K_NO_WAIT);
			return 0;
		}

		if (is_bounce && (buf_len > 0U)) {
			memcpy(ctx->rx_ctx->buf + ctx->rx_ctx->len,
			       ec_host_cmd_rx_bounce_buf, buf_len);
		}

		ctx->rx_ctx->len += buf_len;

		return handle_out_transfer(c_data);
	}

	if ((err == 0) && (bi->ep == ec_host_cmd_get_in_bulk_ep(c_data))) {
		k_work_cancel_delayable(&ctx->reset_work);
		if (arm_rx(c_data) != 0) {
			k_work_schedule(&ctx->reset_work, K_NO_WAIT);
			return 0;
		}
	}

	return 0;
}

static const void *ec_host_cmd_get_desc(struct usbd_class_data *const c_data,
					const enum usbd_speed speed)
{
	const struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);

	if (speed == USBD_SPEED_HS) {
		return NULL;
	}

	return ctx->fs_desc;
}

static void ec_host_cmd_abort_to_disabled(struct ec_host_cmd_usb_ctx *ctx)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&ctx->state_lock);
	atomic_clear_bit(&ctx->flags, EC_HOST_CMD_CLASS_ENABLED);
	ctx->suspend_time_valid = false;
	ctx->state = USB_EC_HOST_CMD_STATE_DISABLED;
	k_spin_unlock(&ctx->state_lock, key);

	k_work_cancel_delayable(&ctx->wakeup_work);
}

static void ec_host_cmd_enable(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	struct udc_buf_info *bi;
	k_spinlock_key_t key;
	bool defer_rx;

	if ((ctx->usb_tx_buf == NULL) || (ctx->usb_int_event_buf == NULL)) {
		LOG_ERR("Host Commands not initialized");
		return;
	}

	/* Update EP IN address. Buf is allocated in the backend init procedure. */
	bi = udc_get_buf_info(ctx->usb_tx_buf);
	bi->ep = ec_host_cmd_get_in_bulk_ep(c_data);

	key = k_spin_lock(&ctx->state_lock);
	atomic_set_bit(&ctx->flags, EC_HOST_CMD_CLASS_ENABLED);
	defer_rx = (ctx->state == USB_EC_HOST_CMD_STATE_PROCESSING);
	if (!defer_rx) {
		atomic_clear_bit(&ctx->flags, EC_HOST_CMD_REENABLED_IN_PROCESSING);
	}
	k_spin_unlock(&ctx->state_lock, key);

	/*
	 * If the class was re-enabled while a command is still being processed,
	 * defer re-arming EP OUT until ec_host_cmd_backend_send() finishes so
	 * incoming USB traffic does not overwrite the active RX buffer.
	 */
	if (defer_rx) {
		LOG_WRN("Class re-enabled while processing, deferring RX");
	} else if (arm_rx(c_data) != 0) {
		ec_host_cmd_abort_to_disabled(ctx);
		return;
	}

	ec_host_cmd_signal_event(c_data);

	LOG_INF("Configuration enabled");
}

static bool should_wake_host(const struct usbd_class_data *const c_data)
{
	const atomic_val_t event_mask = BIT(EC_HOST_CMD_EVENT_PENDING) |
					BIT(EC_HOST_CMD_EVENT_ENQUEUED);
	const struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	atomic_val_t flags = atomic_get(&ctx->flags);

	return ((flags & BIT(EC_HOST_CMD_CLASS_ENABLED)) != 0) &&
	       ((flags & event_mask) != 0) &&
	       usbd_is_suspended(uds_ctx) &&
	       uds_ctx->status.rwup;
}

static void ec_host_cmd_request_wakeup(struct usbd_class_data *const c_data)
{
	int ret;

	if (!should_wake_host(c_data)) {
		return;
	}

	ret = usbd_wakeup_request(usbd_class_get_ctx(c_data));
	/* -EACCES indicates the bus resumed or rwup was cleared concurrently. */
	if ((ret != 0) && (ret != -EACCES)) {
		LOG_ERR("Failed to wake-up host: %d", ret);
	}
}

static uint32_t ec_host_cmd_wakeup_delay_ms(struct ec_host_cmd_usb_ctx *ctx)
{
	int64_t elapsed;
	bool valid;
	k_spinlock_key_t key;

	key = k_spin_lock(&ctx->state_lock);
	valid = ctx->suspend_time_valid;
	elapsed = k_uptime_get() - ctx->suspend_time;
	k_spin_unlock(&ctx->state_lock, key);

	if (!valid || (elapsed < 0)) {
		return REMOTE_WAKEUP_DELAY_MS;
	}

	if (elapsed < REMOTE_WAKEUP_DELAY_MS) {
		return (uint32_t)(REMOTE_WAKEUP_DELAY_MS - elapsed);
	}

	return 0U;
}

static void ec_host_cmd_resumed(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	k_spinlock_key_t key;

	LOG_DBG("Configuration resumed");

	key = k_spin_lock(&ctx->state_lock);
	ctx->suspend_time_valid = false;
	k_spin_unlock(&ctx->state_lock, key);

	k_work_cancel_delayable(&ctx->wakeup_work);

	ec_host_cmd_signal_event(c_data);
}

static void ec_host_cmd_suspended(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	k_spinlock_key_t key;

	LOG_DBG("Configuration suspended");

	key = k_spin_lock(&ctx->state_lock);
	ctx->suspend_time = k_uptime_get();
	ctx->suspend_time_valid = true;
	k_spin_unlock(&ctx->state_lock, key);

	if (should_wake_host(c_data)) {
		LOG_DBG("Event pending on suspend, scheduling remote wakeup");
		k_work_schedule(&ctx->wakeup_work, K_MSEC(REMOTE_WAKEUP_DELAY_MS));
	}
}

static void ec_host_cmd_disable(struct usbd_class_data *const c_data)
{
	struct ec_host_cmd_usb_ctx *ctx = usbd_class_get_private(c_data);
	enum ec_host_cmd_usb_state prev_state;
	k_spinlock_key_t key;

	k_work_cancel_delayable(&ctx->reset_work);

	key = k_spin_lock(&ctx->state_lock);
	atomic_clear_bit(&ctx->flags, EC_HOST_CMD_CLASS_ENABLED);
	ctx->suspend_time_valid = false;
	prev_state = ctx->state;
	if (ctx->state == USB_EC_HOST_CMD_STATE_PROCESSING) {
		atomic_set_bit(&ctx->flags, EC_HOST_CMD_REENABLED_IN_PROCESSING);
	} else {
		ctx->state = USB_EC_HOST_CMD_STATE_DISABLED;
	}
	k_spin_unlock(&ctx->state_lock, key);

	k_work_cancel_delayable(&ctx->wakeup_work);

	if (prev_state != USB_EC_HOST_CMD_STATE_READY_TO_RX) {
		LOG_WRN("Disabled usb in state %s", state_name[prev_state]);
	}
}

static int ec_host_cmd_usbd_init(struct usbd_class_data *c_data)
{
	LOG_DBG("Class init");

	return 0;
}

static void ec_host_cmd_reset(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ec_host_cmd_usb_ctx *ctx =
		CONTAINER_OF(dwork, struct ec_host_cmd_usb_ctx, reset_work);
	struct usbd_class_data *const c_data = ctx->c_data;
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	int ret;

	LOG_INF("Resetting backend in state %s", state_name[get_usb_state(ctx)]);

	if ((ctx->usb_tx_buf == NULL) || (ctx->usb_int_event_buf == NULL)) {
		LOG_ERR("Host Commands not initialized");
		return;
	}

	set_usb_state(ctx, USB_EC_HOST_CMD_STATE_DISABLED);

	const uint8_t eps[] = {
		ec_host_cmd_get_out_ep(c_data),
		ec_host_cmd_get_in_bulk_ep(c_data),
		ec_host_cmd_get_in_int_ep(c_data),
	};

	ARRAY_FOR_EACH(eps, i) {
		ret = usbd_ep_dequeue(uds_ctx, eps[i]);
		if (ret != 0) {
			LOG_ERR("Failed to dequeue EP 0x%02x: %d", eps[i], ret);
			ec_host_cmd_abort_to_disabled(ctx);
			return;
		}
	}

	ec_host_cmd_enable(ctx->c_data);
}

static void ec_host_cmd_wakeup(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct ec_host_cmd_usb_ctx *ctx =
		CONTAINER_OF(dwork, struct ec_host_cmd_usb_ctx, wakeup_work);

	ec_host_cmd_request_wakeup(ctx->c_data);
}

__maybe_unused static const struct usbd_class_api ec_host_cmd_api = {
	.request = ec_host_cmd_request,
	.suspended = ec_host_cmd_suspended,
	.resumed = ec_host_cmd_resumed,
	.enable = ec_host_cmd_enable,
	.disable = ec_host_cmd_disable,
	.get_desc = ec_host_cmd_get_desc,
	.init = ec_host_cmd_usbd_init,
};

static int ec_host_cmd_backend_init(const struct ec_host_cmd_backend *backend,
				    struct ec_host_cmd_rx_ctx *rx_ctx,
				    struct ec_host_cmd_tx_buf *tx)
{
	struct ec_host_cmd_usb_ctx *ctx = backend->ctx;
	struct usbd_class_data *const c_data = ctx->c_data;
	struct net_buf *event_buf;
	struct net_buf *buf;

	if ((rx_ctx == NULL) || (tx == NULL) || (rx_ctx->buf == NULL) || (tx->buf == NULL)) {
		LOG_ERR("Buffers not provided");
		return -EINVAL;
	}

	if (rx_ctx->len_max < EP_BULK_SIZE) {
		LOG_ERR("RX buffer too small: %zu < %u", rx_ctx->len_max, EP_BULK_SIZE);
		return -EINVAL;
	}

	/* EPs addresses can be changed, but it is updated in the enable procedure. */
	buf = ec_host_cmd_buf_alloc(ec_host_cmd_get_in_bulk_ep(c_data), tx->len_max, tx->buf);
	if (buf == NULL) {
		LOG_ERR("Failed to allocate buf IN");
		return -ENOMEM;
	}

	/* The event buffer may be in flight on the INT IN EP, so reuse it on re-init. */
	event_buf = ctx->usb_int_event_buf;
	if (event_buf == NULL) {
		event_buf = ec_host_cmd_buf_alloc_int(ec_host_cmd_get_in_int_ep(c_data));
		if (event_buf == NULL) {
			LOG_ERR("Failed to allocate buf IN INT event");
			net_buf_unref(buf);
			return -ENOMEM;
		}
	}

	ctx->rx_ctx = rx_ctx;
	ctx->tx_buf = tx;

	atomic_clear_bit(&ctx->flags, EC_HOST_CMD_REENABLED_IN_PROCESSING);
	set_usb_state(ctx, USB_EC_HOST_CMD_STATE_DISABLED);
	ctx->suspend_time_valid = false;

	k_work_init_delayable(&ctx->reset_work, ec_host_cmd_reset);
	k_work_init_delayable(&ctx->wakeup_work, ec_host_cmd_wakeup);

	/* Publish the new buffers before releasing the Bulk IN buffer being replaced. */
	struct net_buf *old_tx_buf = ctx->usb_tx_buf;

	ctx->usb_tx_buf = buf;
	ctx->usb_int_event_buf = event_buf;

	if (old_tx_buf != NULL) {
		net_buf_unref(old_tx_buf);
	}

	return 0;
}

static int ec_host_cmd_backend_send(const struct ec_host_cmd_backend *backend)
{
	struct ec_host_cmd_usb_ctx *ctx = backend->ctx;
	struct usbd_class_data *const c_data = ctx->c_data;
	struct net_buf *buf;
	k_spinlock_key_t key;
	bool reenabled_in_processing;
	int ret;

	key = k_spin_lock(&ctx->state_lock);
	reenabled_in_processing =
		atomic_test_and_clear_bit(&ctx->flags, EC_HOST_CMD_REENABLED_IN_PROCESSING);
	if (!atomic_test_bit(&ctx->flags, EC_HOST_CMD_CLASS_ENABLED)) {
		ctx->state = USB_EC_HOST_CMD_STATE_DISABLED;
		k_spin_unlock(&ctx->state_lock, key);
		LOG_ERR("Class not enabled");
		return -EACCES;
	}

	if (ctx->state != USB_EC_HOST_CMD_STATE_PROCESSING) {
		enum ec_host_cmd_usb_state bad_state = ctx->state;

		k_spin_unlock(&ctx->state_lock, key);
		LOG_ERR("Unexpected state when sending: %s", state_name[bad_state]);
		return -EACCES;
	}

	if (reenabled_in_processing) {
		k_spin_unlock(&ctx->state_lock, key);
		LOG_WRN("Dropping response after class re-enable during processing");
		ret = arm_rx(c_data);
		if (ret != 0) {
			k_work_schedule(&ctx->reset_work, K_NO_WAIT);
		}
		return ret;
	}

	ctx->state = USB_EC_HOST_CMD_STATE_SENDING;
	k_spin_unlock(&ctx->state_lock, key);

	k_work_schedule(&ctx->reset_work, K_MSEC(IN_TRANSFER_TIMEOUT_MS));

	net_buf_reset(ctx->usb_tx_buf);
	ctx->usb_tx_buf->len = ctx->tx_buf->len;
	ret = usbd_ep_enqueue(c_data, ctx->usb_tx_buf);
	if (ret) {
		LOG_ERR("Failed to enqueue EP IN: %d", ret);
		k_work_reschedule(&ctx->reset_work, K_NO_WAIT);
		return ret;
	}

	buf = ec_host_cmd_buf_alloc_int(ec_host_cmd_get_in_int_ep(c_data));
	if (buf == NULL) {
		LOG_ERR("Failed to allocate buf IN INT");
		k_work_reschedule(&ctx->reset_work, K_NO_WAIT);
		return -ENOMEM;
	}

	/* Signal to host that response is ready. */
	net_buf_add_le32(buf, USB_EC_HOST_CMD_IRQ_TYPE_RESP_READY);

	ret = usbd_ep_enqueue(c_data, buf);
	if (ret) {
		net_buf_unref(buf);
		LOG_ERR("Failed to enqueue EP IN INT: %d", ret);
		k_work_reschedule(&ctx->reset_work, K_NO_WAIT);
		return ret;
	}

	return ret;
}

static const struct ec_host_cmd_backend_api ec_host_cmd_backend_api = {
	.init = ec_host_cmd_backend_init,
	.send = ec_host_cmd_backend_send,
};

BUILD_ASSERT(!USBD_SUPPORTS_HIGH_SPEED, "High speed is not supported");

static struct ec_host_cmd_desc ec_host_cmd_desc = {
	.if0 = {
			.bLength = sizeof(struct usb_if_descriptor),
			.bDescriptorType = USB_DESC_INTERFACE,
			.bInterfaceNumber = 0,
			.bAlternateSetting = 0,
			.bNumEndpoints = 3,
			.bInterfaceClass = USB_BCC_VENDOR,
			.bInterfaceSubClass = USB_SUBCLASS_GOOGLE_EC_HOST_CMD,
			.bInterfaceProtocol = USB_PROTOCOL_GOOGLE_EC_HOST_CMD,
			.iInterface = 0,
		},
	.out_ep = {
			.bLength = sizeof(struct usb_ep_descriptor),
			.bDescriptorType = USB_DESC_ENDPOINT,
			.bEndpointAddress = 0x01,
			.bmAttributes = USB_EP_TYPE_BULK,
			.wMaxPacketSize = sys_cpu_to_le16(EP_BULK_SIZE),
			.bInterval = 0x00,
		},
	.in_bulk_ep = {
			.bLength = sizeof(struct usb_ep_descriptor),
			.bDescriptorType = USB_DESC_ENDPOINT,
			.bEndpointAddress = 0x81,
			.bmAttributes = USB_EP_TYPE_BULK,
			.wMaxPacketSize = sys_cpu_to_le16(EP_BULK_SIZE),
			.bInterval = 0x00,
		},
	.in_int_ep = {
			.bLength = sizeof(struct usb_ep_descriptor),
			.bDescriptorType = USB_DESC_ENDPOINT,
			.bEndpointAddress = 0x82,
			.bmAttributes = USB_EP_TYPE_INTERRUPT,
			.wMaxPacketSize = sys_cpu_to_le16(EP_INT_SIZE),
			.bInterval = USB_FS_INT_EP_INTERVAL(1000),
		},
	.nil_desc = {
			.bLength = 0,
			.bDescriptorType = 0,
		},
};

static const struct usb_desc_header *const ec_host_cmd_fs_desc[] = {
	(struct usb_desc_header *)&ec_host_cmd_desc.if0,
	(struct usb_desc_header *)&ec_host_cmd_desc.out_ep,
	(struct usb_desc_header *)&ec_host_cmd_desc.in_bulk_ep,
	(struct usb_desc_header *)&ec_host_cmd_desc.in_int_ep,
	(struct usb_desc_header *)&ec_host_cmd_desc.nil_desc,
};

static struct ec_host_cmd_usb_ctx ec_host_cmd_ctx;

USBD_DEFINE_CLASS(ec_host_cmd_class, &ec_host_cmd_api, (void *)&ec_host_cmd_ctx, NULL);

static struct ec_host_cmd_usb_ctx ec_host_cmd_ctx = {
	.desc = &ec_host_cmd_desc,
	.fs_desc = ec_host_cmd_fs_desc,
	.c_data = &ec_host_cmd_class,
};

static struct ec_host_cmd_backend usb_ec_host_cmd_backend = {
	.api = &ec_host_cmd_backend_api,
	.ctx = &ec_host_cmd_ctx,
};

struct ec_host_cmd_backend *ec_host_cmd_backend_get_usb(void)
{
	return &usb_ec_host_cmd_backend;
}

#ifdef CONFIG_EC_HOST_CMD_INITIALIZE_AT_BOOT
static int host_cmd_init(void)
{
	ec_host_cmd_init(ec_host_cmd_backend_get_usb());
	return 0;
}
SYS_INIT(host_cmd_init, POST_KERNEL, CONFIG_EC_HOST_CMD_INIT_PRIORITY);
#endif

void ec_host_cmd_backend_usb_trigger_event(void)
{
	struct ec_host_cmd_usb_ctx *ctx = ec_host_cmd_backend_get_usb()->ctx;
	struct usbd_class_data *const c_data = ctx->c_data;

	atomic_set_bit(&ctx->flags, EC_HOST_CMD_EVENT_PENDING);
	if (ec_host_cmd_signal_event(c_data) == -EPERM) {
		uint32_t delay_ms = ec_host_cmd_wakeup_delay_ms(ctx);

		if (delay_ms > 0U) {
			if (should_wake_host(c_data)) {
				LOG_DBG("Deferring remote wakeup (%u ms remaining)", delay_ms);
				k_work_schedule(&ctx->wakeup_work, K_MSEC(delay_ms));
			}
		} else {
			k_work_cancel_delayable(&ctx->wakeup_work);
			ec_host_cmd_request_wakeup(c_data);
		}
	}
}
