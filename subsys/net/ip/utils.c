/** @file
 * @brief Misc network utility functions
 *
 */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Utility functions are callable from user as well as supervisor mode */
#undef __ZEPHYR_SUPERVISOR__

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_utils, CONFIG_NET_UTILS_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <stdlib.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/types.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/socketcan.h>

char *net_sprint_addr(net_sa_family_t af, const void *addr)
{
#define NBUFS 3
	static char buf[NBUFS][NET_IPV6_ADDR_LEN];
	static int i;
	char *s = buf[++i % NBUFS];

	return net_addr_ntop(af, addr, s, NET_IPV6_ADDR_LEN);
}

const char *net_verdict2str(enum net_verdict verdict)
{
	if (verdict == NET_OK) {
		return "NET_OK";
	} else if (verdict == NET_CONTINUE) {
		return "NET_CONTINUE";
	} else if (verdict == NET_DROP) {
		return "NET_DROP";
	}

	return "<unknown>";
}

const char *net_proto2str(int family, int proto)
{
	if (family == NET_AF_INET || family == NET_AF_INET6) {
		switch (proto) {
		case NET_IPPROTO_ICMP:
			return "ICMPv4";
		case NET_IPPROTO_TCP:
			return "TCP";
		case NET_IPPROTO_UDP:
			return "UDP";
		case NET_IPPROTO_ICMPV6:
			return "ICMPv6";
		default:
			break;
		}
	} else if (family == NET_AF_CAN) {
		switch (proto) {
		case NET_CAN_RAW:
			return "CAN_RAW";
		default:
			break;
		}
	}

	return "UNK_PROTO";
}

char *net_byte_to_hex(char *ptr, uint8_t byte, char base, bool pad)
{
	uint8_t high = (byte >> 4) & 0x0f;
	uint8_t low = byte & 0x0f;

	if (pad || (high > 0)) {
		*ptr++ = (high < 10) ? (char) (high + '0') : (char) (high - 10 + base);
	}

	*ptr++ = (low < 10) ? (char) (low + '0') : (char) (low - 10 + base);

	*ptr = '\0';

	return ptr;
}

char *net_sprint_ll_addr_buf(const uint8_t *ll, uint8_t ll_len,
			     char *buf, int buflen)
{
	uint8_t i, len, blen;
	char *ptr = buf;

	if (ll == NULL) {
		return "<unknown>";
	}

	switch (ll_len) {
	case 8:
		len = 8U;
		break;
	case 6:
		len = 6U;
		break;
	case 2:
		len = 2U;
		break;
	default:
		len = 6U;
		break;
	}

	for (i = 0U, blen = buflen; i < len && blen > 0; i++) {
		ptr = net_byte_to_hex(ptr, (char)ll[i], 'A', true);
		*ptr++ = ':';
		blen -= 3U;
	}

	if (!(ptr - buf)) {
		return NULL;
	}

	*(ptr - 1) = '\0';
	return buf;
}

static int net_value_to_udec(char *buf, uint32_t value, int precision)
{
	uint32_t divisor;
	int i;
	int temp;
	char *start = buf;

	divisor = 1000000000U;
	if (precision < 0) {
		precision = 1;
	}

	for (i = 9; i >= 0; i--, divisor /= 10U) {
		temp = value / divisor;
		value = value % divisor;
		if ((precision > i) || (temp != 0)) {
			precision = i;
			*buf++ = (char) (temp + '0');
		}
	}
	*buf = 0;

	return buf - start;
}

char *z_impl_net_addr_ntop(net_sa_family_t family, const void *src,
			   char *dst, size_t size)
{
	struct net_in_addr addr = { 0 };
	struct net_in6_addr addr6 = { 0 };
	uint16_t *w = NULL;
	int i;
	uint8_t longest = 1U;
	int pos = -1;
	char delim = ':';
	uint8_t zeros[8] = { 0 };
	char *ptr = dst;
	int len = -1;
	uint16_t value;
	bool needcolon = false;
	bool mapped = false;

	switch (family) {
	case NET_AF_INET6:
		if (size < NET_INET6_ADDRSTRLEN) {
			/* POSIX definition is the size - includes nil */
			return NULL;
		}

		net_ipv6_addr_copy_raw(addr6.s6_addr, src);
		w = (uint16_t *)addr6.s6_addr16;
		len = 8;

		if (net_ipv6_addr_is_v4_mapped(&addr6)) {
			mapped = true;
		}

		for (i = 0; i < 8; i++) {
			for (int j = i; j < 8; j++) {
				if (w[j] != 0) {
					break;
				}

				zeros[i]++;
			}
		}

		for (i = 0; i < 8; i++) {
			if (zeros[i] > longest) {
				longest = zeros[i];
				pos = i;
			}
		}

		if (longest == 1U) {
			pos = -1;
		}
		break;

	case NET_AF_INET:
		if (size < NET_INET_ADDRSTRLEN) {
			/* POSIX definition is the size - includes nil */
			return NULL;
		}

		net_ipv4_addr_copy_raw(addr.s4_addr, src);
		len = 4;
		delim = '.';
		break;

	default:
		return NULL;
	}

print_mapped:
	for (i = 0; i < len; i++) {
		/* IPv4 address a.b.c.d */
		if (len == 4) {
			uint8_t l;

			value = (uint16_t)addr.s4_addr[i];

			/* net_byte_to_udec() eats 0 */
			if (value == 0U) {
				*ptr++ = '0';
				*ptr++ = delim;
				continue;
			}

			l = net_value_to_udec(ptr, value, 0);

			ptr += l;
			*ptr++ = delim;

			continue;
		}

		if (mapped && (i > 5)) {
			delim = '.';
			len = 4;
			addr.s_addr = addr6.s6_addr32[3];
			*ptr++ = ':';
			family = NET_AF_INET;
			goto print_mapped;
		}

		/* IPv6 address */
		if (i == pos) {
			if (needcolon || i == 0U) {
				*ptr++ = ':';
			}

			*ptr++ = ':';
			needcolon = false;
			i += (int)longest - 1;

			continue;
		}

		if (needcolon) {
			*ptr++ = ':';
		}

		value = sys_be16_to_cpu(UNALIGNED_GET(&w[i]));
		uint8_t bh = value >> 8;
		uint8_t bl = value & 0xff;

		if (bh) {
			/* Convert high byte to hex without padding */
			ptr = net_byte_to_hex(ptr, bh, 'a', false);

			/* Always pad the low byte, since high byte is non - zero */
			ptr = net_byte_to_hex(ptr, bl, 'a', true);
		} else {
			/* For the case where the high byte is zero, only process the low byte
			 * Do not pad the low byte, since high byte is zero
			 */
			ptr = net_byte_to_hex(ptr, bl, 'a', false);
		}

		needcolon = true;
	}

	if (family == NET_AF_INET) {
		*(ptr - 1) = '\0';
	} else {
		*ptr = '\0';
	}

	return dst;
}

#if defined(CONFIG_USERSPACE)
char *z_vrfy_net_addr_ntop(net_sa_family_t family, const void *src,
			   char *dst, size_t size)
{
	char str[NET_INET6_ADDRSTRLEN];
	struct net_in6_addr addr6;
	struct net_in_addr addr4;
	char *out;
	const void *addr;
	size_t len;

	K_OOPS(K_SYSCALL_MEMORY_WRITE(dst, size));

	if (family == NET_AF_INET) {
		K_OOPS(k_usermode_from_copy(&addr4, (const void *)src,
					sizeof(addr4)));
		addr = &addr4;
	} else if (family == NET_AF_INET6) {
		K_OOPS(k_usermode_from_copy(&addr6, (const void *)src,
					sizeof(addr6)));
		addr = &addr6;
	} else {
		return 0;
	}

	out = z_impl_net_addr_ntop(family, addr, str, MIN(size, sizeof(str)));
	if (!out) {
		return 0;
	}

	/* Copy the string and its terminator only, as the rest of str is
	 * not initialized.
	 */
	len = strlen(str) + 1U;

	K_OOPS(k_usermode_to_copy((void *)dst, str, MIN(size, len)));

	return dst;
}
#include <zephyr/syscalls/net_addr_ntop_mrsh.c>
#endif /* CONFIG_USERSPACE */

int z_impl_net_addr_pton(net_sa_family_t family, const char *src,
			 void *dst)
{
	if (family == NET_AF_INET) {
		struct net_in_addr *addr = (struct net_in_addr *)dst;
		uint8_t index = 0, digits = 0;
		uint16_t value = 0, count = 0;

		(void)memset(addr, 0, sizeof(struct net_in_addr));

		/* A valid IPv4 address that can be used with inet_pton
		 * must be in the standard dotted-decimal notation:
		 *
		 *    - Four octets, each ranging from 0 to 255
		 *    - Separated by dots (.)
		 *    - No leading zeros in each octet
		 */

		while (index < sizeof(struct net_in_addr)) {
			if (*src == '\0' || *src == '.') {
				if (*src == '.') {
					count++;
				}

				if ((digits > 1 && value < 10) ||
				    (digits > 2 && value < 100)) {
					/* Preceding zeroes */
					return -EINVAL;
				}

				if (digits == 0 || value > UINT8_MAX) {
					return -EINVAL;
				}

				addr->s4_addr[index] = value;

				if (*src == '\0') {
					break;
				}

				index++;
				digits = 0;
				value = 0;
			} else if ('0' <= *src && *src <= '9') {
				if (++digits > 3) {
					/* Number too large */
					return -EINVAL;
				}

				value *= 10;
				value += *src - '0';
			} else {
				/* Invalid character */
				return -EINVAL;
			}

			src++;
		}

		if (count != 3) {
			/* Three dots needed */
			return -EINVAL;
		}

	} else if (family == NET_AF_INET6) {
		/* If the string contains a '.', it means it's of the form
		 * X:X:X:X:X:X:x.x.x.x, and contains only 6 16-bit pieces
		 */
		int expected_groups = strchr(src, '.') ? 6 : 8;
		struct net_in6_addr *addr = (struct net_in6_addr *)dst;
		bool double_colons_found = false;
		int i, len;

		if (*src == ':') {
			/* Ignore a leading colon, makes parsing neater */
			src++;
		}

		len = strlen(src);
		for (i = 0; i < len; i++) {
			if (!(src[i] >= '0' && src[i] <= '9') &&
			    !(src[i] >= 'A' && src[i] <= 'F') &&
			    !(src[i] >= 'a' && src[i] <= 'f') &&
			    src[i] != '.' && src[i] != ':') {
				return -EINVAL;
			}
		}

		for (i = 0; i < expected_groups; i++) {
			char *tmp;

			if (!src || *src == '\0') {
				return -EINVAL;
			}

			if (*src != ':') {
				/* Normal IPv6 16-bit piece */
				UNALIGNED_PUT(net_htons(strtol(src, NULL, 16)),
					      &addr->s6_addr16[i]);
				src = strchr(src, ':');
				if (src) {
					src++;
				} else {
					if (i < expected_groups - 1) {
						return -EINVAL;
					}
				}

				continue;
			}

			/* Two colons in a row */
			if (double_colons_found) {
				return -EINVAL;
			}

			double_colons_found = true;

			for (; i < expected_groups; i++) {
				UNALIGNED_PUT(0, &addr->s6_addr16[i]);
			}

			tmp = strrchr(src, ':');
			if (src == tmp && (expected_groups == 6 || !src[1])) {
				src++;
				break;
			}

			if (expected_groups == 6) {
				/* we need to drop the trailing
				 * colon since it's between the
				 * ipv6 and ipv4 addresses, rather than being
				 * a part of the ipv6 address
				 */
				tmp--;
			}

			/* Calculate the amount of skipped zeros */
			i = expected_groups - 1;
			do {
				if (*tmp == ':') {
					i--;
				}

				if (i < 0) {
					return -EINVAL;
				}
			} while (tmp-- != src);

			src++;
		}

		if (expected_groups == 6) {
			/* Parse the IPv4 part */
			for (i = 0; i < 4; i++) {
				if (!src || !*src) {
					return -EINVAL;
				}

				addr->s6_addr[12 + i] = strtol(src, NULL, 10);

				src = strchr(src, '.');
				if (src) {
					src++;
				} else {
					if (i < 3) {
						return -EINVAL;
					}
				}
			}
		}
	} else {
		return -EINVAL;
	}

	return 0;
}

#if defined(CONFIG_USERSPACE)
int z_vrfy_net_addr_pton(net_sa_family_t family, const char *src,
			 void *dst)
{
	char str[MAX(NET_INET_ADDRSTRLEN, NET_INET6_ADDRSTRLEN)] = {};
	struct net_in6_addr addr6;
	struct net_in_addr addr4;
	void *addr;
	size_t size;
	int err;

	if (family == NET_AF_INET) {
		size = sizeof(struct net_in_addr);
		addr = &addr4;
	} else if (family == NET_AF_INET6) {
		size = sizeof(struct net_in6_addr);
		addr = &addr6;
	} else {
		return -EINVAL;
	}

	if (k_usermode_string_copy(str, (char *)src, sizeof(str)) != 0) {
		return -EINVAL;
	}

	K_OOPS(K_SYSCALL_MEMORY_WRITE(dst, size));

	err = z_impl_net_addr_pton(family, str, addr);
	if (err) {
		return err;
	}

	K_OOPS(k_usermode_to_copy((void *)dst, addr, size));

	return 0;
}
#include <zephyr/syscalls/net_addr_pton_mrsh.c>
#endif /* CONFIG_USERSPACE */


#ifdef CONFIG_LITTLE_ENDIAN
#define CHECKSUM_BIG_ENDIAN 0
#else
#define CHECKSUM_BIG_ENDIAN 1
#endif

static uint16_t offset_based_swap8(const uint8_t *data)
{
	uint16_t data16 = (uint16_t)*data;

	if (((uintptr_t)(data) & 1) == CHECKSUM_BIG_ENDIAN) {
		return data16;
	} else {
		return data16 << 8;
	}
}

/* Word based checksum calculation based on:
 * https://blogs.igalia.com/dpino/2018/06/14/fast-checksum-computation/
 * It’s not necessary to add octets as 16-bit words. Due to the associative property of addition,
 * it is possible to do parallel addition using larger word sizes such as 32-bit or 64-bit words.
 * In those cases the variable that stores the accumulative sum has to be bigger too.
 * Once the sum is computed a final step folds the sum to a 16-bit word (adding carry if any).
 */
uint16_t calc_chksum(uint16_t sum_in, const uint8_t *data, size_t len)
{
	uint64_t sum;
	uint32_t *p;
	size_t i = 0;
	size_t pending = len;
	int odd_start = ((uintptr_t)data & 0x01);

	/* Sum in is in host endianness, working order endianness is both dependent on endianness
	 * and the offset of starting
	 */
	if (odd_start == CHECKSUM_BIG_ENDIAN) {
		sum = BSWAP_16(sum_in);
	} else {
		sum = sum_in;
	}

	/* Process up to 3 data elements up front, so the data is aligned further down the line */
	if ((((uintptr_t)data & 0x01) != 0) && (pending >= 1)) {
		sum += offset_based_swap8(data);
		data++;
		pending--;
	}
	if ((((uintptr_t)data & 0x02) != 0) && (pending >= sizeof(uint16_t))) {
		pending -= sizeof(uint16_t);
		sum = sum + *((uint16_t *)data);
		data += sizeof(uint16_t);
	}
#if defined(CONFIG_64BIT) && defined(__SIZEOF_INT128__)
	/* On 64-bit targets, process the bulk of the data 8 bytes at a
	 * time, accumulating into two independent 128-bit accumulators
	 * so that the additions can run in parallel and no carry
	 * handling is needed in the loop.
	 */
	if ((((uintptr_t)data & 0x04) != 0) && (pending >= sizeof(uint32_t))) {
		pending -= sizeof(uint32_t);
		sum = sum + *((uint32_t *)data);
		data += sizeof(uint32_t);
	}

	if (pending >= sizeof(uint64_t)) {
		unsigned __int128 acc_a = 0;
		unsigned __int128 acc_b = 0;
		const uint64_t *p64 = (const uint64_t *)data;
		uint64_t lo;
		uint64_t hi;

		while (pending >= sizeof(uint64_t) * 4) {
			acc_a += p64[0];
			acc_b += p64[1];
			acc_a += p64[2];
			acc_b += p64[3];
			pending -= sizeof(uint64_t) * 4;
			p64 += 4;
		}
		while (pending >= sizeof(uint64_t)) {
			acc_a += *p64++;
			pending -= sizeof(uint64_t);
		}

		acc_a += acc_b;
		lo = (uint64_t)acc_a;
		hi = (uint64_t)(acc_a >> 64);

		sum += (lo & 0xffffffffULL) + (lo >> 32) + hi;
		sum = (sum & 0xffffffffULL) + (sum >> 32);

		data = (const uint8_t *)p64;
	}

	p = (uint32_t *)data;
	i = 0;
#else
	p = (uint32_t *)data;

	/* Do loop unrolling for the very large data sets */
	while (pending >= sizeof(uint32_t) * 4) {
		uint64_t sum_a = p[i];
		uint64_t sum_b = p[i + 1];

		pending -= sizeof(uint32_t) * 4;
		sum_a += p[i + 2];
		sum_b += p[i + 3];
		i += 4;
		sum += sum_a + sum_b;
	}
#endif /* CONFIG_64BIT && __SIZEOF_INT128__ */
	while (pending >= sizeof(uint32_t)) {
		pending -= sizeof(uint32_t);
		sum = sum + p[i++];
	}
	data = (uint8_t *)(p + i);
	if (pending >= 2) {
		pending -= sizeof(uint16_t);
		sum = sum + *((uint16_t *)data);
		data += sizeof(uint16_t);
	}
	if (pending == 1) {
		sum += offset_based_swap8(data);
	}

	/* Fold sum into 16-bit word. */
	while (sum >> 16) {
		sum = (sum & 0xffff) + (sum >> 16);
	}

	/* Sum in is in host endianness, working order endianness is both dependent on endianness
	 * and the offset of starting
	 */
	if (odd_start == CHECKSUM_BIG_ENDIAN) {
		return BSWAP_16((uint16_t)sum);
	} else {
		return sum;
	}
}

#if defined(CONFIG_NET_NATIVE_IP)
static inline uint16_t pkt_calc_chksum(struct net_pkt *pkt, uint16_t sum, size_t max_len)
{
	struct net_pkt_cursor *cur = &pkt->cursor;
	size_t len;

	if (!cur->buf || !cur->pos) {
		return sum;
	}

	len = cur->buf->len - (cur->pos - cur->buf->data);

	while (cur->buf && max_len > 0U) {
		size_t chunk = MIN(len, max_len);

		sum = calc_chksum(sum, cur->pos, chunk);
		max_len -= chunk;

		if (max_len == 0U) {
			break;
		}

		cur->buf = cur->buf->frags;
		if (!cur->buf || !cur->buf->len) {
			break;
		}

		cur->pos = cur->buf->data;

		if (len % 2) {
			sum += *cur->pos;
			if (sum < *cur->pos) {
				sum++;
			}

			cur->pos++;
			len = cur->buf->len - 1;
			max_len--;
		} else {
			len = cur->buf->len;
		}
	}

	return sum;
}

/**
 * @brief Calculate the checksum for a network packet.
 *
 * This function calculates the checksum for the given network packet,
 * considering the specified protocol. It supports IPv4 and IPv6.
 * For protocols other than ICMP and IGMP in IPv4, a pseudo-header is included
 * in the checksum calculation.
 *
 * @param pkt The network packet for which to calculate the checksum.
 * @param proto The protocol number (e.g., IPPROTO_TCP, IPPROTO_UDP).
 * @param out_chksum Pointer to a uint16_t where the calculated checksum will be stored (in network
 * byte order).
 *
 * @return 0 on success, or a negative error code on failure.
 */
int net_calc_chksum(struct net_pkt *pkt, uint8_t proto, uint16_t *out_chksum)
{
	size_t len = 0U;
	uint16_t sum = 0U;
	struct net_pkt_cursor backup;
	bool ow;
	int ret;
	size_t max_len = SIZE_MAX;

	if (IS_ENABLED(CONFIG_NET_IPV4) &&
	    net_pkt_family(pkt) == NET_AF_INET) {
		if (proto != NET_IPPROTO_ICMP && proto != NET_IPPROTO_IGMP) {
			len = 2 * sizeof(struct net_in_addr);
			sum = net_pkt_get_len(pkt) -
				net_pkt_ip_hdr_len(pkt) -
				net_pkt_ipv4_opts_len(pkt) + proto;
		}
	} else if (IS_ENABLED(CONFIG_NET_IPV6) &&
		   net_pkt_family(pkt) == NET_AF_INET6) {
		len = 2 * sizeof(struct net_in6_addr);
		sum =  net_pkt_get_len(pkt) -
			net_pkt_ip_hdr_len(pkt) -
			net_pkt_ipv6_ext_len(pkt) + proto;
	} else {
		NET_DBG("Unknown protocol family %d", net_pkt_family(pkt));
		return -EINVAL;
	}

#if defined(CONFIG_NET_UDP_OPTIONS)
	/* The UDP checksum covers only the UDP header and user data (the bytes
	 * counted by the UDP Length field), never the surplus area carrying UDP
	 * options (RFC 9868 Section 8). Exclude the surplus from both the
	 * pseudo-header length and the summed transport bytes. At this point
	 * @sum holds (transport_payload_len + proto).
	 */
	if (proto == NET_IPPROTO_UDP) {
		uint16_t surplus = net_pkt_udp_opt_surplus_len(pkt);

		if (surplus > 0U) {
			max_len = (size_t)(uint16_t)(sum - proto) - surplus;
			sum -= surplus;
		}
	}
#endif /* CONFIG_NET_UDP_OPTIONS */

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	ow = net_pkt_is_being_overwritten(pkt);
	net_pkt_set_overwrite(pkt, true);

	ret = net_pkt_skip(pkt, net_pkt_ip_hdr_len(pkt) - len);
	if (ret < 0) {
		NET_DBG("Failed to skip IP header");
		net_pkt_cursor_restore(pkt, &backup);
		net_pkt_set_overwrite(pkt, ow);
		return ret;
	}

	sum = calc_chksum(sum, pkt->cursor.pos, len);
	ret = net_pkt_skip(pkt, len + net_pkt_ip_opts_len(pkt));
	if (ret < 0) {
		NET_DBG("Failed to skip options");
		net_pkt_cursor_restore(pkt, &backup);
		net_pkt_set_overwrite(pkt, ow);
		return ret;
	}

	sum = pkt_calc_chksum(pkt, sum, max_len);

	sum = (sum == 0U) ? 0xffff : net_htons(sum);

	net_pkt_cursor_restore(pkt, &backup);

	net_pkt_set_overwrite(pkt, ow);

	if (out_chksum) {
		*out_chksum = ~sum;
	}

	return 0;
}

#if defined(CONFIG_NET_PKT_RX_PAYLOAD_SUM)
/* As net_calc_chksum(), but the payload part comes from the payload sum that
 * the IPv4 reassembly put on the packet, so the payload is not read. Returns
 * false, and the caller reads the payload, unless the stored sum covers the
 * same bytes as net_calc_chksum() would read.
 */
static bool calc_chksum_from_rx_payload_sum(struct net_pkt *pkt, uint8_t proto,
					    uint16_t *out_chksum)
{
	uint16_t payload_sum;
	uint16_t sum = 0U;

	if (!net_pkt_rx_payload_sum(pkt, &payload_sum)) {
		return false;
	}

	/* One use only: a later check, maybe after a change, reads the payload */
	net_pkt_clear_rx_payload_sum(pkt);

	if (net_pkt_family(pkt) != NET_AF_INET || !net_pkt_is_ip_reassembled(pkt)) {
		return false;
	}

	/* Only the UDP and ICMPv4 input use this path */
	if (proto != NET_IPPROTO_UDP && proto != NET_IPPROTO_ICMP) {
		return false;
	}

	/* UDP options are outside the checksum, but inside the stored sum */
	if (proto == NET_IPPROTO_UDP && net_pkt_udp_opt_surplus_len(pkt) > 0U) {
		return false;
	}

	/* The UDP pseudo header, as net_calc_chksum() computes it. ICMPv4 has none. */
	if (proto == NET_IPPROTO_UDP) {
		/* Source and destination address, read as one 8-byte field */
		const uint8_t *addrs =
			(const uint8_t *)NET_IPV4_HDR(pkt) + offsetof(struct net_ipv4_hdr, src);

		sum = net_pkt_get_len(pkt) - net_pkt_ip_hdr_len(pkt) - net_pkt_ipv4_opts_len(pkt) +
		      proto;
		sum = calc_chksum(sum, addrs, 2 * sizeof(struct net_in_addr));
	}

	/* The stored sum is in the same domain: a number, network byte order */
	sum += payload_sum;
	if (sum < payload_sum) {
		sum++;
	}

	sum = (sum == 0U) ? 0xffff : net_htons(sum);

	if (out_chksum != NULL) {
		*out_chksum = ~sum;
	}

	return true;
}

int net_calc_verify_chksum(struct net_pkt *pkt, uint8_t proto, uint16_t *out_chksum)
{
	if (calc_chksum_from_rx_payload_sum(pkt, proto, out_chksum)) {
		return 0;
	}

	return net_calc_chksum(pkt, proto, out_chksum);
}
#endif /* CONFIG_NET_PKT_RX_PAYLOAD_SUM */
#endif

#if defined(CONFIG_NET_NATIVE_IPV4)
int net_calc_chksum_ipv4(struct net_pkt *pkt, uint16_t *out_chksum)
{
	size_t hdr_len = net_pkt_ip_hdr_len(pkt) + net_pkt_ipv4_opts_len(pkt);
	uint16_t sum;

	if (pkt->buffer == NULL) {
		return -EINVAL;
	}

	if (pkt->buffer->len >= hdr_len) {
		sum = calc_chksum(0, pkt->buffer->data, hdr_len);
	} else {
		struct net_pkt_cursor backup;

		/* The options continue in the next fragments */
		if (net_pkt_get_len(pkt) < hdr_len) {
			return -EINVAL;
		}

		net_pkt_cursor_backup(pkt, &backup);
		net_pkt_cursor_init(pkt);
		sum = pkt_calc_chksum(pkt, 0, hdr_len);
		net_pkt_cursor_restore(pkt, &backup);
	}

	sum = (sum == 0U) ? 0xffff : net_htons(sum);

	if (out_chksum) {
		*out_chksum = ~sum;
	}

	return 0;
}
#endif /* CONFIG_NET_NATIVE_IPV4 */

#if defined(CONFIG_NET_IPV4_IGMP)
int net_calc_chksum_igmp(struct net_pkt *pkt, uint16_t *out_chksum)
{
	return net_calc_chksum(pkt, NET_IPPROTO_IGMP, out_chksum);
}
#endif /* CONFIG_NET_IPV4_IGMP */

#if defined(CONFIG_NET_IP)
static bool convert_port(const char *buf, size_t buf_len, uint16_t *port)
{
	char port_buf[sizeof("65535")];
	unsigned long tmp;
	char *endptr;
	size_t len = buf_len;
	size_t i;

	for (i = 0U; i < buf_len; i++) {
		if (buf[i] == '\0') {
			len = i;
			break;
		}
	}

	if (len == 0U || len > (sizeof(port_buf) - 1U)) {
		return false;
	}

	memcpy(port_buf, buf, len);
	port_buf[len] = '\0';

	tmp = strtoul(port_buf, &endptr, 10);
	if (*endptr != '\0' ||
	    ((unsigned long)(unsigned short)tmp != tmp)) {
		return false;
	}

	*port = tmp;

	return true;
}
#endif /* CONFIG_NET_IP */

#if defined(CONFIG_NET_IPV6)
static bool parse_ipv6(const char *str, size_t str_len,
		       struct net_sockaddr *addr, bool has_port)
{
	char *ptr = NULL;
	struct net_in6_addr *addr6;
	char ipaddr[NET_INET6_ADDRSTRLEN + 1];
	int end, len, ret, i;
	uint16_t port;

	len = MIN(NET_INET6_ADDRSTRLEN, str_len);

	for (i = 0; i < len; i++) {
		if (!str[i]) {
			len = i;
			break;
		}
	}

	if (has_port) {
		/* IPv6 address with port number */
		ptr = memchr(str, ']', len);
		if (!ptr) {
			return false;
		}

		end = MIN(len, ptr - (str + 1));
		memcpy(ipaddr, str + 1, end);
	} else {
		end = len;
		memcpy(ipaddr, str, end);
	}

	ipaddr[end] = '\0';

	addr6 = &net_sin6(addr)->sin6_addr;

	ret = net_addr_pton(NET_AF_INET6, ipaddr, addr6);
	if (ret < 0) {
		return false;
	}

	net_sin6(addr)->sin6_family = NET_AF_INET6;

	if (!has_port) {
		return true;
	}

	if ((ptr + 1) < (str + str_len) && *(ptr + 1) == ':') {
		size_t port_len;

		/* -1 as end does not contain first [
		 * -2 as pointer is advanced by 2, skipping ]:
		 */

		ptr += 2;
		port_len = str_len - end - 1 - 2;

		ret = convert_port(ptr, port_len, &port);
		if (!ret) {
			return false;
		}

		net_sin6(addr)->sin6_port = net_htons(port);

		NET_DBG("IPv6 host %s port %d",
			net_addr_ntop(NET_AF_INET6, addr6, ipaddr, sizeof(ipaddr) - 1),
			port);
	} else {
		NET_DBG("IPv6 host %s",
			net_addr_ntop(NET_AF_INET6, addr6, ipaddr, sizeof(ipaddr) - 1));
	}

	return true;
}
#else
static inline bool parse_ipv6(const char *str, size_t str_len,
			      struct net_sockaddr *addr, bool has_port)
{
	return false;
}
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
static bool parse_ipv4(const char *str, size_t str_len,
		       struct net_sockaddr *addr, bool has_port)
{
	char *ptr = NULL;
	char ipaddr[NET_IPV4_ADDR_LEN + 1];
	struct net_in_addr *addr4;
	int end, len, ret, i;
	uint16_t port;
	size_t port_len;

	len = MIN(NET_IPV4_ADDR_LEN, str_len);

	for (i = 0; i < len; i++) {
		if (!str[i]) {
			len = i;
			break;
		}
	}

	if (has_port) {
		/* IPv4 address with port number */
		ptr = memchr(str, ':', len);
		if (!ptr) {
			return false;
		}

		end = MIN(len, ptr - str);
	} else {
		end = len;
	}

	memcpy(ipaddr, str, end);
	ipaddr[end] = '\0';

	addr4 = &net_sin(addr)->sin_addr;

	ret = net_addr_pton(NET_AF_INET, ipaddr, addr4);
	if (ret < 0) {
		return false;
	}

	net_sin(addr)->sin_family = NET_AF_INET;

	if (!has_port) {
		return true;
	}

	port_len = str_len - end - 1;

	ret = convert_port(ptr + 1, port_len, &port);
	if (!ret) {
		return false;
	}

	net_sin(addr)->sin_port = net_htons(port);

	NET_DBG("IPv4 host %s port %d",
		net_addr_ntop(NET_AF_INET, addr4, ipaddr, sizeof(ipaddr) - 1),
		port);
	return true;
}
#else
static inline bool parse_ipv4(const char *str, size_t str_len,
			      struct net_sockaddr *addr, bool has_port)
{
	return false;
}
#endif /* CONFIG_NET_IPV4 */

bool net_ipaddr_parse(const char *str, size_t str_len, struct net_sockaddr *addr)
{
	int i, count;

	if (!str || str_len == 0) {
		return false;
	}

	/* We cannot accept empty string here */
	if (*str == '\0') {
		return false;
	}

	if (*str == '[') {
		return parse_ipv6(str, str_len, addr, true);
	}

	for (count = i = 0; i < str_len && str[i]; i++) {
		if (str[i] == ':') {
			count++;
		}
	}

	if (count == 1) {
		return parse_ipv4(str, str_len, addr, true);
	}

#if defined(CONFIG_NET_IPV4) && defined(CONFIG_NET_IPV6)
	if (!parse_ipv4(str, str_len, addr, false)) {
		return parse_ipv6(str, str_len, addr, false);
	}

	return true;
#endif

#if defined(CONFIG_NET_IPV4) && !defined(CONFIG_NET_IPV6)
	return parse_ipv4(str, str_len, addr, false);
#endif

#if defined(CONFIG_NET_IPV6) && !defined(CONFIG_NET_IPV4)
	return parse_ipv6(str, str_len, addr, false);
#endif
	return false;
}

const char *net_ipaddr_parse_mask(const char *str, size_t str_len,
				  struct net_sockaddr *addr, uint8_t *mask_len)
{
	const char *next = NULL, *mask_ptr = NULL, *mask_end = NULL;
	uint8_t max_mask_len;
	bool ret = false;
	size_t i;

	if (str == NULL || str_len == 0 || addr == NULL || mask_len == NULL) {
		return NULL;
	}

	if (*str == '\0') {
		return NULL;
	}

	for (i = 0; i < str_len && str[i] != '\0'; i++) {
		if (str[i] == ',' || str[i] == ' ') {
			next = str + i + 1;
			break;
		}

		if (str[i] == '/') {
			mask_ptr = str + i;
		}
	}

	str_len = i;

	if (mask_ptr != NULL) {
		mask_end = str + str_len;
		str_len = mask_ptr - str;
	}

#if defined(CONFIG_NET_IPV4) && defined(CONFIG_NET_IPV6)
	ret = parse_ipv4(str, str_len, addr, false);
	if (!ret) {
		ret = parse_ipv6(str, str_len, addr, false);
	}
#elif defined(CONFIG_NET_IPV4) && !defined(CONFIG_NET_IPV6)
	ret = parse_ipv4(str, str_len, addr, false);

#elif defined(CONFIG_NET_IPV6) && !defined(CONFIG_NET_IPV4)
	ret = parse_ipv6(str, str_len, addr, false);
#endif

	if (!ret) {
		return NULL;
	}

	max_mask_len = (addr->sa_family == NET_AF_INET) ? 32U : 128U;

	if (mask_ptr != NULL) {
		const char *ptr = mask_ptr + 1;
		unsigned int parsed_mask_len = 0U;

		for (; ptr < mask_end; ptr++) {
			if (isdigit((unsigned char)*ptr) == 0) {
				return NULL;
			}

			parsed_mask_len = parsed_mask_len * 10U + (unsigned int)(*ptr - '0');
			if (parsed_mask_len > max_mask_len) {
				return NULL;
			}
		}

		if (ptr == mask_ptr + 1) {
			return NULL;
		}

		*mask_len = (uint8_t)parsed_mask_len;
	} else {
		*mask_len = max_mask_len;
	}

	if (next != NULL) {
		return next;
	}

	return "";
}

int net_mask_len_to_netmask(net_sa_family_t family, uint8_t mask_len, struct net_sockaddr *mask)
{
	if (family == NET_AF_INET) {
		struct net_in_addr *addr4 = &net_sin(mask)->sin_addr;
		struct net_sockaddr_in *mask4 = (struct net_sockaddr_in *)mask;

		if (mask_len > 32) {
			return -ERANGE;
		}

		memset(mask4, 0, sizeof(struct net_sockaddr_in));

		mask4->sin_family = NET_AF_INET;
		mask4->sin_port = 0;
		addr4->s_addr = (mask_len == 0U) ? 0U : net_htonl(UINT32_MAX << (32 - mask_len));

	} else if (family == NET_AF_INET6) {
		struct net_in6_addr *addr6 = &net_sin6(mask)->sin6_addr;
		struct net_sockaddr_in6 *mask6 = (struct net_sockaddr_in6 *)mask;
		uint32_t mask_val[4] = { 0 };

		if (mask_len > 128) {
			return -ERANGE;
		}

		memset(mask6, 0, sizeof(struct net_sockaddr_in6));

		mask6->sin6_family = NET_AF_INET6;
		mask6->sin6_port = 0;

		for (int i = 0; i < 4; i++) {
			int bits = mask_len - i * 32;

			if (bits >= 32) {
				mask_val[i] = UINT32_MAX;
			} else if (bits > 0) {
				mask_val[i] = net_htonl(UINT32_MAX << (32 - bits));
			}
		}

		memcpy(addr6->s6_addr32, mask_val, sizeof(mask_val));
	} else {
		return -EINVAL;
	}

	return 0;
}

int net_netmask_to_mask_len(net_sa_family_t family, struct net_sockaddr *mask, uint8_t *mask_len)
{
	int zerobits = 0;
	int maxlen;
	uint8_t n;

	if (mask_len == NULL || mask == NULL) {
		return -EINVAL;
	}

	if (family != NET_AF_INET && family != NET_AF_INET6) {
		return -EINVAL;
	}

	maxlen = family == NET_AF_INET ? sizeof(struct net_in_addr) :
				     sizeof(struct net_in6_addr);

	for (int i = maxlen - 1; i >= 0; i--) {
		n = net_sin6(mask)->sin6_addr.s6_addr[i];

		for (int j = 0; j < 8; j++) {
			if ((n & 0x1) == 0) {
				zerobits++;
			} else {
				break;
			}

			n = n >> 1;
		}
	}

	*mask_len = maxlen * 8 - zerobits;

	return 0;
}

int net_port_get(struct net_sockaddr *addr, uint16_t *port)
{
	if (addr == NULL || port == NULL) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && addr->sa_family == NET_AF_INET6) {
		*port = net_ntohs(net_sin6(addr)->sin6_port);
		return 0;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && addr->sa_family == NET_AF_INET) {
		*port = net_ntohs(net_sin(addr)->sin_port);
		return 0;
	}

	return -ENOTSUP;
}

int net_port_set(struct net_sockaddr *addr, uint16_t port)
{
	if (IS_ENABLED(CONFIG_NET_IPV4) && addr->sa_family == NET_AF_INET) {
		net_sin(addr)->sin_port = net_htons(port);
		return 0;
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && addr->sa_family == NET_AF_INET6) {
		net_sin6(addr)->sin6_port = net_htons(port);
		return 0;
	}

	return -ENOTSUP;
}

int net_port_set_default(struct net_sockaddr *addr, uint16_t default_port)
{
	uint16_t current_port = 0U;
	int ret;

	ret = net_port_get(addr, &current_port);
	if (ret < 0 || current_port != 0U) {
		return ret;
	}

	return net_port_set(addr, default_port);
}

int net_bytes_from_str(uint8_t *buf, int buf_len, const char *src)
{
	size_t i;
	size_t src_len = strlen(src);
	char *endptr;

	for (i = 0U; i < src_len; i++) {
		if (!isxdigit((unsigned char)src[i]) &&
		    src[i] != ':') {
			return -EINVAL;
		}
	}

	(void)memset(buf, 0, buf_len);

	for (i = 0U; i < (size_t)buf_len; i++) {
		buf[i] = (uint8_t)strtol(src, &endptr, 16);
		src = ++endptr;
	}

	return 0;
}

const char *net_family2str(net_sa_family_t family)
{
	switch (family) {
	case NET_AF_UNSPEC:
		return "AF_UNSPEC";
	case NET_AF_INET:
		return "AF_INET";
	case NET_AF_INET6:
		return "AF_INET6";
	case NET_AF_PACKET:
		return "AF_PACKET";
	case NET_AF_CAN:
		return "AF_CAN";
	}

	return NULL;
}

const struct net_in_addr *net_ipv4_unspecified_address(void)
{
	static const struct net_in_addr addr;

	return &addr;
}

const struct net_in_addr *net_ipv4_broadcast_address(void)
{
	static const struct net_in_addr addr = { { { 255, 255, 255, 255 } } };

	return &addr;
}

/* IPv6 wildcard and loopback address defined by RFC2553 */
const struct net_in6_addr net_in6addr_any = NET_IN6ADDR_ANY_INIT;
const struct net_in6_addr net_in6addr_loopback = NET_IN6ADDR_LOOPBACK_INIT;

const struct net_in6_addr *net_ipv6_unspecified_address(void)
{
	return &net_in6addr_any;
}
