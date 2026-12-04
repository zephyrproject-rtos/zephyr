/*
 * SPDX-FileCopyrightText: 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Tail tag of the Microchip KSZ9477 switch family. The tag is the last field of the frame,
 * in front of the FCS.
 *
 * From the host to the switch it has two bytes, sent most significant byte first, with one
 * bit per port the frame leaves from. From the switch to the host it has one byte with the
 * number of the port the frame was received on, preceded by a four byte timestamp when
 * the switch has PTP enabled.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(dsa_tag_ksz, CONFIG_ETHERNET_LOG_LEVEL);

#include <zephyr/net/dsa_core.h>
#include <zephyr/net/dsa_tag.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "dsa_tag_ksz.h"

/* Host to switch: forward whatever the state of the port is */
#define KSZ9477_TAIL_TAG_OVERRIDE BIT(9)
#define KSZ9477_TAIL_TAG_XMIT_LEN sizeof(uint16_t)

/* Switch to host */
#define KSZ9477_TAIL_TAG_PORT_MASK GENMASK(2, 0)
#define KSZ9477_TAIL_TAG_PTP       BIT(7)
#define KSZ9477_TAIL_TAG_RECV_LEN  1U
#define KSZ9477_TAIL_TAG_PTP_LEN   4U

static int dsa_tag_ksz_append(struct net_pkt *pkt, const uint8_t *data, size_t len)
{
	struct net_buf *buf = net_buf_frag_last(pkt->buffer);
	size_t room = net_buf_tailroom(buf);
	int ret;

	if (room < len) {
		ret = net_pkt_alloc_buffer_raw(pkt, len - room, K_NO_WAIT);
		if (ret != 0) {
			return ret;
		}
	}

	while (len > 0 && buf != NULL) {
		size_t chunk = MIN(len, net_buf_tailroom(buf));

		(void)net_buf_add_mem(buf, data, chunk);
		data += chunk;
		len -= chunk;
		buf = buf->frags;
	}

	return (len == 0) ? 0 : -ENOMEM;
}

static struct net_pkt *dsa_tag_ksz9477_xmit(struct net_if *iface, struct net_pkt *pkt)
{
	const struct dsa_port_config *cfg = net_if_get_device(iface)->config;
	/* The padding of the shortest frame and the tag */
	uint8_t tail[NET_ETH_MINIMAL_FRAME_SIZE + KSZ9477_TAIL_TAG_XMIT_LEN] = {0};
	size_t len = net_pkt_get_len(pkt);
	size_t pad = 0;
	uint16_t tag = BIT(cfg->port_idx);

	if (pkt->buffer == NULL) {
		return NULL;
	}

	/* The protocols of a link run on a port whatever its state is */
	if (pkt->buffer->len >= sizeof(struct net_eth_hdr) &&
	    net_eth_is_addr_link_local(&NET_ETH_HDR(pkt)->dst)) {
		tag |= KSZ9477_TAIL_TAG_OVERRIDE;
	}

	/*
	 * The switch removes the tag, and the MAC pads a short frame behind it, so the frame
	 * has its minimum size before the tag is added.
	 */
	if (len < NET_ETH_MINIMAL_FRAME_SIZE) {
		pad = NET_ETH_MINIMAL_FRAME_SIZE - len;
	}

	sys_put_be16(tag, &tail[pad]);

	if (dsa_tag_ksz_append(pkt, tail, pad + KSZ9477_TAIL_TAG_XMIT_LEN) != 0) {
		return NULL;
	}

	net_pkt_cursor_init(pkt);

	return pkt;
}

static struct net_if *dsa_tag_ksz9477_recv(struct net_if *iface, struct net_pkt *pkt)
{
	const struct ethernet_context *eth_ctx = net_if_l2_data(iface);
	const struct dsa_switch_context *dsa_switch_ctx = eth_ctx->dsa_switch_ctx;
	const struct net_buf *last = NULL;
	size_t tag_len = KSZ9477_TAIL_TAG_RECV_LEN;
	struct net_if *iface_user;
	uint8_t port;
	uint8_t tag;

	/* A packet may end in buffers without data, the tag is in the last one that has some */
	for (const struct net_buf *buf = pkt->buffer; buf != NULL; buf = buf->frags) {
		if (buf->len > 0) {
			last = buf;
		}
	}

	if (last == NULL) {
		return NULL;
	}

	tag = last->data[last->len - 1U];
	if ((tag & KSZ9477_TAIL_TAG_PTP) != 0U) {
		tag_len += KSZ9477_TAIL_TAG_PTP_LEN;
	}

	if (net_pkt_get_len(pkt) < sizeof(struct net_eth_hdr) + tag_len) {
		LOG_DBG("Frame of %zu bytes is too short", net_pkt_get_len(pkt));
		return NULL;
	}

	port = tag & KSZ9477_TAIL_TAG_PORT_MASK;
	if (port >= ARRAY_SIZE(dsa_switch_ctx->iface_user)) {
		LOG_DBG("No port %u", port);
		return NULL;
	}

	iface_user = dsa_switch_ctx->iface_user[port];
	if (iface_user == NULL) {
		LOG_DBG("No user interface for port %u", port);
		return NULL;
	}

	(void)net_pkt_remove_tail(pkt, tag_len);

	/* The switch has forwarded the frame to the ports it forwards to for this one */
	net_pkt_set_hw_forwarded(pkt, true);

	return iface_user;
}

/* The conduit has to carry the longer of the two tags */
BUILD_ASSERT(CONFIG_DSA_TAG_SIZE >= KSZ9477_TAIL_TAG_XMIT_LEN,
	     "CONFIG_DSA_TAG_SIZE is too low for the KSZ9477 tail tag");

DSA_TAG_DEFINE(ksz9477, dsa_tag_ksz9477_recv, dsa_tag_ksz9477_xmit);
