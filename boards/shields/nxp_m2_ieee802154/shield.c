/*
 * Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * IEEE 802.15.4 RCP start sequence for the NXP M.2 IW612/IW610 modules.
 *
 * The IW61x firmware, which also runs the IEEE 802.15.4 radio, is uploaded
 * by the NXP HCI driver when the HCI transport is opened. Open and close the
 * transport once at boot to upload it, then route the RCP SPI lines
 * (optional), run the HDLC RCP deferred init and bring the OpenThread
 * interface up, so that OpenThread applications need no board-specific code.
 * The firmware keeps running after the transport is closed, and a later
 * bt_enable() from the application does not upload it again.
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/bluetooth.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/hdlc_rcp_if/hdlc_rcp_if.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/openthread.h>

LOG_MODULE_REGISTER(nxp_m2_ieee802154, CONFIG_LOG_DEFAULT_LEVEL);

#define ZEPHYR_USER_NODE DT_PATH(zephyr_user)

#if DT_NODE_HAS_PROP(ZEPHYR_USER_NODE, nxp_m2_spi_enable_gpios)
static int m2_spi_enable(void)
{
	const struct gpio_dt_spec spi_enable =
		GPIO_DT_SPEC_GET(ZEPHYR_USER_NODE, nxp_m2_spi_enable_gpios);
	int err;

	if (!gpio_is_ready_dt(&spi_enable)) {
		LOG_ERR("spi-enable gpio not ready");
		return -ENODEV;
	}

	/* Route the IEEE 802.15.4 SPI lines only once the firmware runs */
	err = gpio_pin_configure_dt(&spi_enable, GPIO_OUTPUT_ACTIVE);
	if (err != 0) {
		LOG_ERR("Failed to set spi-enable gpio: %d", err);
	}

	return err;
}
#else
static int m2_spi_enable(void)
{
	return 0;
}
#endif /* DT_NODE_HAS_PROP(ZEPHYR_USER_NODE, nxp_m2_spi_enable_gpios) */

/* Nothing is expected from the controller while the shield holds the transport */
static int m2_hci_recv(const struct device *dev, struct net_buf *buf)
{
	ARG_UNUSED(dev);

	net_buf_unref(buf);

	return 0;
}

/*
 * The nxp,bt-hci-uart node only describes the module; the HCI device is its
 * zephyr,bt-hci-uart parent, whose open() runs the NXP firmware upload.
 */
#define M2_HCI_NODE DT_PARENT(DT_COMPAT_GET_ANY_STATUS_OKAY(nxp_bt_hci_uart))

static int m2_fw_upload(void)
{
	const struct device *hci = DEVICE_DT_GET(M2_HCI_NODE);
	int err;

	if (!device_is_ready(hci)) {
		LOG_ERR("HCI device not ready");
		return -ENODEV;
	}

	/* The NXP HCI driver uploads the IW61x firmware from open() */
	err = bt_hci_open(hci, m2_hci_recv);
	if (err != 0) {
		LOG_ERR("HCI open failed: %d", err);
		return err;
	}

	err = bt_hci_close(hci);
	if (err != 0) {
		LOG_ERR("HCI close failed: %d", err);
	}

	return err;
}

static K_THREAD_STACK_DEFINE(m2_rcp_start_stack,
			     CONFIG_SHIELD_NXP_M2_IEEE802154_RCP_START_STACK_SIZE);
static struct k_thread m2_rcp_start_thread_data;

/*
 * The HDLC RCP SPI driver processes RX from the system work queue, and
 * deferred_init() blocks until the RCP answers. Run the start sequence from
 * a dedicated thread so that the system work queue stays free.
 */
static void m2_rcp_start_thread(void *p1, void *p2, void *p3)
{
	struct net_if *iface = net_if_get_first_by_type(&NET_L2_GET_NAME(OPENTHREAD));
	const struct hdlc_driver_api *api;
	int err;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	if (iface == NULL) {
		LOG_ERR("OpenThread interface not found");
		return;
	}

	k_sleep(K_MSEC(CONFIG_SHIELD_NXP_M2_IEEE802154_RCP_START_DELAY));

	err = m2_spi_enable();
	if (err != 0) {
		return;
	}

	api = net_if_get_device(iface)->api;
	if ((api != NULL) && (api->deferred_init != NULL)) {
		err = api->deferred_init();
		if (err != 0) {
			LOG_ERR("HDLC RCP deferred init failed: %d", err);
			return;
		}
	}

	err = net_if_up(iface);
	if ((err != 0) && (err != -EALREADY)) {
		LOG_ERR("Failed to bring OpenThread interface up: %d", err);
	}
}

/*
 * The firmware is uploaded synchronously, before main() runs, so that the
 * shield is done with the HCI transport before the application can call
 * bt_enable(). The rest of the sequence runs from a thread created at run
 * time rather than with K_THREAD_DEFINE(): static threads only start once
 * every SYS_INIT level has completed, which can be delayed by other
 * APPLICATION level hooks (e.g. net_config waiting for DHCP).
 */
static int m2_rcp_start_init(void)
{
	int err;

	err = m2_fw_upload();
	if (err != 0) {
		return err;
	}

	(void)k_thread_create(&m2_rcp_start_thread_data, m2_rcp_start_stack,
			      K_THREAD_STACK_SIZEOF(m2_rcp_start_stack), m2_rcp_start_thread,
			      NULL, NULL, NULL, K_PRIO_PREEMPT(10), 0, K_NO_WAIT);
	(void)k_thread_name_set(&m2_rcp_start_thread_data, "m2_rcp_start");

	return 0;
}

SYS_INIT(m2_rcp_start_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
