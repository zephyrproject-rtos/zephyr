/*
 * SPDX-FileCopyrightText: Copyright 2025 - 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/sys/byteorder.h>
#include "usbh_class.h"
#include "usbh_device.h"
#include "usbh_desc.h"
#include "usbh_ch9.h"
#include "usbh_ch11.h"
#include "usbh_hub.h"

LOG_MODULE_REGISTER(usbh_hub, CONFIG_USBH_HUB_LOG_LEVEL);

static K_KERNEL_STACK_DEFINE(hub_stack, CONFIG_USBH_HUB_STACK_SIZE);
static struct k_work_q hub_work_q;

static int hub_interrupt_in_cb(struct usb_device *const udev, struct uhc_transfer *const xfer);

static int hub_start_interrupt(struct usbh_hub_data *hub_data)
{
	struct uhc_transfer *xfer;
	struct net_buf *buf = NULL;
	int ret;

	k_mutex_lock(&hub_data->lock, K_FOREVER);

	if (!hub_data->connected || hub_data->state != HUB_STATE_OPERATIONAL ||
	    hub_data->interrupt_transfer != NULL) {
		k_mutex_unlock(&hub_data->lock);
		return -EINVAL;
	}

	k_mutex_unlock(&hub_data->lock);

	if (!usbh_device_accepts_io(hub_data->udev, &ret)) {
		return ret;
	}

	if (hub_data->int_ep == NULL) {
		LOG_ERR("No interrupt endpoint available");
		return -ENODEV;
	}

	xfer = usbh_xfer_alloc(hub_data->udev, hub_data->int_ep->bEndpointAddress,
			       hub_interrupt_in_cb, (void *)hub_data);
	if (xfer == NULL) {
		LOG_ERR("Failed to allocate interrupt transfer");
		return -ENOMEM;
	}

	hub_data->interrupt_transfer = xfer;

	buf = usbh_xfer_buf_alloc(hub_data->udev,
				  sys_le16_to_cpu(hub_data->int_ep->wMaxPacketSize));
	if (buf == NULL) {
		LOG_ERR("Failed to allocate interrupt buffer");
		ret = -ENOMEM;
		goto err_free;
	}

	if (!hub_data->connected) {
		ret = -ENODEV;
		goto err_free;
	}

	xfer->buf = buf;

	ret = usbh_xfer_enqueue(hub_data->udev, xfer);
	if (ret != 0) {
		LOG_ERR("Failed to enqueue interrupt transfer: %d", ret);
		goto err_free;
	}

	return 0;

err_free:
	if (buf != NULL) {
		usbh_xfer_buf_free(hub_data->udev, buf);
	}
	(void)uhc_xfer_unref(xfer);
	hub_data->interrupt_transfer = NULL;

	return ret;
}

static void hub_log_info(struct usbh_hub_data *const hub_data)
{
	const struct usb_device_descriptor *const dev_desc = &hub_data->udev->dev_desc;
	struct usb_device *udev = hub_data->udev;

	if (udev->hub) {
		LOG_INF("Hub addr=%u level=%u VID=0x%04x PID=0x%04x parent level=%u port=%u",
			(unsigned int)udev->addr, (unsigned int)udev->level, dev_desc->idVendor,
			dev_desc->idProduct, (unsigned int)udev->hub->level,
			(unsigned int)udev->hub_port);
	} else {
		LOG_INF("Hub addr=%u level=%u VID=0x%04x PID=0x%04x (root)",
			(unsigned int)udev->addr, (unsigned int)udev->level, dev_desc->idVendor,
			dev_desc->idProduct);
	}
	LOG_DBG("Hub level=%u addr=%u VID=0x%04x PID=0x%04x bcdDevice=0x%04x",
		(unsigned int)udev->level, (unsigned int)udev->addr, dev_desc->idVendor,
		dev_desc->idProduct, dev_desc->bcdDevice);
}

static struct usbh_hub_data *hub_data_for_hub_device(struct usb_device *const hub)
{
	STRUCT_SECTION_FOREACH(usbh_class_node, c_node) {
		struct usbh_class_data *const c_data = c_node->c_data;

		if (c_node->state != USBH_CLASS_STATE_BOUND || c_data->udev != hub ||
		    c_data->priv == NULL) {
			continue;
		}

		return c_data->priv;
	}

	return NULL;
}

static void hub_recursive_disconnect(struct usbh_hub_data *const hub_data)
{
	struct usb_device *port_udev;

	LOG_DBG("Recursively disconnecting Hub level %d and all children", hub_data->udev->level);

	for (uint8_t i = 0; i < hub_data->port_count; i++) {
		hub_data->port_list[i].enum_pending = false;
		port_udev = hub_data->port_list[i].udev;
		hub_data->port_list[i].udev = NULL;
		if (port_udev != NULL) {
			usbh_device_disconnect(hub_data->uhs_ctx, port_udev);
		}
	}
}

static void hub_port_disconnect_child(struct usbh_hub_data *const hub_data,
				      struct usb_hub_port *const port_instance)
{
	struct usb_device *udev;

	if (port_instance->udev == NULL) {
		return;
	}

	udev = port_instance->udev;
	port_instance->udev = NULL;
	usbh_device_disconnect(hub_data->uhs_ctx, udev);
}

static int enumerate_port_device(struct usbh_hub_data *hub_data, struct usb_hub_port *port_instance,
				 uint8_t port_num, struct usb_port_status *port_sts)
{
	struct usb_device *udev;
	uint8_t speed;
	int ret;

	if ((port_sts->wPortStatus & USB_PORT_STAT_HIGH_SPEED) != 0) {
		speed = USB_SPEED_SPEED_HS;
	} else if ((port_sts->wPortStatus & USB_PORT_STAT_LOW_SPEED) != 0) {
		speed = USB_SPEED_SPEED_LS;
	} else {
		speed = USB_SPEED_SPEED_FS;
	}

	LOG_INF("Device ready on port %d (speed: %s)", port_num,
		speed == USB_SPEED_SPEED_HS   ? "HIGH"
		: speed == USB_SPEED_SPEED_LS ? "LOW"
					      : "FULL");

	udev = usbh_device_alloc(hub_data->uhs_ctx);
	if (udev == NULL) {
		LOG_ERR("Device enumeration failed for port %d", port_num);
		return -ENOMEM;
	}

	udev->hub_port = port_num;
	udev->speed = speed;
	udev->level = hub_data->udev->level + 1;
	udev->hub = hub_data->udev;

	/*
	 * Publish port ownership before enumeration so hub status work cannot
	 * schedule a second reset/connect on this port while usbh_device_connect()
	 * is still running (nested MSC on a sibling may overlap EP0 otherwise).
	 */
	port_instance->udev = udev;

	ret = usbh_device_connect(hub_data->uhs_ctx, udev);
	if (ret != 0) {
		LOG_ERR("Failed to connect device on port %d: %d", port_num, ret);
		port_instance->udev = NULL;
		usbh_device_free(udev);
		return ret;
	}

	LOG_DBG("Device enumeration completed for port %d, addr=%d", port_num, udev->addr);

	return 0;
}

static void hub_port_handle_change(struct usbh_hub_data *const hub_data,
				   struct usb_hub_port *const port_instance)
{
	struct usb_port_status port_sts;
	const uint8_t port_num = port_instance->num;
	uint16_t port_status;
	uint16_t port_change;
	int ret;

	ret = usbh_req_get_port_status(hub_data->udev, port_num, &port_status, &port_change);
	if (ret != 0) {
		LOG_ERR("Failed to get port status: %d", ret);
		return;
	}

	port_sts.wPortStatus = port_status;
	port_sts.wPortChange = port_change;
	LOG_DBG("Port %d status: wPortStatus=0x%04x, wPortChange=0x%04x", port_num,
		port_sts.wPortStatus, port_sts.wPortChange);

	if ((port_sts.wPortChange & USB_PORT_STAT_C_CONNECTION) != 0) {
		ret = usbh_req_clear_hcfs_c_port_connection(hub_data->udev, port_num);
		if (ret != 0) {
			LOG_ERR("Failed to clear port connection change: %d", ret);
		}
		LOG_DBG("Port %d: Cleared connection change bit", port_num);

		ret = usbh_req_get_port_status(hub_data->udev, port_num, &port_status,
					       &port_change);
		if (ret != 0) {
			LOG_ERR("Failed to get port connection status: %d", ret);
			return;
		}

		port_sts.wPortStatus = port_status;
		port_sts.wPortChange = port_change;
	}

	if ((port_sts.wPortChange & USB_PORT_STAT_C_ENABLE) != 0) {
		ret = usbh_req_clear_hcfs_c_port_enable(hub_data->udev, port_num);
		if (ret != 0) {
			LOG_ERR("Failed to clear enable change: %d", ret);
		}
		/* Re-sample after clearing C_PORT_ENABLE (USB 2.0 Ch. 11 port status). */
		ret = usbh_req_get_port_status(hub_data->udev, port_num, &port_status,
					       &port_change);
		if (ret != 0) {
			LOG_ERR("Failed to get port status after C_ENABLE clear: %d", ret);
			return;
		}
		port_sts.wPortStatus = port_status;
		port_sts.wPortChange = port_change;
	}

	if ((port_sts.wPortChange & USB_PORT_STAT_C_SUSPEND) != 0) {
		LOG_DBG("Port %d suspend change detected", port_num);
		ret = usbh_req_clear_hcfs_c_port_suspend(hub_data->udev, port_num);
		if (ret != 0) {
			LOG_ERR("Failed to clear suspend change: %d", ret);
		}
	}

	/*
	 * While hub_port_process() owns PORT_STATE_RESETTING, leave C_PORT_RESET
	 * for that poll loop (USB 2.0 §11.5.1.10). Clearing it here races the owner.
	 */
	if ((port_sts.wPortChange & USB_PORT_STAT_C_RESET) != 0) {
		if (port_instance->state == PORT_STATE_RESETTING) {
			LOG_DBG("Port %d: leave C_PORT_RESET for in-flight reset owner", port_num);
		} else {
			LOG_DBG("Port %d reset change detected", port_num);
			ret = usbh_req_clear_hcfs_c_port_reset(hub_data->udev, port_num);
			if (ret != 0) {
				LOG_ERR("Failed to clear reset change: %d", ret);
			}
		}
	}

	if ((port_sts.wPortChange & USB_PORT_STAT_C_OVERCURRENT) != 0) {
		LOG_WRN("Port %d over-current detected", port_num);
		ret = usbh_req_clear_hcfs_c_port_over_current(hub_data->udev, port_num);
		if (ret != 0) {
			LOG_ERR("Failed to clear over-current change: %d", ret);
		}
		port_instance->state = PORT_STATE_DISABLED;
		port_instance->enum_pending = false;
		return;
	}

	if ((port_sts.wPortStatus & USB_PORT_STAT_CONNECTION) == 0) {
		LOG_DBG("Port %d disconnected", port_num);
		hub_port_disconnect_child(hub_data, port_instance);
		port_instance->state = PORT_STATE_DISCONNECTED;
		port_instance->enum_pending = false;
		return;
	}

	/*
	 * Keep a live child only when CurrentConnectStatus is still set (checked
	 * above). Do not disconnect or re-reset on stale C_PORT_ENABLE alone.
	 */
	if (port_instance->udev != NULL) {
		LOG_DBG("Port %d device still active (status=0x%04x change=0x%04x)", port_num,
			port_sts.wPortStatus, port_sts.wPortChange);
		port_instance->state = PORT_STATE_ENABLED;
		port_instance->enum_pending = false;
		return;
	}

	if (port_instance->enum_pending || port_instance->state == PORT_STATE_RESETTING) {
		LOG_DBG("Port %d connection change ignored — reset/enum in progress", port_num);
		return;
	}

	LOG_DBG("Device connected to port %d, scheduling reset and enumeration", port_num);
	port_instance->state = PORT_STATE_DISABLED;
	port_instance->reset_count = CONFIG_USBH_HUB_PORT_RESET_TIMES;
	port_instance->enum_pending = true;
}

static void hub_port_process(struct usbh_hub_data *const hub_data,
			     struct usb_hub_port *const port_instance)
{
	struct usb_port_status port_sts;
	const uint8_t port_num = port_instance->num;
	uint16_t port_status;
	uint16_t port_change;
	int ret;

	LOG_DBG("Processing port %d, state=%d", port_num, port_instance->state);

	while (hub_data->connected) {
		switch (port_instance->state) {
		case PORT_STATE_DISABLED:
			if (port_instance->reset_count == 0) {
				LOG_ERR("Port %d reset retry count exhausted, giving up", port_num);
				return;
			}

			ret = usbh_req_set_hcfs_port_reset(hub_data->udev, port_num);
			if (ret != 0) {
				LOG_ERR("Failed to reset port: %d", ret);
				goto error_recovery;
			}

			port_instance->reset_count--;
			port_instance->state = PORT_STATE_RESETTING;
			/* specification requires 10-20ms, Default is 20ms for worst case. */
			k_sleep(K_MSEC(CONFIG_USBH_HUB_PORT_RESET_DELAY_MS));
			continue;

		case PORT_STATE_RESETTING: {
			const int64_t reset_deadline =
				k_uptime_get() + CONFIG_USBH_HUB_PORT_RESET_TIMEOUT_MS;
			bool reset_done = false;

			/*
			 * USB 2.0 §11.5.1.10 / Table 11-22: C_PORT_RESET is set when
			 * reset signalling completes. TDRST (PORT_RESET_DELAY_MS) is only
			 * the minimum drive time — completion may land later under TT/load.
			 * Poll until C_PORT_RESET or timeout; do not re-issue PORT_RESET
			 * while the current attempt may still be finishing.
			 */
			do {
				ret = usbh_req_get_port_status(hub_data->udev, port_num,
							       &port_status, &port_change);
				if (ret != 0) {
					LOG_ERR("Failed to get port status for reset check: %d",
						ret);
					goto error_recovery;
				}

				port_sts.wPortStatus = port_status;
				port_sts.wPortChange = port_change;

				if ((port_sts.wPortStatus & USB_PORT_STAT_CONNECTION) == 0) {
					LOG_DBG("Port %d disconnected during reset poll", port_num);
					port_instance->state = PORT_STATE_DISCONNECTED;
					port_instance->enum_pending = false;
					hub_port_disconnect_child(hub_data, port_instance);
					return;
				}

				if ((port_sts.wPortChange & USB_PORT_STAT_C_RESET) != 0) {
					reset_done = true;
					break;
				}

				if (k_uptime_get() >= reset_deadline) {
					break;
				}

				k_sleep(K_MSEC(CONFIG_USBH_HUB_PORT_RESET_POLL_MS));
			} while (true);

			if (!reset_done) {
				if (port_instance->reset_count > 0) {
					LOG_WRN("Port %d reset timeout, retrying (%d left)",
						port_num, port_instance->reset_count);
					port_instance->state = PORT_STATE_DISABLED;
					k_sleep(K_MSEC(CONFIG_USBH_HUB_ENUM_RETRY_DELAY_MS));
					continue;
				}

				LOG_ERR("Port %d reset max retries exceeded", port_num);
				port_instance->state = PORT_STATE_DISABLED;
				return;
			}

			LOG_DBG("Port %d reset completed", port_num);

			ret = usbh_req_clear_hcfs_c_port_reset(hub_data->udev, port_num);
			if (ret != 0) {
				LOG_ERR("Failed to clear reset feature: %d", ret);
				goto error_recovery;
			}
			LOG_DBG("Port %d: Cleared reset change bit", port_num);

			ret = usbh_req_get_port_status(hub_data->udev, port_num, &port_status,
						       &port_change);
			if (ret != 0) {
				LOG_ERR("Failed to get port status after reset: %d", ret);
				goto error_recovery;
			}

			port_sts.wPortStatus = port_status;
			port_sts.wPortChange = port_change;

			if ((port_sts.wPortStatus & USB_PORT_STAT_CONNECTION) == 0) {
				LOG_WRN("Hub addr=%u level=%u port=%u: disconnected during "
					"reset status=0x%04x change=0x%04x state=RESETTING "
					"reset_left=%u",
					(unsigned int)hub_data->udev->addr,
					(unsigned int)hub_data->udev->level, (unsigned int)port_num,
					(unsigned int)port_sts.wPortStatus,
					(unsigned int)port_sts.wPortChange,
					(unsigned int)port_instance->reset_count);
				port_instance->state = PORT_STATE_DISCONNECTED;
				port_instance->enum_pending = false;
				hub_port_disconnect_child(hub_data, port_instance);
				return;
			}

			if ((port_sts.wPortStatus & USB_PORT_STAT_ENABLE) == 0) {
				LOG_WRN("Port %d not enabled after reset", port_num);

				if (port_instance->reset_count > 0) {
					LOG_WRN("Port %d retrying reset (%d left)", port_num,
						port_instance->reset_count);
					port_instance->state = PORT_STATE_DISABLED;
					k_sleep(K_MSEC(CONFIG_USBH_HUB_ENUM_RETRY_DELAY_MS));
					continue;
				}

				LOG_ERR("Port %d max reset retries exceeded", port_num);
				port_instance->state = PORT_STATE_DISABLED;
				return;
			}

			if (CONFIG_USBH_HUB_POST_PORT_RESET_MS > 0) {
				k_sleep(K_MSEC(CONFIG_USBH_HUB_POST_PORT_RESET_MS));
			}

			/*
			 * USB 2.0 §7.1.7.5 / Ch. 11: sample current status after
			 * TRSTRCY before starting downstream enumeration — the device
			 * may have disconnected while reset recovery ran.
			 */
			ret = usbh_req_get_port_status(hub_data->udev, port_num, &port_status,
						       &port_change);
			if (ret != 0) {
				LOG_ERR("Failed to get port status after TRSTRCY: %d", ret);
				goto error_recovery;
			}

			port_sts.wPortStatus = port_status;
			port_sts.wPortChange = port_change;

			if ((port_sts.wPortStatus & USB_PORT_STAT_CONNECTION) == 0) {
				LOG_DBG("Port %d disconnected during TRSTRCY", port_num);
				port_instance->state = PORT_STATE_DISCONNECTED;
				port_instance->enum_pending = false;
				hub_port_disconnect_child(hub_data, port_instance);
				return;
			}

			if ((port_sts.wPortStatus & USB_PORT_STAT_ENABLE) == 0) {
				LOG_WRN("Port %d not enabled after TRSTRCY", port_num);

				if (port_instance->reset_count > 0) {
					LOG_WRN("Port %d retrying reset (%d left)", port_num,
						port_instance->reset_count);
					port_instance->state = PORT_STATE_DISABLED;
					k_sleep(K_MSEC(CONFIG_USBH_HUB_ENUM_RETRY_DELAY_MS));
					continue;
				}

				LOG_ERR("Port %d max reset retries exceeded", port_num);
				port_instance->state = PORT_STATE_DISABLED;
				return;
			}

			ret = enumerate_port_device(hub_data, port_instance, port_num, &port_sts);
			if (ret != 0) {
				if (port_instance->reset_count > 0) {
					LOG_WRN("Port %d enumeration failed, retrying (%d left)",
						port_num, port_instance->reset_count);
					port_instance->state = PORT_STATE_DISABLED;
					k_sleep(K_MSEC(CONFIG_USBH_HUB_ENUM_RETRY_DELAY_MS));
					continue;
				}

				LOG_ERR("Port %d enumeration max retries exceeded", port_num);
				port_instance->state = PORT_STATE_DISABLED;
				return;
			}

			port_instance->state = PORT_STATE_ENABLED;
			port_instance->reset_count = CONFIG_USBH_HUB_PORT_RESET_TIMES;
			return;
		}

		default:
			LOG_ERR("Port %d in unsupported state: %d", port_num, port_instance->state);
			return;
		}

error_recovery:
		if (port_instance->reset_count == 0) {
			LOG_ERR("Port %d max retries exceeded, moving to disabled", port_num);
			port_instance->state = PORT_STATE_DISABLED;
			return;
		}

		port_instance->reset_count--;
		hub_port_disconnect_child(hub_data, port_instance);
		port_instance->state = PORT_STATE_DISCONNECTED;

		LOG_WRN("Port %d error recovery, %d retries left", port_num,
			port_instance->reset_count);
		k_sleep(K_MSEC(CONFIG_USBH_HUB_ERROR_RECOVERY_DELAY_MS));

		ret = usbh_req_get_port_status(hub_data->udev, port_num, &port_status,
					       &port_change);
		if (ret != 0 || (port_status & USB_PORT_STAT_CONNECTION) == 0) {
			port_instance->state = PORT_STATE_DISCONNECTED;
			return;
		}

		port_instance->state = PORT_STATE_DISABLED;
	}
}

void usbh_hub_force_port_scan(struct usb_device *hub, uint8_t port)
{
	struct usbh_hub_data *hub_data;
	unsigned int pidx;

	if (hub == NULL || port == 0U) {
		return;
	}

	hub_data = hub_data_for_hub_device(hub);
	if (hub_data == NULL || !hub_data->connected) {
		return;
	}

	pidx = port - 1U;
	if (pidx >= hub_data->port_count) {
		return;
	}

	LOG_INF("Hub addr=%u: force port %u status scan", hub->addr, port);
	hub_port_handle_change(hub_data, &hub_data->port_list[pidx]);

	if (hub_data->connected && hub_data->state == HUB_STATE_OPERATIONAL &&
	    hub_data->interrupt_transfer == NULL) {
		(void)hub_start_interrupt(hub_data);
	}

	k_work_submit_to_queue(&hub_work_q, &hub_data->hub_work);
}

void usbh_hub_orphan_port_child(struct usb_device *child)
{
	struct usb_device *hub;
	uint8_t port;
	unsigned int pidx;
	struct usbh_hub_data *hub_data;

	if (child == NULL || child->hub == NULL || child->hub_port == 0U) {
		return;
	}

	hub = child->hub;
	port = child->hub_port;
	pidx = port - 1U;

	hub_data = hub_data_for_hub_device(hub);
	if (hub_data == NULL || pidx >= hub_data->port_count) {
		return;
	}

	k_mutex_lock(&hub_data->lock, K_FOREVER);
	if (hub_data->port_list[pidx].udev != child) {
		k_mutex_unlock(&hub_data->lock);
		return;
	}

	hub_data->port_list[pidx].udev = NULL;
	hub_data->port_list[pidx].enum_pending = false;
	k_mutex_unlock(&hub_data->lock);

	if (!hub_data->connected || hub_data->state != HUB_STATE_OPERATIONAL) {
		hub_data->port_list[pidx].state = PORT_STATE_DISCONNECTED;
		return;
	}

	{
		uint16_t port_status;
		uint16_t port_change;
		int ret;

		ret = usbh_req_get_port_status(hub, port, &port_status, &port_change);
		if (ret == 0 && (port_status & USB_PORT_STAT_CONNECTION) != 0) {
			LOG_INF("Hub port %u: replug after disconnect — schedule enum", port);
			hub_data->port_list[pidx].state = PORT_STATE_DISABLED;
			hub_data->port_list[pidx].reset_count = CONFIG_USBH_HUB_PORT_RESET_TIMES;
			hub_data->port_list[pidx].enum_pending = true;
			k_work_submit_to_queue(&hub_work_q, &hub_data->hub_work);
		} else {
			hub_data->port_list[pidx].state = PORT_STATE_DISCONNECTED;
		}
	}
}

static void hub_process_data(struct usbh_hub_data *const hub_data)
{
	uint16_t hub_status;
	uint16_t hub_change;
	uint8_t port_index;
	bool hub_changed = false;
	bool clear_local_power = false;
	bool clear_over_current = false;
	int ret;

	if (!hub_data->connected) {
		return;
	}

	if (hub_data->state != HUB_STATE_OPERATIONAL) {
		LOG_WRN("Hub not ready for data processing (state=%d)", hub_data->state);
		return;
	}

	for (port_index = 0; port_index <= hub_data->port_count; ++port_index) {
		if (((0x01U << (port_index & 0x07U)) & (hub_data->int_buffer[port_index >> 3U])) ==
		    0) {
			continue;
		}

		if (port_index != 0) {
			LOG_DBG("Hub level %d port %d status changed, starting processing",
				hub_data->udev->level, port_index);
			hub_port_handle_change(hub_data, &hub_data->port_list[port_index - 1]);
		} else {
			hub_changed = true;
		}
	}

	memset(hub_data->int_buffer, 0, sizeof(hub_data->int_buffer));

	if (hub_changed) {
		LOG_INF("Hub level %d status changed, processing", hub_data->udev->level);
		ret = usbh_req_get_hub_status(hub_data->udev, &hub_status, &hub_change);

		if (!hub_data->connected || hub_data->state != HUB_STATE_OPERATIONAL) {
			return;
		}

		if (ret != 0) {
			LOG_ERR("Failed to get hub status: %d", ret);
		} else {
			hub_data->status.wHubStatus = hub_status;
			hub_data->status.wHubChange = hub_change;
			LOG_DBG("Hub status: 0x%04x, change: 0x%04x", hub_data->status.wHubStatus,
				hub_data->status.wHubChange);
			clear_local_power = (hub_change & USB_HUB_CHANGE_LOCAL_POWER) != 0;
			clear_over_current = (hub_change & USB_HUB_CHANGE_OVER_CURRENT) != 0;
		}

		if (clear_local_power) {
			LOG_WRN("Hub local power status changed");
			ret = usbh_req_clear_hcfs_c_hub_local_power(hub_data->udev);
			if (ret != 0) {
				LOG_ERR("Failed to clear hub local power feature: %d", ret);
			}
		}

		if (clear_over_current) {
			LOG_ERR("Hub over-current detected!");
			ret = usbh_req_clear_hcfs_c_hub_over_current(hub_data->udev);
			if (ret != 0) {
				LOG_ERR("Failed to clear hub over-current feature: %d", ret);
			}
			for (uint8_t i = 0; i < hub_data->port_count; i++) {
				ret = usbh_req_set_hcfs_port_power(hub_data->udev, i + 1);
				if (ret != 0) {
					LOG_ERR("Failed to re-power port %d after over-current: %d",
						i + 1, ret);
				}
			}
		}
	}

	for (port_index = 0; port_index < hub_data->port_count; ++port_index) {
		struct usb_hub_port *const port_instance = &hub_data->port_list[port_index];

		if (!port_instance->enum_pending) {
			continue;
		}

		port_instance->enum_pending = false;

		if (!hub_data->connected) {
			break;
		}

		hub_port_process(hub_data, port_instance);
	}

	if (usbh_device_accepts_io(hub_data->udev, NULL)) {
		ret = hub_start_interrupt(hub_data);
		if (ret != 0 && ret != -EINVAL) {
			LOG_ERR("Failed to start interrupt monitoring: %d", ret);
		}
	}
}

#define USBH_HUB_IRQ_RESTART_MS 100

static bool hub_irq_err_needs_delayed_restart(int err)
{
	return err == -EIO || err == -ECONNRESET || err == -ENODEV;
}

static bool hub_irq_device_io_gone(int err)
{
	return err == -ENODEV || err == -ESHUTDOWN;
}

static void hub_irq_restart_work_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct usbh_hub_data *hub_data =
		CONTAINER_OF(dwork, struct usbh_hub_data, irq_restart_work);
	int err = 0;
	int ret;

	if (!hub_data->connected || hub_data->state != HUB_STATE_OPERATIONAL) {
		return;
	}

	if (!usbh_device_accepts_io(hub_data->udev, &err)) {
		if (hub_irq_device_io_gone(err)) {
			return;
		}
		(void)k_work_schedule(&hub_data->irq_restart_work, K_MSEC(USBH_HUB_IRQ_RESTART_MS));
		return;
	}

	ret = hub_start_interrupt(hub_data);
	if (ret != 0 && ret != -EINVAL) {
		if (hub_irq_device_io_gone(ret)) {
			return;
		}
		LOG_DBG("Hub level %u IRQ restart failed %d — retry",
			(unsigned int)hub_data->udev->level, ret);
		(void)k_work_schedule(&hub_data->irq_restart_work, K_MSEC(USBH_HUB_IRQ_RESTART_MS));
	}
}

static int hub_interrupt_in_cb(struct usb_device *const udev, struct uhc_transfer *const xfer)
{
	struct usbh_hub_data *const hub_data = (void *)xfer->priv;
	struct net_buf *buf = xfer->buf;

	if (!hub_data->connected) {
		hub_data->interrupt_transfer = NULL;
		goto cleanup;
	}

	if (xfer->err != 0 || buf == NULL || buf->len == 0) {
		const int err = xfer->err;

		if (hub_irq_err_needs_delayed_restart(err)) {
			LOG_DBG("Hub level %d interrupt transfer failed (err=%d)",
				hub_data->udev->level, err);
		} else {
			LOG_WRN("Hub level %d interrupt transfer failed (err=%d)",
				hub_data->udev->level, err);
		}

		hub_data->interrupt_transfer = NULL;
		if (hub_irq_err_needs_delayed_restart(err)) {
			(void)k_work_schedule(&hub_data->irq_restart_work,
					      K_MSEC(USBH_HUB_IRQ_RESTART_MS));
			goto cleanup;
		}
	} else {
		memcpy(hub_data->int_buffer, buf->data,
		       MIN(buf->len, sizeof(hub_data->int_buffer)));

		LOG_DBG("Hub level %d interrupt data received: length=%d", hub_data->udev->level,
			buf->len);
	}

	hub_data->interrupt_transfer = NULL;
	k_work_submit_to_queue(&hub_work_q, &hub_data->hub_work);

cleanup:
	if (buf != NULL) {
		net_buf_unref(buf);
	}

	(void)uhc_xfer_unref(xfer);
	return 0;
}

static int hub_initialize(struct usbh_hub_data *hub_data)
{
	struct usb_device *udev;
	uint16_t total_hub_desc_len = 0;
	int ret;

	LOG_DBG("Getting 7-byte hub descriptor");

	ret = usbh_req_desc_hub(hub_data->udev, hub_data->hub_desc_buf,
				sizeof(struct usb_hub_descriptor));
	if (ret != 0) {
		LOG_ERR("Failed to get hub descriptor: %d", ret);
		return ret;
	}

	udev = hub_data->udev;
	hub_data->port_count = hub_data->hub_desc.bNbrPorts;

	if (hub_data->port_count > ARRAY_SIZE(hub_data->port_list)) {
		LOG_WRN("Hub reports %d ports, clamping to %zu", hub_data->port_count,
			ARRAY_SIZE(hub_data->port_list));
		hub_data->port_count = ARRAY_SIZE(hub_data->port_list);
	}

	LOG_DBG("Hub has %d port_count", hub_data->port_count);

	/* Store hub think time */
	udev->tt = USB_HUB_GET_THINK_TIME(sys_le16_to_cpu(hub_data->hub_desc.wHubCharacteristics));
	LOG_DBG("hub think time: 0x%04x", udev->tt);

	total_hub_desc_len = 7 + ((hub_data->port_count + 7) >> 3) + 1;
	/* Get full hub descriptor */
	LOG_DBG("Getting full hub descriptor (length=%d)", total_hub_desc_len);
	ret = usbh_req_desc_hub(hub_data->udev, hub_data->hub_desc_buf, total_hub_desc_len);
	if (ret != 0) {
		LOG_ERR("Failed to get full hub descriptor: %d", ret);
		return ret;
	}

	for (uint8_t i = 0; i < hub_data->port_count; i++) {
		hub_data->port_list[i].udev = NULL;
		hub_data->port_list[i].hub = hub_data;
		hub_data->port_list[i].reset_count = CONFIG_USBH_HUB_PORT_RESET_TIMES;
		hub_data->port_list[i].num = i + 1;
		hub_data->port_list[i].enum_pending = false;
	}

	for (uint8_t i = 0; i < hub_data->port_count; i++) {
		LOG_DBG("Setting port %d power", i + 1);
		ret = usbh_req_set_hcfs_port_power(hub_data->udev, i + 1);
		if (ret != 0) {
			LOG_ERR("Failed to set port %d power: %d", i + 1, ret);
		}
	}

	k_msleep(hub_data->hub_desc.bPwrOn2PwrGood * 2U);

	hub_log_info(hub_data);

	return 0;
}

static void hub_process(struct k_work *work)
{
	struct usbh_hub_data *hub_data = CONTAINER_OF(work, struct usbh_hub_data, hub_work);
	int ret;

	if (!hub_data->connected) {
		return;
	}

	if (hub_data->state == HUB_STATE_OPERATIONAL) {
		hub_process_data(hub_data);
		return;
	}

	if (hub_data->state != HUB_STATE_INIT) {
		LOG_WRN("Hub not in INIT state, skipping initialization");
		return;
	}

	ret = hub_initialize(hub_data);

	/* hub may have been removed while hub_initialize */
	if (!hub_data->connected) {
		return;
	}

	k_mutex_lock(&hub_data->lock, K_FOREVER);
	if (ret != 0) {
		hub_data->state = HUB_STATE_ERROR;
		k_mutex_unlock(&hub_data->lock);
		LOG_ERR("Hub initialization failed: %d", ret);
		return;
	}

	if (hub_data->state != HUB_STATE_INIT) {
		k_mutex_unlock(&hub_data->lock);
		LOG_WRN("Hub state changed during initialization, skipping");
		return;
	}

	hub_data->state = HUB_STATE_OPERATIONAL;
	k_mutex_unlock(&hub_data->lock);

	ret = hub_start_interrupt(hub_data);
	if (ret != 0) {
		LOG_ERR("Failed to start interrupt monitoring: %d", ret);
	}
}

static int usbh_hub_probe(struct usbh_class_data *const c_data, struct usb_device *const udev,
			  const uint8_t iface)
{
	struct usbh_hub_data *hub_data;
	const struct usb_desc_header *header;
	const void *desc_start;
	const void *desc_end;
	uint8_t target_iface;

	if (udev->level > CONFIG_USBH_HUB_MAX_LEVELS) {
		LOG_ERR("Hub chain depth limit exceeded (%d > %d)", udev->level,
			CONFIG_USBH_HUB_MAX_LEVELS);
		return -ENOSPC;
	}

	/* Convert device-level match to interface 0 */
	if (iface == USBH_CLASS_IFNUM_DEVICE) {
		target_iface = 0;
	} else {
		target_iface = iface;
	}

	LOG_DBG("USB HUB device probe at interface %u", target_iface);

	desc_start = usbh_desc_get_iface(udev, target_iface);
	if (desc_start == NULL) {
		LOG_ERR("Failed to find interface %u descriptor", target_iface);
		return -ENOTSUP;
	}

	/* Get the start of next function as the end of current function */
	const void *cfg_end;

	if (usbh_desc_cfg_bounds(udev->cfg_desc, udev->cfg_desc_len, &cfg_end) != 0) {
		LOG_ERR("Configuration descriptor bounds invalid");
		return -EINVAL;
	}

	desc_end = usbh_desc_get_next_function(desc_start, cfg_end);

	hub_data = c_data->priv;
	memset(hub_data, 0, sizeof(*hub_data));

	hub_data->udev = udev;
	hub_data->uhs_ctx = (struct usbh_context *)udev->ctx;
	hub_data->state = HUB_STATE_INIT;

	/* Parse interrupt endpoint within the interface descriptors */
	header = (const void *)desc_start;
	while (header != NULL) {
		/* Stop if we've reached the next function */
		if ((desc_end != NULL) && ((void *)header >= desc_end)) {
			break;
		}

		if (usbh_desc_is_valid_endpoint(header)) {
			const struct usb_ep_descriptor *ep_desc = (const void *)header;

			if ((ep_desc->bEndpointAddress & USB_EP_DIR_MASK) == USB_EP_DIR_IN &&
			    (ep_desc->bmAttributes & USB_EP_TRANSFER_TYPE_MASK) ==
				    USB_EP_TYPE_INTERRUPT) {
				hub_data->int_ep = ep_desc;
				LOG_DBG("Found hub interrupt IN endpoint 0x%02x",
					ep_desc->bEndpointAddress);
				break;
			}
		}

		header = usbh_desc_get_next(header, cfg_end);
	}

	hub_data->connected = true;

	k_mutex_init(&hub_data->lock);
	k_work_init(&hub_data->hub_work, hub_process);
	k_work_init_delayable(&hub_data->irq_restart_work, hub_irq_restart_work_fn);

	k_work_submit_to_queue(&hub_work_q, &hub_data->hub_work);

	return 0;
}

static int usbh_hub_removed(struct usbh_class_data *const cdata)
{
	struct usbh_hub_data *hub_data;
	struct k_work_sync sync;
	uint16_t vendor_id;
	uint16_t product_id;
	uint8_t level;
	int ret;

	hub_data = cdata->priv;

	level = hub_data->udev->level;
	vendor_id = hub_data->udev->dev_desc.idVendor;
	product_id = hub_data->udev->dev_desc.idProduct;

	hub_data->connected = false;

	k_mutex_lock(&hub_data->lock, K_FOREVER);
	hub_data->state = HUB_STATE_ERROR;
	k_mutex_unlock(&hub_data->lock);

	k_work_cancel_sync(&hub_data->hub_work, &sync);
	(void)k_work_cancel_delayable(&hub_data->irq_restart_work);

	/* Recursively disconnect all child hubs and devices */
	hub_recursive_disconnect(hub_data);

	if (hub_data->interrupt_transfer != NULL) {
		ret = usbh_xfer_dequeue(hub_data->udev, hub_data->interrupt_transfer);
		if (ret != 0) {
			LOG_ERR("Failed to dequeue interrupt transfer: %d", ret);
		}
		hub_data->interrupt_transfer = NULL;
		LOG_DBG("Interrupt transfer cancelled");
	}

	LOG_INF("Hub (level %d, Vendor ID: 0x%04x, Product ID: 0x%04x) removal completed", level,
		vendor_id, product_id);

	return 0;
}

static int usbh_hub_init(struct usbh_class_data *const c_data)
{
	return 0;
}

static struct usbh_class_filter hub_filters[] = {
	{
		/* All hub types report bDeviceProtocol == 0x00; match interface only. */
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
		.class = USB_HUB_CLASS_CODE,
		.sub = USB_HUB_SUBCLASS_CODE,
		.proto = USB_HUB_PR_FS,
	},
	{
		/* HS hub with single TT: proto only meaningful in the interface descriptor */
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
		.class = USB_HUB_CLASS_CODE,
		.sub = USB_HUB_SUBCLASS_CODE,
		.proto = USB_HUB_PR_HS_SINGLE_TT,
	},
	{
		/* HS hub with multiple TTs: proto only meaningful in the interface descriptor */
		.flags = USBH_CLASS_MATCH_CODE_TRIPLE,
		.class = USB_HUB_CLASS_CODE,
		.sub = USB_HUB_SUBCLASS_CODE,
		.proto = USB_HUB_PR_HS_MULTI_TT,
	},
	{0},
};

static struct usbh_class_api usbh_hub_class_api = {
	.init = usbh_hub_init,
	.probe = usbh_hub_probe,
	.removed = usbh_hub_removed,
};

static int usbh_hub_init_wq(void)
{
	k_work_queue_init(&hub_work_q);
	k_work_queue_start(&hub_work_q, hub_stack, K_KERNEL_STACK_SIZEOF(hub_stack),
			   CONFIG_SYSTEM_WORKQUEUE_PRIORITY, NULL);
	k_thread_name_set(k_work_queue_thread_get(&hub_work_q), "usbh_hub_wq");

	return 0;
}

SYS_INIT(usbh_hub_init_wq, POST_KERNEL, CONFIG_USBH_HUB_INIT_PRIO);

#define USBH_DEFINE_HUB_CLASS(i, _)                                                                \
	static struct usbh_hub_data usbh_hub_data##i;                                              \
	USBH_DEFINE_CLASS(UTIL_CAT(usbh_hub_class_, i), &usbh_hub_class_api, &usbh_hub_data##i,    \
			  hub_filters)

LISTIFY(CONFIG_USBH_HUB_INSTANCES_COUNT, USBH_DEFINE_HUB_CLASS, (;), _)
