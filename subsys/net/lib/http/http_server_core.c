/*
 * Copyright (c) 2023, Emna Rekik
 * Copyright (c) 2024 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <zephyr/fs/fs.h>
#include <zephyr/fs/fs_interface.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/service.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/net/quic.h>
#include <zephyr/zvfs/eventfd.h>
#include <zephyr/posix/fnmatch.h>
#include <zephyr/sys/util_macro.h>

LOG_MODULE_REGISTER(net_http_server, CONFIG_NET_HTTP_SERVER_LOG_LEVEL);

#include "../../ip/net_private.h"
#include "headers/server_internal.h"
#include "headers/http2_internal.h"

BUILD_ASSERT(CONFIG_HTTP_SERVER_VERSION > 0,
	     "HTTP server requires at least HTTP/1.x, HTTP/2 or HTTP/3 support");

#if defined(CONFIG_NET_TC_THREAD_COOPERATIVE)
/* Lowest priority cooperative thread */
#define THREAD_PRIORITY K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1)
#else
#define THREAD_PRIORITY K_PRIO_PREEMPT(CONFIG_NUM_PREEMPT_PRIORITIES - 1)
#endif

#define INACTIVITY_TIMEOUT K_SECONDS(CONFIG_HTTP_SERVER_CLIENT_INACTIVITY_TIMEOUT)

#if (defined(CONFIG_HTTP_SERVER_VERSION_1) || defined(CONFIG_HTTP_SERVER_VERSION_2)) &&            \
	defined(CONFIG_HTTP_SERVER_VERSION_3)
#define HTTP_SERVER_SOCKETS_PER_SERVICE 2
#else
#define HTTP_SERVER_SOCKETS_PER_SERVICE 1
#endif
#define HTTP_SERVER_HTTP3_SOCKET_IDX (HTTP_SERVER_SOCKETS_PER_SERVICE - 1)
#define HTTP_SERVER_MAX_SERVICES CONFIG_HTTP_SERVER_NUM_SERVICES
#define HTTP_SERVER_MAX_CLIENTS  CONFIG_HTTP_SERVER_MAX_CLIENTS
#define HTTP_SERVER_SOCK_COUNT                                                                     \
	(1 + HTTP_SERVER_SOCKETS_PER_SERVICE * HTTP_SERVER_MAX_SERVICES +                          \
	 HTTP_SERVER_MAX_CLIENTS + HTTP3_SERVER_MAX_STREAMS)
struct http_server_ctx {
	int listen_fds; /* max value of 1 + SOCKETS_PER_SERVICE * MAX_SERVICES */
	int client_fds; /* max value of listen_fds + MAX_CLIENTS */

	/* First pollfd is eventfd that can be used to stop the server,
	 * then we have the server listen sockets,
	 * and then the accepted sockets.
	 * If HTTP/3 is enabled, the rest are for accepted streams.
	 */
	struct zsock_pollfd fds[HTTP_SERVER_SOCK_COUNT];
	struct http_client_ctx clients[HTTP_SERVER_MAX_CLIENTS];
};

static struct http_server_ctx server_ctx;
static K_SEM_DEFINE(server_start, 0, 1);
static bool server_running;

#define HTTP_SERVER_CMD_STOP            1
#define HTTP_SERVER_CMD_RESCAN_SERVICES 2

struct http_server_cmd {
	int command;
};

K_MSGQ_DEFINE_STATIC(server_msgq, sizeof(struct http_server_cmd), 4, 1);

#if defined(CONFIG_HTTP_SERVER_TLS_USE_ALPN)
#if defined(CONFIG_HTTP_SERVER_VERSION_1) || defined(CONFIG_HTTP_SERVER_VERSION_2)
static const char *const h1_h2_alpn_list[] = {
	IF_ENABLED(CONFIG_HTTP_SERVER_VERSION_2, ("h2",))
	IF_ENABLED(CONFIG_HTTP_SERVER_VERSION_1, ("http/1.1",))
};
#endif

#if defined(CONFIG_HTTP_SERVER_VERSION_3)
static const char *const h3_alpn_list[] = {
	"h3",
};
#endif
#endif

static void close_client_connection(struct http_client_ctx *client);
static int get_h3_stream_slot(const struct http_client_ctx *client, int stream_fd);
static void reset_h3_stream_slot(struct http_client_ctx *client, int slot);
static void restore_h3_stream_state(struct http_client_ctx *client, int slot);
static void store_h3_stream_state(struct http_client_ctx *client, int slot);
static void close_all_sockets(struct http_server_ctx *ctx);

HTTP_SERVER_CONTENT_TYPE(html, "text/html")
HTTP_SERVER_CONTENT_TYPE(css, "text/css")
HTTP_SERVER_CONTENT_TYPE(js, "text/javascript")
HTTP_SERVER_CONTENT_TYPE(jpg, "image/jpeg")
HTTP_SERVER_CONTENT_TYPE(png, "image/png")
HTTP_SERVER_CONTENT_TYPE(svg, "image/svg+xml")


static int setup_h1_h2_socket(const struct http_service_desc *svc, int af,
			      struct net_sockaddr *addr, net_socklen_t len)
{
	int proto;
	int fd;

	/* Create a socket */
	if (COND_CODE_1(CONFIG_NET_SOCKETS_SOCKOPT_TLS,
			(svc->sec_tag_list != NULL),
			(0))) {
		proto = NET_IPPROTO_TLS_1_2;
	} else {
		proto = NET_IPPROTO_TCP;
	}

	if (svc->config != NULL && svc->config->socket_create != NULL) {
		fd = svc->config->socket_create(svc, af, proto);
	} else {
		fd = zsock_socket(af, NET_SOCK_STREAM, proto);
	}

	if (fd < 0) {
		fd = -errno;
		LOG_ERR("socket: %d", fd);
		return fd;
	}

	/* If IPv4-to-IPv6 mapping is enabled, then turn off V6ONLY option
	 * so that IPv6 socket can serve IPv4 connections.
	 */
	if (IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6)) {
		int optval = 0;

		(void)zsock_setsockopt(fd, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &optval,
				       sizeof(optval));
	}

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
	if (svc->sec_tag_list != NULL) {
		if (zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
				     svc->sec_tag_list,
				     svc->sec_tag_list_size) < 0) {
			LOG_ERR("%s: setsockopt(%s): %d", "h1/2", "TLS_SEC_TAG_LIST", errno);
			zsock_close(fd);
			return -errno;
		}

		/* Run the TLS handshake in the server loop rather than in
		 * accept(), so that a client slow to complete it does not
		 * hold up the other clients. Sockets that do not support it
		 * keep the handshake in accept().
		 */
		if (zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT, &(int){0},
				     sizeof(int)) < 0) {
			LOG_DBG("%s: setsockopt(%s): %d", "h1/2", "TLS_HANDSHAKE_ON_ACCEPT", errno);
		}

#if defined(CONFIG_HTTP_SERVER_TLS_USE_ALPN)
#if defined(CONFIG_HTTP_SERVER_VERSION_1) || defined(CONFIG_HTTP_SERVER_VERSION_2)
		if (zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_ALPN_LIST,
				     h1_h2_alpn_list,
				     sizeof(h1_h2_alpn_list)) < 0) {
			LOG_ERR("%s: setsockopt(%s): %d", "h1/2", "TLS_ALPN_LIST", errno);
			zsock_close(fd);
			return -errno;
		}
#endif
#endif /* defined(CONFIG_HTTP_SERVER_TLS_USE_ALPN) */
	}
#endif /* defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS) */

	if (zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_REUSEADDR, &(int){1},
			     sizeof(int)) < 0) {
		LOG_ERR("%s: setsockopt(%s): %d", "h1/2", "SO_REUSEADDR", errno);
		zsock_close(fd);
		return -errno;
	}

	if (zsock_bind(fd, addr, len) < 0) {
		LOG_ERR("bind: %d", errno);
		zsock_close(fd);
		return -errno;
	}

	if (*svc->port == 0) {
		/* Ephemeral port, read back the port number */
		net_socklen_t slen = sizeof(struct net_sockaddr_storage);

		if (zsock_getsockname(fd, addr, &slen) < 0) {
			LOG_ERR("getsockname: %d", errno);
			zsock_close(fd);
			return -errno;
		}

		*svc->port = net_ntohs(net_sin(addr)->sin_port);
	}

	svc->data->num_clients = 0;
	if (zsock_listen(fd, svc->backlog) < 0) {
		LOG_ERR("listen: %d", errno);
		zsock_close(fd);
		return -errno;
	}

	return fd;
}

static int setup_h3_socket(const struct http_service_desc *svc, int af,
			   struct net_sockaddr *addr, net_socklen_t len)
{
	int quic_sock;
	int ret;

	if (!IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
		return -ENOTSUP;
	}

	if (net_sin(addr)->sin_port == 0) {
		NET_ERR("No local port specified for QUIC service");
		return -EINVAL;
	}

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
	if (svc->sec_tag_list == NULL) {
		NET_ERR("QUIC service requires TLS credentials, "
			"skipping HTTP/3 support for port %d",
			net_ntohs(net_sin(addr)->sin_port));
		return -EINVAL;
	}
#endif

	quic_sock = quic_connection_open(NULL, addr);
	if (quic_sock < 0) {
		NET_ERR("Failed to open QUIC connection socket (%d)", quic_sock);
		ret = quic_sock;
		goto out;
	}

	NET_INFO("QUIC %s local connection socket %d opened successfully",
		 addr->sa_family == NET_AF_INET6 ? "IPv6" : "IPv4",
		 quic_sock);

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
	if (zsock_setsockopt(quic_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
			     svc->sec_tag_list,
			     svc->sec_tag_list_size) < 0) {
		ret = -errno;
		LOG_ERR("%s: setsockopt(%s): %d", "h3", "TLS_SEC_TAG_LIST", ret);
		zsock_close(quic_sock);
		goto out;
	}

#if defined(CONFIG_HTTP_SERVER_TLS_USE_ALPN)
#if defined(CONFIG_HTTP_SERVER_VERSION_3)
		if (zsock_setsockopt(quic_sock, ZSOCK_SOL_TLS, ZSOCK_TLS_ALPN_LIST,
				     h3_alpn_list, sizeof(h3_alpn_list)) < 0) {
			ret = -errno;
			LOG_ERR("%s: setsockopt(%s): %d", "h3", "TLS_ALPN_LIST", ret);
			zsock_close(quic_sock);
			goto out;
	}
#endif /* defined(CONFIG_HTTP_SERVER_VERSION_3) */
#endif /* defined(CONFIG_HTTP_SERVER_TLS_USE_ALPN) */
#endif /* defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS) */

	if (svc->config != NULL) {
		int enable_tickets =
			svc->config->h3.enable_session_tickets ||
			svc->config->h3.max_early_data_size > 0U;

		if (enable_tickets != 0) {
			if (zsock_setsockopt(quic_sock, ZSOCK_SOL_QUIC,
					     ZSOCK_QUIC_SO_SESSION_TICKET_ENABLE,
					     &enable_tickets,
					     sizeof(enable_tickets)) < 0) {
				ret = -errno;
				LOG_ERR("%s: setsockopt(%s): %d", "h3",
					"QUIC_SO_SESSION_TICKET_ENABLE", ret);
				zsock_close(quic_sock);
				goto out;
			}
		}

		if (svc->config->h3.max_early_data_size > 0U) {
			uint32_t max_early_data_size =
				svc->config->h3.max_early_data_size;

			if (zsock_setsockopt(quic_sock, ZSOCK_SOL_QUIC,
					     ZSOCK_QUIC_SO_MAX_EARLY_DATA_SIZE,
					     &max_early_data_size,
					     sizeof(max_early_data_size)) < 0) {
				ret = -errno;
				LOG_ERR("%s: setsockopt(%s): %d", "h3",
					"QUIC_SO_MAX_EARLY_DATA_SIZE", ret);
				zsock_close(quic_sock);
				goto out;
			}
		}
	}

	ret = quic_sock;
out:
	return ret;
}

static bool is_service_h1(const struct http_service_desc *svc)
{
	if (!IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_1)) {
		return false;
	}
	if (svc->config != NULL) {
		return svc->config->http_ver & HTTP_VERSION_1 ||
		       svc->config->http_ver == HTTP_VERSION_ANY;
	}
	return true;
}

static bool is_service_h2(const struct http_service_desc *svc)
{
	if (!IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2)) {
		return false;
	}
	if (svc->config != NULL) {
		return svc->config->http_ver & HTTP_VERSION_2 ||
		       svc->config->http_ver == HTTP_VERSION_ANY;
	}
	return true;
}

static bool is_service_h3(const struct http_service_desc *svc)
{
	if (!IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
		return false;
	}
	if (svc->config != NULL) {
		return svc->config->http_ver & HTTP_VERSION_3 ||
		       svc->config->http_ver == HTTP_VERSION_ANY;
	}
	return true;
}

static void check_service_version_config(const struct http_service_desc *svc)
{
	if (svc->config != NULL) {
		if (svc->config->http_ver & HTTP_VERSION_1 &&
		    !IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_1)) {
			NET_WARN("HTTP/%d is not enabled but service requires it!", 1);
		}
		if (svc->config->http_ver & HTTP_VERSION_2 &&
		    !IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2)) {
			NET_WARN("HTTP/%d is not enabled but service requires it!", 2);
		}
		if (svc->config->http_ver & HTTP_VERSION_3 &&
		    !IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
			NET_WARN("HTTP/%d is not enabled but service requires it!", 3);
		}
	}
}

static int setup_service(struct http_service_desc *svc,
			 struct zsock_pollfd fds[static HTTP_SERVER_SOCKETS_PER_SERVICE])
{
	struct net_sockaddr_storage addr_storage;
	const union {
		struct net_sockaddr *addr;
		struct net_sockaddr_in *addr4;
		struct net_sockaddr_in6 *addr6;
	} addr = {.addr = (struct net_sockaddr *)&addr_storage};
	bool h3 = false, h2 = false, h1 = false;
	bool h12_ok = false, h3_ok = false;
	net_socklen_t len;
	int fd, af;

#ifdef CONFIG_HTTP_SERVER_RUNTIME_SERVICE_CONTROL
	if (svc->data->disabled) {
		return 0;
	}
#endif

	/* set the default address (in6addr_any / NET_INADDR_ANY are all 0) */
	memset(&addr_storage, 0, sizeof(struct net_sockaddr_storage));

	/* Set up the server address struct according to address family */
	if (IS_ENABLED(CONFIG_NET_IPV6) && svc->host != NULL &&
	    zsock_inet_pton(NET_AF_INET6, svc->host, &addr.addr6->sin6_addr) == 1) {
		af = NET_AF_INET6;
		len = sizeof(*addr.addr6);

		addr.addr6->sin6_family = NET_AF_INET6;
		addr.addr6->sin6_port = net_htons(*svc->port);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && svc->host != NULL &&
		   zsock_inet_pton(NET_AF_INET, svc->host, &addr.addr4->sin_addr) == 1) {
		af = NET_AF_INET;
		len = sizeof(*addr.addr4);

		addr.addr4->sin_family = NET_AF_INET;
		addr.addr4->sin_port = net_htons(*svc->port);
	} else if (IS_ENABLED(CONFIG_NET_IPV6)) {
		/* prefer IPv6 if both IPv6 and IPv4 are supported */
		af = NET_AF_INET6;
		len = sizeof(*addr.addr6);

		addr.addr6->sin6_family = NET_AF_INET6;
		addr.addr6->sin6_port = net_htons(*svc->port);
	} else if (IS_ENABLED(CONFIG_NET_IPV4)) {
		af = NET_AF_INET;
		len = sizeof(*addr.addr4);

		addr.addr4->sin_family = NET_AF_INET;
		addr.addr4->sin_port = net_htons(*svc->port);
	} else {
		LOG_ERR("Neither IPv4 nor IPv6 is enabled");
		return -EINVAL;
	}

	h1 = is_service_h1(svc);
	h2 = is_service_h2(svc);
	h3 = is_service_h3(svc);
	h12_ok = fds[0].fd >= 0;
	h3_ok = fds[HTTP_SERVER_HTTP3_SOCKET_IDX].fd >= 0;

	if ((h1 || h2) && !h12_ok) {
		fd = setup_h1_h2_socket(svc, af, addr.addr, len);
		if (fd >= 0) {
			if (IS_ENABLED(CONFIG_NET_HTTP_SERVER_LOG_LEVEL_DBG)) {
				char ver_str[sizeof("/1.1/2")] = {0};

				if (h1) {
					strcat(ver_str, "/1.1");
				}

				if (h2) {
					strcat(ver_str, "/2");
				}

				LOG_DBG("Initialized HTTP%s Service %s:%u", ver_str,
					svc->host ? svc->host : "<any>", *svc->port);
			}

			*svc->fd = fd;
			fds[0].fd = fd;
			fds[0].events = ZSOCK_POLLIN;
			h12_ok = true;
		}
	}

	if (h3 && !h3_ok) {
		fd = setup_h3_socket(svc, af, addr.addr, len);
		if (fd >= 0) {
			LOG_DBG("Initialized HTTP%s Service %s:%u", "/3",
				svc->host ? svc->host : "<any>", *svc->port);

			*svc->fd_h3 = fd;
			fds[HTTP_SERVER_HTTP3_SOCKET_IDX].fd = fd;
			fds[HTTP_SERVER_HTTP3_SOCKET_IDX].events = ZSOCK_POLLIN;
			h3_ok = true;
		}
	}

	return h12_ok || h3_ok ? 0 : -EIO;
}

int http_server_init(struct http_server_ctx *ctx)
{
	int svc_count;
	int fd, i, required_fds;
	bool service_ok = false;

	HTTP_SERVICE_COUNT(&svc_count);

	if (svc_count > HTTP_SERVER_MAX_SERVICES) {
		LOG_ERR("Found %d HTTP services, but "
			"CONFIG_HTTP_SERVER_NUM_SERVICES only allows %d",
			svc_count, HTTP_SERVER_MAX_SERVICES);
		return -EINVAL;
	}

	/* Initialize fds */
	memset(ctx->fds, 0, sizeof(ctx->fds));
	memset(ctx->clients, 0, sizeof(ctx->clients));

	for (i = 0; i < ARRAY_SIZE(ctx->fds); i++) {
		ctx->fds[i].fd = INVALID_SOCK;
	}

	/* Clear stale events from a previous run. */
	k_msgq_purge(&server_msgq);

	/* Create an eventfd that can be used to trigger events during polling */
	fd = zvfs_eventfd(0, 0);
	if (fd < 0) {
		fd = -errno;
		LOG_ERR("eventfd failed (%d)", fd);
		return fd;
	}

	ctx->fds[0].fd = fd;
	ctx->fds[0].events = ZSOCK_POLLIN;

	i = 0;
	HTTP_SERVICE_FOREACH(svc) {
		check_service_version_config(svc);
		int ret = setup_service(svc, &ctx->fds[1 + i * HTTP_SERVER_SOCKETS_PER_SERVICE]);

		if (ret == 0) {
			service_ok = true;
		}
		++i;
	}

	if (!service_ok) {
		LOG_ERR("All services failed");
		/* Close eventfd socket */
		zsock_close(ctx->fds[0].fd);
		return -ESRCH;
	}

	ctx->listen_fds = 1 + svc_count * HTTP_SERVER_SOCKETS_PER_SERVICE;
	ctx->client_fds = ctx->listen_fds + HTTP_SERVER_MAX_CLIENTS;

	required_fds = ctx->client_fds + HTTP3_SERVER_MAX_STREAMS;
	if (required_fds > ARRAY_SIZE(ctx->fds)) {
		LOG_ERR("HTTP server fd table size mismatch: %d slots required, %zu allocated",
			required_fds, ARRAY_SIZE(ctx->fds));
		/* Close sockets */
		close_all_sockets(ctx);
		return -ENOMEM;
	}

	return 0;
}

static int accept_new_client(int server_fd)
{
	int new_socket;
	net_socklen_t addrlen;
	struct net_sockaddr_storage sa;

	memset(&sa, 0, sizeof(sa));
	addrlen = sizeof(sa);

	new_socket = zsock_accept(server_fd, (struct net_sockaddr *)&sa, &addrlen);
	if (new_socket < 0) {
		new_socket = -errno;
		LOG_DBG("[%d] accept failed (%d)", server_fd, new_socket);
		return new_socket;
	}

	if (IS_ENABLED(CONFIG_HTTP_SERVER_TCP_NODELAY)) {
		if (zsock_setsockopt(new_socket, NET_IPPROTO_TCP, ZSOCK_TCP_NODELAY,
				     &(int){1}, sizeof(int)) < 0) {
			LOG_DBG("[%d] failed to set TCP_NODELAY (%d)", new_socket, errno);
		}
	}

	const char * const addrstr =
		net_sprint_addr(sa.ss_family, &net_sin((struct net_sockaddr *)&sa)->sin_addr);
	LOG_DBG("New client from %s:%d", addrstr != NULL ? addrstr : "<unknown>",
		net_ntohs(net_sin((struct net_sockaddr *)&sa)->sin_port));

	return new_socket;
}

static void close_all_sockets(struct http_server_ctx *ctx)
{
	zsock_close(ctx->fds[0].fd); /* close eventfd */
	ctx->fds[0].fd = -1;

	for (int i = 1; i < ARRAY_SIZE(ctx->fds); i++) {
		if (ctx->fds[i].fd < 0) {
			continue;
		}

		if (i < ctx->listen_fds) {
			zsock_close(ctx->fds[i].fd);
		} else if (i < ctx->client_fds) {
			struct http_client_ctx *client =
				&server_ctx.clients[i - ctx->listen_fds];

			close_client_connection(client);
		} else {
			/* HTTP/3 stream sockets */
			zsock_close(ctx->fds[i].fd);
		}

		ctx->fds[i].fd = -1;
	}

	HTTP_SERVICE_FOREACH(svc) {
		*svc->fd = -1;

		if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
			*svc->fd_h3 = -1;
		}
	}
}

static void client_release_resources(struct http_client_ctx *client)
{
	struct http_resource_detail *detail;
	struct http_resource_detail_dynamic *dynamic_detail;
	struct http_request_ctx request_ctx;
	struct http_response_ctx response_ctx;

	HTTP_SERVICE_FOREACH(service) {
		HTTP_SERVICE_FOREACH_RESOURCE(service, resource) {
			detail = resource->detail;

			if (detail->type != HTTP_RESOURCE_TYPE_DYNAMIC) {
				continue;
			}

			dynamic_detail = (struct http_resource_detail_dynamic *)detail;

			if (dynamic_detail->holder != client) {
				continue;
			}

			/* If the client still holds the resource at this point,
			 * it means the transaction was not complete. Release
			 * the resource and notify application.
			 */
			dynamic_detail->holder = NULL;

			if (dynamic_detail->cb == NULL) {
				continue;
			}

			populate_request_ctx(&request_ctx, NULL, 0, NULL);

			dynamic_detail->cb(client, HTTP_SERVER_TRANSACTION_ABORTED, &request_ctx,
					   &response_ctx, dynamic_detail->user_data);
		}
	}
}

void http_server_release_client(struct http_client_ctx *client)
{
	int i;

	__ASSERT_NO_MSG(IS_ARRAY_ELEMENT(server_ctx.clients, client));

	/*
	 * Use the non-blocking cancel. The _sync variant deadlocks when
	 * called from within the work handler (client_timeout) because it
	 * waits for the work item to finish executing, which is us.
	 * The non-blocking cancel is sufficient: if the timer is pending it
	 * gets cancelled; if it is currently running (we are inside it) the
	 * cancel is a no-op, which is fine because the handler will not
	 * reschedule itself.
	 */
	(void)k_work_cancel_delayable(&client->inactivity_timer);

	client_release_resources(client);

#if defined(CONFIG_HTTP_SERVER_VERSION_2)
	http_hpack_dynamic_table_free(client->hpack_table);
	client->hpack_table = NULL;
#endif

	client->service->data->num_clients--;

	for (i = 0; i < server_ctx.listen_fds; i++) {
		int listen_fd;

		if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3) &&
		    client->is_h3) {
			listen_fd = *client->service->fd_h3;
		} else {
			listen_fd = *client->service->fd;
		}

		if (server_ctx.fds[i].fd == listen_fd) {
			server_ctx.fds[i].events = ZSOCK_POLLIN;
			break;
		}
	}

	for (i = server_ctx.listen_fds; i < server_ctx.client_fds; i++) {
		if (server_ctx.fds[i].fd == client->fd) {
			server_ctx.fds[i].fd = INVALID_SOCK;
			break;
		}
	}

	if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
		for (i = server_ctx.client_fds; i < ARRAY_SIZE(server_ctx.fds); i++) {
			for (int j = 0; j < ARRAY_SIZE(client->h3.stream_sock); j++) {
				if (server_ctx.fds[i].fd == client->h3.stream_sock[j]) {
					server_ctx.fds[i].fd = INVALID_SOCK;

					/* Close the fd to trigger quic_stream_unref() */
					if (client->h3.stream_sock[j] != INVALID_SOCK) {
						(void)zsock_close(client->h3.stream_sock[j]);
						reset_h3_stream_slot(client, j);
					}

					break;
				}
			}
		}
	}

	memset(client, 0, sizeof(struct http_client_ctx));
	client->fd = INVALID_SOCK;
}

static void close_client_connection(struct http_client_ctx *client)
{
	int fd = client->fd;

	if (fd >= 0) {
		http_server_release_client(client);

		(void)zsock_close(fd);
	}
}

/*
 * Close an HTTP/3 client, cleaning up all stream fds first so that
 * quic_stream_unref() fires for every stream before the connection fd
 * is closed. For HTTP/1.x and HTTP/2 clients this is identical to
 * close_client_connection().
 */
static void close_h3_or_plain_client(struct http_client_ctx *client,
				     struct zsock_pollfd fds[],
				     int max_fds)
{
	if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3) && client->is_h3) {
		h3_client_cleanup(client, fds, max_fds);
	}

	close_client_connection(client);
}

static void client_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct http_client_ctx *client =
		CONTAINER_OF(dwork, struct http_client_ctx, inactivity_timer);

	LOG_DBG("Client %p timeout", client);

	if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3) && client->is_h3) {
		LOG_DBG("[%p] %s client connection closing", client, "HTTP/3");

		close_h3_or_plain_client(client, server_ctx.fds, ARRAY_SIZE(server_ctx.fds));
	} else {
		LOG_DBG("[%p] %s client connection closing", client, "HTTP/1.x/2");

		/* Shutdown the socket. This will be detected by poll() and a proper
		 * cleanup will proceed.
		 */
		(void)zsock_shutdown(client->fd, ZSOCK_SHUT_RD);
	}
}

void http_client_timer_restart(struct http_client_ctx *client)
{
	__ASSERT_NO_MSG(IS_ARRAY_ELEMENT(server_ctx.clients, client));

	k_work_reschedule(&client->inactivity_timer, INACTIVITY_TIMEOUT);
}

static const struct http_service_desc *lookup_service(int server_fd)
{
	HTTP_SERVICE_FOREACH(svc) {
		if ((IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_1) ||
		     IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2)) &&
		    *svc->fd == server_fd) {
			return svc;
		}

		if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3) &&
		    *svc->fd_h3 == server_fd) {
			return svc;
		}
	}

	return NULL;
}

static bool is_h3_socket(int fd)
{
	if (!IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
		return false;
	}

	HTTP_SERVICE_FOREACH(svc) {
		if (*svc->fd_h3 == fd) {
			return true;
		}
	}

	return false;
}

static void init_client_ctx(struct http_client_ctx *client, const struct http_service_desc *svc,
			    int new_socket)
{
	client->fd = new_socket;
	client->service = svc;
	client->data_len = 0;
	client->server_state = HTTP_SERVER_PREFACE_STATE;
	client->has_upgrade_header = false;
	client->preface_sent = false;
	client->settings_acked = false;
	client->window_size = HTTP_SERVER_INITIAL_WINDOW_SIZE;
	client->hpack_table = NULL;
	client->hpack_table_missed = false;
	client->send_window_size = HTTP2_INITIAL_WINDOW_SIZE;
	client->peer_initial_window_size = HTTP2_INITIAL_WINDOW_SIZE;

	if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
		client->is_h3 = false;
		client->h3.conn_sock = INVALID_SOCK;

		for (int i = 0; i < ARRAY_SIZE(client->h3.stream_sock); i++) {
			reset_h3_stream_slot(client, i);
		}
	}

	memset(client->buffer, 0, sizeof(client->buffer));
	memset(client->url_buffer, 0, sizeof(client->url_buffer));
	k_work_init_delayable(&client->inactivity_timer, client_timeout);
	http_client_timer_restart(client);

	ARRAY_FOR_EACH(client->streams, i) {
		client->streams[i].stream_state = HTTP2_STREAM_IDLE;
		client->streams[i].stream_id = 0;
	}

	client->current_stream = NULL;
}

static int handle_http_preface(struct http_client_ctx *client)
{
	LOG_DBG("HTTP_SERVER_PREFACE_STATE.");

	if (client->data_len < sizeof(HTTP2_PREFACE) - 1) {
		/* We don't have full preface yet, get more data. */
		return -EAGAIN;
	}

	if (IS_ENABLED(CONFIG_HTTP_SERVER_CAPTURE_HEADERS)) {
		client->header_capture_ctx.count = 0;
		client->header_capture_ctx.cursor = 0;
		client->header_capture_ctx.status = HTTP_HEADER_STATUS_OK;
	}

	if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_1) &&
	    strncmp(client->cursor, HTTP2_PREFACE, sizeof(HTTP2_PREFACE) - 1) != 0) {
		return enter_http1_request(client);
	}

	return IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
		enter_http2_request(client) : -ENOTSUP;
}

static int handle_http_done(struct http_client_ctx *client)
{
	LOG_DBG("HTTP_SERVER_DONE_STATE");

	close_client_connection(client);

	return -EAGAIN;
}

int enter_http_done_state(struct http_client_ctx *client)
{
	close_client_connection(client);

	client->server_state = HTTP_SERVER_DONE_STATE;

	return -EAGAIN;
}

/* An HTTP/2 DATA, HEADERS, CONTINUATION or SETTINGS frame without payload
 * leaves nothing in the buffer once its header is parsed. It still has to be
 * processed now: it may end the header block or the request, and the client
 * may send nothing more until it is answered.
 */
static bool http2_empty_frame_pending(const struct http_client_ctx *client)
{
	if (!IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) || client->current_frame.length != 0) {
		return false;
	}

	return client->server_state == HTTP_SERVER_FRAME_DATA_STATE ||
	       client->server_state == HTTP_SERVER_FRAME_HEADERS_STATE ||
	       client->server_state == HTTP_SERVER_FRAME_CONTINUATION_STATE ||
	       client->server_state == HTTP_SERVER_FRAME_SETTINGS_STATE;
}

static int handle_http_request(struct http_client_ctx *client)
{
	int ret = -EINVAL;

	client->cursor = client->buffer;

	do {
		switch (client->server_state) {
		case HTTP_SERVER_FRAME_DATA_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_data(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_PREFACE_STATE:
			ret = handle_http_preface(client);
			break;
		case HTTP_SERVER_REQUEST_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_1) ?
				handle_http1_request(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_HEADER_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_header(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_HEADERS_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_headers(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_CONTINUATION_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_continuation(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_SETTINGS_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_settings(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_WINDOW_UPDATE_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_window_update(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_RST_STREAM_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_rst_stream(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_GOAWAY_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_goaway(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_PRIORITY_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_priority(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_PING_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_ping(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_UNKNOWN_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_unknown(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_FRAME_PADDING_STATE:
			ret = IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_2) ?
				handle_http_frame_padding(client) : -ENOTSUP;
			break;
		case HTTP_SERVER_DONE_STATE:
			ret = handle_http_done(client);
			break;
		default:
			ret = handle_http_done(client);
			break;
		}
	} while (ret >= 0 && (client->data_len > 0 || http2_empty_frame_pending(client)));

	if (ret < 0 && ret != -EAGAIN) {
		return ret;
	}

	if (client->data_len > 0) {
		if (client->cursor < client->buffer ||
		    client->cursor > client->buffer + sizeof(client->buffer) ||
		    client->data_len >
			    (size_t)(client->buffer + sizeof(client->buffer) - client->cursor)) {
			/* The RX length no longer describes client->buffer, so
			 * drop the connection before it is used.
			 */
			LOG_ERR("Invalid RX state: cursor %p, data_len %zu, buffer %p/%zu",
				(void *)client->cursor, client->data_len,
				(void *)client->buffer, sizeof(client->buffer));
			return -EINVAL;
		}

		/* Move any remaining data in the buffer. */
		memmove(client->buffer, client->cursor, client->data_len);
	}

	return 0;
}

struct http_client_ctx *h3_find_client(int conn_sock, int *idx)
{
	struct http_server_ctx *ctx = &server_ctx;

	for (int j = ctx->listen_fds; j < ctx->client_fds; j++) {
		struct http_client_ctx *h3_client;

		if (ctx->fds[j].fd == INVALID_SOCK) {
			continue;
		}

		*idx = j - ctx->listen_fds;
		h3_client = &ctx->clients[*idx];

		/* Match by connection socket (all streams on same connection share context) */
		if (h3_client->is_h3 && h3_client->h3.conn_sock == conn_sock) {
			return h3_client;
		}
	}

	return NULL;
}

struct http_client_ctx *get_h3_client_by_stream_fd(struct http_server_ctx *ctx,
						   int stream_fd,
						   int *idx)
{
	for (int i = ctx->listen_fds; i < ctx->client_fds; i++) {
		struct http_client_ctx *h3_client;

		h3_client = &ctx->clients[i - ctx->listen_fds];

		for (int j = 0; j < ARRAY_SIZE(h3_client->h3.stream_sock); j++) {
			if (stream_fd == h3_client->h3.stream_sock[j]) {
				*idx = i - ctx->listen_fds;

				LOG_DBG("Found stream fd %d client #%d",
					stream_fd, *idx);
				return h3_client;
			}
		}
	}

	return NULL;
}

static int get_h3_stream_slot(const struct http_client_ctx *client, int stream_fd)
{
	for (int i = 0; i < ARRAY_SIZE(client->h3.stream_sock); i++) {
		if (client->h3.stream_sock[i] == stream_fd) {
			return i;
		}
	}

	return -1;
}

static void reset_h3_stream_slot(struct http_client_ctx *client, int slot)
{
	client->h3.stream_sock[slot] = INVALID_SOCK;
	client->h3.headers_sent[slot] = false;
	memset(&client->h3.streams[slot], 0, sizeof(client->h3.streams[slot]));
}

static void restore_h3_stream_state(struct http_client_ctx *client, int slot)
{
	struct http3_stream_ctx *stream = &client->h3.streams[slot];

	memcpy(client->buffer, stream->buffer, sizeof(client->buffer));
	client->data_len = stream->data_len;
	client->current_detail = stream->current_detail;
	memcpy(client->url_buffer, stream->url_buffer, sizeof(client->url_buffer));
	client->method = stream->method;
	client->header_capture_ctx = stream->header_capture_ctx;
}

static void store_h3_stream_state(struct http_client_ctx *client, int slot)
{
	struct http3_stream_ctx *stream = &client->h3.streams[slot];

	memcpy(stream->buffer, client->buffer, sizeof(stream->buffer));
	stream->data_len = client->data_len;
	stream->current_detail = client->current_detail;
	memcpy(stream->url_buffer, client->url_buffer, sizeof(stream->url_buffer));
	stream->method = client->method;
	stream->header_capture_ctx = client->header_capture_ctx;
}

static int add_h3_stream_poll(struct http_client_ctx *client,
			      struct zsock_pollfd *fds,
			      int fd_count,
			      int stream_sock)
{
	int pos = INVALID_SOCK;

	for (int i = 0; i < ARRAY_SIZE(client->h3.stream_sock); i++) {
		if (client->h3.stream_sock[i] == INVALID_SOCK) {
			client->h3.stream_sock[i] = stream_sock;
			client->h3.headers_sent[i] = false;
			memset(&client->h3.streams[i], 0,
			       sizeof(client->h3.streams[i]));
			pos = i;
			break;
		}
	}

	if (pos == INVALID_SOCK) {
		LOG_ERR("No space for new H3 stream sock in client context");
		return -ENOMEM;
	}

	for (int i = 0; i < fd_count; i++) {
		if (fds[i].fd != INVALID_SOCK) {
			continue;
		}

		fds[i].fd = stream_sock;
		fds[i].events = ZSOCK_POLLIN;
		fds[i].revents = 0;

		return 0;
	}

	reset_h3_stream_slot(client, pos);

	return -ENOMEM;
}

/* Zero out a poll slot so it is no longer monitored. */
static void invalidate_poll_fd(struct zsock_pollfd *pfd)
{
	pfd->fd = INVALID_SOCK;
	pfd->events = 0;
	pfd->revents = 0;
}

/*
 * A connection fd raised POLLHUP: the remote end hung up.
 * For client slots (i >= listen_fds) clean up and close;
 * for listen slots just clear the event (shouldn't happen normally).
 */
static void handle_client_disconnect(struct http_server_ctx *ctx, int i)
{
	struct http_client_ctx *client;

	if (i < ctx->listen_fds) {
		return;
	}

	client = &ctx->clients[i - ctx->listen_fds];

	LOG_DBG("Client #%d has disconnected", i - ctx->listen_fds);

	close_h3_or_plain_client(client, ctx->fds, ARRAY_SIZE(ctx->fds));
}

/*
 * A connection fd raised POLLERR. Returns -errno for listen-socket
 * errors (caller should go to closing), 0 for client errors (already
 * handled).
 */
static int handle_client_error(struct http_server_ctx *ctx, int i)
{
	int sock_error = 0;
	net_socklen_t optlen = sizeof(sock_error);

	(void)zsock_getsockopt(ctx->fds[i].fd, ZSOCK_SOL_SOCKET,
			       ZSOCK_SO_ERROR, &sock_error, &optlen);
	LOG_DBG("Error on fd %d (%d)", ctx->fds[i].fd, sock_error);

	if (i >= ctx->listen_fds) {
		struct http_client_ctx *client = &ctx->clients[i - ctx->listen_fds];

		close_h3_or_plain_client(client, ctx->fds, ARRAY_SIZE(ctx->fds));
		return 0;
	}

	/* Listen socket error */
	if (-sock_error == -ENETDOWN) {
		LOG_INF("Network is down");
	} else {
		LOG_ERR("Listening socket error, aborting. (%d)", -sock_error);
	}

	return -sock_error;
}

/*
 * A listen fd has POLLIN: accept an incoming connection (HTTP/1.x, HTTP/2
 * or HTTP/3) and register it in the poll table.
 */
static void handle_listen_pollin(struct http_server_ctx *ctx, int i)
{
	bool is_h3_conn = is_h3_socket(ctx->fds[i].fd);
	const struct http_service_desc *service;
	int new_socket;
	int j;

	service = lookup_service(ctx->fds[i].fd);
	if (service == NULL) {
		LOG_ERR("Received event on fd %d not associated with any service",
			ctx->fds[i].fd);
		return;
	}

	if (service->data->num_clients >= service->concurrent) {
		ctx->fds[i].events = 0;
		return;
	}

	if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3) && is_h3_conn) {
		if (ctx->fds[i].fd != *service->fd_h3) {
			return;
		}

		LOG_DBG("Accepting new QUIC client connection on fd %d",
			ctx->fds[i].fd);
		new_socket = accept_h3_connection(ctx->fds[i].fd);
		if (new_socket < 0) {
			LOG_DBG("H3 conn accept fail: %d", new_socket);
			return;
		}

		LOG_DBG("New QUIC connection socket %d accepted", new_socket);
	} else {
		new_socket = accept_new_client(ctx->fds[i].fd);
		if (new_socket < 0) {
			LOG_DBG("Cannot accept client in fd %d (%d)",
				ctx->fds[i].fd, -errno);
			return;
		}
	}

	/* Find a free slot in the client section of the poll table */
	for (j = ctx->listen_fds; j < ctx->client_fds; j++) {
		int idx;

		if (ctx->fds[j].fd != INVALID_SOCK) {
			continue;
		}

		ctx->fds[j].fd = new_socket;
		ctx->fds[j].events = ZSOCK_POLLIN;
		ctx->fds[j].revents = 0;

		service->data->num_clients++;
		idx = j - ctx->listen_fds;

		LOG_DBG("Init client #%d", idx);
		init_client_ctx(&ctx->clients[idx], service, new_socket);

		if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3) && is_h3_conn) {
			int ret;

			ctx->clients[idx].is_h3 = true;
			ctx->clients[idx].server_state = HTTP_SERVER_H3_STREAM_STATE;
			ctx->clients[idx].h3.conn_sock = new_socket;

			ret = h3_open_uni_streams(&ctx->clients[idx], new_socket);
			if (ret < 0) {
				LOG_DBG("H3: Failed to open uni streams (%d)", ret);
				/* Non-fatal, continue without uni streams */
			}
		}

		return;
	}

	LOG_DBG("No free slot found.");
	zsock_close(new_socket);
}

/*
 * An existing H3 connection fd has POLLIN: accept and register the
 * new incoming stream, or detect that the connection has closed.
 */
static void handle_h3_conn_pollin(struct http_server_ctx *ctx, int i)
{
	struct http_client_ctx *client;
	int sock_error;
	net_socklen_t optlen = sizeof(sock_error);
	int new_socket = INVALID_SOCK;
	int idx;
	int ret;

	ret = accept_h3_stream(ctx->fds[i].fd, &new_socket);
	if (ret < 0 && ret != -EAGAIN) {
		/* Hard error, connection is closing */
		client = h3_find_client(ctx->fds[i].fd, &idx);
		if (client != NULL) {
			h3_client_cleanup(client, ctx->fds, ARRAY_SIZE(ctx->fds));
			close_client_connection(client);
		}

		return;
	}

	if (ret == H3_STREAM_IGNORED) {
		return;
	}

	if (new_socket != INVALID_SOCK) {
		/* Real stream accepted */
		client = &ctx->clients[i - ctx->listen_fds];
		ret = add_h3_stream_poll(client, &ctx->fds[ctx->client_fds],
					 ARRAY_SIZE(ctx->fds) - ctx->client_fds,
					 new_socket);
		if (ret == -ENOMEM) {
			LOG_DBG("No free slot for new H3 stream %d", new_socket);
			zsock_close(new_socket);
		}

		return;
	}

	if (ret == -EAGAIN) {
		/*
		 * No stream queued but POLLIN fired. This happens when
		 * quic_endpoint_notify_streams_closed() wakes the accept
		 * semaphore with nothing in it. Probe SO_ERROR to distinguish
		 * a closed connection from a harmless spurious wakeup.
		 */
		sock_error = 0;
		zsock_getsockopt(ctx->fds[i].fd, ZSOCK_SOL_SOCKET,
				 ZSOCK_SO_ERROR, &sock_error, &optlen);
		if (sock_error != 0) {
			LOG_DBG("QUIC connection fd %d closed during accept (err=%d)",
				ctx->fds[i].fd, sock_error);

			client = h3_find_client(ctx->fds[i].fd, &idx);
			if (client != NULL) {
				close_h3_or_plain_client(client, ctx->fds,
							 ARRAY_SIZE(ctx->fds));
			} else {
				zsock_close(ctx->fds[i].fd);
				invalidate_poll_fd(&ctx->fds[i]);
			}
		}

		return;
	}

	/* accept returned INVALID_SOCK without -EAGAIN: check SO_ERROR */
	sock_error = 0;
	zsock_getsockopt(ctx->fds[i].fd, ZSOCK_SOL_SOCKET,
			 ZSOCK_SO_ERROR, &sock_error, &optlen);
	if (sock_error != 0) {
		LOG_DBG("QUIC connection fd %d closed (err=%d)",
			ctx->fds[i].fd, sock_error);

		client = h3_find_client(ctx->fds[i].fd, &idx);
		if (client != NULL) {
			close_h3_or_plain_client(client, ctx->fds,
						 ARRAY_SIZE(ctx->fds));
		} else {
			zsock_close(ctx->fds[i].fd);
			invalidate_poll_fd(&ctx->fds[i]);
		}
	}
}

/*
 * An HTTP/1.x or HTTP/2 connection fd has POLLIN: receive data and
 * dispatch the request.
 */
static void handle_http_data(struct http_server_ctx *ctx, int i)
{
	struct http_client_ctx *client = &ctx->clients[i - ctx->listen_fds];
	int ret;

	ret = zsock_recv(client->fd, client->buffer + client->data_len,
			 sizeof(client->buffer) - client->data_len, 0);
	if (ret <= 0) {
		if (ret == 0) {
			LOG_DBG("Connection closed by peer for client #%d",
				i - ctx->listen_fds);
		} else {
			LOG_DBG("[%p] Error reading from socket %d (%d)",
				client, client->fd, -errno);
		}

		close_client_connection(client);
		return;
	}

	client->data_len += ret;
	http_client_timer_restart(client);

	ret = handle_http_request(client);
	if (ret < 0 && ret != -EAGAIN) {
		if (ret == -ENOTCONN) {
			LOG_DBG("Client closed connection while handling request");
		} else {
			LOG_ERR("HTTP request handling error (%d)", ret);
		}

		close_client_connection(client);
	} else if (client->data_len >= sizeof(client->buffer)) {
		LOG_ERR("RX buffer too small to handle request");
		close_client_connection(client);
	}
}

/*
 * An H3 unidirectional stream fd has POLLIN: identify it if not yet
 * known, then forward data to the appropriate handler.
 * Returns true if the poll slot should be kept, false if it was closed.
 */
static void handle_h3_uni_stream(struct http_server_ctx *ctx, int i,
				 struct http_client_ctx *client)
{
	struct h3_conn_ctx *h3_ctx = h3_get_conn_ctx(client);
	int stream_fd = ctx->fds[i].fd;
	bool identified;
	int ret;
	int j;

	identified = h3_ctx != NULL &&
		(stream_fd == h3_ctx->peer_control_stream ||
		 stream_fd == h3_ctx->peer_qpack_encoder_stream ||
		 stream_fd == h3_ctx->peer_qpack_decoder_stream);

	/*
	 * Remove from h3.stream_sock[] before processing so it is not
	 * left there if the stream closes during the handler.  We restore
	 * it below if the stream is still live.
	 */
	for (j = 0; j < ARRAY_SIZE(client->h3.stream_sock); j++) {
		if (client->h3.stream_sock[j] == stream_fd) {
			reset_h3_stream_slot(client, j);
			break;
		}
	}

	if (!identified) {
		ret = h3_identify_uni_stream(client, stream_fd);
		if (ret == -EAGAIN) {
			/* Still unidentified, put it back */
			for (j = 0; j < ARRAY_SIZE(client->h3.stream_sock); j++) {
				if (client->h3.stream_sock[j] == INVALID_SOCK) {
					client->h3.stream_sock[j] = stream_fd;
					client->h3.headers_sent[j] = false;
					memset(&client->h3.streams[j], 0,
					       sizeof(client->h3.streams[j]));
					break;
				}
			}

			return;
		}

		if (ret == H3_STREAM_IGNORED) {
			invalidate_poll_fd(&ctx->fds[i]);
			return;
		}

		if (ret < 0) {
			if (h3_ctx != NULL &&
			    (stream_fd == h3_ctx->peer_control_stream ||
			     stream_fd == h3_ctx->peer_qpack_encoder_stream ||
			     stream_fd == h3_ctx->peer_qpack_decoder_stream)) {
				/* The stream was taken into use before it
				 * failed, handle it like a failure later on.
				 */
				goto critical_stream_failed;
			}

			zsock_close(stream_fd);
			invalidate_poll_fd(&ctx->fds[i]);
			return;
		}
	}

	/* Identified: pass to the appropriate stream data handler */
	ret = h3_handle_uni_stream_data(client, stream_fd);
	if (ret < 0) {
		goto critical_stream_failed;
	}

	return;

critical_stream_failed:
	/*
	 * The control stream and the QPACK streams are critical: when one of
	 * them is closed or carries invalid data, the connection cannot go on
	 * (RFC 9114 ch. 6.2.1 and ch. 7.2.4, RFC 9204 ch. 4.2). Close the
	 * whole connection. Closing only the stream here would leave its fd
	 * number recorded in the connection context, and the connection
	 * teardown would later close whatever socket has that number by then.
	 */
	LOG_DBG("[%p] H3: critical stream fd %d failed (%d), closing connection",
		client, stream_fd, ret);
	close_h3_or_plain_client(client, ctx->fds, ARRAY_SIZE(ctx->fds));
}

/*
 * An H3 bidirectional request stream fd has POLLIN: receive the request
 * body and dispatch it. Manages the poll slot and stream_sock[] tracking.
 */
static void handle_h3_bidi_stream(struct http_server_ctx *ctx, int i,
				  struct http_client_ctx *client)
{
	int closed_fd;
	int conn_fd;
	int slot;
	int ret;

	slot = get_h3_stream_slot(client, ctx->fds[i].fd);
	if (slot < 0) {
		LOG_ERR("[%p] H3: missing stream slot for fd %d",
			client, ctx->fds[i].fd);
		close_h3_or_plain_client(client, ctx->fds, ARRAY_SIZE(ctx->fds));
		return;
	}

	restore_h3_stream_state(client, slot);

	ret = zsock_recv(ctx->fds[i].fd, client->buffer + client->data_len,
			 sizeof(client->buffer) - client->data_len, 0);
	if (ret <= 0) {
		closed_fd = ctx->fds[i].fd;

		if (ret == 0) {
			LOG_DBG("[%p] H3: stream fd %d reached FIN", client, closed_fd);

			conn_fd = client->fd;
			client->fd = closed_fd;
			ret = handle_http3_stream_fin(client);
			client->fd = conn_fd;

			if (ret < 0) {
				LOG_ERR("[%p] H3: request completion on FIN failed (%d)",
					client, ret);
				close_h3_or_plain_client(client, ctx->fds,
							 ARRAY_SIZE(ctx->fds));
				return;
			}
		} else {
			LOG_DBG("[%p] Error reading from socket %d (%d)",
				client, ctx->fds[i].fd, -errno);
		}

		zsock_close(closed_fd);
		invalidate_poll_fd(&ctx->fds[i]);

		reset_h3_stream_slot(client, slot);

		return;
	}

	client->data_len += ret;
	http_client_timer_restart(client);

	/* Temporarily swap client->fd to the stream fd for sending */
	conn_fd = client->fd;
	client->fd = ctx->fds[i].fd;
	ret = handle_http3_request(client);
	client->fd = conn_fd;

	if (ret < 0 && ret != -EAGAIN) {
		if (ret == -ENOTCONN) {
			LOG_DBG("Client closed connection while handling request");
		} else {
			LOG_ERR("HTTP request handling error (%d)", ret);
		}

		close_h3_or_plain_client(client, ctx->fds, ARRAY_SIZE(ctx->fds));

	} else if (ret == 0) {
		/* Response complete, shutdown+FIN already sent; clear poll slot */
		closed_fd = ctx->fds[i].fd;

		zsock_close(closed_fd);
		invalidate_poll_fd(&ctx->fds[i]);

		reset_h3_stream_slot(client, slot);

		LOG_DBG("[%p] H3: stream fd %d closed after complete response",
			client, closed_fd);

	} else if (client->data_len >= sizeof(client->buffer)) {
		LOG_ERR("RX buffer too small to handle request");
		close_h3_or_plain_client(client, ctx->fds, ARRAY_SIZE(ctx->fds));
	} else {
		store_h3_stream_state(client, slot);
	}
}

#ifdef CONFIG_HTTP_SERVER_RUNTIME_SERVICE_CONTROL
static void http_server_rescan_svc(struct http_server_ctx *ctx)
{
	int i = 0;

	HTTP_SERVICE_FOREACH(svc) {
		if (svc->data->disabled &&
		    (*svc->fd != -1 ||
		     (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3) && *svc->fd_h3 != -1))) {
			/* Close service sockets */
			if (ctx->fds[1 + i * HTTP_SERVER_SOCKETS_PER_SERVICE].fd != -1) {
				zsock_close(ctx->fds[1 + i * HTTP_SERVER_SOCKETS_PER_SERVICE].fd);
				invalidate_poll_fd(
					&ctx->fds[1 + i * HTTP_SERVER_SOCKETS_PER_SERVICE]);
			}
			if (HTTP_SERVER_SOCKETS_PER_SERVICE == 2 &&
			    ctx->fds[1 + i * HTTP_SERVER_SOCKETS_PER_SERVICE + 1].fd != -1) {
				zsock_close(
					ctx->fds[1 + i * HTTP_SERVER_SOCKETS_PER_SERVICE + 1].fd);
				invalidate_poll_fd(
					&ctx->fds[1 + i * HTTP_SERVER_SOCKETS_PER_SERVICE + 1]);
			}
			*svc->fd = -1;
			if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
				*svc->fd_h3 = -1;
			}

			/* Close client sockets and HTTP/3 stream sockets associated with disabled
			 * service.
			 */
			for (int client = ctx->listen_fds; client < ctx->client_fds; ++client) {
				if (ctx->fds[client].fd < 0) {
					continue;
				}
				struct http_client_ctx *client_ctx =
					&ctx->clients[client - ctx->listen_fds];
				if (client_ctx->service == svc) {
					close_h3_or_plain_client(client_ctx, ctx->fds,
								 ARRAY_SIZE(ctx->fds));
				}
			}
		} else if (!svc->data->disabled &&
			   (((is_service_h1(svc) || is_service_h2(svc)) &&
			     *svc->fd == INVALID_SOCK) ||
			    (is_service_h3(svc) && *svc->fd_h3 == INVALID_SOCK))) {
			/* Open service sockets */
			setup_service(svc, &ctx->fds[1 + i * HTTP_SERVER_SOCKETS_PER_SERVICE]);
		}
		++i;
	}
}
#endif

static int http_server_run(struct http_server_ctx *ctx)
{
	zvfs_eventfd_t value = 0;
	int ret;
	int i;

	while (1) {
		ret = zsock_poll(ctx->fds, ARRAY_SIZE(ctx->fds), -1);
		if (ret < 0) {
			ret = -errno;
			LOG_DBG("poll failed (%d)", ret);
			goto closing;
		}

		if (ret == 0) {
			/* With an infinite timeout zsock_poll() can still return
			 * 0 when a wake source fired but no fd reported an event.
			 * Re-poll instead of breaking: the break path skips
			 * close_all_sockets(), leaking the sockets and leaving
			 * the client inactivity timers armed, which the caller's
			 * re-init then memsets - corrupting the kernel timeout
			 * list.
			 */
			continue;
		}

		/* event on fds[0] */
		if (ctx->fds[0].revents) {
			zvfs_eventfd_read(ctx->fds[0].fd, &value);
			/* Each writer increments by one, so eventfd value should match number of
			 * messages queued in server_msgq.
			 */
			for (zvfs_eventfd_t msgs = 0u; msgs < value; ++msgs) {
				struct http_server_cmd cmd;

				if (k_msgq_get(&server_msgq, &cmd, K_NO_WAIT) != 0) {
					LOG_DBG("Spurious event");
					break;
				}
				if (cmd.command == HTTP_SERVER_CMD_STOP) {
					LOG_DBG("Received stop event. exiting ..");
					ret = 0;
					goto closing;
				}
#ifdef CONFIG_HTTP_SERVER_RUNTIME_SERVICE_CONTROL
				if (cmd.command == HTTP_SERVER_CMD_RESCAN_SERVICES) {
					http_server_rescan_svc(ctx);
				}
#endif
			}
		}

		/* Listen + client connection fds */
		for (i = 1; i < ctx->client_fds; i++) {
			if (ctx->fds[i].fd < 0) {
				continue;
			}

			if (ctx->fds[i].revents & ZSOCK_POLLHUP) {
				handle_client_disconnect(ctx, i);
				continue;
			}

			if (ctx->fds[i].revents & ZSOCK_POLLERR) {
				ret = handle_client_error(ctx, i);
				if (ret < 0) {
					goto closing;
				}

				continue;
			}

			if (!(ctx->fds[i].revents & ZSOCK_POLLIN)) {
				continue;
			}

			if (i < ctx->listen_fds) {
				handle_listen_pollin(ctx, i);
				continue;
			}

			if (IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3) &&
			    quic_is_connection_socket(ctx->fds[i].fd)) {
				handle_h3_conn_pollin(ctx, i);
				continue;
			}

			handle_http_data(ctx, i);
		}

		if (!IS_ENABLED(CONFIG_HTTP_SERVER_VERSION_3)) {
			continue;
		}

		/* HTTP/3 stream fds */
		for (i = ctx->client_fds; i < ARRAY_SIZE(ctx->fds); i++) {
			struct http_client_ctx *client;
			int idx;

			if (ctx->fds[i].fd < 0) {
				continue;
			}

			if ((ctx->fds[i].revents & ZSOCK_POLLHUP) &&
			    !(ctx->fds[i].revents & ZSOCK_POLLIN)) {
				LOG_DBG("Stream #%d is closed", i - ctx->client_fds);
				invalidate_poll_fd(&ctx->fds[i]);
				continue;
			}

			if (!(ctx->fds[i].revents & ZSOCK_POLLIN)) {
				continue;
			}

			client = get_h3_client_by_stream_fd(ctx, ctx->fds[i].fd, &idx);
			if (client == NULL) {
				client = h3_find_client_for_uni_stream(ctx->fds[i].fd);
				if (client == NULL) {
					LOG_DBG("No client found for stream fd %d",
						ctx->fds[i].fd);
					invalidate_poll_fd(&ctx->fds[i]);
					continue;
				}
			}

			if (h3_is_unidirectional_stream(ctx->fds[i].fd)) {
				handle_h3_uni_stream(ctx, i, client);
			} else {
				handle_h3_bidi_stream(ctx, i, client);
			}
		}
	}

	return 0;

closing:
	close_all_sockets(ctx);
	return ret;
}

/* Compare a path and a resource string. The path string comes from the HTTP request and may be
 * terminated by either '?' or '\0'. The resource string is registered along with the resource and
 * may only be terminated by `\0`.
 */
static int compare_strings(const char *path, const char *resource)
{
	while ((*path && *resource) && (*path == *resource) && (*path != '?')) {
		path++;
		resource++;
	}

	/* Check if both strings have reached their terminators */
	if ((*path == '\0' || *path == '?') && (*resource == '\0')) {
		return 0; /* Strings are equal */
	}

	return 1; /* Strings are not equal */
}

int http_server_path_len_without_query(const char *path)
{
	int len = 0;

	while ((path[len] != '\0') && (path[len] != '?')) {
		len++;
	}

	return len;
}

static bool skip_this(const struct http_resource_detail *detail, bool is_websocket)
{
#ifdef CONFIG_HTTP_SERVER_RUNTIME_RESOURCE_CONTROL
	if (detail->disabled) {
		return true;
	}
#endif

	if (is_websocket) {
		if (detail->type != HTTP_RESOURCE_TYPE_WEBSOCKET) {
			return true;
		}
	} else {
		if (detail->type == HTTP_RESOURCE_TYPE_WEBSOCKET) {
			return true;
		}
	}

	return false;
}

/* Drops a fragment, which is not part of a request target (RFC 9112 section 3.2.1), and resolves
 * '.' / '..' in the path portion of the URL (everything before the first '?') so the
 * caller-visible buffer holds a canonical form. The query portion is preserved unchanged. The
 * output is always shorter or equal in length, so the in-place rewrite is safe.
 */
void http_server_remove_dot_segments(char *path)
{
	char *fragment = strchr(path, '#');
	char *in = path;
	char *out = path;
	char *query;
	size_t qtail_len;

	if (fragment != NULL) {
		*fragment = '\0';
	}

	query = strchr(path, '?');
	qtail_len = (query != NULL) ? strlen(query) : 0;

	while ((*in != '\0') && (in != query)) {
		if (in[0] == '.') {
			if (in[1] == '/') {
				in += 2;
				continue;
			} else if ((in[1] == '.') && (in[2] == '/')) {
				in += 3;
				continue;
			} else if ((in[1] == '\0') || (in + 1 == query)) {
				in += 1;
				continue;
			} else if ((in[1] == '.') &&
					((in[2] == '\0') || (in + 2 == query))) {
				in += 2;
				continue;
			}
		} else if ((in[0] == '/') && (in[1] == '.')) {
			if (in[2] == '/') {
				in += 2;
				continue;
			} else if ((in[2] == '\0') || ((in + 2) == query)) {
				in += 2;
				*out++ = '/';
				continue;
			} else if ((in[2] == '.') && (in[3] == '/')) {
				in += 3;
				while ((out > path) && (*(out - 1) != '/')) {
					out--;
				}
				if (out > path) {
					out--;
				}
				continue;
			} else if ((in[2] == '.') && ((in[3] == '\0') || ((in + 3) == query))) {
				in += 3;
				while ((out > path) && (*(out - 1) != '/')) {
					out--;
				}
				if (out > path) {
					out--;
				}
				*out++ = '/';
				continue;
			}
		}

		/* Move the first segment to output: leading char (often '/') plus
		 * all non-'/' bytes up to the next segment boundary.
		 */
		*out++ = *in++;
		while ((*in != '\0') && (in != query) && (*in != '/')) {
			*out++ = *in++;
		}
	}

	if (qtail_len > 0) {
		memmove(out, query, qtail_len);
		out += qtail_len;
	}
	*out = '\0';
}

struct http_resource_detail *get_resource_detail(const struct http_service_desc *service,
						 const char *path, int *path_len, bool is_websocket)
{
	HTTP_SERVICE_FOREACH_RESOURCE(service, resource) {
		if (skip_this(resource->detail, is_websocket)) {
			continue;
		}

		if (compare_strings(path, resource->resource) == 0) {
			NET_DBG("Got match for %s", resource->resource);

			*path_len = strlen(resource->resource);
			return resource->detail;
		}
	}

	if (IS_ENABLED(CONFIG_HTTP_SERVER_RESOURCE_WILDCARD)) {
		HTTP_SERVICE_FOREACH_RESOURCE(service, resource) {
			int ret;

			if (skip_this(resource->detail, is_websocket)) {
				continue;
			}

			ret = fnmatch(resource->resource, path, (FNM_PATHNAME | FNM_LEADING_DIR));
			if (ret == 0) {
				*path_len = http_server_path_len_without_query(path);
				return resource->detail;
			}
		}
	}

	if (service->res_fallback != NULL && !skip_this(service->res_fallback, is_websocket)) {
		*path_len = http_server_path_len_without_query(path);
		return service->res_fallback;
	}

	NET_DBG("No match for %s", path);

	return NULL;
}

/* Like fs_stat(), but only a regular file counts: a directory of that name
 * is not something the server can serve.
 */
static int stat_file(const char *fname, struct fs_dirent *dirent)
{
	int ret = fs_stat(fname, dirent);

	if ((ret == 0) && (dirent->type != FS_DIR_ENTRY_FILE)) {
		return -ENOENT;
	}

	return ret;
}

int http_server_find_file(char *fname, size_t fname_size, size_t *file_size,
			  uint8_t supported_compression, enum http_compression *chosen_compression)
{
	struct fs_dirent dirent;
	int ret;

	if (IS_ENABLED(CONFIG_HTTP_SERVER_COMPRESSION)) {
		const size_t len = strlen(fname);
		*chosen_compression = HTTP_NONE;
		if (IS_BIT_SET(supported_compression, HTTP_BR)) {
			snprintk(fname + len, fname_size - len, ".br");
			ret = stat_file(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_BR;
				goto return_filename;
			}
		}
		if (IS_BIT_SET(supported_compression, HTTP_GZIP)) {
			snprintk(fname + len, fname_size - len, ".gz");
			ret = stat_file(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_GZIP;
				goto return_filename;
			}
		}
		if (IS_BIT_SET(supported_compression, HTTP_ZSTD)) {
			snprintk(fname + len, fname_size - len, ".zst");
			ret = stat_file(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_ZSTD;
				goto return_filename;
			}
		}
		if (IS_BIT_SET(supported_compression, HTTP_COMPRESS)) {
			snprintk(fname + len, fname_size - len, ".lzw");
			ret = stat_file(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_COMPRESS;
				goto return_filename;
			}
		}
		if (IS_BIT_SET(supported_compression, HTTP_DEFLATE)) {
			snprintk(fname + len, fname_size - len, ".zz");
			ret = stat_file(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_DEFLATE;
				goto return_filename;
			}
		}
		/* No compressed file found, try the original filename */
		fname[len] = '\0';
	}
	ret = stat_file(fname, &dirent);
	if (ret != 0) {
		return -ENOENT;
	}

return_filename:
	*file_size = dirent.size;
	return ret;
}

static bool path_has_extension(const char *path, int len)
{
	for (int i = len - 1; i >= 0 && path[i] != '/'; i--) {
		if (path[i] == '.') {
			return true;
		}
	}

	return false;
}

int http_server_find_static_fs_file(const struct http_resource_detail_static_fs *static_fs_detail,
				    char *url, char *fname, size_t fname_size, char *content_type,
				    size_t content_type_size, size_t *file_size,
				    uint8_t supported_compression,
				    enum http_compression *chosen_compression)
{
	int len = http_server_path_len_without_query(url);
	int ret;

	if (len == 1) {
		/* url is just the leading slash, use index.html as filename */
		snprintk(fname, fname_size, "%s/index.html", static_fs_detail->fs_path);
	} else {
		http_server_get_content_type_from_extension(url, content_type, content_type_size);
		snprintk(fname, fname_size, "%s%.*s", static_fs_detail->fs_path, len, url);
	}

	ret = http_server_find_file(fname, fname_size, file_size, supported_compression,
				    chosen_compression);
	if (ret == 0 || static_fs_detail->fallback_file == NULL || path_has_extension(url, len)) {
		return ret;
	}

	/* A path without an extension is a client-side route, serve the fallback file.
	 * A missing asset keeps its 404.
	 */
	snprintk(fname, fname_size, "%s/%s", static_fs_detail->fs_path,
		 static_fs_detail->fallback_file);
	strncpy(content_type, "text/html", content_type_size);
	http_server_get_content_type_from_extension(fname, content_type, content_type_size);

	NET_DBG("%.*s not found, serving %s", len, url, fname);

	return http_server_find_file(fname, fname_size, file_size, supported_compression,
				     chosen_compression);
}

void http_server_get_content_type_from_extension(char *url, char *content_type,
						 size_t content_type_size)
{
	size_t url_len = http_server_path_len_without_query(url);

	HTTP_SERVER_CONTENT_TYPE_FOREACH(ct) {
		char *ext;

		if (url_len <= ct->extension_len) {
			continue;
		}

		ext = &url[url_len - ct->extension_len];

		if (strncmp(ext, ct->extension, ct->extension_len) == 0) {
			strncpy(content_type, ct->content_type, content_type_size);
			return;
		}
	}
}

int http_server_sendall(struct http_client_ctx *client, const void *buf, size_t len)
{
	while (len) {
		ssize_t out_len = zsock_send(client->fd, buf, len, 0);

		if (out_len < 0) {
			return -errno;
		}

		buf = (const char *)buf + out_len;
		len -= out_len;

		http_client_timer_restart(client);
	}

	return 0;
}

/* Send the buffers in iov as one stream of bytes, passing them to the socket in
 * a single sendmsg() call rather than one send() call per buffer. Whether they
 * then leave in fewer segments or records depends on the socket, some
 * implementations of sendmsg() still write each buffer separately. Sockets
 * without sendmsg() support get one send() call per buffer.
 *
 * The iovec array is modified as data is sent, so the caller must not reuse it
 * afterwards.
 */
int http_server_sendall_iov(struct http_client_ctx *client, struct net_iovec *iov, size_t iovlen)
{
	struct net_msghdr msg = {
		.msg_iov = iov,
		.msg_iovlen = 0,
	};

	/* Drop empty buffers, which some socket implementations reject */
	for (size_t i = 0; i < iovlen; i++) {
		if (iov[i].iov_len > 0) {
			iov[msg.msg_iovlen++] = iov[i];
		}
	}

	while (msg.msg_iovlen > 0) {
		ssize_t out_len = zsock_sendmsg(client->fd, &msg, 0);

		if (out_len < 0) {
			if (errno != EOPNOTSUPP && errno != ENOTSUP) {
				return -errno;
			}

			/* The socket does not support sendmsg(), send the remaining
			 * buffers one by one instead.
			 */
			for (size_t i = 0; i < msg.msg_iovlen; i++) {
				int ret = http_server_sendall(client, msg.msg_iov[i].iov_base,
							      msg.msg_iov[i].iov_len);

				if (ret < 0) {
					return ret;
				}
			}

			return 0;
		}

		/* Skip what was sent, which may end in the middle of a buffer. */
		while (out_len > 0 && msg.msg_iovlen > 0) {
			size_t len = MIN((size_t)out_len, msg.msg_iov->iov_len);

			msg.msg_iov->iov_base = (uint8_t *)msg.msg_iov->iov_base + len;
			msg.msg_iov->iov_len -= len;
			out_len -= len;

			if (msg.msg_iov->iov_len == 0) {
				msg.msg_iov++;
				msg.msg_iovlen--;
			}
		}

		http_client_timer_restart(client);
	}

	return 0;
}

bool http_response_is_final(struct http_response_ctx *rsp, enum http_transaction_status status)
{
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return false;
	}

	if (rsp->final_chunk ||
	    (rsp->status == 0 && rsp->header_count == 0 && rsp->body_len == 0)) {
		return true;
	}

	return false;
}

bool http_response_is_provided(struct http_response_ctx *rsp)
{
	if (rsp->status != 0 || rsp->header_count > 0 || rsp->body_len > 0) {
		return true;
	}

	return false;
}

bool http_server_is_connection_specific_header(const char *name)
{
	/* Connection-specific fields that HTTP/2 and HTTP/3 forbid
	 * (RFC 9113, Section 8.2.2 and RFC 9114, Section 4.2).
	 */
	static const char *const fields[] = {
		"connection",
		"keep-alive",
		"proxy-connection",
		"transfer-encoding",
		"upgrade",
	};

	ARRAY_FOR_EACH(fields, i) {
		if (strcasecmp(name, fields[i]) == 0) {
			return true;
		}
	}

	return false;
}

void populate_request_ctx(struct http_request_ctx *req_ctx, uint8_t *data, size_t len,
			  struct http_header_capture_ctx *header_ctx)
{
	req_ctx->data = data;
	req_ctx->data_len = len;

	if (NULL == header_ctx || header_ctx->status == HTTP_HEADER_STATUS_NONE) {
		req_ctx->headers = NULL;
		req_ctx->header_count = 0;
		req_ctx->headers_status = HTTP_HEADER_STATUS_NONE;
	} else {
		req_ctx->headers = header_ctx->headers;
		req_ctx->header_count = header_ctx->count;
		req_ctx->headers_status = header_ctx->status;
	}
}

int http_server_start(void)
{
	if (server_running) {
		LOG_DBG("HTTP server already started");
		return -EALREADY;
	}

	server_running = true;
	k_sem_give(&server_start);

	LOG_DBG("Starting HTTP server");

	return 0;
}

int http_server_stop(void)
{
	int err;

	if (!server_running) {
		LOG_DBG("HTTP server already stopped");
		return -EALREADY;
	}

	server_running = false;
	err = k_msgq_put(&server_msgq, &(struct http_server_cmd){.command = HTTP_SERVER_CMD_STOP},
			 K_NO_WAIT);
	if (err != 0) {
		LOG_WRN("Failed to stop HTTP server: k_msgq_put failed: %d", err);
		server_running = true;
		return err;
	}
	zvfs_eventfd_write(server_ctx.fds[0].fd, 1);
	k_sem_reset(&server_start);

	LOG_DBG("Stopping HTTP server");

	return 0;
}

#ifdef CONFIG_HTTP_SERVER_RUNTIME_SERVICE_CONTROL
static int http_service_internal_disable(const struct http_service_desc *service, bool disable)
{
	int err;
	bool old_state;

	old_state = service->data->disabled;
	service->data->disabled = disable;
	if (server_running) {
		err = k_msgq_put(
			&server_msgq,
			&(struct http_server_cmd){.command = HTTP_SERVER_CMD_RESCAN_SERVICES},
			K_NO_WAIT);
		if (err != 0) {
			service->data->disabled = old_state;
			return err;
		}
		zvfs_eventfd_write(server_ctx.fds[0].fd, 1);
	}
	return 0;
}

int http_service_enable(const struct http_service_desc *service)
{
	return http_service_internal_disable(service, false);
}

int http_service_disable(const struct http_service_desc *service)
{
	return http_service_internal_disable(service, true);
}
#else
int http_service_enable(const struct http_service_desc *service)
{
	ARG_UNUSED(service);

	return -ENOTSUP;
}

int http_service_disable(const struct http_service_desc *service)
{
	ARG_UNUSED(service);

	return -ENOTSUP;
}
#endif

static void http_server_thread(void *p1, void *p2, void *p3)
{
	int ret;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&server_start, K_FOREVER);

		while (server_running) {
			ret = http_server_init(&server_ctx);
			if (ret < 0) {
				LOG_ERR("Failed to initialize HTTP server");
				goto again;
			}

			ret = http_server_run(&server_ctx);
			if (!server_running) {
				continue;
			}

again:
			LOG_INF("Re-starting server (%d)", ret);
			k_sleep(K_MSEC(CONFIG_HTTP_SERVER_RESTART_DELAY));
		}
	}
}

K_KERNEL_THREAD_DEFINE(http_server_tid, CONFIG_HTTP_SERVER_STACK_SIZE,
		       http_server_thread, NULL, NULL, NULL, THREAD_PRIORITY, 0, 0);
