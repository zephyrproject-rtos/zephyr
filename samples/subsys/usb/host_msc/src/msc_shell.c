/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * MSC application shell: enumerate scsi_disk volumes attached via USB MSC.
 * Generic @c usbh shell commands stay in the host subsystem.
 */

#include "msc_shell.h"

#if IS_ENABLED(CONFIG_SAMPLE_USB_HOST_MSC_FS_SHELL)

#include <errno.h>
#include <stdlib.h>

#include <zephyr/shell/shell.h>
#include <zephyr/usb/usb_ch9.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/usb/usb_msc_disk.h>

STRUCT_SECTION_START_EXTERN(usbh_context);

static struct usbh_context *msc_shell_first_ctx(void)
{
	STRUCT_SECTION_FOREACH(usbh_context, ctx) {
		return ctx;
	}

	return NULL;
}

static struct usb_device *msc_shell_find_dev(struct usbh_context *ctx, uint8_t addr)
{
	struct usb_device *udev;

	SYS_DLIST_FOR_EACH_CONTAINER(&ctx->udevs, udev, node) {
		if (udev->addr == addr) {
			return udev;
		}
	}

	return NULL;
}

static bool msc_shell_dev_is_msc(const struct usb_device *udev)
{
	if (udev->dev_desc.bDeviceClass == USB_BCC_MASS_STORAGE) {
		return true;
	}

	if (udev->cfg_desc == NULL) {
		return false;
	}

	const struct usb_cfg_descriptor *cfg = udev->cfg_desc;
	const uint8_t *raw = (const uint8_t *)cfg;
	const uint16_t total = cfg->wTotalLength;

	for (uint16_t off = 0U; off + 2U <= total;) {
		const uint8_t len = raw[off];
		const uint8_t type = raw[off + 1U];

		if (len < 2U || off + len > total) {
			break;
		}

		if (type == USB_DESC_INTERFACE && len >= sizeof(struct usb_if_descriptor)) {
			const struct usb_if_descriptor *ifd = (const void *)(raw + off);

			if (ifd->bInterfaceClass == USB_BCC_MASS_STORAGE) {
				return true;
			}
		}

		off += len;
	}

	return false;
}

int msc_shell_cmd_list(const struct shell *sh, size_t argc, char **argv)
{
	struct usbh_context *uhs_ctx = msc_shell_first_ctx();
	struct usb_device *udev;
	bool first = true;
	unsigned int count = 0U;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (uhs_ctx == NULL) {
		shell_error(sh, "msc: no USB host context");
		return -ENODEV;
	}

	SYS_DLIST_FOR_EACH_CONTAINER(&uhs_ctx->udevs, udev, node) {
		char volumes[48];

		if (!msc_shell_dev_is_msc(udev)) {
			continue;
		}

		if (usb_msc_disk_format_device_volumes(udev, volumes, sizeof(volumes)) < 0) {
			snprintk(volumes, sizeof(volumes), "-");
		}

		if (first) {
			shell_print(sh, "addr vid:pid  disk_volume(s)");
			first = false;
		}

		shell_print(sh, "%4u %04x:%04x  %s", udev->addr, udev->dev_desc.idVendor,
			    udev->dev_desc.idProduct, volumes);
		count++;
	}

	if (count == 0U) {
		shell_print(sh, "No MSC devices (plug a thumb drive, wait for enumeration)");
	}

	return 0;
}

int msc_shell_cmd_info(const struct shell *sh, size_t argc, char **argv)
{
	struct usbh_context *uhs_ctx = msc_shell_first_ctx();
	struct usb_device *udev;
	uint8_t addr;
	char volumes[48];
	int ret;

	if (argc < 2) {
		shell_error(sh, "Usage: msc info <addr>");
		return -EINVAL;
	}

	if (uhs_ctx == NULL) {
		shell_error(sh, "msc: no USB host context");
		return -ENODEV;
	}

	addr = (uint8_t)strtol(argv[1], NULL, 10);
	udev = msc_shell_find_dev(uhs_ctx, addr);
	if (udev == NULL) {
		shell_error(sh, "msc: no device at address %u", addr);
		return -ENOENT;
	}

	if (!msc_shell_dev_is_msc(udev)) {
		shell_warn(sh, "msc: device %u is not MSC", addr);
	}

	ret = usb_msc_disk_format_device_volumes(udev, volumes, sizeof(volumes));
	if (ret < 0) {
		shell_print(sh, "addr %u: no scsi_disk volumes attached (err %d)", addr, ret);
		return ret;
	}

	shell_print(sh, "addr %u volumes: %s", addr, volumes);
	return 0;
}

#endif /* CONFIG_SAMPLE_USB_HOST_MSC_FS_SHELL */
