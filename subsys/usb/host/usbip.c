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

/* Hubs between the root port and a device, at most (USB 2.0, 4.1.1) */
#define USBIP_HUB_TIERS_MAX	5

#define USBIP_EXPORTED		BIT(0)
/* The exported device has been removed */
#define USBIP_REMOVED		BIT(1)

/* How often a connection waiting for a command checks for the device removal */
#define USBIP_IDLE_CHECK_MS	250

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

static int usbip_handle_submit(struct usbip_dev_ctx *const dev_ctx,
			       struct usbip_command *const cmd)
{
	struct usbip_cmd_submit *submit = &cmd->submit;
	struct usb_setup_packet setup = {0};
	struct usbip_cmd_node *cmd_nd;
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
		} else {
			buf = net_buf_alloc_len(&usbip_pool, cmd->submit.length, K_NO_WAIT);
		}

		if (buf == NULL) {
			LOG_ERR("Failed to allocate net_buf");
			return -ENOMEM;
		}
	}

	if (cmd->hdr.direction == USBIP_DIR_OUT && cmd->submit.length != 0) {
		/* Receive data */
		ret = zsock_recv(dev_ctx->connfd,
				 buf->data, cmd->submit.length,
				 ZSOCK_MSG_WAITALL);
		if (ret <= 0) {
			net_buf_unref(buf);
			return ret == 0 ? -ENOTCONN : -errno;
		}

		net_buf_add(buf, cmd->submit.length);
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

		return -ENOMEM;
	}

	/* Make a copy of the command and add it to the backlog */
	memcpy(&cmd_nd->cmd, cmd, sizeof(struct usbip_command));
	cmd_nd->ctx = dev_ctx;
	cmd_nd->session = dev_ctx->session;
	cmd_nd->unlinking = false;

	/* The device cannot be removed until the transfer is queued */
	k_mutex_lock(&dev_ctx->lock, K_FOREVER);

	if (dev_ctx->udev == NULL || k_event_test(&dev_ctx->event, USBIP_REMOVED)) {
		ret = -ENODEV;
	} else {
		key = irq_lock();
		sys_dlist_append(&dev_ctx->dlist, &cmd_nd->node);
		irq_unlock(key);

		ret = usbip_submit_req(cmd_nd, ep, &setup, buf);
		if (ret != 0) {
			key = irq_lock();
			sys_dlist_remove(&cmd_nd->node);
			irq_unlock(key);
		}
	}

	k_mutex_unlock(&dev_ctx->lock);

	if (ret != 0) {
		LOG_ERR("Failed to submit request %d", ret);
		k_mem_slab_free(&usbip_slab, (void *)cmd_nd);
		if (buf != NULL) {
			net_buf_unref(buf);
		}

		return ret;
	}

	LOG_INF("Append %u ep 0x%02x to list", cmd->hdr.seqnum, ep);
	if (cmd->submit.length != 0) {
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
		ret = usbip_send(dev_ctx->connfd, &rsp, sizeof(rsp));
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

	/* On removal, the pending transfers have already been dequeued */
	if (!k_event_test(&dev_ctx->event, USBIP_REMOVED)) {
		usbip_dequeue_all(dev_ctx);
	}

	zsock_close(dev_ctx->connfd);
	k_event_clear(&dev_ctx->event, USBIP_EXPORTED);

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
		usbip_dequeue_all(dev_ctx);
		k_event_post(&dev_ctx->event, USBIP_REMOVED);
		(void)zsock_shutdown(dev_ctx->connfd, ZSOCK_SHUT_RD);
	}

	dev_ctx->udev = NULL;
	k_mutex_unlock(&dev_ctx->lock);

	LOG_INF("USB device %u removed", c_data->udev->addr);

	return 0;
}

/*
 * Name the device by its place on the bus: "1-1" on the root port, "1-1.3" on
 * port 3 of a hub there, "1-1.3.2" one hub further. Unlike the address, it
 * does not change when the device is enumerated again.
 */
static void usbip_busid(const struct usb_device *const udev, const uint32_t busnum,
			char *const busid, const size_t len)
{
	const struct usb_device *dev = udev;
	uint8_t ports[USBIP_HUB_TIERS_MAX];
	size_t n = 0;
	int pos;

	for (; dev->hub != NULL && n < ARRAY_SIZE(ports); dev = dev->hub) {
		ports[n++] = dev->hub_port;
	}

	pos = snprintf(busid, len, "%u-1", busnum);
	while (n > 0 && pos > 0 && (size_t)pos < len) {
		pos += snprintf(busid + pos, len - pos, ".%u", ports[--n]);
	}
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

	k_mutex_lock(&dev_ctx->lock, K_FOREVER);
	dev_ctx->connfd = connfd;
	dev_ctx->session++;
	k_event_clear(&dev_ctx->event, USBIP_REMOVED);
	k_event_post(&dev_ctx->event, USBIP_EXPORTED);
	k_mutex_unlock(&dev_ctx->lock);

	LOG_INF("USB device %s exported", busid);

	return 0;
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
		k_event_init(&ctx->event);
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
