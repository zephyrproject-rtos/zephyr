/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* TCP receive coalescing (GRO), internal API */

#ifndef ZEPHYR_SUBSYS_NET_IP_GRO_H_
#define ZEPHYR_SUBSYS_NET_IP_GRO_H_

#include <stdbool.h>
#include <stdint.h>
#include <zephyr/net/net_pkt.h>

#if defined(CONFIG_NET_GRO)

/* A held packet, and the segments merged into it so far */
struct net_gro_flow {
	/* Held packet, NULL if the entry is free */
	struct net_pkt *head;
	/* Last buffer of the head */
	struct net_buf *tail;
	/* Order in which the flows were opened, the oldest is evicted */
	uint32_t stamp;
	/* Sequence number the next segment must have */
	uint32_t next_seq;
	/* IPv4 total length or IPv6 header and payload length so far */
	uint32_t ip_len;
	/* Payload length of the first segment, no later one may be longer */
	uint16_t seg_len;
	/* IP and TCP header length of every segment of the flow */
	uint8_t hdr_len;
	/* Number of segments in the head */
	uint8_t segs;
};

/* Receive coalescing state of one RX traffic class thread. Only that thread
 * uses it, so it needs no lock.
 */
struct net_gro {
	struct net_gro_flow flows[CONFIG_NET_GRO_MAX_FLOWS];
	uint32_t stamp;
	/* Number of flows that hold a packet */
	uint8_t held;
};

/* Packets an RX thread takes from its queue before it passes on what is held
 * even though the queue is not empty, so that a busy queue does not hold a
 * segment back for long. Every flow can grow to the segment limit meanwhile.
 */
#define NET_GRO_BUDGET (CONFIG_NET_GRO_MAX_FLOWS * CONFIG_NET_GRO_MAX_SEGS)

/**
 * @brief Tell whether coalescing holds no packet.
 *
 * @param gro Coalescing state of the calling RX thread
 *
 * @return true if no packet is held.
 */
static inline bool net_gro_idle(const struct net_gro *gro)
{
	return gro->held == 0U;
}

/**
 * @brief Offer a received packet that the L2 has processed to coalescing.
 *
 * Packets of a flow that is held and that the packet cannot join are passed
 * to the IP layer before this returns, so that a flow keeps its order.
 *
 * @param gro Coalescing state of the calling RX thread
 * @param pkt Network packet, positioned at its IP header
 *
 * @return true if the packet was taken, false if the caller passes it to the
 *         IP layer itself.
 */
bool net_gro_receive(struct net_gro *gro, struct net_pkt *pkt);

/**
 * @brief Pass every held packet to the IP layer.
 *
 * @param gro Coalescing state of the calling RX thread
 */
void net_gro_flush(struct net_gro *gro);

#else /* CONFIG_NET_GRO */

struct net_gro;

#define NET_GRO_BUDGET 1

static inline bool net_gro_receive(struct net_gro *gro, struct net_pkt *pkt)
{
	ARG_UNUSED(gro);
	ARG_UNUSED(pkt);

	return false;
}

static inline void net_gro_flush(struct net_gro *gro)
{
	ARG_UNUSED(gro);
}

static inline bool net_gro_idle(const struct net_gro *gro)
{
	ARG_UNUSED(gro);

	return true;
}

#endif /* CONFIG_NET_GRO */

#endif /* ZEPHYR_SUBSYS_NET_IP_GRO_H_ */
