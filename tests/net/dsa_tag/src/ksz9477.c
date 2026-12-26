/*
 * SPDX-FileCopyrightText: 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/* The tail tag of the Microchip KSZ9477 switch family */

#include <zephyr/device.h>
#include <zephyr/net/dsa_core.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "dsa_tag_test.h"

#define TAG_XMIT_LEN 2U
#define TAG_RECV_LEN 1U
#define TAG_PTP_LEN  4U
#define TAG_OVERRIDE BIT(9)
#define TAG_PTP      BIT(7)

static const uint8_t unicast[] = {0x02, 0x00, 0x5e, 0x00, 0x53, 0x04};

static void check_xmit(uint8_t port, size_t len, const uint8_t *dst, uint16_t tag)
{
	static uint8_t frame[NET_ETH_MAX_FRAME_SIZE];
	const struct device *dev = port_dev(port);
	size_t padded = MAX(len, NET_ETH_MINIMAL_FRAME_SIZE);
	struct net_pkt *pkt;

	zassert_not_null(dev);
	fill_frame(frame, len, dst);

	pkt = net_pkt_alloc_with_buffer(net_if_lookup_by_dev(dev), len, NET_AF_UNSPEC, 0,
					K_NO_WAIT);
	zassert_not_null(pkt);
	zassert_ok(net_pkt_write(pkt, frame, len));

	conduit_sent.frame_len = 0;
	zassert_ok(dsa_xmit(dev, pkt), "frame of %zu bytes not sent", len);

	zassert_equal(conduit_sent.frame_len, padded + TAG_XMIT_LEN, "wrong length for %zu bytes",
		      len);
	zassert_mem_equal(conduit_sent.frame, frame, len);
	for (size_t i = len; i < padded; i++) {
		zassert_equal(conduit_sent.frame[i], 0, "padding byte %zu is not zero", i);
	}
	zassert_equal(sys_get_be16(&conduit_sent.frame[padded]), tag, "wrong tag for %zu bytes",
		      len);

	/* The packet of the sender is left as it was */
	zassert_equal(net_pkt_get_len(pkt), len);

	net_pkt_unref(pkt);
}

static void check_recv(uint8_t port, size_t len, size_t spare)
{
	struct net_if *iface_user = dsa_user_get_iface(conduit_iface(), port);
	struct net_pkt *pkt = recv_pkt(len, &port, TAG_RECV_LEN, spare);

	zassert_not_null(iface_user, "no interface for port %u", port);
	zassert_equal(dsa_recv(conduit_iface(), pkt), iface_user, "wrong interface for port %u",
		      port);
	zassert_equal(net_pkt_get_len(pkt), len, "tag not removed from %zu bytes", len);
	/* The switch forwards every frame that the bridge of its ports would */
	zassert_equal(net_pkt_is_hw_forwarded(pkt),
		      IS_ENABLED(CONFIG_NET_ETHERNET_BRIDGE_HW_OFFLOAD));

	net_pkt_unref(pkt);
}

static void check_recv_dropped(size_t len, uint8_t tag)
{
	struct net_pkt *pkt = recv_pkt(len, &tag, TAG_RECV_LEN, 0);

	zassert_is_null(dsa_recv(conduit_iface(), pkt), "frame with tag 0x%02x accepted", tag);

	net_pkt_unref(pkt);
}

ZTEST(net_dsa_tag_ksz9477, test_xmit_tag)
{
	check_xmit(PORT_USER_FIRST, 100, unicast, BIT(PORT_USER_FIRST));
	check_xmit(PORT_USER_LAST, 100, unicast, BIT(PORT_USER_LAST));
}

ZTEST(net_dsa_tag_ksz9477, test_xmit_padding)
{
	check_xmit(PORT_USER_FIRST, sizeof(struct net_eth_hdr), unicast, BIT(PORT_USER_FIRST));
	check_xmit(PORT_USER_FIRST, 42, unicast, BIT(PORT_USER_FIRST));
	check_xmit(PORT_USER_FIRST, NET_ETH_MINIMAL_FRAME_SIZE - 1, unicast,
		   BIT(PORT_USER_FIRST));
	check_xmit(PORT_USER_FIRST, NET_ETH_MINIMAL_FRAME_SIZE, unicast, BIT(PORT_USER_FIRST));
	check_xmit(PORT_USER_FIRST, NET_ETH_MINIMAL_FRAME_SIZE + 1, unicast,
		   BIT(PORT_USER_FIRST));
}

/* Frames that fill their last buffer, or leave room for a part of the tag only */
ZTEST(net_dsa_tag_ksz9477, test_xmit_buffer_boundary)
{
	check_xmit(PORT_USER_FIRST, BUF_SIZE, unicast, BIT(PORT_USER_FIRST));
	check_xmit(PORT_USER_FIRST, 2 * BUF_SIZE - 1, unicast, BIT(PORT_USER_FIRST));
	check_xmit(PORT_USER_FIRST, 2 * BUF_SIZE, unicast, BIT(PORT_USER_FIRST));
}

ZTEST(net_dsa_tag_ksz9477, test_xmit_max_frame)
{
	check_xmit(PORT_USER_LAST, NET_ETH_MAX_FRAME_SIZE - TAG_XMIT_LEN, unicast,
		   BIT(PORT_USER_LAST));
}

ZTEST(net_dsa_tag_ksz9477, test_xmit_link_local)
{
	static const uint8_t stp[] = {0x01, 0x80, 0xc2, 0x00, 0x00, 0x00};
	static const uint8_t lldp[] = {0x01, 0x80, 0xc2, 0x00, 0x00, 0x0e};
	static const uint8_t group[] = {0x01, 0x80, 0xc2, 0x00, 0x00, 0x10};

	check_xmit(PORT_USER_FIRST, 64, stp, BIT(PORT_USER_FIRST) | TAG_OVERRIDE);
	check_xmit(PORT_USER_LAST, 64, lldp, BIT(PORT_USER_LAST) | TAG_OVERRIDE);
	check_xmit(PORT_USER_FIRST, 64, group, BIT(PORT_USER_FIRST));
}

ZTEST(net_dsa_tag_ksz9477, test_recv_port)
{
	check_recv(PORT_USER_FIRST, NET_ETH_MINIMAL_FRAME_SIZE, 0);
	check_recv(PORT_USER_LAST, NET_ETH_MINIMAL_FRAME_SIZE, 0);
	check_recv(PORT_USER_LAST, NET_ETH_MAX_FRAME_SIZE - TAG_XMIT_LEN, 0);
}

/* The tag is the only byte of the last buffer */
ZTEST(net_dsa_tag_ksz9477, test_recv_tag_alone)
{
	check_recv(PORT_USER_FIRST, BUF_SIZE, 0);
	check_recv(PORT_USER_LAST, 2 * BUF_SIZE, 0);
}

/* The packet of the conduit has buffers behind the frame that hold nothing */
ZTEST(net_dsa_tag_ksz9477, test_recv_empty_buffers)
{
	check_recv(PORT_USER_FIRST, NET_ETH_MINIMAL_FRAME_SIZE, 2 * BUF_SIZE);
	check_recv(PORT_USER_LAST, BUF_SIZE - TAG_RECV_LEN, 2 * BUF_SIZE);
	check_recv(PORT_USER_LAST, BUF_SIZE, 2 * BUF_SIZE);
}

ZTEST(net_dsa_tag_ksz9477, test_recv_ptp_timestamp)
{
	const uint8_t tail[] = {0x11, 0x22, 0x33, 0x44, TAG_PTP | PORT_USER_LAST};
	struct net_pkt *pkt = recv_pkt(NET_ETH_MINIMAL_FRAME_SIZE, tail, sizeof(tail), 0);

	zassert_equal(dsa_recv(conduit_iface(), pkt),
		      dsa_user_get_iface(conduit_iface(), PORT_USER_LAST));
	zassert_equal(net_pkt_get_len(pkt), NET_ETH_MINIMAL_FRAME_SIZE);

	net_pkt_unref(pkt);
}

ZTEST(net_dsa_tag_ksz9477, test_recv_dropped)
{
	struct net_pkt *pkt;
	uint8_t tag = 1;

	/* A port without a node, the CPU port and a port the switch context has no room for */
	check_recv_dropped(NET_ETH_MINIMAL_FRAME_SIZE, 1);
	check_recv_dropped(NET_ETH_MINIMAL_FRAME_SIZE, PORT_CPU);
	check_recv_dropped(NET_ETH_MINIMAL_FRAME_SIZE, 7);

	/* Too short to hold a header and the tag, with and without a timestamp */
	check_recv_dropped(sizeof(struct net_eth_hdr) - TAG_RECV_LEN, PORT_USER_FIRST);
	check_recv_dropped(sizeof(struct net_eth_hdr) + TAG_PTP_LEN - 1U,
			   TAG_PTP | PORT_USER_FIRST);

	/* The network stack does not take such a frame */
	pkt = recv_pkt(NET_ETH_MINIMAL_FRAME_SIZE, &tag, TAG_RECV_LEN, 0);
	zassert_equal(net_recv_data(conduit_iface(), pkt), -EINVAL);
	net_pkt_unref(pkt);
}

ZTEST_SUITE(net_dsa_tag_ksz9477, NULL, NULL, NULL, NULL, NULL);
