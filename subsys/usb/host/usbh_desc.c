/*
 * SPDX-FileCopyrightText: Copyright Nordic Semiconductor ASA
 * SPDX-FileCopyrightText: Copyright 2025 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stddef.h>

#include <zephyr/drivers/usb/uhc.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>

#include "usbh_class.h"
#include "usbh_desc.h"

LOG_MODULE_REGISTER(usbh_desc, CONFIG_USBH_LOG_LEVEL);

int usbh_desc_cfg_bounds(const struct usb_cfg_descriptor *cfg, size_t available_len,
			 const void **desc_end)
{
	const uint8_t *base;
	uint16_t total;
	size_t total_sz;

	if (cfg == NULL || desc_end == NULL) {
		return -EINVAL;
	}

	if (available_len < sizeof(*cfg)) {
		return -EINVAL;
	}

	if (cfg->bLength < sizeof(*cfg) || cfg->bLength > available_len) {
		return -EINVAL;
	}

	if (cfg->bDescriptorType != USB_DESC_CONFIGURATION) {
		return -EINVAL;
	}

	total = sys_le16_to_cpu(cfg->wTotalLength);
	if (total < sizeof(*cfg) || total < cfg->bLength) {
		return -EINVAL;
	}

	total_sz = total;
	if (total_sz > available_len) {
		return -EMSGSIZE;
	}

	/*
	 * Caller must ensure @p cfg points at the start of a buffer of at least
	 * @p available_len bytes.
	 */
	base = (const uint8_t *)cfg;
	*desc_end = base + total_sz;
	return 0;
}

bool usbh_desc_is_valid(const void *const desc,
			const size_t size, const uint8_t type)
{
	const struct usb_desc_header *const head = desc;

	if (size < sizeof(struct usb_desc_header)) {
		return false;
	}

	/* Avoid too short bLength field or nil descriptor */
	if (head->bLength < size) {
		return false;
	}

	/* Expect the correct type */
	if (type != 0 && type != head->bDescriptorType) {
		return false;
	}

	return true;
}

bool usbh_desc_is_valid_interface(const void *const desc)
{
	return usbh_desc_is_valid(desc, sizeof(struct usb_if_descriptor),
				  USB_DESC_INTERFACE);
}

bool usbh_desc_is_valid_association(const void *const desc)
{
	return usbh_desc_is_valid(desc, sizeof(struct usb_association_descriptor),
				  USB_DESC_INTERFACE_ASSOC);
}

bool usbh_desc_is_valid_configuration(const void *const desc)
{
	return usbh_desc_is_valid(desc, sizeof(struct usb_cfg_descriptor),
				  USB_DESC_CONFIGURATION);
}

bool usbh_desc_is_valid_endpoint(const void *const desc)
{
	return usbh_desc_is_valid(desc, sizeof(struct usb_ep_descriptor),
				  USB_DESC_ENDPOINT);
}

bool usbh_desc_header_in_bounds(const void *desc, const void *desc_end)
{
	const struct usb_desc_header *head = desc;
	const uint8_t *d = desc;
	const uint8_t *end = desc_end;
	ptrdiff_t remaining;

	if (desc == NULL || desc_end == NULL || d >= end) {
		return false;
	}

	remaining = end - d;
	if (remaining < (ptrdiff_t)sizeof(*head)) {
		return false;
	}

	if (head->bLength == 0U) {
		return false;
	}

	if (head->bLength < sizeof(*head)) {
		return false;
	}

	if (head->bLength > (size_t)remaining) {
		return false;
	}

	return true;
}

const void *usbh_desc_get_next(const void *desc, const void *desc_end)
{
	const struct usb_desc_header *head = desc;
	const void *next;

	if (!usbh_desc_header_in_bounds(desc, desc_end)) {
		return NULL;
	}

	if (!usbh_desc_is_valid(desc, sizeof(struct usb_desc_header), 0)) {
		return NULL;
	}

	next = (const uint8_t *)desc + head->bLength;

	if (!usbh_desc_header_in_bounds(next, desc_end)) {
		return NULL;
	}

	if (!usbh_desc_is_valid(next, sizeof(struct usb_desc_header), 0)) {
		return NULL;
	}

	return next;
}

const void *usbh_desc_get_next_alt_setting(const void *desc, const void *desc_end)
{
	const struct usb_desc_header *head = desc;

	/* Skip the current interface descriptor */
	head = usbh_desc_get_next(desc, desc_end);

	/* Seek to the next alternate setting for this interface */
	for (; head != NULL; head = usbh_desc_get_next(head, desc_end)) {
		struct usb_if_descriptor *if_d = (void *)head;

		if (head->bDescriptorType != USB_DESC_INTERFACE) {
			continue;
		}

		/* Non-zero Alternate Setting */
		if (usbh_desc_is_valid_interface(desc) && if_d->bAlternateSetting != 0) {
			return head;
		}

		/* Do not continue to the next interface */
		return NULL;
	}

	return NULL;
}

const void *usbh_desc_get_iface(const struct usb_device *const udev, const uint8_t iface)
{
	const struct usb_cfg_descriptor *const c_desc = udev->cfg_desc;

	for (unsigned int i = 0; i < c_desc->bNumInterfaces; i++) {
		const struct usb_host_interface *const host_iface = &udev->ifaces[i];
		const struct usb_if_descriptor *const if_d = (void *)host_iface->dhp;

		if (if_d->bInterfaceNumber == iface) {
			return host_iface->dhp;
		}
	}

	return NULL;
}

const void *usbh_desc_get_iad(const struct usb_device *const udev, const uint8_t iface)
{
	const struct usb_cfg_descriptor *const c_desc = udev->cfg_desc;

	for (unsigned int i = 0; i < c_desc->bNumInterfaces; i++) {
		const struct usb_host_interface *const host_iface = &udev->ifaces[i];
		const struct usb_if_descriptor *const if_d = (void *)host_iface->dhp;

		if (if_d->bInterfaceNumber == iface && host_iface->iad != NULL) {
			return host_iface->iad;
		}
	}

	return NULL;
}

const void *usbh_desc_get_endpoint(const struct usb_device *const udev, const uint8_t ep)
{
	uint8_t idx = USB_EP_GET_IDX(ep) & 0xf;

	return USB_EP_DIR_IS_IN(ep) ? udev->ep_in[idx].desc : udev->ep_out[idx].desc;
}

int usbh_desc_fill_filter(const struct usb_desc_header *const desc,
			  struct usbh_class_filter *const filter,
			  uint8_t *const iface)
{
	if (desc->bDescriptorType == USB_DESC_INTERFACE_ASSOC) {
		const struct usb_association_descriptor *ia_desc = (const void *)desc;

		filter->class = ia_desc->bFunctionClass;
		filter->sub = ia_desc->bFunctionSubClass;
		filter->proto = ia_desc->bFunctionProtocol;
		if (iface != NULL) {
			*iface = ia_desc->bFirstInterface;
		}
		return 0;
	}

	if (desc->bDescriptorType == USB_DESC_INTERFACE) {
		const struct usb_if_descriptor *if_desc = (const void *)desc;

		filter->class = if_desc->bInterfaceClass;
		filter->sub = if_desc->bInterfaceSubClass;
		filter->proto = if_desc->bInterfaceProtocol;
		if (iface != NULL) {
			*iface = if_desc->bInterfaceNumber;
		}
		return 0;
	}

	return -EINVAL;
}

const void *usbh_desc_get_next_function(const void *desc, const void *desc_end)
{
	const struct usb_desc_header *head = desc;
	const struct usb_association_descriptor *const ass_d = desc;
	const struct usb_if_descriptor *if_d;
	uint8_t skip_num = 0;

	/* Skip all interfaces the Association descriptor contains */
	if (usbh_desc_is_valid_association(head)) {
		skip_num = ass_d->bInterfaceCount;
	}

	while (true) {
		/* If already on an Interface Association or Interface, this will skip it */
		head = usbh_desc_get_next(head, desc_end);
		if (head == NULL) {
			break;
		}

		if_d = (const void *)head;

		/* Association descriptor: this is always a new function */
		if (usbh_desc_is_valid_association(head)) {
			return head;
		}

		/* Only count the first Alternate Setting of an Interface */
		if (usbh_desc_is_valid_interface(head) &&
		    if_d->bAlternateSetting == 0) {
			if (skip_num == 0) {
				return head;
			}

			skip_num--;
		}
	}

	return NULL;
}
