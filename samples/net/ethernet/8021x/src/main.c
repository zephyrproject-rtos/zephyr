/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(eth_8021x_sample, LOG_LEVEL_INF);

#include <zephyr/kernel.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_8021x.h>
#include <zephyr/net/ethernet_mgmt.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/tls_credentials.h>

#include "credentials.h"

#define CA_TAG     1
#define DEVICE_TAG 2

static void event_handler(uint64_t mgmt_event, struct net_if *iface, void *info, size_t info_length,
			  void *user_data)
{
	ARG_UNUSED(info);
	ARG_UNUSED(info_length);
	ARG_UNUSED(user_data);

	switch (mgmt_event) {
	case NET_EVENT_ETHERNET_8021X_AUTHORIZED:
		LOG_INF("Port of interface %d authorized", net_if_get_by_iface(iface));
		break;
	case NET_EVENT_ETHERNET_8021X_FAILED:
		LOG_WRN("Authentication on interface %d failed", net_if_get_by_iface(iface));
		break;
	case NET_EVENT_IPV4_ADDR_ADD:
		LOG_INF("Interface %d got an IPv4 address", net_if_get_by_iface(iface));
		break;
	case NET_EVENT_IPV6_ADDR_ADD:
		LOG_INF("Interface %d got an IPv6 address", net_if_get_by_iface(iface));
		break;
	default:
		break;
	}
}

/* One handler for each layer the events come from */
NET_MGMT_REGISTER_EVENT_HANDLER(eth_8021x_events,
				NET_EVENT_ETHERNET_8021X_AUTHORIZED |
					NET_EVENT_ETHERNET_8021X_FAILED,
				event_handler, NULL);
NET_MGMT_REGISTER_EVENT_HANDLER(ipv4_events, NET_EVENT_IPV4_ADDR_ADD, event_handler, NULL);
NET_MGMT_REGISTER_EVENT_HANDLER(ipv6_events, NET_EVENT_IPV6_ADDR_ADD, event_handler, NULL);

static int credentials_add(void)
{
	int ret;

	ret = tls_credential_add(CA_TAG, TLS_CREDENTIAL_CA_CERTIFICATE, ca_cert, sizeof(ca_cert));
	if (ret < 0) {
		return ret;
	}

	ret = tls_credential_add(DEVICE_TAG, TLS_CREDENTIAL_PUBLIC_CERTIFICATE, device_cert,
				 sizeof(device_cert));
	if (ret < 0) {
		return ret;
	}

	return tls_credential_add(DEVICE_TAG, TLS_CREDENTIAL_PRIVATE_KEY, device_key,
				  sizeof(device_key));
}

int main(void)
{
	static const sec_tag_t sec_tags[] = {CA_TAG, DEVICE_TAG};
	static const struct net_eth_8021x_config config = {
		.eap.identity = "device.example.com",
		.eap.sec_tags = sec_tags,
		.eap.sec_tag_count = ARRAY_SIZE(sec_tags),
		.eap.server_name = "radius.example.com",
	};
	struct net_if *iface = net_if_get_first_by_type(&NET_L2_GET_NAME(ETHERNET));
	int ret;

	if (iface == NULL) {
		LOG_ERR("No Ethernet interface");
		return 0;
	}

	ret = credentials_add();
	if (ret < 0) {
		LOG_ERR("Cannot add the credentials (%d)", ret);
		return 0;
	}

	/* The interface stays dormant from here on until the port is authorized. The DHCPv4
	 * client only starts to send, and the IPv6 addresses are only configured, once the
	 * interface is operational.
	 */
	ret = net_eth_8021x_enable(iface, &config);
	if (ret < 0) {
		LOG_ERR("Cannot enable the IEEE 802.1X supplicant (%d)", ret);
		return 0;
	}

	net_dhcpv4_start(iface);

	return 0;
}
