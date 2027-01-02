/*
 * Copyright (c) 2018 Intel Corporation
 * Copyright (c) 2018 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>
#include <stdbool.h>
#include <stdlib.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_sock_tls, CONFIG_NET_SOCKETS_LOG_LEVEL);

#include <zephyr/init.h>
#include <zephyr/sys/util.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/socket.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/crc.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/sys/fdtable.h>

/* TODO: Remove all direct access to private fields.
 * According with Mbed TLS migration guide:
 *
 * Direct access to fields of structures
 * (`struct` types) declared in public headers is no longer
 * supported. In Mbed TLS 3, the layout of structures is not
 * considered part of the stable API, and minor versions (3.1, 3.2,
 * etc.) may add, remove, rename, reorder or change the type of
 * structure fields.
 */
#if !defined(MBEDTLS_ALLOW_PRIVATE_ACCESS)
#define MBEDTLS_ALLOW_PRIVATE_ACCESS
#endif

#if defined(CONFIG_MBEDTLS)
#include <mbedtls/net_sockets.h>
#include <mbedtls/x509.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ssl_cookie.h>
#include <mbedtls/error.h>
#include <mbedtls/platform.h>
#include <mbedtls/ssl_cache.h>
#include <mbedtls/pk.h>
#include <psa/crypto.h>
#endif /* CONFIG_MBEDTLS */

#include "sockets_internal.h"
#include "tls_internal.h"
#include "../../ip/net_private.h"

#if defined(CONFIG_NET_SOCKETS_TLS_SESSION_CACHE_PERSISTENT)
#include <zephyr/settings/settings.h>
#endif

#if defined(CONFIG_MBEDTLS_DEBUG)
#include <zephyr_mbedtls_priv.h>
#endif

#define LOG_ADDR_PORT_HELPER(addr)                                \
	(addr)->sa_family == NET_AF_INET ?                        \
		net_sprint_ipv4_addr(&net_sin(addr)->sin_addr) :  \
		net_sprint_ipv6_addr(&net_sin6(addr)->sin6_addr), \
	(addr)->sa_family == NET_AF_INET ?                        \
		net_ntohs(net_sin(addr)->sin_port) :              \
		net_ntohs(net_sin6(addr)->sin6_port)

#if defined(CONFIG_NET_SOCKETS_TLS_MAX_APP_PROTOCOLS)
#define ALPN_MAX_PROTOCOLS (CONFIG_NET_SOCKETS_TLS_MAX_APP_PROTOCOLS + 1)
#else
#define ALPN_MAX_PROTOCOLS 0
#endif /* CONFIG_NET_SOCKETS_TLS_MAX_APP_PROTOCOLS */

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
#define DTLS_SENDMSG_BUF_SIZE (CONFIG_NET_SOCKETS_DTLS_SENDMSG_BUF_SIZE)

#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)
#define DTLS_CID_CHECK_BUF_SIZE (MBEDTLS_SSL_IN_CONTENT_LEN)
#else
#define DTLS_CID_CHECK_BUF_SIZE 0
#endif /* CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID */

#else
#define DTLS_SENDMSG_BUF_SIZE 0
#define DTLS_CID_CHECK_BUF_SIZE 0
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

static const struct socket_op_vtable tls_sock_fd_op_vtable;

#ifndef MBEDTLS_ERR_SSL_PEER_VERIFY_FAILED
#define MBEDTLS_ERR_SSL_PEER_VERIFY_FAILED MBEDTLS_ERR_SSL_UNEXPECTED_MESSAGE
#endif

#if defined(MBEDTLS_SSL_SRV_C)
#define TLS_ROLE_SERVER_SUPPORTED true
#else
#define TLS_ROLE_SERVER_SUPPORTED false
#endif

#if defined(MBEDTLS_SSL_CLI_C)
#define TLS_ROLE_CLIENT_SUPPORTED true
#else
#define TLS_ROLE_CLIENT_SUPPORTED false
#endif

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS) && (CONFIG_ZVFS_POLL_EXTRA_EVENTS > 0) && \
	defined(MBEDTLS_SSL_SRV_C)
#define DTLS_POLL_TIMER 1
#endif

/** A list of secure tags that TLS context should use. */
struct sec_tag_list {
	/** An array of secure tags referencing TLS credentials. */
	sec_tag_t sec_tags[CONFIG_NET_SOCKETS_TLS_MAX_CREDENTIALS];

	/** Number of configured secure tags. */
	int sec_tag_count;
};

/** Timer context for DTLS. */
struct dtls_timing_context {
	/** Current time, stored during timer set. */
	uint32_t snapshot;

	/** Intermediate delay value. For details, refer to Mbed TLS API
	 *  documentation (mbedtls_ssl_set_timer_t).
	 */
	uint32_t int_ms;

	/** Final delay value. For details, refer to Mbed TLS API documentation
	 *  (mbedtls_ssl_set_timer_t).
	 */
	uint32_t fin_ms;
};

/** TLS peer address/session ID mapping. */
struct tls_session_cache {
	/** Creation time. */
	int64_t timestamp;

	/** Peer address. */
	struct net_sockaddr_storage peer_addr;

	/** Peer hostname (SNI). */
	char *hostname;

	/** Session buffer. */
	uint8_t *session;

	/** Session length. */
	size_t session_len;
};

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
struct tls_dtls_cid {
	bool enabled;
	unsigned char cid[MAX(MBEDTLS_SSL_CID_OUT_LEN_MAX,
			      MBEDTLS_SSL_CID_IN_LEN_MAX)];
	size_t cid_len;
};
#endif

struct tls_session_context {
	sys_snode_t node;

	/* Handshake completion time. */
	int64_t handshake_timestamp;

	/* Information whether TLS handshake is currently in progress. */
	bool handshake_in_progress : 1;

	/* Session ended at the TLS/DTLS level. */
	bool session_closed : 1;

	/* Information whether TLS handshake is complete or not. */
	struct k_sem tls_established;

#if defined(CONFIG_MBEDTLS)
	/* Mbed TLS context. */
	mbedtls_ssl_context ssl;
#endif /* CONFIG_MBEDTLS */

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	/* Context information for DTLS timing. */
	struct dtls_timing_context dtls_timing;

	/* DTLS peer address. */
	struct net_sockaddr_storage dtls_peer_addr;

	/* DTLS peer address length. */
	net_socklen_t dtls_peer_addrlen;

	/* The local address this session's data came in on (server side only). */
	struct net_sockaddr_storage dtls_local_addr;

	/* DTLS session expiry time (server only). */
	k_timepoint_t session_expiry;
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */
};

/** TLS context information. */
__net_socket struct tls_context {
	/** Underlying TCP/UDP socket. */
	int sock;

	/** Information whether TLS context is used. */
	bool is_used : 1;

	/** Information whether TLS context was initialized. */
	bool is_initialized : 1;

	/** Information whether underlying socket is listening. */
	bool is_listening : 1;

	/** Information whether accept() left the TLS handshake to the
	 *  consecutive socket calls and it has not completed yet.
	 */
	bool handshake_deferred : 1;

	/** Information whether accept() deferred the TLS handshake of this
	 *  socket. Unlike handshake_deferred it stays set once the handshake
	 *  completes, so that poll() reads its events back the way it prepared
	 *  them even if another thread completed the handshake in between.
	 */
	bool accept_deferred : 1;

	bool is_rx_shutdown : 1;

	/* TLS sessions associated with this socket. In most cases there will
	 * be one session allocated per TLS context. DTLS server is an exception,
	 * which can have multiple TLS sessions allocated at the same time.
	 */
	sys_slist_t sessions;

	/* Currently active TLS session. For a TLS context in use, this should
	 * always point to a valid session instance.
	 */
	struct tls_session_context *active_session;

	/** Socket type. */
	enum net_sock_type type;

	/** Secure protocol version running on TLS context. */
	enum net_ip_protocol_secure tls_version;

	/** Socket flags passed to a socket call. */
	int flags;

	/* Indicates whether socket is in error state at TLS/DTLS level. */
	int error;

	/* errno of the last failed send or receive on the underlying socket. */
	int sock_errno;

	/* TLS socket mutex lock. */
	struct k_mutex *lock;

	/* Time by which a handshake deferred by accept() has to complete. */
	k_timepoint_t handshake_deadline;

	/* mbedTLS code (WANT_READ, WANT_WRITE, ...) the handshake last stopped
	 * on without waiting, so that a deferred handshake waits for the right
	 * socket event.
	 */
	int handshake_want;

	/* Plaintext length of the record that mbed TLS holds after a TLS
	 * send stopped on WANT_WRITE, 0 when no record is held. mbed TLS
	 * flushes that record on the next mbedtls_ssl_write() call, so the
	 * next send must start with the same data. A handshake step can also
	 * flush it before that call: tx_pending then shows it.
	 */
	uint16_t tx_held_len;

	/* The last tls_tx() call did not send all of its data, so mbed TLS
	 * holds output of a stream socket that is not sent yet.
	 * mbedtls_ssl_flush_output() is the only caller of tls_tx(), and it
	 * calls it again after a short count. After the handshake, where each
	 * record is flushed when it is written, this is then true exactly
	 * while mbed TLS holds output.
	 */
	bool tx_pending;

	/* CRC-32 of the plaintext of the held record, to find a next send
	 * that does not start with the same data.
	 */
	uint32_t tx_held_crc;

	/** TLS specific option values. */
	struct {
		/** Select which credentials to use with TLS. */
		struct sec_tag_list sec_tag_list;

		/** 0-terminated list of allowed ciphersuites (Mbed TLS format).
		 */
		int ciphersuites[CONFIG_NET_SOCKETS_TLS_MAX_CIPHERSUITES + 1];

		/** Information if hostname was explicitly set on a socket. */
		bool is_hostname_set;

		/** Peer verification level. */
		int8_t verify_level;

		/** Indicating on whether DER certificates should not be copied
		 * to the heap.
		 */
		int8_t cert_nocopy;

		/** DTLS role, client by default. */
		int8_t role;

		/** Per-socket MFL override for ZSOCK_TLS_MAX_FRAGMENT_LENGTH.
		 *  -1: use global Kconfig-derived value (default), also
		 *      settable via ZSOCK_TLS_MFL_DEFAULT to reset an
		 *      already overridden socket back to the global value.
		 *   0: disable MFL extension (ZSOCK_TLS_MFL_DISABLED).
		 *  1-4: ZSOCK_TLS_MFL_512 through ZSOCK_TLS_MFL_4096.
		 */
		int8_t mfl_code;

		/** NULL-terminated list of allowed application layer
		 * protocols.
		 */
		const char *alpn_list[ALPN_MAX_PROTOCOLS];

		/** Session cache enabled on a socket. */
		bool cache_enabled;

		/** Execute the TLS handshake inside accept(). */
		bool handshake_on_accept;

		/** Socket TX timeout */
		k_timeout_t timeout_tx;

		/** Socket RX timeout */
		k_timeout_t timeout_rx;

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
		/* DTLS handshake timeout */
		uint32_t dtls_handshake_timeout_min;
		uint32_t dtls_handshake_timeout_max;

		struct tls_dtls_cid dtls_cid;

		bool dtls_handshake_on_connect;
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

#if defined(CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK)
		struct zsock_tls_cert_verify_cb cert_verify;
#endif /* CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK */

#if defined(CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK)
		struct zsock_tls_trusted_ca_cb trusted_ca;
#endif /* CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK */
	} options;

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS) && defined(MBEDTLS_SSL_SRV_C)
	/** Mbed TLS cookie context for DTLS */
	mbedtls_ssl_cookie_ctx cookie;
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS && MBEDTLS_SSL_SRV_C */

#if defined(CONFIG_MBEDTLS)
	/** Mbed TLS configuration. */
	mbedtls_ssl_config config;

#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	/** Mbed TLS structure for CA chain. */
	mbedtls_x509_crt ca_chain;

	/** Mbed TLS structure for own certificate. */
	mbedtls_x509_crt own_cert;

	/** Mbed TLS structure for own private key. */
	mbedtls_pk_context priv_key;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */
#endif /* CONFIG_MBEDTLS */
};

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
#define DTLS_HELPER_BUF_SIZE MAX(DTLS_SENDMSG_BUF_SIZE, DTLS_CID_CHECK_BUF_SIZE)
static uint8_t dtls_helper_buf[DTLS_HELPER_BUF_SIZE];
static K_MUTEX_DEFINE(dtls_helper_buf_lock);
#endif

/* A global pool of TLS contexts. */
static struct tls_context tls_contexts[CONFIG_NET_SOCKETS_TLS_MAX_CONTEXTS];
/* Incremented on every tls_release(), so a thread that waited without the
 * lock can tell its context was closed even if the slot was reused. Kept
 * outside struct tls_context because tls_alloc() clears the struct.
 */
static uint32_t tls_context_generation[CONFIG_NET_SOCKETS_TLS_MAX_CONTEXTS];
K_MEM_SLAB_DEFINE_STATIC_TYPE(tls_session_contexts, struct tls_session_context,
			      CONFIG_NET_SOCKETS_TLS_MAX_SESSION_CONTEXTS);

BUILD_ASSERT(CONFIG_NET_SOCKETS_TLS_MAX_SESSION_CONTEXTS >= CONFIG_NET_SOCKETS_TLS_MAX_CONTEXTS,
	     "CONFIG_NET_SOCKETS_TLS_MAX_SESSION_CONTEXTS cannot be smaller than "
	     "CONFIG_NET_SOCKETS_TLS_MAX_CONTEXTS");

static struct tls_session_cache client_cache[CONFIG_NET_SOCKETS_TLS_MAX_CLIENT_SESSION_COUNT];

/* A mutex for protecting access to the client session cache. */
static K_MUTEX_DEFINE(session_cache_lock);

#if defined(MBEDTLS_SSL_CACHE_C)
static mbedtls_ssl_cache_context server_cache;
#endif

#if defined(CONFIG_NET_SOCKETS_TLS_SESSION_CACHE_PERSISTENT)

#define TLS_SETTINGS_PREFIX CONFIG_NET_SOCKETS_TLS_SESSION_CACHE_PERSISTENT_PREFIX

static int tls_session_cache_settings_set(const char *key, size_t len, settings_read_cb read_cb,
					  void *cb_arg)
{
	const char *next;
	size_t name_len;
	long idx;
	ssize_t rc;
	char *end;

	name_len = settings_name_next(key, &next);
	if (next == NULL) {
		return -ENOENT;
	}

	idx = strtol(key, &end, 10);
	if (end != key + name_len || idx < 0 ||
	    idx >= CONFIG_NET_SOCKETS_TLS_MAX_CLIENT_SESSION_COUNT) {
		return -ENOENT;
	}

	k_mutex_lock(&session_cache_lock, K_FOREVER);

	if (strcmp(next, "addr") == 0) {
		if (len != sizeof(struct net_sockaddr_storage)) {
			rc = -EINVAL;
			goto out;
		}
		rc = read_cb(cb_arg, &client_cache[idx].peer_addr, len);
		if (rc < 0) {
			goto out;
		}
		client_cache[idx].timestamp = k_uptime_get();
	} else if (strcmp(next, "data") == 0) {
		uint8_t *buf = mbedtls_calloc(1, len);

		if (buf == NULL) {
			NET_ERR("TLS session alloc failed for slot %ld", idx);
			rc = -ENOMEM;
			goto out;
		}
		rc = read_cb(cb_arg, buf, len);
		if (rc < 0) {
			mbedtls_free(buf);
			goto out;
		}
		if (client_cache[idx].session != NULL) {
			mbedtls_free(client_cache[idx].session);
		}
		client_cache[idx].session = buf;
		client_cache[idx].session_len = len;
		NET_DBG("TLS session %ld restored from settings", idx);
	} else if (strcmp(next, "host") == 0) {
		char *buf;

		if (len == 0 || len > MBEDTLS_SSL_MAX_HOST_NAME_LEN + 1) {
			rc = -EINVAL;
			goto out;
		}
		buf = mbedtls_calloc(1, len);
		if (buf == NULL) {
			rc = -ENOMEM;
			goto out;
		}
		rc = read_cb(cb_arg, buf, len);
		if (rc < 0) {
			mbedtls_free(buf);
			goto out;
		}
		buf[len - 1] = '\0';
		mbedtls_free(client_cache[idx].hostname);
		client_cache[idx].hostname = buf;
	} else {
		rc = -ENOENT;
		goto out;
	}

	rc = 0;

out:
	k_mutex_unlock(&session_cache_lock);

	return rc;
}

SETTINGS_STATIC_HANDLER_DEFINE(tls_session_cache, TLS_SETTINGS_PREFIX, NULL,
			       tls_session_cache_settings_set, NULL, NULL);

/* Must be called with session_cache_lock held. */
static void tls_session_cache_settings_save(int idx)
{
	char key[32];

	if (client_cache[idx].session == NULL) {
		return;
	}

	snprintk(key, sizeof(key), TLS_SETTINGS_PREFIX "/%d/host", idx);
	settings_delete(key);

	snprintk(key, sizeof(key), TLS_SETTINGS_PREFIX "/%d/addr", idx);
	settings_save_one(key, &client_cache[idx].peer_addr, sizeof(client_cache[idx].peer_addr));

	snprintk(key, sizeof(key), TLS_SETTINGS_PREFIX "/%d/data", idx);
	settings_save_one(key, client_cache[idx].session, client_cache[idx].session_len);

	snprintk(key, sizeof(key), TLS_SETTINGS_PREFIX "/%d/host", idx);
	settings_save_one(key, client_cache[idx].hostname,
			  strlen(client_cache[idx].hostname) + 1);

	NET_DBG("TLS session %d saved to settings", idx);
}

static void tls_session_cache_settings_load(void)
{
	int rc;

	rc = settings_subsys_init();
	if (rc) {
		NET_ERR("TLS session cache: settings_subsys_init failed (%d)", rc);
		return;
	}

	rc = settings_load_subtree(TLS_SETTINGS_PREFIX);
	if (rc) {
		NET_ERR("TLS session cache: settings_load_subtree failed (%d)", rc);
	}
}

static void tls_session_cache_settings_clear(void)
{
	char key[32];

	for (int i = 0; i < CONFIG_NET_SOCKETS_TLS_MAX_CLIENT_SESSION_COUNT; i++) {
		snprintk(key, sizeof(key), TLS_SETTINGS_PREFIX "/%d/addr", i);
		settings_delete(key);
		snprintk(key, sizeof(key), TLS_SETTINGS_PREFIX "/%d/data", i);
		settings_delete(key);
		snprintk(key, sizeof(key), TLS_SETTINGS_PREFIX "/%d/host", i);
		settings_delete(key);
	}
}

#endif /* CONFIG_NET_SOCKETS_TLS_SESSION_CACHE_PERSISTENT */

/* A mutex for protecting TLS context allocation. */
static K_MUTEX_DEFINE(context_lock);

/* Arbitrary delay value to wait if Mbed TLS reports it cannot proceed for
 * reasons other than TX/RX block.
 */
#define TLS_WAIT_MS 100

static int tls_mbedtls_reset_session(struct tls_context *context);

static void tls_session_cache_reset(void)
{
	k_mutex_lock(&session_cache_lock, K_FOREVER);

	for (int i = 0; i < ARRAY_SIZE(client_cache); i++) {
		if (client_cache[i].session != NULL) {
			mbedtls_free(client_cache[i].session);
		}
		mbedtls_free(client_cache[i].hostname);
	}

	(void)memset(client_cache, 0, sizeof(client_cache));

	k_mutex_unlock(&session_cache_lock);
}

bool net_socket_is_tls(void *obj)
{
	return PART_OF_ARRAY(tls_contexts, (struct tls_context *)obj);
}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
/* Mbed TLS-defined function for setting timer. */
static void dtls_timing_set_delay(void *data, uint32_t int_ms, uint32_t fin_ms)
{
	struct dtls_timing_context *ctx = data;

	ctx->int_ms = int_ms;
	ctx->fin_ms = fin_ms;

	if (fin_ms != 0U) {
		ctx->snapshot = k_uptime_get_32();
	}
}

/* Mbed TLS-defined function for getting timer status.
 * The return values are specified by Mbed TLS. The callback must return:
 *   -1 if cancelled (fin_ms == 0),
 *    0 if none of the delays have passed,
 *    1 if only the intermediate delay has passed,
 *    2 if the final delay has passed.
 */
static int dtls_timing_get_delay(void *data)
{
	struct dtls_timing_context *timing = data;
	unsigned long elapsed_ms;

	NET_ASSERT(timing);

	if (timing->fin_ms == 0U) {
		return -1;
	}

	elapsed_ms = k_uptime_get_32() - timing->snapshot;

	if (elapsed_ms >= timing->fin_ms) {
		return 2;
	}

	if (elapsed_ms >= timing->int_ms) {
		return 1;
	}

	return 0;
}

static int dtls_get_remaining_timeout(struct tls_session_context *session_ctx)
{
	struct dtls_timing_context *timing = &session_ctx->dtls_timing;
	uint32_t elapsed_ms;

	elapsed_ms = k_uptime_get_32() - timing->snapshot;

	if (timing->fin_ms == 0U) {
		return SYS_FOREVER_MS;
	}

	if (elapsed_ms >= timing->fin_ms) {
		return 0;
	}

	return timing->fin_ms - elapsed_ms;
}

static void dtls_server_init_session_timeout(struct tls_session_context *session_ctx)
{
	session_ctx->session_expiry = sys_timepoint_calc(K_FOREVER);
}

static void dtls_server_refresh_session_timeout(struct tls_session_context *session_ctx)
{
	session_ctx->session_expiry =
		sys_timepoint_calc(K_MSEC(CONFIG_NET_SOCKETS_DTLS_TIMEOUT));
}

#if defined(DTLS_POLL_TIMER)
struct dtls_poll_timer {
	struct k_timer timer;
	struct k_poll_signal signal;
};

static struct dtls_poll_timer dtls_poll_timers[CONFIG_NET_SOCKETS_TLS_MAX_CONTEXTS];

static void dtls_poll_timer_expiry(struct k_timer *timer)
{
	struct dtls_poll_timer *poll_timer = CONTAINER_OF(timer, struct dtls_poll_timer, timer);

	(void)k_poll_signal_raise(&poll_timer->signal, 0);
}
#endif /* DTLS_POLL_TIMER */
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

/* Initialize TLS internals. */
static int tls_init(void)
{

#if !defined(CONFIG_ENTROPY_HAS_DRIVER)
	NET_WARN("No entropy device on the system, "
		 "TLS communication is insecure!");
#endif

	(void)memset(tls_contexts, 0, sizeof(tls_contexts));
	(void)memset(client_cache, 0, sizeof(client_cache));

#if defined(DTLS_POLL_TIMER)
	ARRAY_FOR_EACH(dtls_poll_timers, i) {
		k_timer_init(&dtls_poll_timers[i].timer, dtls_poll_timer_expiry, NULL);
		k_poll_signal_init(&dtls_poll_timers[i].signal);
	}
#endif

#if defined(MBEDTLS_SSL_CACHE_C)
	mbedtls_ssl_cache_init(&server_cache);
#endif

#if defined(CONFIG_NET_SOCKETS_TLS_SESSION_CACHE_PERSISTENT)
	tls_session_cache_settings_load();
#endif

	return 0;
}

SYS_INIT(tls_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

static inline bool is_handshake_complete(struct tls_session_context *session_ctx)
{
	return k_sem_count_get(&session_ctx->tls_established) != 0;
}

#if defined(DTLS_POLL_TIMER)
static struct dtls_poll_timer *dtls_poll_timer_get(struct tls_context *ctx)
{
	return &dtls_poll_timers[ARRAY_INDEX(tls_contexts, ctx)];
}

static bool dtls_poll_timer_used(struct tls_context *ctx, short events)
{
	return (ctx->type == NET_SOCK_DGRAM) && (ctx->options.role == MBEDTLS_SSL_IS_SERVER) &&
	       ((events & ZSOCK_POLLIN) != 0);
}

static int dtls_poll_timer_due_ms(struct tls_context *ctx)
{
	struct tls_session_context *session_ctx;
	int due_ms = SYS_FOREVER_MS;

	if (!ctx->is_initialized) {
		return SYS_FOREVER_MS;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&ctx->sessions, session_ctx, node) {
		int remaining_ms;

		if (is_handshake_complete(session_ctx)) {
			continue;
		}

		remaining_ms = dtls_get_remaining_timeout(session_ctx);
		if ((remaining_ms != SYS_FOREVER_MS) &&
		    ((due_ms == SYS_FOREVER_MS) || (remaining_ms < due_ms))) {
			due_ms = remaining_ms;
		}
	}

	return due_ms;
}

static bool dtls_poll_timer_activate_due(struct tls_context *ctx)
{
	struct tls_session_context *session_ctx;

	if (mbedtls_ssl_get_bytes_avail(&ctx->active_session->ssl) > 0U) {
		return false;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&ctx->sessions, session_ctx, node) {
		if (!is_handshake_complete(session_ctx) &&
		    (dtls_get_remaining_timeout(session_ctx) == 0)) {
			ctx->active_session = session_ctx;
			return true;
		}
	}

	return false;
}

static void dtls_poll_timer_restore(struct tls_context *ctx,
				    struct tls_session_context *prev_session)
{
	if ((mbedtls_ssl_get_bytes_avail(&ctx->active_session->ssl) == 0U) &&
	    sys_slist_find(&ctx->sessions, &prev_session->node, NULL)) {
		ctx->active_session = prev_session;
	}
}

static void dtls_poll_timer_stop(struct tls_context *ctx)
{
	struct dtls_poll_timer *poll_timer = dtls_poll_timer_get(ctx);

	k_timer_stop(&poll_timer->timer);
	k_poll_signal_reset(&poll_timer->signal);
}

static void dtls_poll_timer_arm(struct tls_context *ctx)
{
	struct dtls_poll_timer *poll_timer = dtls_poll_timer_get(ctx);
	int due_ms = dtls_poll_timer_due_ms(ctx);

	dtls_poll_timer_stop(ctx);

	if (due_ms == SYS_FOREVER_MS) {
		return;
	}

	if (due_ms == 0) {
		(void)k_poll_signal_raise(&poll_timer->signal, 0);
		return;
	}

	k_timer_start(&poll_timer->timer, K_MSEC(due_ms), K_NO_WAIT);
}

static int dtls_poll_timer_update(struct tls_context *ctx, struct zsock_pollfd *pfd,
				  struct k_poll_event *slot, int ret)
{
	slot->state = K_POLL_STATE_NOT_READY;

	if ((pfd->revents != 0) || ((ret != 0) && (ret != -EAGAIN))) {
		return ret;
	}

	dtls_poll_timer_arm(ctx);

	return -EAGAIN;
}
#endif /* DTLS_POLL_TIMER */

/*
 * Copied from include/mbedtls/ssl_internal.h
 *
 * Maximum length we can advertise as our max content length for
 * RFC 6066 max_fragment_length extension negotiation purposes
 * (the lesser of both sizes, if they are unequal.)
 */
#define MBEDTLS_TLS_EXT_ADV_CONTENT_LEN (                            \
	(MBEDTLS_SSL_IN_CONTENT_LEN > MBEDTLS_SSL_OUT_CONTENT_LEN)   \
	? (MBEDTLS_SSL_OUT_CONTENT_LEN)				     \
	: (MBEDTLS_SSL_IN_CONTENT_LEN)				     \
	)

#if defined(CONFIG_NET_SOCKETS_TLS_SET_MAX_FRAGMENT_LENGTH) &&	\
	defined(MBEDTLS_SSL_MAX_FRAGMENT_LENGTH)

BUILD_ASSERT(MBEDTLS_TLS_EXT_ADV_CONTENT_LEN >= 512,
	     "Too small content length!");

static inline unsigned char tls_mfl_code_from_content_len(size_t len)
{
	if (len >= 4096) {
		return MBEDTLS_SSL_MAX_FRAG_LEN_4096;
	} else if (len >= 2048) {
		return MBEDTLS_SSL_MAX_FRAG_LEN_2048;
	} else if (len >= 1024) {
		return MBEDTLS_SSL_MAX_FRAG_LEN_1024;
	} else if (len >= 512) {
		return MBEDTLS_SSL_MAX_FRAG_LEN_512;
	} else {
		return MBEDTLS_SSL_MAX_FRAG_LEN_INVALID;
	}
}

static inline void tls_set_max_frag_len(struct tls_context *context, enum net_sock_type type)
{
	unsigned char mfl_code;
	size_t len;

	if (context->options.mfl_code > ZSOCK_TLS_MFL_DISABLED) {
		/* Per-socket override: codes 1-4 map directly to mbedTLS codes. */
		mbedtls_ssl_conf_max_frag_len(&context->config,
					      (unsigned char)context->options.mfl_code);
		return;
	} else if (context->options.mfl_code == ZSOCK_TLS_MFL_DISABLED) {
		/* Explicitly disabled: leave conf->mfl_code at its default NONE,
		 * which suppresses the extension in ClientHello.
		 */
		return;
	}

	/* mfl_code == -1: fall back to global Kconfig-derived value. */
	len = MBEDTLS_TLS_EXT_ADV_CONTENT_LEN;

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	if (type == NET_SOCK_DGRAM && len > CONFIG_NET_SOCKETS_DTLS_MAX_FRAGMENT_LENGTH) {
		len = CONFIG_NET_SOCKETS_DTLS_MAX_FRAGMENT_LENGTH;
	}
#endif
	mfl_code = tls_mfl_code_from_content_len(len);

	mbedtls_ssl_conf_max_frag_len(&context->config, mfl_code);
}
#else
static inline void tls_set_max_frag_len(struct tls_context *context, enum net_sock_type type) {}
#endif

static struct tls_session_context *tls_session_alloc(void)
{
	struct tls_session_context *session_ctx = NULL;

	if (k_mem_slab_alloc(&tls_session_contexts, (void **)&session_ctx,
			     K_NO_WAIT) != 0) {
		NET_WARN("Failed to allocate TLS session context");
		return NULL;
	}

	(void)memset(session_ctx, 0, sizeof(*session_ctx));
	(void)k_sem_init(&session_ctx->tls_established, 0, 1);
	mbedtls_ssl_init(&session_ctx->ssl);

	return session_ctx;
}

static void tls_session_free(struct tls_session_context *session_ctx)
{
	mbedtls_ssl_free(&session_ctx->ssl);
	k_mem_slab_free(&tls_session_contexts, (void *)session_ctx);
}

/* Allocate TLS context. */
static struct tls_context *tls_alloc(void)
{
	int i;
	struct tls_context *tls = NULL;

	k_mutex_lock(&context_lock, K_FOREVER);

	for (i = 0; i < ARRAY_SIZE(tls_contexts); i++) {
		if (!tls_contexts[i].is_used) {
			tls = &tls_contexts[i];

			(void)memset(tls, 0, sizeof(*tls));

			/* Allocate initial (and in most cases the only) session context */
			tls->active_session = tls_session_alloc();
			if (tls->active_session == NULL) {
				tls = NULL;
				break;
			}

			tls->is_used = true;
			tls->options.verify_level = -1;
			tls->options.mfl_code = -1;
			tls->options.timeout_tx = K_FOREVER;
			tls->options.timeout_rx = K_FOREVER;
			tls->options.handshake_on_accept = true;
			tls->sock = -1;

			sys_slist_init(&tls->sessions);
			sys_slist_append(&tls->sessions, &tls->active_session->node);

			NET_DBG("Allocated TLS context, %p", tls);
			break;
		}
	}

	k_mutex_unlock(&context_lock);

	if (tls) {
		mbedtls_ssl_config_init(&tls->config);
#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
#if defined(MBEDTLS_SSL_SRV_C)
		mbedtls_ssl_cookie_init(&tls->cookie);
#endif
		tls->options.dtls_handshake_timeout_min =
			MBEDTLS_SSL_DTLS_TIMEOUT_DFL_MIN;
		tls->options.dtls_handshake_timeout_max =
			MBEDTLS_SSL_DTLS_TIMEOUT_DFL_MAX;
		tls->options.dtls_cid.cid_len = 0;
		tls->options.dtls_cid.enabled = false;
		tls->options.dtls_handshake_on_connect = true;
#endif
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
		mbedtls_x509_crt_init(&tls->ca_chain);
		mbedtls_x509_crt_init(&tls->own_cert);
		mbedtls_pk_init(&tls->priv_key);
#endif

#if defined(CONFIG_MBEDTLS_DEBUG)
		mbedtls_ssl_conf_dbg(&tls->config, zephyr_mbedtls_debug, NULL);
#endif
	} else {
		NET_WARN("Failed to allocate TLS context");
	}

	return tls;
}

/* Allocate new TLS context and copy the content from the source context. */
static struct tls_context *tls_clone(struct tls_context *source_tls)
{
	struct tls_context *target_tls;

	target_tls = tls_alloc();
	if (!target_tls) {
		return NULL;
	}

	target_tls->tls_version = source_tls->tls_version;
	target_tls->type = source_tls->type;

	memcpy(&target_tls->options, &source_tls->options,
	       sizeof(target_tls->options));

#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	if (target_tls->options.is_hostname_set) {
		mbedtls_ssl_set_hostname(&target_tls->active_session->ssl,
					 source_tls->active_session->ssl.hostname);
	}
#endif

	return target_tls;
}

/* Release TLS context. */
static int tls_release(struct tls_context *tls)
{
	sys_snode_t *node;

	if (!PART_OF_ARRAY(tls_contexts, tls)) {
		NET_ERR("Invalid TLS context");
		return -EBADF;
	}

	if (!tls->is_used) {
		NET_ERR("Deallocating unused TLS context");
		return -EBADF;
	}

#if defined(DTLS_POLL_TIMER)
	dtls_poll_timer_stop(tls);
#endif
#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS) && defined(MBEDTLS_SSL_SRV_C)
	mbedtls_ssl_cookie_free(&tls->cookie);
#endif
	mbedtls_ssl_config_free(&tls->config);
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_x509_crt_free(&tls->ca_chain);
	mbedtls_x509_crt_free(&tls->own_cert);
	mbedtls_pk_free(&tls->priv_key);
#endif

	while ((node = sys_slist_get(&tls->sessions)) != NULL) {
		struct tls_session_context *session_ctx =
			SYS_SLIST_CONTAINER(node, session_ctx, node);

		tls_session_free(session_ctx);
	}

	tls_context_generation[ARRAY_INDEX(tls_contexts, tls)]++;
	tls->is_used = false;

	return 0;
}

static bool peer_addr_cmp(const struct net_sockaddr *addr,
			  const struct net_sockaddr *peer_addr)
{
	if (addr->sa_family != peer_addr->sa_family) {
		return false;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && peer_addr->sa_family == NET_AF_INET6) {
		struct net_sockaddr_in6 *addr1 = net_sin6(peer_addr);
		struct net_sockaddr_in6 *addr2 = net_sin6(addr);

		return (addr1->sin6_port == addr2->sin6_port) &&
			net_ipv6_addr_cmp(&addr1->sin6_addr, &addr2->sin6_addr);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && peer_addr->sa_family == NET_AF_INET) {
		struct net_sockaddr_in *addr1 = net_sin(peer_addr);
		struct net_sockaddr_in *addr2 = net_sin(addr);

		return (addr1->sin_port == addr2->sin_port) &&
			net_ipv4_addr_cmp(&addr1->sin_addr, &addr2->sin_addr);
	}

	return false;
}

static bool hostname_eq(const char *cached, const char *hostname)
{
	return cached != NULL && strcmp(cached, hostname) == 0;
}

static int tls_session_save(const struct net_sockaddr *peer_addr,
			    const char *hostname, mbedtls_ssl_session *session)
{
	struct tls_session_cache *entry = NULL;
	size_t session_len;
	int ret = 0;

	k_mutex_lock(&session_cache_lock, K_FOREVER);

	for (int i = 0; i < ARRAY_SIZE(client_cache); i++) {
		if (client_cache[i].session == NULL) {
			/* New entry. */
			if (entry == NULL || entry->session != NULL) {
				entry = &client_cache[i];
			}
		} else {
			if (peer_addr_cmp(net_sad(&client_cache[i].peer_addr), peer_addr) &&
			    hostname_eq(client_cache[i].hostname, hostname)) {
				/* Reuse old entry for given address. */
				entry = &client_cache[i];
				break;
			}

			/* Remember the oldest entry and reuse if needed. */
			if (entry == NULL ||
			    (entry->session != NULL &&
			     entry->timestamp > client_cache[i].timestamp)) {
				entry = &client_cache[i];
			}
		}
	}

	/* Allocate session and save */

	if (entry->session != NULL) {
		mbedtls_free(entry->session);
		entry->session = NULL;
	}
	mbedtls_free(entry->hostname);
	entry->hostname = NULL;

	(void)mbedtls_ssl_session_save(session, NULL, 0, &session_len);

	entry->session = mbedtls_calloc(1, session_len);
	if (entry->session == NULL) {
		NET_ERR("Failed to allocate session buffer.");
		ret = -ENOMEM;
		goto out;
	}

	ret = mbedtls_ssl_session_save(session, entry->session, session_len,
				       &session_len);
	if (ret < 0) {
		NET_ERR("Failed to serialize session, err: -0x%x.", -ret);
		mbedtls_free(entry->session);
		entry->session = NULL;
		ret = -ENOMEM;
		goto out;
	}

	entry->session_len = session_len;
	entry->timestamp = k_uptime_get();
	memcpy(&entry->peer_addr, peer_addr, sizeof(*peer_addr));

	entry->hostname = mbedtls_calloc(1, strlen(hostname) + 1);
	if (entry->hostname == NULL) {
		mbedtls_free(entry->session);
		entry->session = NULL;
		ret = -ENOMEM;
		goto out;
	}
	memcpy(entry->hostname, hostname, strlen(hostname) + 1);

#if defined(CONFIG_NET_SOCKETS_TLS_SESSION_CACHE_PERSISTENT)
	tls_session_cache_settings_save(entry - client_cache);
#endif

	ret = 0;

out:
	k_mutex_unlock(&session_cache_lock);

	return ret;
}

static int tls_session_get(const struct net_sockaddr *peer_addr,
			   const char *hostname, mbedtls_ssl_session *session)
{
	struct tls_session_cache *entry = NULL;
	int ret = 0;

	k_mutex_lock(&session_cache_lock, K_FOREVER);

	for (int i = 0; i < ARRAY_SIZE(client_cache); i++) {
		if (client_cache[i].session != NULL &&
		    peer_addr_cmp(net_sad(&client_cache[i].peer_addr), peer_addr) &&
		    hostname_eq(client_cache[i].hostname, hostname)) {
			entry = &client_cache[i];
			break;
		}
	}

	if (entry == NULL) {
		ret = -ENOENT;
		goto out;
	}

	ret = mbedtls_ssl_session_load(session, entry->session,
				       entry->session_len);
	if (ret < 0) {
		/* Discard corrupted session data. */
		mbedtls_free(entry->session);
		entry->session = NULL;
		mbedtls_free(entry->hostname);
		entry->hostname = NULL;
		NET_ERR("Failed to load TLS session %d", ret);
		ret = -EIO;
		goto out;
	}

	ret = 0;

out:
	k_mutex_unlock(&session_cache_lock);

	return ret;
}

static const char *tls_session_hostname(struct tls_context *context)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	const char *hostname = mbedtls_ssl_get_hostname(&context->active_session->ssl);

	return (hostname != NULL) ? hostname : "";
#else
	ARG_UNUSED(context);

	return "";
#endif
}

static void tls_session_store(struct tls_context *context,
			      const struct net_sockaddr *addr,
			      net_socklen_t addrlen)
{
	mbedtls_ssl_session session;
	struct net_sockaddr_storage peer_addr = { 0 };
	int ret;

	if (!context->options.cache_enabled) {
		return;
	}

	if (addrlen > sizeof(peer_addr)) {
		return;
	}

	memcpy(&peer_addr, addr, addrlen);
	mbedtls_ssl_session_init(&session);

#if defined(MBEDTLS_SSL_CLI_C)
	ret = mbedtls_ssl_get_session(&context->active_session->ssl, &session);
#else
	ret = MBEDTLS_ERR_SSL_FEATURE_UNAVAILABLE;
#endif
	if (ret < 0) {
		NET_ERR("Failed to obtain session for %p", context);
		goto exit;
	}

	ret = tls_session_save(net_sad(&peer_addr), tls_session_hostname(context),
			       &session);
	if (ret < 0) {
		NET_ERR("Failed to save session for %p", context);
	}

exit:
	mbedtls_ssl_session_free(&session);
}

static void tls_session_store_current(struct tls_context *context)
{
	struct net_sockaddr_storage peer_addr = { 0 };
	net_socklen_t peer_addrlen = sizeof(peer_addr);

	if (!context->options.cache_enabled) {
		return;
	}

	if (zsock_getpeername(context->sock, net_sad(&peer_addr), &peer_addrlen) < 0) {
		return;
	}

	tls_session_store(context, net_sad(&peer_addr), peer_addrlen);
}

static void tls_session_restore(struct tls_context *context,
				const struct net_sockaddr *addr,
				net_socklen_t addrlen)
{
	mbedtls_ssl_session session;
	struct net_sockaddr_storage peer_addr = { 0 };
	int ret;

	if (!context->options.cache_enabled) {
		return;
	}

	if (addrlen > sizeof(peer_addr)) {
		return;
	}

	memcpy(&peer_addr, addr, addrlen);
	mbedtls_ssl_session_init(&session);

	ret = tls_session_get(net_sad(&peer_addr), tls_session_hostname(context),
			      &session);
	if (ret < 0) {
		NET_DBG("Session not found for %p", context);
		goto exit;
	}

#if defined(MBEDTLS_SSL_CLI_C)
	ret = mbedtls_ssl_set_session(&context->active_session->ssl, &session);
#else
	ret = MBEDTLS_ERR_SSL_FEATURE_UNAVAILABLE;
#endif
	if (ret < 0) {
		NET_ERR("Failed to set session for %p", context);
	} else {
		NET_DBG("Cached session found for %p, attempting resumption", context);
	}

exit:
	mbedtls_ssl_session_free(&session);
}

static void tls_session_purge(void)
{
	tls_session_cache_reset();

#if defined(CONFIG_NET_SOCKETS_TLS_SESSION_CACHE_PERSISTENT)
	tls_session_cache_settings_clear();
#endif

#if defined(MBEDTLS_SSL_CACHE_C)
	mbedtls_ssl_cache_free(&server_cache);
	mbedtls_ssl_cache_init(&server_cache);
#endif
}

static inline int time_left(uint32_t start, uint32_t timeout)
{
	uint32_t elapsed = k_uptime_get_32() - start;

	return timeout - elapsed;
}

static int wait(int sock, int timeout, int event)
{
	struct zsock_pollfd fds = {
		.fd = sock,
		.events = event,
	};
	int ret;

	ret = zsock_poll(&fds, 1, timeout);
	if (ret < 0) {
		return ret;
	}

	if (ret == 1) {
		if (fds.revents & ZSOCK_POLLNVAL) {
			return -EBADF;
		}

		if (fds.revents & ZSOCK_POLLERR) {
			int optval;
			net_socklen_t optlen = sizeof(optval);

			if (zsock_getsockopt(fds.fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR,
					     &optval, &optlen) == 0) {
				NET_ERR("TLS underlying socket poll error %d",
					-optval);
				return -optval;
			}

			return -EIO;
		}
	}

	return 0;
}

static int wait_for_reason(int sock, int timeout, int reason)
{
	if (reason == MBEDTLS_ERR_SSL_WANT_READ) {
		return wait(sock, timeout, ZSOCK_POLLIN);
	}

	if (reason == MBEDTLS_ERR_SSL_WANT_WRITE) {
		return wait(sock, timeout, ZSOCK_POLLOUT);
	}

	/* Any other reason - no way to monitor, just wait for some time. */
	k_msleep(TLS_WAIT_MS);

	return 0;
}

struct tls_unlock_state {
	struct k_mutex *lock;
	uint32_t generation;
	int sock;
};

static void tls_unlock(struct tls_context *ctx, struct tls_unlock_state *state)
{
	state->lock = ctx->lock;
	state->generation = tls_context_generation[ARRAY_INDEX(tls_contexts, ctx)];
	state->sock = ctx->sock;

	(void)k_mutex_unlock(state->lock);
}

static bool tls_relock(struct tls_context *ctx, const struct tls_unlock_state *state)
{
	(void)k_mutex_lock(state->lock, K_FOREVER);

	return state->generation != tls_context_generation[ARRAY_INDEX(tls_contexts, ctx)];
}

#define TLS_WAIT_CTX_RELEASED INT_MIN
#define TLS_WAIT_RX_SHUTDOWN (INT_MIN + 1)

static int tls_wait_unlocked(struct tls_context *ctx, int timeout, int reason)
{
	struct tls_unlock_state state;
	int ret;

	tls_unlock(ctx, &state);
	ret = wait_for_reason(state.sock, timeout, reason);

	if (tls_relock(ctx, &state)) {
		return TLS_WAIT_CTX_RELEASED;
	}

	if (ctx->is_rx_shutdown) {
		return TLS_WAIT_RX_SHUTDOWN;
	}

	return ret;
}

static bool is_blocking(int sock, int flags)
{
	int sock_flags = zsock_fcntl(sock, ZVFS_F_GETFL, 0);

	if (sock_flags == -1) {
		return false;
	}

	return !((flags & ZSOCK_MSG_DONTWAIT) || (sock_flags & ZVFS_O_NONBLOCK));
}

static int timeout_to_ms(k_timeout_t *timeout)
{
	if (K_TIMEOUT_EQ(*timeout, K_NO_WAIT)) {
		return 0;
	} else if (K_TIMEOUT_EQ(*timeout, K_FOREVER)) {
		return SYS_FOREVER_MS;
	} else {
		return k_ticks_to_ms_ceil32(timeout->ticks);
	}
}

static void ctx_set_lock(struct tls_context *ctx, struct k_mutex *lock)
{
	ctx->lock = lock;
}

/* Save errno for tls_sock_errno(), all tx/rx callbacks must fail through here */
static int tls_net_err(struct tls_context *ctx, int mbedtls_err)
{
	ctx->sock_errno = errno;
	return mbedtls_err;
}

/* Return the underlying socket errno if it caused the mbedTLS error, 0 otherwise. */
static int tls_sock_errno(struct tls_context *ctx, int mbedtls_err)
{
	/* sock_errno is only valid if this error came from the tx/rx callbacks */
	if (mbedtls_err == MBEDTLS_ERR_NET_SEND_FAILED ||
	    mbedtls_err == MBEDTLS_ERR_NET_RECV_FAILED) {
		return ctx->sock_errno;
	}

	return 0;
}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
static bool dtls_is_peer_addr_valid(struct tls_session_context *session_ctx,
				    const struct net_sockaddr *peer_addr,
				    net_socklen_t addrlen)
{
	if (session_ctx->dtls_peer_addrlen != addrlen) {
		return false;
	}

	return peer_addr_cmp(net_sad(&session_ctx->dtls_peer_addr), peer_addr);
}

static void dtls_peer_address_set(struct tls_session_context *session_ctx,
				  const struct net_sockaddr *peer_addr,
				  net_socklen_t addrlen)
{
	if (addrlen <= sizeof(session_ctx->dtls_peer_addr)) {
		memcpy(&session_ctx->dtls_peer_addr, peer_addr, addrlen);
		session_ctx->dtls_peer_addrlen = addrlen;
	}
}

static void dtls_peer_address_get(struct tls_session_context *session_ctx,
				  struct net_sockaddr *peer_addr,
				  net_socklen_t *addrlen)
{
	net_socklen_t len = MIN(session_ctx->dtls_peer_addrlen, *addrlen);

	memcpy(peer_addr, &session_ctx->dtls_peer_addr, len);
	*addrlen = len;
}

static int dtls_tx(void *ctx, const unsigned char *buf, size_t len)
{
	struct tls_context *tls_ctx = ctx;
	struct net_sockaddr_storage *local_addr = NULL;
	ssize_t sent;

	if (tls_ctx->options.role == MBEDTLS_SSL_IS_SERVER) {
		dtls_server_refresh_session_timeout(tls_ctx->active_session);

		if (tls_ctx->active_session->dtls_local_addr.ss_family != NET_AF_UNSPEC) {
			local_addr = &tls_ctx->active_session->dtls_local_addr;
		}
	}

	if (local_addr != NULL) {
		/* A union keeps this properly aligned for net_cmsghdr, not just a byte array. */
		union {
			struct net_cmsghdr hdr;
			uint8_t buf[NET_CMSG_SPACE(sizeof(struct net_in6_pktinfo))];
		} cmsg_storage = { 0 };
		uint8_t *cmsg_buf = cmsg_storage.buf;
		struct net_cmsghdr *cmsg = &cmsg_storage.hdr;
		struct net_iovec io_vec = { .iov_base = (void *)buf, .iov_len = len };
		struct net_msghdr msg = {
			.msg_name = net_sad(&tls_ctx->active_session->dtls_peer_addr),
			.msg_namelen = tls_ctx->active_session->dtls_peer_addrlen,
			.msg_iov = &io_vec,
			.msg_iovlen = 1,
			.msg_control = cmsg_buf,
			.msg_controllen = sizeof(cmsg_storage.buf),
		};

		if (IS_ENABLED(CONFIG_NET_IPV6) && local_addr->ss_family == NET_AF_INET6) {
			struct net_in6_pktinfo info = {
				.ipi6_addr = ((struct net_sockaddr_in6 *)local_addr)->sin6_addr,
			};

			cmsg->cmsg_level = NET_IPPROTO_IPV6;
			cmsg->cmsg_type = ZSOCK_IPV6_PKTINFO;
			cmsg->cmsg_len = NET_CMSG_LEN(sizeof(info));
			memcpy(NET_CMSG_DATA(cmsg), &info, sizeof(info));
			msg.msg_controllen = NET_CMSG_SPACE(sizeof(info));
		} else if (IS_ENABLED(CONFIG_NET_IPV4) && local_addr->ss_family == NET_AF_INET) {
			struct net_in_pktinfo info = {
				.ipi_spec_dst = ((struct net_sockaddr_in *)local_addr)->sin_addr,
			};

			cmsg->cmsg_level = NET_IPPROTO_IP;
			cmsg->cmsg_type = ZSOCK_IP_PKTINFO;
			cmsg->cmsg_len = NET_CMSG_LEN(sizeof(info));
			memcpy(NET_CMSG_DATA(cmsg), &info, sizeof(info));
			msg.msg_controllen = NET_CMSG_SPACE(sizeof(info));
		}

		sent = zsock_sendmsg(tls_ctx->sock, &msg, ZSOCK_MSG_DONTWAIT);
	} else {
		sent = zsock_sendto(tls_ctx->sock, buf, len, ZSOCK_MSG_DONTWAIT,
				    net_sad(&tls_ctx->active_session->dtls_peer_addr),
				    tls_ctx->active_session->dtls_peer_addrlen);
	}

	if (sent < 0) {
		if (errno == EAGAIN) {
			return MBEDTLS_ERR_SSL_WANT_WRITE;
		}

		return tls_net_err(tls_ctx, MBEDTLS_ERR_NET_SEND_FAILED);
	}

	return sent;
}

/* Get the local address a DTLS packet came in on, from IPV6_PKTINFO/IP_PKTINFO.
 * If that address turns out to be multicast, we leave it unset instead of
 * storing it. That way the reply just goes out through plain sendto(), and
 * the OS picks a normal address to send it from - replying "from" a
 * multicast address wouldn't make sense.
 */
static void dtls_server_local_addr_from_cmsg(struct net_msghdr *msg,
					     struct net_sockaddr_storage *local_addr)
{
	struct net_cmsghdr *cmsg;

	local_addr->ss_family = NET_AF_UNSPEC;

	for (cmsg = NET_CMSG_FIRSTHDR(msg); cmsg != NULL; cmsg = NET_CMSG_NXTHDR(msg, cmsg)) {
		if (IS_ENABLED(CONFIG_NET_IPV6) && cmsg->cmsg_level == NET_IPPROTO_IPV6 &&
		    cmsg->cmsg_type == ZSOCK_IPV6_PKTINFO &&
		    cmsg->cmsg_len == NET_CMSG_LEN(sizeof(struct net_in6_pktinfo))) {
			struct net_in6_pktinfo *info =
				(struct net_in6_pktinfo *)NET_CMSG_DATA(cmsg);
			struct net_sockaddr_in6 *addr6 = (struct net_sockaddr_in6 *)local_addr;

			if (!net_ipv6_is_addr_mcast(&info->ipi6_addr)) {
				addr6->sin6_family = NET_AF_INET6;
				addr6->sin6_addr = info->ipi6_addr;
			}
			return;
		}

		if (IS_ENABLED(CONFIG_NET_IPV4) && cmsg->cmsg_level == NET_IPPROTO_IP &&
		    cmsg->cmsg_type == ZSOCK_IP_PKTINFO &&
		    cmsg->cmsg_len == NET_CMSG_LEN(sizeof(struct net_in_pktinfo))) {
			struct net_in_pktinfo *info = (struct net_in_pktinfo *)NET_CMSG_DATA(cmsg);
			struct net_sockaddr_in *addr4 = (struct net_sockaddr_in *)local_addr;

			if (!net_ipv4_is_addr_mcast(&info->ipi_addr)) {
				addr4->sin_family = NET_AF_INET;
				addr4->sin_addr = info->ipi_addr;
			}
			return;
		}
	}
}

static int dtls_server_rx(void *ctx, unsigned char *buf, size_t len)
{
	struct tls_context *tls_ctx = ctx;
	net_socklen_t addrlen = sizeof(struct net_sockaddr_storage);
	struct net_sockaddr_storage addr = { 0 };
	struct net_sockaddr_storage local_addr = { 0 };
	union {
		struct net_cmsghdr hdr;
		uint8_t buf[NET_CMSG_SPACE(sizeof(struct net_in6_pktinfo))];
	} cmsg_storage = { 0 };
	uint8_t *cmsg_buf = cmsg_storage.buf;
	struct net_iovec io_vec;
	struct net_msghdr msg;
	ssize_t received;
	uint8_t tmp_buf;

	/* Peek the packet first to check the peer address. */
	received = zsock_recvfrom(tls_ctx->sock, &tmp_buf, sizeof(tmp_buf),
				  ZSOCK_MSG_DONTWAIT | ZSOCK_MSG_PEEK,
				  net_sad(&addr), &addrlen);
	if (received < 0) {
		if (errno == EAGAIN) {
			return MBEDTLS_ERR_SSL_WANT_READ;
		}

		NET_ERR("DTLS server RX: failure %d", errno);
		return tls_net_err(tls_ctx, MBEDTLS_ERR_NET_RECV_FAILED);
	}

	/* Check if the peer address matches the current session. */
	if (tls_ctx->active_session->dtls_peer_addrlen != 0 &&
	    !dtls_is_peer_addr_valid(tls_ctx->active_session, net_sad(&addr), addrlen)) {
		/* Peer address does not match the current session, exit now
		 * and try to find the appropriate session or allocate a new one.
		 */
		return MBEDTLS_ERR_SSL_WANT_READ;
	}

	/* If the session matches, use recvmsg() to read the packet and its local address. */
	memset(cmsg_buf, 0, sizeof(cmsg_storage.buf));

	io_vec.iov_base = buf;
	io_vec.iov_len = len;

	memset(&msg, 0, sizeof(msg));
	msg.msg_name = net_sad(&addr);
	msg.msg_namelen = sizeof(addr);
	msg.msg_iov = &io_vec;
	msg.msg_iovlen = 1;
	msg.msg_control = cmsg_buf;
	msg.msg_controllen = sizeof(cmsg_storage.buf);

	received = zsock_recvmsg(tls_ctx->sock, &msg, ZSOCK_MSG_DONTWAIT);
	if (received >= 0) {
		addrlen = msg.msg_namelen;
		dtls_server_local_addr_from_cmsg(&msg, &local_addr);
	} else if (errno == EOPNOTSUPP || errno == ENOTSUP) {
		/* Some offloaded sockets have no recvmsg(). Read the packet
		 * without its local address, so replies go out with sendto().
		 */
		addrlen = sizeof(addr);
		received = zsock_recvfrom(tls_ctx->sock, buf, len, ZSOCK_MSG_DONTWAIT,
					  net_sad(&addr), &addrlen);
	}

	if (received < 0) {
		NET_ERR("DTLS server RX: failure %d", errno);
		return tls_net_err(tls_ctx, MBEDTLS_ERR_NET_RECV_FAILED);
	}

	tls_ctx->active_session->dtls_local_addr = local_addr;

	dtls_server_refresh_session_timeout(tls_ctx->active_session);

	/* Only allow to store peer address for DTLS servers. */
	if (tls_ctx->active_session->dtls_peer_addrlen == 0) {
		dtls_peer_address_set(tls_ctx->active_session, net_sad(&addr), addrlen);

#if defined(MBEDTLS_SSL_SRV_C)
		int err = mbedtls_ssl_set_client_transport_id(&tls_ctx->active_session->ssl,
							     (const unsigned char *)&addr,
							     addrlen);
		if (err < 0) {
			return err;
		}
#endif
	}

	return received;
}

static int dtls_client_rx(void *ctx, unsigned char *buf, size_t len)
{
	struct tls_context *tls_ctx = ctx;
	net_socklen_t addrlen = sizeof(struct net_sockaddr_storage);
	struct net_sockaddr_storage addr = { 0 };
	ssize_t received;

	received = zsock_recvfrom(tls_ctx->sock, buf, len,
				  ZSOCK_MSG_DONTWAIT, net_sad(&addr), &addrlen);
	if (received < 0) {
		if (errno == EAGAIN) {
			return MBEDTLS_ERR_SSL_WANT_READ;
		}

		return tls_net_err(tls_ctx, MBEDTLS_ERR_NET_RECV_FAILED);
	}

	if (tls_ctx->active_session->dtls_peer_addrlen == 0) {
		/* For clients it's incorrect to receive when
		 * no peer has been set up.
		 */
		return MBEDTLS_ERR_SSL_PEER_VERIFY_FAILED;
	}

	if (!dtls_is_peer_addr_valid(tls_ctx->active_session, net_sad(&addr), addrlen)) {
		/* Received packet from a different peer, drop and retry. */
		return MBEDTLS_ERR_SSL_WANT_READ;
	}

	return received;
}

static int tls_mbedtls_session_init(struct tls_session_context *session_ctx,
				    struct tls_context *tls_ctx, bool is_server);

/* Returns
 * - 0 when session was switched,
 * - 1 if session was already valid,
 * - negative error code otherwise
 */
static int dtls_server_switch_active_session(struct tls_context *tls_ctx,
					     const struct net_sockaddr *addr,
					     net_socklen_t addrlen)
{
	struct tls_session_context *session_ctx = NULL;

	if (tls_ctx->active_session->dtls_peer_addrlen == 0 ||
	    dtls_is_peer_addr_valid(tls_ctx->active_session, addr, addrlen)) {
		return 1;
	}

	NET_DBG("Need to swap session for [%s]:%d (current [%s]:%d)",
		LOG_ADDR_PORT_HELPER(addr),
		LOG_ADDR_PORT_HELPER(net_sad(&tls_ctx->active_session->dtls_peer_addr)));

	SYS_SLIST_FOR_EACH_CONTAINER(&tls_ctx->sessions, session_ctx, node) {
		if (dtls_is_peer_addr_valid(session_ctx, addr, addrlen)) {
			NET_DBG("Found matching session (address)");
			tls_ctx->active_session = session_ctx;
			return 0;
		}
	}

	return -ENOENT;
}

static int dtls_server_new_active_session(struct tls_context *tls_ctx,
					  const struct net_sockaddr *addr,
					  net_socklen_t addrlen)
{
	struct tls_session_context *session_ctx = NULL;
	int ret;

	session_ctx = tls_session_alloc();
	if (session_ctx == NULL) {
		return -ENOMEM;
	}

	ret = tls_mbedtls_session_init(session_ctx, tls_ctx, true);
	if (ret < 0) {
		tls_session_free(session_ctx);
		return ret;
	}

	dtls_peer_address_set(session_ctx, addr, addrlen);

#if defined(MBEDTLS_SSL_SRV_C)
	ret = mbedtls_ssl_set_client_transport_id(&session_ctx->ssl,
						  (const unsigned char *)addr,
						  addrlen);
	if (ret < 0) {
		tls_session_free(session_ctx);
		return -ENOMEM;
	}
#endif

#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	if (tls_ctx->options.is_hostname_set) {
		mbedtls_ssl_set_hostname(&session_ctx->ssl,
					 tls_ctx->active_session->ssl.hostname);
	}
#endif

	sys_slist_append(&tls_ctx->sessions, &session_ctx->node);
	tls_ctx->active_session = session_ctx;

	dtls_server_refresh_session_timeout(session_ctx);

	return 0;
}

#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)
static int dtls_server_switch_active_session_by_cid(struct tls_context *tls_ctx)
{
	struct tls_session_context *session_ctx = NULL;
	int result = -ENOENT;

	if (!tls_ctx->options.dtls_cid.enabled) {
		return -ENOTSUP;
	}

	k_mutex_lock(&dtls_helper_buf_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER(&tls_ctx->sessions, session_ctx, node) {
		struct net_sockaddr_storage addr;
		net_socklen_t addrlen;
		int cid_enabled;
		ssize_t len;
		int ret;

		ret = mbedtls_ssl_get_peer_cid(&session_ctx->ssl, &cid_enabled,
					       NULL, NULL);
		if (ret != 0 || cid_enabled != MBEDTLS_SSL_CID_ENABLED) {
			continue;
		}

		/* This deserves some additional context. The only way I found to
		 * check if the datagram matches current session based on DTLS CID
		 * is mbedtls_ssl_check_record() function (which according to the
		 * API documentation serves exactly the purpose). Because of this,
		 * we need to:
		 * - peek the full datagram from the socket this time, not just
		 *   a dummy byte,
		 * - and as the function may modify the provided datagram, we
		 *   need to repeat this for each checked client session.
		 *
		 * As the DTLS records can take up to 16kB in size depending on
		 * the configuration, it's been decided to dedicate a single
		 * static buffer for the purpose, and protect it with a mutex to
		 * avoid races in case multiple DTLS server sockets run in parallel.
		 */
		addrlen = sizeof(struct net_sockaddr_storage);
		len = zsock_recvfrom(tls_ctx->sock, &dtls_helper_buf, sizeof(dtls_helper_buf),
				     ZSOCK_MSG_DONTWAIT | ZSOCK_MSG_PEEK,
				     net_sad(&addr), &addrlen);
		if (len < 0) {
			result = -errno;
			break;
		}

		ret = mbedtls_ssl_check_record(&session_ctx->ssl, dtls_helper_buf, len);
		if (ret == 0) {
			NET_DBG("Found matching session (CID) for [%s]:%d (was [%s]:%d)",
				LOG_ADDR_PORT_HELPER(net_sad(&addr)),
				LOG_ADDR_PORT_HELPER(net_sad(&session_ctx->dtls_peer_addr)));

			/* Need to update peer address as CID matched */
			dtls_peer_address_set(session_ctx, net_sad(&addr), addrlen);
			tls_ctx->active_session = session_ctx;
			result = 0;
			break;
		}
	}

	k_mutex_unlock(&dtls_helper_buf_lock);

	return result;
}
#else
#define dtls_server_switch_active_session_by_cid(...) (-ENOTSUP)
#endif /* defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID) */

/* Returns
 * - 0 when session was switched or updated,
 * - 1 if session was already valid,
 * - negative error code otherwise
 */
static int dtls_server_switch_session_on_rx(struct tls_context *tls_ctx)
{
	net_socklen_t addrlen = sizeof(struct net_sockaddr_storage);
	struct net_sockaddr_storage addr = { 0 };
	uint8_t tmp_buf;
	int ret;

	/* Peek a dummy byte first to get peer address. */
	ret = zsock_recvfrom(tls_ctx->sock, &tmp_buf, sizeof(tmp_buf),
			     ZSOCK_MSG_DONTWAIT | ZSOCK_MSG_PEEK,
			     net_sad(&addr), &addrlen);
	if (ret < 0) {
		return -errno;
	}

	/* Try to match existing session by peer address. */
	ret = dtls_server_switch_active_session(tls_ctx, net_sad(&addr), addrlen);
	if (ret == 0 || ret == 1) {
		return ret;
	}

	/* Not found, try to match existing session by CID */
	ret = dtls_server_switch_active_session_by_cid(tls_ctx);
	if (ret == 0) {
		return 0;
	}

	/* No session found, try to allocate one. */

	NET_DBG("No session found (RX), allocating new");

	ret = dtls_server_new_active_session(tls_ctx, net_sad(&addr), addrlen);
	if (ret < 0) {
		NET_ERR("Failed to allocate new session for DTLS server, "
			"dropping packet (err: %d)", ret);

		(void)zsock_recv(tls_ctx->sock, &tmp_buf, sizeof(tmp_buf),
				 ZSOCK_MSG_DONTWAIT);
	}

	return ret;
}

static int dtls_server_free_active_session(struct tls_context *tls_ctx)
{
	int ret = 0;

	dtls_server_init_session_timeout(tls_ctx->active_session);

	if (sys_slist_len(&tls_ctx->sessions) > 1) {
		struct tls_session_context *session_ctx;

		/* Free the session and set the active session to any other. */
		sys_slist_find_and_remove(&tls_ctx->sessions,
					  &tls_ctx->active_session->node);
		tls_session_free(tls_ctx->active_session);
		tls_ctx->active_session =
			SYS_SLIST_PEEK_HEAD_CONTAINER(&tls_ctx->sessions,
						      session_ctx, node);
	} else {
		/* Last session, just reset it. */
		ret = tls_mbedtls_reset_session(tls_ctx);
	}

	tls_ctx->error = 0;

	return ret;
}

static bool dtls_server_check_expired_sessions(struct tls_context *tls_ctx)
{
	struct tls_session_context *session_ctx, *next;
	bool expired = false;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&tls_ctx->sessions, session_ctx, next, node) {
		if (sys_timepoint_expired(session_ctx->session_expiry)) {
			tls_ctx->active_session = session_ctx;
			(void)mbedtls_ssl_close_notify(&tls_ctx->active_session->ssl);
			(void)dtls_server_free_active_session(tls_ctx);
			expired = true;
		}
	}

	return expired;
}
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

static int tls_tx(void *ctx, const unsigned char *buf, size_t len)
{
	struct tls_context *tls_ctx = ctx;
	ssize_t sent;

	sent = zsock_sendto(tls_ctx->sock, buf, len,
			    ZSOCK_MSG_DONTWAIT, NULL, 0);
	tls_ctx->tx_pending = (sent < 0) || ((size_t)sent < len);
	if (sent < 0) {
		if (errno == EAGAIN) {
			return MBEDTLS_ERR_SSL_WANT_WRITE;
		}

		return tls_net_err(tls_ctx, MBEDTLS_ERR_NET_SEND_FAILED);
	}

	return sent;
}

static int tls_rx(void *ctx, unsigned char *buf, size_t len)
{
	struct tls_context *tls_ctx = ctx;
	ssize_t received;

	received = zsock_recvfrom(tls_ctx->sock, buf, len,
				  ZSOCK_MSG_DONTWAIT, NULL, 0);
	if (received < 0) {
		if (errno == EAGAIN) {
			return MBEDTLS_ERR_SSL_WANT_READ;
		}

		return tls_net_err(tls_ctx, MBEDTLS_ERR_NET_RECV_FAILED);
	}

	return received;
}

#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
static bool crt_is_pem(const unsigned char *buf, size_t buflen)
{
	return (buflen != 0 && buf[buflen - 1] == '\0' &&
		strstr((const char *)buf, "-----BEGIN CERTIFICATE-----") != NULL);
}
#endif

static int tls_add_ca_certificate(struct tls_context *tls,
				  struct tls_credential *ca_cert)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	int err;

#if defined(CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK)
	if (tls->options.trusted_ca.cb != NULL) {
		/* The callback provides the CA certificates */
		return 0;
	}
#endif /* CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK */

	if (tls->options.cert_nocopy == ZSOCK_TLS_CERT_NOCOPY_NONE ||
	    crt_is_pem(ca_cert->buf, ca_cert->len)) {
		err = mbedtls_x509_crt_parse(&tls->ca_chain, ca_cert->buf,
					     ca_cert->len);
	} else {
		err = mbedtls_x509_crt_parse_der_nocopy(&tls->ca_chain,
							ca_cert->buf,
							ca_cert->len);
	}

	if (err != 0) {
		NET_ERR("Failed to parse CA certificate, err: -0x%x", -err);
		return -EINVAL;
	}

	return 0;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */

	return -ENOTSUP;
}

static void tls_set_ca_chain(struct tls_context *tls)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_ssl_conf_ca_chain(&tls->config, &tls->ca_chain, NULL);
	mbedtls_ssl_conf_cert_profile(&tls->config,
				      &mbedtls_x509_crt_profile_default);
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */
}

static int tls_add_own_cert(struct tls_context *tls,
			    struct tls_credential *own_cert)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	int err;

	if (tls->options.cert_nocopy == ZSOCK_TLS_CERT_NOCOPY_NONE ||
	    crt_is_pem(own_cert->buf, own_cert->len)) {
		err = mbedtls_x509_crt_parse(&tls->own_cert,
					     own_cert->buf, own_cert->len);
	} else {
		err = mbedtls_x509_crt_parse_der_nocopy(&tls->own_cert,
							own_cert->buf,
							own_cert->len);
	}

	if (err != 0) {
		return -EINVAL;
	}

	return 0;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */

	return -ENOTSUP;
}

static int tls_set_own_cert(struct tls_context *tls)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	int err = mbedtls_ssl_conf_own_cert(&tls->config, &tls->own_cert,
					    &tls->priv_key);
	if (err != 0) {
		err = -ENOMEM;
	}

	return err;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */

	return -ENOTSUP;
}

static int tls_set_private_key(struct tls_context *tls,
			       struct tls_credential *priv_key)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	int err;

	err = mbedtls_pk_parse_key(&tls->priv_key, priv_key->buf,
				   priv_key->len, NULL, 0);
	if (err != 0) {
		return -EINVAL;
	}

	return 0;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */

	return -ENOTSUP;
}

#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C) || defined(MBEDTLS_SSL_HANDSHAKE_WITH_PSK_ENABLED)
/* On success "key_id" contains the PSA key ID that has been verified. */
static int tls_check_psa_key(struct tls_credential *cred, psa_key_id_t *key_id)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;
	int ret = -EINVAL;

	if (cred->len != sizeof(psa_key_id_t)) {
		NET_ERR("Bad PSA key id length (%zu) on tag %d", cred->len, cred->tag);
		return -EINVAL;
	}

	memcpy(key_id, cred->buf, cred->len);
	status = psa_get_key_attributes(*key_id, &attr);
	if (status != PSA_SUCCESS) {
		NET_ERR("Error %d reading attributes for PSA key %x (tag %d)",
			status, *key_id, cred->tag);
		goto exit;
	}

	if ((cred->type == TLS_CREDENTIAL_PRIVATE_KEY_PSA) &&
	    !PSA_KEY_TYPE_IS_KEY_PAIR(psa_get_key_type(&attr))) {
		NET_ERR("PSA key %x (tag %d) is not a key_pair", *key_id, cred->tag);
		goto exit;
	} else if (cred->type == TLS_CREDENTIAL_PSK_PSA) {
		if ((psa_get_key_type(&attr) != PSA_KEY_TYPE_DERIVE) ||
		    ((psa_get_key_usage_flags(&attr) & PSA_KEY_USAGE_DERIVE) == 0)) {
			NET_ERR("PSA key %x (tag %d) cannot derive keys", *key_id, cred->tag);
			goto exit;
		}
	}

	ret = 0;

exit:
	psa_reset_key_attributes(&attr);

	return ret;
}
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C || MBEDTLS_SSL_HANDSHAKE_WITH_PSK_ENABLED*/

static int tls_set_private_key_psa(struct tls_context *tls,
				   struct tls_credential *priv_key)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	psa_key_id_t key_id;
	mbedtls_svc_key_id_t svc_key_id;
	int err;

	if (tls_check_psa_key(priv_key, &key_id) != 0) {
		return -EINVAL;
	}

	/* The private key lives in PSA and is never exported - we only hold its
	 * key id. Wrap that id into an opaque PK context (mbedtls_pk_wrap_psa)
	 * so mbedTLS delegates every signature back to PSA instead of needing
	 * the raw key. mbedtls_pk_wrap_psa() takes an mbedtls_svc_key_id_t, so
	 * build one from the key id with owner 0 (the local/default owner).
	 */
	svc_key_id = mbedtls_svc_key_id_make(0, key_id);

	err = mbedtls_pk_wrap_psa(&tls->priv_key, svc_key_id);
	if (err != 0) {
		return -EINVAL;
	}

	return 0;
#else
	return -ENOTSUP;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */
}

static int tls_set_psk(struct tls_context *tls, struct tls_credential *psk,
		       struct tls_credential *psk_id)
{
#if defined(MBEDTLS_SSL_HANDSHAKE_WITH_PSK_ENABLED)
	/* Full validation is done in tls_check_credentials() when the tag list
	 * is set. Credentials may change afterwards, so guard against an
	 * incomplete pair here.
	 */
	if ((psk == NULL) || (psk_id == NULL)) {
		return -EINVAL;
	}

	if (psk->type == TLS_CREDENTIAL_PSK_PSA) {
		psa_key_id_t key_id;

		if (tls_check_psa_key(psk, &key_id) != 0) {
			return -EINVAL;
		}
		if (mbedtls_ssl_conf_psk_opaque(&tls->config, key_id,
						psk_id->buf, psk_id->len) != 0) {
			return -EINVAL;
		}
	} else {
		if (mbedtls_ssl_conf_psk(&tls->config, psk->buf, psk->len,
					 psk_id->buf, psk_id->len) != 0) {
			return -EINVAL;
		}
	}

	return 0;
#endif
	return -ENOTSUP;
}

static int tls_set_credential(struct tls_context *tls,
			      struct tls_credential *cred)
{
	switch (cred->type) {
	case TLS_CREDENTIAL_CA_CERTIFICATE:
		return tls_add_ca_certificate(tls, cred);

	case TLS_CREDENTIAL_PUBLIC_CERTIFICATE:
		return tls_add_own_cert(tls, cred);

	case TLS_CREDENTIAL_PRIVATE_KEY:
		return tls_set_private_key(tls, cred);
	break;

	case TLS_CREDENTIAL_PRIVATE_KEY_PSA:
		return tls_set_private_key_psa(tls, cred);
	break;

	case TLS_CREDENTIAL_PSK:
	case TLS_CREDENTIAL_PSK_PSA:
	case TLS_CREDENTIAL_PSK_ID:
		/* Nothing to do here. */
		break;

	default:
		return -EINVAL;
	}

	return 0;
}

static int tls_mbedtls_set_credentials(struct tls_context *tls)
{
	struct tls_credential *cred, *psk, *psk_id;
	sec_tag_t tag;
	int i, err = 0;
	bool tag_found, ca_cert_present = false, own_cert_present = false,
	     psk_set = false;

	credentials_lock();

	for (i = 0; i < tls->options.sec_tag_list.sec_tag_count; i++) {
		tag = tls->options.sec_tag_list.sec_tags[i];
		cred = NULL;
		tag_found = false;
		psk = NULL;
		psk_id = NULL;

		while ((cred = credential_next_get(tag, cred)) != NULL) {
			tag_found = true;

			err = tls_set_credential(tls, cred);
			if (err != 0) {
				goto exit;
			}

			if (cred->type == TLS_CREDENTIAL_CA_CERTIFICATE) {
				ca_cert_present = true;
			} else if (cred->type == TLS_CREDENTIAL_PUBLIC_CERTIFICATE) {
				own_cert_present = true;
			} else if ((cred->type == TLS_CREDENTIAL_PSK) ||
				   (cred->type == TLS_CREDENTIAL_PSK_PSA)) {
				psk = cred;
			} else if (cred->type == TLS_CREDENTIAL_PSK_ID) {
				psk_id = cred;
			}
		}

		if (!tag_found) {
			err = -ENOENT;
			goto exit;
		}

		if ((psk != NULL) || (psk_id != NULL)) {
			if (psk_set) {
				err = -EINVAL;
				goto exit;
			}
			err = tls_set_psk(tls, psk, psk_id);
			if (err != 0) {
				goto exit;
			}
			psk_set = true;
		}
	}

	if (ca_cert_present) {
		tls_set_ca_chain(tls);
	}
	if (own_cert_present) {
		err = tls_set_own_cert(tls);
		if (err != 0) {
			goto exit;
		}
	}

exit:
	credentials_unlock();

	return err;
}

/* The held length is at most one record payload. */
BUILD_ASSERT(MBEDTLS_SSL_OUT_CONTENT_LEN <= UINT16_MAX);

/**
 * @brief Forget the record that mbed TLS held after a TLS send.
 *
 * @param ctx TLS context.
 */
static void tls_tx_held_clear(struct tls_context *ctx)
{
	ctx->tx_held_len = 0U;
	ctx->tx_held_crc = 0U;
}

/**
 * @brief Remember the data of the record that mbed TLS holds after a TLS send
 *        stopped on WANT_WRITE.
 *
 * mbedtls_ssl_write() puts at most one record payload of the data in the
 * record, and on the next call it only flushes that record, whatever data that
 * call passes. So the next send must start with the same data.
 *
 * Only a WANT_WRITE of ssl_write_real() leaves a record of our data. A
 * handshake step that stops on WANT_WRITE has not reached the record write,
 * and a handshake ends only when its output is flushed, so the handshake must
 * be over after the call. ssl_write_real() only flushes when older output is
 * still held, but send_tls() passes its data only when mbed TLS holds no
 * output. So, when the handshake is over, a WANT_WRITE of a call with data
 * comes from the record of that data.
 *
 * mbedtls_ssl_is_handshake_over() is also true in the TLS 1.3
 * NewSessionTicket states. A client in these states only reads, and stops on
 * WANT_WRITE only for an alert. The held length is then wrong, because no
 * record of the data was written. When the alert is sent, the next call gets
 * the fatal error of the step: send_tls() and the poll data check then reset
 * the session, and recv_tls() drops the held record. A server writes its
 * tickets in these states, but this code sets no ticket write callback, so a
 * server does not send tickets.
 *
 * A handshake step can also flush the held record before the retry, for
 * example after a TLS 1.3 client with MBEDTLS_SSL_SESSION_TICKETS reads a
 * NewSessionTicket. tx_pending is then false, and send_tls() reports the held
 * length without a call to mbed TLS.
 *
 * DTLS does not use this state: a datagram is written all or nothing, and a
 * DTLS server has one session for each peer.
 *
 * @param ctx TLS context.
 * @param len Length of the data of the send call that stopped.
 */
static void tls_tx_held_set(struct tls_context *ctx, size_t len)
{
	mbedtls_ssl_context *ssl = &ctx->active_session->ssl;
	int max_payload;

	if (ctx->type != NET_SOCK_STREAM) {
		return;
	}

	/* A retry that stops again keeps the state of the first call. */
	if ((ctx->tx_held_len != 0U) || (len == 0U)) {
		return;
	}

	if (mbedtls_ssl_is_handshake_over(ssl) == 0) {
		return;
	}

	max_payload = mbedtls_ssl_get_max_out_record_payload(ssl);
	if (max_payload <= 0) {
		return;
	}

	ctx->tx_held_len = (uint16_t)MIN(len, (size_t)max_payload);
}

/**
 * @brief Keep the CRC of the held data when a TLS send returns without a count.
 *
 * Only the next send call needs the CRC. A blocking send that holds a record
 * and then completes the flush in the same call does not, so the CRC is
 * computed when the call returns with a record held, not when the record is
 * held.
 *
 * @param ctx      TLS context.
 * @param was_held A record was already held when the call started, so its CRC
 *                 is already kept.
 * @param buf      Data of the send call.
 */
static void tls_tx_held_keep_crc(struct tls_context *ctx, bool was_held, const void *buf)
{
	if (was_held || (ctx->tx_held_len == 0U)) {
		return;
	}

	ctx->tx_held_crc = crc32_ieee(buf, ctx->tx_held_len);
}

/**
 * @brief Test whether a TLS send starts with the data of the held record.
 *
 * A CRC-32 finds a caller that passes other data by mistake. It is not a
 * protection against a caller that wants to cheat the check: the caller is
 * the application itself.
 *
 * @param ctx TLS context with a held record.
 * @param buf Data of the new send call.
 * @param len Length of that data.
 *
 * @retval true The data starts with the held data.
 * @retval false The data is shorter or different.
 */
static bool tls_tx_held_matches(const struct tls_context *ctx, const void *buf, size_t len)
{
	if (len < ctx->tx_held_len) {
		return false;
	}

	return crc32_ieee(buf, ctx->tx_held_len) == ctx->tx_held_crc;
}

/**
 * @brief Test whether the held record already went out.
 *
 * A write of no data in send_tls() flushes the held record. A handshake step
 * also flushes the held output before it runs, for example when a TLS 1.3
 * client processes a NewSessionTicket in a read. The send must then not call
 * mbedtls_ssl_write() with its data: with no output held, it would write all of
 * that data in a new record, and the peer would get the held data two times.
 *
 * @param ctx TLS context.
 *
 * @retval true A record was held and mbed TLS holds no more output.
 * @retval false No record is held, or it is still held.
 */
static bool tls_tx_held_flushed(const struct tls_context *ctx)
{
	return (ctx->tx_held_len != 0U) && !ctx->tx_pending;
}

static int tls_mbedtls_reset_session(struct tls_context *context)
{
	int ret;

	/* A reset drops the held record and the output that is not sent. */
	tls_tx_held_clear(context);
	context->tx_pending = false;

	ret = mbedtls_ssl_session_reset(&context->active_session->ssl);
	if (ret != 0) {
		return ret;
	}

	context->active_session->handshake_timestamp = 0;

	k_sem_reset(&context->active_session->tls_established);

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	/* Server role: reset the address so that a new
	 *              client can connect w/o a need to reopen a socket
	 * Client role: keep peer addr so socket can continue to be used
	 *              even on handshake timeout
	 */
	if (context->options.role == MBEDTLS_SSL_IS_SERVER) {
		(void)memset(&context->active_session->dtls_peer_addr, 0,
			     sizeof(context->active_session->dtls_peer_addr));
		context->active_session->dtls_peer_addrlen = 0;
	}
#endif

	return 0;
}

/**
 * @brief Drop the held record with a session reset.
 *
 * After a TLS send with other data: the caller got no count for the held data
 * and now sends other data, so it does not count the held data as sent. If the
 * record went out, the peer would get data that the caller does not know about.
 *
 * After a fatal error of a TLS receive: the session cannot be used, and the
 * held length can be wrong (see tls_tx_held_set()).
 *
 * Reset the session, as after a fatal send error, so that the record is
 * dropped and the later calls fail.
 *
 * @param ctx TLS context with a held record.
 */
static void tls_tx_held_drop(struct tls_context *ctx)
{
	if (tls_mbedtls_reset_session(ctx) != 0) {
		ctx->error = ENOMEM;
	} else {
		ctx->error = ECONNABORTED;
	}
}

/* Run the handshake, waiting at most timeout. With unlocked_wait, the waits
 * release the socket lock, so close() and shutdown() from another thread are
 * not held up; the caller must then handle TLS_WAIT_CTX_RELEASED, after which
 * the context must not be touched, and TLS_WAIT_RX_SHUTDOWN.
 */
static int tls_mbedtls_handshake(struct tls_context *context,
				 k_timeout_t timeout, bool unlocked_wait)
{
	k_timepoint_t end;
	int ret;

	context->active_session->handshake_in_progress = true;

	end = sys_timepoint_calc(timeout);

	while ((ret = mbedtls_ssl_handshake(&context->active_session->ssl)) != 0) {
		if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
		    ret == MBEDTLS_ERR_SSL_WANT_WRITE ||
		    ret == MBEDTLS_ERR_SSL_ASYNC_IN_PROGRESS ||
		    ret == MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS) {
			int timeout_ms;

			/* Blocking timeout. */
			timeout = sys_timepoint_timeout(end);
			if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
				context->handshake_want = ret;
				ret = -EAGAIN;
				break;
			}

			/* Block. */
			timeout_ms = timeout_to_ms(&timeout);

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
			if (context->type == NET_SOCK_DGRAM) {
				if (context->options.role == MBEDTLS_SSL_IS_SERVER) {
					/* DTLS server may need to switch session. */
					int err = dtls_server_switch_session_on_rx(context);

					if (err == 0) {
						/* Switched the session, repeat the loop. */
						context->active_session->handshake_in_progress =
							true;
						continue;
					}
				}

				int timeout_dtls =
					dtls_get_remaining_timeout(context->active_session);

				if (timeout_dtls != SYS_FOREVER_MS) {
					if (timeout_ms == SYS_FOREVER_MS) {
						timeout_ms = timeout_dtls;
					} else {
						timeout_ms = MIN(timeout_dtls,
								 timeout_ms);
					}
				}
			}
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

			if (unlocked_wait) {
				ret = tls_wait_unlocked(context, timeout_ms, ret);
				if (ret == TLS_WAIT_CTX_RELEASED) {
					return ret;
				}
			} else {
				ret = wait_for_reason(context->sock, timeout_ms, ret);
			}

			if (ret != 0) {
				break;
			}

			continue;
		} else if (ret == MBEDTLS_ERR_SSL_HELLO_VERIFY_REQUIRED) {
			ret = tls_mbedtls_reset_session(context);
			if (ret == 0) {
				if (!K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
					continue;
				}

				ret = -EAGAIN;
				break;
			}
		} else if (ret == MBEDTLS_ERR_SSL_TIMEOUT) {
			/* MbedTLS API documentation requires session to
			 * be reset in this case
			 */
			ret = tls_mbedtls_reset_session(context);
			if (ret == 0) {
				NET_ERR("TLS handshake timeout");
				context->error = ETIMEDOUT;
				ret = -ETIMEDOUT;
				break;
			}
		} else {
			/* MbedTLS API documentation requires session to
			 * be reset in other error cases
			 */
			NET_ERR("TLS handshake error: -0x%x", -ret);
			ret = tls_mbedtls_reset_session(context);
			if (ret == 0) {
				context->error = ECONNABORTED;
				ret = -ECONNABORTED;
				break;
			}
		}

		/* Avoid constant loop if tls_mbedtls_reset_session fails */
		NET_ERR("TLS reset error: -0x%x", -ret);
		context->error = ECONNABORTED;
		ret = -ECONNABORTED;
		break;
	}

	if (ret == 0) {
		context->active_session->handshake_timestamp = k_uptime_get();
		k_sem_give(&context->active_session->tls_established);
	}

	context->active_session->handshake_in_progress = false;

	return ret;
}

/* Advance a handshake that accept() left to the socket calls, waiting at most
 * timeout and never past the handshake deadline. Return 0 once the handshake
 * is complete, -EAGAIN while it is still in progress, or a negative errno
 * value when it failed or timed out. A failed handshake and an expired
 * deadline are also latched in ctx->error, a failed wait on the underlying
 * socket is only returned.
 *
 * The application already holds the socket, so unlike connect() the wait
 * releases the socket lock, as the recv() data loop does.
 */
static int tls_deferred_handshake(struct tls_context *ctx, k_timeout_t timeout)
{
	k_timepoint_t end;
	int ret;

	end = sys_timepoint_calc(timeout);
	if (sys_timepoint_cmp(end, ctx->handshake_deadline) > 0) {
		end = ctx->handshake_deadline;
	}

	while (true) {
		if (ctx->error != 0) {
			return -ctx->error;
		}

		if (!ctx->handshake_deferred || is_handshake_complete(ctx->active_session)) {
			return 0;
		}

		ret = tls_mbedtls_handshake(ctx, K_NO_WAIT, false);
		if (ret == 0) {
			/* From now on the socket behaves like one accepted with
			 * the handshake done.
			 */
			ctx->handshake_deferred = false;
			return 0;
		}

		if (ret != -EAGAIN) {
			/* Failed, ctx->error is set. */
			return ret;
		}

		if (sys_timepoint_expired(ctx->handshake_deadline)) {
			NET_DBG("TLS handshake timeout");
			ctx->error = ETIMEDOUT;
			return -ETIMEDOUT;
		}

		timeout = sys_timepoint_timeout(end);
		if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
			return -EAGAIN;
		}

		ret = tls_wait_unlocked(ctx, timeout_to_ms(&timeout), ctx->handshake_want);
		if (ret == TLS_WAIT_CTX_RELEASED) {
			return -EINTR;
		}

		if (ret != 0) {
			return ret;
		}
	}
}

static int tls_mbedtls_session_init(struct tls_session_context *session_ctx,
				    struct tls_context *tls_ctx, bool is_server)
{
	int ret;

	ret = mbedtls_ssl_setup(&session_ctx->ssl, &tls_ctx->config);
	if (ret != 0) {
		/* According to Mbed TLS API documentation,
		 * mbedtls_ssl_setup can fail due to memory allocation failure
		 */
		return -ENOMEM;
	}

	if (tls_ctx->type == NET_SOCK_STREAM) {
		mbedtls_ssl_set_bio(&session_ctx->ssl, tls_ctx,
				    tls_tx, tls_rx, NULL);
		/* A new session holds no output. */
		tls_tx_held_clear(tls_ctx);
		tls_ctx->tx_pending = false;
	} else {
#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
		mbedtls_ssl_set_bio(&session_ctx->ssl, tls_ctx, dtls_tx,
				    is_server ? dtls_server_rx : dtls_client_rx,
				    NULL);

		/* DTLS requires timer callbacks to operate */
		mbedtls_ssl_set_timer_cb(&session_ctx->ssl,
					 &session_ctx->dtls_timing,
					 dtls_timing_set_delay,
					 dtls_timing_get_delay);

		dtls_server_init_session_timeout(session_ctx);

#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)
		if (tls_ctx->options.dtls_cid.enabled) {
			ret = mbedtls_ssl_set_cid(&session_ctx->ssl, MBEDTLS_SSL_CID_ENABLED,
						  tls_ctx->options.dtls_cid.cid,
						  tls_ctx->options.dtls_cid.cid_len);
			if (ret != 0) {
				return -EINVAL;
			}
		}
#endif /* CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID */
#else /* CONFIG_NET_SOCKETS_ENABLE_DTLS */
		return -ENOTSUP;
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */
	}

	return 0;
}

static int tls_mbedtls_init(struct tls_context *context, bool is_server)
{
	int role, type, ret;

	if ((is_server && !TLS_ROLE_SERVER_SUPPORTED) ||
	    (!is_server && !TLS_ROLE_CLIENT_SUPPORTED)) {
		NET_ERR("TLS %s role not supported", is_server ? "server" : "client");
		return -EOPNOTSUPP;
	}

	role = is_server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT;

	type = (context->type == NET_SOCK_STREAM) ?
		MBEDTLS_SSL_TRANSPORT_STREAM :
		MBEDTLS_SSL_TRANSPORT_DATAGRAM;

	ret = mbedtls_ssl_config_defaults(&context->config, role, type,
					  MBEDTLS_SSL_PRESET_DEFAULT);
	if (ret != 0) {
		/* According to Mbed TLS API documentation,
		 * mbedtls_ssl_config_defaults can fail due to memory
		 * allocation failure
		 */
		return -ENOMEM;
	}
	tls_set_max_frag_len(context, context->type);

	switch (context->tls_version) {
	case NET_IPPROTO_TLS_1_3:
		mbedtls_ssl_conf_min_tls_version(&context->config, MBEDTLS_SSL_VERSION_TLS1_3);
		break;
	case NET_IPPROTO_TLS_1_2:
	case NET_IPPROTO_DTLS_1_2:
		mbedtls_ssl_conf_min_tls_version(&context->config, MBEDTLS_SSL_VERSION_TLS1_2);
		break;
	case NET_IPPROTO_TLS_1_0:
	case NET_IPPROTO_TLS_1_1:
	case NET_IPPROTO_DTLS_1_0:
		/* Nothing to do */
		break;
	default:
		NET_ASSERT(false, "Unknown (D)TLS version, cannot specify minimum requirement");
		break;
	}

#if defined(MBEDTLS_SSL_RENEGOTIATION)
	mbedtls_ssl_conf_legacy_renegotiation(&context->config,
					   MBEDTLS_SSL_LEGACY_BREAK_HANDSHAKE);
	mbedtls_ssl_conf_renegotiation(&context->config,
				       MBEDTLS_SSL_RENEGOTIATION_ENABLED);
#endif

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	if (type == MBEDTLS_SSL_TRANSPORT_DATAGRAM) {
		mbedtls_ssl_conf_handshake_timeout(&context->config,
				context->options.dtls_handshake_timeout_min,
				context->options.dtls_handshake_timeout_max);

#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)
		if (context->options.dtls_cid.enabled) {
			ret = mbedtls_ssl_conf_cid(
					&context->config,
					context->options.dtls_cid.cid_len,
					MBEDTLS_SSL_UNEXPECTED_CID_IGNORE);
			if (ret != 0) {
				return -EINVAL;
			}
		}
#endif /* CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID */

#if defined(MBEDTLS_SSL_SRV_C)
		/* Configure cookie for DTLS server */
		if (role == MBEDTLS_SSL_IS_SERVER) {
			ret = mbedtls_ssl_cookie_setup(&context->cookie);
			if (ret != 0) {
				return -ENOMEM;
			}

			mbedtls_ssl_conf_dtls_cookies(&context->config,
						      mbedtls_ssl_cookie_write,
						      mbedtls_ssl_cookie_check,
						      &context->cookie);

			mbedtls_ssl_conf_read_timeout(
					&context->config,
					CONFIG_NET_SOCKETS_DTLS_TIMEOUT);
		}
#endif /* MBEDTLS_SSL_SRV_C */
	}
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

	/* If verification level was specified explicitly, set it. Otherwise,
	 * use Mbed TLS default values (required for client, none for server)
	 */
	if (context->options.verify_level != -1) {
		mbedtls_ssl_conf_authmode(&context->config,
					  context->options.verify_level);
	}

	ret = tls_mbedtls_set_credentials(context);
	if (ret != 0) {
		return ret;
	}

	if (context->options.ciphersuites[0] != 0) {
		/* Specific ciphersuites configured, so use them */
		NET_DBG("Using user-specified ciphersuites");
		mbedtls_ssl_conf_ciphersuites(&context->config,
					      context->options.ciphersuites);
	}

#if defined(CONFIG_MBEDTLS_SSL_ALPN)
	if (ALPN_MAX_PROTOCOLS && context->options.alpn_list[0] != NULL) {
		ret = mbedtls_ssl_conf_alpn_protocols(&context->config,
				context->options.alpn_list);
		if (ret != 0) {
			return -EINVAL;
		}
	}
#endif /* CONFIG_MBEDTLS_SSL_ALPN */

#if defined(MBEDTLS_SSL_CACHE_C) && defined(MBEDTLS_SSL_SRV_C)
	if (is_server && context->options.cache_enabled) {
		mbedtls_ssl_conf_session_cache(&context->config, &server_cache,
					       mbedtls_ssl_cache_get,
					       mbedtls_ssl_cache_set);
	}
#endif

#if defined(MBEDTLS_SSL_EARLY_DATA)
	mbedtls_ssl_conf_early_data(&context->config, MBEDTLS_SSL_EARLY_DATA_ENABLED);
#endif

#if defined(CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK)
	if (context->options.cert_verify.cb != NULL) {
		mbedtls_ssl_conf_verify(&context->config,
					context->options.cert_verify.cb,
					context->options.cert_verify.ctx);
	}
#endif /* CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK */

#if defined(CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK)
	if (context->options.trusted_ca.cb != NULL) {
		/* After the credentials, as it replaces any CA chain set there */
		mbedtls_ssl_conf_ca_cb(&context->config, context->options.trusted_ca.cb,
				       context->options.trusted_ca.ctx);
	}
#endif /* CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK */

	ret = tls_mbedtls_session_init(context->active_session, context, is_server);
	if (ret < 0) {
		return ret;
	}

	context->is_initialized = true;

	return 0;
}

static int tls_check_cert(struct tls_credential *cert)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_x509_crt cert_ctx;
	int err;

	mbedtls_x509_crt_init(&cert_ctx);

	if (crt_is_pem(cert->buf, cert->len)) {
		err = mbedtls_x509_crt_parse(&cert_ctx, cert->buf, cert->len);
	} else {
		/* For DER case, use the no copy version of the parsing function
		 * to avoid unnecessary heap allocations.
		 */
		err = mbedtls_x509_crt_parse_der_nocopy(&cert_ctx, cert->buf,
							cert->len);
	}

	if (err != 0) {
		NET_ERR("Failed to parse %s on tag %d, err: -0x%x",
			"certificate", cert->tag, -err);
		return -EINVAL;
	}

	mbedtls_x509_crt_free(&cert_ctx);

	return err;
#else
	NET_ERR("TLS with certificates disabled. "
		"Reconfigure mbed TLS to support certificate based key exchange.");

	return -ENOTSUP;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */
}

static int tls_check_priv_key(struct tls_credential *priv_key)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_pk_context key_ctx;
	int err;

	mbedtls_pk_init(&key_ctx);

	err = mbedtls_pk_parse_key(&key_ctx, priv_key->buf,
				   priv_key->len, NULL, 0);
	if (err != 0) {
		NET_ERR("Failed to parse %s on tag %d, err: -0x%x",
			"private key", priv_key->tag, -err);
		err = -EINVAL;
	}

	mbedtls_pk_free(&key_ctx);

	return err;
#else
	NET_ERR("TLS with certificates disabled. "
		"Reconfigure mbed TLS to support certificate based key exchange.");

	return -ENOTSUP;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */
}

static int tls_check_private_key_psa(struct tls_credential *priv_key)
{
#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	psa_key_id_t key_id;

	return tls_check_psa_key(priv_key, &key_id);
#else
	NET_ERR("TLS with certificates disabled. "
		"Reconfigure mbed TLS to support certificate based key exchange.");

	return -ENOTSUP;
#endif /* CONFIG_MBEDTLS_X509_CRT_PARSE_C */
}

static int tls_check_psk(struct tls_credential *cred)
{
#if defined(MBEDTLS_SSL_HANDSHAKE_WITH_PSK_ENABLED)
	switch (cred->type) {
	case TLS_CREDENTIAL_PSK:
		if ((cred->len == 0) || (cred->len > CONFIG_MBEDTLS_PSK_MAX_LEN)) {
			NET_ERR("Invalid PSK length (%zu) on tag %d", cred->len, cred->tag);
			return -EINVAL;
		}
		break;
	case TLS_CREDENTIAL_PSK_PSA: {
		psa_key_id_t key_id;

		return tls_check_psa_key(cred, &key_id);
	}
	default: /* TLS_CREDENTIAL_PSK_ID */
		if (cred->len == 0) {
			NET_ERR("PSK_ID is empty on tag %d", cred->tag);
			return -EINVAL;
		}
		break;
	}

	return 0;
#else
	NET_ERR("TLS with PSK disabled. "
		"Reconfigure mbed TLS to support PSK based key exchange.");

	return -ENOTSUP;
#endif
}

static int tls_check_credentials(const sec_tag_t *sec_tags, int sec_tag_count)
{
	int err = 0;
	bool valid_psk_config_found = false;

	credentials_lock();

	for (int i = 0; i < sec_tag_count; i++) {
		sec_tag_t tag = sec_tags[i];
		struct tls_credential *cred = NULL;
		bool tag_found = false;
		bool psk_found = false, psk_psa_found = false, psk_id_found = false;

		while ((cred = credential_next_get(tag, cred)) != NULL) {
			tag_found = true;

			switch (cred->type) {
			case TLS_CREDENTIAL_CA_CERTIFICATE:
				__fallthrough;
			case TLS_CREDENTIAL_PUBLIC_CERTIFICATE:
				err = tls_check_cert(cred);
				if (err != 0) {
					goto exit;
				}

				break;
			case TLS_CREDENTIAL_PRIVATE_KEY:
				err = tls_check_priv_key(cred);
				if (err != 0) {
					goto exit;
				}

				break;
			case TLS_CREDENTIAL_PRIVATE_KEY_PSA:
				err = tls_check_private_key_psa(cred);
				if (err != 0) {
					goto exit;
				}

				break;
			case TLS_CREDENTIAL_PSK:
			case TLS_CREDENTIAL_PSK_PSA:
			case TLS_CREDENTIAL_PSK_ID:
				if (valid_psk_config_found) {
					NET_ERR("Tag %d tried to override PSK/PSK_PSA/PSK_ID", tag);
					err = -EINVAL;
					goto exit;
				}
				err = tls_check_psk(cred);
				if (err != 0) {
					goto exit;
				}
				if (cred->type == TLS_CREDENTIAL_PSK) {
					psk_found = true;
				} else if (cred->type == TLS_CREDENTIAL_PSK_PSA) {
					psk_psa_found = true;
				} else {
					psk_id_found = true;
				}

				break;
			default:
				err = -EINVAL;
				goto exit;
			}
		}

		/* If no credential is found with such a tag, report an error. */
		if (!tag_found) {
			NET_ERR("No TLS credential found with tag %d", tag);
			err = -ENOENT;
			goto exit;
		}

		/* - PSK/PSA_PSK and PSK_ID must be provided using the same tag.
		 * - Only one between PSK and PSK_PSA can be defined for the same tag.
		 * - There cannot be more than one (PSK/PSK_PSA, PSK_ID) pair in the
		 *   provided tag list.
		 */
		if (psk_found && psk_psa_found) {
			NET_ERR("PSK and PSK_PSA both specified at tag %d", tag);
			err = -EINVAL;
			goto exit;
		}
		if ((psk_found || psk_psa_found) && psk_id_found) {
			valid_psk_config_found = true;
		} else if (psk_found || psk_psa_found || psk_id_found) {
			NET_ERR("Missing PSK or PSK_ID on tag %d", tag);
			err = -EINVAL;
			goto exit;
		}
	}

exit:
	credentials_unlock();

	return err;
}

static int tls_opt_sec_tag_list_set(struct tls_context *context,
				    const void *optval, net_socklen_t optlen)
{
	int sec_tag_cnt;
	int ret;

	if (!optval) {
		return -EINVAL;
	}

	if (optlen % sizeof(sec_tag_t) != 0) {
		return -EINVAL;
	}

	sec_tag_cnt = optlen / sizeof(sec_tag_t);
	if (sec_tag_cnt >
		ARRAY_SIZE(context->options.sec_tag_list.sec_tags)) {
		return -EINVAL;
	}

	ret = tls_check_credentials((const sec_tag_t *)optval, sec_tag_cnt);
	if (ret < 0) {
		return ret;
	}

	memcpy(context->options.sec_tag_list.sec_tags, optval, optlen);
	context->options.sec_tag_list.sec_tag_count = sec_tag_cnt;

	return 0;
}

static int sock_opt_protocol_get(struct tls_context *context,
				 void *optval, net_socklen_t *optlen)
{
	int protocol = (int)context->tls_version;

	if (*optlen != sizeof(protocol)) {
		return -EINVAL;
	}

	*(int *)optval = protocol;

	return 0;
}

static int tls_opt_sec_tag_list_get(struct tls_context *context,
				    void *optval, net_socklen_t *optlen)
{
	int len;

	if (*optlen % sizeof(sec_tag_t) != 0 || *optlen == 0) {
		return -EINVAL;
	}

	len = MIN(context->options.sec_tag_list.sec_tag_count *
		  sizeof(sec_tag_t), *optlen);

	memcpy(optval, context->options.sec_tag_list.sec_tags, len);
	*optlen = len;

	return 0;
}

static int tls_opt_hostname_set(struct tls_context *context,
				const void *optval, net_socklen_t optlen)
{
	ARG_UNUSED(optlen);

#if defined(CONFIG_MBEDTLS_X509_CRT_PARSE_C)
	if (mbedtls_ssl_set_hostname(&context->active_session->ssl, optval) != 0) {
		return -EINVAL;
	}
#else
	return -ENOPROTOOPT;
#endif

	context->options.is_hostname_set = true;

	return 0;
}

static int tls_opt_ciphersuite_list_set(struct tls_context *context,
					const void *optval, net_socklen_t optlen)
{
	int cipher_cnt;

	if (!optval) {
		return -EINVAL;
	}

	if (optlen % sizeof(int) != 0) {
		return -EINVAL;
	}

	cipher_cnt = optlen / sizeof(int);

	/* + 1 for 0-termination. */
	if (cipher_cnt + 1 > ARRAY_SIZE(context->options.ciphersuites)) {
		return -EINVAL;
	}

	memcpy(context->options.ciphersuites, optval, optlen);
	context->options.ciphersuites[cipher_cnt] = 0;

	mbedtls_ssl_conf_ciphersuites(&context->config,
				      context->options.ciphersuites);
	return 0;
}

static int tls_opt_ciphersuite_list_get(struct tls_context *context,
					void *optval, net_socklen_t *optlen)
{
	const int *selected_ciphers;
	int cipher_cnt, i = 0;
	int *ciphers = optval;

	if (*optlen % sizeof(int) != 0 || *optlen == 0) {
		return -EINVAL;
	}

	if (context->options.ciphersuites[0] == 0) {
		/* No specific ciphersuites configured, return all available. */
		selected_ciphers = mbedtls_ssl_list_ciphersuites();
	} else {
		selected_ciphers = context->options.ciphersuites;
	}

	cipher_cnt = *optlen / sizeof(int);
	while (selected_ciphers[i] != 0) {
		ciphers[i] = selected_ciphers[i];

		if (++i == cipher_cnt) {
			break;
		}
	}

	*optlen = i * sizeof(int);

	return 0;
}

static struct tls_session_context *get_latest_session(struct tls_context *context)
{
	struct tls_session_context *session_ctx = NULL;
	struct tls_session_context *latest_session_ctx = NULL;

	SYS_SLIST_FOR_EACH_CONTAINER(&context->sessions, session_ctx, node) {
		if ((latest_session_ctx == NULL) ||
		    (session_ctx->handshake_timestamp >
		     latest_session_ctx->handshake_timestamp)) {
			latest_session_ctx = session_ctx;
		}
	}

	return latest_session_ctx;
}

static int tls_opt_ciphersuite_used_get(struct tls_context *context,
					void *optval, net_socklen_t *optlen)
{
	struct tls_session_context *session_ctx;
	const char *ciph;

	if (*optlen != sizeof(int)) {
		return -EINVAL;
	}

	session_ctx = get_latest_session(context);
	if (session_ctx == NULL) {
		return -ENOTCONN;
	}

	ciph = mbedtls_ssl_get_ciphersuite(&session_ctx->ssl);
	if (ciph == NULL) {
		return -ENOTCONN;
	}

	*(int *)optval = mbedtls_ssl_get_ciphersuite_id(ciph);

	return 0;
}

static int tls_opt_alpn_list_set(struct tls_context *context,
				 const void *optval, net_socklen_t optlen)
{
	int alpn_cnt;

	if (!ALPN_MAX_PROTOCOLS) {
		return -EINVAL;
	}

	if (!optval) {
		return -EINVAL;
	}

	if (optlen % sizeof(const char *) != 0) {
		return -EINVAL;
	}

	alpn_cnt = optlen / sizeof(const char *);
	/* + 1 for NULL-termination. */
	if (alpn_cnt + 1 > ARRAY_SIZE(context->options.alpn_list)) {
		return -EINVAL;
	}

	memcpy(context->options.alpn_list, optval, optlen);
	context->options.alpn_list[alpn_cnt] = NULL;

	return 0;
}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
static int tls_opt_dtls_handshake_timeout_get(struct tls_context *context,
					      void *optval, net_socklen_t *optlen,
					      bool is_max)
{
	uint32_t *val = (uint32_t *)optval;

	if (sizeof(uint32_t) != *optlen) {
		return -EINVAL;
	}

	if (is_max) {
		*val = context->options.dtls_handshake_timeout_max;
	} else {
		*val = context->options.dtls_handshake_timeout_min;
	}

	return 0;
}

static int tls_opt_dtls_handshake_timeout_set(struct tls_context *context,
					      const void *optval,
					      net_socklen_t optlen, bool is_max)
{
	uint32_t *val = (uint32_t *)optval;

	if (!optval) {
		return -EINVAL;
	}

	if (sizeof(uint32_t) != optlen) {
		return -EINVAL;
	}

	/* If Mbed TLS context not inited, it will
	 * use these values upon init.
	 */
	if (is_max) {
		context->options.dtls_handshake_timeout_max = *val;
	} else {
		context->options.dtls_handshake_timeout_min = *val;
	}

	/* If Mbed TLS context already inited, we need to
	 * update Mbed TLS config for it to take effect
	 */
	mbedtls_ssl_conf_handshake_timeout(&context->config,
			context->options.dtls_handshake_timeout_min,
			context->options.dtls_handshake_timeout_max);

	return 0;
}

static int tls_opt_dtls_connection_id_set(struct tls_context *context,
					  const void *optval, net_socklen_t optlen)
{
#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)
	int value;

	if (optlen > 0 && optval == NULL) {
		return -EINVAL;
	}

	if (optlen != sizeof(int)) {
		return -EINVAL;
	}

	value = *((int *)optval);

	switch (value) {
	case ZSOCK_TLS_DTLS_CID_DISABLED:
		context->options.dtls_cid.enabled = false;
		context->options.dtls_cid.cid_len = 0;
		break;
	case ZSOCK_TLS_DTLS_CID_SUPPORTED:
		context->options.dtls_cid.enabled = true;
		context->options.dtls_cid.cid_len = 0;
		break;
	case ZSOCK_TLS_DTLS_CID_ENABLED:
		context->options.dtls_cid.enabled = true;
		if (context->options.dtls_cid.cid_len == 0) {
			/* generate random self cid */
#if defined(CONFIG_CSPRNG_ENABLED)
			sys_csrand_get(context->options.dtls_cid.cid,
				       MBEDTLS_SSL_CID_OUT_LEN_MAX);
#else
			sys_rand_get(context->options.dtls_cid.cid,
				     MBEDTLS_SSL_CID_OUT_LEN_MAX);
#endif
			context->options.dtls_cid.cid_len = MBEDTLS_SSL_CID_OUT_LEN_MAX;
		}
		break;
	default:
		return -EINVAL;
	}

	return 0;
#else
	return -ENOPROTOOPT;
#endif /* CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID */
}

static int tls_opt_dtls_connection_id_value_set(struct tls_context *context,
						const void *optval,
						net_socklen_t optlen)
{
#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)
	if (optlen > 0 && optval == NULL) {
		return -EINVAL;
	}

	if (optlen > MBEDTLS_SSL_CID_IN_LEN_MAX) {
		return -EINVAL;
	}

	context->options.dtls_cid.cid_len = optlen;
	memcpy(context->options.dtls_cid.cid, optval, optlen);

	return 0;
#else
	return -ENOPROTOOPT;
#endif /* CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID */
}

static int tls_opt_dtls_connection_id_value_get(struct tls_context *context,
						void *optval, net_socklen_t *optlen)
{
#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)

	if (*optlen < context->options.dtls_cid.cid_len) {
		return -EINVAL;
	}

	*optlen = context->options.dtls_cid.cid_len;
	memcpy(optval, context->options.dtls_cid.cid, *optlen);

	return 0;
#else
	return -ENOPROTOOPT;
#endif
}

static int tls_opt_dtls_peer_connection_id_value_get(struct tls_context *context,
						     void *optval,
						     net_socklen_t *optlen)
{
#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)
	struct tls_session_context *session_ctx;
	int enabled = false;
	int ret;
	size_t optlen_local;

	if (!context->is_initialized) {
		return -ENOTCONN;
	}

	session_ctx = get_latest_session(context);
	if (session_ctx == NULL) {
		return -ENOTCONN;
	}

	if (*optlen < MBEDTLS_SSL_CID_OUT_LEN_MAX) {
		return -EINVAL;
	}

	ret = mbedtls_ssl_get_peer_cid(&session_ctx->ssl, &enabled, optval, &optlen_local);
	if (enabled) {
		*optlen = optlen_local;
	} else {
		*optlen = 0;
	}
	return ret;
#else
	return -ENOPROTOOPT;
#endif
}

static int tls_opt_dtls_connection_id_status_get(struct tls_context *context,
					  void *optval, net_socklen_t *optlen)
{
#if defined(CONFIG_MBEDTLS_SSL_DTLS_CONNECTION_ID)
	struct tls_session_context *session_ctx;
	struct tls_dtls_cid cid;
	int ret;
	int val;
	int enabled;
	bool have_self_cid;
	bool have_peer_cid;

	if (sizeof(int) != *optlen) {
		return -EINVAL;
	}

	if (!context->is_initialized) {
		return -ENOTCONN;
	}

	session_ctx = get_latest_session(context);
	if (session_ctx == NULL) {
		return -ENOTCONN;
	}

	ret = mbedtls_ssl_get_peer_cid(&session_ctx->ssl, &enabled,
				       cid.cid, &cid.cid_len);
	if (ret) {
		/* Handshake is not complete */
		return -EAGAIN;
	}

	cid.enabled = (enabled == MBEDTLS_SSL_CID_ENABLED);
	have_self_cid = (context->options.dtls_cid.cid_len != 0);
	have_peer_cid = (cid.cid_len != 0);

	if (!context->options.dtls_cid.enabled) {
		val = ZSOCK_TLS_DTLS_CID_STATUS_DISABLED;
	} else if (have_self_cid && have_peer_cid) {
		val = ZSOCK_TLS_DTLS_CID_STATUS_BIDIRECTIONAL;
	} else if (have_self_cid) {
		val = ZSOCK_TLS_DTLS_CID_STATUS_DOWNLINK;
	} else if (have_peer_cid) {
		val = ZSOCK_TLS_DTLS_CID_STATUS_UPLINK;
	} else {
		val = ZSOCK_TLS_DTLS_CID_STATUS_DISABLED;
	}

	*((int *)optval) = val;
	return 0;
#else
	return -ENOPROTOOPT;
#endif
}

static int tls_opt_dtls_handshake_on_connect_set(struct tls_context *context,
						 const void *optval,
						 net_socklen_t optlen)
{
	int *val = (int *)optval;

	if (!optval) {
		return -EINVAL;
	}

	if (sizeof(int) != optlen) {
		return -EINVAL;
	}

	context->options.dtls_handshake_on_connect = (bool)*val;

	return 0;
}

static int tls_opt_dtls_handshake_on_connect_get(struct tls_context *context,
						 void *optval,
						 net_socklen_t *optlen)
{
	if (*optlen != sizeof(int)) {
		return -EINVAL;
	}

	*(int *)optval = context->options.dtls_handshake_on_connect;

	return 0;
}
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

static int tls_opt_handshake_on_accept_set(struct tls_context *context, const void *optval,
					   net_socklen_t optlen)
{
	if (optval == NULL || optlen != sizeof(int)) {
		return -EINVAL;
	}

	if (context->type != NET_SOCK_STREAM) {
		return -ENOPROTOOPT;
	}

	context->options.handshake_on_accept = *(const int *)optval != 0;

	return 0;
}

static int tls_opt_handshake_on_accept_get(struct tls_context *context, void *optval,
					   net_socklen_t *optlen)
{
	if (*optlen != sizeof(int)) {
		return -EINVAL;
	}

	if (context->type != NET_SOCK_STREAM) {
		return -ENOPROTOOPT;
	}

	*(int *)optval = context->options.handshake_on_accept ? 1 : 0;

	return 0;
}

static int tls_opt_alpn_list_get(struct tls_context *context,
				 void *optval, net_socklen_t *optlen)
{
	const char **alpn_list = context->options.alpn_list;
	int alpn_cnt, i = 0;
	const char **ret_list = optval;

	if (!ALPN_MAX_PROTOCOLS) {
		return -EINVAL;
	}

	if (*optlen % sizeof(const char *) != 0 || *optlen == 0) {
		return -EINVAL;
	}

	alpn_cnt = *optlen / sizeof(const char *);
	while (alpn_list[i] != NULL) {
		ret_list[i] = alpn_list[i];

		if (++i == alpn_cnt) {
			break;
		}
	}

	*optlen = i * sizeof(const char *);

	return 0;
}

static int tls_opt_session_cache_set(struct tls_context *context,
				     const void *optval, net_socklen_t optlen)
{
	int *val = (int *)optval;

	if (!optval) {
		return -EINVAL;
	}

	if (sizeof(int) != optlen) {
		return -EINVAL;
	}

	context->options.cache_enabled = (*val == ZSOCK_TLS_SESSION_CACHE_ENABLED);

	return 0;
}

static int tls_opt_session_cache_get(struct tls_context *context,
				     void *optval, net_socklen_t *optlen)
{
	int cache_enabled = context->options.cache_enabled ?
			    ZSOCK_TLS_SESSION_CACHE_ENABLED :
			    ZSOCK_TLS_SESSION_CACHE_DISABLED;

	if (*optlen != sizeof(cache_enabled)) {
		return -EINVAL;
	}

	*(int *)optval = cache_enabled;

	return 0;
}

static int tls_opt_cert_verify_result_get(struct tls_context *context,
					  void *optval, net_socklen_t *optlen)
{
	struct tls_session_context *session_ctx;

	if (*optlen != sizeof(uint32_t)) {
		return -EINVAL;
	}

	session_ctx = get_latest_session(context);
	if (session_ctx == NULL) {
		return -ENOTCONN;
	}

	*(uint32_t *)optval = mbedtls_ssl_get_verify_result(&session_ctx->ssl);

	return 0;
}

static int tls_opt_session_cache_purge_set(struct tls_context *context,
					   const void *optval, net_socklen_t optlen)
{
	ARG_UNUSED(context);
	ARG_UNUSED(optval);
	ARG_UNUSED(optlen);

	tls_session_purge();

	return 0;
}

static int tls_opt_peer_verify_set(struct tls_context *context,
				   const void *optval, net_socklen_t optlen)
{
	int *peer_verify;

	if (!optval) {
		return -EINVAL;
	}

	if (optlen != sizeof(int)) {
		return -EINVAL;
	}

	peer_verify = (int *)optval;

	if (*peer_verify != MBEDTLS_SSL_VERIFY_NONE &&
	    *peer_verify != MBEDTLS_SSL_VERIFY_OPTIONAL &&
	    *peer_verify != MBEDTLS_SSL_VERIFY_REQUIRED) {
		return -EINVAL;
	}

	context->options.verify_level = *peer_verify;

	return 0;
}

static int tls_opt_cert_nocopy_set(struct tls_context *context,
				   const void *optval, net_socklen_t optlen)
{
	int *cert_nocopy;

	if (!optval) {
		return -EINVAL;
	}

	if (optlen != sizeof(int)) {
		return -EINVAL;
	}

	cert_nocopy = (int *)optval;

	if (*cert_nocopy != ZSOCK_TLS_CERT_NOCOPY_NONE &&
	    *cert_nocopy != ZSOCK_TLS_CERT_NOCOPY_OPTIONAL) {
		return -EINVAL;
	}

	context->options.cert_nocopy = *cert_nocopy;

	return 0;
}

#if defined(CONFIG_NET_SOCKETS_TLS_SET_MAX_FRAGMENT_LENGTH)
static int tls_opt_mfl_set(struct tls_context *context,
			   const void *optval, net_socklen_t optlen)
{
	const int *mfl;

	if (optval == NULL) {
		return -EINVAL;
	}

	if (optlen != sizeof(int)) {
		return -EINVAL;
	}

	mfl = (const int *)optval;
	if (*mfl < ZSOCK_TLS_MFL_DEFAULT || *mfl > ZSOCK_TLS_MFL_4096) {
		return -EINVAL;
	}

	context->options.mfl_code = (int8_t)*mfl;

	return 0;
}
#endif /* CONFIG_NET_SOCKETS_TLS_SET_MAX_FRAGMENT_LENGTH */

static int tls_opt_dtls_role_set(struct tls_context *context,
				 const void *optval, net_socklen_t optlen)
{
	int *role;

	if (!optval) {
		return -EINVAL;
	}

	if (optlen != sizeof(int)) {
		return -EINVAL;
	}

	role = (int *)optval;
	if (*role != MBEDTLS_SSL_IS_CLIENT &&
	    *role != MBEDTLS_SSL_IS_SERVER) {
		return -EINVAL;
	}

	if ((*role == MBEDTLS_SSL_IS_SERVER && !TLS_ROLE_SERVER_SUPPORTED) ||
	    (*role == MBEDTLS_SSL_IS_CLIENT && !TLS_ROLE_CLIENT_SUPPORTED)) {
		return -EOPNOTSUPP;
	}

	context->options.role = *role;

	return 0;
}

#if defined(CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK)
static int tls_opt_cert_verify_callback_set(struct tls_context *context,
					    const void *optval,
					    net_socklen_t optlen)
{
	struct zsock_tls_cert_verify_cb *cert_verify;

	if (!optval) {
		return -EINVAL;
	}

	if (optlen != sizeof(struct zsock_tls_cert_verify_cb)) {
		return -EINVAL;
	}

	cert_verify = (struct zsock_tls_cert_verify_cb *)optval;
	if (cert_verify->cb == NULL) {
		return -EINVAL;
	}

	context->options.cert_verify = *cert_verify;

	return 0;
}
#else /* CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK */
static int tls_opt_cert_verify_callback_set(struct tls_context *context,
					    const void *optval,
					    net_socklen_t optlen)
{
	NET_ERR("TLS_CERT_VERIFY_CALLBACK option requires "
		"CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK enabled");

	return -ENOPROTOOPT;
}
#endif /* CONFIG_NET_SOCKETS_TLS_CERT_VERIFY_CALLBACK */

#if defined(CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK)
static int tls_opt_trusted_ca_callback_set(struct tls_context *context, const void *optval,
					   net_socklen_t optlen)
{
	struct zsock_tls_trusted_ca_cb *trusted_ca;

	if (optval == NULL) {
		return -EINVAL;
	}

	if (optlen != sizeof(struct zsock_tls_trusted_ca_cb)) {
		return -EINVAL;
	}

	trusted_ca = (struct zsock_tls_trusted_ca_cb *)optval;
	if (trusted_ca->cb == NULL) {
		return -EINVAL;
	}

	context->options.trusted_ca = *trusted_ca;

	return 0;
}
#else /* CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK */
static int tls_opt_trusted_ca_callback_set(struct tls_context *context, const void *optval,
					   net_socklen_t optlen)
{
	NET_ERR("TLS_TRUSTED_CA_CALLBACK option requires "
		"CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK enabled");

	return -ENOPROTOOPT;
}
#endif /* CONFIG_NET_SOCKETS_TLS_TRUSTED_CA_CALLBACK */

static int protocol_check(int family, int type, int *proto)
{
	if (family != NET_AF_INET && family != NET_AF_INET6) {
		return -EAFNOSUPPORT;
	}

	if (*proto >= NET_IPPROTO_TLS_1_0 && *proto <= NET_IPPROTO_TLS_1_3) {
		if (type != NET_SOCK_STREAM) {
			return -EPROTOTYPE;
		}

		*proto = NET_IPPROTO_TCP;
	} else if (*proto >= NET_IPPROTO_DTLS_1_0 && *proto <= NET_IPPROTO_DTLS_1_2) {
		if (!IS_ENABLED(CONFIG_NET_SOCKETS_ENABLE_DTLS)) {
			return -EPROTONOSUPPORT;
		}

		if (type != NET_SOCK_DGRAM) {
			return -EPROTOTYPE;
		}

		*proto = NET_IPPROTO_UDP;
	} else {
		return -EPROTONOSUPPORT;
	}

	return 0;
}

static int ztls_socket(int family, int type, int proto)
{
	enum net_ip_protocol_secure tls_proto = proto;
	int fd = zvfs_reserve_fd();
	int sock = -1;
	int ret;
	struct tls_context *ctx;

	if (fd < 0) {
		return -1;
	}

	ret = protocol_check(family, type, &proto);
	if (ret < 0) {
		errno = -ret;
		goto free_fd;
	}

	ctx = tls_alloc();
	if (ctx == NULL) {
		errno = ENOMEM;
		goto free_fd;
	}

	sock = zsock_socket(family, type, proto);
	if (sock < 0) {
		goto release_tls;
	}

	/* The TLS socket has no error queue, and its poll() expects one event
	 * from the underlying socket. Connections it accepts inherit this.
	 */
	zsock_errqueue_exclude(sock);

	ctx->tls_version = tls_proto;
	ctx->type = (proto == NET_IPPROTO_TCP) ? NET_SOCK_STREAM : NET_SOCK_DGRAM;
	ctx->sock = sock;

	zvfs_finalize_typed_fd(fd, ctx, (const struct fd_op_vtable *)&tls_sock_fd_op_vtable,
			    ZVFS_MODE_IFSOCK);

	return fd;

release_tls:
	(void)tls_release(ctx);

free_fd:
	zvfs_free_fd(fd);

	return -1;
}

int ztls_close_ctx(struct tls_context *ctx, int sock)
{
	struct tls_session_context *session_ctx = NULL;
	int ret, err = 0;

	/* Try to send close notification. */
	ctx->flags = 0;

	SYS_SLIST_FOR_EACH_CONTAINER(&ctx->sessions, session_ctx, node) {
		(void)mbedtls_ssl_close_notify(&session_ctx->ssl);
	}

	err = tls_release(ctx);
	ret = zsock_close(ctx->sock);

	if (ret == 0) {
		(void)sock_obj_core_dealloc(sock);
	}

	/* In case close fails, we propagate errno value set by close.
	 * In case close succeeds, but tls_release fails, set errno
	 * according to tls_release return value.
	 */
	if (ret == 0 && err < 0) {
		errno = -err;
		ret = -1;
	}

	return ret;
}

int ztls_connect_ctx(struct tls_context *ctx, const struct net_sockaddr *addr,
		     net_socklen_t addrlen)
{
	int ret;
	int sock_flags;
	bool is_non_block;
	bool handshake = ctx->type == NET_SOCK_STREAM;

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	handshake = handshake ||
		    (ctx->type == NET_SOCK_DGRAM && ctx->options.dtls_handshake_on_connect);
#endif

	/* Fail before connecting the underlying socket if the handshake cannot succeed */
	if (handshake && !TLS_ROLE_CLIENT_SUPPORTED) {
		errno = EOPNOTSUPP;
		return -1;
	}

	sock_flags = zsock_fcntl(ctx->sock, ZVFS_F_GETFL, 0);
	if (sock_flags < 0) {
		return -EIO;
	}

	is_non_block = sock_flags & ZVFS_O_NONBLOCK;
	if (is_non_block) {
		(void)zsock_fcntl(ctx->sock, ZVFS_F_SETFL,
				  sock_flags & ~ZVFS_O_NONBLOCK);
	}

	ret = zsock_connect(ctx->sock, addr, addrlen);
	if (ret < 0) {
		return ret;
	}

	if (is_non_block) {
		(void)zsock_fcntl(ctx->sock, ZVFS_F_SETFL, sock_flags);
	}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	if (ctx->type == NET_SOCK_DGRAM) {
		dtls_peer_address_set(ctx->active_session, addr, addrlen);
	}
#endif

	if (handshake) {
		ret = tls_mbedtls_init(ctx, false);
		if (ret < 0) {
			goto error;
		}

		/* Do not use any socket flags during the handshake. */
		ctx->flags = 0;

		tls_session_restore(ctx, addr, addrlen);

		/* TODO For simplicity, TLS handshake blocks the socket
		 * even for non-blocking socket.
		 */
		ret = tls_mbedtls_handshake(
			ctx, K_MSEC(CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT), false);
		if (ret < 0) {
			if ((ret == -EAGAIN) && !is_non_block) {
				ret = -ETIMEDOUT;
			}

			goto error;
		}

		/* TLS 1.3 tickets arrive after the handshake. */
		if (mbedtls_ssl_get_version_number(&ctx->active_session->ssl) !=
		    MBEDTLS_SSL_VERSION_TLS1_3) {
			tls_session_store(ctx, addr, addrlen);
		}
	}

	return 0;

error:
	errno = -ret;
	return -1;
}

int ztls_accept_ctx(struct tls_context *parent, struct net_sockaddr *addr,
		    net_socklen_t *addrlen)
{
	struct tls_context *child = NULL;
	struct tls_unlock_state state;
	int ret, err, fd, sock;

	if (!TLS_ROLE_SERVER_SUPPORTED) {
		errno = EOPNOTSUPP;
		return -1;
	}

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		return -1;
	}


	tls_unlock(parent, &state);
	sock = zsock_accept(state.sock, addr, addrlen);

	if (tls_relock(parent, &state)) {
		ret = -EINTR;
		goto error;
	}

	if (sock < 0) {
		ret = -errno;
		goto error;
	}

	child = tls_clone(parent);
	if (child == NULL) {
		ret = -ENOMEM;
		goto error;
	}

	zvfs_finalize_typed_fd(fd, child, (const struct fd_op_vtable *)&tls_sock_fd_op_vtable,
			    ZVFS_MODE_IFSOCK);

	child->sock = sock;

	ret = tls_mbedtls_init(child, true);
	if (ret < 0) {
		goto error;
	}

	/* Do not use any socket flags during the handshake. */
	child->flags = 0;

	if (!child->options.handshake_on_accept) {
		/* The handshake advances in recv(), send() and poll(). */
		child->handshake_deferred = true;
		child->accept_deferred = true;
		/* A server handshake starts by reading the ClientHello. */
		child->handshake_want = MBEDTLS_ERR_SSL_WANT_READ;
		child->handshake_deadline =
			sys_timepoint_calc(K_MSEC(CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT));

		return fd;
	}

	/* TODO For simplicity, TLS handshake blocks the socket even for
	 * non-blocking socket, unless TLS_HANDSHAKE_ON_ACCEPT is cleared.
	 */
	ret = tls_mbedtls_handshake(
		child, K_MSEC(CONFIG_NET_SOCKETS_TLS_CONNECT_TIMEOUT), false);
	if (ret < 0) {
		if ((ret == -EAGAIN) && is_blocking(parent->sock, 0)) {
			ret = -ETIMEDOUT;
		}

		goto error;
	}

	return fd;

error:
	if (child != NULL) {
		err = tls_release(child);
		__ASSERT(err == 0, "TLS context release failed");
	}

	if (sock >= 0) {
		err = zsock_close(sock);
		__ASSERT(err == 0, "Child socket close failed");
	}

	zvfs_free_fd(fd);

	errno = -ret;
	return -1;
}

/* A blocking call waits until end at the latest. The caller computes end, so
 * that all the records that one sendmsg() call writes share one send timeout,
 * as on a TCP socket. A non-blocking call does not wait and ignores end.
 */
static ssize_t send_tls(struct tls_context *ctx, const void *buf, size_t len, int flags,
			k_timepoint_t end)
{
	const bool is_block = is_blocking(ctx->sock, flags);
	k_timeout_t timeout;
	bool was_held;
	int ret;

	if (ctx->error != 0) {
		errno = ctx->error;
		return -1;
	}

	if (ctx->active_session->session_closed) {
		errno = ECONNABORTED;
		return -1;
	}

	if ((ctx->tx_held_len != 0U) && (len == 0U)) {
		/* A send of no data cannot report the held data as sent.
		 * Keep the state for the real retry, which reports it.
		 */
		return 0;
	}

	if ((ctx->tx_held_len != 0U) && !tls_tx_held_matches(ctx, buf, len)) {
		NET_DBG("TLS send does not start with the held data, session reset");
		tls_tx_held_drop(ctx);
		errno = EINVAL;
		return -1;
	}

	was_held = (ctx->tx_held_len != 0U);

	if (!is_block) {
		timeout = K_NO_WAIT;
	} else {
		timeout = sys_timepoint_timeout(end);
	}

	if (ctx->handshake_deferred) {
		ret = tls_deferred_handshake(ctx, timeout);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}
	}

	do {
		mbedtls_ssl_context *ssl = &ctx->active_session->ssl;

		if (tls_tx_held_flushed(ctx)) {
			/* Only the held data went out: the caller sends
			 * the rest of its data in the next call.
			 */
			ret = ctx->tx_held_len;
			tls_tx_held_clear(ctx);
			return ret;
		}

		if (ctx->tx_pending) {
			/* Flush the held output with a write of no data, then
			 * the next turn reports the held record or writes the
			 * data. A write of the data would only flush output
			 * that is not a record of this data (an alert, or the
			 * empty record of a zero-length send) and report the
			 * data as sent. If a handshake step runs in the call
			 * (a TLS 1.3 NewSessionTicket that a read did not
			 * process yet), it flushes the held output before the
			 * record write, and a write of the data would also put
			 * the held data in a second record. Here that record
			 * is empty.
			 */
			ret = mbedtls_ssl_write(ssl, buf, 0);
			if (ret >= 0) {
				if (!ctx->tx_pending) {
					if (len == 0U) {
						/* Nothing more to write. */
						return 0;
					}

					continue;
				}

				/* tls_tx() took no data without an error. */
				ret = MBEDTLS_ERR_SSL_WANT_WRITE;
			}
		} else {
			ret = mbedtls_ssl_write(ssl, buf, len);
			if (ret >= 0) {
				return ret;
			}

			if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
				tls_tx_held_set(ctx, len);
			}
		}

		if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
		    ret == MBEDTLS_ERR_SSL_WANT_WRITE ||
		    ret == MBEDTLS_ERR_SSL_ASYNC_IN_PROGRESS ||
		    ret ==  MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS) {
			int timeout_ms;

			if (!is_block) {
				errno = EAGAIN;
				break;
			}

			/* Blocking timeout. */
			timeout = sys_timepoint_timeout(end);
			if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
				errno = EAGAIN;
				break;
			}

			/* Block. */
			timeout_ms = timeout_to_ms(&timeout);
			ret = wait_for_reason(ctx->sock, timeout_ms, ret);
			if (ret != 0) {
				errno = -ret;
				break;
			}
		} else {
			int sock_err = tls_sock_errno(ctx, ret);

			NET_DBG("TLS send error: -%x", -ret);

			/* MbedTLS API documentation requires session to
			 * be reset in other error cases
			 */
			ret = tls_mbedtls_reset_session(ctx);
			if (ret != 0) {
				ctx->error = ENOMEM;
				errno = ENOMEM;
			} else {
				/* The session is reset, so later calls get ECONNABORTED */
				ctx->error = ECONNABORTED;
				errno = sock_err != 0 ? sock_err : ECONNABORTED;
			}

			break;
		}
	} while (true);

	tls_tx_held_keep_crc(ctx, was_held, buf);

	return -1;
}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
static ssize_t sendto_dtls_client(struct tls_context *ctx, const void *buf,
				  size_t len, int flags,
				  const struct net_sockaddr *dest_addr,
				  net_socklen_t addrlen)
{
	int ret;

	if (!TLS_ROLE_CLIENT_SUPPORTED) {
		ret = -EOPNOTSUPP;
		goto error;
	}

	if (!dest_addr) {
		/* No address provided, check if we have stored one,
		 * otherwise return error.
		 */
		if (ctx->active_session->dtls_peer_addrlen == 0) {
			ret = -EDESTADDRREQ;
			goto error;
		}
	} else if (ctx->active_session->dtls_peer_addrlen == 0) {
		/* Address provided and no peer address stored. */
		dtls_peer_address_set(ctx->active_session, dest_addr, addrlen);
	} else if (!dtls_is_peer_addr_valid(ctx->active_session, dest_addr, addrlen) != 0) {
		/* Address provided but it does not match stored one */
		ret = -EISCONN;
		goto error;
	}

	if (!ctx->is_initialized) {
		ret = tls_mbedtls_init(ctx, false);
		if (ret < 0) {
			goto error;
		}
	}

	if (!is_handshake_complete(ctx->active_session)) {
		tls_session_restore(ctx, net_sad(&ctx->active_session->dtls_peer_addr),
				    ctx->active_session->dtls_peer_addrlen);

		/* TODO For simplicity, TLS handshake blocks the socket even for
		 * non-blocking socket.
		 * DTLS handshake timeout/retransmissions are limited by
		 * mbed TLS, so K_FOREVER is fine here, the function will not
		 * block indefinitely.
		 */
		ret = tls_mbedtls_handshake(ctx, K_FOREVER, false);
		if (ret < 0) {
			goto error;
		}

		/* Client socket ready to use again. */
		ctx->error = 0;

		tls_session_store(ctx, net_sad(&ctx->active_session->dtls_peer_addr),
				  ctx->active_session->dtls_peer_addrlen);
	}

	return send_tls(ctx, buf, len, flags, sys_timepoint_calc(ctx->options.timeout_tx));

error:
	errno = -ret;
	return -1;
}

static ssize_t sendto_dtls_server(struct tls_context *ctx, const void *buf,
				  size_t len, int flags,
				  const struct net_sockaddr *dest_addr,
				  net_socklen_t addrlen)
{
	int ret;

	if (dest_addr != NULL) {
		/* Verify we have a session with the client. */
		ret = dtls_server_switch_active_session(ctx, dest_addr, addrlen);
		if (ret < 0) {
			NET_DBG("No session found (TX) for [%s]:%d",
				LOG_ADDR_PORT_HELPER(dest_addr));
			errno = ENOTCONN;
			return -1;
		}
	}

	/* For DTLS server, require to have established DTLS connection
	 * in order to send data.
	 */
	if (!is_handshake_complete(ctx->active_session)) {
		errno = ENOTCONN;
		return -1;
	}

	ret = send_tls(ctx, buf, len, flags, sys_timepoint_calc(ctx->options.timeout_tx));
	if (ret < 0 && errno != EAGAIN) {
		(void)dtls_server_free_active_session(ctx);
	}

	return ret;
}
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

ssize_t ztls_sendto_ctx(struct tls_context *ctx, const void *buf, size_t len,
			int flags, const struct net_sockaddr *dest_addr,
			net_socklen_t addrlen)
{
	ctx->flags = flags;

	/* TLS */
	if (ctx->type == NET_SOCK_STREAM) {
		return send_tls(ctx, buf, len, flags, sys_timepoint_calc(ctx->options.timeout_tx));
	}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	/* DTLS */
	if (ctx->options.role == MBEDTLS_SSL_IS_SERVER) {
		return sendto_dtls_server(ctx, buf, len, flags,
					  dest_addr, addrlen);
	}

	return sendto_dtls_client(ctx, buf, len, flags, dest_addr, addrlen);
#else
	errno = ENOTSUP;
	return -1;
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */
}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
static ssize_t dtls_sendmsg_merge_and_send(struct tls_context *ctx,
					   const struct net_msghdr *msg,
					   int flags)
{
	ssize_t len = 0;

	k_mutex_lock(&dtls_helper_buf_lock, K_FOREVER);

	for (int i = 0; i < msg->msg_iovlen; i++) {
		struct net_iovec *vec = msg->msg_iov + i;

		if (vec->iov_len > 0) {
			if (len + vec->iov_len > sizeof(dtls_helper_buf)) {
				k_mutex_unlock(&dtls_helper_buf_lock);
				errno = EMSGSIZE;
				return -1;
			}

			memcpy(dtls_helper_buf + len, vec->iov_base, vec->iov_len);
			len += vec->iov_len;
		}
	}

	if (len > 0) {
		len = ztls_sendto_ctx(ctx, dtls_helper_buf, len, flags,
				      msg->msg_name, msg->msg_namelen);
	}

	k_mutex_unlock(&dtls_helper_buf_lock);

	return len;
}
#else
#define dtls_sendmsg_merge_and_send(...) (-1)
#endif

static ssize_t tls_sendmsg_loop_and_send(struct tls_context *ctx,
					 const struct net_msghdr *msg,
					 int flags)
{
	/* One send timeout for the whole call, as on a TCP socket. send_tls()
	 * writes at most one application data record per call, so with a
	 * timeout for each call, a peer that takes one record just before each
	 * timeout could hold the call for the number of records times the
	 * timeout.
	 */
	const k_timepoint_t end = sys_timepoint_calc(ctx->options.timeout_tx);
	ssize_t len = 0;
	ssize_t ret;

	ctx->flags = flags;

	for (int i = 0; i < msg->msg_iovlen; i++) {
		struct net_iovec *vec = msg->msg_iov + i;
		size_t sent = 0;

		if (vec->iov_len == 0) {
			continue;
		}

		while (sent < vec->iov_len) {
			uint8_t *ptr = (uint8_t *)vec->iov_base + sent;

			if (ctx->type == NET_SOCK_STREAM) {
				ret = send_tls(ctx, ptr, vec->iov_len - sent, flags, end);
			} else {
				/* DTLS sends one datagram, in one call */
				ret = ztls_sendto_ctx(ctx, ptr, vec->iov_len - sent, flags,
						      msg->msg_name, msg->msg_namelen);
			}
			if (ret < 0) {
				/* Report the data already written, as send()
				 * does, so that the caller does not write it
				 * again. If the write stopped on WANT_WRITE,
				 * mbed TLS holds a record of the next data,
				 * and the next call must start with that data
				 * (see send_tls()).
				 * After an mbed TLS error, ctx->error makes
				 * the next call fail. Other errors, such as
				 * EAGAIN or an error from poll(), are not
				 * kept: the next call tries the write again.
				 * DTLS gets here with one non-empty buffer
				 * only, and a datagram is written all or
				 * nothing, so this applies to TLS only.
				 */
				if (len + sent > 0) {
					return len + sent;
				}

				return ret;
			}
			sent += ret;
		}
		len += sent;
	}

	return len;
}

ssize_t ztls_sendmsg_ctx(struct tls_context *ctx, const struct net_msghdr *msg,
			 int flags)
{
	if (msg == NULL) {
		errno = EINVAL;
		return -1;
	}

	if (IS_ENABLED(CONFIG_NET_SOCKETS_ENABLE_DTLS) &&
	    ctx->type == NET_SOCK_DGRAM) {
		if (DTLS_SENDMSG_BUF_SIZE > 0) {
			/* With one buffer only, there's no need to use
			 * intermediate buffer.
			 */
			if (msghdr_non_empty_iov_count(msg) == 1) {
				goto send_loop;
			}

			return dtls_sendmsg_merge_and_send(ctx, msg, flags);
		}

		/*
		 * Current Mbed TLS API (i.e. mbedtls_ssl_write()) allows only to send a single
		 * contiguous buffer. This means that gather write using sendmsg() can only be
		 * handled correctly if there is a single non-empty buffer in msg->msg_iov.
		 */
		if (msghdr_non_empty_iov_count(msg) > 1) {
			errno = EMSGSIZE;
			return -1;
		}
	}

send_loop:
	return tls_sendmsg_loop_and_send(ctx, msg, flags);
}

static ssize_t recv_tls(struct tls_context *ctx, void *buf,
			size_t max_len, int flags)
{
	size_t recv_len = 0;
	const bool waitall = flags & ZSOCK_MSG_WAITALL;
	const bool is_block = is_blocking(ctx->sock, flags);
	k_timeout_t timeout;
	k_timepoint_t end;
	int ret;

	if (ctx->error != 0) {
		errno = ctx->error;
		return -1;
	}

	if (ctx->active_session->session_closed) {
		return 0;
	}

	if (!is_block) {
		timeout = K_NO_WAIT;
	} else {
		timeout = ctx->options.timeout_rx;
	}

	end = sys_timepoint_calc(timeout);

	if (ctx->handshake_deferred) {
		ret = tls_deferred_handshake(ctx, timeout);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}
	}

	do {
		size_t read_len = max_len - recv_len;

		ret = mbedtls_ssl_read(&ctx->active_session->ssl, (uint8_t *)buf + recv_len,
				       read_len);
		if (ret < 0) {
			if (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
				tls_session_store_current(ctx);
			}

			if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
				/* Peer notified that it's closing the
				 * connection.
				 */
				ctx->active_session->session_closed = true;
				break;
			}

			if (ret == MBEDTLS_ERR_SSL_CLIENT_RECONNECT) {
				/* Client reconnect on the same socket is not
				 * supported. See mbedtls_ssl_read API
				 * documentation.
				 */
				ctx->active_session->session_closed = true;
				break;
			}

			if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
			    ret == MBEDTLS_ERR_SSL_WANT_WRITE ||
			    ret == MBEDTLS_ERR_SSL_ASYNC_IN_PROGRESS ||
			    ret == MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS ||
			    ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
				int timeout_ms;

				if (!is_block) {
					ret = -EAGAIN;
					goto err;
				}

				/* Blocking timeout. */
				timeout = sys_timepoint_timeout(end);
				if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
					ret = -EAGAIN;
					goto err;
				}

				timeout_ms = timeout_to_ms(&timeout);

				/* Block. */
				ret = tls_wait_unlocked(ctx, timeout_ms, ret);
				if (ret == 0) {
					/* Retry. */
					continue;
				}

				if (ret == TLS_WAIT_CTX_RELEASED) {
					if (recv_len > 0U) {
						return recv_len;
					}

					ret = -EINTR;
				}
			} else {
				int sock_err = tls_sock_errno(ctx, ret);

				NET_DBG("TLS recv error: -%x", -ret);
				ret = sock_err != 0 ? -sock_err : -EIO;

				/* The session cannot be used after a fatal
				 * error, so drop a held record as a fatal send
				 * error does. The read can also have flushed an
				 * alert that a send left held: the held length
				 * is then wrong, and a retry would report data
				 * that never went out.
				 */
				if (ctx->tx_held_len != 0U) {
					tls_tx_held_drop(ctx);
				}
			}

err:
			/* Return the data already received in this call
			 * (with MSG_WAITALL) when no more can be waited for.
			 */
			if (ret == -EAGAIN && recv_len > 0) {
				break;
			}

			errno = -ret;
			return -1;
		}

		if (ret == 0) {
			break;
		}

		recv_len += ret;
	} while ((recv_len == 0) || (waitall && (recv_len < max_len)));

	return recv_len;
}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
static ssize_t recvfrom_dtls_common(struct tls_context *ctx, void *buf,
				    size_t max_len, int flags,
				    struct net_sockaddr *src_addr,
				    net_socklen_t *addrlen)
{
	bool is_server = ctx->options.role == MBEDTLS_SSL_IS_SERVER;
	bool is_block = is_blocking(ctx->sock, flags);
	k_timeout_t timeout;
	k_timepoint_t end;
	int ret;

	if (ctx->error != 0) {
		errno = ctx->error;
		return -1;
	}

	if (!is_block) {
		timeout = K_NO_WAIT;
	} else {
		timeout = ctx->options.timeout_rx;
	}

	end = sys_timepoint_calc(timeout);

	do {
		size_t remaining;

		ret = mbedtls_ssl_read(&ctx->active_session->ssl, buf, max_len);
		if (ret < 0) {
			if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
			    ret == MBEDTLS_ERR_SSL_WANT_WRITE ||
			    ret == MBEDTLS_ERR_SSL_ASYNC_IN_PROGRESS ||
			    ret ==  MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS) {
				int timeout_dtls, timeout_sock, timeout_ms;

				if (is_server) {
					int err = dtls_server_switch_session_on_rx(ctx);

					/* If session swapping is successful, return early so that
					 * recvfrom_dtls_server() can proceed with another
					 * handshake. Otherwise, there either really was no packet,
					 * or we've failed to allocate a new session, so the packet
					 * was dropped. In either case, just proceed as if there
					 * were no packet.
					 */
					if (err == 0) {
						return ret;
					}
				}

				if (!is_block) {
					return ret;
				}

				/* Blocking timeout. */
				timeout = sys_timepoint_timeout(end);
				if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
					return ret;
				}

				timeout_dtls = dtls_get_remaining_timeout(ctx->active_session);
				timeout_sock = timeout_to_ms(&timeout);
				if (timeout_dtls == SYS_FOREVER_MS ||
				    timeout_sock == SYS_FOREVER_MS) {
					timeout_ms = MAX(timeout_dtls, timeout_sock);
				} else {
					timeout_ms = MIN(timeout_dtls, timeout_sock);
				}

				/* Block. */
				ret = tls_wait_unlocked(ctx, timeout_ms, ret);
				if (ret == 0) {
					/* Retry. */
					continue;
				} else if ((ret == TLS_WAIT_CTX_RELEASED) ||
					   (ret == TLS_WAIT_RX_SHUTDOWN)) {
					return ret;
				} else {
					return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
				}
			} else {
				return ret;
			}
		}

		if (src_addr && addrlen) {
			dtls_peer_address_get(ctx->active_session, src_addr, addrlen);
		}

		/* mbedtls_ssl_get_bytes_avail() indicate the data length
		 * remaining in the current datagram.
		 */
		remaining = mbedtls_ssl_get_bytes_avail(&ctx->active_session->ssl);

		/* No more data in the datagram, or dummy read. */
		if ((remaining == 0) || (max_len == 0)) {
			return ret;
		}

		if (flags & ZSOCK_MSG_TRUNC) {
			ret += remaining;
		}

		for (int i = 0; i < remaining; i++) {
			uint8_t byte;
			int err;

			err = mbedtls_ssl_read(&ctx->active_session->ssl, &byte, sizeof(byte));
			if (err <= 0) {
				NET_ERR("Error while flushing the rest of the"
					" datagram, err %d", err);
				ret = MBEDTLS_ERR_SSL_INTERNAL_ERROR;
				break;
			}
		}

		break;
	} while (true);


	return ret;
}

static ssize_t recvfrom_dtls_client(struct tls_context *ctx, void *buf,
				    size_t max_len, int flags,
				    struct net_sockaddr *src_addr,
				    net_socklen_t *addrlen)
{
	int sock_err;
	int ret;

	if (ctx->is_rx_shutdown) {
		return 0;
	}

	if (!is_handshake_complete(ctx->active_session)) {
		ret = -ENOTCONN;
		goto error;
	}

	ret = recvfrom_dtls_common(ctx, buf, max_len, flags, src_addr, addrlen);
	if (ret >= 0) {
		return ret;
	}

	if (ret == TLS_WAIT_CTX_RELEASED) {
		ret = -EINTR;
		goto error;
	}

	if (ret == TLS_WAIT_RX_SHUTDOWN) {
		return 0;
	}

	switch (ret) {
	case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:
		/* Peer notified that it's closing the connection. */
		ret = tls_mbedtls_reset_session(ctx);
		if (ret == 0) {
			ctx->error = ENOTCONN;
			ret = -ENOTCONN;
		} else {
			ctx->error = ENOMEM;
			ret = -ENOMEM;
		}
		break;

	case MBEDTLS_ERR_SSL_TIMEOUT:
		(void)mbedtls_ssl_close_notify(&ctx->active_session->ssl);
		ctx->error = ETIMEDOUT;
		ret = -ETIMEDOUT;
		break;

	case MBEDTLS_ERR_SSL_WANT_READ:
	case MBEDTLS_ERR_SSL_WANT_WRITE:
	case MBEDTLS_ERR_SSL_ASYNC_IN_PROGRESS:
	case MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS:
		ret = -EAGAIN;
		break;

	default:
		sock_err = tls_sock_errno(ctx, ret);
		NET_DBG("DTLS client recv error: -%x", -ret);

		/* MbedTLS API documentation requires session to
		 * be reset in other error cases
		 */
		ret = tls_mbedtls_reset_session(ctx);
		if (ret != 0) {
			ctx->error = ENOMEM;
			errno = ENOMEM;
		} else {
			ctx->error = ECONNABORTED;
			ret = sock_err != 0 ? -sock_err : -ECONNABORTED;
		}

		break;
	}

error:
	errno = -ret;
	return -1;
}

static ssize_t recvfrom_dtls_server(struct tls_context *ctx, void *buf,
				    size_t max_len, int flags,
				    struct net_sockaddr *src_addr,
				    net_socklen_t *addrlen)
{
	int ret;
	bool repeat;
	k_timeout_t timeout;

	if (ctx->is_rx_shutdown) {
		return 0;
	}

	if (!ctx->is_initialized) {
		ret = tls_mbedtls_init(ctx, true);
		if (ret < 0) {
			goto error;
		}
	}

	if (is_blocking(ctx->sock, flags)) {
		timeout = ctx->options.timeout_rx;
	} else {
		timeout = K_NO_WAIT;
	}

	/* Loop to enable DTLS reconnection for servers without closing
	 * a socket.
	 */
	do {
		struct net_sockaddr_storage peer_addr;
		net_socklen_t peer_addrlen = sizeof(peer_addr);

		repeat = false;

		(void)dtls_server_check_expired_sessions(ctx);

		if (!is_handshake_complete(ctx->active_session)) {
			/* With no client, this waits until one connects, so
			 * wait without the socket lock, as the data loop does.
			 */
			ret = tls_mbedtls_handshake(ctx, timeout, true);
			if (ret == TLS_WAIT_CTX_RELEASED) {
				ret = -EINTR;
				break;
			}

			if (ret == TLS_WAIT_RX_SHUTDOWN) {
				return 0;
			}

			if (ret < 0) {
				/* In case of EAGAIN, check if it's needed to swap sessions,
				 * otherwise just exit.
				 */
				if (ret == -EAGAIN) {
					int err = dtls_server_switch_session_on_rx(ctx);

					if (err == 0) {
						/* Switched the session, repeat the loop. */
						continue;
					}

					break;
				}

				ret = dtls_server_free_active_session(ctx);
				if (ret == 0) {
					repeat = true;
				} else {
					ret = -ENOMEM;
				}

				continue;
			}

			/* Server socket ready to use again. */
			ctx->error = 0;
		}

		/* Backup peer address (to verify later if it changed). */
		dtls_peer_address_get(ctx->active_session, net_sad(&peer_addr), &peer_addrlen);

		ret = recvfrom_dtls_common(ctx, buf, max_len, flags,
					   src_addr, addrlen);
		if (ret >= 0) {
			return ret;
		}

		if (ret == TLS_WAIT_CTX_RELEASED) {
			ret = -EINTR;
			break;
		}

		if (ret == TLS_WAIT_RX_SHUTDOWN) {
			return 0;
		}

		switch (ret) {
		case MBEDTLS_ERR_SSL_TIMEOUT:
			(void)mbedtls_ssl_close_notify(&ctx->active_session->ssl);
			__fallthrough;
			/* fallthrough */

		case MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY:
		case MBEDTLS_ERR_SSL_CLIENT_RECONNECT:
			ret = dtls_server_free_active_session(ctx);
			if (ret == 0) {
				repeat = true;
			} else {
				ctx->error = ENOMEM;
				ret = -ENOMEM;
			}
			break;

		case MBEDTLS_ERR_SSL_WANT_READ:
		case MBEDTLS_ERR_SSL_WANT_WRITE:
		case MBEDTLS_ERR_SSL_ASYNC_IN_PROGRESS:
		case MBEDTLS_ERR_SSL_CRYPTO_IN_PROGRESS:
			if (peer_addrlen > 0 &&
			    !dtls_is_peer_addr_valid(ctx->active_session, net_sad(&peer_addr),
						     peer_addrlen)) {
				/* Current peer changed, repeat the loop. */
				repeat = true;
			} else {
				(void)dtls_server_check_expired_sessions(ctx);
				/* Otherwise, just return the error. */
				ret = -EAGAIN;
			}

			break;

		default:
			NET_ERR("DTLS server recv error: -%x", -ret);

			ret = dtls_server_free_active_session(ctx);
			if (ret == 0) {
				repeat = true;
			} else {
				ctx->error = ENOMEM;
				errno = ENOMEM;
			}

			break;
		}
	} while (repeat);

error:
	errno = -ret;
	return -1;
}
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

ssize_t ztls_recvfrom_ctx(struct tls_context *ctx, void *buf, size_t max_len,
			  int flags, struct net_sockaddr *src_addr,
			  net_socklen_t *addrlen)
{
	if ((flags & ZSOCK_MSG_ERRQUEUE) != 0) {
		/* A TLS socket has no error queue, so it is always empty */
		errno = EAGAIN;
		return -1;
	}

	if (flags & ZSOCK_MSG_PEEK) {
		/* TODO Mbed TLS does not support 'peeking' This could be
		 * bypassed by having intermediate buffer for peeking
		 */
		errno = ENOTSUP;
		return -1;
	}

	ctx->flags = flags;

	/* TLS */
	if (ctx->type == NET_SOCK_STREAM) {
		return recv_tls(ctx, buf, max_len, flags);
	}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	/* DTLS */
	if (ctx->options.role == MBEDTLS_SSL_IS_SERVER) {
		return recvfrom_dtls_server(ctx, buf, max_len, flags,
					    src_addr, addrlen);
	}

	return recvfrom_dtls_client(ctx, buf, max_len, flags,
				    src_addr, addrlen);
#else
	errno = ENOTSUP;
	return -1;
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */
}

static int tls_data_check(struct tls_context *ctx);

static int ztls_poll_prepare_pollin(struct tls_context *ctx)
{
	int ret;

	if (ctx->is_listening) {
		return 0;
	}

	/* If there already is Mbed TLS data to read, there is no
	 * need to set the k_poll_event object. Return EALREADY
	 * so we won't block in the k_poll.
	 */
	if (mbedtls_ssl_get_bytes_avail(&ctx->active_session->ssl) > 0) {
		return -EALREADY;
	}

	if (!ctx->is_initialized) {
		return 0;
	}

	/* Mbed TLS can hold a message that it already read from the underlying
	 * socket but did not process yet, for example a further record of a
	 * datagram that carried several. The socket has no readiness left to
	 * report in that case, so waiting on it alone can sleep while data is
	 * available. Advance such a message here instead.
	 */
	if (mbedtls_ssl_check_pending(&ctx->active_session->ssl) == 0) {
		return 0;
	}

	ret = tls_data_check(ctx);
	if (ret == 0) {
		return 0;
	}

	/* Either plaintext is now exposed, or the session was closed or
	 * failed. All three have to wake the poll. Latch the failure so that
	 * the update path can turn it into POLLHUP or POLLERR, as the
	 * underlying socket will never report it.
	 */
	if (ret < 0 && ret != -ENOTCONN) {
		ctx->error = -ret;
	}

	return -EALREADY;
}

/* Whether poll() has to wait for a handshake that accept() deferred, rather
 * than for the events the application asked for.
 */
static bool tls_poll_on_handshake(struct tls_context *ctx, short events)
{
	return ctx->handshake_deferred && (events & (ZSOCK_POLLIN | ZSOCK_POLLOUT)) != 0 &&
	       !is_handshake_complete(ctx->active_session);
}

/* Advance a deferred handshake once poll() returned for it and add the events
 * the application asked for to revents. The event of the underlying socket has
 * been removed from revents already, as it belonged to the handshake. Return
 * -EAGAIN when there is nothing to report yet.
 */
static int tls_poll_handshake_revents(struct tls_context *ctx, short events, short *revents)
{
	int ret;

	(void)tls_deferred_handshake(ctx, K_NO_WAIT);

	if (ctx->error != 0) {
		*revents |= ZSOCK_POLLERR;
		return 0;
	}

	if (is_handshake_complete(ctx->active_session)) {
		if (events & ZSOCK_POLLOUT) {
			*revents |= ZSOCK_POLLOUT;
		}

		if (events & ZSOCK_POLLIN) {
			/* The client may have sent data along with its last
			 * handshake message.
			 */
			ret = tls_data_check(ctx);
			if (ret == -ENOTCONN) {
				*revents |= ZSOCK_POLLHUP;
			} else if (ret < 0) {
				ctx->error = -ret;
				*revents |= ZSOCK_POLLERR;
			} else if (ret > 0) {
				*revents |= ZSOCK_POLLIN;
			} else {
				/* Nothing to read yet. */
			}
		}
	}

	return (*revents == 0) ? -EAGAIN : 0;
}

/* Tags of the k_poll_event of a socket that poll() prepared to wait for a
 * handshake deferred by accept(), saying which event of the underlying socket
 * it waits for, so that ztls_poll_update_ctx() reads the event back the same
 * way. The event of a DTLS server's handshake timer is tagged
 * TLS_POLL_TAG_DTLS_TIMER. The event of any other TLS socket is tagged 0, or
 * ZSOCK_POLL_TAG_ERROR when its underlying socket has an error pending. These
 * values and ZSOCK_POLL_TAG_ERROR, in sockets_internal.h, must stay different.
 */
#define TLS_POLL_TAG_HANDSHAKE_IN  1
#define TLS_POLL_TAG_HANDSHAKE_OUT 2
#define TLS_POLL_TAG_DTLS_TIMER    3

#if defined(DTLS_POLL_TIMER)
static struct k_poll_event *dtls_poll_timer_slot(struct tls_context *ctx,
						 struct zsock_pollfd *pfd,
						 struct k_poll_event *pev)
{
	if (!dtls_poll_timer_used(ctx, pfd->events) || (pev->tag != TLS_POLL_TAG_DTLS_TIMER) ||
	    (pev->obj != &dtls_poll_timer_get(ctx)->signal)) {
		return NULL;
	}

	return pev;
}
#endif /* DTLS_POLL_TIMER */

/* The event of the underlying socket a deferred handshake waits for. Once it
 * has completed, only data from the peer is left to wait for.
 */
static short tls_poll_handshake_events(struct tls_context *ctx)
{
	if (!is_handshake_complete(ctx->active_session) &&
	    (ctx->handshake_want == MBEDTLS_ERR_SSL_WANT_WRITE)) {
		return ZSOCK_POLLOUT;
	}

	return ZSOCK_POLLIN;
}

/* Prepare exactly one k_poll_event of the underlying socket for a deferred
 * handshake and tag it.
 */
static int tls_poll_prepare_handshake(struct tls_context *ctx, const struct fd_op_vtable *vtable,
				      void *obj, struct zsock_pollfd *pfd,
				      struct k_poll_event **pev, struct k_poll_event *pev_end)
{
	struct k_poll_event *first = *pev;
	int ret;

	pfd->events = tls_poll_handshake_events(ctx);
	ret = zvfs_fdtable_call_poll_prepare(vtable, obj, pfd, pev, pev_end);
	if ((*pev == first) && (pfd->events == ZSOCK_POLLOUT)) {
		/* The socket reports POLLOUT without an event to wait on, so
		 * wait for POLLIN instead, bounded by the handshake deadline.
		 */
		pfd->events = ZSOCK_POLLIN;
		ret = zvfs_fdtable_call_poll_prepare(vtable, obj, pfd, pev, pev_end);
	}

	if (*pev != first) {
		first->tag = (pfd->events == ZSOCK_POLLOUT) ? TLS_POLL_TAG_HANDSHAKE_OUT
							    : TLS_POLL_TAG_HANDSHAKE_IN;
	}

	return ret;
}

/* Whether poll_prepare() of the underlying socket can be called again from
 * ztls_poll_update_ctx(). poll() may return right after an update, so that is
 * only safe when prepare does nothing but fill in the k_poll_event, as the
 * native sockets do. A socket that also registers itself elsewhere (host
 * sockets on native_sim) would stay registered.
 */
static bool tls_poll_can_prepare_in_update(const struct fd_op_vtable *vtable)
{
#if defined(CONFIG_NET_NATIVE)
	return vtable == (const struct fd_op_vtable *)&sock_fd_op_vtable;
#else
	ARG_UNUSED(vtable);

	return false;
#endif
}

static int tls_poll_update_handshake(struct tls_context *ctx, const struct fd_op_vtable *vtable,
				     void *obj, struct zsock_pollfd *pfd, struct k_poll_event **pev)
{
	struct k_poll_event *slot = *pev;
	short events = pfd->events;
	short waited = (slot->tag == TLS_POLL_TAG_HANDSHAKE_OUT) ? ZSOCK_POLLOUT : ZSOCK_POLLIN;
	bool fired;
	int ret;

	pfd->events = waited;

	ret = zvfs_fdtable_call_poll_update(vtable, obj, pfd, pev);
	if (ret != 0) {
		return ret;
	}

	fired = (pfd->revents & waited) != 0;
	pfd->revents &= ~(ZSOCK_POLLIN | ZSOCK_POLLOUT);

	ret = tls_poll_handshake_revents(ctx, events, &pfd->revents);
	if (ret != -EAGAIN) {
		return ret;
	}

	if (!fired && (tls_poll_handshake_events(ctx) == waited)) {
		/* Nothing happened, the event is still the one to wait for. */
		return 0;
	}

	if (!tls_poll_can_prepare_in_update(vtable)) {
		/* Let poll() return, without events if no other descriptor has
		 * any. The next call prepares what the handshake needs now.
		 */
		return 0;
	}

	/* Wait again, in the same slot, for what the handshake needs now,
	 * which may have changed between POLLIN and POLLOUT.
	 */
	ret = tls_poll_prepare_handshake(ctx, vtable, obj, pfd, &slot, *pev);
	if ((ret == 0) || (ret == -EALREADY)) {
		ret = -EAGAIN;
	}

	return ret;
}

static int ztls_poll_prepare_ctx(struct tls_context *ctx,
				 struct zsock_pollfd *pfd,
				 struct k_poll_event **pev,
				 struct k_poll_event *pev_end)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	struct k_poll_event *first = *pev;
	bool on_handshake = false;
	__maybe_unused bool timer_slot = false;
	void *obj;
	int ret;
	short events = pfd->events;

	/* DTLS client should wait for the handshake to complete before
	 * it actually starts to poll for data.
	 */
	if ((pfd->events & ZSOCK_POLLIN) && (ctx->type == NET_SOCK_DGRAM) &&
	    (ctx->options.role == MBEDTLS_SSL_IS_CLIENT) &&
	    !is_handshake_complete(ctx->active_session)) {
		(*pev)->obj = &ctx->active_session->tls_established;
		(*pev)->type = K_POLL_TYPE_SEM_AVAILABLE;
		(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
		(*pev)->state = K_POLL_STATE_NOT_READY;
		(*pev)++;

		/* Since k_poll_event is configured by the TLS layer in this
		 * case, do not forward ZSOCK_POLLIN to the underlying socket.
		 */
		pfd->events &= ~ZSOCK_POLLIN;
	}

	obj = zvfs_get_fd_obj_and_vtable(
		ctx->sock, (const struct fd_op_vtable **)&vtable, &lock);
	if (obj == NULL) {
		ret = -EBADF;
		goto exit;
	}

	(void)k_mutex_lock(lock, K_FOREVER);

	if (ctx->handshake_deferred) {
		(void)tls_deferred_handshake(ctx, K_NO_WAIT);
		on_handshake = tls_poll_on_handshake(ctx, pfd->events);
	}

	if (on_handshake) {
		/* Wait for the handshake only, in one event, no more than the
		 * events the application asked for.
		 */
		ret = tls_poll_prepare_handshake(ctx, vtable, obj, pfd, pev, pev_end);
		if (ret == 0 && ctx->error != 0) {
			/* Failed or timed out, report it without waiting. */
			ret = -EALREADY;
		}

		goto exit;
	}

#if defined(DTLS_POLL_TIMER)
	if (dtls_poll_timer_used(ctx, pfd->events) && ((pev_end - *pev) >= 2)) {
		k_poll_event_init(*pev, K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY,
				  &dtls_poll_timer_get(ctx)->signal);
		(*pev)->tag = TLS_POLL_TAG_DTLS_TIMER;
		(*pev)++;
		first = *pev;
		timer_slot = true;
	}
#endif

	ret = zvfs_fdtable_call_poll_prepare(vtable, obj, pfd, pev, pev_end);
	if ((*pev != first) && (first->tag != ZSOCK_POLL_TAG_ERROR)) {
		first->tag = 0;
	}

	if (ret != 0) {
		goto exit;
	}

	if (pfd->events & ZSOCK_POLLIN) {
		ret = ztls_poll_prepare_pollin(ctx);
	}

#if defined(DTLS_POLL_TIMER)
	if (timer_slot && (ret == 0)) {
		dtls_poll_timer_arm(ctx);
	}
#endif

exit:
	/* Restore original events. */
	pfd->events = events;

	k_mutex_unlock(lock);

	return ret;
}

#include <zephyr/net/net_core.h>

static int tls_data_check(struct tls_context *ctx)
{
	int ret;

	if (!ctx->is_initialized) {
		return -ENOTCONN;
	}

	ctx->flags = ZSOCK_MSG_DONTWAIT;

	ret = mbedtls_ssl_read(&ctx->active_session->ssl, NULL, 0);
	if (ret < 0) {
		if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
			/* Don't reset the context for STREAM socket - the
			 * application needs to reopen the socket anyway, and
			 * resetting the context would result in an error instead
			 * of 0 in a consecutive recv() call.
			 */
			ctx->active_session->session_closed = true;

			return -ENOTCONN;
		}

		if (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) {
			tls_session_store_current(ctx);
			return 0;
		}

		if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
		    ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
			return 0;
		}

		int sock_err = tls_sock_errno(ctx, ret);

		NET_DBG("%s data check error: -%x", "TLS", -ret);

		/* MbedTLS API documentation requires session to
		 * be reset in other error cases
		 */
		if (tls_mbedtls_reset_session(ctx) != 0) {
			return -ENOMEM;
		}

		if (sock_err != 0) {
			/* Later calls report the error of the underlying socket */
			ctx->error = sock_err;
			return -sock_err;
		}

		return -ECONNABORTED;
	}

	return mbedtls_ssl_get_bytes_avail(&ctx->active_session->ssl);
}

static int tls_update_pollin(int fd, struct tls_context *ctx,
			     struct zsock_pollfd *pfd)
{
	int ret;

	if (!ctx->is_listening) {
		/* Already had TLS data to read on socket. */
		if (mbedtls_ssl_get_bytes_avail(&ctx->active_session->ssl) > 0) {
			pfd->revents |= ZSOCK_POLLIN;
			goto next;
		}
	}

	if ((pfd->revents & ZSOCK_POLLIN) == 0) {
		/* No new data on a socket. A poll prepare probe may still have
		 * left a closed session or a fatal error behind, which the
		 * underlying socket will never report.
		 */
		if (!ctx->is_listening) {
			if (ctx->active_session->session_closed) {
				pfd->revents |= ZSOCK_POLLHUP;
			} else if (ctx->error != 0) {
				pfd->revents |= ZSOCK_POLLERR;
			}
		}

		goto next;
	}

	if (ctx->is_listening) {
		goto next;
	}

	ret = tls_data_check(ctx);
	if (ret == -ENOTCONN || (pfd->revents & ZSOCK_POLLHUP)) {
		pfd->revents |= ZSOCK_POLLHUP;
		goto next;
	} else if (ret < 0) {
		ctx->error = -ret;
		pfd->revents |= ZSOCK_POLLERR;
		goto next;
	} else if (ret == 0) {
		goto again;
	}

next:
	return 0;

again:
	/* Received encrypted data, but still not enough
	 * to decrypt it and return data through socket,
	 * ask for retry if no other events are set.
	 */
	pfd->revents &= ~ZSOCK_POLLIN;

	return -EAGAIN;
}

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
static int dtls_data_check(struct tls_context *ctx)
{
	bool is_server = ctx->options.role == MBEDTLS_SSL_IS_SERVER;
	int ret;

	if (!ctx->is_initialized) {
		ret = tls_mbedtls_init(ctx, is_server);
		if (ret < 0) {
			return -ENOMEM;
		}
	}

again:
	if (is_server && dtls_server_check_expired_sessions(ctx)) {
		return -ENOTCONN;
	}

	if (!is_handshake_complete(ctx->active_session)) {
		ret = tls_mbedtls_handshake(ctx, K_NO_WAIT, false);
		if (ret < 0) {
			if (ret == -EAGAIN) {
				if (is_server) {
					ret = dtls_server_switch_session_on_rx(ctx);
					if (ret == 0) {
						goto again;
					}
				}

				return 0;
			}

			if (is_server) {
				ret = dtls_server_free_active_session(ctx);
			} else {
				ret = tls_mbedtls_reset_session(ctx);
			}

			if (ret != 0) {
				return -ENOMEM;
			}

			return 0;
		}

		/* Socket ready to use again. */
		ctx->error = 0;

		return 0;
	}

	ctx->flags = ZSOCK_MSG_DONTWAIT;

	ret = mbedtls_ssl_read(&ctx->active_session->ssl, NULL, 0);
	if (ret < 0) {
		if (ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) {
			/* Don't reset the context for STREAM socket - the
			 * application needs to reopen the socket anyway, and
			 * resetting the context would result in an error instead
			 * of 0 in a consecutive recv() call.
			 */

			if (is_server) {
				ret = dtls_server_free_active_session(ctx);
			} else {
				ret = tls_mbedtls_reset_session(ctx);
			}

			if (ret != 0) {
				return -ENOMEM;
			}

			return -ENOTCONN;
		}

		if (ret == MBEDTLS_ERR_SSL_WANT_READ ||
		    ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
			if (is_server) {
				ret = dtls_server_switch_session_on_rx(ctx);
				if (ret == 0) {
					goto again;
				}

				if (dtls_server_check_expired_sessions(ctx)) {
					return -ENOTCONN;
				}
			}

			return 0;
		}

		int sock_err = tls_sock_errno(ctx, ret);

		NET_DBG("%s data check error: -%x", "DTLS", -ret);

		if (ret == MBEDTLS_ERR_SSL_TIMEOUT) {
			/* Send close notification before session is released. */
			(void)mbedtls_ssl_close_notify(&ctx->active_session->ssl);
		}

		/* MbedTLS API documentation requires session to
		 * be reset in other error cases
		 */
		if (is_server) {
			if (dtls_server_free_active_session(ctx) != 0) {
				return -ENOMEM;
			}
		} else {
			if (tls_mbedtls_reset_session(ctx) != 0) {
				return -ENOMEM;
			}
		}

		if (ret == MBEDTLS_ERR_SSL_TIMEOUT) {
			/* DTLS timeout interpreted as closing of connection. */
			return -ENOTCONN;
		}

		if (sock_err != 0) {
			return -sock_err;
		}

		return -ECONNABORTED;
	}

	return mbedtls_ssl_get_bytes_avail(&ctx->active_session->ssl);
}

static int dtls_update_pollin(int fd, struct tls_context *ctx,
			      struct zsock_pollfd *pfd, bool timer_fired)
{
	int ret;

	if (ctx->is_rx_shutdown) {
		pfd->revents |= ZSOCK_POLLIN;
		goto next;
	}

	/* Already had DTLS data to read on socket. */
	if (mbedtls_ssl_get_bytes_avail(&ctx->active_session->ssl) > 0) {
		pfd->revents |= ZSOCK_POLLIN;
		goto next;
	}

	/* Perform data check without incoming data for completed DTLS connections.
	 * This allows the connections to timeout with CONFIG_NET_SOCKETS_DTLS_TIMEOUT.
	 */
	if (!timer_fired && !is_handshake_complete(ctx->active_session) &&
	    ((pfd->revents & ZSOCK_POLLIN) == 0)) {
		goto next;
	}

	ret = dtls_data_check(ctx);
	if (ret == -ENOTCONN || (pfd->revents & ZSOCK_POLLHUP)) {
		/* Datagram does not return 0 on consecutive recv, but an error
		 * code, hence clear POLLIN.
		 */
		pfd->revents &= ~ZSOCK_POLLIN;
		pfd->revents |= ZSOCK_POLLHUP;
		goto next;
	} else if (ret < 0) {
		ctx->error = -ret;
		pfd->revents &= ~ZSOCK_POLLIN;
		pfd->revents |= ZSOCK_POLLERR;
		goto next;
	} else if (ret == 0) {
		goto again;
	}

next:
	return 0;

again:
	/* Received encrypted data, but still not enough
	 * to decrypt it and return data through socket,
	 * ask for retry if no other events are set.
	 */
	pfd->revents &= ~ZSOCK_POLLIN;

	return -EAGAIN;
}
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

static int ztls_poll_update_pollin(int fd, struct tls_context *ctx,
				   struct zsock_pollfd *pfd, bool timer_fired)
{
#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	if (ctx->type == NET_SOCK_DGRAM) {
		return dtls_update_pollin(fd, ctx, pfd, timer_fired);
	}
#else
	ARG_UNUSED(timer_fired);
#endif

	return tls_update_pollin(fd, ctx, pfd);
}

static int ztls_poll_update_ctx(struct tls_context *ctx,
				struct zsock_pollfd *pfd,
				struct k_poll_event **pev)
{
	const struct fd_op_vtable *vtable;
	struct k_mutex *lock;
	__maybe_unused struct k_poll_event *timer_slot = NULL;
	__maybe_unused struct tls_session_context *prev_session = NULL;
	bool timer_fired = false;
	void *obj;
	int ret;
	short events = pfd->events;

	obj = zvfs_get_fd_obj_and_vtable(
		ctx->sock, (const struct fd_op_vtable **)&vtable, &lock);
	if (obj == NULL) {
		return -EBADF;
	}

	(void)k_mutex_lock(lock, K_FOREVER);

	/* Check if the socket was waiting for a handshake deferred by accept().
	 * The tag decides, as the handshake may have completed in another
	 * thread since prepare. Sockets that never deferred it do not read the
	 * tag, their first event may belong to the next descriptor.
	 */
	if (ctx->accept_deferred && (pfd->events & (ZSOCK_POLLIN | ZSOCK_POLLOUT)) &&
	    (((*pev)->tag == TLS_POLL_TAG_HANDSHAKE_IN) ||
	     ((*pev)->tag == TLS_POLL_TAG_HANDSHAKE_OUT))) {
		ret = tls_poll_update_handshake(ctx, vtable, obj, pfd, pev);
		goto exit;
	}

#if defined(DTLS_POLL_TIMER)
	timer_slot = dtls_poll_timer_slot(ctx, pfd, *pev);
	if (timer_slot != NULL) {
		if (timer_slot->state != K_POLL_STATE_NOT_READY) {
			prev_session = ctx->active_session;
			timer_fired = dtls_poll_timer_activate_due(ctx);
		}

		(*pev)++;
	}
#endif

	/* Check if the socket was waiting for the handshake to complete. */
	if ((pfd->events & ZSOCK_POLLIN) &&
	    ((*pev)->obj == &ctx->active_session->tls_established)) {
		/* In case handshake is complete, reconfigure the k_poll_event
		 * to monitor the underlying socket now.
		 */
		if ((*pev)->state != K_POLL_STATE_NOT_READY) {
			ret = zvfs_fdtable_call_poll_prepare(vtable, obj, pfd, pev, *pev + 1);
			if (ret != 0 && ret != -EALREADY) {
				goto out;
			}

			/* Return -EAGAIN to signal to poll() that it should
			 * make another iteration with the event reconfigured
			 * above (if needed).
			 */
			ret = -EAGAIN;
			goto out;
		}

		/* Handshake still not ready - skip ZSOCK_POLLIN verification
		 * for the underlying socket.
		 */
		(*pev)++;
		pfd->events &= ~ZSOCK_POLLIN;
	}

	ret = zvfs_fdtable_call_poll_update(vtable, obj, pfd, pev);
	if (ret != 0) {
		goto exit;
	}

	if (pfd->events & ZSOCK_POLLIN) {
		ret = ztls_poll_update_pollin(pfd->fd, ctx, pfd, timer_fired);
		if (ret == -EAGAIN && pfd->revents == 0) {
			(*pev - 1)->state = K_POLL_STATE_NOT_READY;
			goto exit;
		} else {
			ret = 0;
		}
	}
exit:
#if defined(DTLS_POLL_TIMER)
	if (timer_slot != NULL) {
		if (timer_fired) {
			dtls_poll_timer_restore(ctx, prev_session);
		}

		ret = dtls_poll_timer_update(ctx, pfd, timer_slot, ret);
	}
#endif

	/* Restore original events. */
	pfd->events = events;

out:
	k_mutex_unlock(lock);

	return ret;
}

/* Return true if needed to retry rightoff or false otherwise. */
static bool poll_offload_dtls_client_retry(struct tls_context *ctx,
					   struct zsock_pollfd *pfd)
{
	/* DTLS client should wait for the handshake to complete before it
	 * reports that data is ready.
	 */
	if ((ctx->type != NET_SOCK_DGRAM) ||
	    (ctx->options.role != MBEDTLS_SSL_IS_CLIENT)) {
		return false;
	}

	if (ctx->active_session->handshake_in_progress) {
		/* Add some sleep to allow lower priority threads to proceed
		 * with handshake.
		 */
		k_msleep(10);

		pfd->revents &= ~ZSOCK_POLLIN;
		return true;
	} else if (!is_handshake_complete(ctx->active_session)) {
		uint8_t byte;
		int ret;

		/* Handshake didn't start yet - just drop the incoming data -
		 * it's the client who should initiate the handshake.
		 */
		ret = zsock_recv(ctx->sock, &byte, sizeof(byte),
				 ZSOCK_MSG_DONTWAIT);
		if (ret < 0) {
			pfd->revents |= ZSOCK_POLLERR;
		}

		pfd->revents &= ~ZSOCK_POLLIN;
		return true;
	}

	/* Handshake complete, just proceed. */
	return false;
}

static int ztls_poll_offload(struct zsock_pollfd *fds, int nfds, int timeout)
{
	int fd_backup[CONFIG_ZVFS_POLL_MAX];
	short events_backup[CONFIG_ZVFS_POLL_MAX];
	bool on_handshake[CONFIG_ZVFS_POLL_MAX];
	const struct fd_op_vtable *vtable;
	struct tls_context *tls_ctx;
	void *ctx;
	int ret = 0;
	int result;
	int i;
	bool retry;
	int remaining;
	uint32_t entry = k_uptime_get_32();

	if (nfds > CONFIG_ZVFS_POLL_MAX) {
		errno = EINVAL;
		return -1;
	}

	/* Overwrite TLS file descriptors with underlying ones. */
	for (i = 0; i < nfds; i++) {
		fd_backup[i] = fds[i].fd;
		events_backup[i] = fds[i].events;
		on_handshake[i] = false;

		ctx = zvfs_get_fd_obj(fds[i].fd,
				   (const struct fd_op_vtable *)
						     &tls_sock_fd_op_vtable,
				   0);
		if (ctx == NULL) {
			continue;
		}

		tls_ctx = ctx;
		if (tls_ctx->handshake_deferred) {
			/* poll() released the socket lock before it came here,
			 * and a recv() or send() in another thread may step
			 * the same handshake.
			 */
			(void)k_mutex_lock(tls_ctx->lock, K_FOREVER);
			(void)tls_deferred_handshake(tls_ctx, K_NO_WAIT);
			k_mutex_unlock(tls_ctx->lock);
		}

		if (tls_poll_on_handshake(tls_ctx, fds[i].events)) {
			/* Wait for the handshake only, see
			 * ztls_poll_prepare_ctx().
			 */
			on_handshake[i] = true;
			fds[i].events = tls_poll_handshake_events(tls_ctx);

			if (tls_ctx->error != 0) {
				/* Failed or timed out, report it at once. */
				timeout = 0;
			}
		} else if (fds[i].events & ZSOCK_POLLIN) {
			ret = ztls_poll_prepare_pollin(ctx);
			/* In case data is already available in mbedtls,
			 * do not wait in poll.
			 */
			if (ret == -EALREADY) {
				timeout = 0;
			}
		}

		fds[i].fd = ((struct tls_context *)ctx)->sock;
	}

	/* Get offloaded sockets vtable. */
	ctx = zvfs_get_fd_obj_and_vtable(fds[0].fd,
				      (const struct fd_op_vtable **)&vtable,
				      NULL);
	if (ctx == NULL) {
		errno = EINVAL;
		goto exit;
	}

	remaining = timeout;

	do {
		for (i = 0; i < nfds; i++) {
			fds[i].revents = 0;
		}

		ret = zvfs_fdtable_call_poll_offload(vtable, ctx, fds, nfds, remaining);
		if (ret < 0) {
			goto exit;
		}

		retry = false;
		ret = 0;

		for (i = 0; i < nfds; i++) {
			ctx = zvfs_get_fd_obj(fd_backup[i],
					   (const struct fd_op_vtable *)
							&tls_sock_fd_op_vtable,
					   0);
			if (ctx != NULL && on_handshake[i]) {
				tls_ctx = ctx;
				fds[i].revents &= ~(ZSOCK_POLLIN | ZSOCK_POLLOUT);

				(void)k_mutex_lock(tls_ctx->lock, K_FOREVER);
				result = tls_poll_handshake_revents(ctx, events_backup[i],
								    &fds[i].revents);
				k_mutex_unlock(tls_ctx->lock);
				if (result == -EAGAIN) {
					retry = true;
					fds[i].events = tls_poll_handshake_events(ctx);
				}

				/* Once the handshake is complete, wait for
				 * what the application asked for.
				 */
				if (!tls_poll_on_handshake(ctx, events_backup[i])) {
					on_handshake[i] = false;
					fds[i].events = events_backup[i];
				}
			} else if (ctx != NULL) {
				if (fds[i].events & ZSOCK_POLLIN) {
					if (poll_offload_dtls_client_retry(
							ctx, &fds[i])) {
						retry = true;
						continue;
					}

					result = ztls_poll_update_pollin(
						    fd_backup[i], ctx, &fds[i], false);
					if (result == -EAGAIN) {
						retry = true;
					}
				}
			}

			if (fds[i].revents != 0) {
				ret++;
			}
		}

		if (retry) {
			if (ret > 0 || timeout == 0) {
				goto exit;
			}

			if (timeout > 0) {
				remaining = time_left(entry, timeout);
				if (remaining <= 0) {
					goto exit;
				}
			}
		}
	} while (retry);

exit:
	/* Restore original fds. */
	for (i = 0; i < nfds; i++) {
		fds[i].fd = fd_backup[i];
		fds[i].events = events_backup[i];
	}

	return ret;
}

int ztls_getsockopt_ctx(struct tls_context *ctx, int level, int optname,
			void *optval, net_socklen_t *optlen)
{
	int err;

	if (!optval || !optlen) {
		errno = EINVAL;
		return -1;
	}

	if ((level == ZSOCK_SOL_SOCKET) && (optname == ZSOCK_SO_PROTOCOL)) {
		/* Protocol type is overridden during socket creation. Its
		 * value is restored here to return current value.
		 */
		err = sock_opt_protocol_get(ctx, optval, optlen);
		if (err < 0) {
			errno = -err;
			return -1;
		}
		return err;
	}

	/* In case error was set on a socket at the TLS layer (for example due
	 * to receiving TLS alert), handle SO_ERROR here, and report that error.
	 * Otherwise, forward the SO_ERROR option request to the underlying
	 * TCP/UDP socket to handle.
	 */
	if ((level == ZSOCK_SOL_SOCKET) && (optname == ZSOCK_SO_ERROR) && ctx->error != 0) {
		if (*optlen != sizeof(int)) {
			errno = EINVAL;
			return -1;
		}

		*(int *)optval = ctx->error;

		return 0;
	}

	if (level != ZSOCK_SOL_TLS) {
		return zsock_getsockopt(ctx->sock, level, optname,
					optval, optlen);
	}

	switch (optname) {
	case ZSOCK_TLS_SEC_TAG_LIST:
		err =  tls_opt_sec_tag_list_get(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_CIPHERSUITE_LIST:
		err = tls_opt_ciphersuite_list_get(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_CIPHERSUITE_USED:
		err = tls_opt_ciphersuite_used_get(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_ALPN_LIST:
		err = tls_opt_alpn_list_get(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_SESSION_CACHE:
		err = tls_opt_session_cache_get(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_CERT_VERIFY_RESULT:
		err = tls_opt_cert_verify_result_get(ctx, optval, optlen);
		break;

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	case ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MIN:
		err = tls_opt_dtls_handshake_timeout_get(ctx, optval,
							 optlen, false);
		break;

	case ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MAX:
		err = tls_opt_dtls_handshake_timeout_get(ctx, optval,
							 optlen, true);
		break;

	case ZSOCK_TLS_DTLS_CID_STATUS:
		err = tls_opt_dtls_connection_id_status_get(ctx, optval,
							    optlen);
		break;

	case ZSOCK_TLS_DTLS_CID_VALUE:
		err = tls_opt_dtls_connection_id_value_get(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_DTLS_PEER_CID_VALUE:
		err = tls_opt_dtls_peer_connection_id_value_get(ctx, optval,
								optlen);
		break;

	case ZSOCK_TLS_DTLS_HANDSHAKE_ON_CONNECT:
		err = tls_opt_dtls_handshake_on_connect_get(ctx, optval, optlen);
		break;
#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

	case ZSOCK_TLS_HANDSHAKE_ON_ACCEPT:
		err = tls_opt_handshake_on_accept_get(ctx, optval, optlen);
		break;

	default:
		/* Unknown or write-only option. */
		err = -ENOPROTOOPT;
		break;
	}

	if (err < 0) {
		errno = -err;
		return -1;
	}

	return 0;
}

static int set_timeout_opt(k_timeout_t *timeout, const void *optval,
			   net_socklen_t optlen)
{
	const struct zsock_timeval *tval = optval;

	if (optlen != sizeof(struct zsock_timeval)) {
		return -EINVAL;
	}

	if (tval->tv_sec == 0 && tval->tv_usec == 0) {
		*timeout = K_FOREVER;
	} else {
		*timeout = K_USEC(tval->tv_sec * 1000000ULL + tval->tv_usec);
	}

	return 0;
}

int ztls_setsockopt_ctx(struct tls_context *ctx, int level, int optname,
			const void *optval, net_socklen_t optlen)
{
	int err;

	/* Underlying socket is used in non-blocking mode, hence implement
	 * timeout at the TLS socket level.
	 */
	if ((level == ZSOCK_SOL_SOCKET) && (optname == ZSOCK_SO_SNDTIMEO)) {
		err = set_timeout_opt(&ctx->options.timeout_tx, optval, optlen);
		goto out;
	}

	if ((level == ZSOCK_SOL_SOCKET) && (optname == ZSOCK_SO_RCVTIMEO)) {
		err = set_timeout_opt(&ctx->options.timeout_rx, optval, optlen);
		goto out;
	}

	if (level != ZSOCK_SOL_TLS) {
		return zsock_setsockopt(ctx->sock, level, optname,
					optval, optlen);
	}

	switch (optname) {
	case ZSOCK_TLS_SEC_TAG_LIST:
		err =  tls_opt_sec_tag_list_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_HOSTNAME:
		err = tls_opt_hostname_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_CIPHERSUITE_LIST:
		err = tls_opt_ciphersuite_list_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_PEER_VERIFY:
		err = tls_opt_peer_verify_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_CERT_NOCOPY:
		err = tls_opt_cert_nocopy_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_DTLS_ROLE:
		err = tls_opt_dtls_role_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_ALPN_LIST:
		err = tls_opt_alpn_list_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_SESSION_CACHE:
		err = tls_opt_session_cache_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_SESSION_CACHE_PURGE:
		err = tls_opt_session_cache_purge_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_CERT_VERIFY_CALLBACK:
		err = tls_opt_cert_verify_callback_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_TRUSTED_CA_CALLBACK:
		err = tls_opt_trusted_ca_callback_set(ctx, optval, optlen);
		break;

#if defined(CONFIG_NET_SOCKETS_ENABLE_DTLS)
	case ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MIN:
		err = tls_opt_dtls_handshake_timeout_set(ctx, optval,
							 optlen, false);
		break;

	case ZSOCK_TLS_DTLS_HANDSHAKE_TIMEOUT_MAX:
		err = tls_opt_dtls_handshake_timeout_set(ctx, optval,
							 optlen, true);
		break;

	case ZSOCK_TLS_DTLS_CID:
		err = tls_opt_dtls_connection_id_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_DTLS_CID_VALUE:
		err = tls_opt_dtls_connection_id_value_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_DTLS_HANDSHAKE_ON_CONNECT:
		err = tls_opt_dtls_handshake_on_connect_set(ctx, optval, optlen);
		break;

#endif /* CONFIG_NET_SOCKETS_ENABLE_DTLS */

	case ZSOCK_TLS_HANDSHAKE_ON_ACCEPT:
		err = tls_opt_handshake_on_accept_set(ctx, optval, optlen);
		break;

	case ZSOCK_TLS_NATIVE:
		/* Option handled at the socket dispatcher level. */
		err = 0;
		break;

#if defined(CONFIG_NET_SOCKETS_TLS_SET_MAX_FRAGMENT_LENGTH)
	case ZSOCK_TLS_MAX_FRAGMENT_LENGTH:
		err = tls_opt_mfl_set(ctx, optval, optlen);
		break;
#endif

	default:
		/* Unknown or read-only option. */
		err = -ENOPROTOOPT;
		break;
	}

out:
	if (err < 0) {
		errno = -err;
		return -1;
	}

	return 0;
}

#if defined(CONFIG_NET_TEST)
mbedtls_ssl_context *ztls_get_mbedtls_ssl_context(int fd)
{
	struct tls_context *ctx;

	ctx = zvfs_get_fd_obj(fd, (const struct fd_op_vtable *)
					&tls_sock_fd_op_vtable, EBADF);
	if (ctx == NULL) {
		return NULL;
	}

	return &ctx->active_session->ssl;
}

uint32_t ztls_get_session_count(void)
{
	return k_mem_slab_num_used_get(&tls_session_contexts);
}

#endif /* CONFIG_NET_TEST */

#if defined(CONFIG_NET_SOCKETS_TEST_SESSION_CACHE)
int ztls_get_cached_session(int fd, mbedtls_ssl_session *session)
{
	struct net_sockaddr_storage peer_addr = { 0 };
	struct tls_context *ctx;
	net_socklen_t peer_addrlen = sizeof(peer_addr);
	int ret;

	ctx = zvfs_get_fd_obj(fd, (const struct fd_op_vtable *)&tls_sock_fd_op_vtable,
			      EBADF);
	if (ctx == NULL) {
		return -EBADF;
	}

	ret = zsock_getpeername(ctx->sock, net_sad(&peer_addr), &peer_addrlen);
	if (ret < 0) {
		return -errno;
	}

	return tls_session_get(net_sad(&peer_addr), tls_session_hostname(ctx), session);
}
#endif /* CONFIG_NET_SOCKETS_TEST_SESSION_CACHE */

static ssize_t tls_sock_read_vmeth(void *obj, void *buffer, size_t count)
{
	return ztls_recvfrom_ctx(obj, buffer, count, 0, NULL, 0);
}

static ssize_t tls_sock_write_vmeth(void *obj, const void *buffer,
				    size_t count)
{
	return ztls_sendto_ctx(obj, buffer, count, 0, NULL, 0);
}

static int tls_sock_poll_prepare_vmeth(void *obj, struct zvfs_pollfd *pfd,
				       struct k_poll_event **pev, struct k_poll_event *pev_end)
{
	return ztls_poll_prepare_ctx(obj, pfd, pev, pev_end);
}

static int tls_sock_poll_update_vmeth(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev)
{
	return ztls_poll_update_ctx(obj, pfd, pev);
}

static int tls_sock_poll_offload_vmeth(void *obj, struct zvfs_pollfd *fds, int nfds, int timeout)
{
	ARG_UNUSED(obj);
	return ztls_poll_offload(fds, nfds, timeout);
}

static int tls_sock_ioctl_vmeth(void *obj, unsigned int request, va_list args)
{
	struct tls_context *ctx = obj;

	switch (request) {
	/* fcntl() commands */
	case ZVFS_F_GETFL:
	case ZVFS_F_SETFL: {
		const struct fd_op_vtable *vtable;
		struct k_mutex *lock;
		void *fd_obj;
		int ret;

		fd_obj = zvfs_get_fd_obj_and_vtable(ctx->sock,
				(const struct fd_op_vtable **)&vtable, &lock);
		if (fd_obj == NULL) {
			errno = EBADF;
			return -1;
		}

		(void)k_mutex_lock(lock, K_FOREVER);

		/* Pass the call to the core socket implementation. */
		ret = vtable->ioctl(fd_obj, request, args);

		k_mutex_unlock(lock);

		return ret;
	}

	case ZFD_IOCTL_SET_LOCK: {
		struct k_mutex *lock;

		lock = va_arg(args, struct k_mutex *);

		ctx_set_lock(obj, lock);

		return 0;
	}

	default:
		errno = EOPNOTSUPP;
		return -1;
	}
}

static int tls_sock_shutdown_vmeth(void *obj, int how)
{
	struct tls_context *ctx = obj;
	int ret;

	ret = zsock_shutdown(ctx->sock, how);
	if ((ret == 0) && (how != ZSOCK_SHUT_WR) && (ctx->type == NET_SOCK_DGRAM)) {
		ctx->is_rx_shutdown = true;
	}

	return ret;
}

static int tls_sock_bind_vmeth(void *obj, const struct net_sockaddr *addr,
			       net_socklen_t addrlen)
{
	struct tls_context *ctx = obj;

	return zsock_bind(ctx->sock, addr, addrlen);
}

static int tls_sock_connect_vmeth(void *obj, const struct net_sockaddr *addr,
				  net_socklen_t addrlen)
{
	return ztls_connect_ctx(obj, addr, addrlen);
}

static int tls_sock_listen_vmeth(void *obj, int backlog)
{
	struct tls_context *ctx = obj;

	if (!TLS_ROLE_SERVER_SUPPORTED) {
		errno = EOPNOTSUPP;
		return -1;
	}

	ctx->is_listening = true;

	return zsock_listen(ctx->sock, backlog);
}

static int tls_sock_accept_vmeth(void *obj, struct net_sockaddr *addr,
				 net_socklen_t *addrlen)
{
	return ztls_accept_ctx(obj, addr, addrlen);
}

static ssize_t tls_sock_sendto_vmeth(void *obj, const void *buf, size_t len,
				     int flags,
				     const struct net_sockaddr *dest_addr,
				     net_socklen_t addrlen)
{
	return ztls_sendto_ctx(obj, buf, len, flags, dest_addr, addrlen);
}

static ssize_t tls_sock_sendmsg_vmeth(void *obj, const struct net_msghdr *msg,
				      int flags)
{
	return ztls_sendmsg_ctx(obj, msg, flags);
}

static ssize_t tls_sock_recvfrom_vmeth(void *obj, void *buf, size_t max_len,
				       int flags, struct net_sockaddr *src_addr,
				       net_socklen_t *addrlen)
{
	return ztls_recvfrom_ctx(obj, buf, max_len, flags,
				 src_addr, addrlen);
}

static int tls_sock_getsockopt_vmeth(void *obj, int level, int optname,
				     void *optval, net_socklen_t *optlen)
{
	return ztls_getsockopt_ctx(obj, level, optname, optval, optlen);
}

static int tls_sock_setsockopt_vmeth(void *obj, int level, int optname,
				     const void *optval, net_socklen_t optlen)
{
	return ztls_setsockopt_ctx(obj, level, optname, optval, optlen);
}

static int tls_sock_close2_vmeth(void *obj, int sock)
{
	return ztls_close_ctx(obj, sock);
}

static int tls_sock_getpeername_vmeth(void *obj, struct net_sockaddr *addr,
				      net_socklen_t *addrlen)
{
	struct tls_context *ctx = obj;

	return zsock_getpeername(ctx->sock, addr, addrlen);
}

static int tls_sock_getsockname_vmeth(void *obj, struct net_sockaddr *addr,
				      net_socklen_t *addrlen)
{
	struct tls_context *ctx = obj;

	return zsock_getsockname(ctx->sock, addr, addrlen);
}

static const struct socket_op_vtable tls_sock_fd_op_vtable = {
	.fd_vtable = {
		.read = tls_sock_read_vmeth,
		.write = tls_sock_write_vmeth,
		.close2 = tls_sock_close2_vmeth,
		.ioctl = tls_sock_ioctl_vmeth,
		.poll_prepare = tls_sock_poll_prepare_vmeth,
		.poll_update = tls_sock_poll_update_vmeth,
		.poll_offload = tls_sock_poll_offload_vmeth,
	},
	.shutdown = tls_sock_shutdown_vmeth,
	.bind = tls_sock_bind_vmeth,
	.connect = tls_sock_connect_vmeth,
	.listen = tls_sock_listen_vmeth,
	.accept = tls_sock_accept_vmeth,
	.sendto = tls_sock_sendto_vmeth,
	.sendmsg = tls_sock_sendmsg_vmeth,
	.recvfrom = tls_sock_recvfrom_vmeth,
	.getsockopt = tls_sock_getsockopt_vmeth,
	.setsockopt = tls_sock_setsockopt_vmeth,
	.getpeername = tls_sock_getpeername_vmeth,
	.getsockname = tls_sock_getsockname_vmeth,
};

static bool tls_is_supported(int family, int type, int proto)
{
	if (protocol_check(family, type, &proto) == 0) {
		return true;
	}

	return false;
}

/* Since both, TLS sockets and regular ones fall under the same address family,
 * it's required to process TLS first in order to capture socket calls which
 * create sockets for secure protocols. Every other call for NET_AF_INET/NET_AF_INET6
 * will be forwarded to regular socket implementation.
 */
BUILD_ASSERT(CONFIG_NET_SOCKETS_TLS_PRIORITY < CONFIG_NET_SOCKETS_PRIORITY_DEFAULT,
	     "CONFIG_NET_SOCKETS_TLS_PRIORITY have to be smaller than CONFIG_NET_SOCKETS_PRIORITY_DEFAULT");

NET_SOCKET_REGISTER(tls, CONFIG_NET_SOCKETS_TLS_PRIORITY, NET_AF_UNSPEC,
		    tls_is_supported, ztls_socket);
