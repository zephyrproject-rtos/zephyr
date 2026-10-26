/*
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <stdio.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/class/usb_hub.h>
#include <zephyr/net/socket.h>
#include <zephyr/net_buf.h>
#include <zephyr/usb/usbip.h>
#include <zephyr/multi_heap/shared_multi_heap.h>

#include <usbh_class.h>
#include <usbh_device.h>
#include <usbh_ch9.h>
#include <usbip.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(usbip, CONFIG_USBIP_LOG_LEVEL);

/* For now, we will use the Zephyr default controller. */
USBH_CONTROLLER_DEFINE(usbip_uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

NET_BUF_POOL_VAR_DEFINE(usbip_pool,
			CONFIG_USBIP_BUF_COUNT, CONFIG_USBIP_BUF_POOL_SIZE,
			0, NULL);

#define USBIP_SUBMIT_REQ_RETRY_COUNT	10

K_KERNEL_STACK_DEFINE(usbip_thread_stack, CONFIG_USBIP_THREAD_STACK_SIZE);
K_KERNEL_STACK_ARRAY_DEFINE(dev_thread_stacks, CONFIG_USBIP_DEVICES_COUNT,
			    CONFIG_USBIP_THREAD_STACK_SIZE);

static struct k_thread usbip_thread;

#define USBIP_DEFAULT_PATH	"/sys/bus/usb/devices/usb1/"

#define USBIP_EXPORTED		BIT(0)
/* The exported device has been removed */
#define USBIP_REMOVED		BIT(1)

/* How often a connection waiting for a command checks for the device removal */
#define USBIP_IDLE_CHECK_MS	250

/* How long a command waits for a reply sent as its data comes, before ending it */
#define USBIP_STREAM_WAIT_MS	1000

#ifdef CONFIG_USBIP_READ_AHEAD
/* Bulk IN endpoint read ahead, its data waiting for the requests of the client */
struct usbip_read_ahead_ep {
	/* Transfer in flight, NULL if there is none */
	struct uhc_transfer *xfer;
	/* Replies, each at most the size of a request */
	struct net_buf *replies;
	/* Requests of the client waiting for data */
	sys_dlist_t waiting;
	int err;
	uint16_t len;
	uint16_t mps;
	uint8_t count;
	uint8_t ep;
	uint8_t mode;
	uint8_t modem_status;
};
#endif

/*
 * Context of the exported device. It is a host class instance, the host
 * support binds it to a device when the device is configured.
 */
struct usbip_dev_ctx {
	/* Device bound to this context, NULL if there is none */
	struct usb_device *udev;
	/* Protects udev against the removal of the device */
	struct k_mutex lock;
	/* Orders the replies sent by the command and the completion threads */
	struct k_mutex tx_lock;
	struct k_thread thread;
	struct k_event event;
	sys_dlist_t dlist;
	int connfd;
	uint32_t devid;
	/* Incremented on each import, to drop completions of an earlier one */
	uint32_t session;
	/* Address of the client, and uptime at the import */
	struct net_sockaddr peer;
	int64_t since;
	/* A reply sent as its data comes: nothing else is sent until it ends */
	struct usbip_seg *stream;
	struct k_sem stream_end;
	/* No reply may start to be sent as its data comes */
	bool stream_hold;
#ifdef CONFIG_USBIP_READ_AHEAD
	struct usbip_read_ahead_ep ra;
#endif
};

/* Context of the exported bus (not really used yet) */
struct usbip_bus_ctx {
	struct usbh_context *uhs_ctx;
	struct usbip_dev_ctx devs[CONFIG_USBIP_DEVICES_COUNT];
	uint8_t busnum;
};

static struct usbip_bus_ctx default_bus_ctx;

/* Command reference structure to find the way back */
struct usbip_cmd_node {
	sys_dnode_t node;
	struct usbip_command cmd;
	struct usbip_dev_ctx *ctx;
	struct uhc_transfer *xfer;
	uint32_t session;
	/* Sequence number of an unlink request, answered when the transfer ends */
	uint32_t unlink_seqnum;
	bool unlinking;
};

K_MEM_SLAB_DEFINE_TYPE(usbip_slab, struct usbip_cmd_node,
		       CONFIG_USBIP_SUBMIT_BACKLOG_COUNT);

static int usbip_class_init(struct usbh_class_data *const c_data);
static int usbip_class_probe(struct usbh_class_data *const c_data, struct usb_device *const udev,
			     const uint8_t iface);
static int usbip_class_removed(struct usbh_class_data *const c_data);

/* The host support leaves a class without the init handler in error state */
static struct usbh_class_api usbip_class_api = {
	.init = usbip_class_init,
	.probe = usbip_class_probe,
	.removed = usbip_class_removed,
};

#define USBIP_CLASS_DEFINE(n, _)						\
	USBH_DEFINE_CLASS(usbip_##n, &usbip_class_api, &default_bus_ctx.devs[n], NULL)

LISTIFY(CONFIG_USBIP_DEVICES_COUNT, USBIP_CLASS_DEFINE, ())

static ALWAYS_INLINE int usbip_send(int sock, const void *const buf, const size_t len)
{
	return zsock_send_all(sock, buf, len, 0, K_FOREVER, NULL);
}

static void usbip_ntoh_command(struct usbip_command *const cmd)
{
	cmd->hdr.command = net_ntohl(cmd->hdr.command);
	cmd->hdr.seqnum = net_ntohl(cmd->hdr.seqnum);
	cmd->hdr.devid = net_ntohl(cmd->hdr.devid);
	cmd->hdr.direction = net_ntohl(cmd->hdr.direction);
	cmd->hdr.ep = net_ntohl(cmd->hdr.ep);

	if (cmd->hdr.command == USBIP_CMD_SUBMIT) {
		cmd->submit.flags = net_ntohl(cmd->submit.flags);
		cmd->submit.length = net_ntohl(cmd->submit.length);
		cmd->submit.start_frame = net_ntohl(cmd->submit.start_frame);
		cmd->submit.numof_iso_pkts = net_ntohl(cmd->submit.numof_iso_pkts);
		cmd->submit.interval = net_ntohl(cmd->submit.interval);
	} else {
		cmd->unlink.seqnum = net_ntohl(cmd->unlink.seqnum);
	}
}

static void check_ctrl_request(struct usb_device *const udev,
			       const int ep, const uint8_t *const setup_pkt)
{
	struct usb_setup_packet setup = {0};

	memcpy(&setup, setup_pkt, sizeof(struct usb_setup_packet));
	if (setup.RequestType.type != USB_REQTYPE_TYPE_STANDARD) {
		return;
	}

	if (setup.RequestType.direction) {
		return;
	}

	switch (setup.bRequest) {
	case USB_SREQ_SET_ADDRESS:
		LOG_INF("Set Address");
		break;
	case USB_SREQ_SET_CONFIGURATION:
		LOG_INF("Set Configuration");
		break;
	case USB_SREQ_SET_INTERFACE:
		LOG_INF("Set Interface");
		if (usbh_device_interface_set(udev, setup.wIndex, setup.wValue, true)) {
			LOG_ERR("Failed to apply Set Interface request");
		}
		break;
	default:
		break;
	}
}

/* Whether the connection the command came from is still open */
static bool usbip_session_open(const struct usbip_cmd_node *const cmd_nd)
{
	struct usbip_dev_ctx *const dev_ctx = cmd_nd->ctx;

	return k_event_test(&dev_ctx->event, USBIP_EXPORTED | USBIP_REMOVED) == USBIP_EXPORTED &&
	       cmd_nd->session == dev_ctx->session;
}

static int usbip_req_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	struct usbip_cmd_node *const cmd_nd = xfer->priv;
	struct usbip_dev_ctx *const dev_ctx = cmd_nd->ctx;
	struct usbip_command *const cmd = &cmd_nd->cmd;
	struct net_buf *buf = xfer->buf;
	struct usbip_return ret;
	unsigned int key;
	bool unlinking;
	int err;

	LOG_INF("SUBMIT seqnum %u finished err %d ep 0x%02x",
		cmd->hdr.seqnum, xfer->err, xfer->ep);

	k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);

	key = irq_lock();
	sys_dlist_remove(&cmd_nd->node);
	unlinking = cmd_nd->unlinking;
	irq_unlock(key);

	ret.hdr.command = net_htonl(USBIP_RET_SUBMIT);
	ret.hdr.seqnum = net_htonl(cmd->hdr.seqnum);
	ret.hdr.devid = net_htonl(cmd->hdr.devid);
	ret.hdr.ep = net_htonl(xfer->ep);
	ret.hdr.direction = net_htonl(cmd->hdr.direction);

	memset(&ret.submit, 0, sizeof(ret.submit));
	ret.submit.status = net_htonl(xfer->err);
	ret.submit.start_frame = net_htonl(cmd->submit.start_frame);
	ret.submit.numof_iso_pkts = net_htonl(0xFFFFFFFFUL);

	if (xfer->err == -ECONNRESET) {
		LOG_INF("URB seqnum %u unlinked (ECONNRESET)", cmd->hdr.seqnum);
		goto usbip_req_cb_unlink;
	}

	if (!usbip_session_open(cmd_nd)) {
		LOG_WRN("Connection closed, drop completed seqnum %u", cmd->hdr.seqnum);
		goto usbip_req_cb_error;
	}

	if (xfer->err == -EPIPE) {
		LOG_INF("RET_SUBMIT status is EPIPE");
	}

	if (xfer->err == 0 && cmd->submit.length != 0) {
		if (USB_EP_DIR_IS_IN(xfer->ep)) {
			ret.submit.actual_length = net_htonl(buf->len);
		} else {
			ret.submit.actual_length = net_htonl(cmd->submit.length);
		}
	}


	if (USB_EP_GET_IDX(xfer->ep) == 0U) {
		check_ctrl_request(udev, xfer->ep, xfer->setup_pkt);
	}

	err = usbip_send(dev_ctx->connfd, &ret, sizeof(ret));
	if (err != 0) {
		LOG_ERR("Send RET_SUBMIT failed err %d errno %d", err, errno);
		goto usbip_req_cb_error;
	}

	if (USB_EP_DIR_IS_IN(xfer->ep) && ret.submit.actual_length != 0) {
		LOG_INF("Send RET_SUBMIT transfer_buffer len %u", buf->len);
		err = usbip_send(dev_ctx->connfd, buf->data, buf->len);
		if (err != 0) {
			LOG_ERR("Send transfer_buffer failed err %d errno %d",
				err, errno);
			goto usbip_req_cb_error;
		}
	}

usbip_req_cb_unlink:
	/* Status 0 if the transfer completed before it could be cancelled */
	if (unlinking && usbip_session_open(cmd_nd)) {
		memset(&ret, 0, sizeof(ret));
		ret.hdr.command = net_htonl(USBIP_RET_UNLINK);
		ret.hdr.seqnum = net_htonl(cmd_nd->unlink_seqnum);
		ret.hdr.devid = net_htonl(cmd->hdr.devid);
		ret.unlink.status = net_htonl(xfer->err == -ECONNRESET ? -ECONNRESET : 0);

		err = usbip_send(dev_ctx->connfd, &ret, sizeof(ret));
		if (err != 0) {
			LOG_ERR("Send RET_UNLINK failed err %d errno %d", err, errno);
		}
	}

usbip_req_cb_error:
	k_mutex_unlock(&dev_ctx->tx_lock);

	k_mem_slab_free(&usbip_slab, (void *)cmd_nd);
	if (xfer->buf) {
		net_buf_unref(buf);
	}

	(void)uhc_xfer_unref(xfer);

	return 0;
}

static int usbip_submit_req(struct usbip_cmd_node *const cmd_nd, const uint8_t ep,
			    const struct usb_setup_packet *const setup,
			    struct net_buf *const buf)
{
	struct usbip_dev_ctx *const dev_ctx = cmd_nd->ctx;
	struct usbip_command *const cmd = &cmd_nd->cmd;
	struct usb_device *const udev = dev_ctx->udev;
	uint32_t retry = USBIP_SUBMIT_REQ_RETRY_COUNT;
	struct uhc_transfer *xfer;
	int ret;

	/*
	 * Depending on the server, functions, and client application, we may
	 * get out of transfers very quickly. To throttle here may allow
	 * submitted transfers to be finished. Perhaps usbh_xfer_alloc() should
	 * be reworked to take a timeout argument.
	 */
	do {
		xfer = usbh_xfer_alloc(udev, ep, usbip_req_cb, cmd_nd);
		if (xfer == NULL) {
			k_msleep(1);
		}
	} while (xfer == NULL && retry--);

	if (xfer == NULL) {
		LOG_ERR("Failed to allocate transfer");
		return -ENOMEM;
	}

	if (setup != NULL) {
		memcpy(xfer->setup_pkt, setup, sizeof(struct usb_setup_packet));
		LOG_HEXDUMP_DBG(xfer->setup_pkt, 8U, "setup");
	}

	if (buf != NULL) {
		ret = usbh_xfer_buf_add(dev_ctx->udev, xfer, buf);
		if (ret) {
			goto submit_req_err;
		}
	}

	xfer->interval = cmd->submit.interval;
	cmd_nd->xfer = xfer;
	ret = usbh_xfer_enqueue(dev_ctx->udev, xfer);
	if (ret) {
		goto submit_req_err;
	}

	return 0;

submit_req_err:
	(void)uhc_xfer_unref(xfer);

	return ret;
}

#ifdef CONFIG_USBIP_READ_AHEAD

/* Line status errors of an FTDI packet: such a packet is never merged */
#define USBIP_FTDI_LSR_ERRORS	0x9E

static usbip_read_ahead_cb_t usbip_read_ahead_cb;

void usbip_set_read_ahead_cb(usbip_read_ahead_cb_t cb)
{
	usbip_read_ahead_cb = cb;
}

/* Answer a request of the client with data read ahead, or an error */
static void usbip_ra_reply(struct usbip_dev_ctx *const dev_ctx,
			   struct usbip_cmd_node *const cmd_nd, const int status,
			   const uint8_t *const data, const size_t len)
{
	const struct usbip_command *const cmd = &cmd_nd->cmd;
	struct usbip_return ret = {0};

	ret.hdr.command = net_htonl(USBIP_RET_SUBMIT);
	ret.hdr.seqnum = net_htonl(cmd->hdr.seqnum);
	ret.hdr.devid = net_htonl(cmd->hdr.devid);
	ret.hdr.direction = net_htonl(cmd->hdr.direction);
	ret.hdr.ep = net_htonl(dev_ctx->ra.ep);
	ret.submit.status = net_htonl(status);
	ret.submit.actual_length = net_htonl(len);
	ret.submit.start_frame = net_htonl(cmd->submit.start_frame);
	ret.submit.numof_iso_pkts = net_htonl(0xFFFFFFFFUL);

	if (usbip_send(dev_ctx->connfd, &ret, sizeof(ret)) != 0 ||
	    (len != 0 && usbip_send(dev_ctx->connfd, data, len) != 0)) {
		LOG_ERR("Send RET_SUBMIT failed, errno %d", errno);
	}

	k_mem_slab_free(&usbip_slab, (void *)cmd_nd);
}

static struct net_buf *usbip_ra_new_reply(struct usbip_read_ahead_ep *const ra)
{
	struct net_buf *buf;

	buf = net_buf_alloc_len(&usbip_pool, ra->len, K_NO_WAIT);
	if (buf == NULL) {
		LOG_WRN("No buffer for data read ahead on ep 0x%02x", ra->ep);
		return NULL;
	}

	if (ra->replies == NULL) {
		ra->replies = buf;
	} else {
		net_buf_frag_add(ra->replies, buf);
	}

	ra->count++;

	return buf;
}

/* Data with no framing: the replies are filled up in order */
static void usbip_ra_add_stream(struct usbip_read_ahead_ep *const ra, struct net_buf *const in)
{
	struct net_buf *last = ra->replies == NULL ? NULL : net_buf_frag_last(ra->replies);
	size_t n;

	while (in->len > 0) {
		if (last == NULL || net_buf_tailroom(last) == 0) {
			last = usbip_ra_new_reply(ra);
			if (last == NULL) {
				return;
			}
		}

		n = MIN(net_buf_tailroom(last), in->len);
		net_buf_add_mem(last, net_buf_pull_mem(in, n), n);
	}
}

/*
 * A packet of an FTDI converter, two status bytes then data. Its data goes on
 * in the last packet of the replies if that one is not full, has the same modem
 * status, and neither has a line error; else it starts a packet, after full
 * packets only. A packet with no data and no new status is not kept.
 */
static void usbip_ra_add_ftdi(struct usbip_read_ahead_ep *const ra,
			      const uint8_t *const pkt, const size_t len)
{
	struct net_buf *buf = ra->replies == NULL ? NULL : net_buf_frag_last(ra->replies);
	const uint8_t *data = pkt + 2;
	size_t n = len - 2;
	uint8_t *last = NULL;
	size_t last_len = 0;
	bool same;
	size_t k;

	if (buf != NULL && buf->len > 0) {
		last = buf->data + ROUND_DOWN(buf->len - 1U, ra->mps);
		last_len = buf->data + buf->len - last;
	}

	same = pkt[0] == ra->modem_status && (pkt[1] & USBIP_FTDI_LSR_ERRORS) == 0 &&
	       (last == NULL || (last[0] == pkt[0] && (last[1] & USBIP_FTDI_LSR_ERRORS) == 0));

	if (n == 0 && same) {
		if (last != NULL) {
			last[1] = pkt[1];
		}

		return;
	}

	ra->modem_status = pkt[0];

	if (same && last != NULL && last_len < ra->mps) {
		k = MIN(MIN(ra->mps - last_len, n), net_buf_tailroom(buf));
		net_buf_add_mem(buf, data, k);
		last[1] = pkt[1];
		data += k;
		n -= k;
		if (n == 0) {
			return;
		}
	}

	if (buf == NULL || buf->len % ra->mps != 0 || net_buf_tailroom(buf) < 2U + n) {
		buf = usbip_ra_new_reply(ra);
		if (buf == NULL) {
			return;
		}
	}

	net_buf_add_mem(buf, pkt, 2);
	net_buf_add_mem(buf, data, n);
}

/* Drop the data read ahead, and cancel the transfer in flight */
static void usbip_ra_flush(struct usbip_read_ahead_ep *const ra)
{
	if (ra->xfer != NULL) {
		(void)uhc_ep_dequeue(usbip_uhs_ctx.dev, ra->xfer);
		ra->xfer = NULL;
	}

	if (ra->replies != NULL) {
		net_buf_unref(ra->replies);
		ra->replies = NULL;
	}

	ra->count = 0;
	ra->err = 0;
	ra->modem_status = 0;
}

/* Stop reading ahead, the requests waiting are dropped without an answer */
static void usbip_ra_stop(struct usbip_dev_ctx *const dev_ctx)
{
	struct usbip_read_ahead_ep *const ra = &dev_ctx->ra;
	sys_dnode_t *node;

	while ((node = sys_dlist_get(&ra->waiting)) != NULL) {
		k_mem_slab_free(&usbip_slab, CONTAINER_OF(node, struct usbip_cmd_node, node));
	}

	usbip_ra_flush(ra);
	ra->ep = 0;
}

/* Answer the requests waiting, in order */
static void usbip_ra_serve(struct usbip_dev_ctx *const dev_ctx)
{
	struct usbip_read_ahead_ep *const ra = &dev_ctx->ra;
	struct usbip_cmd_node *cmd_nd;
	struct net_buf *reply;
	size_t len;

	while (!sys_dlist_is_empty(&ra->waiting) && ra->replies != NULL) {
		cmd_nd = CONTAINER_OF(sys_dlist_get(&ra->waiting), struct usbip_cmd_node, node);
		reply = ra->replies;
		len = MIN(reply->len, cmd_nd->cmd.submit.length);
		if (ra->mode == USBIP_READ_AHEAD_FTDI && len < reply->len) {
			len = ROUND_DOWN(len, ra->mps);
		}

		usbip_ra_reply(dev_ctx, cmd_nd, 0, reply->data, len);

		if (len == reply->len) {
			ra->replies = net_buf_frag_del(NULL, reply);
			ra->count--;
		} else {
			net_buf_pull(reply, len);
		}
	}

	/* After the data, the requests get the error, and reading ahead stops */
	if (ra->err != 0 && ra->replies == NULL && !sys_dlist_is_empty(&ra->waiting)) {
		while (!sys_dlist_is_empty(&ra->waiting)) {
			cmd_nd = CONTAINER_OF(sys_dlist_get(&ra->waiting), struct usbip_cmd_node,
					      node);
			usbip_ra_reply(dev_ctx, cmd_nd, ra->err, NULL, 0);
		}

		usbip_ra_stop(dev_ctx);
	}
}

static int usbip_ra_cb(struct usb_device *const udev, struct uhc_transfer *const xfer);

/* Keep a transfer queued on the endpoint while there is room for its data */
static void usbip_ra_arm(struct usbip_dev_ctx *const dev_ctx)
{
	struct usbip_read_ahead_ep *const ra = &dev_ctx->ra;
	struct usb_device *const udev = dev_ctx->udev;
	struct uhc_transfer *xfer;
	struct net_buf *buf = NULL;

	if (ra->ep == 0 || ra->xfer != NULL || ra->err != 0 ||
	    ra->count >= CONFIG_USBIP_READ_AHEAD_DEPTH) {
		return;
	}

	xfer = usbh_xfer_alloc(udev, ra->ep, usbip_ra_cb, dev_ctx);
	if (xfer != NULL) {
		buf = net_buf_alloc_len(&usbip_pool, ra->len, K_NO_WAIT);
	}

	if (buf == NULL || usbh_xfer_buf_add(udev, xfer, buf) != 0 ||
	    usbh_xfer_enqueue(udev, xfer) != 0) {
		LOG_ERR("Failed to read ahead on ep 0x%02x", ra->ep);
		if (buf != NULL) {
			net_buf_unref(buf);
		}

		if (xfer != NULL) {
			(void)uhc_xfer_unref(xfer);
		}

		ra->err = -ENOMEM;
		usbip_ra_serve(dev_ctx);
		return;
	}

	ra->xfer = xfer;
}

static int usbip_ra_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	struct usbip_dev_ctx *const dev_ctx = xfer->priv;
	struct usbip_read_ahead_ep *const ra = &dev_ctx->ra;
	struct net_buf *const buf = xfer->buf;

	k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);

	/* The data of a transfer cancelled by a flush is dropped */
	if (ra->xfer == xfer) {
		ra->xfer = NULL;

		if (xfer->err != 0) {
			LOG_WRN("Read ahead on ep 0x%02x failed, err %d", ra->ep, xfer->err);
			ra->err = xfer->err;
		} else if (ra->mode == USBIP_READ_AHEAD_FTDI) {
			for (size_t off = 0; off + 2U <= buf->len; off += ra->mps) {
				usbip_ra_add_ftdi(ra, buf->data + off,
						  MIN(ra->mps, buf->len - off));
			}
		} else {
			usbip_ra_add_stream(ra, buf);
		}

		usbip_ra_serve(dev_ctx);
		usbip_ra_arm(dev_ctx);
	}

	k_mutex_unlock(&dev_ctx->tx_lock);

	if (buf != NULL) {
		net_buf_unref(buf);
	}

	(void)uhc_xfer_unref(xfer);

	return 0;
}

/*
 * Requests that reset the endpoint stop reading ahead, unless requests of the
 * client wait. An FTDI reset or purge of the receive buffer drops the data read
 * ahead.
 */
static void usbip_ra_control(struct usbip_dev_ctx *const dev_ctx,
			     const struct usb_setup_packet *const setup)
{
	struct usbip_read_ahead_ep *const ra = &dev_ctx->ra;

	if (setup->RequestType.type == USB_REQTYPE_TYPE_STANDARD) {
		if (setup->bRequest != USB_SREQ_SET_CONFIGURATION &&
		    setup->bRequest != USB_SREQ_SET_INTERFACE &&
		    (setup->bRequest != USB_SREQ_CLEAR_FEATURE ||
		     setup->RequestType.recipient != USB_REQTYPE_RECIPIENT_ENDPOINT ||
		     sys_le16_to_cpu(setup->wIndex) != ra->ep)) {
			return;
		}

		if (sys_dlist_is_empty(&ra->waiting)) {
			usbip_ra_stop(dev_ctx);
			return;
		}
	} else if (ra->mode != USBIP_READ_AHEAD_FTDI || setup->bmRequestType != 0x40 ||
		   setup->bRequest != 0 || sys_le16_to_cpu(setup->wValue) > 1) {
		return;
	}

	usbip_ra_flush(ra);
	usbip_ra_arm(dev_ctx);
}

/* The interface an endpoint descriptor of the configuration belongs to */
static const struct usb_if_descriptor *usbip_ep_iface(const struct usb_device *const udev,
						      const struct usb_ep_descriptor *const desc)
{
	const struct usb_cfg_descriptor *const cfg = udev->cfg_desc;
	const uint8_t *p = udev->cfg_desc;
	const uint8_t *const end = (const uint8_t *)desc;
	const struct usb_if_descriptor *iface = NULL;

	if (cfg == NULL || end < p || end >= p + sys_le16_to_cpu(cfg->wTotalLength)) {
		return NULL;
	}

	while (p < end) {
		const struct usb_desc_header *const head = (const void *)p;

		if (head->bLength < sizeof(*head)) {
			return NULL;
		}

		if (head->bDescriptorType == USB_DESC_INTERFACE) {
			iface = (const void *)p;
		}

		p += head->bLength;
	}

	return iface;
}

/*
 * Take a request of the client, with the device lock held. Returns false if the
 * request is to be submitted to the device.
 */
static bool usbip_ra_submit(struct usbip_dev_ctx *const dev_ctx,
			    struct usbip_cmd_node *const cmd_nd, const uint8_t ep,
			    const struct usb_setup_packet *const setup)
{
	struct usbip_read_ahead_ep *const ra = &dev_ctx->ra;
	struct usb_device *const udev = dev_ctx->udev;
	const uint32_t len = cmd_nd->cmd.submit.length;
	const struct usb_ep_descriptor *desc;
	enum usbip_read_ahead mode;
	bool taken = false;
	uint16_t mps;

	k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);

	if (USB_EP_GET_IDX(ep) == 0U) {
		if (ra->ep != 0) {
			usbip_ra_control(dev_ctx, setup);
		}

		goto out;
	}

	if (ra->ep == 0) {
		if (!USB_EP_DIR_IS_IN(ep) || usbip_read_ahead_cb == NULL) {
			goto out;
		}

		desc = udev->ep_in[USB_EP_GET_IDX(ep)].desc;
		if (desc == NULL ||
		    (desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) != USB_EP_TYPE_BULK) {
			goto out;
		}

		mps = USB_MPS_EP_SIZE(sys_le16_to_cpu(desc->wMaxPacketSize));
		if (mps == 0U || len < mps || len % mps != 0U || len > UINT16_MAX) {
			goto out;
		}

		mode = usbip_read_ahead_cb(&udev->dev_desc, usbip_ep_iface(udev, desc));
		if (mode == USBIP_READ_AHEAD_NONE) {
			goto out;
		}

		LOG_INF("Read ahead on ep 0x%02x, %u bytes", ep, len);
		ra->ep = ep;
		ra->mps = mps;
		ra->len = len;
		ra->mode = mode;
	} else if (ra->ep != ep || len < ra->mps) {
		goto out;
	}

	sys_dlist_append(&ra->waiting, &cmd_nd->node);
	usbip_ra_serve(dev_ctx);
	usbip_ra_arm(dev_ctx);
	taken = true;

out:
	k_mutex_unlock(&dev_ctx->tx_lock);

	return taken;
}

/*
 * Unlink a request waiting for data read ahead, with the transmit lock held.
 * Once no request waits, the client has stopped reading: so does the service.
 */
static bool usbip_ra_unlink(struct usbip_dev_ctx *const dev_ctx, const uint32_t seqnum)
{
	struct usbip_read_ahead_ep *const ra = &dev_ctx->ra;
	struct usbip_cmd_node *cmd_nd;

	SYS_DLIST_FOR_EACH_CONTAINER(&ra->waiting, cmd_nd, node) {
		if (cmd_nd->cmd.hdr.seqnum == seqnum) {
			sys_dlist_remove(&cmd_nd->node);
			k_mem_slab_free(&usbip_slab, (void *)cmd_nd);
			if (sys_dlist_is_empty(&ra->waiting)) {
				usbip_ra_stop(dev_ctx);
			}

			return true;
		}
	}

	return false;
}

static inline bool usbip_ra_idle(const struct usbip_dev_ctx *const dev_ctx)
{
	return dev_ctx->ra.ep == 0;
}

#else

static inline bool usbip_ra_submit(struct usbip_dev_ctx *const dev_ctx,
				   struct usbip_cmd_node *const cmd_nd, const uint8_t ep,
				   const struct usb_setup_packet *const setup)
{
	return false;
}

static inline bool usbip_ra_unlink(struct usbip_dev_ctx *const dev_ctx, const uint32_t seqnum)
{
	return false;
}

static inline void usbip_ra_stop(struct usbip_dev_ctx *const dev_ctx)
{
}

static inline bool usbip_ra_idle(const struct usbip_dev_ctx *const dev_ctx)
{
	return true;
}

#endif /* CONFIG_USBIP_READ_AHEAD */

/*
 * A request larger than CONFIG_USBIP_SEGMENT_SIZE: its data is held outside
 * the USBIP pool, and goes through the pool in transfers of that size, one
 * after the other.
 */
struct usbip_seg {
	struct usbip_cmd_node *cmd_nd;
	/* Bytes transferred, and bytes of the transfer in flight */
	uint32_t done;
	uint32_t chunk;
	/* Bytes sent to the client, if the data is sent as it comes */
	uint32_t sent;
	uint8_t ep;
	bool external;
	bool stream;
	uint8_t data[];
};

BUILD_ASSERT(CONFIG_USBIP_SEGMENT_SIZE % 1024 == 0,
	     "Only the last transfer of a segmented request may end with a short packet");

#define BULK_ONLY_TRANSPORT	0x50

static struct usbip_seg *usbip_seg_alloc(const size_t len)
{
	struct usbip_seg *seg = NULL;
	bool external = false;

	if (IS_ENABLED(CONFIG_SHARED_MULTI_HEAP)) {
		seg = shared_multi_heap_alloc(SMH_REG_ATTR_EXTERNAL, sizeof(*seg) + len);
		external = seg != NULL;
	}

	if (seg == NULL) {
		seg = k_malloc(sizeof(*seg) + len);
	}

	if (seg != NULL) {
		seg->done = 0;
		seg->sent = 0;
		seg->external = external;
		seg->stream = false;
	}

	return seg;
}

/* Whether an endpoint belongs to a Bulk-Only Transport mass storage interface */
static bool usbip_ep_is_bot(struct usb_device *const udev, const uint8_t ep)
{
	const struct usb_cfg_descriptor *const cfg = udev->cfg_desc;
	const uint8_t *p = (const uint8_t *)cfg;
	const uint8_t *const end = p + sys_le16_to_cpu(cfg->wTotalLength);
	const struct usb_if_descriptor *if_d = NULL;

	while (p + sizeof(struct usb_desc_header) <= end && p[0] != 0U) {
		const struct usb_desc_header *const dh = (const void *)p;

		if (dh->bDescriptorType == USB_DESC_INTERFACE) {
			if_d = (const void *)p;
		} else if (dh->bDescriptorType == USB_DESC_ENDPOINT && if_d != NULL &&
			   ((const struct usb_ep_descriptor *)p)->bEndpointAddress == ep) {
			return if_d->bInterfaceClass == USB_BCC_MASS_STORAGE &&
			       if_d->bInterfaceProtocol == BULK_ONLY_TRANSPORT;
		}

		p += dh->bLength;
	}

	return false;
}

static void usbip_seg_ret(const struct usbip_seg *const seg, struct usbip_return *const ret,
			  const int status, const uint32_t length)
{
	const struct usbip_command *const cmd = &seg->cmd_nd->cmd;

	memset(ret, 0, sizeof(*ret));
	ret->hdr.command = net_htonl(USBIP_RET_SUBMIT);
	ret->hdr.seqnum = net_htonl(cmd->hdr.seqnum);
	ret->hdr.devid = net_htonl(cmd->hdr.devid);
	ret->hdr.direction = net_htonl(cmd->hdr.direction);
	ret->hdr.ep = net_htonl(seg->ep);
	ret->submit.status = net_htonl(status);
	ret->submit.actual_length = net_htonl(length);
	ret->submit.start_frame = net_htonl(cmd->submit.start_frame);
	ret->submit.numof_iso_pkts = net_htonl(0xFFFFFFFFUL);
}

/*
 * Whether a read can be sent as its data comes: nothing else may be sent
 * until it ends, so no other request may be pending.
 */
static bool usbip_stream_begin(struct usbip_seg *const seg)
{
	struct usbip_cmd_node *const cmd_nd = seg->cmd_nd;
	struct usbip_dev_ctx *const dev_ctx = cmd_nd->ctx;
	unsigned int key;
	bool alone;

	key = irq_lock();
	alone = !dev_ctx->stream_hold && usbip_ra_idle(dev_ctx) &&
		sys_dlist_peek_head(&dev_ctx->dlist) == &cmd_nd->node &&
		sys_dlist_peek_tail(&dev_ctx->dlist) == &cmd_nd->node;
	if (alone) {
		k_sem_reset(&dev_ctx->stream_end);
		dev_ctx->stream = seg;
	}
	irq_unlock(key);

	return alone;
}

/*
 * Keep replies from being sent as their data comes, and wait for the end of
 * one in progress, whose device ends it early if it holds the data back for
 * long. Called with no lock held: the completions go on meanwhile.
 */
static void usbip_stream_hold(struct usbip_dev_ctx *const dev_ctx, const bool hold)
{
	unsigned int key;

	key = irq_lock();
	dev_ctx->stream_hold = hold;
	irq_unlock(key);

	while (hold && dev_ctx->stream != NULL) {
		if (k_sem_take(&dev_ctx->stream_end, K_MSEC(USBIP_STREAM_WAIT_MS)) == 0) {
			continue;
		}

		k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);
		if (dev_ctx->stream != NULL) {
			LOG_WRN("Reply to seqnum %u ends early",
				dev_ctx->stream->cmd_nd->cmd.hdr.seqnum);
			(void)uhc_ep_dequeue(usbip_uhs_ctx.dev, dev_ctx->stream->cmd_nd->xfer);
		}
		k_mutex_unlock(&dev_ctx->tx_lock);
	}
}

/*
 * Send the data of a mass storage read as each transfer completes, while the
 * next one runs. The reply claims the requested length before the data is
 * in. If the device ends the data stage early, the rest is filled, as the
 * device itself may do (Bulk-Only Transport 1.0, 6.7.2), and the command
 * status wrapper that follows tells the client.
 */
static int usbip_seg_stream(struct usbip_seg *const seg, const uint8_t *const data,
			    const size_t len)
{
	const int connfd = seg->cmd_nd->ctx->connfd;
	struct usbip_return ret;

	if (seg->sent == 0) {
		usbip_seg_ret(seg, &ret, 0, seg->cmd_nd->cmd.submit.length);
		if (usbip_send(connfd, &ret, sizeof(ret)) != 0) {
			return -errno;
		}
	}

	if (usbip_send(connfd, data, len) != 0) {
		return -errno;
	}

	seg->sent += len;

	return 0;
}

static void usbip_seg_free(struct usbip_seg *const seg)
{
	if (seg == NULL) {
		return;
	}

	if (IS_ENABLED(CONFIG_SHARED_MULTI_HEAP) && seg->external) {
		shared_multi_heap_free(seg);
	} else {
		k_free(seg);
	}
}

/* Answer a segmented request, with the transmit lock held */
static void usbip_seg_finish(struct usbip_seg *const seg, const int err)
{
	struct usbip_cmd_node *const cmd_nd = seg->cmd_nd;
	struct usbip_dev_ctx *const dev_ctx = cmd_nd->ctx;
	const struct usbip_command *const cmd = &cmd_nd->cmd;
	struct usbip_return ret = {0};
	unsigned int key;
	bool unlinking;

	key = irq_lock();
	sys_dlist_remove(&cmd_nd->node);
	unlinking = cmd_nd->unlinking;
	irq_unlock(key);

	if (!usbip_session_open(cmd_nd)) {
		goto seg_finish_free;
	}

	if (seg->stream) {
		static const uint8_t fill[256];

		/* The reply claimed the requested length */
		while (seg->sent < cmd->submit.length) {
			const size_t n = MIN(sizeof(fill), cmd->submit.length - seg->sent);

			if (usbip_send(dev_ctx->connfd, fill, n) != 0) {
				LOG_ERR("Send RET_SUBMIT failed, errno %d", errno);
				break;
			}

			seg->sent += n;
		}
	} else if (err != -ECONNRESET) {
		/* A request that fails reports the data transferred before */
		usbip_seg_ret(seg, &ret, err, seg->done);
		if (usbip_send(dev_ctx->connfd, &ret, sizeof(ret)) != 0 ||
		    (USB_EP_DIR_IS_IN(seg->ep) && seg->done != 0 &&
		     usbip_send(dev_ctx->connfd, seg->data, seg->done) != 0)) {
			LOG_ERR("Send RET_SUBMIT failed, errno %d", errno);
		}
	}

	if (unlinking) {
		memset(&ret, 0, sizeof(ret));
		ret.hdr.command = net_htonl(USBIP_RET_UNLINK);
		ret.hdr.seqnum = net_htonl(cmd_nd->unlink_seqnum);
		ret.hdr.devid = net_htonl(cmd->hdr.devid);
		ret.unlink.status = net_htonl(err == -ECONNRESET && !seg->stream ?
					      -ECONNRESET : 0);

		if (usbip_send(dev_ctx->connfd, &ret, sizeof(ret)) != 0) {
			LOG_ERR("Send RET_UNLINK failed, errno %d", errno);
		}
	}

seg_finish_free:
	if (dev_ctx->stream == seg) {
		dev_ctx->stream = NULL;
		k_sem_give(&dev_ctx->stream_end);
	}

	k_mem_slab_free(&usbip_slab, (void *)cmd_nd);
	usbip_seg_free(seg);
}

static int usbip_seg_cb(struct usb_device *const udev, struct uhc_transfer *const xfer);

/* Queue the next transfer of a segmented request */
static int usbip_seg_next(struct usbip_seg *const seg, struct usb_device *const udev)
{
	struct usbip_cmd_node *const cmd_nd = seg->cmd_nd;
	const size_t n = MIN(CONFIG_USBIP_SEGMENT_SIZE, cmd_nd->cmd.submit.length - seg->done);
	struct uhc_transfer *xfer;
	struct net_buf *buf;
	unsigned int key;
	int ret;

	xfer = usbh_xfer_alloc(udev, seg->ep, usbip_seg_cb, seg);
	if (xfer == NULL) {
		return -ENOMEM;
	}

	buf = net_buf_alloc_len(&usbip_pool, n, K_NO_WAIT);
	if (buf == NULL) {
		(void)uhc_xfer_unref(xfer);
		return -ENOMEM;
	}

	if (USB_EP_DIR_IS_OUT(seg->ep)) {
		net_buf_add_mem(buf, &seg->data[seg->done], n);
	}

	ret = usbh_xfer_buf_add(udev, xfer, buf);
	if (ret == 0) {
		seg->chunk = n;
		xfer->interval = cmd_nd->cmd.submit.interval;
		key = irq_lock();
		cmd_nd->xfer = xfer;
		irq_unlock(key);
		ret = usbh_xfer_enqueue(udev, xfer);
	}

	if (ret != 0) {
		net_buf_unref(buf);
		(void)uhc_xfer_unref(xfer);
	}

	return ret;
}

static int usbip_seg_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	struct usbip_seg *const seg = xfer->priv;
	struct usbip_cmd_node *const cmd_nd = seg->cmd_nd;
	struct usbip_dev_ctx *const dev_ctx = cmd_nd->ctx;
	struct net_buf *const buf = xfer->buf;
	int err = xfer->err;
	bool more = false;
	size_t n = 0;
	uint32_t at;

	k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);

	if (USB_EP_DIR_IS_IN(seg->ep)) {
		n = buf->len;
	} else if (err == 0) {
		n = seg->chunk;
	}

	at = seg->done;
	seg->done += n;

	/* Until a short packet, an error, or the end of the request */
	if (err == 0 && n == seg->chunk && seg->done < cmd_nd->cmd.submit.length) {
		if (cmd_nd->unlinking || !usbip_session_open(cmd_nd)) {
			err = -ECONNRESET;
		} else {
			/* The next transfer runs while the data of this one is handled */
			err = usbip_seg_next(seg, udev);
			more = err == 0;
		}
	}

	if (USB_EP_DIR_IS_IN(seg->ep)) {
		if (seg->stream && at == 0) {
			seg->stream = more && usbip_stream_begin(seg);
		}

		if (seg->stream) {
			if (usbip_seg_stream(seg, buf->data, n) != 0) {
				LOG_ERR("Send RET_SUBMIT failed, errno %d", errno);
			}
		} else {
			memcpy(&seg->data[at], buf->data, n);
		}
	}

	if (!more) {
		usbip_seg_finish(seg, err);
	}

	k_mutex_unlock(&dev_ctx->tx_lock);

	net_buf_unref(buf);
	(void)uhc_xfer_unref(xfer);

	return 0;
}

static int usbip_handle_submit(struct usbip_dev_ctx *const dev_ctx,
			       struct usbip_command *const cmd)
{
	struct usbip_cmd_submit *submit = &cmd->submit;
	struct usb_setup_packet setup = {0};
	struct usbip_cmd_node *cmd_nd;
	struct usbip_seg *seg = NULL;
	struct net_buf *buf = NULL;
	unsigned int key;
	uint8_t ep;
	int ret;

	ret = zsock_recv(dev_ctx->connfd, submit, sizeof(*submit), ZSOCK_MSG_WAITALL);
	if (ret <= 0) {
		return ret == 0 ? -ENOTCONN : -errno;
	}

	usbip_ntoh_command(cmd);

	ep = cmd->hdr.ep;
	if (cmd->submit.length != 0) {
		if (USB_EP_GET_IDX(ep) == 0U) {
			buf = uhc_xfer_buf_alloc(usbip_uhs_ctx.dev, cmd->submit.length);
		} else if (CONFIG_USBIP_SEGMENT_SIZE != 0 &&
			   cmd->submit.length > CONFIG_USBIP_SEGMENT_SIZE) {
			seg = usbip_seg_alloc(cmd->submit.length);
		} else {
			buf = net_buf_alloc_len(&usbip_pool, cmd->submit.length, K_NO_WAIT);
		}

		if (buf == NULL && seg == NULL) {
			LOG_ERR("Failed to allocate net_buf");
			return -ENOMEM;
		}
	}

	if (cmd->hdr.direction == USBIP_DIR_OUT && cmd->submit.length != 0) {
		/* Receive data */
		ret = zsock_recv(dev_ctx->connfd,
				 seg != NULL ? seg->data : buf->data, cmd->submit.length,
				 ZSOCK_MSG_WAITALL);
		if (ret <= 0) {
			if (buf != NULL) {
				net_buf_unref(buf);
			}

			usbip_seg_free(seg);
			return ret == 0 ? -ENOTCONN : -errno;
		}

		if (buf != NULL) {
			net_buf_add(buf, cmd->submit.length);
		}
	}

	if (USB_EP_GET_IDX(ep) == 0U) {
		/* Setup packet */
		memcpy(&setup, cmd->submit.setup, sizeof(setup));
		ep = usb_reqtype_is_to_device(&setup) ? 0x00 : 0x80;
	} else {
		/* Set endpoint depending on direction */
		if (cmd->hdr.direction == USBIP_DIR_IN) {
			ep |= USB_EP_DIR_IN;
		}
	}

	LOG_INF("Handle SUBMIT devid %x seqnum %u length %u ep 0x%02x flags 0x%08x",
		cmd->hdr.devid, cmd->hdr.seqnum, cmd->submit.length, ep, cmd->submit.flags);

	if (k_mem_slab_alloc(&usbip_slab, (void **)&cmd_nd, K_MSEC(1000)) != 0) {
		LOG_ERR("Failed to allocate slab");
		if (buf != NULL) {
			net_buf_unref(buf);
		}

		usbip_seg_free(seg);
		return -ENOMEM;
	}

	/* Make a copy of the command and add it to the backlog */
	memcpy(&cmd_nd->cmd, cmd, sizeof(struct usbip_command));
	cmd_nd->ctx = dev_ctx;
	cmd_nd->session = dev_ctx->session;
	cmd_nd->unlinking = false;

	/* Its reply cannot go in the middle of one sent as its data comes */
	usbip_stream_hold(dev_ctx, true);

	/* The device cannot be removed until the transfer is queued */
	k_mutex_lock(&dev_ctx->lock, K_FOREVER);

	if (dev_ctx->udev == NULL || k_event_test(&dev_ctx->event, USBIP_REMOVED)) {
		ret = -ENODEV;
	} else {
		if (usbip_ra_submit(dev_ctx, cmd_nd, ep, &setup)) {
			/* Answered with data read ahead */
			usbip_stream_hold(dev_ctx, false);
			k_mutex_unlock(&dev_ctx->lock);
			if (buf != NULL) {
				net_buf_unref(buf);
			}

			usbip_seg_free(seg);
			return 0;
		}

		key = irq_lock();
		sys_dlist_append(&dev_ctx->dlist, &cmd_nd->node);
		irq_unlock(key);

		if (seg != NULL) {
			seg->cmd_nd = cmd_nd;
			seg->ep = ep;
			seg->stream = USB_EP_DIR_IS_IN(ep) && usbip_ep_is_bot(dev_ctx->udev, ep);
			ret = usbip_seg_next(seg, dev_ctx->udev);
		} else {
			ret = usbip_submit_req(cmd_nd, ep, &setup, buf);
		}

		if (ret != 0) {
			key = irq_lock();
			sys_dlist_remove(&cmd_nd->node);
			irq_unlock(key);
		}
	}

	usbip_stream_hold(dev_ctx, false);
	k_mutex_unlock(&dev_ctx->lock);

	if (ret != 0) {
		LOG_ERR("Failed to submit request %d", ret);
		k_mem_slab_free(&usbip_slab, (void *)cmd_nd);
		if (buf != NULL) {
			net_buf_unref(buf);
		}

		usbip_seg_free(seg);
		return ret;
	}

	LOG_INF("Append %u ep 0x%02x to list", cmd->hdr.seqnum, ep);
	if (buf != NULL) {
		LOG_HEXDUMP_DBG(buf->data, buf->len, "SUBMIT data");
	}

	return 0;
}

static int usbip_handle_unlink(struct usbip_dev_ctx *const dev_ctx,
			       struct usbip_command *const cmd)
{
	struct usbip_cmd_unlink *unlink = &cmd->unlink;
	struct uhc_transfer *xfer = NULL;
	struct usbip_return rsp;
	struct usbip_cmd_node *cmd_nd;
	unsigned int key;
	int ret;

	ret = zsock_recv(dev_ctx->connfd, unlink, sizeof(*unlink), ZSOCK_MSG_WAITALL);
	if (ret <= 0) {
		return ret == 0 ? -ENOTCONN : -errno;
	}

	memcpy(&rsp.hdr, &cmd->hdr, sizeof(rsp.hdr));
	rsp.hdr.command = net_htonl(USBIP_RET_UNLINK);

	usbip_ntoh_command(cmd);

	LOG_INF("Unlink request (seqnum %u) seqnum %u",
		cmd->hdr.seqnum, cmd->unlink.seqnum);

	memset(&rsp.unlink, 0, sizeof(rsp.unlink));

	/* Held until the reply is sent, the completion cannot free the node meanwhile */
	k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);

	/* A request waiting for data read ahead has no transfer */
	if (usbip_ra_unlink(dev_ctx, cmd->unlink.seqnum)) {
		rsp.unlink.status = net_htonl(-ECONNRESET);
	}

	key = irq_lock();
	SYS_DLIST_FOR_EACH_CONTAINER(&dev_ctx->dlist, cmd_nd, node) {
		if (cmd_nd->cmd.hdr.seqnum == cmd->unlink.seqnum) {
			cmd_nd->unlink_seqnum = cmd->hdr.seqnum;
			cmd_nd->unlinking = true;
			xfer = cmd_nd->xfer;
			break;
		}
	}
	irq_unlock(key);

	if (xfer != NULL) {
		/* The completion of the transfer replies */
		(void)uhc_ep_dequeue(usbip_uhs_ctx.dev, xfer);
		ret = 0;
	} else {
		/* Completed already, and its RET_SUBMIT sent */
		k_mutex_unlock(&dev_ctx->tx_lock);
		usbip_stream_hold(dev_ctx, true);
		k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);
		ret = usbip_send(dev_ctx->connfd, &rsp, sizeof(rsp));
		usbip_stream_hold(dev_ctx, false);
	}

	k_mutex_unlock(&dev_ctx->tx_lock);

	return ret;
}

static int usbip_handle_cmd(struct usbip_dev_ctx *const dev_ctx)
{
	struct zsock_pollfd pfd = {
		.fd = dev_ctx->connfd,
		.events = ZSOCK_POLLIN,
	};
	struct usbip_command cmd;
	int ret;

	/*
	 * Wait for the next command. The removal of the device shuts the
	 * socket down for reading, which ends the wait. Not all sockets
	 * support it, check for the removal periodically as well.
	 */
	do {
		if (k_event_test(&dev_ctx->event, USBIP_REMOVED)) {
			return -ENODEV;
		}

		ret = zsock_poll(&pfd, 1, USBIP_IDLE_CHECK_MS);
		if (ret < 0) {
			return -errno;
		}
	} while (ret == 0);

	ret = zsock_recv(dev_ctx->connfd, &cmd.hdr, sizeof(cmd.hdr), ZSOCK_MSG_WAITALL);
	if (ret <= 0) {
		return ret == 0 ? -ENOTCONN : -errno;
	}

	LOG_HEXDUMP_DBG((uint8_t *)&cmd.hdr, sizeof(cmd.hdr), "cmd.hdr");

	switch (net_ntohl(cmd.hdr.command)) {
	case USBIP_CMD_SUBMIT:
		ret = usbip_handle_submit(dev_ctx, &cmd);
		break;
	case USBIP_CMD_UNLINK:
		ret = usbip_handle_unlink(dev_ctx, &cmd);
		break;
	default:
		LOG_ERR("Unknown command: 0x%x", net_ntohl(cmd.hdr.command));
		break;
	}

	return ret;
}

/* Pending transfers are completed with -ECONNRESET */
static void usbip_dequeue_all(struct usbip_dev_ctx *const dev_ctx)
{
	struct usbip_cmd_node *cmd_nd;
	unsigned int key;

	key = irq_lock();
	SYS_DLIST_FOR_EACH_CONTAINER(&dev_ctx->dlist, cmd_nd, node) {
		(void)uhc_ep_dequeue(usbip_uhs_ctx.dev, cmd_nd->xfer);
	}
	irq_unlock(key);
}

static void usbip_close(struct usbip_dev_ctx *const dev_ctx)
{
	k_mutex_lock(&dev_ctx->lock, K_FOREVER);
	k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);

	/* Completions from now on see the connection closed */
	k_event_clear(&dev_ctx->event, USBIP_EXPORTED);

	/* On removal, the pending transfers have already been dequeued */
	if (!k_event_test(&dev_ctx->event, USBIP_REMOVED)) {
		usbip_dequeue_all(dev_ctx);
	}

	usbip_ra_stop(dev_ctx);
	k_mutex_unlock(&dev_ctx->tx_lock);

	zsock_close(dev_ctx->connfd);

	k_mutex_unlock(&dev_ctx->lock);
}

static void usbip_thread_cmd(void *const a, void *const b, void *const c)
{
	struct usbip_dev_ctx *dev_ctx = a;
	int ret;

	LOG_INF("CMD thread started");
	while (true) {
		k_event_wait(&dev_ctx->event, USBIP_EXPORTED, false, K_FOREVER);

		ret = usbip_handle_cmd(dev_ctx);

		if (ret) {
			usbip_close(dev_ctx);
			LOG_INF("CMD connection closed, errno %d", ret);
		}
	}
}

static int usbip_class_init(struct usbh_class_data *const c_data)
{
	ARG_UNUSED(c_data);

	return 0;
}

static int usbip_class_probe(struct usbh_class_data *const c_data, struct usb_device *const udev,
			     const uint8_t iface)
{
	struct usbip_dev_ctx *const dev_ctx = c_data->priv;

	/* Only whole devices, hubs are left to the hub class */
	if (iface != USBH_CLASS_IFNUM_DEVICE || udev->dev_desc.bDeviceClass == USB_HUB_CLASS_CODE) {
		return -ENOTSUP;
	}

	k_mutex_lock(&dev_ctx->lock, K_FOREVER);
	dev_ctx->udev = udev;
	k_mutex_unlock(&dev_ctx->lock);

	LOG_INF("USB device %u can be exported", udev->addr);

	return 0;
}

static int usbip_class_removed(struct usbh_class_data *const c_data)
{
	struct usbip_dev_ctx *const dev_ctx = c_data->priv;

	k_mutex_lock(&dev_ctx->lock, K_FOREVER);

	if (k_event_test(&dev_ctx->event, USBIP_EXPORTED)) {
		/* Reading from the socket returns end of file, the connection is closed */
		k_mutex_lock(&dev_ctx->tx_lock, K_FOREVER);
		k_event_post(&dev_ctx->event, USBIP_REMOVED);
		usbip_dequeue_all(dev_ctx);
		usbip_ra_stop(dev_ctx);
		k_mutex_unlock(&dev_ctx->tx_lock);
		(void)zsock_shutdown(dev_ctx->connfd, ZSOCK_SHUT_RD);
	}

	dev_ctx->udev = NULL;
	k_mutex_unlock(&dev_ctx->lock);

	LOG_INF("USB device %u removed", c_data->udev->addr);

	return 0;
}

static void usbip_busid(const struct usb_device *const udev, const uint32_t busnum,
			char *const busid, const size_t len)
{
	snprintf(busid, len, "%u-%u", busnum, udev->addr);
}

/* Device list entry, filled with the context lock held and sent without it */
static struct {
	struct usbip_devlist_data dev;
	struct usbip_devlist_iface_data ifaces[UHC_INTERFACES_MAX];
	uint8_t num_ifaces;
} usbip_entry;

static void usbip_fill_entry(struct usb_device *const udev, const uint32_t busnum)
{
	struct usbip_devlist_data *const devlist = &usbip_entry.dev;
	struct usb_device_descriptor *d_desc = &udev->dev_desc;
	struct usb_cfg_descriptor *c_desc = udev->cfg_desc;
	const uint32_t devnum = udev->addr;

	devlist->busnum = net_htonl(busnum);
	devlist->devnum = net_htonl(devnum);

	devlist->speed = net_htonl(udev->speed);
	devlist->idVendor = net_htons(d_desc->idVendor);
	devlist->idProduct = net_htons(d_desc->idProduct);
	devlist->bcdDevice = net_htons(d_desc->bcdDevice);
	devlist->bDeviceClass = d_desc->bDeviceClass;
	devlist->bDeviceSubClass = d_desc->bDeviceSubClass;
	devlist->bDeviceProtocol = d_desc->bDeviceProtocol;

	devlist->bConfigurationValue = c_desc->bConfigurationValue;
	devlist->bNumConfigurations = d_desc->bNumConfigurations;
	devlist->bNumInterfaces = c_desc->bNumInterfaces;

	usbip_busid(udev, busnum, devlist->busid, sizeof(devlist->busid));
	snprintf(devlist->path, sizeof(devlist->path), USBIP_DEFAULT_PATH "%s", devlist->busid);

	LOG_INF("bLength\t\t\t%u", c_desc->bLength);
	LOG_INF("bDescriptorType\t\t%u", c_desc->bDescriptorType);
	LOG_INF("wTotalLength\t\t%u", c_desc->wTotalLength);
	LOG_INF("bNumInterfaces\t\t%u", c_desc->bNumInterfaces);
	LOG_INF("bConfigurationValue\t%u", c_desc->bConfigurationValue);
	LOG_INF("iConfiguration\t\t%u", c_desc->iConfiguration);
	LOG_INF("bmAttributes\t\t%02x", c_desc->bmAttributes);
	LOG_INF("bMaxPower\t\t%u mA", c_desc->bMaxPower * 2);

	usbip_entry.num_ifaces = MIN(c_desc->bNumInterfaces, UHC_INTERFACES_MAX);
	for (unsigned int i = 0; i < usbip_entry.num_ifaces; i++) {
		struct usb_if_descriptor *if_d = (void *)udev->ifaces[i].dhp;
		struct usbip_devlist_iface_data *const iface = &usbip_entry.ifaces[i];

		LOG_DBG("bInterfaceNumber %u", if_d->bInterfaceNumber);

		iface->bInterfaceClass = if_d->bInterfaceClass;
		iface->bInterfaceSubClass = if_d->bInterfaceSubClass;
		iface->bInterfaceProtocol = if_d->bInterfaceProtocol;
		iface->padding = 0U;
	}
}

/*
 * Fill the entry of the device bound to the context, if there is one. If busid
 * is not NULL, only if the device has this bus ID and is not exported.
 */
static bool usbip_take_entry(struct usbip_dev_ctx *const dev_ctx, const uint32_t busnum,
			     const char *const busid)
{
	bool found = false;
	char my_busid[32];

	k_mutex_lock(&dev_ctx->lock, K_FOREVER);

	if (dev_ctx->udev != NULL) {
		if (busid == NULL) {
			found = true;
		} else if (!k_event_test(&dev_ctx->event, USBIP_EXPORTED)) {
			usbip_busid(dev_ctx->udev, busnum, my_busid, sizeof(my_busid));
			found = strncmp(busid, my_busid, sizeof(my_busid)) == 0;
		}
	}

	if (found) {
		usbip_fill_entry(dev_ctx->udev, busnum);
	}

	k_mutex_unlock(&dev_ctx->lock);

	return found;
}

static int usbip_send_entry(int connfd, const bool ifaces)
{
	int err;

	err = usbip_send(connfd, &usbip_entry.dev, sizeof(usbip_entry.dev));
	if (err != 0 || !ifaces) {
		return err;
	}

	return usbip_send(connfd, usbip_entry.ifaces,
			  usbip_entry.num_ifaces * sizeof(usbip_entry.ifaces[0]));
}

static int usbip_handle_devlist(struct usbip_bus_ctx *const bus_ctx, int connfd)
{
	struct usbip_devlist_header rep_hdr = {
		.version = net_htons(USBIP_VERSION),
		.code = net_htons(USBIP_OP_REP_DEVLIST),
		.status = 0,
	};
	uint32_t ndev = 0;
	int err;

	for (unsigned int i = 0; i < CONFIG_USBIP_DEVICES_COUNT; i++) {
		struct usbip_dev_ctx *const dev_ctx = &bus_ctx->devs[i];

		k_mutex_lock(&dev_ctx->lock, K_FOREVER);
		if (dev_ctx->udev != NULL) {
			ndev++;
		}
		k_mutex_unlock(&dev_ctx->lock);
	}

	rep_hdr.ndev = net_htonl(ndev);
	/* Send reply header with the number of USB devices  */
	err = usbip_send(connfd, &rep_hdr, sizeof(rep_hdr));
	if (err != 0) {
		return err;
	}

	/* A device removed in the meantime leaves the list short */
	for (unsigned int i = 0; i < CONFIG_USBIP_DEVICES_COUNT && ndev > 0; i++) {
		if (!usbip_take_entry(&bus_ctx->devs[i], bus_ctx->busnum, NULL)) {
			continue;
		}

		err = usbip_send_entry(connfd, true);
		if (err != 0) {
			return err;
		}

		ndev--;
	}

	return 0;
}

static int usbip_handle_import(struct usbip_bus_ctx *const bus_ctx, int connfd)
{
	struct usbip_req_header rep_hdr = {
		.version = net_htons(USBIP_VERSION),
		.code = net_htons(USBIP_OP_REP_IMPORT),
		.status = 0,
	};
	struct usbip_dev_ctx *dev_ctx = NULL;
	net_socklen_t peer_len;
	char busid[32];
	int ret;

	ret = zsock_recv(connfd, &busid, sizeof(busid), ZSOCK_MSG_WAITALL);
	if (ret <= 0) {
		return ret == 0 ? -ENOTCONN : -errno;
	}

	busid[sizeof(busid) - 1] = '\0';

	for (unsigned int i = 0; i < CONFIG_USBIP_DEVICES_COUNT; i++) {
		if (usbip_take_entry(&bus_ctx->devs[i], bus_ctx->busnum, busid)) {
			dev_ctx = &bus_ctx->devs[i];
			break;
		}
	}

	if (dev_ctx == NULL) {
		rep_hdr.status = net_htonl(-1);
		LOG_ERR("No USB device with busid %s to export", busid);
	}

	ret = usbip_send(connfd, &rep_hdr, sizeof(rep_hdr));
	if (ret != 0) {
		return ret;
	}

	if (dev_ctx == NULL) {
		return -ENODEV;
	}

	ret = usbip_send_entry(connfd, false);
	if (ret) {
		return ret;
	}

#if defined(CONFIG_USBIP_RECV_WINDOW) && CONFIG_USBIP_RECV_WINDOW > 0
	int window = CONFIG_USBIP_RECV_WINDOW;

	if (zsock_setsockopt(connfd, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVBUF, &window,
			     sizeof(window)) < 0) {
		LOG_WRN("setsockopt() failed: %s", strerror(errno));
	}
#endif

	k_mutex_lock(&dev_ctx->lock, K_FOREVER);
	dev_ctx->connfd = connfd;
	dev_ctx->session++;
	dev_ctx->since = k_uptime_get();
	peer_len = sizeof(dev_ctx->peer);
	if (zsock_getpeername(connfd, &dev_ctx->peer, &peer_len) != 0) {
		memset(&dev_ctx->peer, 0, sizeof(dev_ctx->peer));
	}

	k_event_clear(&dev_ctx->event, USBIP_REMOVED);
	k_event_post(&dev_ctx->event, USBIP_EXPORTED);
	k_mutex_unlock(&dev_ctx->lock);

	LOG_INF("USB device %s exported", busid);

	return 0;
}

int usbip_get_sessions(struct usbip_session_info *const info, const int max)
{
	struct usbip_bus_ctx *const bus_ctx = &default_bus_ctx;
	int n = 0;

	for (unsigned int i = 0; i < CONFIG_USBIP_DEVICES_COUNT && n < max; i++) {
		struct usbip_dev_ctx *const dev_ctx = &bus_ctx->devs[i];
		uint32_t events;

		k_mutex_lock(&dev_ctx->lock, K_FOREVER);

		events = k_event_test(&dev_ctx->event, USBIP_EXPORTED | USBIP_REMOVED);
		if (dev_ctx->udev != NULL && events == USBIP_EXPORTED) {
			usbip_busid(dev_ctx->udev, bus_ctx->busnum, info[n].busid,
				    sizeof(info[n].busid));
			info[n].peer = dev_ctx->peer;
			info[n].since_ms = dev_ctx->since;
			n++;
		}

		k_mutex_unlock(&dev_ctx->lock);
	}

	return n;
}

bool usbip_device_offered(const struct usb_device *const udev)
{
	bool offered = false;

	for (unsigned int i = 0; i < CONFIG_USBIP_DEVICES_COUNT && !offered; i++) {
		struct usbip_dev_ctx *const dev_ctx = &default_bus_ctx.devs[i];

		k_mutex_lock(&dev_ctx->lock, K_FOREVER);
		offered = udev != NULL && dev_ctx->udev == udev;
		k_mutex_unlock(&dev_ctx->lock);
	}

	return offered;
}

static int usbip_handle_connection(struct usbip_bus_ctx *const bus_ctx, int connfd)
{
	struct usbip_req_header hdr;
	int ret;

	ret = zsock_recv(connfd, &hdr, sizeof(hdr), ZSOCK_MSG_WAITALL);
	if (ret <= 0) {
		return ret == 0 ? -ENOTCONN : -errno;
	}

	LOG_HEXDUMP_DBG((uint8_t *)&hdr, sizeof(hdr), "header");
	LOG_INF("Code: 0x%x", net_ntohs(hdr.code));

	switch (net_ntohs(hdr.code)) {
	case USBIP_OP_REQ_DEVLIST:
		ret = usbip_handle_devlist(bus_ctx, connfd);
		zsock_close(connfd);
		break;
	case USBIP_OP_REQ_IMPORT:
		ret = usbip_handle_import(bus_ctx, connfd);
		if (ret) {
			zsock_close(connfd);
		}
		break;
	default:
		LOG_ERR("Unknown request: 0x%x", net_ntohs(hdr.code));
		ret = -1;
		break;
	}

	return ret;
}

static void usbip_thread_handler(void *const a, void *const b, void *const c)
{
	struct usbip_bus_ctx *const bus_ctx = a;
	struct net_sockaddr_in srv;
	int listenfd;
	int connfd;
	int reuse = 1;
	int nodelay = 1;

	LOG_DBG("Started connection handling thread");

	listenfd = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	if (listenfd < 0) {
		LOG_ERR("socket() failed: %s", strerror(errno));
		return;
	}

	if (zsock_setsockopt(listenfd, ZSOCK_SOL_SOCKET, ZSOCK_SO_REUSEADDR,
			     (const char *)&reuse, sizeof(reuse)) < 0) {
		LOG_INF("setsockopt() failed: %s", strerror(errno));
	}

	srv.sin_family = NET_AF_INET;
	srv.sin_addr.s_addr = net_htonl(NET_INADDR_ANY);
	srv.sin_port = net_htons(USBIP_PORT);

	if (zsock_bind(listenfd, (struct net_sockaddr *)&srv, sizeof(srv)) < 0) {
		LOG_ERR("bind() failed: %s", strerror(errno));
		return;
	}

	if (zsock_listen(listenfd, 1) < 0) {
		LOG_ERR("listen() failed: %s", strerror(errno));
		return;
	}

	while (true) {
		struct net_sockaddr_in client_addr;
		net_socklen_t client_addr_len = sizeof(client_addr);
		char addr_str[NET_INET_ADDRSTRLEN];
		int err;

		connfd = zsock_accept(listenfd, (struct net_sockaddr *)&client_addr,
				      &client_addr_len);
		if (connfd < 0) {
			LOG_ERR("accept() failed: %d", errno);
			continue;
		}

		/* A reply is sent as a header and its data, do not hold the data back */
		if (zsock_setsockopt(connfd, NET_IPPROTO_TCP, ZSOCK_TCP_NODELAY,
				     &nodelay, sizeof(nodelay)) < 0) {
			LOG_WRN("setsockopt() failed: %s", strerror(errno));
		}

		zsock_inet_ntop(client_addr.sin_family, &client_addr.sin_addr,
				addr_str, sizeof(addr_str));
		LOG_INF("Connection: %s", addr_str);

		err = usbip_handle_connection(bus_ctx, connfd);
		LOG_INF("Connection from %s closed, errno %d", addr_str, err);
	}
}

/*
 * We are just using a standard host controller, which is fine to get USBIP
 * support working and stable, but it needs a better solution in the future.
 */
static int usbip_init(void)
{
	struct usbip_bus_ctx *const bus_ctx = &default_bus_ctx;
	int err;

	/* The contexts are class instances, ready before the host support */
	for (int i = 0; i < CONFIG_USBIP_DEVICES_COUNT; i++) {
		struct usbip_dev_ctx *ctx = &bus_ctx->devs[i];

		/* busnum << 16 | devnum */
		ctx->devid = (1U << 16) | i;
		k_mutex_init(&ctx->lock);
		k_mutex_init(&ctx->tx_lock);
		sys_dlist_init(&ctx->dlist);
		IF_ENABLED(CONFIG_USBIP_READ_AHEAD, (sys_dlist_init(&ctx->ra.waiting);))
		k_event_init(&ctx->event);
		k_sem_init(&ctx->stream_end, 0, 1);
	}

	bus_ctx->uhs_ctx = &usbip_uhs_ctx;
	bus_ctx->busnum = 1;

	err = usbh_init(&usbip_uhs_ctx);
	if (err) {
		LOG_ERR("Failed to initialize host support");
		return err;
	}

	err = usbh_enable(&usbip_uhs_ctx);
	if (err) {
		LOG_ERR("Failed to enable host support");
		return err;
	}

	err = uhc_sof_enable(usbip_uhs_ctx.dev);
	if (err) {
		LOG_ERR("Failed to start SoF");
		return err;
	}

	LOG_INF("Host controller enabled");

	for (int i = 0; i < CONFIG_USBIP_DEVICES_COUNT; i++) {
		struct usbip_dev_ctx *ctx = &bus_ctx->devs[i];

		k_thread_create(&ctx->thread, dev_thread_stacks[i],
				K_KERNEL_STACK_SIZEOF(dev_thread_stacks[i]),
				usbip_thread_cmd, ctx, NULL, NULL,
				K_PRIO_COOP(3), 0, K_NO_WAIT);
	}

	k_thread_create(&usbip_thread, usbip_thread_stack,
			K_KERNEL_STACK_SIZEOF(usbip_thread_stack),
			usbip_thread_handler, bus_ctx, NULL, NULL,
			K_PRIO_COOP(2), 0, K_NO_WAIT);

	return 0;
}

SYS_INIT(usbip_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEVICE);
