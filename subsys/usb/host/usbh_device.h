/*
 * SPDX-FileCopyrightText: Copyright Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_USBH_DEVICE_H
#define ZEPHYR_INCLUDE_USBH_DEVICE_H

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/usbh_hooks.h>
#include <zephyr/drivers/usb/uhc.h>

bool usbh_device_accepts_io(const struct usb_device *udev, int *err_out);

/* Callback type to be used for e.g. synchronous requests */
typedef int (*usbh_udev_cb_t)(struct usb_device *const udev, struct uhc_transfer *const xfer);

/*
 * This will return the first available USB device; for a single-point
 * connection without hub support, this is the device connected directly to the
 * host controller.
 */
struct usb_device *usbh_device_get_any(struct usbh_context *const ctx);

struct usb_device *usbh_device_get(struct usbh_context *const uhs_ctx, const uint8_t addr);

/* Allocate/free USB device */
struct usb_device *usbh_device_alloc(struct usbh_context *const uhs_ctx);

struct usb_device *usbh_device_alloc_port(struct usbh_context *const uhs_ctx,
					  struct usb_device *hub, uint8_t hub_port);

struct usb_device *usbh_device_find_by_port(struct usbh_context *const uhs_ctx,
					    struct usb_device *hub, uint8_t hub_port);

void usbh_device_free(struct usb_device *const udev);

/* Reset and configure new USB device */
int usbh_device_init(struct usb_device *const udev);

/* Set USB device interface alternate */
int usbh_device_interface_set(struct usb_device *const udev, const uint8_t iface, const uint8_t alt,
			      const bool dry);

/* Set USB device address */
int usbh_device_set_address(struct usb_device *const udev, const uint8_t num);

/**
 * Get a root-tier USB device (lowest hub_port), or NULL.
 *
 * @a ctx->root is a cache updated by connect/disconnect; use
 * usbh_device_find_root_by_port() when the port number is known.
 */
struct usb_device *usbh_device_get_root(struct usbh_context *const ctx);

/** Root-tier device on controller port @a port (1-based), or NULL. */
struct usb_device *usbh_device_find_root_by_port(struct usbh_context *const ctx, uint8_t port);

/* Check if USB device is controller root-tier (not an external-hub child). */
static inline bool usbh_device_is_root(const struct usbh_context *const ctx,
				       struct usb_device *const udev)
{
	ARG_UNUSED(ctx);

	return udev != NULL && udev->hub == NULL;
}

/* Connect a new USB device */
int usbh_device_connect(struct usbh_context *const ctx, struct usb_device *const udev);

/* Disconnect USB device */
void usbh_device_disconnect(struct usbh_context *ctx, struct usb_device *udev);

void usbh_device_disconnect_by_port(struct usbh_context *const uhs_ctx,
				    struct usb_device *const hub, uint8_t hub_port);

void usbh_device_disconnect_root_port(struct usbh_context *const ctx, uint8_t port);

void usbh_device_disconnect_lowest_root(struct usbh_context *const ctx);

/**
 * @brief Handle HCD root-port removal (PR2 port-routed events).
 *
 * Disconnects the root @c usb_device on @p port after the HCD reports stable
 * link-down. Hub class removal recursively disconnects configured descendants.
 *
 * @retval true Disconnect was requested (or no device on port).
 * @retval false Invalid arguments.
 */
bool usbh_device_handle_root_removed(struct usbh_context *const ctx, uint8_t port);

/** @see usbh_device_handle_root_removed() for port 0 / lowest root. */
bool usbh_device_handle_root_removed_lowest(struct usbh_context *const ctx);

/* Weak lifecycle hooks: see <zephyr/usb/usbh_hooks.h> */

/* Wrappers around to avoid glue UHC calls. */
static inline struct uhc_transfer *usbh_xfer_alloc(struct usb_device *udev, const uint8_t ep,
						   usbh_udev_cb_t cb, void *const cb_priv)
{
	struct usbh_context *const ctx = udev->ctx;
	int err;

	if (!usbh_device_accepts_io(udev, &err)) {
		return NULL;
	}

	return uhc_xfer_alloc(ctx->dev, ep, udev, cb, cb_priv);
}

static inline int usbh_xfer_buf_add(const struct usb_device *udev, struct uhc_transfer *const xfer,
				    struct net_buf *buf)
{
	struct usbh_context *const ctx = udev->ctx;

	return uhc_xfer_buf_add(ctx->dev, xfer, buf);
}

static inline struct net_buf *usbh_xfer_buf_alloc(struct usb_device *udev, const size_t size)
{
	struct usbh_context *const ctx = udev->ctx;

	return uhc_xfer_buf_alloc(ctx->dev, size);
}

static inline int usbh_xfer_free(const struct usb_device *udev, struct uhc_transfer *const xfer)
{
	struct usbh_context *const ctx = udev->ctx;

	return uhc_xfer_free(ctx->dev, xfer);
}

static inline void usbh_xfer_buf_free(const struct usb_device *udev, struct net_buf *const buf)
{
	struct usbh_context *const ctx = udev->ctx;

	uhc_xfer_buf_free(ctx->dev, buf);
}

int usbh_xfer_enqueue(const struct usb_device *udev, struct uhc_transfer *const xfer);

int usbh_xfer_enqueue_outer_held(const struct usb_device *udev, struct uhc_transfer *const xfer);

static inline int usbh_xfer_dequeue(const struct usb_device *udev, struct uhc_transfer *const xfer)
{
	struct usbh_context *const ctx = udev->ctx;

	return uhc_ep_dequeue(ctx->dev, xfer);
}

#endif /* ZEPHYR_INCLUDE_USBH_DEVICE_H */
