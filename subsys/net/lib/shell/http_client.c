/*
 * Copyright (c) 2026 Muhammad Waleed Badar
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_shell);

#include <stdio.h>
#include <stdbool.h>
#include <ctype.h>

#include <zephyr/net/conn_mgr_monitor.h>
#include <zephyr/net/http/client.h>
#include <zephyr/net/url.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/dns_resolve.h>
#if defined(CONFIG_TLS_CREDENTIALS)
#include <zephyr/net/tls_credentials.h>
#endif

#include "net_shell_private.h"

#define DEFAULT_HTTPS_PORT 443
#define DEFAULT_HTTP_PORT  80

#define HTTP_PROTOCOL_LEN sizeof("HTTP/1.1")
#define HTTP_PORT_LEN     sizeof("65535")
#define HTTP_HEADERS_LEN  (2 * CONFIG_NET_SHELL_HTTP_CLIENT_MAX_HEADERS + 1)

#if defined(CONFIG_HTTP_CLIENT)
static K_SEM_DEFINE(l4_wait, 0, 1);
static K_SEM_DEFINE(dns_wait, 0, 1);

struct http_client_url_fields {
	char hostname[ZSOCK_NI_MAXHOST];
	char uri[CONFIG_NET_SHELL_HTTP_CLIENT_URL_LEN];
	char port_str[HTTP_PORT_LEN];
	uint16_t port;
	bool is_ssl;
};

struct http_client_sh_ctx {
	int sockfd;
	struct net_sockaddr_storage sa;
	struct http_client_url_fields url_fields;
	enum http_method method;
	http_response_cb_t cb;
	uint8_t recv_buf[NET_IPV4_MTU];
	const uint8_t *payload;
	uint16_t payload_size;
	uint8_t protocol[HTTP_PROTOCOL_LEN];
	const char *headers[HTTP_HEADERS_LEN];
	uint8_t num_headers;
	bool has_content_type;
	bool is_ssl_verifyhost;
	int is_ssl_verifypeer;
	int sec_tag;
	int err;
	bool verbose;
	int timeout;
	bool write_out;
	bool no_output;
	int64_t start_time;
	size_t received;
	uint16_t status;
	const struct shell *sh;
};

static int http_client_url_parser(struct http_client_sh_ctx *ctx, const char *url)
{
	int ret;
	const struct shell *sh = ctx->sh;
	struct http_client_url_fields *fields = &ctx->url_fields;
	struct net_url purl;

	ret = net_url_parse(url, &purl);
	if (ret < 0) {
		PR_ERROR("Failed to parse URL (%d)\n", ret);
		return ret;
	}

	if (purl.scheme.len == 0U) {
		PR_ERROR("Failed to parse schema\n");
		return -EINVAL;
	}

	fields->is_ssl = net_url_scheme_is(&purl, "https");

	if (purl.host.len == 0U) {
		PR_ERROR("Failed to parse hostname\n");
		return -EINVAL;
	}

	ret = net_url_field_copy(&purl, &purl.host, fields->hostname, sizeof(fields->hostname));
	if (ret < 0) {
		PR_ERROR("Hostname too long (max %zu bytes)\n", sizeof(fields->hostname) - 1);
		return ret;
	}

	ret = net_url_field_copy(&purl, &purl.port, fields->port_str, sizeof(fields->port_str));
	if (ret < 0) {
		PR_ERROR("Port too long (max %zu bytes)\n", sizeof(fields->port_str) - 1);
		return ret;
	}

	if (net_url_has_port(&purl)) {
		fields->port = purl.port_value;
	} else {
		fields->port = fields->is_ssl ? DEFAULT_HTTPS_PORT : DEFAULT_HTTP_PORT;
	}

	ret = net_url_target_copy(&purl, fields->uri, sizeof(fields->uri));
	if (ret < 0) {
		PR_ERROR("URL path too long (max %zu bytes)\n", sizeof(fields->uri) - 1);
		return ret;
	}

	return 0;
}

static void net_event_l4_handler(struct net_mgmt_event_callback *cb, uint64_t status,
				 struct net_if *iface)
{
	switch (status) {
	case NET_EVENT_L4_CONNECTED:
		k_sem_give(&l4_wait);
		break;
	case NET_EVENT_L4_DISCONNECTED:
		break;
	default:
		break;
	}
}

static void http_client_dns_cb(enum dns_resolve_status status, struct dns_addrinfo *info,
			       void *user_data)
{
	struct http_client_sh_ctx *ctx = (struct http_client_sh_ctx *)user_data;
	const struct shell *sh = ctx->sh;

	switch (status) {
	case DNS_EAI_CANCELED:
	case DNS_EAI_FAIL:
	case DNS_EAI_NODATA:
		break;

	case DNS_EAI_ALLDONE:
		k_sem_give(&dns_wait);
		break;

	default:
		break;
	}

	if (info == NULL) {
		return;
	}

	if (info->ai_family != NET_AF_INET && info->ai_family != NET_AF_INET6) {
		PR_ERROR("Invalid IP address family (%d)\n", info->ai_family);
		ctx->err = -EINVAL;
		return;
	}

	ctx->sa = info->ai_addr_storage;
	ctx->sa.ss_family = info->ai_family;
	ctx->err = 0;
}

static int http_client_dns_get_info(struct http_client_sh_ctx *ctx, enum dns_query_type type)
{
	int ret;
	uint16_t dns_id;

	ret = dns_get_addr_info(ctx->url_fields.hostname, type, &dns_id, http_client_dns_cb,
				(void *)ctx, CONFIG_NET_SOCKETS_DNS_TIMEOUT);
	if (ret < 0) {
		return ret;
	}

	ret = k_sem_take(&dns_wait, K_MSEC(CONFIG_NET_SOCKETS_DNS_TIMEOUT));
	if (ret < 0) {
		return ret;
	}

	return ctx->err;
}

static int http_client_dns_lookup(struct http_client_sh_ctx *ctx)
{
	int ret;
	const struct shell *sh = ctx->sh;
	static struct net_mgmt_event_callback l4_cb;

	if (!ctx->url_fields.hostname[0]) {
		PR_ERROR("Invalid hostname\n");
		return -EINVAL;
	}

	net_mgmt_init_event_callback(&l4_cb, net_event_l4_handler,
				     NET_EVENT_L4_CONNECTED | NET_EVENT_L4_DISCONNECTED);
	net_mgmt_add_event_callback(&l4_cb);
	conn_mgr_mon_resend_status();

	ret = k_sem_take(&l4_wait, K_MSEC(CONFIG_NET_SOCKETS_CONNECT_TIMEOUT));
	if (ret < 0) {
		PR_ERROR("Failed to resolve IP address (%d)\n", ret);
		return ret;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		ret = http_client_dns_get_info(ctx, DNS_QUERY_TYPE_A);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && ctx->sa.ss_family == NET_AF_UNSPEC) {
		ret = http_client_dns_get_info(ctx, DNS_QUERY_TYPE_AAAA);
	}

	return ret;
}

static int http_client_connect_setup(struct http_client_sh_ctx *ctx)
{
	const struct shell *sh = ctx->sh;
	bool is_ssl = ctx->url_fields.is_ssl;

	ctx->sockfd = zsock_socket(ctx->sa.ss_family, NET_SOCK_STREAM,
				   is_ssl ? NET_IPPROTO_TLS_1_2 : NET_IPPROTO_TCP);
	if (ctx->sockfd < 0) {
		PR_ERROR("Failed to create socket (%d)\n", -ECONNABORTED);
		return -ECONNABORTED;
	}

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
	int ret;

	if (ctx->is_ssl_verifyhost && is_ssl) {
		ret = zsock_setsockopt(ctx->sockfd, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME,
				       ctx->url_fields.hostname, strlen(ctx->url_fields.hostname));
		if (ret < 0) {
			PR_ERROR("Failed to set TLS_HOSTNAME %s option (%d)\n",
				 ctx->url_fields.hostname, ret);
			return ret;
		}
	}

	if (ctx->is_ssl_verifyhost == false && is_ssl) {
		PR_WARNING("Hostname verification is disabled\n");

		ret = zsock_setsockopt(ctx->sockfd, ZSOCK_SOL_TLS, ZSOCK_TLS_HOSTNAME, NULL, 0);
		if (ret < 0) {
			PR_ERROR("Failed to set TLS_HOSTNAME %s option (%d)\n",
				 ctx->url_fields.hostname, ret);
			return ret;
		}
	}

	if (ctx->is_ssl_verifypeer && is_ssl) {
		ret = zsock_setsockopt(ctx->sockfd, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST,
				       &ctx->sec_tag, sizeof(int));
		if (ret < 0) {
			PR_ERROR("Failed to set TLS_SEC_TAG_LIST option (%d)\n", ret);
			return ret;
		}
	}

	if (ctx->is_ssl_verifypeer == ZSOCK_TLS_PEER_VERIFY_NONE && is_ssl) {
		PR_WARNING("TLS verification is disabled\n");

		ret = zsock_setsockopt(ctx->sockfd, ZSOCK_SOL_TLS, ZSOCK_TLS_PEER_VERIFY,
				       &ctx->is_ssl_verifypeer, sizeof(int));
		if (ret < 0) {
			PR_ERROR("Failed to set TLS_PEER_VERIFY option (%d)\n", ret);
			return ret;
		}
	}
#endif

	return 0;
}

static int http_client_connect(struct http_client_sh_ctx *ctx)
{
	int ret;
	const struct shell *sh = ctx->sh;
	struct net_sockaddr_in *sa_in;
	struct net_sockaddr_in6 *sa_in6;

	ret = http_client_connect_setup(ctx);
	if (ret < 0) {
		PR_ERROR("Failed to setup connection (%d)\n", -ECONNABORTED);
		return -ECONNABORTED;
	}

	if (ctx->sa.ss_family == NET_AF_INET) {
		sa_in = (struct net_sockaddr_in *)(&ctx->sa);
		sa_in->sin_port = net_htons(ctx->url_fields.port);
		if (ctx->verbose) {
			PR("Connecting to %s:%d\n", net_sprint_ipv4_addr(&sa_in->sin_addr),
			   ctx->url_fields.port);
		}
	} else if (ctx->sa.ss_family == NET_AF_INET6) {
		sa_in6 = (struct net_sockaddr_in6 *)(&ctx->sa);
		sa_in6->sin6_port = net_htons(ctx->url_fields.port);
		if (ctx->verbose) {
			PR("Connecting to %s:%d\n", net_sprint_ipv6_addr(&sa_in6->sin6_addr),
			   ctx->url_fields.port);
		}
	} else {
		PR_ERROR("Invalid IP address family (%d)\n", ctx->sa.ss_family);
		return -EINVAL;
	}

	ret = zsock_connect(ctx->sockfd, net_sad(&ctx->sa), net_family2size(ctx->sa.ss_family));
	if (ret < 0) {
		PR_ERROR("Failed to connect to remote (%d)\n", -ECONNABORTED);
		zsock_close(ctx->sockfd);
		ctx->sockfd = -1;
		return -ECONNABORTED;
	}

	return 0;
}

#if defined(CONFIG_NET_SHELL_HTTP_CLIENT_HAS_CERTIFICATE)
static const uint8_t ca_certificate[] = {
#include "net_shell_http_client_ca.der.inc"
};

static int http_client_certificate(void)
{
	int ret;

	ret = tls_credential_add(CONFIG_NET_SHELL_HTTP_CLIENT_CERTIFICATE_TAG,
				 TLS_CREDENTIAL_CA_CERTIFICATE, ca_certificate,
				 sizeof(ca_certificate));
	if (ret < 0) {
		LOG_ERR("Failed to register public certificate (%d)", ret);
		return ret;
	}

	return 0;
}

SYS_INIT(http_client_certificate, APPLICATION, 0);
#endif /* CONFIG_NET_SHELL_HTTP_CLIENT_HAS_CERTIFICATE */

static int http_client_handler(struct http_response *rsp, enum http_final_call final_data,
			       void *user_data)
{
	struct http_client_sh_ctx *ctx = (struct http_client_sh_ctx *)user_data;
	const struct shell *sh = ctx->sh;

	if (rsp->http_status_code == 0) {
		if (final_data != HTTP_DATA_FINAL) {
			return 0;
		}

		PR_WARNING("No HTTP response received\n");
		return -ENODATA;
	}

	ctx->status = rsp->http_status_code;
	ctx->received = rsp->processed;

	if (ctx->no_output) {
		return 0;
	}

	/* For use of .* we need to cast it to an int, on 64 bit platforms a size_t is bigger than
	 * an int.
	 */
	if (ctx->verbose) {
		shell_print(sh, "%.*s", (int)rsp->recv_buf_len, rsp->recv_buf);
	} else {
		shell_print(sh, "%.*s", (int)rsp->body_frag_len, rsp->body_frag_start);
	}

	return 0;
}

static void http_client_write_out(struct http_client_sh_ctx *ctx)
{
	const struct shell *sh = ctx->sh;
	int64_t elapsed_us = k_ticks_to_us_ceil64(k_uptime_ticks() - ctx->start_time);
	uint64_t bps;

	if (elapsed_us == 0) {
		elapsed_us = 1;
	}

	bps = (uint64_t)ctx->received * 8U * USEC_PER_SEC / elapsed_us;

	PR("HTTP status: %u\n", ctx->status);
	PR("Total received: %zu bytes\n", ctx->received);
	PR("Elapsed time: %lld ms\n", elapsed_us / USEC_PER_MSEC);
	PR("Throughput: %llu kB/s (%llu kbps)\n", bps / 8000U, bps / 1000U);
}

static int http_client_help(const struct shell *sh, size_t argc, char *argv[])
{
	if ((strcmp(argv[argc - 1], "-h") == 0) || (strcmp(argv[argc - 1], "--help") == 0)) {
		PR("Usage: [options...]\n"
		   "       -d, --data     <data>     POST/PUT body, form-urlencoded unless -H sets a type\n"
		   "       -H, --header   <header>   Custom HTTP header, up to %d of them\n"
		   "       -p, --proto    <protocol> HTTP protocol version\n"
		   "       -E, --cert     <tag>      TLS credential tag\n"
		   "       -t, --timeout  <seconds>  Set timeout of the whole request in seconds\n"
		   "       -k, --insecure            Disable SSL certificate verification\n"
		   "       -v, --verbose             Make the operation more talkative\n"
		   "       -w, --write-out           Print status, size, time and throughput\n"
		   "       -o, --no-output           Do not print the response\n",
		   CONFIG_NET_SHELL_HTTP_CLIENT_MAX_HEADERS);
		return -ENOEXEC;
	}

	return 0;
}

static int http_client_init(struct http_client_sh_ctx *ctx, const char *url)
{
	int ret;
	const struct shell *sh = ctx->sh;

	memset(ctx, 0, sizeof(struct http_client_sh_ctx));
	ctx->sh = sh;
	ctx->cb = http_client_handler;
	ctx->is_ssl_verifyhost = true;
	ctx->is_ssl_verifypeer = true;
	ctx->verbose = false;
	ctx->timeout = CONFIG_NET_SOCKETS_CONNECT_TIMEOUT;
#if defined(CONFIG_TLS_CREDENTIALS)
	ctx->sec_tag = CONFIG_NET_SHELL_HTTP_CLIENT_CERTIFICATE_TAG;
#endif
	memcpy(ctx->protocol, "HTTP/1.1", HTTP_PROTOCOL_LEN);

	ret = http_client_url_parser(ctx, url);
	if (ret < 0) {
		PR_ERROR("Failed to parse URL (%d)\n", ret);
		return ret;
	}

	ret = http_client_dns_lookup(ctx);
	if (ret < 0) {
		PR_ERROR("Failed to resolve DNS address (%d)\n", ret);
		return ret;
	}

	return 0;
}

static bool http_client_header_is_content_type(const char *header)
{
	static const char name[] = "content-type:";

	for (size_t i = 0; i < sizeof(name) - 1; i++) {
		if (tolower((unsigned char)header[i]) != name[i]) {
			return false;
		}
	}

	return true;
}

static int http_client_args_to_params(struct http_client_sh_ctx *ctx, size_t argc, char *argv[])
{
	const struct shell *sh = ctx->sh;
	struct sys_getopt_state *state;
	int opt_index = 0;
	int opt, ret;

	static const struct sys_getopt_option long_opts[] = {
		{"data", sys_getopt_required_argument, 0, 'd'},
		{"header", sys_getopt_required_argument, 0, 'H'},
		{"proto", sys_getopt_required_argument, 0, 'p'},
		{"cert", sys_getopt_required_argument, 0, 'E'},
		{"timeout", sys_getopt_required_argument, 0, 't'},
		{"insecure", sys_getopt_no_argument, 0, 'k'},
		{"verbose", sys_getopt_no_argument, 0, 'v'},
		{"write-out", sys_getopt_no_argument, 0, 'w'},
		{"no-output", sys_getopt_no_argument, 0, 'o'},
		{0, 0, 0, 0}};

	while ((opt = sys_getopt_long(argc, argv, "d:H:p:E:t:kvwo", long_opts, &opt_index)) != -1) {
		state = sys_getopt_state_get();
		switch (opt) {
		case 'd':
			ctx->payload = state->optarg;
			ctx->payload_size = strlen(state->optarg);
			break;
		case 'H':
			if (ctx->num_headers >= CONFIG_NET_SHELL_HTTP_CLIENT_MAX_HEADERS) {
				PR_ERROR("At most %d custom headers\n",
					 CONFIG_NET_SHELL_HTTP_CLIENT_MAX_HEADERS);
				return -EINVAL;
			}
			if (http_client_header_is_content_type(state->optarg)) {
				ctx->has_content_type = true;
			}
			ctx->headers[2 * ctx->num_headers] = state->optarg;
			ctx->headers[2 * ctx->num_headers + 1] = HTTP_CRLF;
			ctx->num_headers++;
			ctx->headers[2 * ctx->num_headers] = NULL;
			break;
		case 'p':
			ret = snprintf(ctx->protocol, sizeof(ctx->protocol), "%s", state->optarg);
			if (ret >= sizeof(ctx->protocol)) {
				PR_WARNING("Invalid HTTP protocol: %s\n", state->optarg);
			}
			break;
		case 'E':
			ctx->sec_tag = (int)shell_strtol(state->optarg, 10, &ret);
			if (ret < 0) {
				PR_ERROR("Invalid certificate tag: %s\n", state->optarg);
				return -EINVAL;
			}
			break;
		case 't':
			ctx->timeout = (int)shell_strtol(state->optarg, 10, &ret);
			if (ret < 0) {
				PR_ERROR("Invalid timeout value: %s\n", state->optarg);
				return -EINVAL;
			}
			ctx->timeout *= MSEC_PER_SEC;
			break;
		case 'k':
			ctx->is_ssl_verifypeer = ZSOCK_TLS_PEER_VERIFY_NONE;
			break;
		case 'v':
			ctx->verbose = true;
			break;
		case 'w':
			ctx->write_out = true;
			break;
		case 'o':
			ctx->no_output = true;
			break;
		case '?':
		default:
			PR_ERROR("Invalid option or option usage: %s\n", argv[opt_index + 1]);
			return -ENOEXEC;
		}
	}

	return 0;
}

static int http_client_perform(struct http_client_sh_ctx *ctx, enum http_method method)
{
	int ret;
	struct http_request req;

	memset(&req, 0, sizeof(struct http_request));

	ret = http_client_connect(ctx);
	if (ret < 0) {
		return ret;
	}

	ctx->start_time = k_uptime_ticks();

	req.method = method;
	req.url = ctx->url_fields.uri;
	req.host = ctx->url_fields.hostname;
	req.port = (ctx->url_fields.port_str[0] != '\0') ? ctx->url_fields.port_str : NULL;
	req.header_fields = ctx->headers;
	req.protocol = ctx->protocol;
	req.response = ctx->cb;
	req.recv_buf = ctx->recv_buf;
	req.recv_buf_len = sizeof(ctx->recv_buf);

	if (method == HTTP_POST || method == HTTP_PUT) {
		req.payload = ctx->payload;
		req.payload_len = ctx->payload_size;
		if (ctx->payload != NULL && !ctx->has_content_type) {
			req.content_type_value = "application/x-www-form-urlencoded";
		}
	}

	ret = http_client_req(ctx->sockfd, &req, ctx->timeout, ctx);
	zsock_close(ctx->sockfd);

	if (ctx->write_out) {
		http_client_write_out(ctx);
	}

	return ret;
}
#endif /* CONFIG_HTTP_CLIENT */

static int cmd_http_get(const struct shell *sh, size_t argc, char **argv)
{
#if defined(CONFIG_HTTP_CLIENT)
	int ret;
	struct http_client_sh_ctx ctx;

	ctx.sh = sh;
	ret = http_client_help(sh, argc, argv);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_init(&ctx, argv[argc - 1]);
	if (ret < 0) {
		PR_ERROR("Failed to initialize HTTP client (%d)\n", ret);
		return ret;
	}

	ret = http_client_args_to_params(&ctx, argc, argv);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_perform(&ctx, HTTP_GET);
	if (ret < 0) {
		PR_ERROR("HTTP GET request failed (%d, %s)\n", ret, strerror(-ret));
		return ret;
	}
#else
	PR_INFO("Set %s to enable %s support.\n", "CONFIG_HTTP_CLIENT", "HTTP client");
#endif

	return 0;
}

static int cmd_http_post(const struct shell *sh, size_t argc, char **argv)
{
#if defined(CONFIG_HTTP_CLIENT)
	int ret;
	struct http_client_sh_ctx ctx;

	ctx.sh = sh;
	ret = http_client_help(sh, argc, argv);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_init(&ctx, argv[argc - 1]);
	if (ret < 0) {
		PR_ERROR("Failed to initialize HTTP client (%d)\n", ret);
		return ret;
	}

	ret = http_client_args_to_params(&ctx, argc, argv);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_perform(&ctx, HTTP_POST);
	if (ret < 0) {
		PR_ERROR("HTTP POST request failed (%d, %s)\n", ret, strerror(-ret));
		return ret;
	}
#else
	PR_INFO("Set %s to enable %s support.\n", "CONFIG_HTTP_CLIENT", "HTTP client");
#endif

	return 0;
}

static int cmd_http_put(const struct shell *sh, size_t argc, char **argv)
{
#if defined(CONFIG_HTTP_CLIENT)
	int ret;
	struct http_client_sh_ctx ctx;

	ctx.sh = sh;
	ret = http_client_help(sh, argc, argv);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_init(&ctx, argv[argc - 1]);
	if (ret < 0) {
		PR_ERROR("Failed to initialize HTTP client (%d)\n", ret);
		return ret;
	}

	ret = http_client_args_to_params(&ctx, argc, argv);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_perform(&ctx, HTTP_PUT);
	if (ret < 0) {
		PR_ERROR("HTTP PUT request failed (%d, %s)\n", ret, strerror(-ret));
		return ret;
	}
#else
	PR_INFO("Set %s to enable %s support.\n", "CONFIG_HTTP_CLIENT", "HTTP client");
#endif

	return 0;
}

static int cmd_http_delete(const struct shell *sh, size_t argc, char **argv)
{
#if defined(CONFIG_HTTP_CLIENT)
	int ret;
	struct http_client_sh_ctx ctx;

	ctx.sh = sh;
	ret = http_client_help(sh, argc, argv);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_init(&ctx, argv[argc - 1]);
	if (ret < 0) {
		PR_ERROR("Failed to initialize HTTP client (%d)\n", ret);
		return ret;
	}

	ret = http_client_args_to_params(&ctx, argc, argv);
	if (ret < 0) {
		return ret;
	}

	ret = http_client_perform(&ctx, HTTP_DELETE);
	if (ret < 0) {
		PR_ERROR("HTTP DELETE request failed (%d, %s)\n", ret, strerror(-ret));
		return ret;
	}
#else
	PR_INFO("Set %s to enable %s support.\n", "CONFIG_HTTP_CLIENT", "HTTP client");
#endif

	return 0;
}

/* clang-format off */
SHELL_SUBCMD_ADD((net, http), get, NULL,
		 SHELL_HELP("Perform HTTP GET request",
			    "[options...] <url>\n"
			    "try '-h' for more information"),
		 cmd_http_get, 2, 10 + 2 * CONFIG_NET_SHELL_HTTP_CLIENT_MAX_HEADERS);
SHELL_SUBCMD_ADD((net, http), post, NULL,
		 SHELL_HELP("Perform HTTP POST request",
			    "[options...] <url>\n"
			    "try '-h' for more information"),
		 cmd_http_post, 2, 12 + 2 * CONFIG_NET_SHELL_HTTP_CLIENT_MAX_HEADERS);
SHELL_SUBCMD_ADD((net, http), put, NULL,
		 SHELL_HELP("Perform HTTP PUT request",
			    "[options...] <url>\n"
			    "try '-h' for more information"),
		 cmd_http_put, 2, 12 + 2 * CONFIG_NET_SHELL_HTTP_CLIENT_MAX_HEADERS);
SHELL_SUBCMD_ADD((net, http), delete, NULL,
		 SHELL_HELP("Perform HTTP DELETE request",
			    "[options...] <url>\n"
			    "try '-h' for more information"),
		 cmd_http_delete, 2, 10 + 2 * CONFIG_NET_SHELL_HTTP_CLIENT_MAX_HEADERS);
/* clang-format on */
