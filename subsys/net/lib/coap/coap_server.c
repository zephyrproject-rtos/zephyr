/*
 * Copyright (c) 2023 Basalte bv
 * Copyright (c) 2026 Siemens AG
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_coap, CONFIG_COAP_LOG_LEVEL);

#include <zephyr/net/socket.h>

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/net/coap.h>
#include <zephyr/net/coap_link_format.h>
#include <zephyr/net/coap_mgmt.h>
#include <zephyr/net/coap_service.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/zvfs/eventfd.h>

#include "coap_internal.h"

#if defined(CONFIG_COAP_OSCORE)
#include <psa/crypto.h>
#include <zephyr/net/coap_oscore.h>
#include "coap_oscore_internal.h"

/* Approximate OSCORE buffer overhead */
#define OSCORE_BUFFER_OVERHEAD        40
#define COAP_SERVER_WIRE_MESSAGE_SIZE (CONFIG_COAP_SERVER_MESSAGE_SIZE + OSCORE_BUFFER_OVERHEAD)

/* Length of the Echo option challenge value used for replay window
 * synchronization (RFC 9175 Appendix A.2).
 */
#define OSCORE_ECHO_CHALLENGE_LEN 12U

K_MEM_SLAB_DEFINE_STATIC(coap_oscore_send_buffer, ROUND_UP(COAP_SERVER_WIRE_MESSAGE_SIZE, 4), 1, 4);
#else
#define COAP_SERVER_WIRE_MESSAGE_SIZE CONFIG_COAP_SERVER_MESSAGE_SIZE
#endif

#if defined(CONFIG_NET_TC_THREAD_COOPERATIVE)
/* Lowest priority cooperative thread */
#define THREAD_PRIORITY K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1)
#else
#define THREAD_PRIORITY K_PRIO_PREEMPT(CONFIG_NUM_PREEMPT_PRIORITIES - 1)
#endif

#define ADDRLEN(sock) \
	(((struct net_sockaddr *)sock)->sa_family == NET_AF_INET ? \
		sizeof(struct net_sockaddr_in) : sizeof(struct net_sockaddr_in6))

/* Shortened defines */
#define MAX_OPTIONS    CONFIG_COAP_SERVER_MESSAGE_OPTIONS
#define MAX_PENDINGS   CONFIG_COAP_SERVICE_PENDING_MESSAGES
#define MAX_OBSERVERS  CONFIG_COAP_SERVICE_OBSERVERS
#define MAX_POLL_FD    CONFIG_ZVFS_POLL_MAX

BUILD_ASSERT(CONFIG_ZVFS_POLL_MAX > 0, "CONFIG_ZVFS_POLL_MAX can't be 0");

static K_MUTEX_DEFINE(lock);
static int control_sock;

/* Signalled by the server thread once it has honoured a deferred close request
 * (see coap_service_stop() and the deferred-close pass in coap_server_thread()).
 */
static K_CONDVAR_DEFINE(close_done);
/* Identity of the server (poll) thread, captured when it starts. Lets
 * coap_service_stop() detect a same-thread call and close directly instead of
 * deadlocking on itself.
 */
extern const k_tid_t coap_server_id;

static inline bool coap_service_is_secure(const struct coap_service *service)
{
#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	return service->sec_tag_list != NULL;
#else
	ARG_UNUSED(service);
	return false;
#endif
}

#if defined(CONFIG_COAP_SERVER_PENDING_ALLOCATOR_STATIC)
K_MEM_SLAB_DEFINE_STATIC(pending_data, COAP_SERVER_WIRE_MESSAGE_SIZE,
			 CONFIG_COAP_SERVER_PENDING_ALLOCATOR_STATIC_BLOCKS, 4);
#endif

#if defined(CONFIG_COAP_OSCORE)
static void coap_oscore_finish_exchange(struct coap_oscore_exchange *cache,
				   const struct coap_packet *cpkt, const struct net_sockaddr *addr,
				   net_socklen_t addr_len)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(cpkt, token);

	coap_oscore_exchange_remove(cache, addr, addr_len, token, tkl);
}
#endif

static inline void *coap_server_alloc(size_t len)
{
#if defined(CONFIG_COAP_SERVER_PENDING_ALLOCATOR_STATIC)
	void *ptr;
	int ret;

	if (len > COAP_SERVER_WIRE_MESSAGE_SIZE) {
		return NULL;
	}

	ret = k_mem_slab_alloc(&pending_data, &ptr, K_NO_WAIT);
	if (ret < 0) {
		return NULL;
	}

	return ptr;
#elif defined(CONFIG_COAP_SERVER_PENDING_ALLOCATOR_SYSTEM_HEAP)
	return k_malloc(len);
#else
	ARG_UNUSED(len);

	return NULL;
#endif
}

static inline void coap_server_free(void *ptr)
{
#if defined(CONFIG_COAP_SERVER_PENDING_ALLOCATOR_STATIC)
	k_mem_slab_free(&pending_data, ptr);
#elif defined(CONFIG_COAP_SERVER_PENDING_ALLOCATOR_SYSTEM_HEAP)
	k_free(ptr);
#else
	ARG_UNUSED(ptr);
#endif
}

/* OSCORE protection mode for coap_service_send_internal */
enum coap_oscore_protect_mode {
	OSCORE_PROTECT_CACHE, /* Normal operation: cache exchange and protect if applicable */
	OSCORE_PROTECT_SKIP,  /* Skip OSCORE protection entirely */
	OSCORE_PROTECT_FORCE, /* Force OSCORE protection regardless of exchange state */
};

struct coap_oscore_protect_params {
	enum coap_oscore_protect_mode mode;
#if defined(CONFIG_COAP_OSCORE)
	struct coap_oscore_context *ctx;
	/* The message is for a resource that requires OSCORE: not sent unprotected. */
	bool required;
#endif /* CONFIG_COAP_OSCORE */
};

static int coap_service_send_internal(const struct coap_service *service,
				      const struct coap_packet *cpkt,
				      const struct net_sockaddr *addr, net_socklen_t addr_len,
				      const struct coap_transmission_parameters *params,
				      struct coap_oscore_protect_params *oscore_params);

#if defined(CONFIG_COAP_OSCORE)
/* An Empty Acknowledgment or Reset belongs to the messaging layer, which OSCORE
 * does not protect (RFC 8613, section 4.2). The Code field is compared as
 * received: coap_header_get_code() reports a code it does not know as 0.00.
 */
static bool is_empty_ack_or_reset(const struct coap_packet *cpkt)
{
	uint8_t type = coap_header_get_type(cpkt);

	return cpkt->data[1] == COAP_CODE_EMPTY &&
	       (type == COAP_TYPE_ACK || type == COAP_TYPE_RESET);
}

static int init_error_response_packet(struct coap_packet *response,
				      const struct coap_packet *request, uint8_t code, uint8_t *buf,
				      size_t buf_len)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(request, token);
	uint16_t id = coap_header_get_id(request);
	uint8_t request_type = coap_header_get_type(request);
	uint8_t type = (request_type == COAP_TYPE_CON) ? COAP_TYPE_ACK : COAP_TYPE_NON_CON;

	/* RFC 7252, section 4.2: an Acknowledgment or Reset is never answered. */
	if (request_type == COAP_TYPE_ACK || request_type == COAP_TYPE_RESET) {
		return -EINVAL;
	}

	return coap_packet_init(response, buf, buf_len, COAP_VERSION_1, type, tkl, token, code, id);
}

/* Send an error response. It is protected with ctx, or sent as a plain CoAP
 * message if ctx is NULL.
 */
static int send_error_response(const struct coap_service *service,
			       const struct coap_packet *request, uint8_t code,
			       const struct net_sockaddr *client_addr,
			       net_socklen_t client_addr_len, uint8_t *buf, size_t buf_len,
			       struct coap_oscore_context *ctx)
{
	struct coap_oscore_protect_params oscore_params = {
		.mode = (ctx != NULL) ? OSCORE_PROTECT_FORCE : OSCORE_PROTECT_SKIP,
		.ctx = ctx,
	};
	struct coap_packet response;
	int ret;

	ret = init_error_response_packet(&response, request, code, buf, buf_len);
	if (ret < 0) {
		return ret;
	}

	return coap_service_send_internal(service, &response, client_addr, client_addr_len, NULL,
					  &oscore_params);
}

/* RFC 8613 Appendix B.1.2: after a reboot with a reused context the recipient replay
 * window is lost. Answer the offending request with a 4.01 Unauthorized carrying a fresh
 * Echo option and protect it with OSCORE so the client can prove freshness by echoing the
 * value back, allowing the replay window to be re-synchronized.
 */
static int send_oscore_echo_challenge(const struct coap_service *service,
				      const struct coap_packet *request,
				      const struct net_sockaddr *client_addr,
				      net_socklen_t client_addr_len, uint8_t *buf, size_t buf_len,
				      struct coap_oscore_context *ctx)
{
	uint8_t echo_val[OSCORE_ECHO_CHALLENGE_LEN];
	struct coap_packet response;
	psa_status_t status;
	int ret;

	/* RFC 9175: the Echo value must be unpredictable, hence the PSA CSPRNG (already
	 * pulled in by OSCORE's PSA Crypto dependency).
	 */
	status = psa_generate_random(echo_val, sizeof(echo_val));
	if (status != PSA_SUCCESS) {
		LOG_ERR("Failed to generate OSCORE Echo challenge (%d)", status);
		return -EIO;
	}

	ret = init_error_response_packet(&response, request, COAP_RESPONSE_CODE_UNAUTHORIZED, buf,
					 buf_len);
	if (ret < 0) {
		return ret;
	}

	/* The Echo option is class E (inner); uoscore caches its value while in the
	 * ECHO_VERIFY state so the next request can be validated for freshness.
	 */
	ret = coap_packet_append_option(&response, COAP_OPTION_ECHO, echo_val, sizeof(echo_val));
	if (ret < 0) {
		return ret;
	}

	/* Use coap_service_send_internal with FORCE mode to bypass exchange cache logic
	 * and ensure OSCORE protection is applied regardless of exchange state.
	 */
	struct coap_oscore_protect_params oscore_params = {
		.mode = OSCORE_PROTECT_FORCE,
		.ctx = ctx,
	};
	ret = coap_service_send_internal(service, &response, client_addr, client_addr_len, NULL,
					  &oscore_params);

	if (ret == 0) {
		LOG_DBG("Sent OSCORE Echo challenge for replay window synchronization");
	}

	return ret;
}
#endif /* CONFIG_COAP_OSCORE */

/* An observer's registration came in on the request being handled, if any:
 * its notifications are sent from the same local address and interface.
 */
static void coap_service_save_observer_local(const struct coap_service *service,
					     const struct coap_observer *obs)
{
	size_t idx = obs - service->data->observers;

	service->data->observer_local_addr[idx] = service->data->current_local_addr;
	service->data->observer_local_ifindex[idx] = service->data->current_local_ifindex;
}

static void coap_service_clear_observer(const struct coap_service *service,
					struct coap_observer *obs)
{
	size_t idx = obs - service->data->observers;

	memset(obs, 0, sizeof(*obs));
	service->data->observer_local_addr[idx].ss_family = NET_AF_UNSPEC;
	service->data->observer_local_ifindex[idx] = 0;
}

/* RFC 7641, section 4.2: a 2.xx notification has an Observe option, any other
 * notification does not.
 */
static bool coap_is_notification(const struct coap_packet *cpkt)
{
	uint8_t type = coap_header_get_type(cpkt);

	return coap_get_option_int(cpkt, COAP_OPTION_OBSERVE) >= 0 ||
	       ((type == COAP_TYPE_CON || type == COAP_TYPE_NON_CON) &&
		(coap_header_get_code(cpkt) >> 5) >= 4U);
}

/* The local address and interface to send a message from: those of its
 * observer's registration for a notification, else those of the request being
 * handled. Either may be unset, and the OS then picks.
 */
static void coap_service_local_endpoint(const struct coap_service *service,
					const struct coap_packet *cpkt,
					const struct net_sockaddr *addr,
					struct net_sockaddr_storage *local_addr, int *local_ifindex)
{
	const struct coap_observer *obs = NULL;

	if (addr != NULL && coap_is_notification(cpkt)) {
		uint8_t token[COAP_TOKEN_MAX_LEN];
		uint8_t tkl = coap_header_get_token(cpkt, token);

		obs = coap_find_observer(service->data->observers, MAX_OBSERVERS, addr, token,
					 tkl);
	}

	if (obs != NULL) {
		size_t idx = obs - service->data->observers;

		*local_addr = service->data->observer_local_addr[idx];
		*local_ifindex = service->data->observer_local_ifindex[idx];
	} else {
		*local_addr = service->data->current_local_addr;
		*local_ifindex = service->data->current_local_ifindex;
	}
}

static int coap_service_remove_observer(const struct coap_service *service,
					struct coap_resource *resource,
					const struct net_sockaddr *addr, const uint8_t *token,
					uint8_t tkl)
{
	struct coap_observer *obs;

	/* A token of length zero is still a token when the caller has one,
	 * so a NULL token is what says the token is not known.
	 */
	if (token != NULL && addr != NULL) {
		/* Prefer addr+token to find the observer */
		obs = coap_find_observer(service->data->observers, MAX_OBSERVERS, addr, token, tkl);
	} else if (token != NULL && tkl > 0) {
		/* Then try to find the observer by token */
		obs = coap_find_observer_by_token(service->data->observers, MAX_OBSERVERS, token,
						  tkl);
	} else if (addr != NULL) {
		obs = coap_find_observer_by_addr(service->data->observers, MAX_OBSERVERS, addr);
	} else {
		/* Either a token or an address is required */
		return -EINVAL;
	}

	if (obs == NULL) {
		return 0;
	}

	if (resource == NULL) {
		COAP_SERVICE_FOREACH_RESOURCE(service, it) {
			if (coap_remove_observer(it, obs)) {
				coap_service_clear_observer(service, obs);
				return 1;
			}
		}
	} else if (coap_remove_observer(resource, obs)) {
		coap_service_clear_observer(service, obs);
		return 1;
	}

	return 0;
}

/* RFC 7252, section 4.2: a Reset is Empty, and an Acknowledgment is Empty or
 * carries a response. Anything else is silently ignored.
 */
static bool ack_or_reset_is_valid(const struct coap_packet *cpkt, uint8_t type)
{
	uint8_t code = coap_header_get_raw_code(cpkt);
	uint8_t code_class = code >> 5;

	if (code == COAP_CODE_EMPTY) {
		return true;
	}

	return type == COAP_TYPE_ACK && (code_class == 2U || code_class == 4U || code_class == 5U);
}

/* Class 0 with a non-zero detail is a request, also when the method is unknown,
 * which is answered with an error response rather than a Reset.
 */
static bool code_is_request(const struct coap_packet *cpkt)
{
	uint8_t code = coap_header_get_raw_code(cpkt);

	return code != COAP_CODE_EMPTY && (code >> 5) == 0U;
}

static int coap_server_process(int sock_fd)
{
	static uint8_t buf[COAP_SERVER_WIRE_MESSAGE_SIZE];
	static union {
		struct net_cmsghdr hdr;
		uint8_t buf[NET_CMSG_SPACE(sizeof(struct net_in6_pktinfo))];
	} cmsg_storage;
	uint8_t *cmsg_buf = cmsg_storage.buf;

	struct net_sockaddr_storage client_addr = { 0 };
	struct net_sockaddr_storage local_addr = { 0 };
	int local_ifindex = 0;
	net_socklen_t client_addr_len;
	struct net_iovec io_vec;
	struct net_msghdr msg;
	struct net_cmsghdr *cmsg;
	struct coap_service *service = NULL;
	struct coap_packet request;
	struct coap_pending *pending;
	struct coap_option options[MAX_OPTIONS] = { 0 };
	uint8_t opt_num = MAX_OPTIONS;
	bool request_has_oscore = false;
	uint8_t type;
	ssize_t received;
	int ret;
	int flags = ZSOCK_MSG_DONTWAIT;
#if defined(CONFIG_COAP_OSCORE)
	struct coap_oscore_context *oscore_ctx = NULL;
#endif
	bool secure = false;
	bool have_pktinfo = false;

	if (IS_ENABLED(CONFIG_COAP_SERVER_TRUNCATE_MSGS)) {
		flags |= ZSOCK_MSG_TRUNC;
	}

	/* DTLS can't use recvmsg()/PKTINFO; this also finds the service for the later lookup.
	 * sock_fd/secure/pktinfo_supported are set by coap_service_start() under this
	 * same lock.
	 */
	(void)k_mutex_lock(&lock, K_FOREVER);
	COAP_SERVICE_FOREACH(svc) {
		if (svc->data->sock_fd == sock_fd) {
			service = svc;
			secure = svc->data->secure;
			have_pktinfo = !secure && svc->data->pktinfo_supported;
			break;
		}
	}
	(void)k_mutex_unlock(&lock);

	if (!have_pktinfo) {
		net_socklen_t addrlen = sizeof(client_addr);

		received = zsock_recvfrom(sock_fd, buf, sizeof(buf), flags,
					  net_sad(&client_addr), &addrlen);
		client_addr_len = addrlen;
	} else {
		io_vec.iov_base = buf;
		io_vec.iov_len = sizeof(buf);

		/* Clear this every call, or an old cmsg value could get reused by mistake. */
		memset(cmsg_buf, 0, sizeof(cmsg_storage.buf));

		memset(&msg, 0, sizeof(msg));
		msg.msg_name = net_sad(&client_addr);
		msg.msg_namelen = sizeof(client_addr);
		msg.msg_iov = &io_vec;
		msg.msg_iovlen = 1;
		msg.msg_control = cmsg_buf;
		msg.msg_controllen = sizeof(cmsg_storage.buf);

		received = zsock_recvmsg(sock_fd, &msg, flags);
		client_addr_len = msg.msg_namelen;
	}

	if (received < 0) {
		if (errno == EWOULDBLOCK) {
			return 0;
		}

		LOG_ERR("Failed to process client request (%d)", -errno);
		return -errno;
	}

	/* Find out which local address the request came in on, so we can reply
	 * from it. net_sockaddr_storage is only big enough for the largest
	 * address family this build supports, so casting it to a disabled
	 * family's type would write out of bounds. IS_ENABLED() prevents that:
	 * the compiler sees a disabled family's branch as dead code and drops it.
	 * For a multicast address, only the family and the interface are kept:
	 * replying "from" a multicast address makes no sense, so the address stays
	 * unspecified and the OS picks one that the interface owns.
	 */
	for (cmsg = (have_pktinfo ? NET_CMSG_FIRSTHDR(&msg) : NULL); cmsg != NULL;
	     cmsg = NET_CMSG_NXTHDR(&msg, cmsg)) {
		if (IS_ENABLED(CONFIG_NET_IPV6) && cmsg->cmsg_level == NET_IPPROTO_IPV6 &&
		    cmsg->cmsg_type == ZSOCK_IPV6_PKTINFO &&
		    cmsg->cmsg_len == NET_CMSG_LEN(sizeof(struct net_in6_pktinfo))) {
			struct net_in6_pktinfo *info =
				(struct net_in6_pktinfo *)NET_CMSG_DATA(cmsg);
			struct net_sockaddr_in6 *addr6 = (struct net_sockaddr_in6 *)&local_addr;

			addr6->sin6_family = NET_AF_INET6;
			if (!net_ipv6_is_addr_mcast(&info->ipi6_addr)) {
				memcpy(&addr6->sin6_addr, &info->ipi6_addr,
				       sizeof(addr6->sin6_addr));
			}
			local_ifindex = (int)info->ipi6_ifindex;
		} else if (IS_ENABLED(CONFIG_NET_IPV4) && cmsg->cmsg_level == NET_IPPROTO_IP &&
			   cmsg->cmsg_type == ZSOCK_IP_PKTINFO &&
			   cmsg->cmsg_len == NET_CMSG_LEN(sizeof(struct net_in_pktinfo))) {
			struct net_in_pktinfo *info =
				(struct net_in_pktinfo *)NET_CMSG_DATA(cmsg);
			struct net_sockaddr_in *addr4 = (struct net_sockaddr_in *)&local_addr;

			addr4->sin_family = NET_AF_INET;
			if (!net_ipv4_is_addr_mcast(&info->ipi_addr)) {
				memcpy(&addr4->sin_addr, &info->ipi_addr, sizeof(addr4->sin_addr));
			}
			local_ifindex = (int)info->ipi_ifindex;
		}
	}

	ret = coap_packet_parse(&request, buf, MIN(received, sizeof(buf)), options, opt_num);
	if (ret < 0) {
		LOG_ERR("Failed To parse coap message (%d)", ret);
		return ret;
	}

	/* RFC 7252, section 3: a message with an unknown version number is
	 * silently ignored.
	 */
	if (coap_header_get_version(&request) != COAP_VERSION_1) {
		LOG_DBG("Ignoring message with unknown version %u",
			coap_header_get_version(&request));
		return 0;
	}

	uint16_t unsupported_opt;

#if defined(CONFIG_COAP_OSCORE)
	request_has_oscore = coap_oscore_msg_has_oscore(&request);
#endif

	if (request_has_oscore && coap_packet_is_request(&request)) {
		/* RFC 8613 Section 8.2: the outer Class E options of an OSCORE request
		 * are discarded, so its options are checked once it is decrypted.
		 */
		ret = 0;
	} else {
		/* RFC 7252 Section 5.4.1: Check for unsupported critical options before
		 * processing.
		 */
		ret = coap_check_unsupported_critical_options(&request, &unsupported_opt);
	}

	if (ret == -ENOTSUP) {
		/* RFC 7252 Section 5.4.1: Handle unrecognized critical option */
		uint8_t msg_type = coap_header_get_type(&request);

		LOG_WRN("Unsupported critical option %u in message", unsupported_opt);

		if (coap_packet_is_request(&request)) {
			if (msg_type == COAP_TYPE_CON) {
				/* RFC 7252 Section 5.4.1: CON request with unrecognized critical
				 * option MUST return 4.02 (Bad Option) response.
				 */
				struct coap_packet response;
				uint8_t response_buf[COAP_TOKEN_MAX_LEN + 4U];

				ret = coap_ack_init(&response, &request, response_buf,
						    sizeof(response_buf),
						    COAP_RESPONSE_CODE_BAD_OPTION);
				if (ret < 0) {
					LOG_ERR("Failed to init Bad Option response (%d)", ret);
					return ret;
				}

				ret = zsock_sendto(sock_fd, response.data, response.offset, 0,
						   net_sad(&client_addr), client_addr_len);
				if (ret < 0) {
					LOG_ERR("Failed to send Bad Option response (%d)", -errno);
					return -errno;
				}

				LOG_DBG("Sent 4.02 Bad Option for unsupported critical option %u",
					unsupported_opt);
				return 0;
			}

			/* RFC 7252 Section 5.4.1: NON request with unrecognized critical
			 * option MUST be rejected (silently dropped, optionally send RST).
			 * We choose to silently drop as per RFC 7252 Section 4.3.
			 */
			LOG_DBG("Rejected NON request with unsupported critical option %u",
				unsupported_opt);
			return 0;
		}

		/* RFC 7252 Section 5.4.1: Response with unrecognized critical option
		 * MUST be rejected. Since this is the server, we shouldn't normally
		 * receive responses, but handle it defensively.
		 */
		if (msg_type == COAP_TYPE_CON) {
			/* Send RST for CON response */
			struct coap_packet rst;
			uint8_t rst_buf[COAP_FIXED_HEADER_SIZE + COAP_TOKEN_MAX_LEN];

			ret = coap_rst_init(&rst, &request, rst_buf, sizeof(rst_buf));
			if (ret < 0) {
				LOG_ERR("Failed to init RST (%d)", ret);
				return ret;
			}

			ret = zsock_sendto(sock_fd, rst.data, rst.offset, 0, net_sad(&client_addr),
					   client_addr_len);
			if (ret < 0) {
				LOG_ERR("Failed to send RST (%d)", -errno);
				return -errno;
			}

			LOG_DBG("Sent RST for response with unsupported critical option %u",
				unsupported_opt);
		}
		/* For NON/ACK responses, silently drop */
		return 0;
	}

	(void)k_mutex_lock(&lock, K_FOREVER);

	if (service == NULL) {
		ret = -ENOENT;
		goto unlock;
	}

	service->data->current_local_addr = local_addr;
	service->data->current_local_ifindex = local_ifindex;

	type = coap_header_get_type(&request);

	if (received > sizeof(buf) ||
	    (!request_has_oscore && received > CONFIG_COAP_SERVER_MESSAGE_SIZE)) {
		/* The message was truncated or exceeds the plaintext CoAP limit. */
		struct coap_packet response;
		uint8_t token[COAP_TOKEN_MAX_LEN];
		uint8_t tkl = coap_header_get_token(&request, token);
		uint16_t id = coap_header_get_id(&request);

		if (type == COAP_TYPE_CON) {
			type = COAP_TYPE_ACK;
		} else {
			type = COAP_TYPE_NON_CON;
		}

		ret = coap_packet_init(&response, buf, sizeof(buf), COAP_VERSION_1, type, tkl,
				       token, COAP_RESPONSE_CODE_REQUEST_TOO_LARGE, id);
		if (ret < 0) {
			LOG_ERR("Failed to init response (%d)", ret);
			goto unlock;
		}

		ret = coap_append_option_int(&response, COAP_OPTION_SIZE1,
					     CONFIG_COAP_SERVER_MESSAGE_SIZE);
		if (ret < 0) {
			LOG_ERR("Failed to add SIZE1 option (%d)", ret);
			goto unlock;
		}

		ret = coap_service_send(service, &response, net_sad(&client_addr), client_addr_len,
					NULL);
		if (ret < 0) {
			LOG_ERR("Failed to reply \"Request Entity Too Large\" (%d)", ret);
			goto unlock;
		}

		goto unlock;
	}

#if defined(CONFIG_COAP_OSCORE)
	/* RFC 8613 Section 2: Validate OSCORE message format */
	ret = coap_oscore_validate_msg(&request);
	if (ret < 0) {
		/* Malformed OSCORE message - reject per RFC 8613 Section 2 */
		LOG_ERR("Malformed OSCORE message");
		ret = -EBADMSG;
		goto unlock;
	}

	if (request_has_oscore && service->data->oscore_exchange_cache == NULL) {
		/* Service is not OSCORE-enabled (no exchange cache), so it can neither
		 * track the exchange nor protect a response. Reject the unsupported
		 * critical option instead of decrypting a request we cannot answer.
		 */
		LOG_WRN("OSCORE request on non-OSCORE service %s, rejecting", service->name);
		(void)send_error_response(service, &request, COAP_RESPONSE_CODE_BAD_OPTION,
					  net_sad(&client_addr), client_addr_len, buf, sizeof(buf),
					  NULL);
		ret = -ENOTSUP;
		goto unlock;
	}

	if (request_has_oscore) {
		static uint8_t decrypted_buf[CONFIG_COAP_SERVER_MESSAGE_SIZE];
		uint32_t decrypted_len = sizeof(decrypted_buf);
		uint8_t error_code = COAP_RESPONSE_CODE_BAD_REQUEST;
		bool needs_echo_challenge = false;

		ret = coap_oscore_verify(&request, buf, received, decrypted_buf, &decrypted_len,
					 &oscore_ctx, &error_code, &needs_echo_challenge);
		if (ret < 0) {
			if (needs_echo_challenge) {
				/* RFC 8613 Appendix B.1.2: re-synchronize the recipient replay
				 * window by challenging the client with a protected Echo option.
				 */
				LOG_DBG("OSCORE replay window desync, sending Echo challenge");
				(void)send_oscore_echo_challenge(
					service, &request, net_sad(&client_addr), client_addr_len,
					buf, sizeof(buf), oscore_ctx);
			} else if ((ret == -ENOTSUP) &&
				   (coap_header_get_type(&request) != COAP_TYPE_CON)) {
				/* RFC 7252 Section 5.4.1: a NON request with a repeated or
				 * too long OSCORE option is rejected silently.
				 */
				LOG_DBG("Rejected NON request with a bad OSCORE option");
			} else {
				/* RFC 8613 Section 8.2: OSCORE errors are sent as simple CoAP
				 * responses without OSCORE processing
				 */
				(void)send_error_response(service, &request, error_code,
							  net_sad(&client_addr), client_addr_len,
							  buf, sizeof(buf), NULL);
			}
			goto unlock;
		}

		memcpy(buf, decrypted_buf, decrypted_len);
		received = decrypted_len;

		ret = coap_packet_parse(&request, buf, received, options, opt_num);
		if (ret < 0) {
			LOG_ERR("Failed to parse decrypted CoAP message (%d)", ret);
			goto unlock;
		}

		LOG_DBG("OSCORE request verified and decrypted");

		/* The options of the inner message are only visible now. */
		ret = coap_check_unsupported_critical_options(&request, &unsupported_opt);
		if (ret == -ENOTSUP) {
			LOG_WRN("Unsupported critical option %u in OSCORE request",
				unsupported_opt);

			if (coap_header_get_type(&request) == COAP_TYPE_CON) {
				/* RFC 8613 Section 8.2: an error from processing a
				 * verified request is sent as a protected response.
				 */
				(void)send_error_response(service, &request,
							  COAP_RESPONSE_CODE_BAD_OPTION,
							  net_sad(&client_addr), client_addr_len,
							  buf, sizeof(buf), oscore_ctx);
			}

			goto unlock;
		}

		/* RFC 8613 Section 8.3: Track OSCORE exchanges to protect responses */
		uint8_t token[COAP_TOKEN_MAX_LEN];
		uint8_t tkl = coap_header_get_token(&request, token);

		/* A registration needs the exchange as well: its response is not
		 * found by the observer if the resource is not observable or no
		 * observer could be added.
		 */
		ret = coap_oscore_exchange_add(service->data->oscore_exchange_cache,
					       net_sad(&client_addr), client_addr_len, token, tkl,
					       oscore_ctx);
		if (ret < 0) {
			if (ret == -ENOMEM) {
				LOG_WRN("OSCORE exchange full. Sending 5.03 Service Unavailable "
					"to client");
				(void)send_error_response(service, &request,
							  COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE,
							  net_sad(&client_addr), client_addr_len,
							  buf, sizeof(buf), oscore_ctx);
				ret = -ENOMEM;
				goto unlock;
			}

			LOG_ERR("Failed to add OSCORE exchange entry (%d)", ret);
			ret = -EINVAL;
			goto unlock;
		}

		/* For the resource handler, and for the observer of a registration. */
		request.oscore_ctx = oscore_ctx;

	} else if (service->oscore_required && !is_empty_ack_or_reset(&request)) {
		LOG_WRN("Service requires OSCORE but request is not protected");
		(void)send_error_response(service, &request, COAP_RESPONSE_CODE_UNAUTHORIZED,
					  net_sad(&client_addr), client_addr_len, buf, sizeof(buf),
					  NULL);
		ret = -EACCES;
		goto unlock;
	}
#endif /* CONFIG_COAP_OSCORE */

	type = coap_header_get_type(&request);

	if (type == COAP_TYPE_ACK || type == COAP_TYPE_RESET) {
		if (!ack_or_reset_is_valid(&request, type)) {
			LOG_WRN("Ignoring type %d with code 0x%02x", type,
				coap_header_get_raw_code(&request));
			ret = -EINVAL;
			goto unlock;
		}

		/* RFC 7252, section 4.4: matched by message ID and endpoint. */
		pending = coap_pending_received_from(&request, net_sad(&client_addr),
						     service->data->pending, MAX_PENDINGS);
		if (pending == NULL) {
			LOG_WRN("Unexpected type %d without pending packet", type);
			ret = -EINVAL;
			goto unlock;
		}

		if (type == COAP_TYPE_RESET) {
			/* A reset is an empty message, so it carries no token
			 * that could say which observer it is about. It answers
			 * a pending notification, and the address is what
			 * identifies the observer that has gone away.
			 */
			coap_service_remove_observer(service, NULL, net_sad(&client_addr), NULL,
						     0U);
		}

		coap_server_free(pending->data);
		coap_pending_clear(pending);
		goto unlock;
	}

	/* RFC 7252, sections 4.2 and 4.3: a server only handles requests. A
	 * Confirmable message that is Empty (a CoAP ping), carries a response or
	 * has a code of a reserved class is rejected with a Reset, a
	 * Non-confirmable one is ignored.
	 */
	if (!code_is_request(&request)) {
		if (type == COAP_TYPE_CON) {
			uint8_t rst_buf[COAP_FIXED_HEADER_SIZE];
			struct coap_packet rst;

			ret = coap_rst_init(&rst, &request, rst_buf, sizeof(rst_buf));
			if (ret < 0) {
				LOG_ERR("Failed to init RST (%d)", ret);
				goto unlock;
			}

			ret = coap_service_send(service, &rst, net_sad(&client_addr),
						client_addr_len, NULL);
		} else {
			ret = -EINVAL;
		}

		goto unlock;
	}

	if (IS_ENABLED(CONFIG_COAP_SERVER_WELL_KNOWN_CORE) &&
	    coap_header_get_code(&request) == COAP_METHOD_GET &&
	    coap_uri_path_match(COAP_WELL_KNOWN_CORE_PATH, options, opt_num)) {
		uint8_t well_known_buf[CONFIG_COAP_SERVER_MESSAGE_SIZE];
		struct coap_packet response;

		ret = coap_well_known_core_get_len(service->res_begin,
						   COAP_SERVICE_RESOURCE_COUNT(service),
						   &request, &response,
						   well_known_buf, sizeof(well_known_buf));
		if (ret < 0) {
			LOG_ERR("Failed to build well known core for %s (%d)", service->name, ret);
			goto unlock;
		}

		ret = coap_service_send(service, &response, net_sad(&client_addr), client_addr_len,
					NULL);
	} else {
		ret = coap_handle_request_len(&request, service->res_begin,
					      COAP_SERVICE_RESOURCE_COUNT(service), options,
					      opt_num, net_sad(&client_addr), client_addr_len);

#if defined(CONFIG_COAP_OSCORE)
		if (ret == -EACCES) {
			/* Answered like a request without OSCORE to a service that requires it. */
			ret = send_error_response(service, &request,
						  COAP_RESPONSE_CODE_UNAUTHORIZED,
						  net_sad(&client_addr), client_addr_len, buf,
						  sizeof(buf), oscore_ctx);
			if (oscore_ctx != NULL) {
				/* The 4.01 ends the exchange of a protected request. */
				coap_oscore_finish_exchange(service->data->oscore_exchange_cache,
							    &request, net_sad(&client_addr),
							    client_addr_len);
			}

			goto unlock;
		}
#endif

		/* Translate errors to response codes */
		switch (ret) {
		case -ENOENT:
			ret = COAP_RESPONSE_CODE_NOT_FOUND;
			break;
		case -ENOTSUP:
			ret = COAP_RESPONSE_CODE_BAD_REQUEST;
			break;
		case -EPERM:
			ret = COAP_RESPONSE_CODE_NOT_ALLOWED;
			break;
		}

		/* Shortcut for replying a code without a body */
		if (ret > 0 && type == COAP_TYPE_CON) {
			/* Minimal sized ack buffer */
			uint8_t ack_buf[COAP_TOKEN_MAX_LEN + 4U];
			struct coap_packet ack;

			ret = coap_ack_init(&ack, &request, ack_buf, sizeof(ack_buf), (uint8_t)ret);
			if (ret < 0) {
				LOG_ERR("Failed to init ACK (%d)", ret);
				goto unlock;
			}

			ret = coap_service_send(service, &ack, net_sad(&client_addr),
						client_addr_len, NULL);
		}
	}

unlock:
#if defined(CONFIG_COAP_OSCORE)
	if (oscore_ctx != NULL) {
		/* Release the reference taken by coap_oscore_verify() */
		coap_oscore_context_dec_refcount(oscore_ctx);
	}
#endif

	if (service != NULL) {
		/* Reset this so a later unrelated send doesn't reuse it by mistake. */
		service->data->current_local_addr.ss_family = NET_AF_UNSPEC;
		service->data->current_local_ifindex = 0;
	}

	(void)k_mutex_unlock(&lock);

	return ret;
}

/* Send from local_addr on interface ifindex (0 if unknown) via sendmsg()+PKTINFO
 * on sock_fd, or plain sendto() if local_addr is unset. An unspecified address
 * with a non-zero ifindex picks only the interface.
 */
static int coap_server_sendto(int sock_fd, const struct net_sockaddr_storage *local_addr,
			      int ifindex, const void *data, size_t len,
			      const struct net_sockaddr *dst_addr, net_socklen_t dst_addr_len)
{
	union {
		struct net_cmsghdr hdr;
		uint8_t buf[NET_CMSG_SPACE(sizeof(struct net_in6_pktinfo))];
	} cmsg_storage = { 0 };
	struct net_cmsghdr *cmsg = &cmsg_storage.hdr;
	struct net_iovec io_vec = { .iov_base = (void *)data, .iov_len = len };
	struct net_msghdr msg = {
		.msg_name = (void *)dst_addr,
		.msg_namelen = dst_addr_len,
		.msg_iov = &io_vec,
		.msg_iovlen = 1,
		.msg_control = cmsg_storage.buf,
		.msg_controllen = sizeof(cmsg_storage.buf),
	};

	if (local_addr == NULL || local_addr->ss_family == NET_AF_UNSPEC) {
		return zsock_sendto(sock_fd, data, len, 0, dst_addr, dst_addr_len);
	}

	/* local_addr is only sized for the largest address family this build
	 * supports, so each cast below is only reachable, and only safe, when
	 * that family is actually enabled (see the matching comment in
	 * coap_server_process()).
	 */
	if (IS_ENABLED(CONFIG_NET_IPV6) && local_addr->ss_family == NET_AF_INET6) {
		struct net_in6_pktinfo info = {
			.ipi6_addr = ((const struct net_sockaddr_in6 *)local_addr)->sin6_addr,
			.ipi6_ifindex = (unsigned int)ifindex,
		};

		cmsg->cmsg_level = NET_IPPROTO_IPV6;
		cmsg->cmsg_type = ZSOCK_IPV6_PKTINFO;
		cmsg->cmsg_len = NET_CMSG_LEN(sizeof(info));
		memcpy(NET_CMSG_DATA(cmsg), &info, sizeof(info));
		msg.msg_controllen = NET_CMSG_SPACE(sizeof(info));
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && local_addr->ss_family == NET_AF_INET) {
		struct net_in_pktinfo info = {
			.ipi_ifindex = (unsigned int)ifindex,
			.ipi_spec_dst = ((const struct net_sockaddr_in *)local_addr)->sin_addr,
		};

		cmsg->cmsg_level = NET_IPPROTO_IP;
		cmsg->cmsg_type = ZSOCK_IP_PKTINFO;
		cmsg->cmsg_len = NET_CMSG_LEN(sizeof(info));
		memcpy(NET_CMSG_DATA(cmsg), &info, sizeof(info));
		msg.msg_controllen = NET_CMSG_SPACE(sizeof(info));
	}

	return zsock_sendmsg(sock_fd, &msg, 0);
}

static void coap_server_retransmit(void)
{
	struct coap_pending *pending;
	int64_t remaining;
	int64_t now = k_uptime_get();
	int ret;

	(void)k_mutex_lock(&lock, K_FOREVER);

	COAP_SERVICE_FOREACH(service) {
		if (service->data->sock_fd < 0) {
			continue;
		}

		pending = coap_pending_next_to_expire(service->data->pending, MAX_PENDINGS);
		if (pending == NULL) {
			/* No work to be done */
			continue;
		}

		/* Check if the pending request has expired */
		remaining = pending->t0 + pending->timeout - now;
		if (remaining > 0) {
			continue;
		}

		if (coap_pending_cycle(pending)) {
			size_t idx = pending - service->data->pending;
			bool secure = service->data->secure;
			struct net_sockaddr_storage *local_addr =
				secure ? NULL : &service->data->pending_local_addr[idx];

			ret = coap_server_sendto(service->data->sock_fd, local_addr,
						 service->data->pending_local_ifindex[idx],
						 pending->data, pending->len, &pending->addr,
						 ADDRLEN(&pending->addr));
			if (ret < 0) {
				LOG_ERR("Failed to send pending retransmission for %s (%d)",
					service->name, ret);
			}
			__ASSERT_NO_MSG(ret < 0 || ret == pending->len);
		} else {
			LOG_WRN("Packet retransmission failed for %s", service->name);

			coap_service_remove_observer(service, NULL,
						     net_sad(&pending->addr_storage), NULL, 0U);
			coap_server_free(pending->data);
			coap_pending_clear(pending);
		}
	}

	(void)k_mutex_unlock(&lock);
}

static int coap_server_poll_timeout(void)
{
	struct coap_pending *pending;
	int64_t result = INT64_MAX;
	int64_t remaining;
	int64_t now = k_uptime_get();

	COAP_SERVICE_FOREACH(svc) {
		if (svc->data->sock_fd < 0) {
			continue;
		}

		pending = coap_pending_next_to_expire(svc->data->pending, MAX_PENDINGS);
		if (pending == NULL) {
			continue;
		}

		remaining = pending->t0 + pending->timeout - now;
		if (result > remaining) {
			result = remaining;
		}
	}

	if (result == INT64_MAX) {
		return -1;
	}

	return MAX(result, 0);
}

static void coap_server_update_services(void)
{
	if (zvfs_eventfd_write(control_sock, 1)) {
		LOG_ERR("Failed to notify server thread (%d)", errno);
	}
}

static inline bool coap_service_in_section(const struct coap_service *service)
{
	STRUCT_SECTION_START_EXTERN(coap_service);
	STRUCT_SECTION_END_EXTERN(coap_service);

	return STRUCT_SECTION_START(coap_service) <= service &&
	       STRUCT_SECTION_END(coap_service) > service;
}

static inline void coap_service_raise_event(const struct coap_service *service, uint64_t mgmt_event)
{
#if defined(CONFIG_NET_MGMT_EVENT_INFO)
	const struct net_event_coap_service net_event = {
		.service = service,
	};

	net_mgmt_event_notify_with_info(mgmt_event, NULL, (void *)&net_event, sizeof(net_event));
#else
	ARG_UNUSED(service);

	net_mgmt_event_notify(mgmt_event, NULL);
#endif
}

int coap_service_start(const struct coap_service *service)
{
	int ret;
	int pktinfo_ret;

	uint8_t af;
	net_socklen_t len;
	struct net_sockaddr_storage addr_storage;
	union {
		struct net_sockaddr *addr;
		struct net_sockaddr_in *addr4;
		struct net_sockaddr_in6 *addr6;
	} addr_ptrs = {
		.addr = (struct net_sockaddr *)&addr_storage,
	};
	int proto = NET_IPPROTO_UDP;

	if (!coap_service_in_section(service)) {
		__ASSERT_NO_MSG(false);
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);

	if (service->data->sock_fd >= 0) {
		ret = -EALREADY;
		goto end;
	}

	/* set the default address (in6addr_any / NET_INADDR_ANY are all 0) */
	addr_storage = (struct net_sockaddr_storage){0};
	if (IS_ENABLED(CONFIG_NET_IPV6) && service->host != NULL &&
	    zsock_inet_pton(NET_AF_INET6, service->host, &addr_ptrs.addr6->sin6_addr) == 1) {
		/* if a literal IPv6 address is provided as the host, use IPv6 */
		af = NET_AF_INET6;
		len = sizeof(struct net_sockaddr_in6);

		addr_ptrs.addr6->sin6_family = NET_AF_INET6;
		addr_ptrs.addr6->sin6_port = net_htons(*service->port);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && service->host != NULL &&
		   zsock_inet_pton(NET_AF_INET, service->host, &addr_ptrs.addr4->sin_addr) == 1) {
		/* if a literal IPv4 address is provided as the host, use IPv4 */
		af = NET_AF_INET;
		len = sizeof(struct net_sockaddr_in);

		addr_ptrs.addr4->sin_family = NET_AF_INET;
		addr_ptrs.addr4->sin_port = net_htons(*service->port);
	} else if (IS_ENABLED(CONFIG_NET_IPV6)) {
		/* prefer IPv6 if both IPv6 and IPv4 are supported */
		af = NET_AF_INET6;
		len = sizeof(struct net_sockaddr_in6);

		addr_ptrs.addr6->sin6_family = NET_AF_INET6;
		addr_ptrs.addr6->sin6_port = net_htons(*service->port);
	} else if (IS_ENABLED(CONFIG_NET_IPV4)) {
		af = NET_AF_INET;
		len = sizeof(struct net_sockaddr_in);

		addr_ptrs.addr4->sin_family = NET_AF_INET;
		addr_ptrs.addr4->sin_port = net_htons(*service->port);
	} else {
		ret = -ENOTSUP;
		goto end;
	}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	if (service->sec_tag_list != NULL) {
		proto = NET_IPPROTO_DTLS_1_2;
	}
#endif

	service->data->secure = coap_service_is_secure(service);

	service->data->sock_fd = zsock_socket(af, NET_SOCK_DGRAM, proto);
	if (service->data->sock_fd < 0) {
		ret = -errno;
		goto end;
	}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	if (service->sec_tag_list != NULL) {
		int role = ZSOCK_TLS_DTLS_ROLE_SERVER;

		ret = zsock_setsockopt(service->data->sock_fd, ZSOCK_SOL_TLS,
				       ZSOCK_TLS_SEC_TAG_LIST, service->sec_tag_list,
				       service->sec_tag_list_size);
		if (ret < 0) {
			ret = -errno;
			goto close;
		}

		ret = zsock_setsockopt(service->data->sock_fd, ZSOCK_SOL_TLS, ZSOCK_TLS_DTLS_ROLE,
				       &role, sizeof(role));
		if (ret < 0) {
			ret = -errno;
			goto close;
		}
	}
#endif

	ret = zsock_fcntl(service->data->sock_fd, ZVFS_F_SETFL, ZVFS_O_NONBLOCK);
	if (ret < 0) {
		ret = -errno;
		goto close;
	}

	ret = zsock_bind(service->data->sock_fd, addr_ptrs.addr, len);
	if (ret < 0) {
		ret = -errno;
		goto close;
	}

	/* Turn on learning the local address of each request; used by coap_server_sendto().
	 * Not every offloaded socket can do this. If it can't, coap_server_process()
	 * uses zsock_recvfrom() instead of zsock_recvmsg().
	 */
	if (af == NET_AF_INET6) {
		int on = 1;

		pktinfo_ret = zsock_setsockopt(service->data->sock_fd, NET_IPPROTO_IPV6,
					       ZSOCK_IPV6_RECVPKTINFO, &on, sizeof(on));
	} else {
		int on = 1;

		pktinfo_ret = zsock_setsockopt(service->data->sock_fd, NET_IPPROTO_IP,
					       ZSOCK_IP_PKTINFO, &on, sizeof(on));
	}
	service->data->pktinfo_supported = (pktinfo_ret == 0);

	if (*service->port == 0) {
		/* ephemeral port - read back the port number */
		len = sizeof(addr_storage);
		ret = zsock_getsockname(service->data->sock_fd, addr_ptrs.addr, &len);
		if (ret < 0) {
			goto close;
		}

		if (af == NET_AF_INET6) {
			*service->port = addr_ptrs.addr6->sin6_port;
		} else {
			*service->port = addr_ptrs.addr4->sin_port;
		}
	}

end:
	k_mutex_unlock(&lock);

	coap_server_update_services();

	coap_service_raise_event(service, NET_EVENT_COAP_SERVICE_STARTED);

	return ret;

close:
	(void)zsock_close(service->data->sock_fd);
	service->data->sock_fd = -1;

	k_mutex_unlock(&lock);

	return ret;
}

int coap_service_stop(const struct coap_service *service)
{
	int ret;

	if (!coap_service_in_section(service)) {
		__ASSERT_NO_MSG(false);
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);

	if ((service->data->sock_fd < 0) || (service->data->close_requested)) {
		k_mutex_unlock(&lock);
		return -EALREADY;
	}

	if (k_current_get() == coap_server_id) {
		/* Called from the server thread itself (e.g. a resource handler).
		 * zsock_poll() has already returned,
		 */
		ret = zsock_close(service->data->sock_fd);
		service->data->sock_fd = -1;
		k_mutex_unlock(&lock);

		coap_service_raise_event(service, NET_EVENT_COAP_SERVICE_STOPPED);

		return ret;
	}

	/* Defer the close to the server thread: it must remove the fd from its
	 * poll set before the socket is closed. Closing here would close a socket
	 * the server thread may hold inside an active zsock_poll(), which can lead
	 * to socket fd reuse issues. Wake the poll, then block until the
	 * server thread has performed the close, preserving the synchronous
	 * "socket released on return" contract callers (e.g. stop-then-rebind)
	 * rely on.
	 */
	service->data->close_requested = true;
	coap_server_update_services();

	while (service->data->close_requested) {
		k_condvar_wait(&close_done, &lock, K_FOREVER);
	}

	k_mutex_unlock(&lock);

	coap_service_raise_event(service, NET_EVENT_COAP_SERVICE_STOPPED);

	return 0;
}

int coap_service_is_running(const struct coap_service *service)
{
	int ret;

	if (!coap_service_in_section(service)) {
		__ASSERT_NO_MSG(false);
		return -EINVAL;
	}

	k_mutex_lock(&lock, K_FOREVER);

	ret = (service->data->sock_fd < 0) ? 0 : 1;

	k_mutex_unlock(&lock);

	return ret;
}

static int coap_service_send_internal(const struct coap_service *service,
				      const struct coap_packet *cpkt,
				      const struct net_sockaddr *addr, net_socklen_t addr_len,
				      const struct coap_transmission_parameters *params,
				      struct coap_oscore_protect_params *oscore_params)
{
	int ret;
	struct net_sockaddr_storage local_addr;
	int local_ifindex;

	const uint8_t *send_data = cpkt->data;
	size_t send_len = cpkt->offset;

#if defined(CONFIG_COAP_OSCORE)
	uint8_t *oscore_buf = NULL;
	uint32_t oscore_len = COAP_SERVER_WIRE_MESSAGE_SIZE;
	struct coap_oscore_exchange *exchange = NULL;
	struct coap_observer *observer = NULL;
	bool is_notify = false;
	bool is_empty = false;
	bool exchange_removed = false;
#endif /* CONFIG_COAP_OSCORE */

	if (!coap_service_in_section(service)) {
		__ASSERT_NO_MSG(false);
		return -EINVAL;
	}

	(void)k_mutex_lock(&lock, K_FOREVER);

	if (service->data->sock_fd < 0) {
		(void)k_mutex_unlock(&lock);
		return -EBADF;
	}

	coap_service_local_endpoint(service, cpkt, addr, &local_addr, &local_ifindex);

#if defined(CONFIG_COAP_OSCORE)
	/* RFC 8613 Section 8.3: Protect responses for OSCORE exchanges */
	struct coap_oscore_context *oscore_ctx = NULL;

	if (oscore_params != NULL && oscore_params->mode != OSCORE_PROTECT_SKIP &&
	    (service->data->oscore_exchange_cache != NULL ||
	     oscore_params->mode == OSCORE_PROTECT_FORCE)) {
		uint8_t token[COAP_TOKEN_MAX_LEN];
		uint8_t tkl = coap_header_get_token(cpkt, token);

		is_notify = coap_get_option_int(cpkt, COAP_OPTION_OBSERVE) >= 0;
		is_empty = coap_header_get_code(cpkt) == COAP_CODE_EMPTY;

		if (oscore_params->mode == OSCORE_PROTECT_FORCE) {
			if (oscore_params->ctx == NULL) {
				LOG_ERR("OSCORE context required for FORCE mode");
				(void)k_mutex_unlock(&lock);
				return -EINVAL;
			}
			oscore_ctx = oscore_params->ctx;
		} else if (!is_empty) {
			if (is_notify && addr != NULL) {
				/* Prefer addr+token to find the observer */
				observer = coap_find_observer(service->data->observers,
							      MAX_OBSERVERS, addr, token, tkl);
			} else if (is_notify && tkl > 0) {
				/* Then try to find the observer by token */
				observer = coap_find_observer_by_token(service->data->observers,
								       MAX_OBSERVERS, token, tkl);
			} else {
				/* Not a notification, or nothing to find the observer by */
			}

			if (addr != NULL) {
				exchange = coap_oscore_exchange_find(
					service->data->oscore_exchange_cache, addr, addr_len, token,
					tkl);
			}

			/* A response the observer does not protect falls back to the
			 * exchange. The response ends the exchange.
			 */
			if (observer != NULL && observer->oscore_ctx != NULL) {
				oscore_ctx = observer->oscore_ctx;
			} else if (exchange != NULL) {
				oscore_ctx = exchange->ctx;
			} else {
				/* Not the response to an OSCORE request */
			}
		} else {
			/* An empty message is not protected */
		}
		if (oscore_ctx != NULL) {
			(void)k_mem_slab_alloc(&coap_oscore_send_buffer, (void **)&oscore_buf,
					       K_FOREVER);
			ret = coap_oscore_protect(cpkt->data, cpkt->offset, oscore_buf, &oscore_len,
						  oscore_ctx);
			if (ret < 0) {
				/* RFC 8613: Fail closed - do not send plaintext */
				LOG_ERR("OSCORE protection failed (%d), not sending response", ret);

				/* The exchange is finished (this response will not be sent or
				 * retried); drop its cache entry so the slot is not held until the
				 * exchange lifetime expires.
				 */
				if (exchange != NULL) {
					coap_oscore_finish_exchange(
						service->data->oscore_exchange_cache, cpkt, addr,
						addr_len);
				}
				k_mem_slab_free(&coap_oscore_send_buffer, oscore_buf);

				(void)k_mutex_unlock(&lock);
				return ret;
			}

			/* Use protected message for sending */
			send_data = oscore_buf;
			send_len = oscore_len;

			LOG_DBG("OSCORE protected response: %u -> %zu bytes", cpkt->offset,
				send_len);
		} else if ((service->oscore_required || oscore_params->required) && !is_empty) {
			/* RFC 8613 Section 8.3: the response to a protected request is
			 * protected. The exchange or the observer that says how is gone,
			 * so there is nothing to send.
			 */
			LOG_WRN("OSCORE is required but response is not protected");
			(void)k_mutex_unlock(&lock);
			return -EACCES;
		}
	}
#endif

	/*
	 * Check if we should start with retransmits, if creating a pending message fails we still
	 * try to send.
	 */
	if (coap_header_get_type(cpkt) == COAP_TYPE_CON) {
		struct coap_pending *pending = coap_pending_next_unused(service->data->pending,
									MAX_PENDINGS);

		if (pending == NULL) {
			LOG_WRN("No pending message available for %s", service->name);
			goto send;
		}

		ret = coap_pending_init(pending, cpkt, addr, params);
		if (ret < 0) {
			LOG_WRN("Failed to init pending message for %s (%d)", service->name, ret);
			goto send;
		}

		/* Replace tracked data with our allocated copy */
		pending->data = coap_server_alloc(send_len);
		if (pending->data == NULL) {
			LOG_WRN("Failed to allocate pending message data for %s", service->name);
			coap_pending_clear(pending);
			goto send;
		}
		/* Store the actual bytes to send (OSCORE-protected if applicable) */
		memcpy(pending->data, send_data, send_len);
		pending->len = send_len;

		/* Save the local address to use if this message needs to be resent. */
		service->data->pending_local_addr[pending - service->data->pending] = local_addr;
		service->data->pending_local_ifindex[pending - service->data->pending] =
			local_ifindex;

		coap_pending_cycle(pending);

		/* Trigger event in receive loop to schedule retransmit */
		coap_server_update_services();

#if defined(CONFIG_COAP_OSCORE)
		/* Protected bytes are now owned by pending; retransmits bypass this function
		 * so release the exchange slot now rather than leaving it stale for the full
		 * retransmit window if the initial send fails.
		 */
		if (oscore_ctx != NULL && exchange != NULL) {
			coap_oscore_finish_exchange(service->data->oscore_exchange_cache, cpkt,
						    addr, addr_len);
			exchange_removed = true;
		}
#endif
	}

send:
	if (service->data->secure) {
		local_addr.ss_family = NET_AF_UNSPEC;
	}

	(void)k_mutex_unlock(&lock);

	ret = coap_server_sendto(service->data->sock_fd, &local_addr, local_ifindex, send_data,
				 send_len, addr, addr_len);
#if defined(CONFIG_COAP_OSCORE)
	if (oscore_buf != NULL) {
		k_mem_slab_free(&coap_oscore_send_buffer, oscore_buf);
	}
#endif /* CONFIG_COAP_OSCORE */
	if (ret < 0) {
		LOG_ERR("Failed to send CoAP message (%d)", ret);
		return ret;
	}
	__ASSERT_NO_MSG(ret == (int)send_len);

#if defined(CONFIG_COAP_OSCORE)
	/* For NON responses and CON when the pending cache was full, remove the exchange
	 * entry only after a successful send so the application can retry on failure.
	 */
	if (!exchange_removed && oscore_ctx != NULL && exchange != NULL) {

		(void)k_mutex_lock(&lock, K_FOREVER);
		coap_oscore_finish_exchange(service->data->oscore_exchange_cache, cpkt, addr,
					    addr_len);
		(void)k_mutex_unlock(&lock);
	}
#endif
	return 0;
}

int coap_service_send(const struct coap_service *service, const struct coap_packet *cpkt,
		      const struct net_sockaddr *addr, net_socklen_t addr_len,
		      const struct coap_transmission_parameters *params)
{
	struct coap_oscore_protect_params oscore_params = {
		.mode = OSCORE_PROTECT_CACHE, /* default to cache-based protection for responses */
#if defined(CONFIG_COAP_OSCORE)
		.ctx = NULL,
#endif /* CONFIG_COAP_OSCORE */
	};
	return coap_service_send_internal(service, cpkt, addr, addr_len, params, &oscore_params);
}

int coap_resource_send(const struct coap_resource *resource, const struct coap_packet *cpkt,
		       const struct net_sockaddr *addr, net_socklen_t addr_len,
		       const struct coap_transmission_parameters *params)
{
	struct coap_oscore_protect_params oscore_params = {
		.mode = OSCORE_PROTECT_CACHE,
#if defined(CONFIG_COAP_OSCORE)
		.ctx = NULL,
		.required = resource->oscore_required,
#endif /* CONFIG_COAP_OSCORE */
	};

	/* Find owning service */
	COAP_SERVICE_FOREACH(svc) {
		if (COAP_SERVICE_HAS_RESOURCE(svc, resource)) {
			return coap_service_send_internal(svc, cpkt, addr, addr_len, params,
							  &oscore_params);
		}
	}

	return -ENOENT;
}

int coap_service_notify(const struct coap_service *service, struct coap_resource *resource)
{
	int ret;

	if (!coap_service_in_section(service) || !COAP_SERVICE_HAS_RESOURCE(service, resource)) {
		return -EINVAL;
	}

	__ASSERT_NO_MSG(!k_is_in_isr());

	(void)k_mutex_lock(&lock, K_FOREVER);
	ret = coap_resource_notify(resource);
	(void)k_mutex_unlock(&lock);

	return ret;
}

int coap_resource_parse_observe(struct coap_resource *resource, const struct coap_packet *request,
				const struct net_sockaddr *addr)
{
	const struct coap_service *service = NULL;
	int ret;
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl;

	if (!coap_packet_is_request(request)) {
		return -EINVAL;
	}

	ret = coap_get_option_int(request, COAP_OPTION_OBSERVE);
	if (ret < 0) {
		return ret;
	}

	/* Find owning service */
	COAP_SERVICE_FOREACH(svc) {
		if (COAP_SERVICE_HAS_RESOURCE(svc, resource)) {
			service = svc;
			break;
		}
	}

	if (service == NULL) {
		return -ENOENT;
	}

	tkl = coap_header_get_token(request, token);

	(void)k_mutex_lock(&lock, K_FOREVER);

	if (ret == 0) {
		struct coap_observer *observer;

		/* RFC7641 section 4.1 - Check if the current observer already exists */
		observer = coap_find_observer(service->data->observers, MAX_OBSERVERS, addr, token,
					      tkl);
		if (observer != NULL) {
			/* Client refresh */
#if defined(CONFIG_COAP_OSCORE)
			if (request->oscore_ctx != NULL &&
			    observer->oscore_ctx != request->oscore_ctx) {
				struct coap_oscore_context *old_ctx = observer->oscore_ctx;

				if (old_ctx != NULL) {
					(void)coap_oscore_context_dec_refcount(old_ctx);
				}
				observer->oscore_ctx = request->oscore_ctx;

				if (coap_oscore_context_inc_refcount(observer->oscore_ctx) != 0) {
					/* old context removed but potentially new one could not be
					 * added
					 */
					observer->oscore_ctx = NULL;
					ret = -EINVAL;
				}
			}
#endif /* CONFIG_COAP_OSCORE */
			/* The client may have come in on another interface. */
			coap_service_save_observer_local(service, observer);
			goto unlock;
		}

		/* New client */
		observer = coap_observer_next_unused(service->data->observers, MAX_OBSERVERS);
		if (observer == NULL) {
			ret = -ENOMEM;
			goto unlock;
		}

#if defined(CONFIG_COAP_OSCORE)
		coap_observer_init_oscore(observer, request, addr, request->oscore_ctx);
#else
		coap_observer_init(observer, request, addr);
#endif /* CONFIG_COAP_OSCORE */
		coap_register_observer(resource, observer);
		coap_service_save_observer_local(service, observer);
	} else if (ret == 1) {
		ret = coap_service_remove_observer(service, resource, addr, token, tkl);
		if (ret < 0) {
			LOG_WRN("Failed to remove observer (%d)", ret);
			goto unlock;
		}

		if (ret == 0) {
			/* Observer not found */
			ret = -ENOENT;
		}
	}

unlock:
	(void)k_mutex_unlock(&lock);

	return ret;
}

static int coap_resource_remove_observer(struct coap_resource *resource,
					 const struct net_sockaddr *addr,
					 const uint8_t *token, uint8_t token_len)
{
	const struct coap_service *service = NULL;
	int ret;

	/* Find owning service */
	COAP_SERVICE_FOREACH(svc) {
		if (COAP_SERVICE_HAS_RESOURCE(svc, resource)) {
			service = svc;
			break;
		}
	}

	if (service == NULL) {
		return -ENOENT;
	}

	(void)k_mutex_lock(&lock, K_FOREVER);
	ret = coap_service_remove_observer(service, resource, addr, token, token_len);
	(void)k_mutex_unlock(&lock);

	if (ret == 1) {
		/* An observer was found and removed */
		return 0;
	} else if (ret == 0) {
		/* No matching observer found */
		return -ENOENT;
	}

	/* An error occurred */
	return ret;
}

int coap_resource_remove_observer_by_addr(struct coap_resource *resource,
					  const struct net_sockaddr *addr)
{
	return coap_resource_remove_observer(resource, addr, NULL, 0);
}

int coap_resource_remove_observer_by_token(struct coap_resource *resource,
					   const uint8_t *token, uint8_t token_len)
{
	return coap_resource_remove_observer(resource, NULL, token, token_len);
}

static void coap_server_close_failed(int fd)
{
	bool stop_requested;

	k_mutex_lock(&lock, K_FOREVER);
	COAP_SERVICE_FOREACH(svc) {
		if (svc->data->sock_fd == fd) {
			stop_requested = svc->data->close_requested;
			(void)zsock_close(fd);
			svc->data->sock_fd = -1;
			svc->data->close_requested = false;
			k_mutex_unlock(&lock);
			k_condvar_broadcast(&close_done);
			if (!stop_requested) {
				coap_service_raise_event(svc, NET_EVENT_COAP_SERVICE_STOPPED);
			}
			return;
		}
	}
	k_mutex_unlock(&lock);
}

static void coap_server_thread(void *p1, void *p2, void *p3)
{
	struct zsock_pollfd sock_fds[MAX_POLL_FD];
	int sock_nfds;
	int ret;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	control_sock = zvfs_eventfd(0, ZVFS_EFD_NONBLOCK);
	if (control_sock < 0) {
		LOG_ERR("Failed to create event fd (%d)", -errno);
		return;
	}

	COAP_SERVICE_FOREACH(svc) {
		if (svc->flags & COAP_SERVICE_AUTOSTART) {
			ret = coap_service_start(svc);
			if (ret < 0) {
				LOG_ERR("Failed to autostart service %s (%d)", svc->name, ret);
			}
		}
	}

	while (true) {
		sock_nfds = 0;
		COAP_SERVICE_FOREACH(svc) {
			if (svc->data->sock_fd < 0) {
				continue;
			}
			if (sock_nfds >= MAX_POLL_FD) {
				LOG_ERR("Maximum active CoAP services reached (%d), "
					"increase CONFIG_ZVFS_POLL_MAX to support more.",
					MAX_POLL_FD);
				break;
			}

			sock_fds[sock_nfds].fd = svc->data->sock_fd;
			sock_fds[sock_nfds].events = ZSOCK_POLLIN;
			sock_fds[sock_nfds].revents = 0;
			sock_nfds++;
		}

		/* Add event FD to allow wake up */
		if (sock_nfds < MAX_POLL_FD) {
			sock_fds[sock_nfds].fd = control_sock;
			sock_fds[sock_nfds].events = ZSOCK_POLLIN;
			sock_fds[sock_nfds].revents = 0;
			sock_nfds++;
		}

		__ASSERT_NO_MSG(sock_nfds > 0);

		ret = zsock_poll(sock_fds, sock_nfds, coap_server_poll_timeout());
		if (ret < 0) {
			LOG_ERR("Poll error (%d)", -errno);
			k_msleep(10);
		}

		/* Honour deferred close requests from coap_service_stop(). zsock_poll()
		 * has returned, so every fd has already been removed from the poll set;
		 * closing here cannot race an active poll.
		 */
		k_mutex_lock(&lock, K_FOREVER);
		COAP_SERVICE_FOREACH(svc) {
			if (svc->data->close_requested && svc->data->sock_fd >= 0) {
				/* invalidate the fd in the poll set */
				for (int i = 0; i < sock_nfds; ++i) {
					if (sock_fds[i].fd == svc->data->sock_fd) {
						sock_fds[i].fd = -1;
						break;
					}
				}

				(void)zsock_close(svc->data->sock_fd);
				svc->data->sock_fd = -1;
				svc->data->close_requested = false;
			}
		}
		k_mutex_unlock(&lock);
		k_condvar_broadcast(&close_done);

		for (int i = 0; i < sock_nfds; ++i) {
			if (sock_fds[i].fd == -1) {
				/* closing this fd was requested */
				continue;
			}
			/* Check the wake up event */
			if (sock_fds[i].fd == control_sock && sock_fds[i].revents & ZSOCK_POLLIN) {
				zvfs_eventfd_t tmp;

				zvfs_eventfd_read(sock_fds[i].fd, &tmp);
				continue;
			}

			/* Check if socket can receive/was closed first */
			if (sock_fds[i].revents & ZSOCK_POLLIN) {
				coap_server_process(sock_fds[i].fd);
				continue;
			}

			if (sock_fds[i].revents & ZSOCK_POLLERR) {
				int sock_err = 0;
				net_socklen_t optlen = sizeof(sock_err);

				if (zsock_getsockopt(sock_fds[i].fd, ZSOCK_SOL_SOCKET,
						     ZSOCK_SO_ERROR, &sock_err, &optlen) < 0) {
					LOG_ERR("Cannot read the error of %d (%d), closing it",
						sock_fds[i].fd, -errno);
					coap_server_close_failed(sock_fds[i].fd);
					continue;
				}
				LOG_ERR("Poll error on %d (%d)", sock_fds[i].fd, sock_err);
			}
			if (sock_fds[i].revents & ZSOCK_POLLHUP) {
				LOG_DBG("Poll hup on %d", sock_fds[i].fd);
			}
			if (sock_fds[i].revents & ZSOCK_POLLNVAL) {
				LOG_ERR("Poll invalid on %d", sock_fds[i].fd);
			}
		}

		/* Process retransmits */
		coap_server_retransmit();
	}
}

K_KERNEL_THREAD_DEFINE(coap_server_id, CONFIG_COAP_SERVER_STACK_SIZE,
		       coap_server_thread, NULL, NULL, NULL,
		       THREAD_PRIORITY, 0, 0);
