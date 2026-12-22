/*
 * Copyright (c) 2018 Intel Corporation
 * Copyright (c) 2022 Jamie McCrae
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_ipv4, CONFIG_NET_IPV4_LOG_LEVEL);

#include <errno.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_stats.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/random/random.h>
#include "net_private.h"
#include "connection.h"
#include "icmpv4.h"
#include "udp_internal.h"
#include "tcp_internal.h"
#include "ipv4.h"
#include "route.h"
#include "net_stats.h"
#include "pmtu.h"

/* Timeout for various buffer allocations in this file. */
#define NET_BUF_TIMEOUT K_MSEC(100)

/* Copied flag in the IPv4 option type */
#define IPV4_OPT_COPIED BIT(7)

static void ipv4_reassembly_timeout(struct k_work *work);

/* Length of the IPv4 header of a packet, options included */
static uint16_t ipv4_frag_hdr_len(struct net_pkt *pkt)
{
	return net_pkt_ip_hdr_len(pkt) + net_pkt_ipv4_opts_len(pkt);
}

/* Length of the IPv4 payload of a packet, negative if the packet is shorter
 * than its header.
 */
static int ipv4_frag_payload_len(struct net_pkt *pkt)
{
	return (int)net_pkt_get_len(pkt) - (int)ipv4_frag_hdr_len(pkt);
}

static struct net_ipv4_reassembly ipv4_reassembly[CONFIG_NET_IPV4_FRAGMENT_MAX_COUNT];

/* Serializes the reassembly array between the RX path and the timeout handler,
 * which run on different threads.
 */
static K_MUTEX_DEFINE(ipv4_reass_lock);

static struct net_ipv4_reassembly *ipv4_reassembly_get(uint16_t id, const uint8_t *src,
						       const uint8_t *dst, uint8_t protocol)
{
	int i, avail = -1;

	for (i = 0; i < CONFIG_NET_IPV4_FRAGMENT_MAX_COUNT; i++) {
		if (k_work_delayable_remaining_get(&ipv4_reassembly[i].timer) &&
		    ipv4_reassembly[i].id == id &&
		    net_ipv4_addr_cmp_raw(src, ipv4_reassembly[i].src.s4_addr) &&
		    net_ipv4_addr_cmp_raw(dst, ipv4_reassembly[i].dst.s4_addr) &&
		    ipv4_reassembly[i].protocol == protocol) {
			return &ipv4_reassembly[i];
		}

		if (k_work_delayable_remaining_get(&ipv4_reassembly[i].timer)) {
			continue;
		}

		if (avail < 0) {
			avail = i;
		}
	}

	if (avail < 0) {
		return NULL;
	}

	net_work_reschedule(&ipv4_reassembly[avail].timer,
			    K_SECONDS(CONFIG_NET_IPV4_FRAGMENT_TIMEOUT));

	net_ipv4_addr_copy_raw(ipv4_reassembly[avail].src.s4_addr, src);
	net_ipv4_addr_copy_raw(ipv4_reassembly[avail].dst.s4_addr, dst);

	ipv4_reassembly[avail].protocol = protocol;
	ipv4_reassembly[avail].id = id;

	return &ipv4_reassembly[avail];
}

static bool ipv4_reassembly_cancel(uint32_t id, struct net_in_addr *src, struct net_in_addr *dst)
{
	int i, j;

	LOG_DBG("Cancel 0x%x", id);

	for (i = 0; i < CONFIG_NET_IPV4_FRAGMENT_MAX_COUNT; i++) {
		int32_t remaining;

		if (ipv4_reassembly[i].id != id ||
		    !net_ipv4_addr_cmp(src, &ipv4_reassembly[i].src) ||
		    !net_ipv4_addr_cmp(dst, &ipv4_reassembly[i].dst)) {
			continue;
		}

		remaining = k_ticks_to_ms_ceil32(
			k_work_delayable_remaining_get(&ipv4_reassembly[i].timer));
		k_work_cancel_delayable(&ipv4_reassembly[i].timer);

		LOG_DBG("IPv4 reassembly id 0x%x remaining %d ms", ipv4_reassembly[i].id,
			remaining);

		ipv4_reassembly[i].id = 0U;

		for (j = 0; j < CONFIG_NET_IPV4_FRAGMENT_MAX_PKT; j++) {
			if (!ipv4_reassembly[i].pkt[j]) {
				continue;
			}

			LOG_DBG("[%d] IPv4 reassembly pkt %p %zd bytes data", j,
				ipv4_reassembly[i].pkt[j],
				net_pkt_get_len(ipv4_reassembly[i].pkt[j]));

			net_pkt_unref(ipv4_reassembly[i].pkt[j]);
			ipv4_reassembly[i].pkt[j] = NULL;
		}

		return true;
	}

	return false;
}

static void ipv4_reassembly_info(char *str, struct net_ipv4_reassembly *reass)
{
	LOG_DBG("%s id 0x%x src %s dst %s remain %d ms", str, reass->id,
		net_sprint_ipv4_addr(&reass->src),
		net_sprint_ipv4_addr(&reass->dst),
		k_ticks_to_ms_ceil32(
			k_work_delayable_remaining_get(&reass->timer)));
}

static void ipv4_reassembly_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct net_ipv4_reassembly *reass =
		CONTAINER_OF(dwork, struct net_ipv4_reassembly, timer);
	struct net_pkt *first = NULL;

	k_mutex_lock(&ipv4_reass_lock, K_FOREVER);

	/* A pending timer means the slot holds a new datagram, stored while
	 * this handler was waiting for the lock.
	 */
	if (k_work_delayable_remaining_get(dwork) != 0) {
		k_mutex_unlock(&ipv4_reass_lock);
		return;
	}

	ipv4_reassembly_info("Reassembly cancelled", reass);

	/* Detach the first fragment so the ICMP error can be sent without
	 * holding the lock; sending may block on buffers and the TX path.
	 */
	if (reass->pkt[0] && net_pkt_ipv4_fragment_offset(reass->pkt[0]) == 0) {
		first = reass->pkt[0];
		reass->pkt[0] = NULL;
	}

	ipv4_reassembly_cancel(reass->id, &reass->src, &reass->dst);

	k_mutex_unlock(&ipv4_reass_lock);

	/* Send a ICMPv4 Time Exceeded only if we received the first fragment */
	if (first != NULL) {
		net_icmpv4_send_error(first, NET_ICMPV4_TIME_EXCEEDED,
				      NET_ICMPV4_TIME_EXCEEDED_FRAGMENT_REASSEMBLY_TIME);
		net_pkt_unref(first);
	}
}

#if defined(CONFIG_NET_PKT_RX_PAYLOAD_SUM)
/* The payload sum of the datagram is the sum of the payload sums of its
 * fragments: they do not overlap (ipv4_fragments_are_ready() checked it),
 * and each one starts at a multiple of 8 bytes, so no sum needs a byte swap.
 * The first fragment keeps the total only if every fragment has a sum, else
 * it would hold the sum of its own payload only.
 */
static void ipv4_reassembly_payload_sum(struct net_ipv4_reassembly *reass)
{
	uint32_t total = 0U;
	uint16_t sum;
	int i;

	for (i = 0; i < CONFIG_NET_IPV4_FRAGMENT_MAX_PKT && reass->pkt[i] != NULL; i++) {
		if (!net_pkt_rx_payload_sum(reass->pkt[i], &sum)) {
			net_pkt_clear_rx_payload_sum(reass->pkt[0]);
			return;
		}

		total += sum;
	}

	total = (total & 0xffffU) + (total >> 16);
	total = (total & 0xffffU) + (total >> 16);

	net_pkt_set_rx_payload_sum(reass->pkt[0], (uint16_t)total);
}
#else
static inline void ipv4_reassembly_payload_sum(struct net_ipv4_reassembly *reass)
{
	ARG_UNUSED(reass);
}
#endif /* CONFIG_NET_PKT_RX_PAYLOAD_SUM */

static struct net_pkt *ipv4_reassemble_packet(struct net_ipv4_reassembly *reass)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	struct net_ipv4_hdr *ipv4_hdr;
	struct net_pkt *pkt;
	struct net_buf *last;
	size_t hdr_len;
	int i;
	int ret;
	uint16_t chksum = 0;

	k_work_cancel_delayable(&reass->timer);

	NET_ASSERT(reass->pkt[0]);

	/* Before the merge, which frees all fragments but the first */
	ipv4_reassembly_payload_sum(reass);

	last = net_buf_frag_last(reass->pkt[0]->buffer);

	/* We start from 2nd packet which is then appended to the first one */
	for (i = 1; i < CONFIG_NET_IPV4_FRAGMENT_MAX_PKT; i++) {
		pkt = reass->pkt[i];
		if (!pkt) {
			break;
		}

		net_pkt_cursor_init(pkt);

		/* Get rid of IPv4 header which is at the beginning of the fragment. */
		ipv4_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
		if (!ipv4_hdr) {
			LOG_ERR("Failed to get IPv4 header");
			ipv4_reassembly_cancel(reass->id, &reass->src, &reass->dst);
			return NULL;
		}

		hdr_len = ipv4_frag_hdr_len(pkt);

		LOG_DBG("Removing %zu bytes from start of pkt %p", hdr_len, pkt->buffer);

		if (net_pkt_pull(pkt, hdr_len)) {
			LOG_ERR("Failed to pull headers");
			ipv4_reassembly_cancel(reass->id, &reass->src, &reass->dst);
			return NULL;
		}

		/* Attach the data to the previous packet */
		last->frags = pkt->buffer;
		last = net_buf_frag_last(pkt->buffer);

		pkt->buffer = NULL;
		reass->pkt[i] = NULL;

		net_pkt_unref(pkt);
	}

	pkt = reass->pkt[0];
	reass->pkt[0] = NULL;

	/* Update the header details for the packet */
	net_pkt_cursor_init(pkt);

	ipv4_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (!ipv4_hdr) {
		goto error;
	}

	if (net_pkt_get_len(pkt) > UINT16_MAX) {
		goto error;
	}

	/* Fix the total length, offset and checksum of the IPv4 packet */
	ipv4_hdr->len = net_htons(net_pkt_get_len(pkt));
	ipv4_hdr->offset[0] = 0;
	ipv4_hdr->offset[1] = 0;
	ipv4_hdr->chksum = 0;

	ret = net_calc_chksum_ipv4(pkt, &chksum);
	if (ret < 0) {
		goto error;
	}

	ipv4_hdr->chksum = chksum;

	ret = net_pkt_set_data(pkt, &ipv4_access);
	if (ret < 0) {
		goto error;
	}

	net_pkt_set_ip_reassembled(pkt, true);

	LOG_DBG("New pkt %p IPv4 len is %zd bytes", pkt, net_pkt_get_len(pkt));

	/* The packet carries no link layer header, so it MUST NOT be passed to
	 * L2; mark it as l2_processed. The caller hands it back to the IP stack
	 * once the reassembly lock is released.
	 */
	net_pkt_set_l2_processed(pkt, true);

	return pkt;

error:
	net_pkt_unref(pkt);

	return NULL;
}

void net_ipv4_frag_foreach(net_ipv4_frag_cb_t cb, void *user_data)
{
	int i;

	k_mutex_lock(&ipv4_reass_lock, K_FOREVER);

	for (i = 0; i < CONFIG_NET_IPV4_FRAGMENT_MAX_COUNT; i++) {
		if (!k_work_delayable_remaining_get(&ipv4_reassembly[i].timer)) {
			continue;
		}

		cb(&ipv4_reassembly[i], user_data);
	}

	k_mutex_unlock(&ipv4_reass_lock);
}

/* Verify that we have all the fragments received and in correct order.
 * Return:
 * - a negative value if the fragments are erroneous and must be dropped
 * - zero if we are expecting more fragments
 * - a positive value if we can proceed with the reassembly
 */
static int ipv4_fragments_are_ready(struct net_ipv4_reassembly *reass)
{
	unsigned int expected_offset = 0;
	bool more = true;
	int i;

	/* Fragments can arrive in any order, for example in reverse order:
	 *   1 -> Fragment3(M=0, offset=x2)
	 *   2 -> Fragment2(M=1, offset=x1)
	 *   3 -> Fragment1(M=1, offset=0)
	 * We have to test several requirements before proceeding with the reassembly:
	 * - We received the first fragment (Fragment Offset is 0)
	 * - All intermediate fragments are contiguous
	 * - The More bit of the last fragment is 0
	 */
	for (i = 0; i < CONFIG_NET_IPV4_FRAGMENT_MAX_PKT; i++) {
		struct net_pkt *pkt = reass->pkt[i];
		unsigned int offset;
		int payload_len;

		if (!pkt) {
			break;
		}

		offset = net_pkt_ipv4_fragment_offset(pkt);

		if (offset < expected_offset) {
			/* Overlapping or duplicated, drop it */
			return -EBADMSG;
		} else if (offset != expected_offset) {
			/* Not contiguous, let's wait for fragments */
			return 0;
		}

		payload_len = ipv4_frag_payload_len(pkt);

		if (payload_len < 0) {
			return -EBADMSG;
		}

		expected_offset += payload_len;
		more = net_pkt_ipv4_fragment_more(pkt);
	}

	if (more) {
		return 0;
	}

	if ((size_t)ipv4_frag_hdr_len(reass->pkt[0]) + expected_offset > UINT16_MAX) {
		return -EBADMSG;
	}

	return 1;
}

static int ipv4_shift_packets(struct net_ipv4_reassembly *reass, int pos)
{
	int i;

	for (i = pos + 1; i < CONFIG_NET_IPV4_FRAGMENT_MAX_PKT; i++) {
		if (!reass->pkt[i]) {
			LOG_DBG("Moving [%d] %p (offset 0x%x) to [%d]", pos, reass->pkt[pos],
				net_pkt_ipv4_fragment_offset(reass->pkt[pos]), pos + 1);

			/* pkt[i] is free, so shift everything between [pos] and [i - 1] by one
			 * element
			 */
			memmove(&reass->pkt[pos + 1], &reass->pkt[pos],
				sizeof(void *) * (i - pos));

			/* pkt[pos] is now free */
			reass->pkt[pos] = NULL;

			return 0;
		}
	}

	/* We do not have free space left in the array */
	return -ENOMEM;
}

enum net_verdict net_ipv4_handle_fragment_hdr(struct net_pkt *pkt, struct net_ipv4_hdr *hdr)
{
	struct net_ipv4_reassembly *reass = NULL;
	struct net_pkt *reass_pkt = NULL;
	size_t pkt_len;
	size_t hdr_len;
	size_t payload_len;
	uint16_t flag;
	bool found;
	uint8_t more;
	uint16_t id;
	int ret;
	int i;

	flag = net_ntohs(*((uint16_t *)&hdr->offset));
	id = net_ntohs(*((uint16_t *)&hdr->id));

	more = (flag & NET_IPV4_MORE_FRAG_MASK) ? true : false;
	net_pkt_set_ipv4_fragment_flags(pkt, flag);

	pkt_len = net_pkt_get_len(pkt);
	hdr_len = ipv4_frag_hdr_len(pkt);
	if (pkt_len < hdr_len) {
		return NET_DROP;
	}

	payload_len = pkt_len - hdr_len;

	if (more && (payload_len % 8U) != 0U) {
		/* Fragment length is not multiple of 8, discard the packet and send bad IP
		 * header error.
		 */
		net_icmpv4_send_error(pkt, NET_ICMPV4_BAD_IP_HEADER,
				      NET_ICMPV4_BAD_IP_HEADER_LENGTH);
		return NET_DROP;
	}

	/* RFC 791: reassembled IPv4 datagram cannot exceed 65535 bytes.
	 * RFC 1122 section 3.2.2: do not send ICMPv4 errors for non-first fragments.
	 */
	if (sizeof(struct net_ipv4_hdr) + net_pkt_ipv4_fragment_offset(pkt) +
	    payload_len > UINT16_MAX) {
		return NET_DROP;
	}

	k_mutex_lock(&ipv4_reass_lock, K_FOREVER);

	reass = ipv4_reassembly_get(id, hdr->src, hdr->dst, hdr->proto);
	if (!reass) {
		LOG_DBG("Cannot get reassembly slot, dropping pkt %p", pkt);
		goto drop;
	}

	/* The fragments might come in wrong order so place them in the reassembly chain in the
	 * correct order.
	 */
	for (i = 0, found = false; i < CONFIG_NET_IPV4_FRAGMENT_MAX_PKT; i++) {
		if (reass->pkt[i]) {
			if (net_pkt_ipv4_fragment_offset(reass->pkt[i]) <
			    net_pkt_ipv4_fragment_offset(pkt)) {
				continue;
			}

			/* Make room for this fragment. If there is no room then it will discard
			 * the whole reassembly.
			 */
			if (ipv4_shift_packets(reass, i)) {
				break;
			}
		}

		LOG_DBG("Storing pkt %p to slot %d offset %d", pkt, i,
			net_pkt_ipv4_fragment_offset(pkt));
		reass->pkt[i] = pkt;
		found = true;

		break;
	}

	if (!found) {
		/* We could not add this fragment into our saved fragment list. The whole packet
		 * must be discarded at this point.
		 */
		LOG_ERR("No slots available for 0x%x", reass->id);
		net_pkt_unref(pkt);
		goto drop;
	}

	ret = ipv4_fragments_are_ready(reass);
	if (ret < 0) {
		LOG_ERR("Reassembled IPv4 verify failed, dropping id %u", reass->id);

		/* Let the caller release the already inserted pkt */
		if (i < CONFIG_NET_IPV4_FRAGMENT_MAX_PKT) {
			reass->pkt[i] = NULL;
		}

		net_pkt_unref(pkt);
		goto drop;
	} else if (ret == 0) {
		ipv4_reassembly_info("Reassembly nth pkt", reass);

		LOG_DBG("More fragments to be received");
		goto accept;
	}

	ipv4_reassembly_info("Reassembly last pkt", reass);

	/* The last fragment received, reassemble the packet */
	reass_pkt = ipv4_reassemble_packet(reass);

accept:
	k_mutex_unlock(&ipv4_reass_lock);

	if (reass_pkt != NULL) {
		/* Feed the packet back into the IP stack through the RX queue,
		 * as processing it here might run out of stack.
		 */
		if (net_recv_data(net_pkt_iface(reass_pkt), reass_pkt) < 0) {
			net_pkt_unref(reass_pkt);
		}
	}

	return NET_OK;

drop:
	if (reass) {
		if (ipv4_reassembly_cancel(reass->id, &reass->src, &reass->dst)) {
			k_mutex_unlock(&ipv4_reass_lock);
			return NET_OK;
		}
	}

	k_mutex_unlock(&ipv4_reass_lock);
	return NET_DROP;
}

/* RFC 791 ch. 3.1, an option whose copied flag is set goes into every
 * fragment, the others only into the first one. Collect the options that
 * are copied and pad them with End of Option List to a multiple of 4.
 */
static int ipv4_fragment_copied_opts(const uint8_t *opts, uint8_t opts_len,
				     uint8_t *copied)
{
	uint8_t copied_len = 0U;
	uint8_t i = 0U;

	while (i < opts_len && opts[i] != NET_IPV4_OPTS_EO) {
		uint8_t len;

		if (opts[i] == NET_IPV4_OPTS_NOP) {
			i++;
			continue;
		}

		if (opts_len - i < 2U) {
			return -EINVAL;
		}

		len = opts[i + 1U];
		if (len < 2U || len > opts_len - i) {
			return -EINVAL;
		}

		if ((opts[i] & IPV4_OPT_COPIED) != 0U) {
			memcpy(&copied[copied_len], &opts[i], len);
			copied_len += len;
		}

		i += len;
	}

	while ((copied_len % 4U) != 0U) {
		copied[copied_len] = NET_IPV4_OPTS_EO;
		copied_len++;
	}

	return copied_len;
}

static int send_ipv4_fragment(struct net_pkt *pkt, uint16_t rand_id, uint16_t fit_len,
			      uint16_t frag_offset, bool final, const uint8_t *opts,
			      uint8_t opts_len)
{
	int ret = -ENOBUFS;
	struct net_pkt *frag_pkt;
	struct net_pkt_cursor cur;
	struct net_pkt_cursor cur_pkt;
	uint16_t hdr_len = NET_IPV4H_LEN + opts_len;
	uint16_t offset_pkt;
	uint16_t chksum = 0;

	frag_pkt = net_pkt_alloc_with_buffer(net_pkt_iface(pkt), fit_len + hdr_len,
					     NET_AF_INET, 0, NET_BUF_TIMEOUT);
	if (!frag_pkt) {
		return -ENOMEM;
	}

	net_pkt_cursor_init(frag_pkt);
	net_pkt_cursor_backup(pkt, &cur_pkt);
	net_pkt_cursor_backup(frag_pkt, &cur);

	net_pkt_set_ll_proto_type(frag_pkt, net_pkt_ll_proto_type(pkt));

	/* Copy the fixed part of the original IPv4 header and add the options
	 * that this fragment carries.
	 */
	if (net_pkt_copy(frag_pkt, pkt, NET_IPV4H_LEN) ||
	    (opts_len > 0U && net_pkt_write(frag_pkt, opts, opts_len))) {
		goto fail;
	}

	net_pkt_cursor_restore(pkt, &cur_pkt);

	/* Copy the payload part of this fragment from the original packet */
	if (net_pkt_skip(pkt, frag_offset + ipv4_frag_hdr_len(pkt)) ||
	    net_pkt_copy(frag_pkt, pkt, fit_len)) {
		goto fail;
	}

	net_pkt_cursor_restore(frag_pkt, &cur);
	net_pkt_cursor_restore(pkt, &cur_pkt);

	net_pkt_set_ip_hdr_len(frag_pkt, NET_IPV4H_LEN);
	net_pkt_set_ipv4_opts_len(frag_pkt, opts_len);

	net_pkt_set_overwrite(frag_pkt, true);
	net_pkt_cursor_init(frag_pkt);

	/* Update the header of the packet */
	NET_PKT_DATA_ACCESS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	struct net_ipv4_hdr *ipv4_hdr;

	ipv4_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(frag_pkt, &ipv4_access);
	if (!ipv4_hdr) {
		goto fail;
	}

	memcpy(ipv4_hdr->id, &rand_id, sizeof(rand_id));
	offset_pkt = frag_offset / 8;

	if (!final) {
		offset_pkt |= NET_IPV4_MORE_FRAG_MASK;
	}

	sys_put_be16(offset_pkt, ipv4_hdr->offset);
	ipv4_hdr->vhl = 0x40 | (hdr_len / 4U);
	ipv4_hdr->len = net_htons(fit_len + hdr_len);

	ipv4_hdr->chksum = 0;

	ret = net_calc_chksum_ipv4(frag_pkt, &chksum);
	if (ret < 0) {
		goto fail;
	}

	ipv4_hdr->chksum = chksum;

	net_pkt_set_chksum_done(frag_pkt, true);

	ret = net_pkt_set_data(frag_pkt, &ipv4_access);
	if (ret < 0) {
		goto fail;
	}

	net_pkt_set_overwrite(frag_pkt, false);
	net_pkt_cursor_restore(frag_pkt, &cur);

	if (final) {
		net_pkt_set_context(frag_pkt, net_pkt_context(pkt));
	}

	/* If everything has been ok so far, we can send the packet. */
	ret = net_send_data(frag_pkt);
	if (ret < 0) {
		goto fail;
	}

	/* Let this packet to be sent and hopefully it will release the memory that can be
	 * utilized for next IPv4 fragment.
	 */
	k_yield();

	return 0;

fail:
	LOG_ERR("Cannot send fragment (%d)", ret);
	net_pkt_unref(frag_pkt);

	return ret;
}

int net_ipv4_send_fragmented_pkt(struct net_if *iface, struct net_pkt *pkt,
				 uint16_t pkt_len, uint16_t mtu)
{
	uint8_t opts[NET_IPV4_HDR_OPTNS_MAX_LEN];
	uint8_t copied_opts[NET_IPV4_HDR_OPTNS_MAX_LEN];
	uint8_t opts_len = net_pkt_ipv4_opts_len(pkt);
	uint16_t hdr_len = ipv4_frag_hdr_len(pkt);
	uint16_t frag_offset = 0;
	uint16_t flag;
	int copied_len;
	int fit_len;
	int ret;
	struct net_ipv4_hdr *frag_hdr;

	NET_PKT_DATA_ACCESS_DEFINE(frag_access, struct net_ipv4_hdr);
	frag_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &frag_access);
	if (!frag_hdr) {
		return -EINVAL;
	}

	/* Check if the DF (Don't Fragment) flag is set, if so, we cannot fragment the packet */
	flag = net_ntohs(*((uint16_t *)&frag_hdr->offset));

	if (flag & NET_IPV4_DO_NOT_FRAG_MASK) {
		/* This packet cannot be fragmented */
		return -EPERM;
	}

	/* Generate a random ID to be used for packet identification, ensuring that it is not 0 */
	uint16_t rand_id = sys_rand16_get();

	if (rand_id == 0) {
		rand_id = 1;
	}

	if (opts_len > sizeof(opts)) {
		return -EINVAL;
	}

	if (opts_len > 0U) {
		struct net_pkt_cursor backup;
		bool overwrite = net_pkt_is_being_overwritten(pkt);

		net_pkt_cursor_backup(pkt, &backup);
		net_pkt_set_overwrite(pkt, true);
		net_pkt_cursor_init(pkt);

		ret = net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt));
		if (ret == 0) {
			ret = net_pkt_read(pkt, opts, opts_len);
		}

		net_pkt_set_overwrite(pkt, overwrite);
		net_pkt_cursor_restore(pkt, &backup);

		if (ret < 0) {
			return ret;
		}
	}

	copied_len = ipv4_fragment_copied_opts(opts, opts_len, copied_opts);
	if (copied_len < 0) {
		LOG_DBG("Malformed IPv4 header options");
		return copied_len;
	}

	/* Calculate maximum payload that can fit into each packet after the IPv4 header of the
	 * first fragment, which is the longest one. Offsets are multiples of 8, therefore round
	 * down to nearest 8-byte boundary.
	 */
	fit_len = (mtu - hdr_len) / 8;

	if (fit_len <= 0) {
		LOG_ERR("No room for IPv4 payload MTU %d hdrs_len %d", mtu, hdr_len);
		return -EINVAL;
	}

	fit_len *= 8;

	pkt_len -= hdr_len;

	/* Calculate the L4 checksum (if not done already) before the fragmentation. */
	if (!net_pkt_is_chksum_done(pkt)) {
		struct net_pkt_cursor backup;

		net_pkt_cursor_backup(pkt, &backup);
		ret = net_pkt_acknowledge_data(pkt, &frag_access);
		if (ret < 0) {
			return ret;
		}

		/* net_icmpv4_finalize() skips the header options by itself when
		 * they are enabled.
		 */
		if (frag_hdr->proto != NET_IPPROTO_ICMP ||
		    !IS_ENABLED(CONFIG_NET_IPV4_HDR_OPTIONS)) {
			ret = net_pkt_skip(pkt, opts_len);
			if (ret < 0) {
				return ret;
			}
		}

		switch (frag_hdr->proto) {
		case NET_IPPROTO_ICMP:
			ret = net_icmpv4_finalize(pkt, true);
			break;
		case NET_IPPROTO_TCP:
			ret = net_tcp_finalize(pkt, true);
			break;
		case NET_IPPROTO_UDP:
			ret = net_udp_finalize(pkt, true);
			break;
		default:
			ret = 0;
			break;
		}

		if (ret < 0) {
			return ret;
		}

		net_pkt_cursor_restore(pkt, &backup);
	}

	while (frag_offset < pkt_len) {
		bool final = false;

		if ((frag_offset + fit_len) >= pkt_len) {
			final = true;
			fit_len = (pkt_len - frag_offset);
		}

		if (frag_offset == 0U) {
			ret = send_ipv4_fragment(pkt, rand_id, fit_len, frag_offset, final,
						 opts, opts_len);
		} else {
			ret = send_ipv4_fragment(pkt, rand_id, fit_len, frag_offset, final,
						 copied_opts, copied_len);
		}
		if (ret < 0) {
			return ret;
		}

		frag_offset += fit_len;
	}

	return 0;
}

enum net_verdict net_ipv4_prepare_for_send_fragment(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access, struct net_ipv4_hdr);
	struct net_ipv4_hdr *ip_hdr;
	int ret;

	NET_ASSERT(pkt && pkt->buffer);

	ip_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(pkt, &ipv4_access);
	if (!ip_hdr) {
		return NET_DROP;
	}

	/* If we have already fragmented the packet, the ID field will contain a non-zero value
	 * and we can skip other checks.
	 */
	if (ip_hdr->id[0] == 0 && ip_hdr->id[1] == 0) {
		size_t pkt_len = net_pkt_get_len(pkt);
		uint16_t mtu;

		if (IS_ENABLED(CONFIG_NET_IPV4_PMTU)) {
			struct net_sockaddr_in dst = {
				.sin_family = NET_AF_INET,
				.sin_addr = *((struct net_in_addr *)ip_hdr->dst),
			};

			ret = net_pmtu_get_mtu((struct net_sockaddr *)&dst);
			if (ret <= 0) {
				goto use_interface_mtu;
			}

			mtu = ret;
		} else {
use_interface_mtu:
			mtu = net_if_get_mtu(net_pkt_iface(pkt));
			mtu = MAX(NET_IPV4_MTU, mtu);
		}

		/* A block is split into datagrams before the driver and is
		 * never fragmented. Its datagrams no longer fit if the path
		 * MTU dropped after the send call.
		 */
		if (net_pkt_gso_type(pkt) != NET_GSO_NONE) {
			if (net_gso_max_segment_len(pkt) > mtu) {
				LOG_DBG("GSO segment %zu larger than MTU %u",
					net_gso_max_segment_len(pkt), mtu);
				return NET_DROP;
			}

			return NET_OK;
		}

		if (pkt_len > mtu) {
			ret = net_ipv4_send_fragmented_pkt(net_pkt_iface(pkt), pkt, pkt_len, mtu);

			if (ret < 0) {
				LOG_DBG("Cannot fragment IPv4 pkt (%d)", ret);

				if (ret == -EPERM) {
					if (net_pkt_dont_fragment(pkt)) {
						return NET_DROP;
					}

					/* For PMTU discovery, preserve the existing DF behavior
					 * and hope the original large packet can be sent OK.
					 */
					goto ignore_frag_error;
				}

				/* Other error, drop the packet */
				return NET_DROP;
			}

			/* We need to unref here because we simulate the packet being sent. */
			net_pkt_unref(pkt);

			/* No need to continue with the sending as the packet is now split and
			 * its fragments will be sent separately to the network.
			 */
			return NET_CONTINUE;
		}
	}

ignore_frag_error:

	return NET_OK;
}

void net_ipv4_setup_fragment_buffers(void)
{
	/* Static initialising does not work here because of the array, so we must do it at
	 * runtime.
	 */
	for (int i = 0; i < CONFIG_NET_IPV4_FRAGMENT_MAX_COUNT; i++) {
		k_work_init_delayable(&ipv4_reassembly[i].timer, ipv4_reassembly_timeout);
	}
}
