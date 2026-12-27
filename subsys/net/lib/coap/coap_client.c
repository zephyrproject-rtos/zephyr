/*
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* Required for strnlen() */

#include <string.h>
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_coap, CONFIG_COAP_LOG_LEVEL);

#include <zephyr/net/socket.h>
#include <zephyr/zvfs/eventfd.h>

#include <zephyr/net/coap.h>
#include <zephyr/net/coap_client.h>
#include <zephyr/sys/byteorder.h>

#include "coap_client_internal.h"

#define COAP_VERSION 1
#define COAP_SEPARATE_TIMEOUT 6000
#define COAP_PERIODIC_TIMEOUT 500
#define COAP_EXCHANGE_LIFETIME_FACTOR 3
#define BLOCK1_OPTION_SIZE 4
#define PAYLOAD_MARKER_SIZE 1

static K_MUTEX_DEFINE(coap_client_mutex);
static struct coap_client *clients[CONFIG_COAP_CLIENT_MAX_INSTANCES];
static int num_clients;
static K_SEM_DEFINE(coap_client_recv_sem, 0, 1);

/* Wakeup channel for the recv thread's poll(). Writing the eventfd interrupts a
 * blocked poll() immediately (instead of waiting up to COAP_PERIODIC_TIMEOUT for
 * the timeout) so the recv loop rebuilds fds[] from current client state. Two
 * callers use it:
 *   - coap_client_schedule_poll() writes it when a request is submitted, so a
 *     response on a newly-added or changed (e.g. reconnected) socket is polled
 *     without waiting for the periodic timeout.
 *   - coap_client_cancel_requests() writes it and then waits on the ack sem
 *     until the recv thread has cycled past poll(), so no poll() references a
 *     cancelled request when cancel returns. The cancel mutex serialises
 *     waiters; the tid lets a cancel issued from the recv thread (a response
 *     callback) skip the self-wait.
 * handle_poll() drains the eventfd on each wakeup and gives the ack sem; a
 * schedule-driven wakeup therefore also pulses the ack sem, which is harmless
 * because coap_client_wait_for_recv_cycle() resets it under the cancel mutex
 * before waiting.
 */
static int coap_client_recv_fd = -1;
static k_tid_t coap_client_recv_tid;
static K_SEM_DEFINE(coap_client_cancel_ack_sem, 0, 1);
static K_MUTEX_DEFINE(coap_client_cancel_mutex);

static bool timeout_expired(const struct coap_client_internal_request *internal_req);
static void cancel_requests_with(struct coap_client *client, int error);
static int recv_response(struct coap_client *client, struct net_sockaddr *addr,
			 net_socklen_t *addrlen, struct coap_packet *response, bool *truncated);
static int handle_response(struct coap_client *client, const struct net_sockaddr *addr,
			   net_socklen_t addrlen, const struct coap_packet *response,
			   bool response_truncated);
static struct coap_client_internal_request *get_request_with_mid(struct coap_client *client,
								 uint16_t mid,
								 const struct net_sockaddr *from);

static int send_request(int sock, const void *buf, size_t len, int flags,
			const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	int ret;

	LOG_HEXDUMP_DBG(buf, len, "Send CoAP Request:");
	if (addrlen == 0) {
		ret = zsock_sendto(sock, buf, len, flags, NULL, 0);
	} else {
		ret = zsock_sendto(sock, buf, len, flags, dest_addr, addrlen);
	}

	return ret >= 0 ? ret : -errno;
}

static int receive(int sock, void *buf, size_t max_len, int flags,
		   struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	ssize_t err;

	if (*addrlen == 0) {
		err = zsock_recvfrom(sock, buf, max_len, flags, NULL, NULL);
	} else {
		err = zsock_recvfrom(sock, buf, max_len, flags, src_addr, addrlen);
	}
	if (err > 0) {
		LOG_HEXDUMP_DBG(buf, err, "Receive CoAP Response:");
	}
	return err >= 0 ? err : -errno;
}

/** Reset all fields to zero.
 * Use when a new request is filled in.
 */
static void reset_internal_request(struct coap_client_internal_request *request)
{
	*request = (struct coap_client_internal_request){
		.echo_challenge_id = -1,
		.last_observe_seq = -1,
	};
}

/** Release a request structure.
 * Use when a request is no longer needed, but we might still receive
 * responses for it, which must be handled.
 */
static void release_internal_request(struct coap_client_internal_request *request)
{
	request->request_ongoing = false;
	request->pending.timeout = 0;
	request->unreported_error = 0;
}

/* RFC 9175, section 2.3: an Echo option value is only sent to the endpoint it
 * came from. The endpoint of a request is its socket and its address, or the
 * socket alone for a request without address on a connected socket.
 */
static bool kept_echo_is_for(const struct coap_client *client, int sock,
			     const struct coap_client_internal_request *internal_req)
{
	if (!client->echo.pending || client->echo.fd != sock ||
	    client->echo.addrlen != internal_req->addrlen) {
		return false;
	}

	return internal_req->addrlen == 0U ||
	       net_sockaddr_cmp((const struct net_sockaddr *)&client->echo.addr,
				(const struct net_sockaddr *)&internal_req->addr);
}

/* Add the Echo option value kept for the endpoint of this request, if there
 * is one, to the request. The value is sent once.
 */
static int append_kept_echo(struct coap_client *client, int sock,
			    struct coap_client_internal_request *internal_req)
{
	int ret;

	if (!kept_echo_is_for(client, sock, internal_req)) {
		return 0;
	}

	ret = coap_packet_append_option(&internal_req->request, COAP_OPTION_ECHO,
					client->echo.option.value, client->echo.option.len);
	if (ret < 0) {
		return ret;
	}

	client->echo.pending = false;

	return 0;
}

/* Whether the request went to a multicast address, which does not take
 * CONFIG_COAP_CLIENT_MULTICAST.
 */
static bool sent_to_group(const struct coap_client_internal_request *internal_req)
{
	if (internal_req->addrlen == 0U) {
		return false;
	}

	if (internal_req->addr.ss_family == NET_AF_INET) {
		return net_ipv4_is_addr_mcast(&net_sin(net_sad(&internal_req->addr))->sin_addr);
	}

	if (internal_req->addr.ss_family == NET_AF_INET6) {
		return net_ipv6_is_addr_mcast(&net_sin6(net_sad(&internal_req->addr))->sin6_addr);
	}

	return false;
}

/* Forget the responses received so far. The client lock is held, or the
 * client not registered yet.
 */
static void dedup_cache_clear(struct coap_client *client)
{
#if CONFIG_COAP_CLIENT_DEDUP_CACHE_SIZE > 0
	(void)memset(client->dedup_cache, 0, sizeof(client->dedup_cache));
	client->dedup_next = 0U;
#else
	ARG_UNUSED(client);
#endif
}

static void coap_client_schedule_poll(struct coap_client *client, int sock,
				     struct coap_client_request *req,
				     struct coap_client_internal_request *internal_req)
{
	if (client->fd != sock) {
		/* Another socket is taken for another endpoint, towards which
		 * the peer numbers its messages anew.
		 */
		dedup_cache_clear(client);
	}

	client->fd = sock;
	memcpy(&internal_req->coap_request, req, sizeof(struct coap_client_request));
	internal_req->request_ongoing = true;

	k_sem_give(&coap_client_recv_sem);

	/* If the recv thread is already in poll() it holds a stale snapshot of
	 * client->fd. Wake it so it rebuilds fds[] with the (possibly new) fd
	 * before blocking again. Without this, a response on a new socket after
	 * reconnect is invisible to poll() until the timeout fires.
	 */
	if (coap_client_recv_fd >= 0) {
		(void)zvfs_eventfd_write(coap_client_recv_fd, 1);
	}
}

static bool exchange_lifetime_exceeded(const struct coap_client_internal_request *internal_req)
{
	int64_t time_since_t0, exchange_lifetime;

	if (coap_header_get_type(&internal_req->request) == COAP_TYPE_NON_CON) {
		return true;
	}

	if (internal_req->pending.t0 == 0) {
		return true;
	}

	time_since_t0 = k_uptime_get() - internal_req->pending.t0;
	exchange_lifetime =
		(internal_req->pending.params.ack_timeout * COAP_EXCHANGE_LIFETIME_FACTOR);

	return time_since_t0 > exchange_lifetime;
}

static bool has_ongoing_request(const struct coap_client *client)
{
	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		if (client->requests[i].request_ongoing == true) {
			return true;
		}
	}

	return false;
}

static bool has_ongoing_exchange(const struct coap_client *client)
{
	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		if (client->requests[i].request_ongoing == true ||
		    !exchange_lifetime_exceeded(&client->requests[i])) {
			return true;
		}
	}

	return false;
}


static struct coap_client_internal_request *get_free_request(struct coap_client *client)
{
	struct coap_client_internal_request *oldest = NULL;

	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		struct coap_client_internal_request *req = &client->requests[i];

		if (req->request_ongoing || atomic_get(&req->in_callback) != 0) {
			continue;
		}

		if (exchange_lifetime_exceeded(req)) {
			return req;
		}

		/* A completed request is only held to recognize a response the
		 * server sends again. If no request is free, the one that started
		 * first gives up that role.
		 */
		if (oldest == NULL || req->pending.t0 < oldest->pending.t0) {
			oldest = req;
		}
	}

	return oldest;
}

static bool has_ongoing_exchanges(void)
{
	for (int i = 0; i < num_clients; i++) {
		if (has_ongoing_exchange(clients[i])) {
			return true;
		}
	}

	return false;
}

static enum coap_block_size coap_client_default_block_size(void)
{
	switch (CONFIG_COAP_CLIENT_BLOCK_SIZE) {
	case 16:
		return COAP_BLOCK_16;
	case 32:
		return COAP_BLOCK_32;
	case 64:
		return COAP_BLOCK_64;
	case 128:
		return COAP_BLOCK_128;
	case 256:
		return COAP_BLOCK_256;
	case 512:
		return COAP_BLOCK_512;
	case 1024:
		return COAP_BLOCK_1024;
	}

	return COAP_BLOCK_256;
}

/* Block size the first request of the exchange asked for, the default if it asked for none */
static enum coap_block_size
coap_client_block2_size(struct coap_client_internal_request *internal_req)
{
	if (internal_req->block2_req_szx >= 0) {
		return internal_req->block2_req_szx;
	}

	return coap_client_default_block_size();
}

static int coap_client_init_request(struct coap_client *client, struct coap_client_request *req,
				    struct coap_client_internal_request *internal_req)
{
	int ret = 0;
	int i;
	bool block2 = internal_req->recv_blockwise;

	memset(internal_req->send_buf, 0, sizeof(internal_req->send_buf));

	uint8_t *token = coap_next_token();

	internal_req->last_id = coap_next_id();
	internal_req->request_tkl = COAP_TOKEN_MAX_LEN & 0xf;
	memcpy(internal_req->request_token, token, internal_req->request_tkl);

	ret = coap_packet_init(&internal_req->request, internal_req->send_buf, MAX_COAP_MSG_LEN,
			       1, req->confirmable ? COAP_TYPE_CON : COAP_TYPE_NON_CON,
			       COAP_TOKEN_MAX_LEN, internal_req->request_token, req->method,
			       internal_req->last_id);

	if (ret < 0) {
		LOG_ERR("Failed to init CoAP message %d", ret);
		goto out;
	}

	ret = coap_packet_set_path(&internal_req->request, req->path);

	if (ret < 0) {
		LOG_ERR("Failed to parse path to options %d", ret);
		goto out;
	}

	/* Add content format option only if there is a payload */
	if (req->payload != NULL || req->payload_cb != NULL) {
		ret = coap_append_option_int(&internal_req->request,
					     COAP_OPTION_CONTENT_FORMAT, req->fmt);

		if (ret < 0) {
			LOG_ERR("Failed to append content format option");
			goto out;
		}
	}

	/* Blockwise receive ongoing, request the current block. The context
	 * position does not tell: it is zero both before any transfer and
	 * after a truncated response, where the retry must carry a block2
	 * option so the server switches to a block-wise response instead of
	 * repeating the truncated one.
	 */
	if (block2) {
		ret = coap_append_block2_option(&internal_req->request,
						&internal_req->recv_blk_ctx);

		if (ret < 0) {
			LOG_ERR("Failed to append block 2 option");
			goto out;
		}
	}

	/* Add extra options if any */
	for (i = 0; i < req->num_options; i++) {
		if (block2 && (req->options[i].code == COAP_OPTION_BLOCK2 ||
			       req->options[i].code == COAP_OPTION_OBSERVE)) {
			/* On Block2 continuation retrievals, drop the application's block2
			 * option, since NUM (and possibly SZX) must be updated based on the
			 * server response, and the Observe option, since RFC 7959 Section 3.4
			 * requires that block retrievals of a notification body do not carry
			 * Observe (only the block-0 notification does).
			 */
			continue;
		}

		ret = coap_packet_append_option(&internal_req->request, req->options[i].code,
						req->options[i].value, req->options[i].len);

		if (ret < 0) {
			LOG_ERR("Failed to append %d option", req->options[i].code);
			goto out;
		}
	}

	if (!block2) {
		ret = coap_client_prepare_block2(&internal_req->request,
						 &internal_req->recv_blk_ctx, &internal_req->offset,
						 req->block2_start_offset, req->block2_size,
						 coap_client_default_block_size(), false,
						 &internal_req->block2_req_szx);
		if (ret < 0) {
			goto out;
		}

		/* RFC 7959, section 2.7: a Block2 transfer that follows a Block1 request is
		 * sequential, so it cannot start at an offset.
		 */
		if (internal_req->offset != 0U &&
		    (req->payload != NULL || req->payload_cb != NULL)) {
			ret = -EINVAL;
			goto out;
		}
	}

	if (req->payload != NULL || req->payload_cb != NULL) {
		const uint8_t *payload = NULL;
		bool block_transfer = false;
		uint16_t payload_len;

		/* Block transfer already in progress */
		if (internal_req->send_blk_ctx.total_size > 0) {
			block_transfer = true;
		}

		if (req->payload_cb != NULL) {
			size_t offset = 0;
			size_t block_size = internal_req->send_blk_ctx.total_size > 0 ?
				coap_block_size_to_bytes(internal_req->send_blk_ctx.block_size) :
				CONFIG_COAP_CLIENT_BLOCK_SIZE;
			size_t len = block_size;
			bool last_block;

			if (block_transfer) {
				offset = internal_req->send_blk_ctx.current;
			}

			ret = req->payload_cb(offset, &payload, &len, &last_block,
					      req->user_data);
			if (ret < 0) {
				LOG_ERR("Payload callback reported error, %d", ret);
				goto out;
			}

			if (len > block_size || (len < block_size && !last_block)) {
				LOG_ERR("Invalid payload size");
				ret = -EINVAL;
				goto out;
			}

			if (payload == NULL) {
				LOG_ERR("No payload provided");
				ret = -EINVAL;
				goto out;
			}

			payload_len = len;

			if (block_transfer && last_block) {
				/* If block transfer was used and it's a final
				 * block, adjust the total size value.
				 */
				internal_req->send_blk_ctx.total_size =
					internal_req->send_blk_ctx.current + len;
			}

			if (!last_block) {
				/* Expecting more blocks, enable block transfer.
				 * Total length is yet unknown at this point,
				 * so use SIZE_MAX for now.
				 */
				block_transfer = true;
				req->len = SIZE_MAX;
			}
		} else {
			payload = req->payload;
			payload_len = req->len;

			if (block_transfer) {
				/* Block transfer already in progress, adjust
				 * payload pointer and length.
				 */
				uint16_t block_in_bytes = coap_block_size_to_bytes(
						internal_req->send_blk_ctx.block_size);

				payload_len = internal_req->send_blk_ctx.total_size -
					internal_req->send_blk_ctx.current;
				if (payload_len > block_in_bytes) {
					payload_len = block_in_bytes;
				}

				payload = req->payload + internal_req->send_blk_ctx.current;
			} else if (req->len > CONFIG_COAP_CLIENT_MESSAGE_SIZE) {
				/* Otherwise, if payload won't fit, initialize
				 * block transfer.
				 */
				block_transfer = true;
				payload_len = CONFIG_COAP_CLIENT_BLOCK_SIZE;
			}
		}

		/* Blockwise send ongoing, add block1 */
		if (block_transfer) {
			if (internal_req->send_blk_ctx.total_size == 0) {
				coap_block_transfer_init(&internal_req->send_blk_ctx,
							 coap_client_default_block_size(),
							 req->len);
				/* Generate request tag */
				uint8_t *tag = coap_next_token();

				memcpy(internal_req->request_tag, tag, COAP_TOKEN_MAX_LEN);
			}

			ret = coap_append_block1_option(&internal_req->request,
							&internal_req->send_blk_ctx);

			if (ret < 0) {
				LOG_ERR("Failed to append block1 option");
				goto out;
			}

			ret = coap_packet_append_option(&internal_req->request,
				COAP_OPTION_REQUEST_TAG, internal_req->request_tag,
				COAP_TOKEN_MAX_LEN);

			if (ret < 0) {
				LOG_ERR("Failed to append request tag option");
				goto out;
			}
		}

		ret = coap_packet_append_payload_marker(&internal_req->request);

		if (ret < 0) {
			LOG_ERR("Failed to append payload marker to CoAP message");
			goto out;
		}

		ret = coap_packet_append_payload(&internal_req->request, payload,
						 payload_len);

		if (ret < 0) {
			LOG_ERR("Failed to append payload to CoAP message");
			goto out;
		}

		if (internal_req->send_blk_ctx.total_size > 0) {
			coap_next_block(&internal_req->request, &internal_req->send_blk_ctx);
		}
	}

	/* Snapshot the registration token of an observe request. Block retrievals
	 * overwrite request_token with fresh tokens, so the registration token is kept
	 * separately for matching server-pushed notifications and for deregister.
	 */
	if (coap_request_is_observe(&internal_req->request)) {
		memcpy(internal_req->observe_token, internal_req->request_token,
		       internal_req->request_tkl);
		internal_req->observe_tkl = internal_req->request_tkl;
	}
out:
	return ret;
}

int coap_client_req(struct coap_client *client, int sock, const struct net_sockaddr *addr,
		    struct coap_client_request *req, struct coap_transmission_parameters *params)
{
	int ret;
	struct coap_client_internal_request *internal_req;
	size_t pathlen;

	if (client == NULL || sock < 0 || req == NULL || req->num_options > MAX_EXTRA_OPTIONS) {
		return -EINVAL;
	}

	pathlen = strnlen(req->path, MAX_PATH_SIZE);

	if (pathlen == 0 || pathlen == MAX_PATH_SIZE) {
		return -EINVAL;
	}

	k_mutex_lock(&client->lock, K_FOREVER);

	internal_req = get_free_request(client);

	if (internal_req == NULL) {
		LOG_DBG("No more free requests");
		ret = -EAGAIN;
		goto out;
	}

	/* Don't allow changing to a different socket if there is already request ongoing. */
	if (client->fd != sock && has_ongoing_request(client)) {
		ret = -EALREADY;
		goto out;
	}

	reset_internal_request(internal_req);

	if (addr != NULL) {
		switch (addr->sa_family) {
		case NET_AF_INET:
			internal_req->addrlen = sizeof(struct net_sockaddr_in);
#if defined(CONFIG_COAP_CLIENT_MULTICAST)
			internal_req->is_mcast = net_ipv4_is_addr_mcast(&net_sin(addr)->sin_addr);
#endif
			break;
		case NET_AF_INET6:
			internal_req->addrlen = sizeof(struct net_sockaddr_in6);
#if defined(CONFIG_COAP_CLIENT_MULTICAST)
			internal_req->is_mcast = net_ipv6_is_addr_mcast(&net_sin6(addr)->sin6_addr);
#endif
			break;
		default:
			ret = -ENOTSUP;
			goto release;
		}

		ret = net_sockaddr_copy(&internal_req->addr, addr);
		if (ret < 0) {
			ret = -ENOTSUP;
			goto release;
		}
	}

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
	if (internal_req->is_mcast) {
		if (req->confirmable) {
			LOG_ERR("Multicast requests must be non-confirmable");
			ret = -EINVAL;
			goto release;
		}

		internal_req->mcast_timeout = sys_timepoint_calc(K_MSEC(req->multicast_timeout_ms));
	} else {
		if (req->multicast_timeout_ms > 0) {
			LOG_ERR("Multicast timeout not supported for unicast");
			ret = -EINVAL;
			goto release;
		}
	}
#endif

	ret = coap_client_init_request(client, req, internal_req);
	if (ret < 0) {
		LOG_ERR("Failed to initialize coap request");
		goto release;
	}

	ret = append_kept_echo(client, sock, internal_req);
	if (ret < 0) {
		LOG_ERR("Failed to append echo option");
		goto release;
	}

	coap_client_schedule_poll(client, sock, req, internal_req);

	ret = coap_pending_init(&internal_req->pending, &internal_req->request,
				net_sad(&internal_req->addr), params);

	if (ret < 0) {
		LOG_ERR("Failed to initialize pending struct");
		goto release;
	}

	/* Non-Confirmable messages are not retried, but we still track the lifetime as
	 * replies are acceptable.
	 */
	if (coap_header_get_type(&internal_req->request) == COAP_TYPE_NON_CON) {
		internal_req->pending.retries = 0;
	}
	coap_pending_cycle(&internal_req->pending);
	internal_req->is_observe = coap_request_is_observe(&internal_req->request);

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
	if (internal_req->is_observe && internal_req->is_mcast) {
		LOG_ERR("Multicast requests can't observe");
		ret = -EINVAL;
		goto release;
	}
#endif

	LOG_DBG("Request is_observe %d", internal_req->is_observe);

	ret = send_request(sock, internal_req->request.data, internal_req->request.offset, 0,
			   net_sad(&internal_req->addr), internal_req->addrlen);
	if (ret < 0) {
		ret = -errno;
	}

release:
	if (ret < 0) {
		LOG_ERR("Failed to send request: %d", ret);
		reset_internal_request(internal_req);
	} else {
		/* Do not return the number of bytes sent */
		ret = 0;
	}
out:
	k_mutex_unlock(&client->lock);
	return ret;
}

/* Invoke the user response callback with client->lock RELEASED.
 *
 * An application could hold its own lock while calling coap_client_req() (which
 * takes client->lock), and the response callback could in turn take that same
 * application lock. Holding client->lock across the callback would then be an
 * AB-BA deadlock. The callback never needs client->lock itself, so drop it for
 * the duration and re-acquire afterwards.
 *
 * The in_callback atomic keeps the slot reserved while the lock is dropped:
 * get_free_request() skips in_callback slots and the cancel paths defer
 * releasing them (see cancel_internal_request()), so the request can neither be
 * reused nor reset underneath a running callback.
 *
 * Must be called with client->lock held; returns with it held.
 */
static bool invoke_request_callback(struct coap_client *client,
				    struct coap_client_internal_request *internal_req,
				    const struct coap_client_response_data *resp_data)
{
	if (internal_req->coap_request.cb == NULL) {
		return true;
	}

	if (atomic_set(&internal_req->in_callback, 1)) {
		LOG_DBG("Cannot call the callback; already in it.");
		return false;
	}

	k_mutex_unlock(&client->lock);
	internal_req->coap_request.cb(resp_data, internal_req->coap_request.user_data);
	k_mutex_lock(&client->lock, K_FOREVER);

	atomic_clear(&internal_req->in_callback);
	return true;
}

/* Release a cancelled request, unless its callback is currently running with
 * client->lock dropped (in_callback). In that case leave the slot reserved and
 * only mark it done; invoke_request_callback()'s owner resets it on return,
 * which keeps the slot from being reused mid-callback. Also end its exchange
 * lifetime so handle_poll() stops polling the socket.
 */
static void cancel_internal_request(struct coap_client_internal_request *internal_req)
{
	if (atomic_get(&internal_req->in_callback)) {
		internal_req->request_ongoing = false;
		internal_req->pending.t0 = 0;
	} else {
		reset_internal_request(internal_req);
	}
}

static bool report_callback_error(struct coap_client *client,
				  struct coap_client_internal_request *internal_req, int error_code)
{
	const struct coap_client_response_data resp_data = {
		.result_code = error_code,
		.last_block = true,
	};

	return invoke_request_callback(client, internal_req, &resp_data);
}

/* Deliver an error/cancellation callback now, or, if a response callback for
 * this request is already running on the recv thread with client->lock dropped,
 * record it so the recv thread delivers it when that callback returns (see
 * handle_response()). A request cancelled from within its own callback (same
 * thread) records nothing: re-entrant delivery is intentionally suppressed.
 */
static void report_or_defer_error(struct coap_client *client,
				  struct coap_client_internal_request *internal_req, int error_code)
{
	if (!report_callback_error(client, internal_req, error_code) &&
	    k_current_get() != coap_client_recv_tid) {
		internal_req->unreported_error = error_code;
	}
}

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
static void report_multicast_complete(struct coap_client *client,
				      struct coap_client_internal_request *internal_req)
{
	const struct coap_client_response_data resp_data = {
		.source = NULL,
	};

	invoke_request_callback(client, internal_req, &resp_data);
}
#endif

static bool timeout_expired(const struct coap_client_internal_request *internal_req)
{
	if (!internal_req->request_ongoing) {
		return false;
	}

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
	if (internal_req->is_mcast) {
		return sys_timepoint_expired(internal_req->mcast_timeout);
	}
#endif

	if (internal_req->pending.timeout == 0) {
		return false;
	}

	return internal_req->pending.timeout <= (k_uptime_get() - internal_req->pending.t0);
}

static int resend_request(struct coap_client *client,
			  struct coap_client_internal_request *internal_req)
{
	int ret = 0;

	/* Copy the pending structure if we need to restore it */
	struct coap_pending tmp = internal_req->pending;

	if (internal_req->request_ongoing &&
	    internal_req->pending.timeout != 0 &&
	    coap_pending_cycle(&internal_req->pending)) {
		LOG_ERR("Timeout, retrying send");

		ret = send_request(
			client->fd, internal_req->request.data, internal_req->request.offset, 0,
			net_sad(&internal_req->addr), internal_req->addrlen);
		if (ret > 0) {
			ret = 0;
		} else if (ret == -EAGAIN) {
			/* Restore the pending structure, retry later */
			internal_req->pending = tmp;
			/* Not a fatal socket error, will trigger a retry */
			ret = 0;
		} else {
			LOG_ERR("Failed to resend request, %d", ret);
		}
	} else {
		LOG_ERR("Timeout, no more retries left");
		ret = -ETIMEDOUT;
	}

	return ret;
}

static void coap_client_resend_handler(struct coap_client *client)
{
	int ret = 0;

	k_mutex_lock(&client->lock, K_FOREVER);

	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		struct coap_client_internal_request *internal_req = &client->requests[i];

		if (timeout_expired(internal_req)) {
#if defined(CONFIG_COAP_CLIENT_MULTICAST)
			if (internal_req->is_mcast) {
				report_multicast_complete(client, internal_req);
				release_internal_request(internal_req);
				continue;
			}
#endif

			if (!internal_req->coap_request.confirmable) {
				release_internal_request(internal_req);
				continue;
			}

			ret = resend_request(client, internal_req);
			if (ret < 0) {
				report_callback_error(client, internal_req, ret);
				release_internal_request(internal_req);
			}
		}
	}

	k_mutex_unlock(&client->lock);
}

static struct coap_client *get_client(int sock)
{
	for (int i = 0; i < num_clients; i++) {
		if (clients[i]->fd == sock) {
			return clients[i];
		}
	}

	return NULL;
}

static int get_next_timeout(void)
{
	int64_t now = k_uptime_get();
	int64_t min_timeout = COAP_PERIODIC_TIMEOUT;

	for (int i = 0; i < num_clients; i++) {
		for (int j = 0; j < CONFIG_COAP_CLIENT_MAX_REQUESTS; j++) {
			struct coap_client_internal_request *req = &clients[i]->requests[j];

			if (!req->request_ongoing || req->pending.timeout == 0) {
				continue;
			}

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
			if (req->is_mcast) {
				continue;
			}
#endif

			int64_t remaining = (req->pending.t0 + req->pending.timeout) - now;

			if (remaining <= 0) {
				/* Fire immediately */
				return 0;
			}

			min_timeout = MIN(min_timeout, remaining);
		}
	}

	return (int)min_timeout;
}

static int handle_poll(void)
{
	int ret = 0;

	/* +1 for the cancel-wakeup eventfd, kept at index 0. */
	struct zsock_pollfd fds[CONFIG_COAP_CLIENT_MAX_INSTANCES + 1] = {0};
	int nfds = 0;
	int event_idx = -1;
	int timeout = 0;

	if (coap_client_recv_fd >= 0) {
		fds[nfds].fd = coap_client_recv_fd;
		fds[nfds].events = ZSOCK_POLLIN;
		event_idx = nfds;
		nfds++;
	}

	for (int i = 0; i < num_clients; i++) {
		if (!has_ongoing_exchange(clients[i])) {
			continue;
		}
		fds[nfds].fd = clients[i]->fd;
		fds[nfds].events = ZSOCK_POLLIN;
		fds[nfds].revents = 0;
		nfds++;
	}

	/* Block only when there is a client socket to watch. If the set holds
	 * just the cancel-wakeup eventfd (event_idx + 1 == nfds, e.g. after a
	 * cancel left no ongoing exchanges), keep the timeout at 0: drain a
	 * pending wakeup and let the recv loop fall through to wait on the
	 * semaphore, where a new request wakes it immediately rather than after
	 * the periodic timeout.
	 */
	if (nfds > event_idx + 1) {
		timeout = get_next_timeout();
	}

	ret = zsock_poll(fds, nfds, timeout);

	if (ret < 0) {
		ret = -errno;
		LOG_ERR("Error in poll:%d", ret);
		return ret;
	}

	/* Drain wakeup eventfd and release any cancel waiting on this poll cycle to complete. */
	if (event_idx >= 0 && (fds[event_idx].revents & ZSOCK_POLLIN)) {
		zvfs_eventfd_t value;

		(void)zvfs_eventfd_read(coap_client_recv_fd, &value);
		k_sem_give(&coap_client_cancel_ack_sem);
	}

	for (int i = 0; i < nfds; i++) {
		struct coap_client *client;
		struct net_sockaddr_storage addr = {0};
		net_socklen_t addrlen = sizeof(addr);

		if (i == event_idx) {
			continue;
		}

		client = get_client(fds[i].fd);
		if (!client) {
			LOG_ERR("No client found for socket %d", fds[i].fd);
			continue;
		}

		if (fds[i].revents & ZSOCK_POLLIN) {
			struct coap_packet response;
			bool response_truncated = false;

			ret = recv_response(client, net_sad(&addr), &addrlen, &response,
					    &response_truncated);
			if (ret < 0) {
				if (ret == -EAGAIN) {
					continue;
				}
				if (ret == -EBADMSG || ret == -EILSEQ) {
					/* RFC 7252, sections 4.2 and 4.3: a
					 * malformed message is rejected; it
					 * must not tear down unrelated
					 * exchanges.
					 */
					LOG_WRN("Dropping malformed packet");
					continue;
				}
				LOG_ERR("Error receiving response");
				cancel_requests_with(client, -EIO);
				continue;
			}

			k_mutex_lock(&client->lock, K_FOREVER);
			ret = handle_response(client, net_sad(&addr), addrlen, &response,
					      response_truncated);
			if (ret < 0) {
				LOG_ERR("Error handling response");
			}

			k_mutex_unlock(&client->lock);
		}
		if (fds[i].revents & ZSOCK_POLLERR) {
			LOG_ERR("Error in poll for socket %d", fds[i].fd);
			cancel_requests_with(client, -EIO);
		}
		if (fds[i].revents & ZSOCK_POLLHUP) {
			LOG_ERR("Error in poll: POLLHUP for socket %d", fds[i].fd);
			cancel_requests_with(client, -EIO);
		}
		if (fds[i].revents & ZSOCK_POLLNVAL) {
			LOG_ERR("Error in poll: POLLNVAL - fd %d not open", fds[i].fd);
			cancel_requests_with(client, -EIO);
		}
	}

	/* Handle timeouts independently of poll events */
	for (int i = 0; i < num_clients; i++) {
		coap_client_resend_handler(clients[i]);
	}

	return 0;
}

/* RFC 7252, section 4.2: a Confirmable message with a message format error is
 * rejected with a matching Reset, when its header can be read.
 */
static void reject_malformed(struct coap_client *client, const struct net_sockaddr *addr,
			     net_socklen_t addrlen, size_t len)
{
	const uint8_t *buf = client->recv_buf;
	uint8_t rst_buf[COAP_FIXED_HEADER_SIZE];
	struct coap_packet rst;

	if (len < COAP_FIXED_HEADER_SIZE || (buf[0] >> 6) != COAP_VERSION_1 ||
	    ((buf[0] >> 4) & 0x3) != COAP_TYPE_CON) {
		return;
	}

	if (coap_packet_init(&rst, rst_buf, sizeof(rst_buf), COAP_VERSION_1, COAP_TYPE_RESET, 0,
			     NULL, COAP_CODE_EMPTY, ((uint16_t)buf[2] << 8) | buf[3]) < 0) {
		return;
	}

	(void)send_request(client->fd, rst.data, rst.offset, 0, addr,
			   (addr->sa_family != NET_AF_UNSPEC) ? addrlen : 0);
}

static int recv_response(struct coap_client *client, struct net_sockaddr *addr,
			 net_socklen_t *addrlen, struct coap_packet *response, bool *truncated)
{
	int total_len;
	int available_len;
	int ret;
	int flags = ZSOCK_MSG_DONTWAIT;

	if (IS_ENABLED(CONFIG_COAP_CLIENT_TRUNCATE_MSGS)) {
		flags |= ZSOCK_MSG_TRUNC;
	}

	memset(client->recv_buf, 0, sizeof(client->recv_buf));
	total_len = receive(client->fd, client->recv_buf, sizeof(client->recv_buf), flags, addr,
			    addrlen);

	if (total_len < 0) {
		ret = -errno;
		return ret;
	} else if (total_len == 0) {
		/* UDP can be zero length, but it is not CoAP anymore */
		return -EBADMSG;
	}

	available_len = MIN(total_len, sizeof(client->recv_buf));
	*truncated = available_len < total_len;

	LOG_DBG("Received %d bytes", available_len);

	ret = coap_packet_parse(response, client->recv_buf, available_len, NULL, 0);
	if (ret < 0) {
		LOG_ERR("Invalid data received (%d)", ret);
		/* A message we truncated may be well-formed */
		if (!*truncated) {
			reject_malformed(client, addr, *addrlen, available_len);
		}
		/* Normalize parse failures, including datagrams shorter than a
		 * CoAP header (-EINVAL), so the caller can tell a malformed
		 * packet from a socket error.
		 */
		return -EBADMSG;
	}

	return ret;
}

static int send_ack(int sock_fd, const struct net_sockaddr *addr, net_socklen_t addrlen,
		    const struct coap_packet *req, uint8_t response_code)
{
	int ret;
	struct coap_packet ack;
	uint8_t ack_buf[COAP_FIXED_HEADER_SIZE + COAP_TOKEN_MAX_LEN];

	ret = coap_ack_init(&ack, req, ack_buf, sizeof(ack_buf), response_code);
	if (ret < 0) {
		LOG_ERR("Failed to initialize CoAP ACK-message");
		return ret;
	}

	ret = send_request(sock_fd, ack.data, ack.offset, 0, addr, addrlen);
	if (ret < 0) {
		LOG_ERR("Error sending a CoAP ACK-message");
		return ret;
	}

	return 0;
}

static int send_rst(int sock_fd, const struct net_sockaddr *addr, net_socklen_t addrlen,
		    const struct coap_packet *req)
{
	int ret;
	struct coap_packet rst;
	uint8_t rst_buf[COAP_FIXED_HEADER_SIZE + COAP_TOKEN_MAX_LEN];

	ret = coap_rst_init(&rst, req, rst_buf, sizeof(rst_buf));
	if (ret < 0) {
		LOG_ERR("Failed to initialize CoAP RST-message");
		return ret;
	}

	ret = send_request(sock_fd, rst.data, rst.offset, 0, addr, addrlen);
	if (ret < 0) {
		LOG_ERR("Error sending a CoAP RST-message");
		return ret;
	}

	return 0;
}

/* RFC 7252, sections 4.4 and 5.3.2: the source endpoint of a response,
 * Acknowledgment or Reset must match the destination endpoint of the
 * request. The check is skipped when either address is unknown (connected
 * sockets) and for multicast requests, whose responses arrive from the
 * group members' unicast addresses.
 */
static bool source_matches_request(const struct coap_client_internal_request *internal_req,
				   const struct net_sockaddr *from)
{
	if (internal_req->addrlen == 0U || from == NULL || from->sa_family == NET_AF_UNSPEC) {
		return true;
	}

	if (sent_to_group(internal_req)) {
		return true;
	}

	return net_sockaddr_cmp((const struct net_sockaddr *)&internal_req->addr, from);
}

static struct coap_client_internal_request *get_request_with_token(
	struct coap_client *client, const struct coap_packet *resp,
	const struct net_sockaddr *from)
{

	uint8_t response_token[COAP_TOKEN_MAX_LEN];
	uint8_t response_tkl;

	response_tkl = coap_header_get_token(resp, response_token);

	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		struct coap_client_internal_request *internal_req = &client->requests[i];

		if (!internal_req->request_ongoing &&
		    exchange_lifetime_exceeded(internal_req)) {
			continue;
		}

		/* Current request token. For an observation mid-blockwise-notification
		 * this is the block-retrieval (continuation) token.
		 */
		if (internal_req->request_tkl != 0 &&
		    internal_req->request_tkl == response_tkl &&
		    memcmp(&internal_req->request_token, &response_token, response_tkl) == 0 &&
		    source_matches_request(internal_req, from)) {
			return internal_req;
		}

		/* Registration token of an active observation, so asynchronous
		 * notifications stay matchable for the whole observation, including while
		 * a blockwise notification body is being retrieved.
		 */
		if (internal_req->is_observe && internal_req->observe_tkl != 0 &&
		    internal_req->observe_tkl == response_tkl &&
		    memcmp(&internal_req->observe_token, &response_token, response_tkl) == 0 &&
		    source_matches_request(internal_req, from)) {
			return internal_req;
		}
	}

	return NULL;
}

static struct coap_client_internal_request *get_request_with_mid(struct coap_client *client,
								 uint16_t mid,
								 const struct net_sockaddr *from)
{
	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		if (client->requests[i].request_ongoing) {
			if (client->requests[i].last_id == (int)mid &&
			    source_matches_request(&client->requests[i], from)) {
				return &client->requests[i];
			}
		}
	}

	return NULL;
}

/* Keep the Echo option value of a response for the next request to the
 * endpoint it came from. That is the destination of the request it answers,
 * as a response from elsewhere does not match the request. Only a multicast
 * request is answered from another address, the source of the response: a
 * value without one names no single endpoint, is not kept and leaves an
 * earlier one in place.
 */
static void keep_echo(struct coap_client *client,
		      const struct coap_client_internal_request *internal_req,
		      const struct net_sockaddr *from, net_socklen_t fromlen,
		      const struct coap_option *echo)
{
	if (!sent_to_group(internal_req)) {
		client->echo.addr = internal_req->addr;
		client->echo.addrlen = internal_req->addrlen;
	} else if (from->sa_family != NET_AF_UNSPEC) {
		client->echo.addrlen = MIN(fromlen, sizeof(client->echo.addr));
		memcpy(&client->echo.addr, from, client->echo.addrlen);
	} else {
		return;
	}

	client->echo.fd = client->fd;
	client->echo.option = *echo;
	client->echo.pending = true;
}

#if CONFIG_COAP_CLIENT_DEDUP_CACHE_SIZE > 0
/* RFC 7252, section 4.5: whether this message was received before, going by
 * its source and message ID. An Acknowledgment carries a message ID of this
 * client and any other message one of the peer, so the two are kept apart.
 * Messages without source address come in on a connected socket, from its one
 * peer.
 */
static bool dedup_cache_contains(const struct coap_client *client,
				 const struct net_sockaddr *from, uint8_t type, uint16_t id)
{
	bool ack = type == COAP_TYPE_ACK;

	ARRAY_FOR_EACH_PTR(client->dedup_cache, entry) {
		const struct net_sockaddr *addr = (const struct net_sockaddr *)&entry->addr;

		if (entry->id != id || entry->ack != ack ||
		    sys_timepoint_expired(entry->expires)) {
			continue;
		}

		if (from->sa_family == NET_AF_UNSPEC ? addr->sa_family == NET_AF_UNSPEC
						     : net_sockaddr_cmp(addr, from)) {
			return true;
		}
	}

	return false;
}

/* Remember a message, in place of the one remembered longest */
static void dedup_cache_add(struct coap_client *client, const struct net_sockaddr *from,
			    net_socklen_t fromlen, uint8_t type, uint16_t id)
{
	struct coap_client_dedup_entry *oldest = &client->dedup_cache[client->dedup_next];

	client->dedup_next =
		(uint8_t)((client->dedup_next + 1U) % ARRAY_SIZE(client->dedup_cache));

	*oldest = (struct coap_client_dedup_entry){
		.expires = sys_timepoint_calc(K_SECONDS(CONFIG_COAP_CLIENT_DEDUP_LIFETIME)),
		.id = id,
		.ack = type == COAP_TYPE_ACK,
	};
	if (from->sa_family != NET_AF_UNSPEC) {
		memcpy(&oldest->addr, from, MIN(fromlen, sizeof(oldest->addr)));
	}
}
#else
static bool dedup_cache_contains(const struct coap_client *client,
				 const struct net_sockaddr *from, uint8_t type, uint16_t id)
{
	ARG_UNUSED(client);
	ARG_UNUSED(from);
	ARG_UNUSED(type);
	ARG_UNUSED(id);

	return false;
}

static void dedup_cache_add(struct coap_client *client, const struct net_sockaddr *from,
			    net_socklen_t fromlen, uint8_t type, uint16_t id)
{
	ARG_UNUSED(client);
	ARG_UNUSED(from);
	ARG_UNUSED(fromlen);
	ARG_UNUSED(type);
	ARG_UNUSED(id);
}
#endif /* CONFIG_COAP_CLIENT_DEDUP_CACHE_SIZE > 0 */

static bool find_echo_option(const struct coap_packet *response, struct coap_option *option)
{
	/* An error is not an Echo option: one too long for a struct coap_option
	 * was not copied.
	 */
	return coap_find_options(response, COAP_OPTION_ECHO, option, 1) > 0;
}

/* Resolve the destination for an ACK / RST reply: use the received packet's
 * source when the transport provided one, otherwise fall back to the request's
 * address. Returns false if no reply should be sent (multicast group).
 */
static bool select_reply_addr(const struct coap_client_internal_request *internal_req,
			      const struct net_sockaddr *from, net_socklen_t from_len,
			      const struct net_sockaddr **to, net_socklen_t *to_len)
{
	if (from->sa_family != NET_AF_UNSPEC) {
		*to = from;
		*to_len = from_len;
		return true;
	}

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
	if (internal_req->is_mcast) {
		return false;
	}
#endif

	*to = net_sad(&internal_req->addr);
	*to_len = internal_req->addrlen;
	return true;
}

static bool has_unrecognized_critical_option(const struct coap_packet *response)
{
	uint16_t opt;

	if (!coap_client_find_unrecognized_option(response, &opt)) {
		return false;
	}

	LOG_WRN("Unrecognized critical option %u in response", opt);

	return true;
}

/* Reject a response to this request (RFC 7252, sections 4.2 and 4.3): a
 * Confirmable or Non-confirmable one with a Reset, a piggybacked one silently.
 * The Reset ends an observation at the server, and a repeated request would
 * get the same response, so the exchange ends with an error. A response to a
 * multicast request is dropped alone: other servers may still answer.
 */
static void reject_response(struct coap_client *client,
			    struct coap_client_internal_request *internal_req,
			    const struct net_sockaddr *addr, net_socklen_t addrlen,
			    const struct coap_packet *response)
{
	bool piggybacked = coap_header_get_type(response) == COAP_TYPE_ACK;
	const struct net_sockaddr *rst_addr;
	net_socklen_t rst_addrlen;
	bool was_observe;

	if (sent_to_group(internal_req)) {
		return;
	}

	if (!piggybacked &&
	    select_reply_addr(internal_req, addr, addrlen, &rst_addr, &rst_addrlen)) {
		(void)send_rst(client->fd, rst_addr, rst_addrlen, response);
	}

	if (!internal_req->request_ongoing) {
		return;
	}

	was_observe = internal_req->is_observe;

	report_callback_error(client, internal_req, -EBADMSG);

	if (!internal_req->request_ongoing) {
		/* Cancelled while the callback ran with the lock dropped */
		if (internal_req->unreported_error != 0) {
			report_callback_error(client, internal_req,
					      internal_req->unreported_error);
		}
		reset_internal_request(internal_req);
		return;
	}

	if (was_observe && !internal_req->is_observe) {
		/* A deregister sent while the callback ran owns the slot now */
		return;
	}

	internal_req->is_observe = false;

	if (piggybacked) {
		/* Nothing more comes for an acknowledged request. The slot stays
		 * reserved while another thread runs its callback.
		 */
		cancel_internal_request(internal_req);
	} else {
		release_internal_request(internal_req);
	}
}

static void settle_pending(struct coap_client_internal_request *internal_req,
			   uint8_t response_type, uint16_t response_id)
{
	if (internal_req->pending.timeout == 0) {
		return;
	}

	/* An observe slot also receives notifications while a confirmable
	 * (re-)registration awaits its acknowledgment. Those must not stop its
	 * retransmission: only the ACK carrying the request's message ID answers
	 * it. Once retransmissions are over (an empty ACK announced a separate
	 * response) the next response does, as it does for a non-confirmable
	 * request, which is never retransmitted and answered by a NON.
	 */
	if (!internal_req->is_observe || internal_req->pending.retries == 0 ||
	    coap_header_get_type(&internal_req->request) == COAP_TYPE_NON_CON ||
	    (response_type == COAP_TYPE_ACK && response_id == internal_req->pending.id)) {
		coap_pending_clear(&internal_req->pending);
	}
}

static bool response_matches_request_token(const struct coap_client_internal_request *internal_req,
					   const struct coap_packet *response)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(response, token);

	return tkl == internal_req->request_tkl &&
	       memcmp(token, internal_req->request_token, tkl) == 0;
}

/* RFC 7641, sections 3.2 and 4.1: a non-2.xx response, or a 2.xx response
 * without Observe option, on the registration token ends the observation.
 * Block2 retrievals use their own token.
 */
static bool observation_ended(const struct coap_client_internal_request *internal_req,
			      const struct coap_packet *response)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(response, token);

	if (tkl != internal_req->observe_tkl ||
	    memcmp(token, internal_req->observe_token, tkl) != 0) {
		return false;
	}

	return (coap_header_get_code(response) >> 5) != 2 ||
	       coap_get_option_int(response, COAP_OPTION_OBSERVE) < 0;
}

/* Whether the request in this slot is one of an observation: a registration,
 * re-registration or deregister, which all go out on the registration token.
 */
static bool uses_observe_token(const struct coap_client_internal_request *internal_req)
{
	return internal_req->observe_tkl != 0 &&
	       internal_req->request_tkl == internal_req->observe_tkl &&
	       memcmp(internal_req->request_token, internal_req->observe_token,
		      internal_req->observe_tkl) == 0;
}

/* Whether a request of this slot is waiting for its response. The
 * Non-confirmable refresh of an observation arms no timeout, which would end
 * the observation with it, so the last request of such an observation counts
 * as waiting for as long as the observation lasts.
 */
static bool awaits_response(const struct coap_client_internal_request *internal_req)
{
	if (!internal_req->request_ongoing) {
		return false;
	}

	if (internal_req->pending.timeout != 0) {
		return true;
	}

	return internal_req->is_observe && uses_observe_token(internal_req) &&
	       coap_header_get_type(&internal_req->request) == COAP_TYPE_NON_CON;
}

/* Repeat the request a 4.01 (Unauthorized) with an Echo option challenged
 * (RFC 9175, section 2.3) as it was sent, under a new message ID. The stored
 * request is the one the application passed first, which is not always what
 * was challenged: rebuilding from it would turn an observe refresh or
 * deregister into a new registration under another token, and resend a Block1
 * upload from the block after the challenged one. The Echo option of an
 * earlier challenge is replaced; a payload stays behind the options.
 */
static int resend_with_echo(struct coap_client *client,
			    struct coap_client_internal_request *internal_req,
			    const struct coap_option *echo)
{
	uint16_t mid = coap_next_id();
	int ret;

	sys_put_be16(mid, &internal_req->request.data[2]);
	internal_req->last_id = mid;

	/* Only an observation is bound to its token; any other request is retried
	 * under a new one, which follows the 4-byte header.
	 */
	if (!uses_observe_token(internal_req)) {
		memcpy(internal_req->request_token, coap_next_token(), internal_req->request_tkl);
		memcpy(&internal_req->request.data[4], internal_req->request_token,
		       internal_req->request_tkl);
	}

	ret = coap_packet_remove_option(&internal_req->request, COAP_OPTION_ECHO);
	if (ret < 0) {
		LOG_ERR("Error creating a CoAP request");
		return ret;
	}

	ret = coap_packet_append_option(&internal_req->request, COAP_OPTION_ECHO,
					echo->value, echo->len);
	if (ret < 0) {
		LOG_ERR("Failed to append echo option");
		return ret;
	}

	if (coap_header_get_type(&internal_req->request) == COAP_TYPE_CON) {
		struct coap_transmission_parameters params = internal_req->pending.params;

		ret = coap_pending_init(&internal_req->pending, &internal_req->request,
					net_sad(&internal_req->addr), &params);
		if (ret < 0) {
			LOG_ERR("Error creating pending");
			return ret;
		}

		coap_pending_cycle(&internal_req->pending);
	}

	ret = send_request(client->fd, internal_req->request.data, internal_req->request.offset, 0,
			   net_sad(&internal_req->addr), internal_req->addrlen);
	if (ret < 0) {
		LOG_ERR("Error sending a CoAP request");
	}

	return ret;
}

static int handle_response(struct coap_client *client, const struct net_sockaddr *addr,
			   net_socklen_t addrlen, const struct coap_packet *response,
			   bool response_truncated)
{
	int ret = 0;
	int block_option;
	bool blockwise_transfer = false;
	bool last_block = false;
	struct coap_client_internal_request *internal_req;

	/* Handle different types, ACK might be separate or piggybacked
	 * CON and NCON contains a separate response, CON needs an empty response
	 * CON request results as ACK and possibly separate CON or NCON response
	 * NCON request results only as a separate CON or NCON message as there is no ACK
	 * With RESET, just drop gloves and call the callback.
	 */

	/* CON, NON_CON and piggybacked ACK need to match the token with original request */
	uint16_t payload_len;
	uint8_t response_type = coap_header_get_type(response);
	uint8_t response_code = coap_header_get_code(response);
	uint16_t response_id = coap_header_get_id(response);
	const uint8_t *payload = coap_packet_get_payload(response, &payload_len);

	if (response_type == COAP_TYPE_RESET) {
		internal_req = get_request_with_mid(client, response_id, addr);
		if (!internal_req) {
			LOG_WRN("No matching request for RESET");
			return 0;
		}
		report_callback_error(client, internal_req, -ECONNRESET);
		release_internal_request(internal_req);
		return 0;
	}

	/* Separate response coming */
	if (payload_len == 0 && response_type == COAP_TYPE_ACK &&
	    response_code == COAP_CODE_EMPTY) {
		internal_req = get_request_with_mid(client, response_id, addr);
		if (internal_req == NULL) {
			LOG_WRN("No matching request for ACK");
			return 0;
		}
		if (!internal_req->coap_request.confirmable) {
			LOG_WRN("Unexpected ACK for non-confirmable request");
			return 0;
		}
		internal_req->pending.t0 = k_uptime_get();
		internal_req->pending.timeout = COAP_SEPARATE_TIMEOUT;
		internal_req->pending.retries = 0;
		return 1;
	}

	/* RFC 7252, section 4.5: a duplicate is acknowledged again if it is
	 * Confirmable, and not processed. It is looked up before its request,
	 * which may be over by now: the message would be rejected with a Reset.
	 * An Acknowledgment is never rejected, and a message without source
	 * address needs its request to tell whether several servers may have
	 * sent it. Both are looked up once the request is found.
	 */
	if (response_type != COAP_TYPE_ACK && addr->sa_family != NET_AF_UNSPEC &&
	    dedup_cache_contains(client, addr, response_type, response_id)) {
		LOG_WRN("Duplicate message, dropping");
		if (response_type == COAP_TYPE_CON) {
			(void)send_ack(client->fd, addr, addrlen, response, COAP_CODE_EMPTY);
		}
		return 0;
	}

	internal_req = get_request_with_token(client, response, addr);
	if (!internal_req) {
		LOG_WRN("No matching request for response");
		if (response_type != COAP_TYPE_ACK) {
			/* Ignore errors, unrelated to our queries. If no source address
			 * was provided, assume the socket is connected and use the send()
			 * path.
			 */
			net_socklen_t rst_addrlen =
				(addr->sa_family != NET_AF_UNSPEC) ? addrlen : 0;

			(void)send_rst(client->fd, addr, rst_addrlen, response);
		}
		return 0;
	}

	/* RFC 7252, section 5.3.2: for a piggybacked response, the message ID
	 * of the Acknowledgment must match the request in addition to the
	 * token. Separate CON/NON responses carry their own message ID.
	 */
	if (response_type == COAP_TYPE_ACK && response_id != (uint16_t)internal_req->last_id) {
		LOG_WRN("Piggybacked response ID mismatch, dropping");
		return 0;
	}

	/* RFC 7252, section 5.4.1: checked before the response is acknowledged
	 * or any of its options is used.
	 */
	if (has_unrecognized_critical_option(response)) {
		reject_response(client, internal_req, addr, addrlen, response);
		return 0;
	}

	/* Snapshot the slot's keep-alive flags before dropping the lock for the
	 * callback below: a concurrent coap_client_deregister_observe() may clear
	 * is_observe while we are in the callback, which must not retroactively
	 * change how THIS response is finalised at the end of the function.
	 */
	bool was_observe = internal_req->is_observe;
#if defined(CONFIG_COAP_CLIENT_MULTICAST)
	bool was_mcast = internal_req->is_mcast;
#endif

	/* Send ack for CON */
	if (response_type == COAP_TYPE_CON) {
		const struct net_sockaddr *ack_addr;
		net_socklen_t ack_addrlen;

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
		if (internal_req->is_mcast) {
			/* RFC 7252 Section 8.2: Responses to multicast requests MUST NOT be
			 * Confirmable. Drop the invalid response.
			 */
			LOG_WRN("Dropping CON response to multicast request (RFC 7252 violation)");
			return 0;
		}
#endif
		/* CON response is always a separate response, respond with empty ACK. */
		if (select_reply_addr(internal_req, addr, addrlen, &ack_addr, &ack_addrlen)) {
			ret = send_ack(client->fd, ack_addr, ack_addrlen, response,
				       COAP_CODE_EMPTY);
			if (ret < 0) {
				goto fail;
			}
		}
	}

	/* The servers answering a multicast request cannot be told apart without
	 * a source address: their responses are neither looked up nor remembered.
	 */
	if (addr->sa_family != NET_AF_UNSPEC || !sent_to_group(internal_req)) {
		if (dedup_cache_contains(client, addr, response_type, response_id)) {
			LOG_WRN("Duplicate message, dropping");
			return 0;
		}

		dedup_cache_add(client, addr, addrlen, response_type, response_id);
	}

	/* Received echo option. It is looked up apart from the value kept for
	 * the next request: the lookup writes the options it passes, so that a
	 * response without Echo option would replace that value by another.
	 */
	struct coap_option echo;

	if (find_echo_option(response, &echo)) {
		if (response_code != COAP_RESPONSE_CODE_UNAUTHORIZED ||
		    sent_to_group(internal_req)) {
			/* Send echo in next request to this endpoint. That goes for the
			 * challenge of a multicast request too: the value is for the
			 * server it came from, not for the group (RFC 9175, sections
			 * 2.3 and 2.4), so the request is not retried and the response
			 * goes to the application.
			 */
			keep_echo(client, internal_req, addr, addrlen, &echo);
		} else if (response_type != COAP_TYPE_ACK &&
			   internal_req->echo_challenge_id == (int32_t)response_id) {
			/* The retry of an observation keeps its token, so a
			 * challenge the server sends again still matches. It was
			 * dropped above, unless it is remembered no more: the
			 * request has answered it.
			 */
			return 0;
		} else if (!awaits_response(internal_req)) {
			/* With no request waiting there is nothing to retry, and
			 * the challenge is an error response like any other.
			 */
		} else {
			internal_req->echo_challenge_id =
				(response_type != COAP_TYPE_ACK) ? (int32_t)response_id : -1;
			ret = resend_with_echo(client, internal_req, &echo);
			if (ret < 0) {
				goto fail;
			}
			return 1;
		}
	}

	/* Received echo option */
	if (find_echo_option(response, &client->echo_option)) {
		if (response_code != COAP_RESPONSE_CODE_UNAUTHORIZED) {
			/* Send echo in next request */
			client->send_echo = true;
		} else if (response_type != COAP_TYPE_ACK &&
			   internal_req->echo_challenge_id == (int32_t)response_id) {
			/* The retry of an observation keeps its token, so a
			 * challenge the server sends again still matches. It was
			 * dropped above, unless it is remembered no more: the
			 * request has answered it.
			 */
			return 0;
		} else if (!awaits_response(internal_req)) {
			/* With no request waiting there is nothing to retry, and
			 * the challenge is an error response like any other.
			 */
		} else {
			internal_req->echo_challenge_id =
				(response_type != COAP_TYPE_ACK) ? (int32_t)response_id : -1;
			ret = resend_with_echo(client, internal_req);
			if (ret < 0) {
				goto fail;
			}
			return 1;
		}
	}

	if (!internal_req->request_ongoing) {
		if (internal_req->is_observe) {
			const struct net_sockaddr *rst_addr;
			net_socklen_t rst_addrlen;

			if (select_reply_addr(internal_req, addr, addrlen, &rst_addr,
					      &rst_addrlen)) {
				(void)send_rst(client->fd, rst_addr, rst_addrlen, response);
			}
			return 0;
		}
		LOG_DBG("Drop request, already handled");
		return 0;
	}

	/* RFC 7641, section 3.4: drop notifications older than the freshest one.
	 * Block2 continuations carry no Observe option (RFC 7959, sections 2.6 and 3.4).
	 * Checked before settling the pending state, which belongs to a Block2
	 * continuation while one is in flight.
	 */
	if (internal_req->is_observe) {
		int seq = coap_get_option_int(response, COAP_OPTION_OBSERVE);
		int block2 = coap_get_option_int(response, COAP_OPTION_BLOCK2);
		int64_t now = k_uptime_get();

		if (seq >= 0 && (block2 < 0 || GET_BLOCK_NUM(block2) == 0 ||
				 !internal_req->recv_blockwise)) {
			if (internal_req->last_observe_seq >= 0 &&
			    seq != internal_req->last_observe_seq &&
			    !coap_age_is_newer(internal_req->last_observe_seq, seq) &&
			    (now - internal_req->last_observe_at) <= 128 * MSEC_PER_SEC) {
				LOG_DBG("Dropping reordered observe notification");
				/* A stale answer still acknowledges a (re-)registration */
				if (response_matches_request_token(internal_req, response)) {
					settle_pending(internal_req, response_type, response_id);
				}
				return 0;
			}
			internal_req->last_observe_seq = seq;
			internal_req->last_observe_at = now;
		}
	}

	settle_pending(internal_req, response_type, response_id);

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
	if (internal_req->is_mcast) {
		/* RFC 7959 Section 2.8: Block-wise transfers are not defined for use with IP
		 * multicast. Drop any response that carries Block1/Block2 options or is
		 * truncated (which would otherwise trigger blockwise receive logic).
		 */
		if (coap_get_option_int(response, COAP_OPTION_BLOCK2) >= 0 ||
		    coap_get_option_int(response, COAP_OPTION_BLOCK1) >= 0 ||
		    response_truncated) {
			LOG_WRN("Dropping blockwise response in multicast mode (RFC 7959 "
				"violation)");
			return 0;
		}
	}
#endif

	/* Check if block2 exists */
	block_option = coap_get_option_int(response, COAP_OPTION_BLOCK2);
	if (block_option >= 0 || response_truncated) {
		bool first_block = !internal_req->recv_blockwise;
		size_t block_start;

		if (first_block && response_truncated && block_option < 0 &&
		    internal_req->offset != 0) {
			ret = -EBADMSG;
			goto fail;
		}
		if (was_observe && block_option >= 0 && GET_BLOCK_NUM(block_option) == 0 &&
		    internal_req->recv_blockwise) {
			coap_block_transfer_init(&internal_req->recv_blk_ctx,
						 coap_client_block2_size(internal_req), 0);
			internal_req->offset = 0;
			first_block = true;
		}
		if (!first_block && block_option >= 0 && GET_BLOCK_NUM(block_option) == 0 &&
		    internal_req->recv_blk_ctx.current == 0) {
			internal_req->offset = 0;
		}
		blockwise_transfer = true;
		internal_req->recv_blockwise = true;
		last_block = response_truncated ? false : !GET_MORE(block_option);

		/* RFC 7959, section 2.4: blocks reassembled into one representation
		 * must all carry the same ETag.
		 */
		ret = coap_client_check_etag(response, first_block, internal_req->recv_etag,
					     &internal_req->recv_etag_len);
		if (ret < 0) {
			LOG_ERR("ETag changed during block-wise transfer");
			goto fail;
		}

		/* RFC 7959, section 2.2: SZX 7 is reserved outside reliable transports */
		if (block_option >= 0 && GET_BLOCK_SIZE(block_option) == COAP_BLOCK_BERT) {
			LOG_ERR("Reserved block size in response");
			ret = -EINVAL;
			goto fail;
		}

		if (first_block && block_option >= 0 && internal_req->block2_req_szx >= 0 &&
		    GET_BLOCK_SIZE(block_option) > internal_req->block2_req_szx) {
			LOG_ERR("Block size larger than requested");
			ret = -EBADMSG;
			goto fail;
		}

		if (block_option >= 0 && internal_req->send_blk_ctx.total_size == 0 &&
		    ((uint32_t)GET_BLOCK_NUM(block_option) > 0xfffffU ||
		     (uint32_t)GET_BLOCK_NUM(block_option) *
				     coap_block_size_to_bytes(GET_BLOCK_SIZE(block_option)) !=
			     internal_req->offset)) {
			ret = -EBADMSG;
			goto fail;
		}

		ret = coap_update_from_block(response, &internal_req->recv_blk_ctx);
		if (ret < 0 && internal_req->send_blk_ctx.total_size == 0) {
			LOG_ERR("Error updating block context");
			goto fail;
		}
		ret = 0;

		/* A truncated response did not fit the receive buffer, so continue with blocks
		 * of the default size, which the buffer is sized for.
		 */
		if (response_truncated &&
		    internal_req->recv_blk_ctx.block_size > coap_client_default_block_size()) {
			internal_req->recv_blk_ctx.block_size = coap_client_default_block_size();
		}
		block_start = internal_req->recv_blk_ctx.current;
		coap_next_block(response, &internal_req->recv_blk_ctx);
		if (response_truncated && block_option >= 0) {
			/* Only up to one block of the default size is delivered to the
			 * application, so the retry continues right after it.
			 */
			internal_req->recv_blk_ctx.current =
				block_start + MIN(payload_len, CONFIG_COAP_CLIENT_BLOCK_SIZE);
		}

		/* RFC 7959, section 2.3: with the M bit set, the payload size
		 * must match the block size exactly, otherwise the transfer
		 * position desynchronizes. Truncated responses are re-requested
		 * with a smaller block size instead.
		 */
		if (!last_block && !response_truncated &&
		    payload_len != coap_block_size_to_bytes(GET_BLOCK_SIZE(block_option))) {
			LOG_ERR("Payload size does not match the block size");
			ret = -EBADMSG;
			goto fail;
		}
	} else {
		if (!internal_req->recv_blockwise && internal_req->offset != 0 &&
		    (response_code >> 5) == 2) {
			ret = -EBADMSG;
			goto fail;
		}
		internal_req->recv_blockwise = false;
		internal_req->offset = 0;
		last_block = true;
	}

	/* Check if this was a response to last blockwise send */
	if (internal_req->send_blk_ctx.total_size > 0) {
		int block1_option;

		blockwise_transfer = true;
		internal_req->offset = internal_req->send_blk_ctx.current;
		if (internal_req->send_blk_ctx.total_size == internal_req->send_blk_ctx.current) {
			last_block = true;
		} else {
			last_block = false;
		}

		/* TODO: RFC 7959, section 3.3: retrieve the rest of a block-wise
		 * response to a block-wise upload with further Block2 requests
		 * instead of failing.
		 */
		if (last_block && block_option > 0 && GET_MORE(block_option)) {
			LOG_ERR("Block-wise response to a block-wise upload not supported");
			ret = -ENOTSUP;
			goto fail;
		}

		block1_option = coap_get_option_int(response, COAP_OPTION_BLOCK1);
		if (block1_option > 0) {
			int block_size = GET_BLOCK_SIZE(block1_option);

			if (block_size < internal_req->send_blk_ctx.block_size) {
				internal_req->send_blk_ctx.block_size = block_size;
			}
		}
	}

	/* Until the last block of a transfer, limit data size sent to the application to the block
	 * size, to avoid data above block size being repeated when the next block is received.
	 * A Block2 block whose size was checked above is delivered whole.
	 */
	if (blockwise_transfer && !last_block && (response_truncated || block_option < 0)) {
		payload_len = MIN(payload_len, CONFIG_COAP_CLIENT_BLOCK_SIZE);
	}

	/* Call user callback (with client->lock dropped, see
	 * invoke_request_callback()).
	 */
	if (internal_req->coap_request.cb != NULL) {
		const struct coap_client_response_data resp_data = {
			.result_code = response_code,
			.packet = response,
			.offset = internal_req->offset,
			.payload = payload,
			.payload_len = payload_len,
			.last_block = last_block,
#if defined(CONFIG_COAP_CLIENT_MULTICAST)
			.source = addr,
			.source_len = addrlen,
#endif
		};

		invoke_request_callback(client, internal_req, &resp_data);

		if (!internal_req->request_ongoing) {
			/* Cancelled while the callback ran with the lock dropped,
			 * by the callback itself (coap_client_cancel_requests()) or
			 * by another thread. A cross-thread canceller that could not
			 * deliver its callback (we were mid-callback) recorded the
			 * error here; deliver it now. The slot stayed reserved via
			 * in_callback; release it now that the callback returned.
			 */
			if (internal_req->unreported_error != 0) {
				report_callback_error(client, internal_req,
						      internal_req->unreported_error);
			}
			reset_internal_request(internal_req);
			return 0;
		}
	}
	/* Update the offset even if no callback was registered. */
	if (blockwise_transfer) {
		internal_req->offset += payload_len;
	}

	/* If this wasn't last block, send the next request */
	if (blockwise_transfer && !last_block) {
		ret = coap_client_init_request(client, &internal_req->coap_request, internal_req);

		if (ret < 0) {
			LOG_ERR("Error creating a CoAP request");
			goto fail;
		}

		struct coap_transmission_parameters params = internal_req->pending.params;
		ret = coap_pending_init(&internal_req->pending, &internal_req->request,
					net_sad(&internal_req->addr), &params);
		if (ret < 0) {
			LOG_ERR("Error creating pending");
			goto fail;
		}
		coap_pending_cycle(&internal_req->pending);

		ret = send_request(client->fd, internal_req->request.data,
				   internal_req->request.offset, 0, net_sad(&internal_req->addr),
				   internal_req->addrlen);
		if (ret < 0) {
			LOG_ERR("Error sending a CoAP request");
			goto fail;
		} else {
			return 1;
		}
	}
fail:
	if (ret < 0) {
		report_callback_error(client, internal_req, ret);
	}

#if defined(CONFIG_COAP_CLIENT_MULTICAST)
	if (was_mcast) {
		/* Multicast: keep request active until timeout */
		return ret;
	}
#endif

	/* A deregister sent while the callback ran owns the slot now */
	if (was_observe &&
	    (!internal_req->is_observe || !observation_ended(internal_req, response))) {
		/* Observer: keep request active until unobserve. The registration token
		 * stays matchable in get_request_with_token(), so no token restore is
		 * needed here.
		 */
		if (last_block || ret < 0) {
			internal_req->recv_blockwise = false;
			coap_block_transfer_init(&internal_req->recv_blk_ctx,
						 coap_client_block2_size(internal_req), 0);
			internal_req->offset = 0;
		}
		return ret;
	}

	internal_req->is_observe = false;

	if (response_type == COAP_TYPE_ACK) {
		/* This is piggybacked ACK,
		 * no need to wait for lifetime to expire, all data is already transferred
		 * and acknowledged. The slot stays reserved while another thread
		 * runs its callback.
		 */
		cancel_internal_request(internal_req);
	} else {
		release_internal_request(internal_req);
	}

	return ret;
}

static void cancel_requests_with(struct coap_client *client, int error)
{
	k_mutex_lock(&client->lock, K_FOREVER);

	for (int i = 0; i < ARRAY_SIZE(client->requests); i++) {
		if (client->requests[i].request_ongoing == true) {
			LOG_DBG("Cancelling request %d", i);
			/* Report the cancellation, or defer it to the recv thread
			 * if a callback for this slot is already running there.
			 */
			report_or_defer_error(client, &client->requests[i], error);
		}

		/* Clear all requests, even completed ones, so that our
		 * handle_poll() does not poll() anymore for this socket. A slot
		 * whose callback is still running stays reserved (see
		 * cancel_internal_request()).
		 */
		cancel_internal_request(&client->requests[i]);
	}

	/* The socket failed, or is given up and may be closed. One opened in
	 * its place is taken for another endpoint, also when it gets the same
	 * descriptor, so the responses of this one and the Echo option value
	 * kept for it are forgotten along with its requests.
	 */
	dedup_cache_clear(client);
	client->echo.pending = false;
	k_mutex_unlock(&client->lock);

}

/* Wait until the recv thread has cycled past any poll() that referenced the
 * just-cancelled requests, so its poll() no longer references their socket when
 * coap_client_cancel_requests() returns. (A datagram that arrived in the same
 * poll cycle may still be read once more, but handle_response() drops it under
 * client->lock since the request is no longer ongoing.) Wake the poll() at once
 * through the eventfd and wait for the recv thread to acknowledge, with the
 * periodic timeout only as a fallback should the recv thread be wedged.
 */
static void coap_client_wait_for_recv_cycle(void)
{
	/* Called from the recv thread itself (a response callback): it will
	 * re-evaluate when the callback returns, and waiting here would deadlock.
	 */
	if (k_current_get() == coap_client_recv_tid) {
		return;
	}

	/* Eventfd creation failed, so there is no channel to wake poll() early;
	 * sleep long enough for the recv thread's poll() to time out and unwind
	 * on its own.
	 */
	if (coap_client_recv_fd < 0) {
		k_sleep(K_MSEC(COAP_PERIODIC_TIMEOUT));
		return;
	}

	k_mutex_lock(&coap_client_cancel_mutex, K_FOREVER);

	k_sem_reset(&coap_client_cancel_ack_sem);
	/* Interrupt a blocked poll(), and give the recv semaphore in case the
	 * thread is idle (no ongoing exchanges) and not currently polling.
	 */
	(void)zvfs_eventfd_write(coap_client_recv_fd, 1);
	k_sem_give(&coap_client_recv_sem);

	(void)k_sem_take(&coap_client_cancel_ack_sem, K_MSEC(COAP_PERIODIC_TIMEOUT));

	k_mutex_unlock(&coap_client_cancel_mutex);
}

void coap_client_cancel_requests(struct coap_client *client)
{
	/* cancel_requests_with() clears request_ongoing and fires the waiting
	 * callbacks synchronously, all under client->lock, so the recv thread
	 * (which takes the same lock in handle_response()) can no longer
	 * deliver a response for a cancelled request.
	 */
	cancel_requests_with(client, -ECANCELED);
	coap_client_wait_for_recv_cycle();
}

static bool requests_match(struct coap_client_request *a, struct coap_client_request *b)
{
	/* enum coap_method does not have value for zero, so differentiate valid values */
	if (a->method && b->method && a->method != b->method) {
		return false;
	}
	if (a->path[0] != '\0' && b->path[0] != '\0' && strcmp(a->path, b->path) != 0) {
		return false;
	}
	if (a->cb && b->cb && a->cb != b->cb) {
		return false;
	}
	if (a->user_data && b->user_data && a->user_data != b->user_data) {
		return false;
	}
	/* It is intentional that (struct coap_client_request){0} matches all */
	return true;
}

void coap_client_cancel_request(struct coap_client *client, struct coap_client_request *req)
{
	k_mutex_lock(&client->lock, K_FOREVER);

	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		if (client->requests[i].request_ongoing &&
		    requests_match(&client->requests[i].coap_request, req)) {
			LOG_DBG("Cancelling request %d", i);
			report_or_defer_error(client, &client->requests[i], -ECANCELED);
			cancel_internal_request(&client->requests[i]);
		}
	}

	k_mutex_unlock(&client->lock);
}

/*
 * Re-send an ongoing observation's GET, reusing its token, to either refresh
 * the registration (Observe 0, RFC 7641 re-registration) or deregister it
 * (Observe 1). A deregister tears the observation down; a refresh keeps it
 * alive - its response arrives on the same token via the normal path. The
 * matching, packet build and (for confirmable requests) pending setup are the
 * same for both.
 */
static int coap_client_observe_resend(struct coap_client *client, struct coap_client_request *req,
				      bool deregister, bool own_etag, const uint8_t *etag,
				      size_t etag_len)
{
	bool matched = false;
	int ret = 0;

	k_mutex_lock(&client->lock, K_FOREVER);

	for (int i = 0; i < CONFIG_COAP_CLIENT_MAX_REQUESTS; i++) {
		struct coap_client_internal_request *internal_req = &client->requests[i];
		struct coap_packet pkt;
		uint16_t mid;
		int err;

		if (!internal_req->request_ongoing || !internal_req->is_observe ||
		    !requests_match(&internal_req->coap_request, req)) {
			continue;
		}

		matched = true;

		/* A refresh must not clobber a request that is still awaiting its response
		 * on this slot (the registration itself, an earlier refresh or a Block2
		 * retrieval of a notification), nor run from the slot's response callback:
		 * the pending state is cleared before the callback and a Block2 continuation
		 * is sent after it returns. A deregister may, it tears the slot down.
		 */
		if (!deregister && (internal_req->pending.timeout != 0 ||
				    atomic_get(&internal_req->in_callback) != 0)) {
			LOG_WRN("Observe refresh while a request is pending, try again later");
			ret = -EBUSY;
			continue;
		}

		mid = coap_next_id();
		memset(internal_req->send_buf, 0, sizeof(internal_req->send_buf));

		/* Cancel using the registration token; request_token may currently hold a
		 * block-retrieval token from an in-progress blockwise notification.
		 */
		err = coap_packet_init(
			&pkt, internal_req->send_buf, sizeof(internal_req->send_buf), COAP_VERSION,
			internal_req->coap_request.confirmable ? COAP_TYPE_CON : COAP_TYPE_NON_CON,
			internal_req->observe_tkl, internal_req->observe_token,
			internal_req->coap_request.method, mid);

		if (err == 0) {
			err = coap_packet_set_path(&pkt, internal_req->coap_request.path);
		}

		/* RFC 7641 3.3.1 and 3.6: all options of a re-registration or deregister must
		 * be identical to those of the registration request, except for the ETag
		 * options. Re-add the application's options except Observe, which is set
		 * below, and the ETags when this refresh brings its own set.
		 */
		for (int j = 0; err == 0 && j < internal_req->coap_request.num_options; j++) {
			const struct coap_client_option *opt =
				&internal_req->coap_request.options[j];

			if (opt->code == COAP_OPTION_OBSERVE ||
			    (own_etag && opt->code == COAP_OPTION_ETAG)) {
				continue;
			}

			err = coap_packet_append_option(&pkt, opt->code, opt->value, opt->len);
		}

		if (err == 0 && own_etag && etag_len > 0) {
			err = coap_packet_append_option(&pkt, COAP_OPTION_ETAG, etag, etag_len);
		}

		if (err == 0) {
			err = coap_append_option_int(&pkt, COAP_OPTION_OBSERVE, deregister ? 1 : 0);
		}

		if (err < 0) {
			LOG_ERR("Failed to build observe %s packet: %d",
				deregister ? "deregister" : "refresh", err);
			/* A failed refresh leaves the observation intact; a failed
			 * deregister still tears it down locally.
			 */
			if (deregister) {
				report_or_defer_error(client, internal_req, err);
				cancel_internal_request(internal_req);
			}
			ret = err;
			continue;
		}

		internal_req->request = pkt;
		internal_req->last_id = mid;
		/* The request is sent with the registration token. A deregister
		 * response is matched via request_token once is_observe is cleared.
		 */
		memcpy(internal_req->request_token, internal_req->observe_token,
		       internal_req->observe_tkl);
		internal_req->request_tkl = internal_req->observe_tkl;
		if (deregister) {
			internal_req->is_observe = false;
		}

		if (internal_req->coap_request.confirmable) {
			struct coap_transmission_parameters params = internal_req->pending.params;

			err = coap_pending_init(&internal_req->pending, &internal_req->request,
						net_sad(&internal_req->addr), &params);
			if (err < 0) {
				LOG_ERR("Failed to init pending for observe %s: %d",
					deregister ? "deregister" : "refresh", err);
				if (deregister) {
					report_or_defer_error(client, internal_req, err);
					cancel_internal_request(internal_req);
				}
				ret = err;
				continue;
			}

			coap_pending_cycle(&internal_req->pending);
		}

		err = send_request(client->fd, internal_req->request.data,
				   internal_req->request.offset, 0, net_sad(&internal_req->addr),
				   internal_req->addrlen);
		if (err < 0) {
			LOG_ERR("Failed to send observe %s: %d",
				deregister ? "deregister" : "refresh", err);
			if (deregister) {
				report_or_defer_error(client, internal_req, err);
				cancel_internal_request(internal_req);
			} else {
				/* Disarm the retransmission set up for a confirmable refresh, or
				 * the resend handler would retry it and time the observation out.
				 */
				coap_pending_clear(&internal_req->pending);
			}
			ret = err;
			continue;
		}

		if (deregister && !internal_req->coap_request.confirmable) {
			/* NON deregister: no ACK expected, release immediately */
			report_or_defer_error(client, internal_req, -ECANCELED);
			cancel_internal_request(internal_req);
		}
		/* CON deregister: slot stays until the server ACKs; a refresh's slot
		 * always stays - the re-registration response comes back on the same
		 * token via the normal response path.
		 */
	}

	/* Refreshing an observation that no longer exists, e.g. after a timeout or
	 * a RST, must not look like success. Deregistering it is a harmless no-op.
	 */
	if (!deregister && !matched) {
		ret = -ENOENT;
	}

	k_mutex_unlock(&client->lock);
	return ret;
}

int coap_client_deregister_observe(struct coap_client *client, struct coap_client_request *req)
{
	return coap_client_observe_resend(client, req, true, false, NULL, 0);
}

int coap_client_reregister_observe(struct coap_client *client, struct coap_client_request *req)
{
	return coap_client_observe_resend(client, req, false, false, NULL, 0);
}

int coap_client_reregister_observe_etag(struct coap_client *client, struct coap_client_request *req,
					const uint8_t *etag, size_t etag_len)
{
	if (etag_len > COAP_ETAG_MAX_LEN || (etag_len > 0 && etag == NULL)) {
		return -EINVAL;
	}

	return coap_client_observe_resend(client, req, false, true, etag, etag_len);
}

void coap_client_recv(void *coap_cl, void *a, void *b)
{
	int ret;

	coap_client_recv_tid = k_current_get();
	coap_client_recv_fd = zvfs_eventfd(0, ZVFS_EFD_NONBLOCK);
	if (coap_client_recv_fd < 0) {
		LOG_ERR("Failed to create poll-wakeup eventfd (%d); request "
			"scheduling and cancellation will fall back to a timeout",
			-errno);
	}

	k_sem_take(&coap_client_recv_sem, K_FOREVER);
	while (true) {
		ret = handle_poll();
		if (ret < 0) {
			/* Error in polling */
			LOG_ERR("Error in poll");
			goto idle;
		}

		/* There are more messages coming */
		if (has_ongoing_exchanges()) {
			continue;
		} else {
idle:
			k_sem_take(&coap_client_recv_sem, K_FOREVER);
		}
	}
}

int coap_client_init(struct coap_client *client, const char *info)
{
	if (client == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&coap_client_mutex, K_FOREVER);
	if (num_clients >= CONFIG_COAP_CLIENT_MAX_INSTANCES) {
		k_mutex_unlock(&coap_client_mutex);
		return -ENOSPC;
	}

	k_mutex_init(&client->lock);
	dedup_cache_clear(client);

	clients[num_clients] = client;
	num_clients++;

	k_mutex_unlock(&coap_client_mutex);
	return 0;
}

struct coap_client_option coap_client_option_initial_block2(void)
{
	struct coap_client_option block2 = {
		.code = COAP_OPTION_BLOCK2,
		.len = 1,
		.value[0] = coap_bytes_to_block_size(CONFIG_COAP_CLIENT_BLOCK_SIZE),
	};

	return block2;
}

bool coap_client_has_ongoing_exchange(struct coap_client *client)
{
	if (client == NULL) {
		LOG_ERR("Invalid (NULL) Client");
		return false;
	}

	return has_ongoing_exchange(client);
}

#define COAP_CLIENT_THREAD_PRIORITY CLAMP(CONFIG_COAP_CLIENT_THREAD_PRIORITY, \
					  K_HIGHEST_APPLICATION_THREAD_PRIO, \
					  K_LOWEST_APPLICATION_THREAD_PRIO)

K_KERNEL_THREAD_DEFINE(coap_client_recv_thread, CONFIG_COAP_CLIENT_STACK_SIZE,
		       coap_client_recv, NULL, NULL, NULL,
		       COAP_CLIENT_THREAD_PRIORITY, 0, 0);
