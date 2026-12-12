/*
 * SPDX-FileCopyrightText: Copyright (c) 2017 Linaro Limited
 * SPDX-FileCopyrightText: Copyright (c) 2019 Intel Corporation
 * SPDX-FileCopyrightText: Copyright (c) 2024 Embeint Inc
 * SPDX-FileCopyrightText: Copyright (c) 2025 Lothar Felten
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_sntp, CONFIG_SNTP_LOG_LEVEL);

#include <zephyr/net/sntp.h>
#include <zephyr/net/net_log.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/util.h>
#include "sntp_pkt.h"
#include <limits.h>

void sntp_pkt_dump(struct sntp_pkt *pkt)
{
	if (!pkt) {
		return;
	}

	NET_DBG("li               %x", pkt->li);
	NET_DBG("vn               %x", pkt->vn);
	NET_DBG("mode             %x", pkt->mode);
	NET_DBG("stratum:         %x", pkt->stratum);
	NET_DBG("poll:            %x", pkt->poll);
	NET_DBG("precision:       %x", pkt->precision);
	NET_DBG("root_delay:      %x", net_ntohl(pkt->root_delay));
	NET_DBG("root_dispersion: %x", net_ntohl(pkt->root_dispersion));
	NET_DBG("ref_id:          %x", net_ntohl(pkt->ref_id));
	NET_DBG("ref_tm_s:        %x", net_ntohl(pkt->ref_tm_s));
	NET_DBG("ref_tm_f:        %x", net_ntohl(pkt->ref_tm_f));
	NET_DBG("orig_tm_s:       %x", net_ntohl(pkt->orig_tm_s));
	NET_DBG("orig_tm_f:       %x", net_ntohl(pkt->orig_tm_f));
	NET_DBG("rx_tm_s:         %x", net_ntohl(pkt->rx_tm_s));
	NET_DBG("rx_tm_f:         %x", net_ntohl(pkt->rx_tm_f));
	NET_DBG("tx_tm_s:         %x", net_ntohl(pkt->tx_tm_s));
	NET_DBG("tx_tm_f:         %x", net_ntohl(pkt->tx_tm_f));
}

static int64_t q32_32_s_to_ll_us(uint32_t t_s, uint32_t t_f)
{
	return (uint64_t)t_s * USEC_PER_SEC + (((uint64_t)t_f * (uint64_t)USEC_PER_SEC) >> 32);
}

/* The delay and the uncertainty are computed from timestamps the server
 * chose, so the result can land outside the range of the unsigned field it
 * is reported in. A negative one means the server's timestamps disagree
 * with what the client measured, which a coarse system clock produces for
 * an honest server too, so clamp rather than reject the response.
 */
static uint32_t clamp_us_to_u32(int64_t us)
{
	return (uint32_t)CLAMP(us, 0, UINT32_MAX);
}

#if defined(CONFIG_SNTP_UNCERTAINTY)
static int64_t q16_16_s_to_ll_us(uint32_t t)
{
	return (int64_t)(t >> 16) * (int64_t)USEC_PER_SEC +
	       (((int64_t)(t & 0xFFFF) * (int64_t)USEC_PER_SEC) >> 16);
}
#endif

static int32_t parse_response(uint8_t *data, uint16_t len, const struct sntp_ctx *ctx,
			      struct sntp_time *res)
{
	const struct sntp_time *expected_orig_ts = &ctx->expected_orig_ts;
	struct sntp_pkt *pkt = (struct sntp_pkt *)data;
	int64_t client_rx_ticks;
	int64_t server_rx_us;
	int64_t server_tx_us;
	int64_t rtt_us;
	uint32_t ts;

	sntp_pkt_dump(pkt);

	if (net_ntohl(pkt->orig_tm_s) != expected_orig_ts->seconds ||
	    net_ntohl(pkt->orig_tm_f) != expected_orig_ts->fraction) {
		NET_DBG("Mismatch originate timestamp: %d.%09d, expect: %llu.%09u",
			net_ntohl(pkt->orig_tm_s), net_ntohl(pkt->orig_tm_f),
			expected_orig_ts->seconds,
			expected_orig_ts->fraction);
		return -ERANGE;
	}

	if (pkt->mode != SNTP_MODE_SERVER) {
		/* For unicast and manycast, server should return 4.
		 * For broadcast (which is not supported now), server should
		 * return 5.
		 */
		NET_DBG("Unexpected mode: %d", pkt->mode);
		return -EINVAL;
	}

	if (pkt->stratum == SNTP_STRATUM_KOD) {
		NET_DBG("kiss-o'-death stratum");
		return -EBUSY;
	}

	if (net_ntohl(pkt->tx_tm_s) == 0 && net_ntohl(pkt->tx_tm_f) == 0) {
		NET_DBG("zero transmit timestamp");
		return -EINVAL;
	}

	client_rx_ticks = k_uptime_ticks();

	/* Compute total round trip time from the monotonic clock, so that changes
	 * to the realtime clock while the request is in flight do not corrupt it.
	 */
	rtt_us = k_ticks_to_us_near64(client_rx_ticks - ctx->tx_uptime_ticks);

	server_rx_us = q32_32_s_to_ll_us(net_ntohl(pkt->rx_tm_s), net_ntohl(pkt->rx_tm_f));
	server_tx_us = q32_32_s_to_ll_us(net_ntohl(pkt->tx_tm_s), net_ntohl(pkt->tx_tm_f));

	if (server_rx_us > server_tx_us) {
		NET_DBG("Invalid timestamps from SNTP server");
		return -EINVAL;
	}

	/* Compute single sided path delay (assumes symmetrical packet delay) */
	res->rsp_delay_us = clamp_us_to_u32((rtt_us - (server_tx_us - server_rx_us)) / 2);

#if defined(CONFIG_SNTP_UNCERTAINTY)
	struct timespec client_rx_ts;
	int64_t client_tx_us;
	int64_t client_rx_us;
	int64_t result_us;
	int ret;

	/* The clock offset is relative to the realtime clock. Derive the client
	 * transmit time from the receive time, putting both client timestamps on
	 * the current realtime timeline.
	 */
	ret = sys_clock_gettime(SYS_CLOCK_REALTIME, &client_rx_ts);
	if (ret < 0) {
		return ret;
	}
	client_rx_us = (USEC_PER_SEC * (int64_t)(client_rx_ts.tv_sec + OFFSET_1970_JAN_1)) +
		       (client_rx_ts.tv_nsec / NSEC_PER_USEC);
	client_tx_us = client_rx_us - rtt_us;

	int64_t d_us = (client_rx_us - client_tx_us) - (server_tx_us - server_rx_us);
	int64_t clk_offset_us = ((server_rx_us - client_tx_us) + (server_tx_us - client_rx_us)) / 2;
	int64_t root_dispersion_us = q16_16_s_to_ll_us(net_ntohl(pkt->root_dispersion));
	int64_t root_delay_us = q16_16_s_to_ll_us(net_ntohl(pkt->root_delay));
	uint32_t precision_us;

	/* precision is a shift count on a 32-bit value; below -31 the
	 * shift is undefined, and the expression already saturates to 0 us.
	 */
	if (pkt->precision < -31 || pkt->precision > 10) {
		NET_DBG("SNTP packet precision out of range: %d", pkt->precision);
		return -EINVAL;
	}

	if (pkt->precision <= 0) {
		precision_us = (uint32_t)(USEC_PER_SEC + USEC_PER_SEC / 2) >> -pkt->precision;
	} else {
		precision_us = (uint32_t)(USEC_PER_SEC + USEC_PER_SEC / 2) << pkt->precision;
	}

	res->uptime_us = client_rx_us;
	result_us = client_rx_us + clk_offset_us;
	res->seconds = result_us / USEC_PER_SEC;
	/* Fractional seconds are in NTP format (units of 2^-32 seconds) */
	res->fraction = (uint32_t)(((uint64_t)(result_us % USEC_PER_SEC) << 32) / USEC_PER_SEC);
	res->uncertainty_us =
		clamp_us_to_u32((d_us + root_delay_us + precision_us) / 2 + root_dispersion_us);
#else
	res->fraction = net_ntohl(pkt->tx_tm_f);
	res->seconds = net_ntohl(pkt->tx_tm_s);
#endif
	ts = net_ntohl(pkt->tx_tm_s);

	/* Check if most significant bit is set */
	if (ts & 0x80000000) {
		/* UTC time is reckoned from 0h 0m 0s UTC
		 * on 1 January 1900.
		 */
		if (ts >= OFFSET_1970_JAN_1) {
			res->seconds -= OFFSET_1970_JAN_1;
		} else {
			return -EINVAL;
		}
	} else {
		/* UTC time is reckoned from 6h 28m 16s UTC
		 * on 7 February 2036.
		 */
		res->seconds += 0x100000000ULL - OFFSET_1970_JAN_1;
	}

	return 0;
}

int sntp_init(struct sntp_ctx *ctx, const struct net_sockaddr *addr, net_socklen_t addr_len)
{
	int ret;

	if (!ctx || !addr) {
		return -EFAULT;
	}

	memset(ctx, 0, sizeof(struct sntp_ctx));

	ctx->sock.fd = zsock_socket(addr->sa_family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	if (ctx->sock.fd < 0) {
		NET_ERR("Failed to create UDP socket %d", errno);
		return -errno;
	}

	ret = zsock_connect(ctx->sock.fd, addr, addr_len);
	if (ret < 0) {
		(void)zsock_close(ctx->sock.fd);
		NET_ERR("Cannot connect to UDP remote : %d", errno);
		return -errno;
	}

	ctx->sock.fds[ctx->sock.nfds].fd = ctx->sock.fd;
	ctx->sock.fds[ctx->sock.nfds].events = ZSOCK_POLLIN;
	ctx->sock.nfds++;

	return 0;
}

static int sntp_query_send(struct sntp_ctx *ctx)
{
	struct sntp_pkt tx_pkt = { 0 };
	struct timespec ts;
	int ret;

	ret = sys_clock_gettime(SYS_CLOCK_REALTIME, &ts);
	if (ret < 0) {
		return ret;
	}
	ctx->tx_uptime_ticks = k_uptime_ticks();

	/* prepare request pkt */
	tx_pkt.li = 0;
	tx_pkt.vn = SNTP_VERSION_NUMBER;
	tx_pkt.mode = SNTP_MODE_CLIENT;
	ctx->expected_orig_ts.seconds = (uint32_t)(ts.tv_sec + OFFSET_1970_JAN_1);
	ctx->expected_orig_ts.fraction =
		(uint32_t)((uint64_t)ts.tv_nsec * UINT32_MAX / NSEC_PER_SEC);
	tx_pkt.tx_tm_s = net_htonl(ctx->expected_orig_ts.seconds);
	tx_pkt.tx_tm_f = net_htonl(ctx->expected_orig_ts.fraction);

	return zsock_send(ctx->sock.fd, (uint8_t *)&tx_pkt, sizeof(tx_pkt), 0);
}

int sntp_query(struct sntp_ctx *ctx, uint32_t timeout, struct sntp_time *ts)
{
	int ret = 0;

	if (!ctx || !ts) {
		return -EFAULT;
	}

	ret = sntp_query_send(ctx);
	if (ret < 0) {
		NET_ERR("Failed to send over UDP socket %d", ret);
		return ret;
	}

	return sntp_recv_response(ctx, timeout, ts);
}

int sntp_recv_response(struct sntp_ctx *ctx, uint32_t timeout,
			      struct sntp_time *ts)
{
	struct sntp_pkt buf = { 0 };
	int status;
	int rcvd;

	status = zsock_poll(ctx->sock.fds, ctx->sock.nfds, timeout);
	if (status < 0) {
		NET_ERR("Error in poll:%d", errno);
		return -errno;
	}

	if (status == 0) {
		return -ETIMEDOUT;
	}

	rcvd = zsock_recv(ctx->sock.fd, (uint8_t *)&buf, sizeof(buf), 0);
	if (rcvd < 0) {
		return -errno;
	}

	if (rcvd != sizeof(struct sntp_pkt)) {
		return -EMSGSIZE;
	}

	status = parse_response((uint8_t *)&buf, sizeof(buf), ctx, ts);
	return status;
}

void sntp_close(struct sntp_ctx *ctx)
{
	if (ctx) {
		(void)zsock_close(ctx->sock.fd);
	}
}

#ifdef CONFIG_NET_SOCKETS_SERVICE

int sntp_init_async(struct sntp_ctx *ctx, const struct net_sockaddr *addr, net_socklen_t addr_len,
		    const struct net_socket_service_desc *service)
{
	int ret;

	/* Validate service pointer */
	if (service == NULL) {
		return -EFAULT;
	}
	/* Standard init */
	ret = sntp_init(ctx, addr, addr_len);
	if (ret < 0) {
		return ret;
	}
	/* Attach socket to socket service */
	ret = net_socket_service_register(service, ctx->sock.fds, ctx->sock.nfds, ctx);
	if (ret < 0) {
		NET_ERR("Failed to register socket %d", ret);
		/* Cleanup init on register failure*/
		sntp_close(ctx);
	}
	return ret;
}

int sntp_send_async(struct sntp_ctx *ctx)
{
	int ret = 0;

	if (!ctx) {
		return -EFAULT;
	}

	ret = sntp_query_send(ctx);
	if (ret < 0) {
		NET_ERR("Failed to send over UDP socket %d", ret);
		return ret;
	}
	return 0;
}

int sntp_read_async(struct net_socket_service_event *event, struct sntp_time *ts)
{
	struct sntp_ctx *ctx = event->user_data;
	struct sntp_pkt buf = {0};
	int rcvd;

	rcvd = zsock_recv(ctx->sock.fd, (uint8_t *)&buf, sizeof(buf), 0);
	if (rcvd < 0) {
		return -errno;
	}

	if (rcvd != sizeof(struct sntp_pkt)) {
		return -EMSGSIZE;
	}

	return parse_response((uint8_t *)&buf, sizeof(buf), ctx, ts);
}

void sntp_close_async(const struct net_socket_service_desc *service)
{
	/* Detach socket from socket service with automatic close */
	net_socket_service_close(service);
}

#endif /* CONFIG_NET_SOCKETS_SERVICE */
