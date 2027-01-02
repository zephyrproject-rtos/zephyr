/*
 * SPDX-FileCopyrightText: Copyright 2025 - 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <sample_usbd.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/usb/class/usb_cdc.h>
#include <zephyr/usb/usbd.h>
#include <zephyr/usb/usbh.h>
#include <zephyr/ztest.h>

#include "usbh_ch9.h"
#include "usbh_device.h"

#define USBD_CDC_ECM_DT_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(zephyr_cdc_ecm_ethernet)

#define NET_IFACE_CARRIER_WAIT_INTERVAL K_MSEC(1)
#define CDC_ECM_TEST_ETHERTYPE          0x88B5

LOG_MODULE_REGISTER(cdc_ecm_test, LOG_LEVEL_INF);

USBH_CONTROLLER_DEFINE(uhs_ctx, DEVICE_DT_GET(DT_NODELABEL(zephyr_uhc0)));

static struct usbd_context *test_usbd;
static struct usb_device *test_udev;

static struct net_if *host_iface;
static struct net_if *device_iface;

static uint8_t test_tx_payload[NET_ETH_MAX_FRAME_SIZE];
static uint8_t test_rx_payload[NET_ETH_MAX_FRAME_SIZE];

static void cdc_ecm_get_eth_iface(void)
{
	const struct device *usbh_cdc_ecm_dev =
		device_get_binding(CONFIG_USBH_CDC_ECM_ETH_DRV_NAME "0");
	const struct device *usbd_cdc_ecm_dev = DEVICE_DT_GET(USBD_CDC_ECM_DT_NODE);

	zassert_not_null(usbh_cdc_ecm_dev, "Failed to find usbh_cdc_ecm device");
	zassert_true(device_is_ready(usbd_cdc_ecm_dev), "CDC-ECM device not ready");

	device_iface = net_if_lookup_by_dev(usbd_cdc_ecm_dev);
	zassert_not_null(device_iface, "Failed to get device-side netif");

	host_iface = net_if_lookup_by_dev(usbh_cdc_ecm_dev);
	zassert_not_null(host_iface, "Failed to get host-side netif");
}

static bool cdc_ecm_wait_netif_carrier(struct net_if *iface, bool expected_carrier,
				       k_timeout_t timeout)
{
	k_timepoint_t end = sys_timepoint_calc(timeout);

	do {
		if (net_if_is_carrier_ok(iface) == expected_carrier) {
			return true;
		}

		if (sys_timepoint_expired(end)) {
			break;
		}

		k_sleep(NET_IFACE_CARRIER_WAIT_INTERVAL);
	} while (true);

	return false;
}

static void *cdc_ecm_test_setup(void)
{
	int ret;

	cdc_ecm_get_eth_iface();

	zassert_ok(usbh_init(&uhs_ctx), "Failed to initialize USB host");
	zassert_ok(usbh_enable(&uhs_ctx), "Failed to enable USB host");
	zassert_ok(uhc_bus_reset(uhs_ctx.dev), "Failed to signal bus reset");
	zassert_ok(uhc_bus_resume(uhs_ctx.dev), "Failed to signal bus resume");
	zassert_ok(uhc_sof_enable(uhs_ctx.dev), "Failed to enable SoF generator");

	zassert_not_null(host_iface, "Invalid host-side netif");
	ret = net_if_up(host_iface);
	zassert_true(ret == 0 || ret == -EALREADY, "Failed to bring up host-side netif");

	LOG_INF("Host controller enabled");

	test_usbd = sample_usbd_init_device(NULL);
	zassert_not_null(test_usbd, "Failed to setup USB device");
	zassert_ok(usbd_enable(test_usbd), "Failed to enable device support");

	zassert_not_null(device_iface, "Invalid device-side netif");
	ret = net_if_up(device_iface);
	zassert_true(ret == 0 || ret == -EALREADY, "Failed to bring up device-side netif");

	LOG_INF("Device support enabled");

	/* Allow the host time to reset the device. */
	k_msleep(200);

	zassert_true(cdc_ecm_wait_netif_carrier(device_iface, true, K_MSEC(200)),
		     "Timeout waiting for device-side carrier ok (expected after net_if_up)");
	zassert_true(cdc_ecm_wait_netif_carrier(host_iface, true, K_MSEC(500)),
		     "Timeout waiting for host-side carrier ok (expected after USB enumeration)");

	test_udev = usbh_device_get_any(&uhs_ctx);
	zassert_not_null(test_udev, "Failed to get USB device after enumeration");

	return NULL;
}

static void cdc_ecm_test_before(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_not_null(test_udev, "Invalid USB device");

	zassert_not_null(host_iface, "Invalid host-side netif");
	zassert_not_null(device_iface, "Invalid device-side netif");

	zassert_true(net_if_is_up(device_iface), "Device-side netif should be up initially");
	zassert_true(net_if_is_up(host_iface), "Host-side netif should be up initially");

	zassert_true(net_if_is_carrier_ok(device_iface),
		     "Device-side netif carrier should be ok initially");
	zassert_true(net_if_is_carrier_ok(host_iface),
		     "Host-side netif carrier should be ok initially");
}

static void cdc_ecm_test_teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_not_null(host_iface, "Invalid host-side netif");
	zassert_not_null(device_iface, "Invalid device-side netif");

	zassert_ok(net_if_down(host_iface), "Failed to bring down host-side netif");
	zassert_ok(net_if_down(device_iface), "Failed to bring down device-side netif");

	zassert_ok(usbd_disable(test_usbd), "Failed to disable device support");

	/*
	 * TODO: Calling usbd_shutdown(test_usbd) here triggers a double shutdown issue in the USB
	 * device_next stack. This will be fixed in the future.
	 */

	LOG_INF("Device support disabled");

	zassert_ok(usbh_disable(&uhs_ctx), "Failed to disable host controller");
	zassert_ok(usbh_shutdown(&uhs_ctx), "Failed to shutdown host controller");

	LOG_INF("Host controller disabled");
}

static enum net_verdict cdc_ecm_test_l3_recv(struct net_if *iface, uint16_t ptype,
					     struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(ptype);

	net_pkt_set_family(pkt, NET_AF_UNSPEC);
	return NET_CONTINUE;
}

ETH_NET_L3_REGISTER(CDC_ECM_TEST_PACKET, CDC_ECM_TEST_ETHERTYPE, cdc_ecm_test_l3_recv);

static int cdc_ecm_open_packet_socket(struct net_if *iface)
{
	struct net_sockaddr_ll addr = {
		.sll_family = NET_AF_PACKET,
		.sll_ifindex = net_if_get_by_iface(iface),
	};
	struct timeval timeout = {
		.tv_sec = 1,
	};
	int ret;
	int sock;

	ret = zsock_socket(NET_AF_PACKET, NET_SOCK_DGRAM, net_htons(CDC_ECM_TEST_ETHERTYPE));
	zassert_true(ret >= 0, "Failed to create packet socket: %d", errno);
	sock = ret;

	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &timeout,
			       sizeof(timeout));
	zassert_ok(ret, "Failed to set packet socket timeout: %d", errno);

	ret = zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr));
	zassert_ok(ret, "Failed to bind packet socket: %d", errno);

	return sock;
}

static void cdc_ecm_fill_test_payload(uint8_t *data, size_t len, uint8_t seed)
{
	for (size_t i = 0; i < len; i++) {
		data[i] = (uint8_t)(seed + i + (i >> 8));
	}
}

static void cdc_ecm_send_test_frame(int sock, struct net_if *iface,
				    const struct net_linkaddr *dst_link, const uint8_t *payload,
				    size_t payload_len)
{
	struct net_sockaddr_ll dst = {
		.sll_family = NET_AF_PACKET,
		.sll_protocol = net_htons(CDC_ECM_TEST_ETHERTYPE),
		.sll_ifindex = net_if_get_by_iface(iface),
		.sll_halen = NET_ETH_ADDR_LEN,
	};
	ssize_t ret;

	zassert_equal(dst_link->len, NET_ETH_ADDR_LEN, "Invalid destination link address length");
	memcpy(dst.sll_addr, dst_link->addr, NET_ETH_ADDR_LEN);

	ret = zsock_sendto(sock, payload, payload_len, 0, (struct net_sockaddr *)&dst, sizeof(dst));
	zassert_equal(ret, (ssize_t)payload_len,
		      "Unexpected send length: got %zd, expected %zu, errno %d", ret, payload_len,
		      errno);
}

static void cdc_ecm_expect_test_frame(int sock, struct net_if *iface,
				      const struct net_linkaddr *src_link, const uint8_t *payload,
				      size_t payload_len)
{
	struct net_sockaddr_ll src = {0};
	net_socklen_t addrlen = sizeof(src);
	ssize_t ret;

	memset(test_rx_payload, 0, sizeof(test_rx_payload));
	ret = zsock_recvfrom(sock, test_rx_payload, sizeof(test_rx_payload), 0,
			     (struct net_sockaddr *)&src, &addrlen);
	zassert_equal(ret, (ssize_t)payload_len,
		      "Unexpected frame length: got %zd, expected %zu, errno %d", ret, payload_len,
		      errno);
	zassert_mem_equal(test_rx_payload, payload, payload_len, "Frame data mismatch");
	zassert_equal(addrlen, sizeof(src), "Unexpected source address length");
	zassert_equal(src.sll_family, NET_AF_PACKET, "Unexpected address family");
	zassert_equal(src.sll_ifindex, net_if_get_by_iface(iface), "Unexpected interface index");
	zassert_equal(src.sll_protocol, net_htons(CDC_ECM_TEST_ETHERTYPE), "Unexpected EtherType");
	zassert_equal(src.sll_halen, NET_ETH_ADDR_LEN, "Unexpected source link address length");
	zassert_mem_equal(src.sll_addr, src_link->addr, NET_ETH_ADDR_LEN,
			  "Unexpected source link address");
}

static void cdc_ecm_verify_frame_transfer(size_t frame_len)
{
	const struct net_linkaddr *host_link = net_if_get_link_addr(host_iface);
	const struct net_linkaddr *device_link = net_if_get_link_addr(device_iface);
	size_t payload_len;
	int host_sock;
	int device_sock;
	int ret;

	zassert_not_null(host_link, "Invalid host-side link address");
	zassert_not_null(device_link, "Invalid device-side link address");
	zassert_equal(host_link->len, NET_ETH_ADDR_LEN, "Invalid host-side link address length");
	zassert_equal(device_link->len, NET_ETH_ADDR_LEN,
		      "Invalid device-side link address length");
	zassert_true(frame_len > sizeof(struct net_eth_hdr), "Test frame too short");
	zassert_true(frame_len <= NET_ETH_MAX_FRAME_SIZE, "Test frame too long");

	payload_len = frame_len - sizeof(struct net_eth_hdr);

	host_sock = cdc_ecm_open_packet_socket(host_iface);
	device_sock = cdc_ecm_open_packet_socket(device_iface);

	cdc_ecm_fill_test_payload(test_tx_payload, payload_len, 0x31);
	cdc_ecm_send_test_frame(host_sock, host_iface, device_link, test_tx_payload, payload_len);
	cdc_ecm_expect_test_frame(device_sock, device_iface, host_link, test_tx_payload,
				  payload_len);

	cdc_ecm_fill_test_payload(test_tx_payload, payload_len, 0x82);
	cdc_ecm_send_test_frame(device_sock, device_iface, host_link, test_tx_payload, payload_len);
	cdc_ecm_expect_test_frame(host_sock, host_iface, device_link, test_tx_payload, payload_len);

	ret = zsock_close(host_sock);
	zassert_ok(ret, "Failed to close host packet socket: %d", errno);

	ret = zsock_close(device_sock);
	zassert_ok(ret, "Failed to close device packet socket: %d", errno);
}

ZTEST(cdc_ecm, test_get_mac_address)
{
	struct net_linkaddr *ll_addr;
	uint8_t desc_mac_addr[NET_ETH_ADDR_LEN];
	const char *desc_mac_str;

	ll_addr = net_if_get_link_addr(host_iface);
	zassert_not_null(ll_addr, "Failed to get link addr from host-side netif");
	zassert_equal(ll_addr->len, NET_ETH_ADDR_LEN, "Invalid host link addr length");

	desc_mac_str = DT_PROP(USBD_CDC_ECM_DT_NODE, remote_mac_address);
	zassert_equal(
		hex2bin(desc_mac_str, strlen(desc_mac_str), desc_mac_addr, sizeof(desc_mac_addr)),
		NET_ETH_ADDR_LEN, "Failed to convert MAC address from device");

	zassert_mem_equal(ll_addr->addr, desc_mac_addr, NET_ETH_ADDR_LEN,
			  "MAC address mismatch!\n"
			  "\thost actual:       %02X%02X%02X%02X%02X%02X\n"
			  "\texpected (remote): %s",
			  ll_addr->addr[0], ll_addr->addr[1], ll_addr->addr[2], ll_addr->addr[3],
			  ll_addr->addr[4], ll_addr->addr[5], desc_mac_str);
}

ZTEST(cdc_ecm, test_cdc_notification)
{
	/* Test NetworkConnection(): Disconnect */
	zassert_ok(net_if_down(device_iface), "Failed to bring down device-side netif");
	zassert_true(cdc_ecm_wait_netif_carrier(host_iface, false, K_MSEC(500)),
		     "Host-side netif should detect carrier down after device sends 'Disconnect'");

	/* Test NetworkConnection(): Connected */
	zassert_ok(net_if_up(device_iface), "Failed to bring up device-side netif");
	zassert_true(cdc_ecm_wait_netif_carrier(host_iface, true, K_MSEC(500)),
		     "Host-side netif should detect carrier up after device sends 'Connected'");
}

ZTEST(cdc_ecm, test_packet_filter)
{
	const uint8_t bmRequestType = (USB_REQTYPE_DIR_TO_DEVICE << 7) |
				      (USB_REQTYPE_TYPE_CLASS << 5) |
				      USB_REQTYPE_RECIPIENT_INTERFACE;
	const uint16_t base_filter = PACKET_TYPE_DIRECTED | PACKET_TYPE_BROADCAST;
	const uint16_t wValue = base_filter | PACKET_TYPE_MULTICAST | PACKET_TYPE_ALL_MULTICAST |
				PACKET_TYPE_PROMISCUOUS;
	struct net_in_addr maddr4 = {{{224, 0, 0, 1}}};

	/*
	 * Test SetEthernetPacketFilter() request directly;
	 * The device-side test function accepts SetEthernetPacketFilter but does not store
	 * the filter state, so this only exercises the control request path.
	 */
	zassert_ok(k_mutex_lock(&test_udev->mutex, K_MSEC(200)), "Failed to lock USB device");
	zassert_ok(usbh_req_setup(test_udev, bmRequestType, SET_ETHERNET_PACKET_FILTER, 0x0000, 0,
				  0, NULL),
		   "Failed to clear packet filter");
	zassert_ok(usbh_req_setup(test_udev, bmRequestType, SET_ETHERNET_PACKET_FILTER, wValue, 0,
				  0, NULL),
		   "Failed to set packet filter");
	zassert_ok(usbh_req_setup(test_udev, bmRequestType, SET_ETHERNET_PACKET_FILTER, base_filter,
				  0, 0, NULL),
		   "Failed to restore base packet filter");
	k_mutex_unlock(&test_udev->mutex);

	/* Test SetEthernetPacketFilter() via network interface API. */
	zassert_not_null(net_if_ipv4_maddr_add(host_iface, &maddr4),
			 "Failed to add IPv4 multicast address to host-side netif");
	zassert_true(net_if_ipv4_maddr_rm(host_iface, &maddr4),
		     "Failed to remove IPv4 multicast address from host-side netif");
	zassert_ok(net_if_set_promisc(host_iface), "Failed to set promiscuous mode");
	net_if_unset_promisc(host_iface);
}

ZTEST(cdc_ecm, test_data_transfer)
{
	/* Minimum Ethernet frame. */
	cdc_ecm_verify_frame_transfer(NET_ETH_MINIMAL_FRAME_SIZE);

	/* Common short Ethernet frame. */
	cdc_ecm_verify_frame_transfer(128);

	/* One high-speed bulk MPS boundary, requiring a ZLP. */
	cdc_ecm_verify_frame_transfer(512);

	/* Maximum Ethernet frame. */
	cdc_ecm_verify_frame_transfer(NET_ETH_MAX_FRAME_SIZE);
}

ZTEST_SUITE(cdc_ecm, NULL, cdc_ecm_test_setup, cdc_ecm_test_before, NULL, cdc_ecm_test_teardown);
