/*
 * Copyright (c) 2026 Benjamin Cabé <benjamin@zephyrproject.org>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief USB/IP service
 */

#ifndef ZEPHYR_INCLUDE_USB_USBIP_H_
#define ZEPHYR_INCLUDE_USB_USBIP_H_

#include <zephyr/net/net_ip.h>
#include <zephyr/usb/usb_ch9.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief USB/IP service
 * @defgroup usbip USB/IP service
 * @ingroup usb
 * @{
 */

/** How the service reads ahead on the bulk IN endpoints of a device */
enum usbip_read_ahead {
	/** Bulk IN transfers are issued for the requests of the client only */
	USBIP_READ_AHEAD_NONE,
	/** Read ahead, a reply carries the data of one or more transfers */
	USBIP_READ_AHEAD_STREAM,
	/**
	 * Read ahead, each packet of the endpoint starts with two status
	 * bytes, as FTDI serial converters send them: a reply carries the
	 * data of one or more packets of the same status, in packets again
	 */
	USBIP_READ_AHEAD_FTDI,
};

/**
 * @brief Callback choosing the read-ahead of a bulk IN endpoint
 *
 * @param[in] desc  Device descriptor of the device
 * @param[in] iface Descriptor of the interface the endpoint belongs to, NULL
 *                  if it is not found
 *
 * @return How to read ahead on the endpoint
 */
typedef enum usbip_read_ahead (*usbip_read_ahead_cb_t)(const struct usb_device_descriptor *desc,
						       const struct usb_if_descriptor *iface);

/**
 * @brief Set the callback choosing the read-ahead of the exported devices
 *
 * The service then keeps a transfer queued on the first bulk IN endpoint of a
 * device the callback selects, from the first request of the client on that
 * endpoint, and answers the requests of the client with the data received.
 * A device that cannot hold data back, such as a serial converter with a
 * small buffer, keeps being read while the requests of the client are in
 * transit.
 *
 * @param[in] cb Callback, NULL for no read-ahead
 */
void usbip_set_read_ahead_cb(usbip_read_ahead_cb_t cb);

struct usb_device;

/** A device imported by a client */
struct usbip_session_info {
	/** Bus ID of the device, as in the device list */
	char busid[32];
	/** Address of the client */
	struct net_sockaddr peer;
	/** Uptime at the import, in milliseconds */
	int64_t since_ms;
};

/**
 * @brief Get the devices imported by a client
 *
 * @param[out] info Entries to fill
 * @param[in] max   Number of entries
 *
 * @return Number of entries filled
 */
int usbip_get_sessions(struct usbip_session_info *info, int max);

/**
 * @brief Whether the service offers a device
 *
 * The service offers each device it has a context for, except hubs.
 *
 * @param[in] udev Device
 *
 * @return true if the device is in the device list of the service
 */
bool usbip_device_offered(const struct usb_device *udev);

/**
 * @}
 */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_USB_USBIP_H_ */
