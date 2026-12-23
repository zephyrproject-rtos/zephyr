/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Software generic segmentation offload: split a block into the packets
 * it stands for, after the IP checks and before they are queued for the L2.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_if, CONFIG_NET_IF_LOG_LEVEL);

#include <errno.h>
#include <stddef.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/sys/byteorder.h>

#include "net_private.h"
#include "ipv4.h"
#include "ipv6.h"
#include "net_stats.h"

/* Read position in the payload of a block. The buffers before buf are still
 * linked to the block, prev is the last of them.
 */
struct gso_src {
	struct net_buf *prev;
	struct net_buf *buf;
	size_t off;
};

static bool gso_is_tcp(enum net_gso_type type)
{
	return IS_ENABLED(CONFIG_NET_TCP) &&
	       (type == NET_GSO_TCPV4 || type == NET_GSO_TCPV6);
}

/* Length of the TCP header of a block, options included, or 0 */
static size_t gso_tcp_hdr_len(struct net_pkt *pkt, size_t ip_len)
{
	bool overwrite = net_pkt_is_being_overwritten(pkt);
	struct net_pkt_cursor backup;
	uint8_t offset = 0U;
	int ret;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);
	net_pkt_set_overwrite(pkt, true);

	ret = net_pkt_skip(pkt, ip_len + offsetof(struct net_tcp_hdr, offset));
	if (ret == 0) {
		ret = net_pkt_read_u8(pkt, &offset);
	}

	net_pkt_cursor_restore(pkt, &backup);
	net_pkt_set_overwrite(pkt, overwrite);

	if (ret < 0 || (offset >> 4) < (NET_TCPH_LEN / 4U)) {
		return 0U;
	}

	return (size_t)(offset >> 4) * 4U;
}

size_t net_gso_hdr_len(struct net_pkt *pkt)
{
	size_t ip_len = net_pkt_ip_hdr_len(pkt) + net_pkt_ip_opts_len(pkt);
	enum net_gso_type type = net_pkt_gso_type(pkt);
	size_t l4_len;

	if (type == NET_GSO_UDP_L4) {
		l4_len = NET_UDPH_LEN;
	} else if (gso_is_tcp(type)) {
		l4_len = gso_tcp_hdr_len(pkt, ip_len);
	} else {
		l4_len = 0U;
	}

	return (l4_len == 0U) ? 0U : ip_len + l4_len;
}

uint16_t net_gso_segment_count(struct net_pkt *pkt)
{
	uint16_t gso_size = net_pkt_gso_size(pkt);
	size_t hdr_len;
	size_t len;

	if (gso_size == 0U) {
		return 1U;
	}

	hdr_len = net_gso_hdr_len(pkt);
	len = net_pkt_get_len(pkt);

	if (hdr_len == 0U || len <= hdr_len) {
		return 1U;
	}

	return DIV_ROUND_UP(len - hdr_len, gso_size);
}

bool net_gso_needs_split(struct net_if *iface, struct net_pkt *pkt)
{
	enum net_gso_type type = net_pkt_gso_type(pkt);

	if (type == NET_GSO_NONE) {
		return false;
	}

	if ((net_if_get_gso_types(iface) & BIT(type)) == 0U) {
		return true;
	}

	/* A block whose headers cannot be read is not counted as one
	 * segment for the device, the segmenter rejects it.
	 */
	if (net_gso_hdr_len(pkt) == 0U) {
		return true;
	}

	if (net_pkt_get_len(pkt) > net_if_get_gso_max_size(iface)) {
		return true;
	}

	return net_gso_segment_count(pkt) > net_if_get_gso_max_segs(iface);
}

/* Step over empty buffers and the end of the current one */
static void gso_src_normalize(struct gso_src *src)
{
	while (src->buf != NULL && src->off >= src->buf->len) {
		src->off -= src->buf->len;
		src->prev = src->buf;
		src->buf = src->buf->frags;
	}
}

static void gso_src_init(struct gso_src *src, struct net_pkt *blk, size_t hdr_len)
{
	src->prev = NULL;
	src->buf = blk->buffer;
	src->off = hdr_len;

	gso_src_normalize(src);
}

/* Find the buffer that ends the next len payload bytes, if those bytes start
 * and end on buffer boundaries. Returns NULL otherwise.
 */
static struct net_buf *gso_src_run_end(struct gso_src *src, size_t len)
{
	struct net_buf *last;
	size_t taken = 0U;

	if (src->off != 0U || src->prev == NULL) {
		return NULL;
	}

	for (last = src->buf; last != NULL; last = last->frags) {
		taken += last->len;
		if (taken >= len) {
			break;
		}
	}

	if (last == NULL || taken != len) {
		return NULL;
	}

	return last;
}

/* Unlink the buffers from the current one up to last from the block */
static struct net_buf *gso_src_unlink(struct gso_src *src, struct net_buf *last)
{
	struct net_buf *first = src->buf;

	src->prev->frags = last->frags;
	src->buf = last->frags;
	last->frags = NULL;

	gso_src_normalize(src);

	return first;
}

static int gso_src_copy(struct gso_src *src, struct net_pkt *seg, size_t len)
{
	while (len > 0U) {
		size_t chunk;
		int ret;

		if (src->buf == NULL) {
			return -ENODATA;
		}

		chunk = MIN(src->buf->len - src->off, len);

		ret = net_pkt_write(seg, src->buf->data + src->off, chunk);
		if (ret < 0) {
			return ret;
		}

		src->off += chunk;
		len -= chunk;

		gso_src_normalize(src);
	}

	return 0;
}

static struct net_pkt *gso_alloc_segment(struct net_pkt *blk, size_t hdr_len,
					 k_timeout_t timeout)
{
	struct net_pkt *seg;

	seg = net_pkt_alloc_from_slab(blk->slab, timeout);
	if (seg == NULL) {
		return NULL;
	}

	net_pkt_set_iface(seg, net_pkt_iface(blk));

	/* The context selects the buffer pool, so set it before the buffer
	 * is allocated. The L2 reserves its header room in that buffer.
	 */
	net_pkt_set_context(seg, net_pkt_context(blk));

	if (net_pkt_alloc_buffer(seg, hdr_len, 0, timeout) < 0) {
		net_pkt_unref(seg);
		return NULL;
	}

	net_pkt_copy_attributes(blk, seg);

	return seg;
}

/* TCP header flags that the segments of a block do not all keep */
#define GSO_TCP_FIN BIT(0)
#define GSO_TCP_PSH BIT(3)
#define GSO_TCP_CWR BIT(7)

/* Give a segment of a TCP block that starts seg_off payload bytes into the
 * block its sequence number and flags.
 */
static int gso_tcp_fixup(struct net_pkt *seg, size_t seg_off, bool last)
{
	NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct net_tcp_hdr);
	struct net_tcp_hdr *tcp_hdr;
	int ret;

	net_pkt_cursor_init(seg);
	net_pkt_set_overwrite(seg, true);

	ret = net_pkt_skip(seg, net_pkt_ip_hdr_len(seg) + net_pkt_ip_opts_len(seg));
	if (ret < 0) {
		return ret;
	}

	tcp_hdr = (struct net_tcp_hdr *)net_pkt_get_data(seg, &tcp_access);
	if (tcp_hdr == NULL) {
		return -ENOBUFS;
	}

	sys_put_be32(sys_get_be32(tcp_hdr->seq) + (uint32_t)seg_off, tcp_hdr->seq);

	if (!last) {
		tcp_hdr->flags &= (uint8_t)~(GSO_TCP_FIN | GSO_TCP_PSH);
	}

	if (seg_off != 0U) {
		tcp_hdr->flags &= (uint8_t)~GSO_TCP_CWR;
	}

	return net_pkt_set_data(seg, &tcp_access);
}

static int gso_build_segment(struct net_pkt *blk, struct net_pkt *seg,
			     struct gso_src *src, size_t hdr_len, size_t seg_off,
			     size_t seg_len, bool last_seg, bool keep_block,
			     k_timeout_t timeout)
{
	enum net_gso_type type = net_pkt_gso_type(blk);
	enum net_ip_protocol proto = NET_IPPROTO_UDP;
	struct net_buf *last = NULL;
	int ret;

	if (!keep_block) {
		last = gso_src_run_end(src, seg_len);
	}

	if (last == NULL) {
		/* Allocated before the header is written, so that the
		 * payload follows it.
		 */
		ret = net_pkt_alloc_buffer_raw(seg, seg_len, timeout);
		if (ret < 0) {
			return -ENOBUFS;
		}
	}

	net_pkt_cursor_init(blk);
	net_pkt_cursor_init(seg);

	ret = net_pkt_copy(seg, blk, hdr_len);
	if (ret < 0) {
		return ret;
	}

	if (last != NULL) {
		net_pkt_append_buffer(seg, gso_src_unlink(src, last));
	} else {
		ret = gso_src_copy(src, seg, seg_len);
		if (ret < 0) {
			return ret;
		}
	}

	if (gso_is_tcp(type)) {
		ret = gso_tcp_fixup(seg, seg_off, last_seg);
		if (ret < 0) {
			return ret;
		}

		proto = NET_IPPROTO_TCP;
	}

	net_pkt_cursor_init(seg);

	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(seg) == NET_AF_INET) {
		ret = net_ipv4_finalize(seg, proto);
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(seg) == NET_AF_INET6) {
		ret = net_ipv6_finalize(seg, proto);
	} else {
		ret = -EAFNOSUPPORT;
	}

	net_pkt_cursor_init(seg);

	return ret;
}

void net_gso_update_sent_stats(struct net_pkt *pkt, size_t count)
{
	if (!IS_ENABLED(CONFIG_NET_STATISTICS)) {
		return;
	}

	while (count-- > 0U) {
		if (net_pkt_family(pkt) == NET_AF_INET6) {
			net_stats_update_ipv6_sent(net_pkt_iface(pkt));
		} else {
			net_stats_update_ipv4_sent(net_pkt_iface(pkt));
		}
	}
}

void net_gso_update_drop_stats(struct net_pkt *blk, size_t count)
{
	if (!IS_ENABLED(CONFIG_NET_STATISTICS)) {
		return;
	}

	while (count-- > 0U) {
		if (net_pkt_family(blk) == NET_AF_INET6) {
			net_stats_update_ipv6_drop(net_pkt_iface(blk));
		} else {
			net_stats_update_ipv4_drop(net_pkt_iface(blk));
		}
	}
}

/* Time left for the next datagram: what is left of the whole split, and not
 * more than a sender of a separate datagram waits.
 */
static k_timeout_t gso_wait_time(k_timepoint_t end)
{
	k_timepoint_t dgram_end = sys_timepoint_calc(NET_GSO_BUF_TIMEOUT);

	return sys_timepoint_timeout(sys_timepoint_cmp(end, dgram_end) < 0 ? end : dgram_end);
}

int net_gso_segment(struct net_pkt *blk, bool keep_block, k_timeout_t timeout,
		    net_gso_deliver_t deliver, void *user_data)
{
	k_timepoint_t end = sys_timepoint_calc(timeout);
	bool overwrite = net_pkt_is_being_overwritten(blk);
	uint16_t gso_size = net_pkt_gso_size(blk);
	enum net_gso_type type = net_pkt_gso_type(blk);
	size_t hdr_len = net_gso_hdr_len(blk);
	size_t len = net_pkt_get_len(blk);
	struct net_pkt_cursor backup;
	struct gso_src src;
	bool delivered = false;
	size_t left;
	int ret = 0;

	if ((type != NET_GSO_UDP_L4 && !gso_is_tcp(type)) || gso_size == 0U || hdr_len == 0U ||
	    len <= hdr_len) {
		ret = -EINVAL;
		goto out;
	}

	/* The headers are read again for every segment */
	net_pkt_cursor_backup(blk, &backup);
	net_pkt_set_overwrite(blk, true);

	left = len - hdr_len;
	gso_src_init(&src, blk, hdr_len);

	while (left > 0U) {
		size_t seg_len = MIN(left, gso_size);
		k_timeout_t wait = gso_wait_time(end);
		struct net_pkt *seg;

		seg = gso_alloc_segment(blk, hdr_len, wait);
		if (seg == NULL) {
			ret = -ENOBUFS;
			break;
		}

		ret = gso_build_segment(blk, seg, &src, hdr_len, len - hdr_len - left, seg_len,
					seg_len == left, keep_block, wait);
		if (ret < 0) {
			net_pkt_unref(seg);
			break;
		}

		left -= seg_len;
		delivered = true;

		/* The callback owns the segment. A segment that cannot be
		 * sent does not stop the others, as with separate datagrams.
		 */
		deliver(seg, user_data);
	}

	net_pkt_cursor_restore(blk, &backup);
	net_pkt_set_overwrite(blk, overwrite);

	if (ret < 0) {
		NET_DBG("Block %p: %zu bytes not segmented (%d)", blk, left, ret);
	}

out:
	if (keep_block) {
		return ret;
	}

	if (ret < 0) {
		if (!delivered) {
			/* Nothing was sent, the caller still owns the block */
			return ret;
		}

		/* As with separate sends, the first datagrams stay sent */
		net_gso_update_drop_stats(blk, DIV_ROUND_UP(left, gso_size));
	}

	net_pkt_unref(blk);

	return 0;
}
