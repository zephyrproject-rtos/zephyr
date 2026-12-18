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
#include <zephyr/zvfs/eventfd.h>
#include <zephyr/posix/fnmatch.h>
#include <zephyr/sys/util_macro.h>

LOG_MODULE_REGISTER(net_http_server, CONFIG_NET_HTTP_SERVER_LOG_LEVEL);

#include "../../ip/net_private.h"
#include "headers/server_internal.h"

BUILD_ASSERT(CONFIG_HTTP_SERVER_VERSION > 0,
	     "HTTP server requires at least HTTP/1.x or HTTP/2 support");

#if defined(CONFIG_NET_TC_THREAD_COOPERATIVE)
/* Lowest priority cooperative thread */
#define THREAD_PRIORITY K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 1)
#else
#define THREAD_PRIORITY K_PRIO_PREEMPT(CONFIG_NUM_PREEMPT_PRIORITIES - 1)
#endif

#define INVALID_SOCK -1
#define INACTIVITY_TIMEOUT K_SECONDS(CONFIG_HTTP_SERVER_CLIENT_INACTIVITY_TIMEOUT)

#define HTTP_SERVER_MAX_SERVICES CONFIG_HTTP_SERVER_NUM_SERVICES
#define HTTP_SERVER_MAX_CLIENTS  CONFIG_HTTP_SERVER_MAX_CLIENTS
#define HTTP_SERVER_SOCK_COUNT (1 + HTTP_SERVER_MAX_SERVICES + HTTP_SERVER_MAX_CLIENTS)

struct http_server_ctx {
	int listen_fds; /* max value of 1 + MAX_SERVICES */

	/* First pollfd is eventfd that can be used to stop the server,
	 * then we have the server listen sockets,
	 * and then the accepted sockets.
	 */
	struct zsock_pollfd fds[HTTP_SERVER_SOCK_COUNT];
	struct http_client_ctx clients[HTTP_SERVER_MAX_CLIENTS];
};

static struct http_server_ctx server_ctx;
static K_SEM_DEFINE(server_start, 0, 1);
static bool server_running;

#if defined(CONFIG_HTTP_SERVER_TLS_USE_ALPN)
static const char *const alpn_list[] = {"h2", "http/1.1"};
#endif

static void close_client_connection(struct http_client_ctx *client);

HTTP_SERVER_CONTENT_TYPE(html, "text/html")
HTTP_SERVER_CONTENT_TYPE(css, "text/css")
HTTP_SERVER_CONTENT_TYPE(js, "text/javascript")
HTTP_SERVER_CONTENT_TYPE(jpg, "image/jpeg")
HTTP_SERVER_CONTENT_TYPE(png, "image/png")
HTTP_SERVER_CONTENT_TYPE(svg, "image/svg+xml")

int http_server_init(struct http_server_ctx *ctx)
{
	int proto;
	int failed = 0, count = 0;
	int svc_count;
	net_socklen_t len;
	int fd, af, i;
	struct net_sockaddr_storage addr_storage;
	const union {
		struct net_sockaddr *addr;
		struct net_sockaddr_in *addr4;
		struct net_sockaddr_in6 *addr6;
	} addr = {
		.addr = (struct net_sockaddr *)&addr_storage
	};

	HTTP_SERVICE_COUNT(&svc_count);

	/* Initialize fds */
	memset(ctx->fds, 0, sizeof(ctx->fds));
	memset(ctx->clients, 0, sizeof(ctx->clients));

	for (i = 0; i < ARRAY_SIZE(ctx->fds); i++) {
		ctx->fds[i].fd = INVALID_SOCK;
	}

	/* Create an eventfd that can be used to trigger events during polling */
	fd = zvfs_eventfd(0, 0);
	if (fd < 0) {
		fd = -errno;
		LOG_ERR("eventfd failed (%d)", fd);
		return fd;
	}

	ctx->fds[count].fd = fd;
	ctx->fds[count].events = ZSOCK_POLLIN;
	count++;

	HTTP_SERVICE_FOREACH(svc) {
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
			failed++;
			break;
		}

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
			LOG_ERR("socket: %d", errno);
			failed++;
			continue;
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
				LOG_ERR("setsockopt: %d", errno);
				zsock_close(fd);
				continue;
			}

			/* Run the TLS handshake in the server loop rather than in
			 * accept(), so that a client slow to complete it does not
			 * hold up the other clients. Sockets that do not support it
			 * keep the handshake in accept().
			 */
			if (zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_HANDSHAKE_ON_ACCEPT,
					     &(int){0}, sizeof(int)) < 0) {
				LOG_DBG("setsockopt(%s): %d", "TLS_HANDSHAKE_ON_ACCEPT", errno);
			}

			if (zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME, "localhost",
					     sizeof("localhost")) < 0) {
				LOG_ERR("setsockopt: %d", errno);
				zsock_close(fd);
				continue;
			}

#if defined(CONFIG_HTTP_SERVER_TLS_USE_ALPN)
			if (zsock_setsockopt(fd, ZSOCK_SOL_TLS, ZSOCK_TLS_ALPN_LIST, alpn_list,
					     sizeof(alpn_list)) < 0) {
				LOG_ERR("setsockopt: %d", errno);
				zsock_close(fd);
				continue;
			}
#endif /* defined(CONFIG_HTTP_SERVER_TLS_USE_ALPN) */
		}
#endif /* defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS) */

		if (zsock_setsockopt(fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_REUSEADDR, &(int){1},
				     sizeof(int)) < 0) {
			LOG_ERR("setsockopt: %d", errno);
			zsock_close(fd);
			continue;
		}

		if (zsock_bind(fd, addr.addr, len) < 0) {
			LOG_ERR("bind: %d", errno);
			failed++;
			zsock_close(fd);
			continue;
		}

		if (*svc->port == 0) {
			/* ephemeral port - read back the port number */
			len = sizeof(addr_storage);
			if (zsock_getsockname(fd, addr.addr, &len) < 0) {
				LOG_ERR("getsockname: %d", errno);
				zsock_close(fd);
				continue;
			}

			*svc->port = net_ntohs(addr.addr4->sin_port);
		}

		svc->data->num_clients = 0;
		if (zsock_listen(fd, svc->backlog) < 0) {
			LOG_ERR("listen: %d", errno);
			failed++;
			zsock_close(fd);
			continue;
		}

		LOG_DBG("Initialized HTTP Service %s:%u",
			svc->host ? svc->host : "<any>", *svc->port);

		*svc->fd = fd;
		ctx->fds[count].fd = fd;
		ctx->fds[count].events = ZSOCK_POLLIN;
		count++;
	}

	if (failed >= svc_count) {
		LOG_ERR("All services failed (%d)", failed);
		/* Close eventfd socket */
		zsock_close(ctx->fds[0].fd);
		return -ESRCH;
	}

	ctx->listen_fds = count;

	return 0;
}

static int accept_new_client(int server_fd)
{
	int new_socket;
	net_socklen_t addrlen;
	struct net_sockaddr_storage sa;
	struct zsock_timeval send_timeout = {
		.tv_sec = CONFIG_HTTP_SERVER_CLIENT_INACTIVITY_TIMEOUT,
	};

	memset(&sa, 0, sizeof(sa));
	addrlen = sizeof(sa);

	new_socket = zsock_accept(server_fd, (struct net_sockaddr *)&sa, &addrlen);
	if (new_socket < 0) {
		new_socket = -errno;
		LOG_DBG("[%d] accept failed (%d)", server_fd, new_socket);
		return new_socket;
	}

	/* A client that stops reading must not keep the server thread in a
	 * send forever. The inactivity timer cannot stop such a send: it only
	 * shuts down the receive side of the socket.
	 */
	if (zsock_setsockopt(new_socket, ZSOCK_SOL_SOCKET, ZSOCK_SO_SNDTIMEO, &send_timeout,
			     sizeof(send_timeout)) < 0) {
		LOG_DBG("[%d] failed to set SO_SNDTIMEO (%d)", new_socket, errno);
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
		} else {
			struct http_client_ctx *client =
				&server_ctx.clients[i - ctx->listen_fds];

			close_client_connection(client);
		}

		ctx->fds[i].fd = -1;
	}

	HTTP_SERVICE_FOREACH(svc) {
		*svc->fd = -1;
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
	struct k_work_sync sync;

	__ASSERT_NO_MSG(IS_ARRAY_ELEMENT(server_ctx.clients, client));

	k_work_cancel_delayable_sync(&client->inactivity_timer, &sync);
	client_release_resources(client);

	client->service->data->num_clients--;

	for (i = 0; i < server_ctx.listen_fds; i++) {
		if (server_ctx.fds[i].fd == *client->service->fd) {
			server_ctx.fds[i].events = ZSOCK_POLLIN;
			break;
		}
	}
	for (i = server_ctx.listen_fds; i < ARRAY_SIZE(server_ctx.fds); i++) {
		if (server_ctx.fds[i].fd == client->fd) {
			server_ctx.fds[i].fd = INVALID_SOCK;
			break;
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

static void client_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct http_client_ctx *client =
		CONTAINER_OF(dwork, struct http_client_ctx, inactivity_timer);

	LOG_DBG("Client %p timeout", client);

	/* Shutdown the socket. This will be detected by poll() and a proper
	 * cleanup will proceed.
	 */
	(void)zsock_shutdown(client->fd, ZSOCK_SHUT_RD);
}

void http_client_timer_restart(struct http_client_ctx *client)
{
	__ASSERT_NO_MSG(IS_ARRAY_ELEMENT(server_ctx.clients, client));

	k_work_reschedule(&client->inactivity_timer, INACTIVITY_TIMEOUT);
}

static const struct http_service_desc *lookup_service(int server_fd)
{
	HTTP_SERVICE_FOREACH(svc) {
		if (*svc->fd == server_fd) {
			return svc;
		}
	}

	return NULL;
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
	client->window_size = HTTP_SERVER_INITIAL_WINDOW_SIZE;
	client->send_timed_out = false;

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
	} while (ret >= 0 && client->data_len > 0);

	if (ret < 0 && ret != -EAGAIN) {
		return ret;
	}

	if (client->data_len > 0) {
		/* Move any remaining data in the buffer. */
		memmove(client->buffer, client->cursor, client->data_len);
	}

	return 0;
}

static int http_server_run(struct http_server_ctx *ctx)
{
	struct http_client_ctx *client;
	const struct http_service_desc *service;
	zvfs_eventfd_t value;
	bool found_slot;
	int new_socket;
	int ret, i, j;
	int sock_error;
	net_socklen_t optlen = sizeof(int);

	value = 0;

	while (1) {
		ret = zsock_poll(ctx->fds, HTTP_SERVER_SOCK_COUNT, -1);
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

		if (ret == 1 && ctx->fds[0].revents) {
			zvfs_eventfd_read(ctx->fds[0].fd, &value);
			LOG_DBG("Received stop event. exiting ..");
			ret = 0;
			goto closing;
		}

		for (i = 1; i < ARRAY_SIZE(ctx->fds); i++) {
			if (ctx->fds[i].fd < 0) {
				continue;
			}

			if (ctx->fds[i].revents & ZSOCK_POLLHUP) {
				if (i >= ctx->listen_fds) {
					LOG_DBG("Client #%d has disconnected",
						i - ctx->listen_fds);

					client = &ctx->clients[i - ctx->listen_fds];
					close_client_connection(client);
				}

				continue;
			}

			if (ctx->fds[i].revents & ZSOCK_POLLERR) {
				(void)zsock_getsockopt(ctx->fds[i].fd, ZSOCK_SOL_SOCKET,
						       ZSOCK_SO_ERROR, &sock_error, &optlen);
				LOG_DBG("Error on fd %d %d", ctx->fds[i].fd, sock_error);

				if (i >= ctx->listen_fds) {
					client = &ctx->clients[i - ctx->listen_fds];
					close_client_connection(client);
					continue;
				}

				ret = -sock_error;

				if (ret == -ENETDOWN) {
					LOG_INF("Network is down");
				} else {
					LOG_ERR("Listening socket error, aborting. (%d)", ret);
				}

				goto closing;

			}

			if (!(ctx->fds[i].revents & ZSOCK_POLLIN)) {
				continue;
			}

			/* First check if we have something to accept */
			if (i < ctx->listen_fds) {
				service = lookup_service(ctx->fds[i].fd);
				__ASSERT(NULL != service, "fd not associated with a service");

				if (service->data->num_clients >= service->concurrent) {
					ctx->fds[i].events = 0;
					continue;
				}

				new_socket = accept_new_client(ctx->fds[i].fd);
				if (new_socket < 0) {
					ret = -errno;
					LOG_DBG("accept: %d", ret);
					continue;
				}

				found_slot = false;

				for (j = ctx->listen_fds; j < ARRAY_SIZE(ctx->fds); j++) {
					if (ctx->fds[j].fd != INVALID_SOCK) {
						continue;
					}

					ctx->fds[j].fd = new_socket;
					ctx->fds[j].events = ZSOCK_POLLIN;
					ctx->fds[j].revents = 0;

					service->data->num_clients++;

					LOG_DBG("Init client #%d", j - ctx->listen_fds);

					init_client_ctx(&ctx->clients[j - ctx->listen_fds], service,
							new_socket);
					found_slot = true;
					break;
				}

				if (!found_slot) {
					LOG_DBG("No free slot found.");
					zsock_close(new_socket);
				}

				continue;
			}

			/* Client sock */
			client = &ctx->clients[i - ctx->listen_fds];

			ret = zsock_recv(client->fd, client->buffer + client->data_len,
					 sizeof(client->buffer) - client->data_len, 0);
			if (ret <= 0) {
				if (ret == 0) {
					LOG_DBG("Connection closed by peer for client #%d",
						i - ctx->listen_fds);
				} else {
					ret = -errno;
					LOG_DBG("ERROR reading from socket (%d)", ret);
				}

				close_client_connection(client);
				continue;
			}

			client->data_len += ret;

			http_client_timer_restart(client);

			ret = handle_http_request(client);
			if (ret < 0 && ret != -EAGAIN) {
				if (ret == -ENOTCONN) {
					LOG_DBG("Client closed connection while handling request");
				} else if (client->send_timed_out) {
					LOG_DBG("Client did not take the response in time (%d)",
						ret);
				} else {
					LOG_ERR("HTTP request handling error (%d)", ret);
				}
				close_client_connection(client);
			} else if (client->data_len == sizeof(client->buffer)) {
				/* If the RX buffer is still full after parsing,
				 * it means we won't be able to handle this request
				 * with the current buffer size.
				 */
				LOG_ERR("RX buffer too small to handle request");
				close_client_connection(client);
			}
		}
	}

	return 0;

closing:
	/* Close all client connections and the server socket */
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
			ret = fs_stat(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_BR;
				goto return_filename;
			}
		}
		if (IS_BIT_SET(supported_compression, HTTP_GZIP)) {
			snprintk(fname + len, fname_size - len, ".gz");
			ret = fs_stat(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_GZIP;
				goto return_filename;
			}
		}
		if (IS_BIT_SET(supported_compression, HTTP_ZSTD)) {
			snprintk(fname + len, fname_size - len, ".zst");
			ret = fs_stat(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_ZSTD;
				goto return_filename;
			}
		}
		if (IS_BIT_SET(supported_compression, HTTP_COMPRESS)) {
			snprintk(fname + len, fname_size - len, ".lzw");
			ret = fs_stat(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_COMPRESS;
				goto return_filename;
			}
		}
		if (IS_BIT_SET(supported_compression, HTTP_DEFLATE)) {
			snprintk(fname + len, fname_size - len, ".zz");
			ret = fs_stat(fname, &dirent);
			if (ret == 0) {
				*chosen_compression = HTTP_DEFLATE;
				goto return_filename;
			}
		}
		/* No compressed file found, try the original filename */
		fname[len] = '\0';
	}
	ret = fs_stat(fname, &dirent);
	if (ret != 0) {
		return -ENOENT;
	}

return_filename:
	*file_size = dirent.size;
	return ret;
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

/* Map a send that timed out to -ETIMEDOUT and mark the client, so that the
 * client is closed with no 500 response. Make that close abortive (SO_LINGER
 * with a zero time), so that the connections of peers that keep a zero window
 * do not pile up. A send times out with EAGAIN after SO_SNDTIMEO, or, on a TCP
 * socket without TLS, with ENOBUFS after CONFIG_NET_SOCKET_MAX_SEND_WAIT. On a
 * TLS socket ENOBUFS means that no network buffer was free.
 */
static int handle_send_error(struct http_client_ctx *client, int err)
{
	static const struct net_linger abort_on_close = {
		.l_onoff = 1,
		.l_linger = 0,
	};
	bool timeout = (err == EAGAIN);

	if ((err == ENOBUFS) && (client->service != NULL)) {
		bool is_tls = COND_CODE_1(CONFIG_NET_SOCKETS_SOCKOPT_TLS,
					  (client->service->sec_tag_list != NULL), (false));

		timeout = !is_tls;
	}

	if (!timeout) {
		return -err;
	}

	client->send_timed_out = true;

	(void)zsock_setsockopt(client->fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_LINGER, &abort_on_close,
			       sizeof(abort_on_close));

	return -ETIMEDOUT;
}

int http_server_sendall(struct http_client_ctx *client, const void *buf, size_t len)
{
	while (len) {
		ssize_t out_len = zsock_send(client->fd, buf, len, 0);

		if (out_len < 0) {
			return handle_send_error(client, errno);
		}

		buf = (const char *)buf + out_len;
		len -= out_len;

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
	if (!server_running) {
		LOG_DBG("HTTP server already stopped");
		return -EALREADY;
	}

	server_running = false;
	k_sem_reset(&server_start);
	zvfs_eventfd_write(server_ctx.fds[0].fd, 1);

	LOG_DBG("Stopping HTTP server");

	return 0;
}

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
				LOG_ERR("Failed to initialize HTTP2 server");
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

K_THREAD_DEFINE(http_server_tid, CONFIG_HTTP_SERVER_STACK_SIZE,
		http_server_thread, NULL, NULL, NULL, THREAD_PRIORITY, 0, 0);
