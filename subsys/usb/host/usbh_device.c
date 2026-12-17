/*
 * SPDX-FileCopyrightText: Copyright Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/drivers/usb/uhc.h>

#include "usbh_device.h"
#include "usbh_ch9.h"
#include "class/usbh_hub.h"
#include "usbh_desc.h"
#include "usbh_host.h"
#include "usbh_class.h"
#include "usbh_device_lifecycle.h"

#include <zephyr/logging/log.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/toolchain.h>

LOG_MODULE_REGISTER(usbh_dev, CONFIG_USBH_LOG_LEVEL);

__weak void usbh_device_configured_notify(struct usb_device *udev)
{
	ARG_UNUSED(udev);
}

__weak void usbh_device_disconnecting_notify(struct usb_device *udev)
{
	ARG_UNUSED(udev);
}

__weak void usbh_device_removed_notify(struct usb_device *udev)
{
	ARG_UNUSED(udev);
}

K_MEM_SLAB_DEFINE_STATIC_TYPE(usb_device_slab, struct usb_device, CONFIG_USBH_USB_DEVICE_MAX);

K_HEAP_DEFINE(usb_device_heap, CONFIG_USBH_USB_DEVICE_HEAP);

#define USBH_BULK_UNPLUG_DEFER_MS 50

/**
 * Deferred bulk-unplug targets a hub downstream port, not a @c usb_device
 * pointer (the device object may be freed before the work runs).
 */
struct bulk_unplug_defer {
	struct usbh_context *ctx;
	struct usb_device *hub;
	uint8_t hub_port;
};

static struct bulk_unplug_defer bulk_unplug_defer_slot;
static struct k_work_delayable bulk_unplug_work;

static bool bulk_unplug_defer_active(const struct bulk_unplug_defer *d)
{
	return d->ctx != NULL && d->hub != NULL && d->hub_port != 0U;
}

static void bulk_unplug_defer_clear(void)
{
	bulk_unplug_defer_slot.ctx = NULL;
	bulk_unplug_defer_slot.hub = NULL;
	bulk_unplug_defer_slot.hub_port = 0U;
}

static void bulk_unplug_defer_cancel_for(const struct usb_device *udev)
{
	if (udev == NULL || !bulk_unplug_defer_active(&bulk_unplug_defer_slot)) {
		return;
	}

	if (bulk_unplug_defer_slot.ctx == udev->ctx && bulk_unplug_defer_slot.hub == udev->hub &&
	    bulk_unplug_defer_slot.hub_port == udev->hub_port) {
		(void)k_work_cancel_delayable(&bulk_unplug_work);
		bulk_unplug_defer_clear();
	}
}

static void bulk_unplug_work_fn(struct k_work *work)
{
	struct usbh_context *ctx;
	struct usb_device *hub;
	uint8_t hub_port;
	struct usb_device *udev;

	ARG_UNUSED(work);

	if (!bulk_unplug_defer_active(&bulk_unplug_defer_slot)) {
		return;
	}

	ctx = bulk_unplug_defer_slot.ctx;
	hub = bulk_unplug_defer_slot.hub;
	hub_port = bulk_unplug_defer_slot.hub_port;
	bulk_unplug_defer_clear();

	udev = usbh_device_find_by_port(ctx, hub, hub_port);
	if (udev == NULL) {
		usbh_hub_force_port_scan(hub, hub_port);
		return;
	}

	if (atomic_test_bit(&udev->lifecycle, USBH_DEV_LC_REMOVED)) {
		usbh_hub_force_port_scan(hub, hub_port);
		return;
	}

	LOG_INF("bulk transport error on addr %u — disconnect hub port %u + rescan", udev->addr,
		hub_port);

	usbh_device_disconnect(ctx, udev);
	usbh_hub_force_port_scan(hub, hub_port);
}

void usbh_device_notify_bulk_transport_error(struct usb_device *udev)
{
	if (udev == NULL || udev->hub == NULL || udev->hub_port == 0U) {
		return;
	}

	bulk_unplug_defer_slot.ctx = udev->ctx;
	bulk_unplug_defer_slot.hub = udev->hub;
	bulk_unplug_defer_slot.hub_port = udev->hub_port;
	(void)k_work_reschedule(&bulk_unplug_work, K_MSEC(USBH_BULK_UNPLUG_DEFER_MS));
}

static int bulk_unplug_work_init(void)
{
	k_work_init_delayable(&bulk_unplug_work, bulk_unplug_work_fn);

	return 0;
}

SYS_INIT(bulk_unplug_work_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

static void release_device_address(struct usbh_context *const uhs_ctx, uint8_t addr);

static struct usb_device *device_find_root_by_port_locked(struct usbh_context *const ctx,
							  uint8_t port)
{
	struct usb_device *udev;

	SYS_DLIST_FOR_EACH_CONTAINER(&ctx->udevs, udev, node) {
		if (udev->hub == NULL && udev->hub_port == port) {
			return udev;
		}
	}

	return NULL;
}

static struct usb_device *device_get_root_locked(struct usbh_context *const ctx)
{
	struct usb_device *udev;
	struct usb_device *best = NULL;
	uint8_t best_port = 0U;

	SYS_DLIST_FOR_EACH_CONTAINER(&ctx->udevs, udev, node) {
		if (udev->hub != NULL) {
			continue;
		}

		if (best == NULL || udev->hub_port < best_port) {
			best = udev;
			best_port = udev->hub_port;
		}
	}

	return best;
}

static struct usb_device *disconnect_claim_locked(struct usbh_context *const ctx,
						  struct usb_device *udev)
{
	if (udev == NULL) {
		return NULL;
	}

	if (atomic_test_bit(&udev->lifecycle, USBH_DEV_LC_REMOVED)) {
		return NULL;
	}

	if (!sys_dnode_is_linked(&udev->node)) {
		return NULL;
	}

	if (!usbh_device_lifecycle_begin_disconnect(udev)) {
		return NULL;
	}

	sys_dlist_remove(&udev->node);
	ctx->root = device_get_root_locked(ctx);

	return udev;
}

static void device_teardown_after_claim(struct usb_device *udev, bool notify)
{
	bulk_unplug_defer_cancel_for(udev);

	if (udev->hub != NULL) {
		usbh_hub_orphan_port_child(udev);
	}

	if (notify) {
		usbh_device_disconnecting_notify(udev);
	}

	usbh_class_remove_all(udev);

	usbh_device_lifecycle_wait_drained(udev);

	if (notify) {
		barrier_dmem_fence_full();
		usbh_device_removed_notify(udev);
	}

	usbh_device_free(udev);

	LOG_DBG("Device removed");
}

struct usb_device *usbh_device_alloc_port(struct usbh_context *const uhs_ctx,
					  struct usb_device *hub, uint8_t hub_port)
{
	struct usb_device *udev;

	if (k_mem_slab_alloc(&usb_device_slab, (void **)&udev, K_NO_WAIT)) {
		LOG_ERR("Failed to allocate USB device memory");
		return NULL;
	}

	memset(udev, 0, sizeof(struct usb_device));
	udev->ctx = uhs_ctx;
	udev->hub = hub;
	udev->hub_port = hub_port;
	udev->level = (hub != NULL) ? (uint8_t)(hub->level + 1U) : 1U;
	k_mutex_init(&udev->mutex);
	usbh_device_lifecycle_init(udev);

	usbh_host_lock(uhs_ctx);
	sys_dlist_append(&uhs_ctx->udevs, &udev->node);
	usbh_host_unlock(uhs_ctx);

	return udev;
}

struct usb_device *usbh_device_alloc(struct usbh_context *const uhs_ctx)
{
	/* Root-tier default: port 1 (USB hub port numbering). */
	return usbh_device_alloc_port(uhs_ctx, NULL, 1U);
}

void usbh_device_disconnect(struct usbh_context *ctx, struct usb_device *udev)
{
	if (udev == NULL || ctx == NULL) {
		return;
	}

	if (atomic_test_bit(&udev->lifecycle, USBH_DEV_LC_REMOVED)) {
		return;
	}

	/*
	 * Wait for enumeration or other serialized device work. Lock order:
	 * udev->mutex, then host lock, never ch9_req_lock or host lock across
	 * asynchronous HCD completion.
	 */
	(void)k_mutex_lock(&udev->mutex, K_FOREVER);
	k_mutex_unlock(&udev->mutex);

	usbh_host_lock(ctx);
	udev = disconnect_claim_locked(ctx, udev);
	usbh_host_unlock(ctx);

	if (udev == NULL) {
		return;
	}

	device_teardown_after_claim(udev, true);
}

void usbh_device_disconnect_lowest_root(struct usbh_context *const ctx)
{
	struct usb_device *udev;

	if (ctx == NULL) {
		return;
	}

	usbh_host_lock(ctx);
	udev = device_get_root_locked(ctx);
	udev = disconnect_claim_locked(ctx, udev);
	usbh_host_unlock(ctx);

	if (udev != NULL) {
		device_teardown_after_claim(udev, true);
	}
}

/*
 * Host-core (PR2) routes UHC_EVT_DEV_REMOVED by port. Transient PORTSC CCS
 * glitches are filtered in the HCD before this event is posted. A root-hub
 * teardown runs hub class removal, which recursively disconnects descendants.
 */
bool usbh_device_handle_root_removed(struct usbh_context *const ctx, uint8_t port)
{
	if (ctx == NULL || port == 0U) {
		return false;
	}

	usbh_device_disconnect_root_port(ctx, port);

	return true;
}

bool usbh_device_handle_root_removed_lowest(struct usbh_context *const ctx)
{
	if (ctx == NULL) {
		return false;
	}

	usbh_device_disconnect_lowest_root(ctx);

	return true;
}

void usbh_device_disconnect_root_port(struct usbh_context *const ctx, uint8_t port)
{
	struct usb_device *udev;

	if (ctx == NULL || port == 0U) {
		return;
	}

	usbh_host_lock(ctx);
	udev = device_find_root_by_port_locked(ctx, port);
	udev = disconnect_claim_locked(ctx, udev);
	usbh_host_unlock(ctx);

	if (udev != NULL) {
		device_teardown_after_claim(udev, true);
	}
}

void usbh_device_disconnect_by_port(struct usbh_context *const uhs_ctx,
				    struct usb_device *const hub, const uint8_t hub_port)
{
	struct usb_device *udev;
	struct usb_device *found = NULL;

	if (uhs_ctx == NULL) {
		return;
	}

	usbh_host_lock(uhs_ctx);
	SYS_DLIST_FOR_EACH_CONTAINER(&uhs_ctx->udevs, udev, node) {
		if (udev->hub == hub && udev->hub_port == hub_port) {
			found = udev;
			break;
		}
	}

	found = disconnect_claim_locked(uhs_ctx, found);
	usbh_host_unlock(uhs_ctx);

	if (found != NULL) {
		device_teardown_after_claim(found, true);
	}
}

struct usb_device *usbh_device_find_by_port(struct usbh_context *const uhs_ctx,
					    struct usb_device *hub, uint8_t hub_port)
{
	struct usb_device *udev;
	struct usb_device *found = NULL;

	if (uhs_ctx == NULL) {
		return NULL;
	}

	usbh_host_lock(uhs_ctx);
	SYS_DLIST_FOR_EACH_CONTAINER(&uhs_ctx->udevs, udev, node) {
		if (udev->hub == hub && udev->hub_port == hub_port) {
			found = udev;
			break;
		}
	}
	usbh_host_unlock(uhs_ctx);

	return found;
}

void usbh_device_free(struct usb_device *const udev)
{
	struct usbh_context *const uhs_ctx = udev->ctx;

	if (atomic_test_bit(&udev->lifecycle, USBH_DEV_LC_REMOVED)) {
		return;
	}

	__ASSERT(atomic_get(&udev->active_ops) == 0, "active_ops must be zero before free");

	usbh_device_lifecycle_mark_removed(udev);

	if (udev->addr != 0U) {
		release_device_address(uhs_ctx, udev->addr);
	}
	if (uhc_device_free(uhs_ctx->dev, udev) != 0) {
		LOG_WRN("HCD device_free failed for addr %u", udev->addr);
	}
	if (udev->cfg_desc != NULL) {
		k_heap_free(&usb_device_heap, udev->cfg_desc);
		udev->cfg_desc = NULL;
	}
	udev->cfg_desc_len = 0U;

	k_mem_slab_free(&usb_device_slab, (void *)udev);
}

struct usb_device *usbh_device_get_any(struct usbh_context *const uhs_ctx)
{
	sys_dnode_t *node;
	struct usb_device *udev;
	struct usb_device *found = NULL;

	usbh_host_lock(uhs_ctx);
	node = sys_dlist_peek_head(&uhs_ctx->udevs);
	SYS_DLIST_FOR_EACH_CONTAINER(&uhs_ctx->udevs, udev, node) {
		if (udev->state == USB_STATE_CONFIGURED) {
			found = udev;
			break;
		}
	}

	if (found == NULL && node != NULL) {
		found = SYS_DLIST_CONTAINER(node, udev, node);
	}
	usbh_host_unlock(uhs_ctx);

	return found;
}

struct usb_device *usbh_device_get(struct usbh_context *const uhs_ctx, const uint8_t addr)
{
	struct usb_device *udev;
	struct usb_device *found = NULL;

	usbh_host_lock(uhs_ctx);
	SYS_DLIST_FOR_EACH_CONTAINER(&uhs_ctx->udevs, udev, node) {
		if (addr == udev->addr) {
			found = udev;
			break;
		}
	}
	usbh_host_unlock(uhs_ctx);

	return found;
}

static int validate_device_mps0(const struct usb_device *const udev)
{
	const uint8_t mps0 = udev->dev_desc.bMaxPacketSize0;

	if (udev->speed == USB_SPEED_SPEED_LS) {
		if (mps0 != 8) {
			LOG_ERR("LS device has wrong bMaxPacketSize0 %u", mps0);
			return -EINVAL;
		}

		return 0;
	}

	if (udev->speed == USB_SPEED_SPEED_SS) {
		if (mps0 != 9) {
			LOG_ERR("SS device has wrong bMaxPacketSize0 %u", mps0);
			return -EINVAL;
		}

		return 0;
	}

	if (udev->speed == USB_SPEED_SPEED_HS) {
		if (mps0 != 64) {
			LOG_ERR("HS device has wrong bMaxPacketSize0 %u", mps0);
			return -EINVAL;
		}

		return 0;
	}

	if (udev->speed == USB_SPEED_SPEED_FS) {
		if (mps0 != 8 && mps0 != 16 && mps0 != 32 && mps0 != 64) {
			LOG_ERR("FS device has wrong bMaxPacketSize0 %u", mps0);
			return -EINVAL;
		}
	}

	return 0;
}

#if IS_ENABLED(CONFIG_USBH_USB2_ENUM_SCHEME)

/*
 * USB2 enumeration initial EP0 max packet guess before GET_DESCRIPTOR
 * (HS=64, FS=64, LS=8 per USB 2.0 spec).
 */
static void usbh_ep0_mps0_guess_from_speed(struct usb_device *const udev)
{
	switch (udev->speed) {
	case USB_SPEED_SPEED_HS:
	case USB_SPEED_SPEED_FS:
		udev->dev_desc.bMaxPacketSize0 = 64;
		break;
	case USB_SPEED_SPEED_LS:
		udev->dev_desc.bMaxPacketSize0 = 8;
		break;
	case USB_SPEED_SPEED_SS:
		udev->dev_desc.bMaxPacketSize0 = 9;
		break;
	default:
		udev->dev_desc.bMaxPacketSize0 = 8;
		break;
	}
}

/*
 * 64-byte first GET_DESCRIPTOR in USB2 enumeration — enough for
 * bMaxPacketSize0; full idProduct etc. come from the post-SET_ADDRESS read.
 */
#define USBH_GET_DESC_BUFSIZE 64U

static int usbh_first_get_descriptor_device(struct usb_device *const udev,
					    struct usb_device_descriptor *const desc)
{
	struct net_buf *buf;
	int ret;

	buf = usbh_xfer_buf_alloc(udev, USBH_GET_DESC_BUFSIZE);
	if (buf == NULL) {
		return -ENOMEM;
	}

	ret = usbh_req_desc(udev, USB_DESC_DEVICE, 0, 0, USBH_GET_DESC_BUFSIZE, buf);
	if (ret == 0 && buf->len >= 8U) {
		const size_t n = MIN((size_t)buf->len, sizeof(*desc));

		memcpy(desc, buf->data, n);
		if (n >= 4U) {
			desc->bcdUSB = sys_le16_to_cpu(desc->bcdUSB);
		}
		if (n >= sizeof(struct usb_device_descriptor)) {
			desc->idVendor = sys_le16_to_cpu(desc->idVendor);
			desc->idProduct = sys_le16_to_cpu(desc->idProduct);
			desc->bcdDevice = sys_le16_to_cpu(desc->bcdDevice);
		}
	} else if (ret == 0) {
		ret = -EPROTO;
	}

	usbh_xfer_buf_free(udev, buf);

	return ret;
}

#endif /* CONFIG_USBH_USB2_ENUM_SCHEME */

static int alloc_device_address(struct usb_device *const udev, uint8_t *const addr)
{
	struct usbh_context *const uhs_ctx = udev->ctx;
	int val;
	int err;

	usbh_host_lock(uhs_ctx);
	for (unsigned int i = 1; i < 128; i++) {
		err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, i, &val);
		if (err) {
			usbh_host_unlock(uhs_ctx);
			return err;
		}

		if (val == 0) {
			*addr = i;
			usbh_host_unlock(uhs_ctx);
			return 0;
		}
	}
	usbh_host_unlock(uhs_ctx);

	return -ENOENT;
}

static void release_device_address(struct usbh_context *const uhs_ctx, uint8_t addr)
{
	if (addr != 0U && uhs_ctx != NULL && uhs_ctx->addr_ba != NULL) {
		usbh_host_lock(uhs_ctx);
		(void)sys_bitarray_clear_bit(uhs_ctx->addr_ba, addr);
		usbh_host_unlock(uhs_ctx);
	}
}

static void usbh_clear_assigned_address(struct usb_device *const udev)
{
	if (udev == NULL || udev->addr == 0U) {
		return;
	}

	release_device_address(udev->ctx, udev->addr);
	udev->addr = 0U;
	udev->state = USB_STATE_DEFAULT;
}

#if IS_ENABLED(CONFIG_USBH_USB2_ENUM_SCHEME) || CONFIG_USBH_POST_SET_CONFIGURATION_MS > 0
/*
 * Enumeration settle / retry delays. usbh_device_init() holds udev->mutex for
 * the whole enumeration; k_msleep yields the CPU while still serializing access
 * to the partially enumerated device. Control transfers complete on usbh_thread.
 */
static void usbh_enumeration_delay_ms(uint32_t ms)
{
	if (ms > 0U) {
		k_msleep(ms);
	}
}
#endif

bool usbh_device_still_connected(const struct usb_device *udev)
{
	struct usbh_context *ctx;
	struct usb_device *iter;
	bool connected = false;

	if (udev == NULL) {
		return false;
	}

	ctx = udev->ctx;
	if (ctx == NULL) {
		return false;
	}

	usbh_host_lock(ctx);
	SYS_DLIST_FOR_EACH_CONTAINER(&ctx->udevs, iter, node) {
		if (iter == udev) {
			connected = (udev->state == USB_STATE_CONFIGURED && udev->addr != 0U);
			break;
		}
	}
	usbh_host_unlock(ctx);

	return connected;
}

static int usbh_assign_device_address(struct usb_device *const udev, uint8_t *const addr_out)
{
	struct usbh_context *const uhs_ctx = udev->ctx;
	const struct device *hcd = uhs_ctx->dev;
	uint8_t addr;
	int prev;
	int err;

	if (addr_out == NULL) {
		return -EINVAL;
	}

	err = uhc_device_address(hcd, udev, &addr);
	if (err == -ENOTSUP) {
		err = alloc_device_address(udev, &addr);
		if (err != 0) {
			return err;
		}

		err = usbh_req_set_address(udev, addr);
		if (err != 0) {
			release_device_address(uhs_ctx, addr);
			return err;
		}
		goto assigned;
	}

	if (err != 0) {
		return err;
	}

	/*
	 * Successful uhc_device_address() must report a unique wire address in
	 * 1..127. Reject out-of-range values and release HCD resources so Host
	 * Core does not leave a claimed slot with no bitmap ownership.
	 */
	if (addr == 0U || addr > 127U) {
		LOG_ERR("HCD assigned invalid USB address %u", addr);
		(void)uhc_device_free(hcd, udev);
		return -EIO;
	}

	usbh_host_lock(uhs_ctx);
	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, addr, &prev);
	if (err != 0) {
		usbh_host_unlock(uhs_ctx);
		(void)uhc_device_free(hcd, udev);
		return err;
	}

	if (prev != 0) {
		usbh_host_unlock(uhs_ctx);
		/*
		 * A set host bitmap bit is an invariant violation, not a normal
		 * duplicate-assignment path. Free the HCD binding immediately —
		 * udev->addr is still 0 so usbh_clear_assigned_address() cannot.
		 */
		LOG_ERR("HCD assigned address %u but addr bitmap already set", addr);
		(void)uhc_device_free(hcd, udev);
		return -EBUSY;
	}
	usbh_host_unlock(uhs_ctx);

	LOG_DBG("usbh: HCD assigned USB address %u", addr);

assigned:

	udev->addr = addr;
	udev->state = USB_STATE_ADDRESSED;
	*addr_out = addr;

	return 0;
}

enum ep_op {
	EP_OP_TEST, /* Verify endpoint descriptor */
	EP_OP_UP,   /* Enable endpoint and update endpoint pointers */
	EP_OP_DOWN, /* Disable endpoint and update endpoint pointers */
};

static void assign_ep_desc_ptr(struct usb_device *const udev, const uint8_t ep, void *const ptr)
{
	uint8_t idx = USB_EP_GET_IDX(ep) & 0xF;

	if (USB_EP_DIR_IS_IN(ep)) {
		udev->ep_in[idx].desc = ptr;
	} else {
		udev->ep_out[idx].desc = ptr;
	}
}

static int handle_ep_op(struct usb_device *const udev, const enum ep_op op, const uint8_t ep,
			struct usb_ep_descriptor *const ep_desc)
{
	switch (op) {
	case EP_OP_TEST:
		break;
	case EP_OP_UP:
		if (ep_desc == NULL) {
			return -ENOTSUP;
		}

		assign_ep_desc_ptr(udev, ep_desc->bEndpointAddress, ep_desc);
		break;
	case EP_OP_DOWN:
		assign_ep_desc_ptr(udev, ep, NULL);
		break;
	}

	return 0;
}

static int device_interface_modify(struct usb_device *const udev, const enum ep_op op,
				   const uint8_t iface, const uint8_t alt)
{
	struct usb_cfg_descriptor *cfg_desc = udev->cfg_desc;
	struct usb_if_descriptor *if_desc = NULL;
	struct usb_ep_descriptor *ep_desc;
	struct usb_desc_header *dhp;
	bool found_iface = false;
	const void *desc_end;
	int err;

	dhp = udev->ifaces[iface].dhp;
	err = usbh_desc_cfg_bounds(cfg_desc, udev->cfg_desc_len, &desc_end);
	if (err != 0) {
		return err;
	}

	while (dhp != NULL && (void *)dhp < desc_end) {
		if (dhp->bDescriptorType == USB_DESC_INTERFACE) {
			if_desc = (struct usb_if_descriptor *)dhp;

			if (found_iface) {
				break;
			}

			if (if_desc->bInterfaceNumber == iface &&
			    if_desc->bAlternateSetting == alt) {
				found_iface = true;
				LOG_DBG("Found interface %u alternate %u", iface, alt);
				if (if_desc->bNumEndpoints == 0) {
					LOG_DBG("No endpoints, skip interface");
					break;
				}
			}
		}

		if (dhp->bDescriptorType == USB_DESC_ENDPOINT && found_iface) {
			ep_desc = (struct usb_ep_descriptor *)dhp;
			err = handle_ep_op(udev, op, ep_desc->bEndpointAddress, ep_desc);
			if (err) {
				return err;
			}

			LOG_INF("Modify interface %u ep 0x%02x by op %u", iface,
				ep_desc->bEndpointAddress, op);
		}

		dhp = (void *)((uint8_t *)dhp + dhp->bLength);
	}

	return found_iface ? 0 : -ENODATA;
}

int usbh_device_interface_set(struct usb_device *const udev, const uint8_t iface, const uint8_t alt,
			      const bool dry)
{
	uint8_t cur_alt;
	int err;

	if (iface > UHC_INTERFACES_MAX) {
		LOG_ERR("Unsupported number of interfaces");
		return -EINVAL;
	}

	err = k_mutex_lock(&udev->mutex, K_NO_WAIT);
	if (err) {
		LOG_ERR("Failed to lock USB device");
		return err;
	}

	if (!dry) {
		err = usbh_req_set_alt(udev, iface, alt);
		if (err) {
			LOG_ERR("Set Interface %u alternate %u request failed", iface, alt);
			goto error;
		}
	}

	cur_alt = udev->ifaces[iface].alternate;
	LOG_INF("Set Interfaces %u, alternate %u -> %u", iface, cur_alt, alt);
	if (alt == cur_alt) {
		LOG_DBG("Already active interface alternate");
		goto error;
	}

	/* Test if interface and interface alternate exist */
	err = device_interface_modify(udev, EP_OP_TEST, iface, alt);
	if (err) {
		LOG_ERR("No interface %u with alternate %u", iface, alt);
		goto error;
	}

	/* Shutdown current interface alternate */
	err = device_interface_modify(udev, EP_OP_DOWN, iface, cur_alt);
	if (err) {
		LOG_ERR("Failed to shutdown interface %u alternate %u", iface, cur_alt);
		goto error;
	}

	/* Setup new interface alternate */
	err = device_interface_modify(udev, EP_OP_UP, iface, alt);
	if (err) {
		LOG_ERR("Failed to setup interface %u alternate %u", iface, alt);
		goto error;
	}

	udev->ifaces[iface].alternate = alt;

	/*
	 * Alternate settings change endpoint membership; xHCI needs Configure
	 * Endpoint with drop/add for the new host endpoint tables.
	 */
	err = uhc_endpoints_commit(((struct usbh_context *)udev->ctx)->dev, udev);
	if (err) {
		LOG_ERR("HCD endpoints_commit failed after SET_INTERFACE %u alt %u: %d", iface, alt,
			err);
		goto error;
	}

	err = 0;

error:
	k_mutex_unlock(&udev->mutex);

	return err;
}

static int parse_configuration_descriptor(struct usb_device *const udev)
{
	struct usb_cfg_descriptor *cfg_desc = udev->cfg_desc;
	struct usb_association_descriptor *iad = NULL;
	struct usb_if_descriptor *if_desc = NULL;
	struct usb_ep_descriptor *ep_desc;
	struct usb_desc_header *dhp;
	uint8_t tmp_nif = 0;
	const void *desc_end;
	int berr;

	if (udev->cfg_desc == NULL || udev->cfg_desc_len == 0U) {
		return -EINVAL;
	}

	berr = usbh_desc_cfg_bounds(cfg_desc, udev->cfg_desc_len, &desc_end);
	if (berr != 0) {
		return berr;
	}

	dhp = (void *)((uint8_t *)udev->cfg_desc + cfg_desc->bLength);

	while ((void *)dhp < desc_end) {
		if (!usbh_desc_header_in_bounds(dhp, desc_end)) {
			LOG_ERR("Invalid descriptor at offset %u",
				(unsigned int)((uint8_t *)dhp - (uint8_t *)cfg_desc));
			return -EINVAL;
		}

		if (dhp->bDescriptorType == USB_DESC_INTERFACE_ASSOC) {
			iad = (struct usb_association_descriptor *)dhp;
			LOG_DBG("bFirstInterface %u", iad->bFirstInterface);
		}

		if (dhp->bDescriptorType == USB_DESC_INTERFACE) {
			if_desc = (struct usb_if_descriptor *)dhp;
			LOG_DBG("bInterfaceNumber %u bAlternateSetting %u",
				if_desc->bInterfaceNumber, if_desc->bAlternateSetting);

			if (if_desc->bAlternateSetting == 0) {
				if (tmp_nif >= UHC_INTERFACES_MAX) {
					LOG_ERR("Unsupported number of interfaces");
					return -EINVAL;
				}

				udev->ifaces[tmp_nif].dhp = dhp;
				if (iad != NULL &&
				    iad->bFirstInterface == if_desc->bInterfaceNumber) {
					udev->ifaces[tmp_nif].iad = iad;
				}

				tmp_nif++;
			}
		}

		if (dhp->bDescriptorType == USB_DESC_ENDPOINT) {
			ep_desc = (struct usb_ep_descriptor *)dhp;

			ep_desc->wMaxPacketSize = sys_le16_to_cpu(ep_desc->wMaxPacketSize);
			LOG_DBG("bEndpointAddress 0x%02x wMaxPacketSize %u",
				ep_desc->bEndpointAddress, ep_desc->wMaxPacketSize);

			if (if_desc != NULL && if_desc->bAlternateSetting == 0) {
				assign_ep_desc_ptr(udev, ep_desc->bEndpointAddress, ep_desc);
			}
		}

		dhp = (void *)((uint8_t *)dhp + dhp->bLength);
	}

	if (cfg_desc->bNumInterfaces != tmp_nif) {
		LOG_ERR("The configuration has an incorrect number of interfaces");
		return -EINVAL;
	}

	return 0;
}

static void reset_configuration(struct usb_device *const udev)
{
	/* Reset all endpoint pointers */
	memset(udev->ep_in, 0, sizeof(udev->ep_in));
	memset(udev->ep_out, 0, sizeof(udev->ep_out));

	/* Reset all interface pointers */
	memset(udev->ifaces, 0, sizeof(udev->ifaces));

	udev->actual_cfg = 0;
	udev->state = USB_STATE_ADDRESSED;
}

static int usbh_config_descriptor_index(struct usb_device *const udev, const uint8_t cfg_value,
					uint8_t *const index_out)
{
	struct usb_cfg_descriptor hdr;

	for (uint8_t idx = 0U; idx < udev->dev_desc.bNumConfigurations; idx++) {
		const int err = usbh_req_desc_cfg(udev, idx, sizeof(hdr), &hdr);

		if (err != 0) {
			continue;
		}

		if (hdr.bDescriptorType != USB_DESC_CONFIGURATION) {
			continue;
		}

		if (hdr.bConfigurationValue == cfg_value) {
			*index_out = idx;
			return 0;
		}
	}

	return -ENOENT;
}

__weak int usbh_device_configuration_prefers(const struct usb_device *udev, const void *cfg_desc,
					     uint16_t len)
{
	ARG_UNUSED(udev);
	ARG_UNUSED(cfg_desc);
	ARG_UNUSED(len);

	return -ENOENT;
}

static int usbh_device_pick_configuration(struct usb_device *const udev, uint8_t *const cfg_out)
{
	uint8_t fallback = 0U;
	bool have_fallback = false;

	for (uint8_t idx = 0U; idx < udev->dev_desc.bNumConfigurations; idx++) {
		struct usb_cfg_descriptor hdr;
		int err = usbh_req_desc_cfg(udev, idx, sizeof(hdr), &hdr);

		if (err != 0 || hdr.bDescriptorType != USB_DESC_CONFIGURATION) {
			continue;
		}

		{
			const uint16_t total = sys_le16_to_cpu(hdr.wTotalLength);

			if (hdr.bLength < sizeof(hdr) || total < sizeof(hdr) ||
			    total < hdr.bLength) {
				continue;
			}

			if (total > sizeof(hdr)) {
				uint8_t *const blob =
					k_heap_alloc(&usb_device_heap, total, K_NO_WAIT);

				if (blob != NULL) {
					err = usbh_req_desc_cfg(udev, idx, total,
								(struct usb_cfg_descriptor *)blob);
					if (err == 0) {
						const void *blob_end;
						int bounds_err;

						bounds_err = usbh_desc_cfg_bounds(
							(struct usb_cfg_descriptor *)blob, total,
							&blob_end);
						err = (bounds_err != 0)
							      ? -EINVAL
							      : usbh_device_configuration_prefers(
									udev, blob, total);
					}
					k_heap_free(&usb_device_heap, blob);

					if (err == 0) {
						*cfg_out = hdr.bConfigurationValue;
						LOG_INF("Selected configuration %u (class "
							"preferred)",
							*cfg_out);
						return 0;
					}
				} else {
					LOG_WRN("Failed to allocate %u bytes for configuration %u "
						"scan",
						total, hdr.bConfigurationValue);
				}
			}
		}
		if (!have_fallback) {
			fallback = hdr.bConfigurationValue;
			have_fallback = true;
		}
	}

	if (have_fallback) {
		*cfg_out = fallback;
		LOG_INF("Selected configuration %u (first available)", *cfg_out);
		return 0;
	}

	return -ENOENT;
}

static int usbh_device_set_configuration_locked(struct usb_device *const udev, const uint8_t num)
{
	struct usb_cfg_descriptor cfg_desc;
	uint8_t idx;
	int err = 0;

	if (udev->actual_cfg == num) {
		LOG_INF("Already active device configuration");
		return 0;
	}

	if (num == 0) {
		if (udev->cfg_desc != NULL) {
			k_heap_free(&usb_device_heap, udev->cfg_desc);
			udev->cfg_desc = NULL;
			udev->cfg_desc_len = 0U;
		}
		reset_configuration(udev);
		err = usbh_req_set_cfg(udev, num);
		if (err) {
			LOG_ERR("Set Configuration %u request failed", num);
			return err;
		}

		/*
		 * Host endpoint tables are empty after reset_configuration(); commit
		 * so xHCI drops non-EP0 contexts left from the previous configuration.
		 */
		err = uhc_endpoints_commit(((struct usbh_context *)udev->ctx)->dev, udev);
		if (err) {
			LOG_ERR("HCD endpoints_commit failed after SET_CONFIGURATION(0): %d", err);
		}

		return err;
	}

	err = usbh_config_descriptor_index(udev, num, &idx);
	if (err != 0) {
		LOG_ERR("Configuration value %u not found on device", num);
		return err;
	}

	err = usbh_req_desc_cfg(udev, idx, sizeof(cfg_desc), &cfg_desc);
	if (err) {
		LOG_ERR("Failed to read configuration %u descriptor", num);
		return err;
	}

	if (cfg_desc.bDescriptorType != USB_DESC_CONFIGURATION) {
		LOG_ERR("Failed to read configuration descriptor");
		return -EINVAL;
	}

	if (cfg_desc.bNumInterfaces == 0) {
		LOG_ERR("Configuration %u has no interfaces", cfg_desc.bNumInterfaces);
		return -EINVAL;
	}

	if (cfg_desc.bNumInterfaces >= UHC_INTERFACES_MAX) {
		LOG_ERR("Unsupported number of interfaces");
		return -EINVAL;
	}

	if (udev->cfg_desc != NULL) {
		k_heap_free(&usb_device_heap, udev->cfg_desc);
		udev->cfg_desc = NULL;
		udev->cfg_desc_len = 0U;
	}

	{
		const uint16_t total = sys_le16_to_cpu(cfg_desc.wTotalLength);

		if (total < sizeof(cfg_desc) || total < cfg_desc.bLength) {
			return -EINVAL;
		}

		udev->cfg_desc_len = total;
	}

	udev->cfg_desc = k_heap_alloc(&usb_device_heap, udev->cfg_desc_len, K_NO_WAIT);
	if (udev->cfg_desc == NULL) {
		LOG_ERR("Failed to allocate memory for configuration descriptor");
		udev->cfg_desc_len = 0U;
		return -ENOMEM;
	}

	err = usbh_req_set_cfg(udev, num);
	if (err) {
		LOG_ERR("Set Configuration %u request failed", num);
		k_heap_free(&usb_device_heap, udev->cfg_desc);
		udev->cfg_desc = NULL;
		udev->cfg_desc_len = 0U;
		return err;
	}

#if CONFIG_USBH_POST_SET_CONFIGURATION_MS > 0
	/*
	 * Optional settle before the full GET_DESCRIPTOR(CONFIGURATION): a few
	 * devices are slow to accept EP0 immediately after configuration change.
	 */
	usbh_enumeration_delay_ms((uint32_t)CONFIG_USBH_POST_SET_CONFIGURATION_MS);
#endif

	memset(udev->cfg_desc, 0, udev->cfg_desc_len);
	if (udev->state == USB_STATE_CONFIGURED) {
		reset_configuration(udev);
	}

	err = usbh_req_desc_cfg(udev, idx, udev->cfg_desc_len, udev->cfg_desc);
	if (err) {
		LOG_ERR("Failed to read configuration descriptor of %u bytes: %d",
			cfg_desc.wTotalLength, err);
		k_heap_free(&usb_device_heap, udev->cfg_desc);
		udev->cfg_desc = NULL;
		udev->cfg_desc_len = 0U;
		return err;
	}

	if (memcmp(udev->cfg_desc, &cfg_desc, sizeof(cfg_desc))) {
		LOG_ERR("Configuration descriptor read mismatch");
		k_heap_free(&usb_device_heap, udev->cfg_desc);
		udev->cfg_desc = NULL;
		udev->cfg_desc_len = 0U;
		return -EINVAL;
	}

	LOG_INF("Configuration %u bNumInterfaces %u", cfg_desc.bConfigurationValue,
		cfg_desc.bNumInterfaces);

	err = parse_configuration_descriptor(udev);
	if (err) {
		k_heap_free(&usb_device_heap, udev->cfg_desc);
		udev->cfg_desc = NULL;
		udev->cfg_desc_len = 0U;
		return err;
	}

	/*
	 * After SET_CONFIGURATION and descriptor parse, commit active endpoints
	 * to the HCD. Host stack has filled
	 * udev->ifaces[] and ep_in/ep_out[] with alternate 0 endpoints.
	 */
	LOG_INF("usbh: HCD commit endpoints - cfg=%u addr=%u speed=%u", num, udev->addr,
		(unsigned int)udev->speed);
	err = uhc_endpoints_commit(((struct usbh_context *)udev->ctx)->dev, udev);
	if (err) {
		LOG_ERR("HCD endpoints_commit failed: %d", err);
		/*
		 * Device already accepted SET_CONFIGURATION and parse filled
		 * ifaces/ep_* descriptors that point into cfg_desc. Clear those
		 * tables before freeing the buffer so Host state has no dangling
		 * pointers. Physical config may still be active on the wire.
		 */
		reset_configuration(udev);
		k_heap_free(&usb_device_heap, udev->cfg_desc);
		udev->cfg_desc = NULL;
		udev->cfg_desc_len = 0U;
		return err;
	}

	udev->actual_cfg = num;
	udev->state = USB_STATE_CONFIGURED;
	LOG_INF("usbh: enumeration milestone - USB_STATE_CONFIGURED cfg=%u addr=%u speed=%u "
		"bNumInterfaces=%u (class drivers may run)",
		num, udev->addr, (unsigned int)udev->speed, (unsigned int)cfg_desc.bNumInterfaces);

	return 0;
}

int usbh_device_set_configuration(struct usb_device *const udev, const uint8_t num)
{
	int err;

	err = k_mutex_lock(&udev->mutex, K_NO_WAIT);
	if (err) {
		LOG_ERR("Failed to lock USB device");
		return err;
	}

	err = usbh_device_set_configuration_locked(udev, num);
	k_mutex_unlock(&udev->mutex);

	return err;
}

int usbh_device_set_address(struct usb_device *const udev, const uint8_t new_addr)
{
	struct usbh_context *uhs_ctx;
	int err;
	int prev;

	if (udev == NULL || udev->ctx == NULL) {
		return -EINVAL;
	}

	uhs_ctx = udev->ctx;
	if (uhs_ctx->addr_ba == NULL) {
		return -EINVAL;
	}

	/*
	 * USB chapter 9 does not define SET_ADDRESS(0) for an already-addressed
	 * device; release the bitmap slot via usbh_clear_assigned_address() or
	 * device disconnect instead.
	 */
	if (new_addr == 0U) {
		return -EINVAL;
	}

	if (new_addr > 127U) {
		return -EINVAL;
	}

	if (udev->addr == new_addr) {
		return 0;
	}

	usbh_host_lock(uhs_ctx);
	err = sys_bitarray_test_and_set_bit(uhs_ctx->addr_ba, new_addr, &prev);
	if (err != 0) {
		usbh_host_unlock(uhs_ctx);
		return err;
	}

	if (prev != 0) {
		usbh_host_unlock(uhs_ctx);
		return -EBUSY;
	}
	usbh_host_unlock(uhs_ctx);

	err = usbh_req_set_address(udev, new_addr);
	if (err != 0) {
		LOG_ERR("Failed to set device address to %u", new_addr);
		release_device_address(uhs_ctx, new_addr);
		return err;
	}

	usbh_host_lock(uhs_ctx);
	if (udev->addr != 0U && udev->addr != new_addr) {
		(void)sys_bitarray_clear_bit(uhs_ctx->addr_ba, udev->addr);
	}

	udev->addr = new_addr;
	udev->state = USB_STATE_ADDRESSED;
	usbh_host_unlock(uhs_ctx);

	return 0;
}

#if IS_ENABLED(CONFIG_USBH_USB2_ENUM_SCHEME)
static int usbh_root_default_state_reset_if_attached(struct usb_device *const udev)
{
	struct usbh_context *const uhs_ctx = udev->ctx;
	int err;

	err = usbh_device_op_get(udev);
	if (err != 0) {
		return err;
	}

	if (udev->hub != NULL) {
		usbh_device_op_put(udev);
		return -EINVAL;
	}

	LOG_DBG("usbh: uhc_root_default_state_reset() (descriptor recovery)");
	err = uhc_root_default_state_reset(uhs_ctx->dev, udev);
	usbh_device_op_put(udev);

	return err;
}

static bool usbh_first_descriptor_err_retryable(int err)
{
	switch (err) {
	case -ETIMEDOUT:
	case -EIO:
	case -EPIPE:
		return true;
	default:
		return false;
	}
}
#endif /* CONFIG_USBH_USB2_ENUM_SCHEME */

static int usbh_device_init_attach(struct usb_device *const udev)
{
	struct usbh_context *const uhs_ctx = udev->ctx;
	int err;

	/* Root-tier: full bus reset. Hub children: hub class resets the port. */
	err = uhc_device_alloc(uhs_ctx->dev, udev);
	if (err != 0) {
		LOG_ERR("Failed to allocate HCD device state");
		return err;
	}

	if (udev->hub == NULL) {
		err = usbh_device_op_get(udev);
		if (err != 0) {
			return err;
		}

		LOG_DBG("usbh: about to uhc_root_default_state_reset()");
		err = uhc_root_default_state_reset(uhs_ctx->dev, udev);
		usbh_device_op_put(udev);
		if (err) {
			LOG_ERR("Failed to signal bus reset");
			return err;
		}
	} else {
		LOG_DBG("usbh: hub child on port %u (skip uhc_bus_reset)", udev->hub_port);
	}

	return 0;
}

static int usbh_device_init_pick_and_configure(struct usb_device *const udev)
{
	uint8_t cfg;
	int err;

	err = usbh_device_pick_configuration(udev, &cfg);
	if (err != 0) {
		LOG_ERR("Failed to pick device configuration");
		return err;
	}

	return usbh_device_set_configuration_locked(udev, cfg);
}

static void usbh_device_init_notify_if_configured(struct usb_device *const udev, int err)
{
	/*
	 * After the outer enumeration lock is released: apps may touch the device
	 * from preemptible context; notify here (not inside set_configuration) so
	 * the mutex is never held while the app runs.
	 *
	 * Require CONFIGURED + non-zero cfg: avoids spurious notify if a path ever
	 * returned success without fully configuring (e.g. fixed descriptor mismatch).
	 */
	if (err == 0 && udev->state == USB_STATE_CONFIGURED && udev->actual_cfg != 0U) {
		LOG_DBG("usbh configured notify addr=%u cfg=%u", udev->addr, udev->actual_cfg);
		/*
		 * Publish device fields to other CPUs before the app wakes (notify may give
		 * a one-shot semaphore; main must not see stale state and drop the wakeup).
		 */
		barrier_dmem_fence_full();
		usbh_class_probe_device(udev);
		usbh_device_configured_notify(udev);
	} else {
		LOG_DBG("usbh skip configured notify err=%d state=%d cfg=%u", err, (int)udev->state,
			udev->actual_cfg);
	}
}

#if IS_ENABLED(CONFIG_USBH_USB2_ENUM_SCHEME)
static int usbh_device_init_usb2(struct usb_device *const udev)
{
	uint8_t new_addr = 0U;
	int err;

	/*
	 * USB2 enumeration: 64-byte GET_DESCRIPTOR, optional second reset,
	 * SET_ADDRESS, settle, full GET_DESCRIPTOR.
	 */
	LOG_DBG("usbh: USB2 enum "
		"(GET_DESCRIPTOR/64 → SET_ADDRESS → settle → GET_DESCRIPTOR/18)");

	usbh_ep0_mps0_guess_from_speed(udev);

	{
		unsigned int gd_tries = (unsigned int)CONFIG_USBH_GET_DESCRIPTOR_TRIES;
		unsigned int gd;

		for (gd = 0U; gd < gd_tries; gd++) {
			if (gd > 0U && CONFIG_USBH_ENUM_RETRY_DELAY_MS > 0) {
				usbh_enumeration_delay_ms(
					(uint32_t)CONFIG_USBH_ENUM_RETRY_DELAY_MS);
			}
			err = usbh_first_get_descriptor_device(udev, &udev->dev_desc);
			if (err == 0) {
				break;
			}
			LOG_WRN("usbh: GET_DESCRIPTOR/64 try %u/%u failed err=%d", gd + 1U,
				gd_tries, err);
			if (!usbh_first_descriptor_err_retryable(err)) {
				break;
			}
		}

#if IS_ENABLED(CONFIG_USBH_GET_DESCRIPTOR_ROOT_RESET)
		if (err != 0 && udev->hub == NULL && usbh_first_descriptor_err_retryable(err)) {
			int reset_err = usbh_root_default_state_reset_if_attached(udev);

			if (reset_err != 0) {
				return reset_err;
			}

			usbh_ep0_mps0_guess_from_speed(udev);
			err = usbh_first_get_descriptor_device(udev, &udev->dev_desc);
		}
#endif
	}
	if (err) {
		LOG_ERR("Failed first GET_DESCRIPTOR (64), err=%d", err);
		return err;
	}

	err = validate_device_mps0(udev);
	if (err) {
		return err;
	}

#if IS_ENABLED(CONFIG_USBH_USB2_ENUM_SECOND_RESET)
	if (udev->hub == NULL) {
		struct usbh_context *const uhs_ctx = udev->ctx;

		err = usbh_device_op_get(udev);
		if (err != 0) {
			return err;
		}
		LOG_DBG("usbh: second uhc_root_default_state_reset()");
		err = uhc_root_default_state_reset(uhs_ctx->dev, udev);
		usbh_device_op_put(udev);
		if (err) {
			LOG_ERR("Second bus reset failed");
			return err;
		}
	}
#endif

	{
		unsigned int sa_tries = (unsigned int)CONFIG_USBH_SET_ADDRESS_TRIES;
		unsigned int sa;

		for (sa = 0U; sa < sa_tries; sa++) {
			if (sa > 0U && CONFIG_USBH_SET_ADDRESS_RETRY_DELAY_MS > 0) {
				usbh_enumeration_delay_ms(
					(uint32_t)CONFIG_USBH_SET_ADDRESS_RETRY_DELAY_MS);
			}
			LOG_DBG("usbh: assign address try %u/%u", sa + 1U, sa_tries);
			err = usbh_assign_device_address(udev, &new_addr);
			if (err == 0) {
				break;
			}
			LOG_WRN("usbh: assign address try %u/%u failed err=%d", sa + 1U, sa_tries,
				err);
		}
	}
	if (err) {
		LOG_ERR("Failed to assign device address");
		usbh_clear_assigned_address(udev);
		return err;
	}

#if CONFIG_USBH_POST_SET_ADDRESS_MS > 0
	LOG_DBG("usbh: POST_SET_ADDRESS delay %u ms (mutex held)",
		(unsigned int)CONFIG_USBH_POST_SET_ADDRESS_MS);
	usbh_enumeration_delay_ms((uint32_t)CONFIG_USBH_POST_SET_ADDRESS_MS);
	LOG_DBG("usbh: POST_SET_ADDRESS settle done");
#endif

	LOG_DBG("usbh: GET_DESCRIPTOR device full (after SET_ADDRESS)");
	err = usbh_req_desc_dev(udev, sizeof(udev->dev_desc), &udev->dev_desc);
	if (err) {
		LOG_ERR("Failed to read full device descriptor");
		return err;
	}

	LOG_INF("usbh: device idVendor=0x%04x idProduct=0x%04x", udev->dev_desc.idVendor,
		udev->dev_desc.idProduct);

	if (!udev->dev_desc.bNumConfigurations) {
		LOG_ERR("Device has no configurations, bNumConfigurations %d",
			udev->dev_desc.bNumConfigurations);
		return -ENOTSUP;
	}

	LOG_INF("New device with address %u state %u", udev->addr, udev->state);

	return usbh_device_init_pick_and_configure(udev);
}
#endif /* CONFIG_USBH_USB2_ENUM_SCHEME */

static int usbh_device_init_legacy(struct usb_device *const udev)
{
	uint8_t new_addr = 0U;
	int err;

	LOG_DBG("usbh: uhc_bus_reset() returned ok; legacy GET_DESCRIPTOR(8)");
	LOG_DBG("usbh: bus reset done, starting GET_DESCRIPTOR (8)");

	/*
	 * Limit mps0 until the device descriptor is read (LS=8, SS=9).
	 */
	if (udev->speed == USB_SPEED_SPEED_SS) {
		udev->dev_desc.bMaxPacketSize0 = 9;
	} else {
		udev->dev_desc.bMaxPacketSize0 = 8;
	}
	LOG_DBG("usbh: GET_DESCRIPTOR device 8-byte (EP0)");
	err = usbh_req_desc_dev(udev, 8, &udev->dev_desc);
	if (err) {
		LOG_ERR("Failed to read device descriptor");
		return err;
	}

	LOG_DBG("usbh: GET_DESCRIPTOR(8) ok; validate mps0");
	err = validate_device_mps0(udev);
	if (err) {
		return err;
	}

	LOG_DBG("usbh: GET_DESCRIPTOR device full");
	err = usbh_req_desc_dev(udev, sizeof(udev->dev_desc), &udev->dev_desc);
	if (err) {
		LOG_ERR("Failed to read device descriptor");
		return err;
	}

	LOG_INF("usbh: device idVendor=0x%04x idProduct=0x%04x", udev->dev_desc.idVendor,
		udev->dev_desc.idProduct);

	if (!udev->dev_desc.bNumConfigurations) {
		LOG_ERR("Device has no configurations, bNumConfigurations %d",
			udev->dev_desc.bNumConfigurations);
		return -ENOTSUP;
	}

	LOG_DBG("usbh: assign device address");
	err = usbh_assign_device_address(udev, &new_addr);
	if (err) {
		LOG_ERR("Failed to assign device address");
		usbh_clear_assigned_address(udev);
		return err;
	}

	LOG_INF("New device with address %u state %u", udev->addr, udev->state);

	return usbh_device_init_pick_and_configure(udev);
}

int usbh_device_init(struct usb_device *const udev)
{
	int err;

	if (udev->state != USB_STATE_DEFAULT) {
		LOG_ERR("USB device is not in default state");
		return -EALREADY;
	}

	err = k_mutex_lock(&udev->mutex, K_NO_WAIT);
	if (err) {
		LOG_ERR("Failed to lock USB device");
		return err;
	}

	err = usbh_device_init_attach(udev);
	if (err != 0) {
		goto error;
	}

#if IS_ENABLED(CONFIG_USBH_USB2_ENUM_SCHEME)
	if (udev->speed != USB_SPEED_SPEED_SS) {
		err = usbh_device_init_usb2(udev);
	} else {
		err = usbh_device_init_legacy(udev);
	}
#else
	err = usbh_device_init_legacy(udev);
#endif

	if (err) {
		LOG_ERR("Failed to configure new device with address %u", udev->addr);
	}

error:
	k_mutex_unlock(&udev->mutex);
	usbh_device_init_notify_if_configured(udev, err);

	return err;
}

struct usb_device *usbh_device_get_root(struct usbh_context *const ctx)
{
	struct usb_device *best;

	if (ctx == NULL) {
		return NULL;
	}

	usbh_host_lock(ctx);
	best = device_get_root_locked(ctx);
	ctx->root = best;
	usbh_host_unlock(ctx);

	return best;
}

struct usb_device *usbh_device_find_root_by_port(struct usbh_context *const ctx, uint8_t port)
{
	struct usb_device *udev;

	if (ctx == NULL || port == 0U) {
		return NULL;
	}

	usbh_host_lock(ctx);
	udev = device_find_root_by_port_locked(ctx, port);
	usbh_host_unlock(ctx);

	return udev;
}

int usbh_device_connect(struct usbh_context *const ctx, struct usb_device *const udev)
{
	int err;

	LOG_DBG("Device connected event");

	udev->state = USB_STATE_DEFAULT;

	if (udev->hub == NULL && udev->level == 0U) {
		udev->level = 1;
	}

	err = usbh_device_init(udev);
	if (err != 0) {
		struct usb_device *claimed;

		LOG_ERR("Failed to init new USB device");

		usbh_host_lock(ctx);
		claimed = disconnect_claim_locked(ctx, udev);
		usbh_host_unlock(ctx);

		if (claimed != NULL) {
			device_teardown_after_claim(claimed, false);
		}
		return err;
	}

	if (udev->hub == NULL) {
		usbh_host_lock(ctx);
		ctx->root = udev;
		usbh_host_unlock(ctx);
	}

	return 0;
}
