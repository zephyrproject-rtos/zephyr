/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_quic, CONFIG_QUIC_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/random/random.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/socket_service.h>
#include <zephyr/net/quic.h>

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
#include <mbedtls/error.h>
#include <mbedtls/platform.h>
#include <mbedtls/ssl_cache.h>
#include <mbedtls/constant_time.h>

#include <psa/crypto.h>
#endif /* CONFIG_MBEDTLS */

#if defined(CONFIG_MBEDTLS_DEBUG)
#include <zephyr_mbedtls_priv.h>
#endif

#include "net_private.h"
#include "sockets_internal.h"
#include "tls_internal.h"
#include "quic_internal.h"
#include "quic_stats.h"

BUILD_ASSERT(CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL <= CONFIG_QUIC_STREAM_RX_BUFFER_SIZE,
	     "Flow control window must not exceed RX buffer size");
BUILD_ASSERT(CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE <= CONFIG_QUIC_STREAM_RX_BUFFER_SIZE,
	     "Peer-initiated bidi flow control window must not exceed RX buffer size");
BUILD_ASSERT(CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_UNI <= CONFIG_QUIC_STREAM_RX_BUFFER_SIZE,
	     "Peer-initiated uni flow control window must not exceed RX buffer size");

/* CSPRNG_NEEDED only pulls in an entropy driver where the platform has one.
 * Without it sys_csrand_get() silently degrades to the non-cryptographic
 * generator, which would make connection IDs and tokens predictable.
 */
BUILD_ASSERT(IS_ENABLED(CONFIG_CSPRNG_ENABLED) || IS_ENABLED(CONFIG_QUIC_ALLOW_NON_CSPRNG),
	     "QUIC needs a cryptographically secure RNG; this platform provides none. "
	     "Enable an entropy source, or CONFIG_QUIC_ALLOW_NON_CSPRNG for testing.");

#define SLAB_ALLOC_TIMEOUT K_MSEC(500)

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
struct quic_endpoint *endpoint_alloc_from_slab_debug(struct k_mem_slab *slab,
						     k_timeout_t timeout,
						     const char *caller, int line);
#define endpoint_alloc_from_slab(_slab, _timeout)			\
	endpoint_alloc_from_slab_debug(_slab, _timeout, __func__, __LINE__)
#endif /* CONFIG_QUIC_LOG_LEVEL_DBG */

static struct quic_context contexts[CONFIG_QUIC_MAX_CONTEXTS];
static K_MUTEX_DEFINE(contexts_lock);

static const struct socket_op_vtable quic_ctx_fd_op_vtable;
static const struct socket_op_vtable quic_stream_fd_op_vtable;

static enum quic_stream_states quic_stream_get_state(struct quic_stream *stream);
static const struct smf_state quic_stream_bidirectional_states[];

K_MEM_SLAB_DEFINE_STATIC_TYPE(endpoints_slab, struct quic_endpoint,
			      CONFIG_QUIC_MAX_ENDPOINTS);
static struct quic_endpoint *endpoints[CONFIG_QUIC_MAX_ENDPOINTS];
static K_MUTEX_DEFINE(endpoints_lock);

static struct quic_stream streams[CONFIG_QUIC_MAX_STREAMS_BIDI +
				  CONFIG_QUIC_MAX_STREAMS_UNI];
static K_MUTEX_DEFINE(streams_lock);
ZTESTABLE_STATIC struct quic_context *quic_get_context(int sock);

static int connection_ids;

static void quic_svc_handler(struct net_socket_service_event *pev);

#if defined(CONFIG_QUIC_TLS_DEBUG_KEYLOG)
static void quic_log_tls_secret(const char *label,
				const uint8_t *client_random,
				const uint8_t *secret,
				size_t secret_len);
#else
static inline void quic_log_tls_secret(const char *label,
				       const uint8_t *client_random,
				       const uint8_t *secret,
				       size_t secret_len)
{
	ARG_UNUSED(label);
	ARG_UNUSED(client_random);
	ARG_UNUSED(secret);
	ARG_UNUSED(secret_len);
}
#endif /* CONFIG_QUIC_TLS_DEBUG_KEYLOG */

#if defined(CONFIG_NET_IPV4)
#define QUIC_IPV4_SVC_POLL_COUNT CONFIG_QUIC_MAX_ENDPOINTS
NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(svc4, quic_svc_handler,
				      QUIC_IPV4_SVC_POLL_COUNT);
static struct zsock_pollfd quic_ipv4_pollfds[QUIC_IPV4_SVC_POLL_COUNT];
#else
#define QUIC_IPV4_SVC_POLL_COUNT 0
#endif

#if defined(CONFIG_NET_IPV6)
#define QUIC_IPV6_SVC_POLL_COUNT CONFIG_QUIC_MAX_ENDPOINTS
NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(svc6, quic_svc_handler,
				      QUIC_IPV6_SVC_POLL_COUNT);
static struct zsock_pollfd quic_ipv6_pollfds[QUIC_IPV6_SVC_POLL_COUNT];
#else
#define QUIC_IPV6_SVC_POLL_COUNT 0
#endif

#if defined(CONFIG_NET_STATISTICS_QUIC)
static struct net_stats_quic_global quic_stats_vars;
struct net_stats_quic_global *quic_stats = &quic_stats_vars;

static uint64_t quic_stats_uptime_ms(void)
{
	int64_t uptime_ms = k_uptime_get();

	return uptime_ms > 0 ? (uint64_t)uptime_ms : 0U;
}

#if defined(CONFIG_QUIC_STATS_HISTORY)
static struct quic_closed_context_stats quic_closed_contexts[CONFIG_QUIC_STATS_HISTORY_SIZE];
static size_t quic_closed_contexts_next;
static size_t quic_closed_contexts_count;
static K_MUTEX_DEFINE(quic_closed_contexts_lock);

static bool quic_prepare_closed_context_stats(struct quic_context *ctx,
					      struct quic_closed_context_stats *stats)
{
	if (ctx->is_listening) {
		return false;
	}

	memset(stats, 0, sizeof(*stats));

	stats->id = ctx->id;
	stats->error_code = ctx->error_code;
	stats->is_server = ctx->stats_is_server;
	stats->valid = true;

	if (ctx->stats_metadata_valid) {
		memcpy(&stats->local_addr, &ctx->stats_local_addr, sizeof(stats->local_addr));
		memcpy(&stats->remote_addr, &ctx->stats_remote_addr, sizeof(stats->remote_addr));
	}

	return true;
}

static void quic_store_closed_context_stats(struct quic_context *ctx,
					    struct quic_closed_context_stats *stats)
{
	if (!stats->valid) {
		return;
	}

	stats->stats = ctx->stats;
	stats->duration_ms = quic_stats_uptime_ms();

	if (stats->duration_ms > ctx->stats_started_at_ms) {
		stats->duration_ms -= ctx->stats_started_at_ms;
	} else {
		stats->duration_ms = 0U;
	}

	k_mutex_lock(&quic_closed_contexts_lock, K_FOREVER);

	quic_closed_contexts[quic_closed_contexts_next] = *stats;
	quic_closed_contexts_next =
		(quic_closed_contexts_next + 1U) % ARRAY_SIZE(quic_closed_contexts);
	quic_closed_contexts_count = MIN(quic_closed_contexts_count + 1U,
					 ARRAY_SIZE(quic_closed_contexts));

	k_mutex_unlock(&quic_closed_contexts_lock);
}

void quic_closed_context_stats_foreach(quic_closed_context_stats_cb_t cb, void *user_data)
{
	struct quic_closed_context_stats snapshot[CONFIG_QUIC_STATS_HISTORY_SIZE];
	size_t count;

	if (cb == NULL) {
		return;
	}

	k_mutex_lock(&quic_closed_contexts_lock, K_FOREVER);

	count = quic_closed_contexts_count;

	for (size_t i = 0; i < count; i++) {
		size_t idx;

		idx = (quic_closed_contexts_next + ARRAY_SIZE(quic_closed_contexts) - 1U - i) %
			ARRAY_SIZE(quic_closed_contexts);

		snapshot[i] = quic_closed_contexts[idx];
	}

	k_mutex_unlock(&quic_closed_contexts_lock);

	for (size_t i = 0; i < count; i++) {
		if (snapshot[i].valid) {
			cb(&snapshot[i], user_data);
		}
	}
}
#endif /* CONFIG_QUIC_STATS_HISTORY */

static void quic_stats_set_context_metadata(struct quic_context *ctx,
					    const struct quic_endpoint *ep)
{
	ctx->stats_is_server = ep->is_server;
	memcpy(&ctx->stats_local_addr, &ep->local_addr, sizeof(ctx->stats_local_addr));
	memcpy(&ctx->stats_remote_addr, &ep->remote_addr, sizeof(ctx->stats_remote_addr));
	ctx->stats_metadata_valid = true;
}
#endif /* CONFIG_NET_STATISTICS_QUIC */

static K_FIFO_DEFINE(quic_queue);
static struct k_work_q quic_recovery_work_q;
static K_KERNEL_STACK_DEFINE(quic_recovery_work_q_stack,
			     CONFIG_QUIC_SERVICE_STACK_SIZE);

enum quic_header_type {
	QUIC_HEADER_TYPE_INVALID = 0,
	QUIC_HEADER_TYPE_LONG,
	QUIC_HEADER_TYPE_SHORT,
};

struct quic_pkt {
	/**
	 * The fifo is used to pass data from socket service handler
	 * to QUIC handler thread. The quic_pkt is queued via fifo
	 * to the QUIC processing thread.
	 */
	intptr_t fifo;

	/** Slab pointer from where it belongs to */
	struct k_mem_slab *slab;

	/** Endpoint information */
	struct quic_endpoint *ep;

	/** Original endpoint information (in case of server ep which
	 * accepts a new connection).
	 */
	struct quic_endpoint *old_ep;

	/** Reference counter */
	atomic_t atomic_ref;

	/** Header type */
	enum quic_header_type htype;

	/** Packet type */
	enum quic_packet_type ptype;

	/** Packet number */
	uint64_t pkt_num;

	/** Packet number offset */
	size_t pn_offset;

	/** Packet data payload offset */
	size_t pos;

	/** Packet type specific bits */
	int type_bits;

	/** Packet payload length */
	size_t len;

	/** Packet total length */
	size_t total_len;

	/** Pending datagram we have received on this endpoint but not yet
	 * processed.
	 */
	uint8_t data[CONFIG_QUIC_ENDPOINT_PENDING_DATA_LEN];
};

#define QUIC_SLAB_DEFINE(name, count) \
	K_MEM_SLAB_DEFINE_STATIC_TYPE(name, struct quic_pkt, count);

QUIC_SLAB_DEFINE(quic_pkts, CONFIG_QUIC_PKT_COUNT);

/* Declaration of possible states */
enum quic_stream_states {
	STATE_READY,
	STATE_SEND,
	STATE_DATA_SENT,
	STATE_DATA_RECVD,
	STATE_RESET_SENT,
	STATE_RESET_RECVD,
	STATE_RECV,
	STATE_SIZE_KNOWN,
	STATE_DATA_READ,
	STATE_RESET_READ,
};

ZTESTABLE_STATIC int quic_put_varint(uint8_t *buf, size_t buf_len, uint64_t val);
static struct quic_context *quic_find_context(struct quic_endpoint *ep);
ZTESTABLE_STATIC struct quic_stream *quic_find_stream(struct quic_context *ctx,
						      struct quic_endpoint *ep,
						      uint64_t stream_id);
static struct quic_stream *quic_create_stream_from_peer(struct quic_context *ctx,
							struct quic_endpoint *ep,
							uint64_t stream_id);
ZTESTABLE_STATIC int quic_stream_receive_data(struct quic_stream *stream,
					      uint64_t offset,
					      const uint8_t *data,
					      size_t len,
					      bool is_fin);
static struct quic_stream *quic_find_stream_by_id(struct quic_endpoint *ep,
						  uint64_t stream_id);
static struct quic_endpoint *quic_stream_endpoint_get(struct quic_stream *stream);
static void quic_tls_cleanup(struct quic_tls_context *tls);
static struct quic_tls_context *tls_init(struct quic_endpoint *ep);
static int quic_handshake_complete(struct quic_endpoint *ep);
static void quic_stream_flush_queue(struct quic_stream *stream);
static int quic_endpoint_send_connection_close(struct quic_endpoint *ep,
					       uint64_t error_code,
					       const char *reason);
static int quic_endpoint_send_transport_close(struct quic_endpoint *ep,
					      uint64_t error_code,
					      uint64_t frame_type,
					      const char *reason);
static int quic_endpoint_send_application_close(struct quic_endpoint *ep,
						uint64_t error_code,
						const char *reason);
static void quic_recovery_release_work_handler(struct k_work *work);
ZTESTABLE_STATIC void quic_recovery_begin_shutdown(struct quic_endpoint *ep);
static int derive_application_secrets(struct quic_tls_context *ctx);
static int quic_send_max_data(struct quic_endpoint *ep);
static int quic_send_max_stream_data(struct quic_endpoint *ep,
				     struct quic_stream *stream);
static int quic_send_max_streams(struct quic_endpoint *ep, bool bidi);
static uint64_t quic_base_pto_ms(const struct quic_endpoint *ep);
ZTESTABLE_STATIC int64_t quic_endpoint_idle_timeout_ms(const struct quic_endpoint *ep);
static int quic_send_data_blocked(struct quic_endpoint *ep);
static int quic_send_stream_data_blocked(struct quic_endpoint *ep,
					 struct quic_stream *stream);
static void quic_pto_work_handler(struct k_work *work);
static int quic_send_packet_from_txbuf(struct quic_endpoint *ep,
				       enum quic_secret_level level,
				       size_t payload_len,
				       size_t target_datagram_len,
				       bool dont_fragment,
				       bool dplpmtud_probe);
static int quic_send_packet_from_txbuf_ex(struct quic_endpoint *ep,
					  enum quic_secret_level level,
					  size_t payload_len,
					  size_t target_datagram_len,
					  bool dont_fragment,
					  bool dplpmtud_probe,
					  uint64_t *sent_pn_out);
static int quic_send_packet_sg(struct quic_endpoint *ep,
			       enum quic_secret_level level,
			       const uint8_t *hdr, size_t hdr_len,
			       const uint8_t *data, size_t data_len,
			       uint64_t *sent_pn_out);
static int quic_send_packet_with_pn(struct quic_endpoint *ep,
				    enum quic_secret_level level,
				    const uint8_t *payload,
				    size_t payload_len,
				    uint64_t *sent_pn_out);
ZTESTABLE_STATIC int quic_send_packet(struct quic_endpoint *ep,
				      enum quic_secret_level level,
				      const uint8_t *payload,
				      size_t payload_len);
static int quic_send_streams_blocked(struct quic_endpoint *ep, bool bidi, uint64_t limit);
static int quic_send_reset_stream(struct quic_endpoint *ep, uint64_t stream_id,
				  uint64_t error_code, uint64_t final_size);
static bool quic_stream_reset_sending(struct quic_endpoint *ep, struct quic_stream *stream,
				      uint64_t *error_code, uint64_t *final_size);
static int quic_send_stop_sending(struct quic_endpoint *ep,
				  uint64_t stream_id,
				  uint64_t error_code);
int quic_flush_deferred_crypto(struct quic_endpoint *ep);
ZTESTABLE_STATIC void quic_dplpmtud_refresh_state(struct quic_endpoint *ep);
ZTESTABLE_STATIC void quic_dplpmtud_on_probe_acked(struct quic_endpoint *ep,
						   uint16_t probe_size);
ZTESTABLE_STATIC void quic_dplpmtud_on_probe_lost(struct quic_endpoint *ep,
						  uint16_t probe_size);
static uint16_t quic_get_local_max_udp_payload_size(struct quic_endpoint *ep);
static int quic_dplpmtud_maybe_probe(struct quic_endpoint *ep);
static void quic_dplpmtud_update_limit_locked(struct quic_endpoint *ep);
static void quic_dplpmtud_on_probe_acked_locked(struct quic_endpoint *ep,
						uint16_t probe_size);
static void quic_dplpmtud_on_probe_lost_locked(struct quic_endpoint *ep,
					       uint16_t probe_size);
ZTESTABLE_STATIC bool quic_early_data_is_armed(const struct quic_endpoint *ep);
ZTESTABLE_STATIC enum quic_secret_level quic_stream_send_level(const struct quic_endpoint *ep);

#if defined(CONFIG_NET_STATISTICS_QUIC)
static struct net_stats_quic *quic_stats_get_for_ep(struct quic_endpoint *ep)
{
	struct quic_context *ctx;

	if (ep == NULL) {
		return NULL;
	}

	ctx = quic_find_context(ep);
	if (ctx != NULL) {
		if (ep->parent != NULL && ctx->is_listening) {
			return &ep->stats;
		}

		return &ctx->stats;
	}

	return &ep->stats;
}

static void quic_stats_merge_endpoint(struct quic_context *ctx,
				      struct quic_endpoint *ep)
{
	struct net_stats_quic *dst;
	struct net_stats_quic *src;

	if (ctx == NULL || ep == NULL) {
		return;
	}

	dst = &ctx->stats;
	src = &ep->stats;

#define QUIC_STATS_MERGE(field) dst->field += src->field
	QUIC_STATS_MERGE(handshake_init_rx);
	QUIC_STATS_MERGE(handshake_init_tx);
	QUIC_STATS_MERGE(handshake_resp_rx);
	QUIC_STATS_MERGE(handshake_resp_tx);
	QUIC_STATS_MERGE(invalid_handshake);
	QUIC_STATS_MERGE(peer_not_found);
	QUIC_STATS_MERGE(invalid_packet);
	QUIC_STATS_MERGE(invalid_key);
	QUIC_STATS_MERGE(invalid_packet_len);
	QUIC_STATS_MERGE(decrypt_failed);
	QUIC_STATS_MERGE(drop_rx);
	QUIC_STATS_MERGE(drop_tx);
	QUIC_STATS_MERGE(alloc_failed);
	QUIC_STATS_MERGE(valid_rx);
	QUIC_STATS_MERGE(valid_tx);
#undef QUIC_STATS_MERGE

	memset(src, 0, sizeof(*src));
}

#define QUIC_EP_STAT_INC(ep, field)					\
	do {								\
		struct net_stats_quic *__stats = quic_stats_get_for_ep(ep); \
									\
		if (__stats != NULL) {					\
			__stats->field++;				\
		}							\
	} while (false)
#else
static void quic_stats_merge_endpoint(struct quic_context *ctx,
				      struct quic_endpoint *ep)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(ep);
}

#define QUIC_EP_STAT_INC(ep, field) do { } while (false)
#endif /* CONFIG_NET_STATISTICS_QUIC */

#define QUIC_TOKEN_FORMAT_VERSION 1
#define QUIC_TOKEN_NONCE_LEN 8
#define QUIC_TOKEN_TAG_LEN 16
#define QUIC_TOKEN_SECRET_LEN QUIC_HASH_SHA2_256_LEN
#define QUIC_TOKEN_FIXED_PART_LEN (1 + 1 + 1 + 1 + sizeof(uint64_t) + QUIC_TOKEN_NONCE_LEN)

struct quic_token_cache_entry {
	struct net_sockaddr_storage remote_addr;
	uint8_t token[CONFIG_QUIC_TOKEN_MAX_LEN];
	uint16_t token_len;
	bool valid;
};

/* Nonce of an address validation token that has already been accepted. */
struct quic_token_seen_entry {
	uint8_t nonce[QUIC_TOKEN_NONCE_LEN];
	uint64_t expires_at_sec;
	bool valid;
};

static uint8_t quic_token_secret[QUIC_TOKEN_SECRET_LEN];
static struct quic_token_cache_entry quic_token_cache[CONFIG_QUIC_TOKEN_CACHE_SIZE];
/* Protected by quic_token_lock together with quic_token_cache[] updates. */
static size_t quic_token_cache_replace_idx;
static K_MUTEX_DEFINE(quic_token_lock);

static struct quic_token_seen_entry quic_token_seen[CONFIG_QUIC_TOKEN_REPLAY_CACHE_SIZE];
static size_t quic_token_seen_replace_idx;
static K_MUTEX_DEFINE(quic_token_seen_lock);

ZTESTABLE_STATIC bool quic_token_claim_nonce(const uint8_t *nonce, uint64_t expires_at_sec);

static int quic_get_by_ep(struct quic_endpoint *ep)
{
	return ep->slab_index;
}

static int quic_get_by_conn(struct quic_context *ctx)
{
	if (!IS_ARRAY_ELEMENT(contexts, ctx)) {
		return -1;
	}

	return ARRAY_INDEX(contexts, ctx);
}

static int quic_get_by_stream(struct quic_stream *stream)
{
	if (!IS_ARRAY_ELEMENT(streams, stream)) {
		return -1;
	}

	return ARRAY_INDEX(streams, stream);
}

/* Helper to zero out sensitive data in a way that prevents compiler
 * optimizations from removing the clearing.
 */
#define crypto_zero(dest, len) mbedtls_platform_zeroize(dest, len)

static void quic_pkt_unref(struct quic_pkt *pkt)
{
	atomic_val_t ref;

	if (pkt == NULL) {
		return;
	}

	do {
		ref = atomic_get(&pkt->atomic_ref);
		if (ref == 0) {
			return;
		}
	} while (!atomic_cas(&pkt->atomic_ref, ref, ref - 1));

	if (ref > 1) {
		return;
	}

	k_mem_slab_free(pkt->slab, (void *)pkt);
}

static struct quic_pkt *quic_pkt_alloc(struct k_mem_slab *slab, k_timeout_t timeout)
{
	struct quic_pkt *pkt;
	int ret;

	if (k_is_in_isr()) {
		timeout = K_NO_WAIT;
	}

	ret = k_mem_slab_alloc(slab, (void **)&pkt, timeout);
	if (ret != 0) {
		return NULL;
	}

	memset(pkt, 0, sizeof(struct quic_pkt));

	pkt->atomic_ref = ATOMIC_INIT(1);
	pkt->slab = slab;

	return pkt;
}

ZTESTABLE_STATIC uint64_t quic_stream_local_rx_limit(const struct quic_endpoint *ep,
						     int stream_type)
{
	bool is_bidi;
	bool local_initiated;

	if (ep == NULL) {
		return 0;
	}

	is_bidi = (stream_type & QUIC_STREAM_UNIDIRECTIONAL) == 0;
	local_initiated = ((stream_type & QUIC_STREAM_SERVER) != 0) == ep->is_server;

	if (!is_bidi) {
		return local_initiated ? 0 : CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_UNI;
	}

	return local_initiated ? CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL :
				 CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE;
}

#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
static bool quic_endpoint_requires_amp_limit(const struct quic_endpoint *ep)
{
	return ep != NULL && ep->is_server && ep->parent != NULL &&
	       !ep->anti_amplification.validated;
}
#endif

ZTESTABLE_STATIC void quic_endpoint_note_unvalidated_rx(struct quic_endpoint *ep,
							size_t bytes)
{
#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
	if (!quic_endpoint_requires_amp_limit(ep) || bytes == 0U) {
		return;
	}

	if (bytes >= UINT32_MAX - ep->anti_amplification.bytes_received) {
		ep->anti_amplification.bytes_received = UINT32_MAX;
	} else {
		ep->anti_amplification.bytes_received += (uint32_t)bytes;
	}
#else
	ARG_UNUSED(ep);
	ARG_UNUSED(bytes);
#endif
}

ZTESTABLE_STATIC bool quic_endpoint_can_send_unvalidated(const struct quic_endpoint *ep,
							 size_t bytes)
{
#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
	uint64_t budget;
	uint64_t bytes_sent;

	if (!quic_endpoint_requires_amp_limit(ep)) {
		return true;
	}

	budget = (uint64_t)ep->anti_amplification.bytes_received * 3U;
	bytes_sent = ep->anti_amplification.bytes_sent;

	if (bytes_sent > budget) {
		return false;
	}

	return (uint64_t)bytes <= budget - bytes_sent;
#else
	ARG_UNUSED(ep);
	ARG_UNUSED(bytes);
	return true;
#endif
}

static void quic_endpoint_note_unvalidated_tx(struct quic_endpoint *ep, size_t bytes)
{
#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
	if (!quic_endpoint_requires_amp_limit(ep) || bytes == 0U) {
		return;
	}

	if (bytes >= UINT32_MAX - ep->anti_amplification.bytes_sent) {
		ep->anti_amplification.bytes_sent = UINT32_MAX;
	} else {
		ep->anti_amplification.bytes_sent += (uint32_t)bytes;
	}
#else
	ARG_UNUSED(ep);
	ARG_UNUSED(bytes);
#endif
}

static void quic_endpoint_validate_address(struct quic_endpoint *ep)
{
#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
	int ret;

	if (ep == NULL || !ep->is_server || ep->parent == NULL ||
	    ep->anti_amplification.validated) {
		return;
	}

	ep->anti_amplification.validated = true;

	NET_DBG("[EP:%p/%d] Peer address validated after %" PRIu32
		" RX bytes and %" PRIu32 " TX bytes",
		ep, quic_get_by_ep(ep),
		ep->anti_amplification.bytes_received,
		ep->anti_amplification.bytes_sent);

	ret = quic_flush_deferred_crypto(ep);
	if (ret < 0) {
		NET_WARN("[EP:%p/%d] Failed to flush deferred CRYPTO after "
			 "address validation (%d)",
			 ep, quic_get_by_ep(ep), ret);
	}
#else
	ARG_UNUSED(ep);
#endif
}

ZTESTABLE_STATIC int quic_build_version_negotiation_packet(uint8_t *out,
							   size_t out_len,
							   const uint8_t *peer_scid,
							   uint8_t peer_scid_len,
							   const uint8_t *peer_dcid,
							   uint8_t peer_dcid_len)
{
	size_t pos = 0;
	uint8_t first_byte = 0;

	if (out == NULL ||
	    (peer_scid == NULL && peer_scid_len > 0U) ||
	    (peer_dcid == NULL && peer_dcid_len > 0U)) {
		return -EINVAL;
	}

	if (peer_scid_len > MAX_CONN_ID_LEN || peer_dcid_len > MAX_CONN_ID_LEN) {
		return -EINVAL;
	}

	if (out_len < 1 + sizeof(uint32_t) + 1 + peer_scid_len + 1 +
		      peer_dcid_len + sizeof(uint32_t)) {
		return -ENOBUFS;
	}

	sys_rand_get(&first_byte, sizeof(first_byte));
	out[pos++] = 0xc0 | (first_byte & 0x3f);

	out[pos++] = 0x00;
	out[pos++] = 0x00;
	out[pos++] = 0x00;
	out[pos++] = 0x00;

	out[pos++] = peer_scid_len;
	if (peer_scid_len > 0U) {
		memcpy(&out[pos], peer_scid, peer_scid_len);
	}
	pos += peer_scid_len;

	out[pos++] = peer_dcid_len;
	if (peer_dcid_len > 0U) {
		memcpy(&out[pos], peer_dcid, peer_dcid_len);
	}
	pos += peer_dcid_len;

	out[pos++] = (QUIC_VERSION_1 >> 24) & 0xff;
	out[pos++] = (QUIC_VERSION_1 >> 16) & 0xff;
	out[pos++] = (QUIC_VERSION_1 >> 8) & 0xff;
	out[pos++] = QUIC_VERSION_1 & 0xff;

	return (int)pos;
}

static int quic_send_version_negotiation(struct quic_endpoint *ep,
					 const struct net_sockaddr *addr,
					 net_socklen_t addrlen,
					 const uint8_t *peer_scid,
					 uint8_t peer_scid_len,
					 const uint8_t *peer_dcid,
					 uint8_t peer_dcid_len)
{
	uint8_t packet[1 + sizeof(uint32_t) + 1 + MAX_CONN_ID_LEN + 1 +
		       MAX_CONN_ID_LEN + sizeof(uint32_t)];
	ssize_t sent;
	int ret;

	if (ep == NULL || addr == NULL) {
		return -EINVAL;
	}

	ret = quic_build_version_negotiation_packet(packet, sizeof(packet),
						     peer_scid, peer_scid_len,
						     peer_dcid, peer_dcid_len);
	if (ret < 0) {
		return ret;
	}

	sent = zsock_sendto(ep->sock, packet, ret, 0, addr, addrlen);
	if (sent < 0) {
		return -errno;
	}

	if (sent != ret) {
		NET_WARN("[EP:%p/%d] Partial Version Negotiation send: %zd of %d bytes",
			 ep, quic_get_by_ep(ep), sent, ret);
		return -EIO;
	}

	NET_DBG("[EP:%p/%d] Sent Version Negotiation packet", ep, quic_get_by_ep(ep));

	return 0;
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static int quic_endpoint_unref_debug(struct quic_endpoint *ep,
				     const char *caller, int line);
#define quic_endpoint_unref(ep) quic_endpoint_unref_debug(ep, __func__, __LINE__)
#else
static int quic_endpoint_unref(struct quic_endpoint *ep);
#endif

static void quic_tls_cleanup(struct quic_tls_context *tls);

static int quic_decode_len(uint8_t byte)
{
	return (int)(1 << (byte >> 6));
}

static int quic_encode_len(uint8_t len)
{
	return (int)((LOG2(len) & 0x3) << 6);
}

ZTESTABLE_STATIC int quic_get_len(const uint8_t *buf, size_t buf_len, uint64_t *len)
{
	uint32_t first_byte;

	if (buf == NULL || len == NULL || buf_len == 0U) {
		return -EINVAL;
	}

	first_byte = buf[0] & 0x3f;

	switch (quic_decode_len(buf[0])) {
	case 1:
		*len = first_byte;
		return 1;

	case 2:
		if (buf_len < 2) {
			return -EINVAL;
		}

		*len = (first_byte << 8) | buf[1];
		return 2;

	case 4:
		if (buf_len < 4) {
			return -EINVAL;
		}

		*len = (first_byte << 24) | (buf[1] << 16) |
		       (buf[2] << 8) | buf[3];
		return 4;

	case 8:
		if (buf_len < 8) {
			return -EINVAL;
		}

		*len = ((uint64_t)first_byte << 56) | ((uint64_t)buf[1] << 48) |
		       ((uint64_t)buf[2] << 40) | ((uint64_t)buf[3] << 32) |
		       ((uint64_t)buf[4] << 24) | ((uint64_t)buf[5] << 16) |
		       ((uint64_t)buf[6] << 8) | (uint64_t)buf[7];
		return 8;

	default:
		break;
	}

	return -EINVAL;
}

static int quic_get_varint_size(uint64_t val)
{
	if (val < 0x40) {
		return 1;
	} else if (val < 0x4000) {
		return 2;
	} else if (val < 0x40000000) {
		return 4;
	}

	return 8;
}

ZTESTABLE_STATIC int quic_put_len(uint8_t *buf, size_t buf_len, uint64_t len)
{
	switch (quic_get_varint_size(len)) {
	case 1:
		if (buf_len < 1) {
			return -EINVAL;
		}

		buf[0] = (uint8_t)(len & 0x3f);
		return 0;

	case 2:
		if (buf_len < 2) {
			return -EINVAL;
		}

		buf[0] = (uint8_t)(((len >> 8) & 0x3f) | quic_encode_len(2));
		buf[1] = (uint8_t)(len & 0xff);
		return 0;

	case 4:
		if (buf_len < 4) {
			return -EINVAL;
		}

		buf[0] = (uint8_t)(((len >> 24) & 0x3f) | quic_encode_len(4));
		buf[1] = (uint8_t)((len >> 16) & 0xff);
		buf[2] = (uint8_t)((len >> 8) & 0xff);
		buf[3] = (uint8_t)(len & 0xff);
		return 0;

	case 8:
		if (buf_len < 8) {
			return -EINVAL;
		}

		buf[0] = (uint8_t)(((len >> 56) & 0x3f) | quic_encode_len(8));
		buf[1] = (uint8_t)((len >> 48) & 0xff);
		buf[2] = (uint8_t)((len >> 40) & 0xff);
		buf[3] = (uint8_t)((len >> 32) & 0xff);
		buf[4] = (uint8_t)((len >> 24) & 0xff);
		buf[5] = (uint8_t)((len >> 16) & 0xff);
		buf[6] = (uint8_t)((len >> 8) & 0xff);
		buf[7] = (uint8_t)(len & 0xff);
		return 0;

	default:
		break;
	}

	return -EINVAL;
}

static int pollfd_try_add(net_sa_family_t family, int sock)
{
#if defined(CONFIG_NET_IPV4)
	if (family == NET_AF_INET) {
		ARRAY_FOR_EACH_PTR(quic_ipv4_pollfds, sockfd) {
			if (sockfd->fd == -1) {
				sockfd->fd = sock;
				sockfd->events = ZSOCK_POLLIN;

				return 0;
			}
		}
	}
#endif

#if defined(CONFIG_NET_IPV6)
	if (family == NET_AF_INET6) {
		ARRAY_FOR_EACH_PTR(quic_ipv6_pollfds, sockfd) {
			if (sockfd->fd == -1) {
				sockfd->fd = sock;
				sockfd->events = ZSOCK_POLLIN;

				return 0;
			}
		}
	}
#endif

	return -ENOMEM;
}

/*
 * Report a failed key import. Running out of PSA key slots is a
 * configuration problem that is otherwise hard to tell from the log, so
 * name it.
 */
static void quic_log_key_import_failure(const char *what, psa_status_t status)
{
	if (status == PSA_ERROR_INSUFFICIENT_MEMORY) {
		NET_ERR("Failed to import %s key: no free PSA key slot, "
			"see CONFIG_MBEDTLS_PSA_KEY_SLOT_COUNT", what);
	} else {
		NET_ERR("Failed to import %s key: %d", what, status);
	}
}

/*
 * Cleanup helper to call when destroying context or switching keys.
 * Destroys all PSA keys and clears sensitive data.
 */
ZTESTABLE_STATIC void quic_crypto_context_destroy(struct quic_crypto_context *ctx)
{
	if (ctx == NULL || !ctx->initialized) {
		return;
	}

	/* Destroy TX keys */
	if (ctx->tx.hp.initialized) {
		psa_destroy_key(ctx->tx.hp.key_id);
		ctx->tx.hp.initialized = false;
	}

	if (ctx->tx.pp.initialized) {
		psa_destroy_key(ctx->tx.pp.key_id);
		/* Clear IV */
		memset(ctx->tx.pp.iv, 0, sizeof(ctx->tx.pp.iv));
		ctx->tx.pp.initialized = false;
	}

	/* Destroy RX keys */
	if (ctx->rx.hp.initialized) {
		psa_destroy_key(ctx->rx.hp.key_id);
		ctx->rx.hp.initialized = false;
	}

	if (ctx->rx.pp.initialized) {
		psa_destroy_key(ctx->rx.pp.key_id);
		memset(ctx->rx.pp.iv, 0, sizeof(ctx->rx.pp.iv));
		ctx->rx.pp.initialized = false;
	}

	ctx->initialized = false;
}

/*
 * Discard the keys of one encryption level for the rest of the connection
 * (RFC 9001 ch. 4.9). Unlike a plain destroy this is remembered, so the
 * level is not set up again and late packets for it are dropped.
 */
static void quic_crypto_context_discard(struct quic_crypto_context *ctx)
{
	quic_crypto_context_destroy(ctx);
	ctx->discarded = true;
}

/*
 * Destroy the key update state: the previous- and next-generation RX keys
 * and the current traffic secrets, which could otherwise be used to derive
 * every future generation.
 */
ZTESTABLE_STATIC void quic_key_update_destroy(struct quic_key_update *ku)
{
	if (ku->prev_rx_pp.initialized) {
		psa_destroy_key(ku->prev_rx_pp.key_id);
	}

	if (ku->next_rx_pp.initialized) {
		psa_destroy_key(ku->next_rx_pp.key_id);
	}

	crypto_zero(&ku->prev_rx_pp, sizeof(ku->prev_rx_pp));
	crypto_zero(&ku->next_rx_pp, sizeof(ku->next_rx_pp));
	crypto_zero(ku->next_rx_secret, sizeof(ku->next_rx_secret));
	crypto_zero(ku->rx_secret, sizeof(ku->rx_secret));
	crypto_zero(ku->tx_secret, sizeof(ku->tx_secret));
	ku->initialized = false;
}

/*
 * HKDF-Extract (RFC 5869 Section 2.2)
 * PRK = HMAC-Hash(salt, IKM)
 */
static int quic_hkdf_extract_ex(psa_algorithm_t hash_alg,
				const uint8_t *salt, size_t salt_len,
				const uint8_t *ikm, size_t ikm_len,
				uint8_t *prk, size_t prk_len)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id = 0;
	psa_status_t status;
	size_t output_length;
	uint8_t zero_salt[QUIC_HASH_MAX_LEN] = {0};

	/* If salt is NULL/empty, use zeros of hash length */
	if (salt == NULL || salt_len == 0) {
		salt = zero_salt;
		salt_len = PSA_HASH_LENGTH(hash_alg);
	}

	/* Import salt as HMAC key */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
	psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(hash_alg));
	psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);

	status = psa_import_key(&attributes, salt, salt_len, &key_id);
	if (status != PSA_SUCCESS) {
		return -EIO;
	}

	/* Compute HMAC: PRK = HMAC-Hash(salt, IKM) */
	status = psa_mac_compute(key_id, PSA_ALG_HMAC(hash_alg),
				 ikm, ikm_len,
				 prk, prk_len, &output_length);

	psa_destroy_key(key_id);

	if (status != PSA_SUCCESS || output_length != prk_len) {
		return -EIO;
	}

	return 0;
}

static bool quic_token_copy_addr(uint8_t *dst, size_t dst_len,
				 const struct net_sockaddr *addr,
				 size_t *addr_len)
{
	switch (addr->sa_family) {
	case NET_AF_INET:
		*addr_len = sizeof(struct net_in_addr);
		if (dst_len < *addr_len) {
			return false;
		}

		memcpy(dst, &net_sin(addr)->sin_addr, *addr_len);
		return true;
	case NET_AF_INET6:
		*addr_len = sizeof(struct net_in6_addr);
		if (dst_len < *addr_len) {
			return false;
		}

		memcpy(dst, &net_sin6(addr)->sin6_addr, *addr_len);
		return true;
	default:
		return false;
	}
}

static bool quic_token_addr_matches(const struct net_sockaddr *addr,
				    const uint8_t *token_addr,
				    size_t token_addr_len)
{
	switch (addr->sa_family) {
	case NET_AF_INET:
		return token_addr_len == sizeof(struct net_in_addr) &&
			net_ipv4_addr_cmp((const struct net_in_addr *)token_addr,
					  &net_sin(addr)->sin_addr);
	case NET_AF_INET6:
		return token_addr_len == sizeof(struct net_in6_addr) &&
			net_ipv6_addr_cmp((const struct net_in6_addr *)token_addr,
					   &net_sin6(addr)->sin6_addr);
	default:
		return false;
	}
}

static bool quic_token_cache_addr_matches(const struct net_sockaddr *cached,
					  const struct net_sockaddr *addr)
{
	if (cached->sa_family != addr->sa_family) {
		return false;
	}

	switch (addr->sa_family) {
	case NET_AF_INET:
		return net_sin(cached)->sin_port == net_sin(addr)->sin_port &&
		       net_ipv4_addr_cmp(&net_sin(cached)->sin_addr,
					 &net_sin(addr)->sin_addr);

	case NET_AF_INET6:
		return net_sin6(cached)->sin6_port == net_sin6(addr)->sin6_port &&
		       net_ipv6_addr_cmp(&net_sin6(cached)->sin6_addr,
					 &net_sin6(addr)->sin6_addr);
	default:
		return false;
	}
}

static void quic_endpoint_clear_initial_token(struct quic_endpoint *ep)
{
	memset(ep->token.initial, 0, sizeof(ep->token.initial));
	ep->token.initial_len = 0U;
	ep->token.initial_type = QUIC_TOKEN_NONE;
}

static void quic_endpoint_set_initial_token(struct quic_endpoint *ep,
					    enum quic_address_token_type type,
					    const uint8_t *token, size_t token_len)
{
	quic_endpoint_clear_initial_token(ep);

	if (token_len > 0U) {
		memcpy(ep->token.initial, token, token_len);
	}

	ep->token.initial_len = token_len;
	ep->token.initial_type = type;
}

ZTESTABLE_STATIC uint64_t quic_token_now_sec(void)
{
	return (uint64_t)k_uptime_get() / MSEC_PER_SEC;
}

static int quic_token_ensure_secret(void)
{
	static bool secret_ready;
	int ret = 0;

	/* Seeding normally happens once at init, but if the entropy source
	 * was not ready yet it is retried lazily from the token paths, which
	 * can run concurrently. Serialise so a reader cannot compute a tag
	 * over a half-written secret.
	 */
	k_mutex_lock(&quic_token_lock, K_FOREVER);

	if (secret_ready) {
		goto out;
	}

	ret = sys_csrand_get(quic_token_secret, sizeof(quic_token_secret));
	if (ret != 0) {
		goto out;
	}

	secret_ready = true;

out:
	k_mutex_unlock(&quic_token_lock);

	return ret;
}

static int quic_token_compute_tag(const uint8_t *body, size_t body_len,
				  uint8_t *tag, size_t tag_len)
{
	uint8_t full_tag[QUIC_TOKEN_SECRET_LEN];
	int ret;

	if (tag_len > sizeof(full_tag)) {
		return -EINVAL;
	}

	ret = quic_token_ensure_secret();
	if (ret != 0) {
		return ret;
	}

	ret = quic_hkdf_extract_ex(PSA_ALG_SHA_256,
				   quic_token_secret, sizeof(quic_token_secret),
				   body, body_len,
				   full_tag, sizeof(full_tag));
	if (ret != 0) {
		return ret;
	}

	memcpy(tag, full_tag, tag_len);
	crypto_zero(full_tag, sizeof(full_tag));

	return 0;
}

ZTESTABLE_STATIC int quic_build_address_token(enum quic_address_token_type type,
					      const struct net_sockaddr *addr,
					      const uint8_t *orig_dcid,
					      uint8_t orig_dcid_len,
					      uint8_t *out, size_t out_len,
					      size_t *token_len)
{
	size_t addr_len = 0U;
	size_t body_len;
	size_t pos = 0U;
	int ret;

	/* Check this before the subtraction below, which would otherwise wrap
	 * and hand the address copy a huge length.
	 */
	if (out_len < QUIC_TOKEN_FIXED_PART_LEN + QUIC_TOKEN_TAG_LEN) {
		return -ENOBUFS;
	}

	if (!quic_token_copy_addr(&out[QUIC_TOKEN_FIXED_PART_LEN],
				  out_len - QUIC_TOKEN_FIXED_PART_LEN,
				  addr, &addr_len)) {
		return -EINVAL;
	}

	body_len = QUIC_TOKEN_FIXED_PART_LEN + addr_len + orig_dcid_len;
	if (body_len + QUIC_TOKEN_TAG_LEN > out_len) {
		return -ENOBUFS;
	}

	out[pos++] = QUIC_TOKEN_FORMAT_VERSION;
	out[pos++] = type;
	out[pos++] = addr_len;
	out[pos++] = orig_dcid_len;
	sys_put_be64(quic_token_now_sec(), &out[pos]);
	pos += sizeof(uint64_t);
	ret = sys_csrand_get(&out[pos], QUIC_TOKEN_NONCE_LEN);
	if (ret != 0) {
		return ret;
	}
	pos += QUIC_TOKEN_NONCE_LEN;
	pos += addr_len;

	if (orig_dcid_len > 0U) {
		memcpy(&out[pos], orig_dcid, orig_dcid_len);
		pos += orig_dcid_len;
	}

	ret = quic_token_compute_tag(out, body_len, &out[pos], QUIC_TOKEN_TAG_LEN);
	if (ret != 0) {
		return ret;
	}

	*token_len = body_len + QUIC_TOKEN_TAG_LEN;

	return 0;
}

ZTESTABLE_STATIC int quic_validate_address_token(const struct net_sockaddr *addr,
						 const uint8_t *token, size_t token_len,
						 struct quic_token_validation *validation)
{
	size_t addr_len;
	size_t orig_dcid_len;
	size_t body_len;
	uint64_t issued_at;
	uint64_t now_sec;
	uint64_t lifetime;
	uint8_t expected_tag[QUIC_TOKEN_TAG_LEN];
	int ret;

	memset(validation, 0, sizeof(*validation));

	if (token_len < QUIC_TOKEN_FIXED_PART_LEN + QUIC_TOKEN_TAG_LEN) {
		return -EINVAL;
	}

	if (token[0] != QUIC_TOKEN_FORMAT_VERSION) {
		return -EINVAL;
	}

	validation->type = token[1];
	addr_len = token[2];
	orig_dcid_len = token[3];

	if ((validation->type != QUIC_TOKEN_RETRY && validation->type != QUIC_TOKEN_NEW) ||
	    (addr_len != sizeof(struct net_in_addr) &&
	     addr_len != sizeof(struct net_in6_addr)) ||
	    orig_dcid_len > MAX_CONN_ID_LEN) {
		return -EINVAL;
	}

	body_len = QUIC_TOKEN_FIXED_PART_LEN + addr_len + orig_dcid_len;
	if (token_len != body_len + QUIC_TOKEN_TAG_LEN) {
		return -EINVAL;
	}

	ret = quic_token_compute_tag(token, body_len, expected_tag, sizeof(expected_tag));
	if (ret != 0) {
		return ret;
	}

	if (mbedtls_ct_memcmp(expected_tag, token + body_len, sizeof(expected_tag)) != 0) {
		return -EACCES;
	}

	issued_at = sys_get_be64(&token[4]);
	now_sec = quic_token_now_sec();
	lifetime = validation->type == QUIC_TOKEN_RETRY ?
		CONFIG_QUIC_RETRY_TOKEN_LIFETIME_SEC :
		CONFIG_QUIC_NEW_TOKEN_LIFETIME_SEC;

	if (now_sec < issued_at || now_sec - issued_at > lifetime) {
		return -ETIMEDOUT;
	}

	if (!quic_token_addr_matches(addr,
				     token + QUIC_TOKEN_FIXED_PART_LEN,
				     addr_len)) {
		return -EADDRNOTAVAIL;
	}

	/* Only now that the token is known to be ours, unexpired and issued for
	 * this address, check that it has not been used before. Doing it last
	 * keeps forged tokens from occupying replay slots.
	 */
	if (!quic_token_claim_nonce(&token[4 + sizeof(uint64_t)],
				    issued_at + lifetime)) {
		return -EALREADY;
	}

	validation->orig_dcid_len = orig_dcid_len;
	if (orig_dcid_len > 0U) {
		memcpy(validation->orig_dcid,
		       token + QUIC_TOKEN_FIXED_PART_LEN + addr_len,
		       orig_dcid_len);
	}

	return 0;
}

/*
 * Record an address validation token as used.
 *
 * Returns true if the token had not been seen before, false if it is a replay.
 * Entries are dropped once the token they describe can no longer pass the age
 * check, so the table only ever has to hold tokens that are still live.
 */
ZTESTABLE_STATIC bool quic_token_claim_nonce(const uint8_t *nonce, uint64_t expires_at_sec)
{
	struct quic_token_seen_entry *slot = NULL;
	uint64_t now_sec = quic_token_now_sec();
	bool claimed = false;

	k_mutex_lock(&quic_token_seen_lock, K_FOREVER);

	ARRAY_FOR_EACH_PTR(quic_token_seen, entry) {
		/* The age check accepts a token through its expiry second
		 * inclusive, so the entry must survive that second too or its
		 * final second becomes a replay window.
		 */
		if (entry->valid && entry->expires_at_sec < now_sec) {
			entry->valid = false;
		}

		if (entry->valid) {
			if (memcmp(entry->nonce, nonce, QUIC_TOKEN_NONCE_LEN) == 0) {
				goto out;
			}
		} else if (slot == NULL) {
			slot = entry;
		}
	}

	/*
	 * With every slot in use, drop the oldest tracked token rather than
	 * refuse the connection. That lets a flood of distinct valid tokens
	 * push earlier ones out and replay them again, but forging a token
	 * still requires the secret, so this only weakens replay protection
	 * for a peer that already holds many live tokens.
	 */
	if (slot == NULL) {
		slot = &quic_token_seen[quic_token_seen_replace_idx];
		quic_token_seen_replace_idx =
			(quic_token_seen_replace_idx + 1U) % ARRAY_SIZE(quic_token_seen);
	}

	memcpy(slot->nonce, nonce, QUIC_TOKEN_NONCE_LEN);
	slot->expires_at_sec = expires_at_sec;
	slot->valid = true;
	claimed = true;

out:
	k_mutex_unlock(&quic_token_seen_lock);

	return claimed;
}

ZTESTABLE_STATIC void quic_token_cache_store(const struct net_sockaddr *remote_addr,
					     const uint8_t *token, size_t token_len)
{
	struct quic_token_cache_entry *slot = NULL;

	if (token_len == 0U || token_len > CONFIG_QUIC_TOKEN_MAX_LEN) {
		return;
	}

	k_mutex_lock(&quic_token_lock, K_FOREVER);

	for (size_t i = 0; i < ARRAY_SIZE(quic_token_cache); i++) {
		if (quic_token_cache[i].valid &&
		    quic_token_cache_addr_matches(net_sad(&quic_token_cache[i].remote_addr),
						  remote_addr)) {
			slot = &quic_token_cache[i];
			break;
		}

		if (!quic_token_cache[i].valid && slot == NULL) {
			slot = &quic_token_cache[i];
		}
	}

	if (slot == NULL) {
		slot = &quic_token_cache[quic_token_cache_replace_idx];
		quic_token_cache_replace_idx =
			(quic_token_cache_replace_idx + 1U) % ARRAY_SIZE(quic_token_cache);
	}

	if (slot != NULL) {
		memset(slot, 0, sizeof(*slot));
		memcpy(&slot->remote_addr, remote_addr, net_family2size(remote_addr->sa_family));
		memcpy(slot->token, token, token_len);
		slot->token_len = token_len;
		slot->valid = true;
	}

	k_mutex_unlock(&quic_token_lock);
}

ZTESTABLE_STATIC __maybe_unused void quic_token_cache_clear(void)
{
	k_mutex_lock(&quic_token_lock, K_FOREVER);
	memset(quic_token_cache, 0, sizeof(quic_token_cache));
	quic_token_cache_replace_idx = 0U;
	k_mutex_unlock(&quic_token_lock);
}

ZTESTABLE_STATIC size_t quic_token_cache_take(const struct net_sockaddr *remote_addr,
					      uint8_t *token, size_t token_size)
{
	size_t token_len = 0U;

	k_mutex_lock(&quic_token_lock, K_FOREVER);

	for (size_t i = 0; i < ARRAY_SIZE(quic_token_cache); i++) {
		if (!quic_token_cache[i].valid ||
		    !quic_token_cache_addr_matches(net_sad(&quic_token_cache[i].remote_addr),
						   remote_addr)) {
			continue;
		}

		token_len = (size_t)quic_token_cache[i].token_len;
		if (token_size < token_len) {
			token_len = 0U;
		} else {
			memcpy(token, quic_token_cache[i].token, token_len);
			memset(&quic_token_cache[i], 0, sizeof(quic_token_cache[i]));
		}

		break;
	}

	k_mutex_unlock(&quic_token_lock);

	return token_len;
}

/*
 * HKDF-Extract (RFC 5869 Section 2.2)
 * PRK = HMAC-Hash(salt, IKM)
 *
 * Used during initial secret derivation.
 */
ZTESTABLE_STATIC int quic_hkdf_extract(const uint8_t *salt, size_t salt_length,
				       const uint8_t *ikm, size_t ikm_length,
				       uint8_t prk[QUIC_HASH_SHA2_256_LEN])
{
	return quic_hkdf_extract_ex(PSA_ALG_SHA_256,
				    salt, salt_length,
				    ikm, ikm_length,
				    prk, QUIC_HASH_SHA2_256_LEN);
}

/* RFC 8446 Section 7.1 specifies this label length to be
 * 2 + 1 + sizeof("tls13 ") - 1 + 255 + 1 + 255
 * but for QUIC we use much shorter one since labels and context
 * are limited in size.
 */
#define MAX_LABEL_LEN 9   /* longest label is "server in" */
#define MAX_CONTEXT_LEN 0 /* QUIC always uses empty context */
#define MAX_HKDF_LABEL_LEN (2 + 1 + sizeof("tls13 ") - 1 + MAX_LABEL_LEN + 1 + MAX_CONTEXT_LEN)

/* The quic_hkdf_expand_label_ex() supports arbitrary label and context lengths,
 * but we need to define maximums to allocate the HkdfLabel buffer.
 */
#define TLS_MAX_LABEL_LEN 255
#define TLS_MAX_CONTEXT_LEN 255
#define TLS_MAX_HKDF_LABEL_LEN (2 + 1 + sizeof("tls13 ") - 1 + \
				TLS_MAX_LABEL_LEN + 1 +	       \
				TLS_MAX_CONTEXT_LEN)

/*
 * HKDF-Expand-Label with context support (RFC 8446 Section 7.1)
 *
 * HKDF-Expand-Label(Secret, Label, Context, Length) =
 *     HKDF-Expand(Secret, HkdfLabel, Length)
 */
static int quic_hkdf_expand_label_ex(psa_algorithm_t hash_alg,
				     const uint8_t *secret, size_t secret_len,
				     const uint8_t *label, size_t label_len,
				     const uint8_t *context, size_t context_len,
				     uint8_t *okm, size_t okm_len)
{
	static const char tls13_prefix[] = "tls13 ";
	const size_t prefix_len = sizeof(tls13_prefix) - 1;
	uint8_t hkdf_label[TLS_MAX_HKDF_LABEL_LEN];
	size_t hkdf_label_len = 0;
	size_t full_label_len;
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id = 0;
	psa_status_t status;
	psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;

	if (label_len > TLS_MAX_LABEL_LEN || context_len > TLS_MAX_CONTEXT_LEN) {
		return -ERANGE;
	}

	/* Build HkdfLabel structure */
	/* Length (2 bytes, big-endian) */
	hkdf_label[hkdf_label_len++] = (uint8_t)((okm_len >> 8) & 0xFF);
	hkdf_label[hkdf_label_len++] = (uint8_t)(okm_len & 0xFF);

	/* Label: length byte + "tls13 " + label */
	full_label_len = prefix_len + label_len;
	hkdf_label[hkdf_label_len++] = (uint8_t)full_label_len;
	memcpy(&hkdf_label[hkdf_label_len], tls13_prefix, prefix_len);
	hkdf_label_len += prefix_len;
	memcpy(&hkdf_label[hkdf_label_len], label, label_len);
	hkdf_label_len += label_len;

	/* Context: length byte + context */
	hkdf_label[hkdf_label_len++] = (uint8_t)context_len;
	if (context_len > 0) {
		memcpy(&hkdf_label[hkdf_label_len], context, context_len);
		hkdf_label_len += context_len;
	}

	/* Import secret for key derivation */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_DERIVE);
	psa_set_key_algorithm(&attributes, PSA_ALG_HKDF_EXPAND(hash_alg));
	psa_set_key_type(&attributes, PSA_KEY_TYPE_DERIVE);
	psa_set_key_bits(&attributes, secret_len * 8);

	status = psa_import_key(&attributes, secret, secret_len, &key_id);
	if (status != PSA_SUCCESS) {
		quic_log_key_import_failure("HKDF", status);
		return -EIO;
	}

	/* Setup HKDF-Expand operation */
	status = psa_key_derivation_setup(&op, PSA_ALG_HKDF_EXPAND(hash_alg));
	if (status != PSA_SUCCESS) {
		goto cleanup;
	}

	/* Input the PRK (secret) */
	status = psa_key_derivation_input_key(&op, PSA_KEY_DERIVATION_INPUT_SECRET, key_id);
	if (status != PSA_SUCCESS) {
		goto cleanup;
	}

	/* Input the info (HkdfLabel) */
	status = psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_INFO,
						hkdf_label, hkdf_label_len);
	if (status != PSA_SUCCESS) {
		goto cleanup;
	}

	/* Output the derived key material */
	status = psa_key_derivation_output_bytes(&op, okm, okm_len);

cleanup:
	psa_key_derivation_abort(&op);
	psa_destroy_key(key_id);
	crypto_zero(hkdf_label, sizeof(hkdf_label));

	return (status == PSA_SUCCESS) ? 0 : -EINVAL;
}

/*
 * HKDF-Expand-Label (RFC 8446 Section 7.1, RFC 9001 Section 5.1)
 *
 * HKDF-Expand-Label(Secret, Label, Context, Length) =
 *     HKDF-Expand(Secret, HkdfLabel, Length)
 *
 * struct {
 *     uint16 length = Length;
 *     opaque label<7..255> = "tls13 " + Label;
 *     opaque context<0..255> = Context;
 * } HkdfLabel;
 *
 * Note: QUIC always uses empty context.
 */
ZTESTABLE_STATIC int quic_hkdf_expand_label(const uint8_t *secret, size_t secret_len,
					    const uint8_t *label, size_t label_length,
					    uint8_t *okm, size_t okm_len)
{
	return quic_hkdf_expand_label_ex(PSA_ALG_SHA_256,
					 secret, secret_len,
					 label, label_length,
					 NULL, 0,
					 okm, okm_len);
}

/*
 * Derive initial secrets for client and server (RFC 9001 Section 5.2)
 *
 * initial_secret = HKDF-Extract(initial_salt, client_dst_connection_id)
 * client_initial_secret = HKDF-Expand-Label(initial_secret, "client in", "", 32)
 * server_initial_secret = HKDF-Expand-Label(initial_secret, "server in", "", 32)
 */
ZTESTABLE_STATIC bool quic_setup_initial_secrets(struct quic_endpoint *ep,
				       const uint8_t *cid, size_t cid_len,
				       uint8_t client_initial_secret[QUIC_HASH_SHA2_256_LEN],
				       uint8_t server_initial_secret[QUIC_HASH_SHA2_256_LEN])
{
	/* QUIC v1 initial salt from RFC 9001 Section 5.2 */
	static const uint8_t quic_v1_initial_salt[] = {
		0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3,
		0x4d, 0x17, 0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad,
		0xcc, 0xbb, 0x7f, 0x0a
	};

	uint8_t initial_secret[QUIC_HASH_SHA2_256_LEN];
	bool success = false;

	ARG_UNUSED(ep);

	/* Step 1: Extract initial secret from connection ID */
	if (quic_hkdf_extract(quic_v1_initial_salt, sizeof(quic_v1_initial_salt),
			      cid, cid_len, initial_secret) != 0) {
		goto cleanup;
	}

	/* Step 2: Derive client initial secret */
	if (quic_hkdf_expand_label(initial_secret, QUIC_HASH_SHA2_256_LEN,
				   (const uint8_t *)"client in",
				   sizeof("client in") - 1,
				   client_initial_secret,
				   QUIC_HASH_SHA2_256_LEN) != 0) {
		goto cleanup;
	}

	/* Step 3: Derive server initial secret */
	if (quic_hkdf_expand_label(initial_secret, QUIC_HASH_SHA2_256_LEN,
				   (const uint8_t *)"server in",
				   sizeof("server in") - 1,
				   server_initial_secret,
				   QUIC_HASH_SHA2_256_LEN) != 0) {
		goto cleanup;
	}

	success = true;

cleanup:
	/* Clear intermediate secret */
	crypto_zero(initial_secret, sizeof(initial_secret));
	return success;
}

/*
 * Setup header protection cipher (RFC 9001 Section 5.4)
 *
 * Derives hp_key = HKDF-Expand-Label(secret, "quic hp", "", key_len)
 * and imports it into PSA for AES-ECB or ChaCha20 operations.
 */
static bool quic_hp_setup(struct quic_hp_cipher *hp_cipher, int hash_algo,
			  psa_key_type_t key_type, uint8_t *secret,
			  size_t secret_len)
{
	uint8_t hp_key[QUIC_HASH_SHA2_256_LEN];
	size_t hp_key_len;
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;
	psa_algorithm_t alg;

	ARG_UNUSED(hash_algo); /* currently not used */

	/* Determine key length and algorithm based on cipher type */
	switch (key_type) {
	case PSA_KEY_TYPE_AES:
		/* AES-128 for Initial/Handshake, could be AES-256 for some suites */
		hp_key_len = QUIC_HASH_SHA2_128_LEN;
		alg = PSA_ALG_ECB_NO_PADDING;
		hp_cipher->cipher_algo = QUIC_CIPHER_AES_128_GCM;
		break;
	case PSA_KEY_TYPE_CHACHA20:
		hp_key_len = QUIC_HASH_CHACHA20_LEN;
		alg = PSA_ALG_STREAM_CIPHER;
		hp_cipher->cipher_algo = QUIC_CIPHER_CHACHA20_POLY1305;
		break;
	default:
		return false;
	}

	/* Derive HP key: HKDF-Expand-Label(secret, "quic hp", "", key_len) */
	if (quic_hkdf_expand_label(secret, secret_len,
				   (const uint8_t *)"quic hp",
				   sizeof("quic hp") - 1,
				   hp_key, hp_key_len) != 0) {
		return false;
	}

	/* Import HP key into PSA Crypto */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
	psa_set_key_algorithm(&attributes, alg);
	psa_set_key_type(&attributes, key_type);
	psa_set_key_bits(&attributes, hp_key_len * 8);

	status = psa_import_key(&attributes, hp_key, hp_key_len, &hp_cipher->key_id);

	/* Clear key material from stack */
	crypto_zero(hp_key, sizeof(hp_key));

	if (status != PSA_SUCCESS) {
		quic_log_key_import_failure("HP", status);
		return false;
	}

	hp_cipher->initialized = true;
	return true;
}

/*
 * Setup packet protection cipher (RFC 9001 Section 5.3)
 *
 * Derives:
 *   key = HKDF-Expand-Label(secret, "quic key", "", key_len)
 *   iv  = HKDF-Expand-Label(secret, "quic iv", "", 12)
 */
static bool quic_pp_setup(struct quic_pp_cipher *pp_cipher, int hash_algo,
			  int cipher_algo, int cipher_mode,
			  uint8_t *secret, size_t secret_len)
{
	uint8_t pp_key[QUIC_HASH_SHA2_256_LEN];
	size_t pp_key_len;
	const size_t pp_iv_len = TLS13_AEAD_NONCE_LENGTH;
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;
	psa_algorithm_t alg;
	psa_key_type_t key_type;

	ARG_UNUSED(hash_algo);   /* currently not used */
	ARG_UNUSED(cipher_mode); /* currently not used */

	/* Determine parameters based on cipher algorithm */
	switch (cipher_algo) {
	case QUIC_CIPHER_AES_128_GCM:
		pp_key_len = QUIC_HASH_SHA2_128_LEN;
		key_type = PSA_KEY_TYPE_AES;
		alg = PSA_ALG_GCM;
		break;
	case QUIC_CIPHER_AES_256_GCM:
		pp_key_len = QUIC_HASH_SHA2_256_LEN;
		key_type = PSA_KEY_TYPE_AES;
		alg = PSA_ALG_GCM;
		break;
	case QUIC_CIPHER_AES_128_CCM:
		pp_key_len = QUIC_HASH_SHA2_128_LEN;
		key_type = PSA_KEY_TYPE_AES;
		alg = PSA_ALG_CCM;
		break;
	case QUIC_CIPHER_CHACHA20_POLY1305:
		pp_key_len = QUIC_HASH_CHACHA20_LEN;
		key_type = PSA_KEY_TYPE_CHACHA20;
		alg = PSA_ALG_CHACHA20_POLY1305;
		break;
	default:
		return false;
	}

	/* Derive packet protection key */
	if (quic_hkdf_expand_label(secret, secret_len,
				   (const uint8_t *)"quic key",
				   sizeof("quic key") - 1,
				   pp_key, pp_key_len) != 0) {
		return false;
	}

	/* Derive packet protection IV */
	if (quic_hkdf_expand_label(secret, secret_len,
				   (const uint8_t *)"quic iv",
				   sizeof("quic iv") - 1,
				   pp_cipher->iv, pp_iv_len) != 0) {
		crypto_zero(pp_key, sizeof(pp_key));
		return false;
	}

	pp_cipher->iv_len = pp_iv_len;

	/* Import PP key into PSA Crypto */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
	psa_set_key_algorithm(&attributes, alg);
	psa_set_key_type(&attributes, key_type);
	psa_set_key_bits(&attributes, pp_key_len * 8);

	status = psa_import_key(&attributes, pp_key, pp_key_len, &pp_cipher->key_id);

	/* Clear key material from stack */
	crypto_zero(pp_key, sizeof(pp_key));

	if (status != PSA_SUCCESS) {
		quic_log_key_import_failure("PP", status);
		memset(pp_cipher->iv, 0, sizeof(pp_cipher->iv));
		return false;
	}

	pp_cipher->cipher_algo = cipher_algo;
	pp_cipher->cipher_mode = cipher_mode;
	pp_cipher->initialized = true;

	return true;
}

/*
 * Setup both HP and PP ciphers for one direction.
 */
static bool quic_setup_ciphers(struct quic_ciphers *ciphers, int hash_algo,
			       int cipher_algo, int cipher_mode,
			       uint8_t *secret, size_t secret_len)
{
	psa_key_type_t hp_key_type;

	/* Determine HP key type based on cipher */
	if (cipher_algo == QUIC_CIPHER_CHACHA20_POLY1305) {
		hp_key_type = PSA_KEY_TYPE_CHACHA20;
	} else {
		hp_key_type = PSA_KEY_TYPE_AES;
	}

	/* Setup header protection */
	if (!quic_hp_setup(&ciphers->hp, hash_algo, hp_key_type, secret, secret_len)) {
		NET_ERR("Failed to setup %s cipher", "HP");
		return false;
	}

	/* Setup packet protection */
	if (!quic_pp_setup(&ciphers->pp, hash_algo, cipher_algo, cipher_mode,
			   secret, secret_len)) {
		/* Cleanup HP on failure */
		psa_destroy_key(ciphers->hp.key_id);
		ciphers->hp.initialized = false;
		NET_ERR("Failed to setup %s cipher", "PP");
		return false;
	}

	return true;
}

/*
 * Setup header protection cipher with explicit hash algorithm (RFC 9001 Section 5.4)
 *
 * Derives hp_key = HKDF-Expand-Label(secret, "quic hp", "", key_len)
 * and imports it into PSA for AES-ECB or ChaCha20 operations.
 */
static bool quic_hp_setup_ex(struct quic_hp_cipher *hp_cipher,
			     psa_algorithm_t hash_alg,
			     int cipher_algo,
			     const uint8_t *secret,
			     size_t secret_len)
{
	uint8_t hp_key[QUIC_HASH_SHA2_256_LEN];
	size_t hp_key_len;
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;
	psa_algorithm_t alg;
	psa_key_type_t key_type;

	/* Determine key length, algorithm and key type based on cipher */
	switch (cipher_algo) {
	case QUIC_CIPHER_AES_128_GCM:
	case QUIC_CIPHER_AES_128_CCM:
		hp_key_len = 16;  /* AES-128 key */
		key_type = PSA_KEY_TYPE_AES;
		alg = PSA_ALG_ECB_NO_PADDING;
		break;
	case QUIC_CIPHER_AES_256_GCM:
		hp_key_len = 32;  /* AES-256 key */
		key_type = PSA_KEY_TYPE_AES;
		alg = PSA_ALG_ECB_NO_PADDING;
		break;
	case QUIC_CIPHER_CHACHA20_POLY1305:
		hp_key_len = 32;  /* ChaCha20 key */
		key_type = PSA_KEY_TYPE_CHACHA20;
		alg = PSA_ALG_STREAM_CIPHER;
		break;
	default:
		NET_ERR("Unsupported cipher algorithm for HP:  %d", cipher_algo);
		return false;
	}

	/* Derive HP key using the correct hash algorithm */
	if (quic_hkdf_expand_label_ex(hash_alg,
				      secret, secret_len,
				      (const uint8_t *)"quic hp",
				      sizeof("quic hp") - 1,
				      NULL, 0,
				      hp_key, hp_key_len) != 0) {
		NET_ERR("Failed to derive HP key");
		return false;
	}

	/* Import HP key into PSA Crypto */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
	psa_set_key_algorithm(&attributes, alg);
	psa_set_key_type(&attributes, key_type);
	psa_set_key_bits(&attributes, hp_key_len * 8);

	status = psa_import_key(&attributes, hp_key, hp_key_len, &hp_cipher->key_id);

	/* Clear key material from stack */
	crypto_zero(hp_key, sizeof(hp_key));

	if (status != PSA_SUCCESS) {
		quic_log_key_import_failure("HP", status);
		return false;
	}

	hp_cipher->cipher_algo = cipher_algo;
	hp_cipher->initialized = true;

	return true;
}

/*
 * Setup packet protection cipher with explicit hash algorithm (RFC 9001 Section 5.3)
 */
static bool quic_pp_setup_ex(struct quic_pp_cipher *pp_cipher,
			     psa_algorithm_t hash_alg,
			     int cipher_algo,
			     const uint8_t *secret,
			     size_t secret_len)
{
	uint8_t pp_key[QUIC_HASH_SHA2_256_LEN];
	size_t pp_key_len;
	const size_t pp_iv_len = TLS13_AEAD_NONCE_LENGTH;
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;
	psa_algorithm_t alg;
	psa_key_type_t key_type;

	/* Determine parameters based on cipher algorithm */
	switch (cipher_algo) {
	case QUIC_CIPHER_AES_128_GCM:
		pp_key_len = 16;
		key_type = PSA_KEY_TYPE_AES;
		alg = PSA_ALG_GCM;
		break;
	case QUIC_CIPHER_AES_256_GCM:
		pp_key_len = 32;
		key_type = PSA_KEY_TYPE_AES;
		alg = PSA_ALG_GCM;
		break;
	case QUIC_CIPHER_AES_128_CCM:
		pp_key_len = 16;
		key_type = PSA_KEY_TYPE_AES;
		alg = PSA_ALG_CCM;
		break;
	case QUIC_CIPHER_CHACHA20_POLY1305:
		pp_key_len = 32;
		key_type = PSA_KEY_TYPE_CHACHA20;
		alg = PSA_ALG_CHACHA20_POLY1305;
		break;
	default:
		NET_ERR("Unsupported cipher algorithm for PP: %d", cipher_algo);
		return false;
	}

	/* Derive packet protection key using correct hash algorithm */
	if (quic_hkdf_expand_label_ex(hash_alg,
				      secret, secret_len,
				      (const uint8_t *)"quic key",
				      sizeof("quic key") - 1,
				      NULL, 0,
				      pp_key, pp_key_len) != 0) {
		NET_ERR("Failed to derive PP key");
		crypto_zero(pp_key, sizeof(pp_key));
		return false;
	}

	/* Derive packet protection IV */
	if (quic_hkdf_expand_label_ex(hash_alg,
				      secret, secret_len,
				      (const uint8_t *)"quic iv",
				      sizeof("quic iv") - 1,
				      NULL, 0,
				      pp_cipher->iv, pp_iv_len) != 0) {
		NET_ERR("Failed to derive PP IV");
		crypto_zero(pp_key, sizeof(pp_key));
		return false;
	}

	pp_cipher->iv_len = pp_iv_len;

	/* Import PP key into PSA Crypto */
	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
	psa_set_key_algorithm(&attributes, alg);
	psa_set_key_type(&attributes, key_type);
	psa_set_key_bits(&attributes, pp_key_len * 8);

	status = psa_import_key(&attributes, pp_key, pp_key_len, &pp_cipher->key_id);

	/* Clear key material from stack */
	crypto_zero(pp_key, sizeof(pp_key));

	if (status != PSA_SUCCESS) {
		quic_log_key_import_failure("PP", status);
		memset(pp_cipher->iv, 0, sizeof(pp_cipher->iv));
		return false;
	}

	pp_cipher->cipher_algo = cipher_algo;
	pp_cipher->initialized = true;

	return true;
}

/*
 * RFC 9001 Section 6.1: the next-generation traffic secret is derived from
 * the current one with the "quic ku" label. The header protection key is
 * not updated.
 */
ZTESTABLE_STATIC int quic_ku_next_secret(const struct quic_key_update *ku,
					 const uint8_t *secret, uint8_t *next)
{
	return quic_hkdf_expand_label_ex(ku->hash_alg,
					 secret, ku->secret_len,
					 (const uint8_t *)"quic ku",
					 sizeof("quic ku") - 1,
					 NULL, 0,
					 next, ku->secret_len);
}

/*
 * Move the send direction to the next key generation: derive the next TX
 * traffic secret, replace the TX packet protection cipher with one keyed
 * from it, and flip the TX key phase bit. The old send keys are destroyed;
 * unlike receive keys they are never needed again.
 */
static int quic_ku_advance_tx(struct quic_endpoint *ep)
{
	struct quic_key_update *ku = &ep->crypto.ku;
	struct quic_pp_cipher next_pp = { 0 };
	uint8_t next_secret[QUIC_HASH_MAX_LEN];
	int ret = 0;

	if (quic_ku_next_secret(ku, ku->tx_secret, next_secret) != 0) {
		ret = -EIO;
		goto out;
	}

	if (!quic_pp_setup_ex(&next_pp, ku->hash_alg, ku->cipher_algo,
			      next_secret, ku->secret_len)) {
		ret = -EIO;
		goto out;
	}

	/* The send path reads the TX key phase while building the header and
	 * the TX cipher while encrypting, both under send_lock. A peer-initiated
	 * update runs this transition on the RX thread, so serialize the whole
	 * generation swap with sends (and with a concurrent local initiation);
	 * otherwise a send can emit a header for one generation and encrypt with
	 * the other, or use the cipher after it was destroyed.
	 */
	k_mutex_lock(&ep->send_lock, K_FOREVER);

	psa_destroy_key(ep->crypto.application.tx.pp.key_id);
	ep->crypto.application.tx.pp = next_pp;

	memcpy(ku->tx_secret, next_secret, ku->secret_len);
	ku->tx_phase ^= 1U;
	ku->tx_phase_first_pn = ep->tx_pn.application;
	ku->tx_phase_acked = false;

	k_mutex_unlock(&ep->send_lock);

out:
	crypto_zero(next_secret, sizeof(next_secret));
	crypto_zero(&next_pp, sizeof(next_pp));

	return ret;
}

/*
 * Start a key update (RFC 9001 Section 6.1). Packets sent from here on are
 * protected with the next-generation keys and carry a flipped key phase
 * bit; the peer is expected to move its own send keys to the same phase.
 *
 * Runs in whatever thread the caller is in; like the rest of the endpoint
 * crypto state it relies on the caller not racing the RX path for the
 * same endpoint.
 *
 * TODO: there is no production caller yet, so a Zephyr endpoint can follow a
 * peer-initiated update but never starts one itself. RFC 9001 Section 6.6
 * requires initiating an update before the AEAD confidentiality limit is
 * reached; wire this to packet-protection usage accounting so keys rotate
 * before their usage limit rather than only in response to the peer.
 */
int quic_endpoint_initiate_key_update(struct quic_endpoint *ep)
{
	struct quic_key_update *ku = &ep->crypto.ku;

	/* RFC 9001 Section 6.1: an endpoint must not initiate a key update
	 * prior to having confirmed the handshake. The application keys
	 * alone are not enough; a client installs them before
	 * HANDSHAKE_DONE arrives.
	 */
	if (!ku->initialized || !ep->crypto.application.initialized ||
	    !ep->handshake_confirmed) {
		return -ENOTCONN;
	}

	/* RFC 9001 Section 6.1: an endpoint must not initiate another
	 * update until the peer has acknowledged a packet sent in the
	 * current phase. A phase comparison is not enough: with
	 * simultaneous updates the phases align while the peer has not
	 * decrypted anything of ours in this generation, and updating
	 * again would put the phase bit back where the peer expects it
	 * while skipping a generation, silently ending the connection.
	 */
	if (!ku->tx_phase_acked) {
		return -EBUSY;
	}

	return quic_ku_advance_tx(ep);
}

/*
 * Initialize connection with Initial encryption level.
 *
 * Called when a connection is established, using the Destination Connection ID
 * from the client's first Initial packet.
 */
ZTESTABLE_STATIC bool quic_conn_init_setup(struct quic_endpoint *ep,
					   const uint8_t *cid, size_t cid_len)
{
	uint8_t client_initial_secret[QUIC_HASH_SHA2_256_LEN];
	uint8_t server_initial_secret[QUIC_HASH_SHA2_256_LEN];
	uint8_t *tx_secret;
	uint8_t *rx_secret;
	bool success = false;

	/* Derive initial secrets */
	if (!quic_setup_initial_secrets(ep, cid, cid_len,
					client_initial_secret,
					server_initial_secret)) {
		goto cleanup;
	}

	/* Determine TX/RX secrets based on role */
	if (ep->is_server) {
		tx_secret = server_initial_secret;
		rx_secret = client_initial_secret;
	} else {
		tx_secret = client_initial_secret;
		rx_secret = server_initial_secret;
	}

	/* Setup TX ciphers (Initial uses AES-128-GCM) */
	if (!quic_setup_ciphers(&ep->crypto.initial.tx,
				QUIC_HASH_SHA256,
				QUIC_CIPHER_AES_128_GCM,
				0,
				tx_secret,
				QUIC_HASH_SHA2_256_LEN)) {
		goto cleanup;
	}

	/* Setup RX ciphers */
	if (!quic_setup_ciphers(&ep->crypto.initial.rx,
				QUIC_HASH_SHA256,
				QUIC_CIPHER_AES_128_GCM,
				0,
				rx_secret,
				QUIC_HASH_SHA2_256_LEN)) {
		/* Cleanup TX ciphers on failure */
		psa_destroy_key(ep->crypto.initial.tx.hp.key_id);
		psa_destroy_key(ep->crypto.initial.tx.pp.key_id);
		ep->crypto.initial.tx.hp.initialized = false;
		ep->crypto.initial.tx.pp.initialized = false;
		goto cleanup;
	}

	ep->crypto.initial.initialized = true;
	success = true;

cleanup:
	/* Clear secrets from memory */
	crypto_zero(client_initial_secret, sizeof(client_initial_secret));
	crypto_zero(server_initial_secret, sizeof(server_initial_secret));

	return success;
}

/*
 * Generate header protection mask (RFC 9001 Section 5.4.3, 5.4.4)
 *
 * For AES-based ciphers:
 *   mask = AES-ECB(hp_key, sample)[0..4]
 *
 * For ChaCha20:
 *   counter = sample[0..3]
 *   nonce = sample[4..15]
 *   mask = ChaCha20(hp_key, counter, nonce, {0,0,0,0,0})[0..4]
 */
ZTESTABLE_STATIC int quic_hp_mask(psa_key_id_t hp_key_id,
				  int cipher_algo,
				  const uint8_t *sample,
				  uint8_t *mask)
{
	psa_status_t status;
	size_t output_length;

	if (cipher_algo == QUIC_CIPHER_CHACHA20_POLY1305) {
		/*
		 * ChaCha20 header protection (RFC 9001 Section 5.4.4) needs the
		 * mask to be ChaCha20(hp_key, counter=sample[0..3],
		 * nonce=sample[4..15]) over five zero bytes.
		 *
		 * The PSA one-shot cipher API cannot express that: it generates
		 * its own IV for a stream cipher and always starts the block
		 * counter at zero, and psa_cipher_set_iv() only accepts a
		 * 12 byte IV, so the sample counter cannot be supplied at all.
		 *
		 * Refuse rather than return a mask that is not derived from the
		 * sample. The cipher suite is not offered or accepted during the
		 * handshake, so this is only reached if that changes.
		 */
		return -ENOTSUP;
	} else {
		/*
		 * AES header protection (RFC 9001 Section 5.4.3):
		 * mask = AES-ECB(hp_key, sample)
		 * Use first 5 bytes of the 16-byte output.
		 */
		uint8_t output[16 + 16]; /* PSA may add padding info */

		status = psa_cipher_encrypt(hp_key_id,
					    PSA_ALG_ECB_NO_PADDING,
					    sample, QUIC_HP_SAMPLE_LEN,
					    output, sizeof(output),
					    &output_length);

		if (status == PSA_SUCCESS && output_length >= QUIC_HP_MASK_LEN) {
			memcpy(mask, output, QUIC_HP_MASK_LEN);
		}
	}

	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to encrypt (%d)", status);
	}

	return (status == PSA_SUCCESS) ? 0 : -1;
}

/*
 * Decrypt (remove) header protection from a received packet (RFC 9001 Section 5.4.2)
 *
 * Steps:
 * 1. Locate sample at pn_offset + 4
 * 2. Generate mask using HP key
 * 3. Unmask first byte to get packet number length
 * 4. Unmask packet number bytes
 *
 * Returns: 0 on success, -1 on failure
 *
 * Note: This function does NOT modify the packet buffer. The caller should
 * apply the returned values when constructing the decrypted header.
 */
ZTESTABLE_STATIC int quic_decrypt_header(const uint8_t *packet,
					 size_t packet_len,
					 size_t pn_offset,
					 psa_key_id_t hp_key_id,
					 int cipher_algo,
					 uint8_t *first_byte_out,
					 uint32_t *packet_number_out,
					 size_t *pn_length_out)
{
	uint8_t mask[QUIC_HP_MASK_LEN] = { 0 };
	const uint8_t *sample;
	size_t sample_offset;
	size_t pn_length;
	uint8_t first_byte;
	uint32_t pn;
	int ret;

	/*
	 * Sample starts at pn_offset + 4 (RFC 9001 Section 5.4.2)
	 * This assumes a 4-byte packet number for sampling purposes.
	 */
	sample_offset = pn_offset + QUIC_HP_MAX_PN_LEN;

	/* Verify packet is long enough for sample */
	if (sample_offset + QUIC_HP_SAMPLE_LEN > packet_len) {
		NET_DBG("Packet too short for sample extraction (%zu < %zu)",
			packet_len, sample_offset + QUIC_HP_SAMPLE_LEN);
		return -ERANGE;
	}

	sample = &packet[sample_offset];

	/* Generate mask */
	ret = quic_hp_mask(hp_key_id, cipher_algo, sample, mask);
	if (ret != 0) {
		NET_DBG("Failed to generate HP mask (%d)", ret);
		return -EINVAL;
	}

	/* Unmask first byte */
	first_byte = packet[0];
	if ((first_byte & 0x80) != 0) {
		/* Long header: unmask lower 4 bits */
		first_byte ^= (mask[0] & 0x0F);
	} else {
		/* Short header: unmask lower 5 bits */
		first_byte ^= (mask[0] & 0x1F);
	}

	*first_byte_out = first_byte;

	/* Extract packet number length from bits 0-1 of unmasked first byte */
	pn_length = (first_byte & 0x03) + 1;
	*pn_length_out = pn_length;

	/* Validate packet number fits in packet */
	if (pn_offset + pn_length > packet_len) {
		NET_DBG("Packet too short for PN extraction (%zu + %zu > %zu)",
			pn_offset, pn_length, packet_len);
		return -ERANGE;
	}

	/* Unmask and decode packet number (big-endian) */
	pn = 0;
	for (size_t i = 0; i < pn_length; i++) {
		uint8_t pn_byte = packet[pn_offset + i] ^ mask[1 + i];

		pn = (pn << 8) | pn_byte;
	}

	*packet_number_out = pn;

	return 0;
}

#if defined(CONFIG_NET_TEST)
/*
 * Encrypt (apply) header protection to an outgoing packet (RFC 9001 Section 5.4.1)
 *
 * This must be called after the payload has been encrypted,
 * because the sample is taken from the encrypted payload.
 *
 * Steps:
 * 1. Locate sample at pn_offset + 4
 * 2. Generate mask using HP key
 * 3. Mask first byte
 * 4. Mask packet number bytes
 *
 * The packet buffer is modified in-place.
 */
ZTESTABLE_STATIC int quic_encrypt_header(uint8_t *packet, size_t packet_len,
					 size_t pn_offset,
					 size_t pn_length,
					 psa_key_id_t hp_key_id,
					 int cipher_algo)
{
	uint8_t mask[QUIC_HP_MASK_LEN] = { 0 };
	const uint8_t *sample;
	size_t sample_offset;

	/* Validate packet number length */
	if (pn_length < 1 || pn_length > QUIC_HP_MAX_PN_LEN) {
		return -1;
	}

	/* Sample starts at pn_offset + 4 */
	sample_offset = pn_offset + QUIC_HP_MAX_PN_LEN;

	/* Verify packet is long enough for sample */
	if (sample_offset + QUIC_HP_SAMPLE_LEN > packet_len) {
		return -1;
	}

	sample = &packet[sample_offset];

	/* Generate mask */
	if (quic_hp_mask(hp_key_id, cipher_algo, sample, mask) != 0) {
		return -1;
	}

	/* Mask first byte */
	if ((packet[0] & 0x80) != 0) {
		/* Long header: mask lower 4 bits */
		packet[0] ^= (mask[0] & 0x0F);
	} else {
		/* Short header: mask lower 5 bits */
		packet[0] ^= (mask[0] & 0x1F);
	}

	/* Mask packet number bytes */
	for (size_t i = 0; i < pn_length; i++) {
		packet[pn_offset + i] ^= mask[1 + i];
	}

	return 0;
}
#endif

/*
 * Construct AEAD nonce by XORing IV with packet number.
 * RFC 9001 Section 5.3
 *
 * The 62-bit packet number is left-padded with zeros to the size of the IV
 * and then XORed with the IV.
 */
ZTESTABLE_STATIC void quic_construct_nonce(const uint8_t *iv, size_t iv_len,
					   uint64_t packet_number, uint8_t *nonce)
{
	memcpy(nonce, iv, iv_len);

	/* XOR packet number into rightmost 8 bytes (big-endian) */
	for (int i = 0; i < 8; i++) {
		nonce[iv_len - 1 - i] ^= (uint8_t)(packet_number >> (i * 8));
	}
}

/*
 * Reconstruct full packet number from truncated value.
 * RFC 9000 Appendix A
 */
ZTESTABLE_STATIC uint64_t quic_reconstruct_pn(uint32_t truncated_pn,
					      size_t pn_nbits,
					      uint64_t largest_pn)
{
	uint64_t expected_pn = largest_pn + 1;
	uint64_t pn_win = 1ULL << pn_nbits;
	uint64_t pn_hwin = pn_win / 2;
	uint64_t pn_mask = pn_win - 1;
	uint64_t candidate_pn = (expected_pn & ~pn_mask) | truncated_pn;

	if (candidate_pn + pn_hwin <= expected_pn &&
	    candidate_pn + pn_win < (1ULL << 62)) {
		return candidate_pn + pn_win;
	}

	if (candidate_pn > expected_pn + pn_hwin &&
	    candidate_pn >= pn_win) {
		return candidate_pn - pn_win;
	}

	return candidate_pn;
}

/*
 * Get PSA algorithm for the cipher.
 */
static psa_algorithm_t quic_get_aead_alg(int cipher_algo)
{
	switch (cipher_algo) {
	case QUIC_CIPHER_AES_128_GCM:
	case QUIC_CIPHER_AES_256_GCM:
		return PSA_ALG_GCM;
	case QUIC_CIPHER_CHACHA20_POLY1305:
		return PSA_ALG_CHACHA20_POLY1305;
	case QUIC_CIPHER_AES_128_CCM:
		return PSA_ALG_CCM;
	default:
		return PSA_ALG_GCM;
	}
}

/**
 * Decrypt packet payload using AEAD.
 * RFC 9001 Section 5.3
 *
 * @param pp Packet protection cipher context
 * @param packet_number Full reconstructed packet number
 * @param header Unprotected header (used as AAD)
 * @param header_len Length of header
 * @param ciphertext Encrypted payload (including auth tag)
 * @param ciphertext_len Length of ciphertext
 * @param plaintext Output buffer for decrypted payload
 * @param plaintext_size Size of plaintext buffer
 * @param[out] plaintext_len Actual length of decrypted payload
 *
 * @return 0 on success, <0 on failure
 */
ZTESTABLE_STATIC int quic_decrypt_payload(struct quic_pp_cipher *pp,
					  uint64_t packet_number,
					  const uint8_t *header,
					  size_t header_len,
					  const uint8_t *ciphertext,
					  size_t ciphertext_len,
					  uint8_t *plaintext,
					  size_t plaintext_size,
					  size_t *plaintext_len)
{
	uint8_t nonce[TLS13_AEAD_NONCE_LENGTH];
	size_t expected_plaintext_len;
	psa_algorithm_t alg;
	psa_status_t status;

	if (!pp->initialized) {
		NET_DBG("Packet protection cipher not initialized");
		return -EINVAL;
	}

	/* Verify ciphertext has room for auth tag */
	if (ciphertext_len < QUIC_AEAD_TAG_LEN) {
		NET_DBG("Ciphertext too short for auth tag (%zu < %d)",
			ciphertext_len, QUIC_AEAD_TAG_LEN);
		return -EINVAL;
	}

	expected_plaintext_len = ciphertext_len - QUIC_AEAD_TAG_LEN;
	if (plaintext_size < expected_plaintext_len) {
		NET_DBG("Plaintext buffer too small (%zu < %zu)",
			plaintext_size, expected_plaintext_len);
		return -ENOBUFS;
	}

	/* Construct nonce: IV XOR packet_number */
	quic_construct_nonce(pp->iv, pp->iv_len, packet_number, nonce);

	alg = quic_get_aead_alg(pp->cipher_algo);

	status = psa_aead_decrypt(pp->key_id,
				  alg,
				  nonce, sizeof(nonce),
				  header, header_len,
				  ciphertext, ciphertext_len,
				  plaintext, plaintext_size,
				  plaintext_len);
	if (status != PSA_SUCCESS) {
		NET_DBG("AEAD decryption failed (status %d)", status);
		return -EBADMSG;
	}

	return 0;
}

/**
 * Encrypt packet payload using AEAD.
 * RFC 9001 Section 5.3
 *
 * This must be called before quic_encrypt_header()
 *
 * @param pp Packet protection cipher context
 * @param packet_number Packet number to use for nonce
 * @param header Unprotected header (used as AAD)
 * @param header_len Length of header
 * @param plaintext Payload to encrypt
 * @param plaintext_len Length of plaintext
 * @param ciphertext Output buffer for encrypted payload + tag
 * @param ciphertext_size Size of ciphertext buffer
 * @param[out] ciphertext_len Actual length of ciphertext (including tag)
 *
 * @return 0 on success, <0 on failure
 */
ZTESTABLE_STATIC int quic_encrypt_payload(struct quic_pp_cipher *pp,
					  uint64_t packet_number,
					  const uint8_t *header,
					  size_t header_len,
					  const uint8_t *plaintext,
					  size_t plaintext_len,
					  uint8_t *ciphertext,
					  size_t ciphertext_size,
					  size_t *ciphertext_len)
{
	uint8_t nonce[TLS13_AEAD_NONCE_LENGTH];
	size_t expected_ciphertext_len;
	psa_algorithm_t alg;
	psa_status_t status;

	if (!pp->initialized) {
		NET_DBG("Packet protection cipher not initialized");
		return -EINVAL;
	}

	expected_ciphertext_len = plaintext_len + QUIC_AEAD_TAG_LEN;
	if (ciphertext_size < expected_ciphertext_len) {
		NET_DBG("Ciphertext buffer too small (%zu < %zu)",
			ciphertext_size, expected_ciphertext_len);
		return -ENOBUFS;
	}

	quic_construct_nonce(pp->iv, pp->iv_len, packet_number, nonce);

	alg = quic_get_aead_alg(pp->cipher_algo);

	status = psa_aead_encrypt(pp->key_id,
				  alg,
				  nonce, sizeof(nonce),
				  header, header_len,
				  plaintext, plaintext_len,
				  ciphertext, ciphertext_size,
				  ciphertext_len);
	if (status != PSA_SUCCESS) {
		NET_DBG("AEAD encryption failed (status %d)", status);
		return -EIO;
	}

	return 0;
}

/*
 * Get largest packet number for the given encryption level.
 */
static uint64_t *quic_get_largest_pn(struct quic_endpoint *ep,
				     enum quic_packet_type ptype)
{
	switch (ptype) {
	case QUIC_PACKET_TYPE_INITIAL:
		return &ep->rx_pn.initial;
	case QUIC_PACKET_TYPE_HANDSHAKE:
		return &ep->rx_pn.handshake;
	case QUIC_PACKET_TYPE_0RTT:
		/* 0-RTT uses application PN space */
		return &ep->rx_pn.application;
	default:
		return &ep->rx_pn.application;
	}
}

/*
 * Get crypto context for the given packet type.
 */
static struct quic_crypto_context *quic_get_crypto_context(struct quic_endpoint *ep,
							   enum quic_packet_type ptype)
{
	switch (ptype) {
	case QUIC_PACKET_TYPE_INITIAL:
		return ep->crypto.initial.initialized ? &ep->crypto.initial : NULL;
	case QUIC_PACKET_TYPE_HANDSHAKE:
		return ep->crypto.handshake.initialized ? &ep->crypto.handshake : NULL;
	case QUIC_PACKET_TYPE_0RTT:
		return ep->crypto.early.initialized ? &ep->crypto.early : NULL;
	default:
		break;
	}

	return ep->crypto.application.initialized ? &ep->crypto.application : NULL;
}

/*
 * Result structure for fully decrypted packet.
 */
/*
 * Trial-decrypt a 1-RTT packet whose key phase bit does not match the
 * current RX phase with the next-generation keys (RFC 9001 Section 6.3).
 * The phase bit is attacker controlled until the AEAD check passes, so
 * nothing changes on failure: the packet is dropped and every key stays
 * as it was. On success the update commits atomically: the send keys
 * follow the peer to the new phase first if needed, then the current RX
 * keys become the previous generation, kept for reordered packets.
 */
static int quic_ku_rx_try_next(struct quic_endpoint *ep,
			       uint64_t full_pn,
			       const uint8_t *header, size_t header_len,
			       const uint8_t *ciphertext, size_t ciphertext_len,
			       uint8_t *plaintext, size_t plaintext_size,
			       size_t *plaintext_len)
{
	struct quic_key_update *ku = &ep->crypto.ku;
	struct quic_crypto_context *crypto = &ep->crypto.application;
	int ret;

	/* The next-generation keys are derived once per generation and kept
	 * across failed trials (RFC 9001 Section 6.3), so a forged phase bit
	 * costs one AEAD check like any other forged packet instead of a key
	 * derivation per packet.
	 */
	if (!ku->next_rx_pp.initialized) {
		ret = quic_ku_next_secret(ku, ku->rx_secret, ku->next_rx_secret);
		if (ret != 0) {
			return ret;
		}

		if (!quic_pp_setup_ex(&ku->next_rx_pp, ku->hash_alg,
				      ku->cipher_algo, ku->next_rx_secret,
				      ku->secret_len)) {
			crypto_zero(ku->next_rx_secret, sizeof(ku->next_rx_secret));
			return -EIO;
		}
	}

	ret = quic_decrypt_payload(&ku->next_rx_pp, full_pn, header, header_len,
				   ciphertext, ciphertext_len,
				   plaintext, plaintext_size, plaintext_len);
	if (ret != 0) {
		/* Unauthenticated phase flip: drop the packet, keep every
		 * key as it was, retain the derived candidate.
		 */
		return ret;
	}

	if (ku->tx_phase == ku->rx_phase) {
		/* The peer initiated this update, so move our send keys to
		 * the new phase too (RFC 9001 Section 6.2). Do it before
		 * committing the RX side so a failure leaves the whole
		 * state untouched and the peer's next packet retries the
		 * update from scratch.
		 */
		ret = quic_ku_advance_tx(ep);
		if (ret != 0) {
			return ret;
		}
	}

	if (ku->prev_rx_pp.initialized) {
		psa_destroy_key(ku->prev_rx_pp.key_id);
	}
	ku->prev_rx_pp = crypto->rx.pp;
	crypto->rx.pp = ku->next_rx_pp;
	crypto_zero(&ku->next_rx_pp, sizeof(ku->next_rx_pp));

	memcpy(ku->rx_secret, ku->next_rx_secret, ku->secret_len);
	crypto_zero(ku->next_rx_secret, sizeof(ku->next_rx_secret));
	ku->rx_phase ^= 1U;
	ku->rx_phase_first_pn = full_pn;

	NET_DBG("[EP:%p/%d] Key update committed, RX phase %u from pn %" PRIu64,
		ep, quic_get_by_ep(ep), ku->rx_phase, full_pn);

	return 0;
}

/**
 * Decrypt a complete QUIC packet (header protection + AEAD).
 *
 * 1. Remove header protection to get the packet number
 * 2. Reconstruct the full packet number
 * 3. Build the AAD from the unprotected header
 * 4. Decrypt the payload using AEAD
 *
 * @param ep QUIC endpoint
 * @param packet Complete protected packet
 * @param packet_len Length of packet
 * @param pn_offset Offset where packet number starts
 * @param ptype Packet type (Initial, Handshake, etc.)
 * @param plaintext Output buffer for decrypted frames
 * @param plaintext_size Size of plaintext buffer
 * @param result Output structure with decryption results
 *
 * @return 0 on success, <0 on failure
 */
ZTESTABLE_STATIC int quic_decrypt_packet(struct quic_endpoint *ep,
					 const uint8_t *packet,
					 size_t packet_len,
					 size_t pn_offset,
					 enum quic_packet_type ptype,
					 uint8_t *plaintext,
					 size_t plaintext_size,
					 struct quic_decrypted_packet *result)
{
	struct quic_crypto_context *crypto;
	struct quic_key_update *ku = &ep->crypto.ku;
	struct quic_pp_cipher *rx_pp;
	bool try_next_generation = false;
	uint8_t first_byte;
	uint32_t truncated_pn;
	size_t pn_length;
	uint64_t full_pn;
	uint64_t *largest_pn;
	uint8_t header_aad[128];
	size_t header_len;
	const uint8_t *ciphertext;
	size_t ciphertext_len;
	int ret;

	crypto = quic_get_crypto_context(ep, ptype);
	if (crypto == NULL) {
		NET_DBG("No crypto context for packet type %d", ptype);
		if (ptype == QUIC_PACKET_TYPE_HANDSHAKE ||
		    ptype == QUIC_PACKET_TYPE_1RTT) {
			/* These packets can arrive before the matching keys are installed
			 * or after that packet number space is no longer usable.
			 * Drop them without counting an invalid-key error.
			 */
			return -EAGAIN;
		}
		QUIC_EP_STAT_INC(ep, invalid_key);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -ENOENT;
	}

	/* Step 1: Remove header protection */
	ret = quic_decrypt_header(packet, packet_len, pn_offset,
				  crypto->rx.hp.key_id,
				  crypto->rx.hp.cipher_algo,
				  &first_byte,
				  &truncated_pn,
				  &pn_length);
	if (ret != 0) {
		NET_DBG("Header protection removal failed (%d)", ret);
		if (ret == -EINVAL || ret == -ENOBUFS) {
			QUIC_EP_STAT_INC(ep, invalid_packet_len);
		} else {
			QUIC_EP_STAT_INC(ep, decrypt_failed);
		}
		QUIC_EP_STAT_INC(ep, drop_rx);
		return ret;
	}

	/* Step 2: Reconstruct full packet number */
	largest_pn = quic_get_largest_pn(ep, ptype);
	full_pn = quic_reconstruct_pn(truncated_pn,
				      pn_length * 8, /* bits */
				      *largest_pn);

	NET_DBG("Packet number: truncated=%u, full=%" PRIu64 " (largest=%" PRIu64 ")",
		truncated_pn, full_pn, *largest_pn);

	/* Step 3: Build unprotected header for AAD */
	header_len = pn_offset + pn_length;

	if (header_len > sizeof(header_aad)) {
		NET_DBG("Header too large for AAD buffer");
		QUIC_EP_STAT_INC(ep, invalid_packet_len);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -ENOBUFS;
	}

	if (header_len > packet_len) {
		NET_DBG("Header length exceeds packet length");
		QUIC_EP_STAT_INC(ep, invalid_packet_len);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -EINVAL;
	}

	/* Copy original header bytes */
	memcpy(header_aad, packet, header_len);

	/* Replace first byte with unmasked value */
	header_aad[0] = first_byte;

	/* Replace packet number bytes with unmasked values (big-endian) */
	for (size_t i = 0; i < pn_length; i++) {
		header_aad[pn_offset + i] =
			(uint8_t)(truncated_pn >> (8 * (pn_length - 1 - i)));
	}

	/* Step 4: Locate ciphertext */
	ciphertext = &packet[header_len];
	ciphertext_len = packet_len - header_len;

	NET_DBG("Header len: %zu, ciphertext len: %zu (packet_len=%zu)",
		header_len, ciphertext_len, packet_len);

	if (ciphertext_len < QUIC_AEAD_TAG_LEN) {
		NET_DBG("Packet too short for AEAD tag (%zu < %d)",
			ciphertext_len, QUIC_AEAD_TAG_LEN);
		QUIC_EP_STAT_INC(ep, invalid_packet_len);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_HEXDUMP_DBG(ciphertext, MIN(ciphertext_len, 48), "ciphertext (first 48):");
	}

	/* Step 5: Select the RX keys by the key phase bit (RFC 9001
	 * Section 6.3) and decrypt the payload
	 */
	rx_pp = &crypto->rx.pp;

	if (ptype == QUIC_PACKET_TYPE_1RTT && ku->initialized &&
	    ((first_byte & QUIC_SHORT_KEY_PHASE_MASK) != 0U) != (ku->rx_phase != 0U)) {
		bool reordered = full_pn < ku->rx_phase_first_pn &&
				 ku->prev_rx_pp.initialized;

		/* A conformant peer does not initiate a key update before the
		 * handshake is confirmed (RFC 9001 Section 6.1), and responding
		 * to one would advance our own send keys before confirmation.
		 * Reject the packet without rotating; the caller closes the
		 * connection with KEY_UPDATE_ERROR.
		 */
		if (!reordered && !ep->handshake_confirmed) {
			NET_DBG("[EP:%p/%d] Key phase flip before handshake confirmed",
				ep, quic_get_by_ep(ep));
			QUIC_EP_STAT_INC(ep, drop_rx);
			return -EPROTO;
		}

		if (reordered) {
			/* Reordered packet from before the last update */
			rx_pp = &ku->prev_rx_pp;
		} else {
			try_next_generation = true;
		}
	}

	if (try_next_generation) {
		ret = quic_ku_rx_try_next(ep, full_pn,
					  header_aad, header_len,
					  ciphertext, ciphertext_len,
					  plaintext, plaintext_size,
					  &result->payload_len);
	} else {
		ret = quic_decrypt_payload(rx_pp,
					   full_pn,
					   header_aad, header_len,
					   ciphertext, ciphertext_len,
					   plaintext, plaintext_size,
					   &result->payload_len);
	}
	if (ret != 0) {
		NET_DBG("Payload decryption failed (%d)", ret);
		if (ret == -EBADMSG) {
			QUIC_EP_STAT_INC(ep, decrypt_failed);
		} else if (ret == -EINVAL || ret == -ENOBUFS) {
			QUIC_EP_STAT_INC(ep, invalid_packet_len);
		} else {
			QUIC_EP_STAT_INC(ep, invalid_key);
		}
		QUIC_EP_STAT_INC(ep, drop_rx);
		return ret;
	}

	/* Step 6: Update largest packet number */
	if (full_pn > *largest_pn) {
		*largest_pn = full_pn;
	}

	/* Track the lowest packet number seen in the current phase so
	 * reordered previous-generation packets keep resolving to the
	 * previous keys after an update.
	 */
	if (ptype == QUIC_PACKET_TYPE_1RTT && ku->initialized &&
	    !try_next_generation && rx_pp == &crypto->rx.pp &&
	    full_pn < ku->rx_phase_first_pn) {
		ku->rx_phase_first_pn = full_pn;
	}

	/* Fill result */
	result->payload = plaintext;
	result->packet_number = full_pn;
	result->type = ptype;
	result->first_byte = first_byte;

	return 0;
}

static int pollfd_remove(net_sa_family_t family, int sock)
{
#if defined(CONFIG_NET_IPV4)
	if (family == NET_AF_INET) {
		ARRAY_FOR_EACH_PTR(quic_ipv4_pollfds, sockfd) {
			if (sockfd->fd == sock) {
				sockfd->fd = -1;
				return 0;
			}
		}
	}
#endif

#if defined(CONFIG_NET_IPV6)
	if (family == NET_AF_INET6) {
		ARRAY_FOR_EACH_PTR(quic_ipv6_pollfds, sockfd) {
			if (sockfd->fd == sock) {
				sockfd->fd = -1;
				return 0;
			}
		}
	}
#endif
	return -ENOENT;
}

static bool quic_context_is_used(struct quic_context *ctx)
{
	return !!atomic_get(&ctx->refcount);
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static int quic_context_ref_debug(struct quic_context *ctx, const char *caller, int line)
#define quic_context_ref(ctx) quic_context_ref_debug(ctx, __func__, __LINE__)
#else
static int quic_context_ref(struct quic_context *ctx)
#endif
{
	atomic_val_t ref;

	do {
		ref = atomic_get(&ctx->refcount);
	} while (!atomic_cas(&ctx->refcount, ref, ref + 1));

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
	NET_DBG("[CO:%p/%d] Context ref %ld (%s():%d)", ctx, quic_get_by_conn(ctx),
		ref + 1, caller, line);
#endif

	return ref + 1;
}

/*
 * Take a reference only if the context is still alive. Its reference count
 * drops to zero before its teardown takes contexts_lock, so finding it on the
 * context list does not make it alive. Returns true when a reference was
 * taken.
 */
#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static bool quic_context_ref_unless_zero_debug(struct quic_context *ctx, const char *caller,
					       int line)
#define quic_context_ref_unless_zero(ctx)                                      \
	quic_context_ref_unless_zero_debug(ctx, __func__, __LINE__)
#else
static bool quic_context_ref_unless_zero(struct quic_context *ctx)
#endif
{
	atomic_val_t ref;

	do {
		ref = atomic_get(&ctx->refcount);
		if (ref == 0) {
			return false;
		}
	} while (!atomic_cas(&ctx->refcount, ref, ref + 1));

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
	NET_DBG("[CO:%p/%d] Context ref %ld (%s():%d)", ctx, quic_get_by_conn(ctx),
		ref + 1, caller, line);
#endif

	return true;
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static int quic_context_unref_debug(struct quic_context *ctx, const char *caller, int line)
#define quic_context_unref(ctx) quic_context_unref_debug(ctx, __func__, __LINE__)
#else
static int quic_context_unref(struct quic_context *ctx)
#endif
{
	struct quic_endpoint *released[CONFIG_QUIC_MAX_ENDPOINTS] = { 0 };
	struct quic_endpoint *ep, *tmp;
	int released_count = 0;
#if defined(CONFIG_QUIC_STATS_HISTORY)
	struct quic_closed_context_stats closed_stats;
	bool keep_closed_stats;
#endif
	atomic_val_t ref;

	do {
		ref = atomic_get(&ctx->refcount);
		if (ref == 0) {
			NET_DBG("[CO:%p/%d] Context freed already", ctx, quic_get_by_conn(ctx));
			return 0;
		}
	} while (!atomic_cas(&ctx->refcount, ref, ref - 1));

	if (ref > 1) {
#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
		NET_DBG("[CO:%p/%d] Context sock %d ref %d by %s():%d", ctx, quic_get_by_conn(ctx),
			ctx->sock, (int)(ref - 1), caller, line);
#endif
		return ref - 1;
	}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
	NET_DBG("[CO:%p/%d] Context released (was sock=%d) by %s():%d", ctx,
		quic_get_by_conn(ctx), ctx->sock, caller, line);
#endif

	/* quic_endpoint_unref() takes contexts_lock and then endpoints_lock,
	 * so take them in that order here too; taking them the other way
	 * round deadlocks against the RX path. The references themselves are
	 * dropped only after both locks are released: the final unref cancels
	 * the endpoint's PTO work synchronously, and the PTO handler takes
	 * contexts_lock, so unreferencing under the lock can deadlock against
	 * a PTO that is firing at the same time.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&endpoints_lock, K_FOREVER);

#if defined(CONFIG_QUIC_STATS_HISTORY)
	keep_closed_stats = quic_prepare_closed_context_stats(ctx, &closed_stats);
#endif

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->endpoints, ep, tmp, node) {
		quic_stats_merge_endpoint(ctx, ep);
		sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
		if (atomic_test_bit(&ctx->flags, QUIC_CONTEXT_APP_CLOSE)) {
			quic_endpoint_send_application_close(ep, ctx->app_close_code, NULL);
		} else {
			quic_endpoint_send_connection_close(ep, 0, NULL);
		}

		/* The list reference is dropped once, by whoever takes it
		 * first
		 */
		if (!ep->list_ref_dropped) {
			ep->list_ref_dropped = true;
			released[released_count++] = ep;
		}

		if (ctx->listen == ep) {
			ctx->listen = NULL;
		}
	}

	if (ctx->listen != NULL) {
		if (!ctx->listen->list_ref_dropped) {
			ctx->listen->list_ref_dropped = true;
			released[released_count++] = ctx->listen;
		}

		ctx->listen = NULL;
	}

	k_mutex_unlock(&endpoints_lock);
	k_mutex_unlock(&contexts_lock);

	/* The detached endpoints stay alive until these drops: each still
	 * carries the reference the context list held for it.
	 */
	for (int i = 0; i < released_count; i++) {
		quic_endpoint_unref(released[i]);
	}

#if defined(CONFIG_QUIC_STATS_HISTORY)
	if (keep_closed_stats) {
		quic_store_closed_context_stats(ctx, &closed_stats);
	}
#endif

	if (ctx->sock >= 0) {
		zsock_close(ctx->sock);
		ctx->sock = -1;
	}

	return 0;
}

static bool quic_stream_is_used(struct quic_stream *stream)
{
	return !!atomic_get(&stream->refcount);
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static int quic_stream_ref_debug(struct quic_stream *stream, const char *caller, int line)
#define quic_stream_ref(stream) quic_stream_ref_debug(stream, __func__, __LINE__)
#else
static int quic_stream_ref(struct quic_stream *stream)
#endif
{
	atomic_val_t ref;

	do {
		ref = atomic_get(&stream->refcount);
	} while (!atomic_cas(&stream->refcount, ref, ref + 1));

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
	NET_DBG("[ST:%p/%d] Stream ref %d (%s():%d)", stream, quic_get_by_stream(stream),
		(int)(ref + 1), caller, line);
#endif

	return ref + 1;
}

/* Take a reference only if the stream is still alive (refcount > 0). Unlike
 * quic_stream_ref(), this never resurrects a stream whose refcount has already
 * dropped to 0 (i.e. is being freed). Returns true if a reference was taken.
 */
static bool quic_stream_ref_if_used(struct quic_stream *stream)
{
	atomic_val_t ref;

	do {
		ref = atomic_get(&stream->refcount);
		if (ref == 0) {
			return false;
		}
	} while (!atomic_cas(&stream->refcount, ref, ref + 1));

	return true;
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static int quic_stream_unref_debug(struct quic_stream *stream, const char *caller, int line)
#define quic_stream_unref(stream) quic_stream_unref_debug(stream, __func__, __LINE__)
#else
static int quic_stream_unref(struct quic_stream *stream)
#endif
{
	struct quic_context *conn;
	struct quic_endpoint *ep;
	atomic_val_t ref;

	do {
		ref = atomic_get(&stream->refcount);
		if (ref == 0) {
			NET_DBG("[ST:%p/%d] Stream %" PRIu64 " freed already",
				stream, quic_get_by_stream(stream), stream->id);
			return 0;
		}
	} while (!atomic_cas(&stream->refcount, ref, ref - 1));

	if (ref > 1) {
#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
		NET_DBG("[ST:%p/%d] Stream %" PRIu64 " sock %d ref %d by %s():%d",
			stream, quic_get_by_stream(stream), stream->id,
			stream->sock, (int)(ref - 1), caller, line);
#endif
		return ref - 1;
	}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
	NET_DBG("[ST:%p/%d] Stream %" PRIu64 " released (was sock=%d) by %s():%d",
		stream, quic_get_by_stream(stream), stream->id, stream->sock, caller, line);
#endif

	quic_stream_flush_queue(stream);

	/*
	 * If this was a peer-initiated stream (RFC 9000 ch. 4.6) freeing its slot
	 * back to the pool, advance our advertised stream limit by 1 so the peer
	 * can open another stream in place of the one that just closed.
	 *
	 * Peer-initiated streams on a server endpoint have bit 0 == 0 (client bit).
	 * Peer-initiated streams on a client endpoint have bit 0 == 1 (server bit).
	 * Bidi streams have bit 1 == 0; uni streams have bit 1 == 1.
	 *
	 * The connection can be torn down by another thread while this runs,
	 * which clears stream->ep, so one endpoint is taken with a reference
	 * and used throughout.
	 */
	ep = stream->id != QUIC_STREAM_ID_UNASSIGNED ? quic_stream_endpoint_get(stream) : NULL;
	if (ep != NULL) {
		bool is_server = ep->is_server;
		bool peer_init = ((stream->id & 1u) == 0u) == is_server;
		bool is_bidi = (stream->id & 2u) == 0u;

		if (peer_init) {
			if (is_bidi && ep->rx_sl.open_bidi > 0) {
				ep->rx_sl.open_bidi--;

				/*
				 * Slide the cumulative limit up by 1: the freed slot
				 * is now available for a future stream.  Notify the
				 * peer so it can unblock if it was waiting.
				 */
				ep->rx_sl.max_bidi++;
				(void)quic_send_max_streams(ep, true);

				NET_DBG("[EP:%p/%d] Stream %" PRIu64 " closed, "
					"open_bidi=%" PRIu64 " max_bidi=%" PRIu64,
					ep, quic_get_by_ep(ep),
					stream->id,
					ep->rx_sl.open_bidi,
					ep->rx_sl.max_bidi);

			} else if (!is_bidi && ep->rx_sl.open_uni > 0) {
				ep->rx_sl.open_uni--;
				ep->rx_sl.max_uni++;
				(void)quic_send_max_streams(ep, false);
			}
		}

		quic_endpoint_unref(ep);
	}

	/* The accept hand-over moves a stream to another context under
	 * streams_lock, so the context whose reference the stream holds is
	 * read and the stream detached from it under the same lock.
	 */
	k_mutex_lock(&streams_lock, K_FOREVER);

	conn = stream->conn;
	if (conn != NULL) {
		sys_slist_find_and_remove(&conn->streams, &stream->node);
		stream->conn = NULL;
	}

	k_mutex_unlock(&streams_lock);

	if (conn != NULL) {
		quic_context_unref(conn);
	}

	if (stream->sock >= 0) {
		zsock_close(stream->sock);
		stream->sock = -1;
	}

	/*
	 * The stream fd must be closed by the caller (HTTP layer) via
	 * zsock_close() BEFORE quic_stream_unref() is called.
	 * quic_stream_close_vmeth() clears stream->sock = -1 before
	 * calling us, so this should never trigger. If it does, it
	 * indicates a missing zsock_close() somewhere.
	 */
	if (stream->sock >= 0) {
		NET_WARN("[ST:%p/%d] Stream %" PRIu64 " freed with open fd %d, "
			 "missing zsock_close() in caller",
			 stream, quic_get_by_stream(stream),
			 stream->id, stream->sock);
		stream->sock = -1;
	}

	return 0;
}

/* The streams whose last reference was dropped where they cannot be released */
static K_FIFO_DEFINE(quic_stream_release_q);

static void quic_stream_release_work_handler(struct k_work *work)
{
	struct quic_stream *stream;

	ARG_UNUSED(work);

	stream = k_fifo_get(&quic_stream_release_q, K_NO_WAIT);
	while (stream != NULL) {
		(void)quic_stream_unref(stream);
		stream = k_fifo_get(&quic_stream_release_q, K_NO_WAIT);
	}
}

ZTESTABLE_STATIC K_WORK_DEFINE(quic_stream_release_work, quic_stream_release_work_handler);

/*
 * Drop a reference while holding ep->recovery.lock. The release of a stream
 * can send MAX_STREAMS, which takes ep->send_lock, and a sender holds that
 * lock while it records the packet under ep->recovery.lock. The last
 * reference is therefore dropped from the QUIC recovery work queue, which
 * has the stack of the QUIC service thread. A stream with
 * one reference is on no accept queue, as the queue holds a reference of its
 * own, so its fifo word is free.
 */
ZTESTABLE_STATIC void quic_stream_unref_deferred(struct quic_stream *stream)
{
	atomic_val_t ref;

	do {
		ref = atomic_get(&stream->refcount);
		if (ref == 1) {
			k_fifo_put(&quic_stream_release_q, stream);
			(void)k_work_submit_to_queue(&quic_recovery_work_q,
						     &quic_stream_release_work);
			return;
		}
	} while (!atomic_cas(&stream->refcount, ref, ref - 1));
}

/*
 * Once the FIN is sent, the sending part of a stream is in the Data Sent
 * state of RFC 9000 ch. 3.1, where "the endpoint only retransmits stream
 * data as necessary", until all of it is acknowledged in Data Recvd. Both
 * the retransmission and the ACKs find the stream by its ID, so a stream that
 * the application closes in Data Sent keeps the reference of the application
 * until then. The wait ends early when the stream is reset, as no STREAM
 * frame is sent after a RESET_STREAM (ch. 19.4), and when the connection
 * ends. Whoever ends the wait first drops the reference.
 */

/* Called with tx_lock held */
static bool quic_stream_tx_done(const struct quic_stream *stream)
{
	return stream->tx_reset || (stream->tx_fin_acked && stream->tx_buf.len == 0U);
}

/* Returns true if the caller ends the wait and drops the reference */
static bool quic_stream_kept_end(struct quic_stream *stream)
{
	return atomic_clear(&stream->tx_kept) != 0;
}

/* Called when the application closes the stream. Returns true if the stream
 * keeps the reference of the application, which the caller then does not
 * drop.
 */
static bool quic_stream_keep_until_acked(struct quic_stream *stream)
{
	bool fin_sent;
	bool done;

	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	fin_sent = stream->tx_fin_sent;
	k_mutex_unlock(&stream->tx_lock);

	if (!fin_sent) {
		return false;
	}

	/* Nobody reads the stream any more */
	stream->read_closed = true;

	/* The end of the connection clears stream->ep under streams_lock
	 * before it ends the wait, so a stream whose connection is gone, or
	 * goes away later, is not left waiting. A stream that is released
	 * already has no connection either. Closing the connection socket sets
	 * app_closed under streams_lock before it ends the wait, so a stream
	 * closed after its connection is not kept either.
	 */
	k_mutex_lock(&streams_lock, K_FOREVER);

	if (stream->ep == NULL || stream->conn == NULL || stream->conn->app_closed) {
		k_mutex_unlock(&streams_lock);
		return false;
	}

	(void)atomic_set(&stream->tx_kept, 1);

	k_mutex_unlock(&streams_lock);

	NET_DBG("[ST:%p/%d] Stream %" PRIu64 " kept until its data is acknowledged",
		stream, quic_get_by_stream(stream), stream->id);

	/* The ACK path sets tx_fin_acked under tx_lock before it ends the
	 * wait, so either it sees the flag set above, or the check below
	 * sees everything acknowledged.
	 */
	k_mutex_lock(&stream->tx_lock, K_FOREVER);
	done = quic_stream_tx_done(stream);
	k_mutex_unlock(&stream->tx_lock);

	return !(done && quic_stream_kept_end(stream));
}

static bool quic_endpoint_is_used(struct quic_endpoint *ep)
{
	return !!atomic_get(&ep->refcount);
}

/* Drop the reference that an endpoint has for being on the endpoint list of
 * a context. The context that goes away, a timeout and a packet that ends
 * the connection can each want to, and only the first of them does. The
 * caller holds a reference of its own, so the endpoint is there to look at.
 */
static void quic_endpoint_drop_list_ref(struct quic_endpoint *ep)
{
	bool drop;

	k_mutex_lock(&contexts_lock, K_FOREVER);
	drop = !ep->list_ref_dropped;
	ep->list_ref_dropped = true;
	k_mutex_unlock(&contexts_lock);

	if (drop) {
		quic_endpoint_unref(ep);
	}
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static int quic_endpoint_ref_debug(struct quic_endpoint *ep, const char *caller, int line)
#define quic_endpoint_ref(ep) quic_endpoint_ref_debug(ep, __func__, __LINE__)
#else
static int quic_endpoint_ref(struct quic_endpoint *ep)
#endif
{
	atomic_val_t ref;

	do {
		ref = atomic_get(&ep->refcount);
	} while (!atomic_cas(&ep->refcount, ref, ref + 1));

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
	NET_DBG("[EP:%p/%d] ref %d (%s():%d)", ep, quic_get_by_ep(ep),
		(int)(ref + 1), caller, line);
#endif

	return ref + 1;
}

/*
 * Take a reference only if the endpoint is still alive. A plain
 * quic_endpoint_ref() would resurrect an endpoint whose refcount already
 * dropped to zero, i.e. one that quic_endpoint_unref() has committed to
 * freeing. Callers that look an endpoint up from a table it does not own
 * must use this so the slab slot cannot be freed and reused underneath them.
 * Returns true when a reference was taken.
 */
static bool quic_endpoint_ref_unless_zero(struct quic_endpoint *ep)
{
	atomic_val_t ref;

	do {
		ref = atomic_get(&ep->refcount);
		if (ref == 0) {
			return false;
		}
	} while (!atomic_cas(&ep->refcount, ref, ref + 1));

	return true;
}

/* Notify all streams associated with this endpoint that the connection is closed */
ZTESTABLE_STATIC void quic_endpoint_notify_streams_closed(struct quic_endpoint *ep)
{
	int i;

	/* Wake any client-side stream_open() waiters that are still blocked on the
	 * handshake outcome.
	 */
	if (!ep->handshake.completed) {
		k_sem_give(&ep->handshake.sem);
	}

	k_mutex_lock(&contexts_lock, K_FOREVER);

	for (i = 0; i < ARRAY_SIZE(contexts); i++) {
		struct quic_context *ctx = &contexts[i];
		struct quic_stream *stream, *tmp;
		bool affected;

		if (!quic_context_is_used(ctx)) {
			continue;
		}

		/* Only the connection the endpoint belongs to, or that has
		 * streams on it, is closed. Other connections, including a
		 * new one that reuses the context of a closed one, are not.
		 */
		k_mutex_lock(&endpoints_lock, K_FOREVER);
		affected = sys_slist_find(&ctx->endpoints, &ep->node, NULL);
		k_mutex_unlock(&endpoints_lock);

		/* The stream list is changed under streams_lock: a stream that
		 * is released at the same time unlinks itself holding only that
		 * lock.
		 */
		k_mutex_lock(&streams_lock, K_FOREVER);

		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->streams, stream, tmp, node) {
			if (stream->ep == ep) {
				affected = true;

				NET_DBG("[EP:%p/%d] Notifying stream %" PRIu64
					" of connection close",
					ep, quic_get_by_ep(ep), stream->id);

				/* Mark stream as closed */
				stream->ep = NULL;

				/* Wake up any waiting readers */
				k_condvar_signal(&stream->cond.recv);
				k_poll_signal_raise(&stream->recv.signal, 0);

				sys_slist_find_and_remove(&ctx->streams, &stream->node);

				/* A stream the application closed waited for
				 * ACKs that do not come any more. The locks
				 * held here are taken by its release, which is
				 * left to the work queue.
				 */
				if (quic_stream_kept_end(stream)) {
					quic_stream_unref_deferred(stream);
				}

				ep->is_closing_notified = true;
			}
		}

		k_mutex_unlock(&streams_lock);

		/* A listening socket is closed only by its own endpoint, not by
		 * a connection that goes away before it is accepted. The
		 * streams of that connection were released above all the same.
		 */
		if (!affected || (ctx->is_listening && ctx->listen != ep)) {
			continue;
		}

		ctx->error_code = ECONNRESET;
		ctx->closed = true;

		/* This will release any accepts waiting on this stream */
		k_sem_give(&ctx->incoming.stream_sem);

		/* and a poll() that waits for a stream to open */
		k_poll_signal_raise(&ctx->stream_credit, 0);
	}

	k_mutex_unlock(&contexts_lock);
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static int quic_endpoint_unref_debug(struct quic_endpoint *ep, const char *caller, int line)
#else
static int quic_endpoint_unref(struct quic_endpoint *ep)
#endif
{
	struct quic_endpoint *parent = NULL;
	atomic_val_t ref;
	int ret;

	do {
		ref = atomic_get(&ep->refcount);
		if (ref == 0) {
			NET_DBG("[EP:%p/%d] freed already", ep, quic_get_by_ep(ep));
			return 0;
		}
	} while (!atomic_cas(&ep->refcount, ref, ref - 1));

	if (ref > 1) {
#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
		NET_DBG("[EP:%p/%d] sock %d ref %d by %s():%d", ep,
			quic_get_by_ep(ep), ep->sock,
			(int)(ref - 1), caller, line);
#endif
		return ref - 1;
	}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
	NET_DBG("[EP:%p/%d] Endpoint released (was sock=%d) by %s():%d", ep,
		quic_get_by_ep(ep), ep->sock, caller, line);
#endif

	quic_recovery_begin_shutdown(ep);

	/* Only close socket if we own it (parent endpoint with valid socket) */
	if (ep->sock >= 0 && ep->parent == NULL) {
		const struct net_socket_service_desc *svc;

		NET_DBG("[EP:%p/%d] Closing endpoint socket %d", ep,
			quic_get_by_ep(ep), ep->sock);

		ret = pollfd_remove(ep->local_addr.ss_family, ep->sock);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] Cannot remove socket %d from pollfds (%d)",
				ep, quic_get_by_ep(ep), ep->sock, ret);
		}

		if (ep->local_addr.ss_family == NET_AF_INET) {
			NET_DBG("[EP:%p/%d] %s socket service handler for IPv%d",
				ep, quic_get_by_ep(ep), "Unregistering", 4);
			svc = COND_CODE_1(CONFIG_NET_IPV4, (&svc4), (NULL));

			ret = net_socket_service_register(svc,
					COND_CODE_1(CONFIG_NET_IPV4,
						    (quic_ipv4_pollfds), (NULL)),
					COND_CODE_1(CONFIG_NET_IPV4,
						    (ARRAY_SIZE(quic_ipv4_pollfds)), (0)),
					ep);
		} else if (ep->local_addr.ss_family == NET_AF_INET6) {
			NET_DBG("[EP:%p/%d] %s socket service handler for IPv%d",
				ep, quic_get_by_ep(ep), "Unregistering", 6);
			svc = COND_CODE_1(CONFIG_NET_IPV6, (&svc6), (NULL));

			ret = net_socket_service_register(svc,
					COND_CODE_1(CONFIG_NET_IPV6,
						    (quic_ipv6_pollfds), (NULL)),
					COND_CODE_1(CONFIG_NET_IPV6,
						    (ARRAY_SIZE(quic_ipv6_pollfds)), (0)),
					ep);
		}

		if (ret < 0) {
			NET_DBG("Cannot %sregister socket service handler (%d)", "un", ret);
		}

		zsock_close(ep->sock);
	}

	if (ep->is_closing_notified) {
		NET_DBG("[EP:%p/%d] Already notified streams closing", ep,
			quic_get_by_ep(ep));
	} else {
		NET_DBG("[EP:%p/%d] Notifying streams of connection close", ep,
			quic_get_by_ep(ep));
		quic_endpoint_notify_streams_closed(ep);
	}

	/* Remove this endpoint from its owning context's endpoint list.
	 * Without this, the freed slot's node.next is zeroed by memset in
	 * alloc_endpoint, corrupting any context slist that still references
	 * this node.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&endpoints_lock, K_FOREVER);

	for (int i = 0; i < ARRAY_SIZE(contexts); i++) {
		if (!quic_context_is_used(&contexts[i])) {
			continue;
		}

		if (sys_slist_find_and_remove(&contexts[i].endpoints, &ep->node)) {
			quic_stats_merge_endpoint(&contexts[i], ep);
			break;
		}
	}

	/* Always clean up endpoint state */
	quic_tls_cleanup(&ep->crypto.tls);

	quic_crypto_context_destroy(&ep->crypto.initial);
	quic_crypto_context_destroy(&ep->crypto.handshake);
	quic_crypto_context_destroy(&ep->crypto.application);
	quic_crypto_context_destroy(&ep->crypto.early);
	quic_key_update_destroy(&ep->crypto.ku);

	if (ep->parent != NULL) {
		/* The ref was taken in quic_endpoint_create() when we assigned
		 * the parent. Drop it after the locks below are released: if
		 * it is the parent's final reference, releasing it cancels
		 * the parent's PTO work synchronously, which can deadlock
		 * under contexts_lock against a PTO handler taking that lock.
		 */
		parent = ep->parent;
		ep->parent = NULL;
	}

	ep->sock = -1;

	__ASSERT(ep->slab_index >= 0 && ep->slab_index < ARRAY_SIZE(endpoints),
		 "Invalid slab index %d for endpoint %p", ep->slab_index, ep);

	NET_DBG("[EP:%p/%d] Freeing endpoint from slab %p", ep, quic_get_by_ep(ep), ep->slab);

	ep->slab_index = -1;

	/* quic_recovery_begin_shutdown() (called above via the unref path) must
	 * have cancelled pto_work before we get here: endpoint_alloc() memsets
	 * the reused slab slot, and zeroing a still-linked _timeout node would
	 * corrupt the global kernel timeout list and surface as a baffling
	 * assert in unrelated code. Catch any future teardown regression here.
	 */
	__ASSERT(!sys_dnode_is_linked(&ep->recovery.pto_work.timeout.node),
		 "pto_work still linked at endpoint free");

	k_mem_slab_free(ep->slab, (void *)ep);

	k_mutex_unlock(&endpoints_lock);
	k_mutex_unlock(&contexts_lock);

	if (parent != NULL) {
		quic_endpoint_unref(parent);
	}

	return 0;
}

static struct quic_endpoint *find_endpoint(const struct net_sockaddr *remote_addr,
					   const struct net_sockaddr *local_addr,
					   uint8_t *peer_cid, uint8_t peer_cid_len,
					   uint8_t *my_cid, uint8_t my_cid_len)
{
	struct quic_endpoint *ep = NULL;

	ARRAY_FOR_EACH(endpoints, i) {
		if (endpoints[i] == NULL || atomic_get(&endpoints[i]->refcount) == 0) {
			continue;
		}

		if (endpoints[i]->sock < 0) {
			continue;
		}

		/* For client endpoints, the server's SCID in the response won't match
		 * the client's stored peer_cid (the DCID we sent in ClientHello).
		 * So we skip peer_cid matching for client endpoints and rely on
		 * my_cid and address matching.
		 */
		if (peer_cid != NULL && endpoints[i]->is_server &&
		    (peer_cid_len != endpoints[i]->peer_cid_len ||
		     memcmp(peer_cid, endpoints[i]->peer_cid, peer_cid_len) != 0)) {
			continue;
		}

		if (my_cid != NULL &&
		    (my_cid_len != endpoints[i]->my_cid_len ||
		     memcmp(my_cid, endpoints[i]->my_cid, my_cid_len) != 0)) {
			/* For server endpoints, if the incoming DCID (my_cid) doesn't match
			 * our new generated my_cid, check if it matches the original DCID
			 * sent by the client. This handles retransmitted Initial packets.
			 */
			if (!endpoints[i]->is_server ||
			    endpoints[i]->peer_orig_dcid_len == 0 ||
			    my_cid_len != endpoints[i]->peer_orig_dcid_len ||
			    memcmp(my_cid, endpoints[i]->peer_orig_dcid, my_cid_len) != 0) {
				continue;
			}
		}

		if (IS_ENABLED(CONFIG_NET_IPV4) && remote_addr->sa_family == NET_AF_INET) {
			struct net_sockaddr_in *raddr_in =
				net_sin(net_sad(&endpoints[i]->remote_addr));
			struct net_sockaddr_in *laddr_in =
				net_sin(net_sad(&endpoints[i]->local_addr));

			if (raddr_in->sin_family != NET_AF_INET) {
				goto check_next;
			}

			if (net_ipv4_addr_cmp(&raddr_in->sin_addr,
					      &net_sin(remote_addr)->sin_addr) &&
			    raddr_in->sin_port == net_sin(remote_addr)->sin_port) {
				/* If we do not care what the local address is,
				 * return the first match.
				 */
				if (local_addr == NULL) {
					ep = endpoints[i];
					break;
				}

				if (net_ipv4_addr_cmp(&laddr_in->sin_addr,
						      &net_sin(local_addr)->sin_addr) &&
				    laddr_in->sin_port == net_sin(local_addr)->sin_port) {
					ep = endpoints[i];
					break;
				}

				continue;
			}
		}

check_next:
		if (IS_ENABLED(CONFIG_NET_IPV6) && remote_addr->sa_family == NET_AF_INET6) {
			struct net_sockaddr_in6 *raddr_in =
				net_sin6(net_sad(&endpoints[i]->remote_addr));
			struct net_sockaddr_in6 *laddr_in =
				net_sin6(net_sad(&endpoints[i]->local_addr));

			if (raddr_in->sin6_family != NET_AF_INET6) {
				continue;
			}

			if (net_ipv6_addr_cmp(&raddr_in->sin6_addr,
					      &net_sin6(remote_addr)->sin6_addr) &&
			    raddr_in->sin6_port == net_sin6(remote_addr)->sin6_port) {
				/* If we do not care what the local address is,
				 * return the first match.
				 */
				if (local_addr == NULL) {
					ep = endpoints[i];
					break;
				}

				if (net_ipv6_addr_cmp(&laddr_in->sin6_addr,
						      &net_sin6(local_addr)->sin6_addr) &&
				    laddr_in->sin6_port == net_sin6(local_addr)->sin6_port) {
					ep = endpoints[i];
					break;
				}

				continue;
			}
		}
	}

	return ep;
}

static struct quic_endpoint *find_endpoint_lock(const struct net_sockaddr *remote_addr,
						const struct net_sockaddr *local_addr,
						uint8_t *peer_cid, uint8_t peer_cid_len,
						uint8_t *my_cid, uint8_t my_cid_len)
{
	struct quic_endpoint *ep;

	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ep = find_endpoint(remote_addr, local_addr, peer_cid, peer_cid_len,
			  my_cid, my_cid_len);

	/* Pin the endpoint while still holding the lock. The slab free in
	 * quic_endpoint_unref() runs under this same lock, so an endpoint that
	 * survived the ref_unless_zero cannot be freed until the caller
	 * releases the reference taken here.
	 */
	if (ep != NULL && !quic_endpoint_ref_unless_zero(ep)) {
		ep = NULL;
	}

	k_mutex_unlock(&endpoints_lock);

	return ep;
}

/*
 * Look up an endpoint by address and connection ID.
 *
 * The endpoint is returned with a reference held, so the caller must release
 * it with quic_endpoint_unref() on every path once done. Without it, a
 * concurrent context close or idle timeout could free and reuse the slab slot
 * while the RX path is still decrypting into it; the owning context's own
 * reference does not prevent that, as closing the context is what drops it.
 */
static struct quic_endpoint *quic_endpoint_lookup(const struct net_sockaddr *remote_addr,
						  const struct net_sockaddr *local_addr,
						  uint8_t *peer_cid, uint8_t peer_cid_len,
						  uint8_t *my_cid, uint8_t my_cid_len)
{
	return find_endpoint_lock(remote_addr, local_addr,
				  peer_cid, peer_cid_len,
				  my_cid, my_cid_len);
}

static struct quic_endpoint *find_local_endpoint(const struct net_sockaddr *local_addr)
{
	struct quic_endpoint *ep = NULL;

	if (local_addr == NULL) {
		return NULL;
	}

	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ARRAY_FOR_EACH(endpoints, i) {
		if (endpoints[i] == NULL || atomic_get(&endpoints[i]->refcount) == 0) {
			continue;
		}

		/* The connections of a listener share its address, only the
		 * listener itself is looked for
		 */
		if (!endpoints[i]->is_server || endpoints[i]->parent != NULL) {
			continue;
		}

		if (IS_ENABLED(CONFIG_NET_IPV4) && local_addr->sa_family == NET_AF_INET) {
			struct net_sockaddr_in *laddr_in =
				net_sin(net_sad(&endpoints[i]->local_addr));

			if (laddr_in->sin_family != NET_AF_INET) {
				goto check_next;
			}

			if (net_ipv4_addr_cmp(&laddr_in->sin_addr,
					      &net_sin(local_addr)->sin_addr) &&
			    (net_sin(local_addr)->sin_port == 0 ||
			     laddr_in->sin_port == net_sin(local_addr)->sin_port)) {
				/* No reference is taken on a listener that
				 * is being freed
				 */
				if (quic_endpoint_ref_unless_zero(endpoints[i])) {
					ep = endpoints[i];
				}

				break;
			}
		}

check_next:
		if (IS_ENABLED(CONFIG_NET_IPV6) && local_addr->sa_family == NET_AF_INET6) {
			struct net_sockaddr_in6 *laddr_in =
				net_sin6(net_sad(&endpoints[i]->local_addr));

			if (laddr_in->sin6_family != NET_AF_INET6) {
				continue;
			}

			if (net_ipv6_addr_cmp(&laddr_in->sin6_addr,
					      &net_sin6(local_addr)->sin6_addr) &&
			    (net_sin6(local_addr)->sin6_port == 0 ||
			     laddr_in->sin6_port == net_sin6(local_addr)->sin6_port)) {
				/* No reference is taken on a listener that
				 * is being freed
				 */
				if (quic_endpoint_ref_unless_zero(endpoints[i])) {
					ep = endpoints[i];
				}

				break;
			}
		}
	}

	k_mutex_unlock(&endpoints_lock);

	return ep;
}

/* Find endpoint by socket fd, returns endpoint that owns the socket */
static struct quic_endpoint *find_endpoint_by_sock(int sock)
{
	struct quic_endpoint *ep = NULL;

	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ARRAY_FOR_EACH(endpoints, i) {
		if (endpoints[i] == NULL || atomic_get(&endpoints[i]->refcount) == 0) {
			continue;
		}

		if (endpoints[i]->sock == sock) {
			ep = endpoints[i];
			break;
		}
	}

	/* Pin the endpoint while still holding the lock, as quic_endpoint_lookup()
	 * does. The RX path dereferences it and fills its pending buffer, so the
	 * slab slot must not be freed underneath it. The caller releases this
	 * reference on every path.
	 */
	if (ep != NULL && !quic_endpoint_ref_unless_zero(ep)) {
		ep = NULL;
	}

	k_mutex_unlock(&endpoints_lock);

	return ep;
}

/* The longest the idle timeout checker sleeps at a time. The idle timeout in
 * effect can be the peer's, up to 2^62 - 1 ms, which does not fit the tick
 * count of every timeout configuration. An hour fits at any practical tick
 * rate, and the checker works out the remaining time again when it wakes up.
 */
#define QUIC_IDLE_CHECK_MAX_DELAY_MS ((int64_t)60 * 60 * MSEC_PER_SEC)

/* Get the next idle timeout checker interval in milliseconds */
static void quic_check_idle_timeouts(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct quic_endpoint *expired[CONFIG_QUIC_MAX_ENDPOINTS];
	int64_t now = k_uptime_get();
	int64_t shortest = 0;
	int expired_count = 0;

	/* This sweep releases endpoints, and quic_endpoint_unref() takes
	 * contexts_lock before endpoints_lock. Follow the same order here,
	 * but drop the references only after both locks are released: the
	 * final unref cancels the endpoint's PTO work synchronously, and the
	 * PTO handler takes contexts_lock, so releasing under the lock can
	 * deadlock against a PTO that is firing at the same time.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&endpoints_lock, K_FOREVER);

	for (int i = 0; i < CONFIG_QUIC_MAX_ENDPOINTS; i++) {
		struct quic_endpoint *ep = endpoints[i];
		int64_t idle_time, idle_start, idle_timeout, remaining;
		uint64_t negotiated_ms;
		k_spinlock_key_t key;
		bool idle_disabled;

		if (ep == NULL || !quic_endpoint_is_used(ep)) {
			continue;
		}

		/* The references left on an endpoint whose list reference is
		 * gone belong to whoever is using it, and they drop them
		 * themselves
		 */
		if (ep->list_ref_dropped) {
			continue;
		}

		/* Skip handshake timeout for listening endpoints (server parent).
		 * Listening endpoints don't perform handshakes, they just wait for
		 * incoming connections. Only child endpoints (with parent != NULL)
		 * or client endpoints should have handshake timeout.
		 */
		if (ep->is_server && ep->parent == NULL) {
			/* This is a listening endpoint, skip handshake/idle checks */
			continue;
		}

		/* Check handshake timeout */
		if (!ep->handshake.completed) {
			int64_t handshake_time;

			/* A client starts its handshake with the first
			 * stream open, which can come any time after the
			 * connection was opened. Until then there is nothing
			 * to time out.
			 */
			if (!ep->handshake.started) {
				continue;
			}

			handshake_time = now - ep->handshake.start_time;

			if (handshake_time >= (int64_t)ep->handshake.timeout_ms) {
				NET_DBG("[EP:%p/%d] Handshake timeout (%" PRId64 " ms), closing",
					ep, quic_get_by_ep(ep), handshake_time);

				quic_endpoint_send_connection_close(ep,
								    QUIC_ERROR_PROTOCOL_VIOLATION,
								    "Handshake timeout");

				ep->list_ref_dropped = true;
				expired[expired_count++] = ep;
				continue;
			}

			/* An endpoint that is still handshaking has no negotiated
			 * idle timeout yet, so it would contribute nothing below
			 * and this work would stop rescheduling itself. Its own
			 * handshake timeout would then never fire and the slot
			 * would be held until reboot.
			 */
			remaining = (int64_t)ep->handshake.timeout_ms - handshake_time;
			if (shortest == 0 || shortest > remaining) {
				shortest = remaining;
			}
		}

		/* The sending and receiving threads update the idle state
		 * under its lock, so read it in one go.
		 */
		key = k_spin_lock(&ep->idle.lock);
		idle_disabled = ep->idle.idle_timeout_disabled;
		negotiated_ms = ep->idle.negotiated_timeout_ms;
		idle_start = ep->idle.last_rx_time;
		idle_timeout = quic_endpoint_idle_timeout_ms(ep);
		k_spin_unlock(&ep->idle.lock, key);

		if (idle_disabled) {
			continue; /* Idle timeout disabled for this endpoint */
		}

		if (negotiated_ms == 0 || idle_start == 0) {
			continue; /* Idle timeout not negotiated yet */
		}

		idle_time = now - idle_start;

		if (idle_time >= idle_timeout) {
			NET_INFO("[EP:%p/%d] Idle timeout (%" PRId64 " ms), closing",
				 ep, quic_get_by_ep(ep), idle_time);

			/* Per RFC 9000: No CONNECTION_CLOSE is sent for idle timeout */
			ep->list_ref_dropped = true;
			expired[expired_count++] = ep;
			continue;
		}

		/* Figure out how much time until this endpoint hits idle timeout */
		remaining = idle_timeout - idle_time;
		if (shortest > remaining || shortest == 0) {
			shortest = remaining;
		}
	}

	k_mutex_unlock(&endpoints_lock);
	k_mutex_unlock(&contexts_lock);

	/* Drop the reference held for the endpoint list. The endpoint stays
	 * on the list: the teardown of its context unlinks it, or the last
	 * unref does if it comes first.
	 */
	for (int i = 0; i < expired_count; i++) {
		quic_endpoint_unref(expired[i]);
	}

	if (shortest > 0) {
		int64_t delay_ms = MIN(shortest, QUIC_IDLE_CHECK_MAX_DELAY_MS);

		k_work_reschedule(dwork, K_MSEC(delay_ms));
	}
}

static K_WORK_DELAYABLE_DEFINE(idle_timeout_work, quic_check_idle_timeouts);

/* Start the idle timeout checker */
static void quic_start_idle_timeout_checker(void)
{
	k_work_reschedule(&idle_timeout_work, K_NO_WAIT);
}

/* The idle timeout in effect: the negotiated one, but at least three times
 * the PTO period, so that several probes can be sent and lost before the
 * connection is given up (RFC 9000 ch. 10.1). Called with ep->idle.lock
 * held.
 */
ZTESTABLE_STATIC int64_t quic_endpoint_idle_timeout_ms(const struct quic_endpoint *ep)
{
	uint64_t timeout_ms = MAX(ep->idle.negotiated_timeout_ms, ep->idle.pto_floor_ms);

	return (int64_t)MIN(timeout_ms, (uint64_t)INT64_MAX);
}

/* Store three PTO periods as the floor of the idle timeout. Called where the
 * RTT estimate is written, so that the idle timeout check does not have to
 * read the estimate, which ep->recovery.lock protects.
 */
static void quic_endpoint_update_idle_pto_floor(struct quic_endpoint *ep)
{
	uint64_t pto_floor_ms = 3U * quic_base_pto_ms(ep);
	k_spinlock_key_t key = k_spin_lock(&ep->idle.lock);

	ep->idle.pto_floor_ms = pto_floor_ms;

	k_spin_unlock(&ep->idle.lock, key);
}

static void quic_endpoint_set_idle_timeout(struct quic_endpoint *ep,
					   uint64_t timeout_ms, bool disabled)
{
	k_spinlock_key_t key = k_spin_lock(&ep->idle.lock);

	ep->idle.negotiated_timeout_ms = timeout_ms;
	ep->idle.idle_timeout_disabled = disabled;

	k_spin_unlock(&ep->idle.lock, key);
}

ZTESTABLE_STATIC void quic_endpoint_negotiate_idle_timeout(struct quic_endpoint *ep)
{
	uint64_t peer_timeout_ms = ep->peer_params.max_idle_timeout;
	uint64_t local_timeout_ms = ep->idle.local_max_idle_timeout_ms;

	if (peer_timeout_ms == 0 && local_timeout_ms == 0) {
		/* Both side disabled idle timeout */
		quic_endpoint_set_idle_timeout(ep, 0, true);
		NET_INFO("Idle timeout disabled for endpoint");
		return;
	}

	/* RFC 9000 ch. 10.1: the minimum of the two values, or the sole
	 * advertised value if only one endpoint advertises a non-zero value.
	 * A value of 0 means no timeout, so it takes part as the largest.
	 */
	if (peer_timeout_ms == 0) {
		peer_timeout_ms = UINT64_MAX;
	}

	if (local_timeout_ms == 0) {
		local_timeout_ms = UINT64_MAX;
	}

	quic_endpoint_set_idle_timeout(ep, MIN(peer_timeout_ms, local_timeout_ms), false);

	NET_DBG("[EP:%p/%d] Negotiated idle timeout: %" PRIu64 " ms",
		ep, quic_get_by_ep(ep), ep->idle.negotiated_timeout_ms);

	/* The checker sleeps until the next timeout it knows of is due, and
	 * this one can be due earlier. Run it now so that it takes this
	 * timeout into account.
	 */
	quic_start_idle_timeout_checker();
}

/**
 * Convert encryption level to packet number space index (0, 1, or 2)
 */
static inline int level_to_pn_space(enum quic_secret_level level)
{
	switch (level) {
	case QUIC_SECRET_LEVEL_INITIAL:
		return 0;
	case QUIC_SECRET_LEVEL_HANDSHAKE:
		return 1;
	case QUIC_SECRET_LEVEL_EARLY:
	case QUIC_SECRET_LEVEL_APPLICATION:
	default:
		return 2;
	}
}

/* RFC 9002 Section 6.4: discard all in-flight packet state for a PN space.
 * Must be called when Initial or Handshake keys are dropped.
 */
static void quic_reset_pto_timer_locked(struct quic_endpoint *ep);

ZTESTABLE_STATIC void quic_recovery_begin_shutdown(struct quic_endpoint *ep)
{
	struct k_work_sync sync;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	ep->recovery.closing = true;
	k_mutex_unlock(&ep->recovery.lock);

	(void)k_work_cancel_delayable_sync(&ep->recovery.pto_work, &sync);
}

static void quic_recovery_release_work_handler(struct k_work *work)
{
	struct quic_endpoint *ep = CONTAINER_OF(work, struct quic_endpoint,
						recovery.release_work);

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	ep->recovery.release_pending = false;
	k_mutex_unlock(&ep->recovery.lock);

	quic_endpoint_unref(ep);
}

static void quic_recovery_schedule_release(struct quic_endpoint *ep)
{
	bool submit = false;
	int ret;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	if (!ep->recovery.release_pending) {
		ep->recovery.release_pending = true;
		submit = true;
	}
	k_mutex_unlock(&ep->recovery.lock);

	if (!submit) {
		return;
	}

	quic_endpoint_ref(ep);

	ret = k_work_submit(&ep->recovery.release_work);
	if (ret < 0) {
		k_mutex_lock(&ep->recovery.lock, K_FOREVER);
		ep->recovery.release_pending = false;
		k_mutex_unlock(&ep->recovery.lock);
		quic_endpoint_unref(ep);
	}
}

static void quic_recovery_discard_pn_space(struct quic_endpoint *ep, int pn_space)
{
	uint64_t discarded = 0;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info;

		info = &ep->recovery.sent_pkts[pn_space][i];
		if (info->in_flight) {
			discarded += info->sent_bytes;
			ep->recovery.bytes_in_flight -= info->sent_bytes;
			info->in_flight = false;
		}

		/* Clear the slot entirely so the ring buffer is clean for any reuse */
		info->retransmit_pending = false;
		info->has_stream_frame = false;
		info->has_reset_stream = false;
		info->has_stop_sending = false;
	}

	ep->recovery.sent_pkts_idx[pn_space] = 0;
	ep->recovery.largest_acked[pn_space] = 0;

	NET_DBG("[EP:%p/%d] Discarded pn_space %d, cleared %" PRIu64
		" bytes, bytes_in_flight=%" PRIu64,
		ep, quic_get_by_ep(ep), pn_space, discarded,
		ep->recovery.bytes_in_flight);

	/* Immediately cancel or reschedule the PTO timer to reflect the
	 * updated bytes_in_flight, the timer was armed before the discard
	 * and would otherwise fire based on stale state.
	 */
	quic_reset_pto_timer_locked(ep);
	k_mutex_unlock(&ep->recovery.lock);
}

/*
 * Discard the keys of the Initial or the Handshake level for the rest of
 * the connection (RFC 9001 ch. 4.9), together with the loss recovery state
 * of the packets sent with them. Those packets can no longer be
 * acknowledged, so they must not stay counted as in flight or keep the probe
 * timer armed (RFC 9002 ch. 6.4).
 */
ZTESTABLE_STATIC void quic_endpoint_discard_keys(struct quic_endpoint *ep,
						 enum quic_secret_level level)
{
	__ASSERT_NO_MSG(level == QUIC_SECRET_LEVEL_INITIAL ||
			level == QUIC_SECRET_LEVEL_HANDSHAKE);

	/* The send path checks that the keys of a level are still there and
	 * then encrypts with them, both under send_lock. A CONNECTION_CLOSE
	 * can be sent at the Initial and Handshake levels from the
	 * application thread while the RX thread discards those keys, so
	 * serialize the discard with sends; otherwise a send can use a key
	 * after it was destroyed. A client's send path discards its Initial
	 * keys while it holds the lock, which the recursive mutex allows.
	 */
	k_mutex_lock(&ep->send_lock, K_FOREVER);
	quic_crypto_context_discard(level == QUIC_SECRET_LEVEL_INITIAL ?
				    &ep->crypto.initial : &ep->crypto.handshake);
	k_mutex_unlock(&ep->send_lock);

	quic_recovery_discard_pn_space(ep, level_to_pn_space(level));
}

ZTESTABLE_STATIC void quic_recovery_init(struct quic_endpoint *ep)
{
	k_mutex_init(&ep->recovery.lock);
	k_work_init(&ep->recovery.release_work, quic_recovery_release_work_handler);

	/* RFC 9002 Section 6.2.2: Initialize RTT with initial estimate */
	ep->recovery.smoothed_rtt = QUIC_INITIAL_RTT_US;
	ep->recovery.rtt_var = QUIC_INITIAL_RTT_US / 2;
	quic_endpoint_update_idle_pto_floor(ep);
	ep->recovery.min_rtt = UINT64_MAX;
	ep->recovery.latest_rtt = 0;
	ep->recovery.rtt_initialized = false;
	ep->recovery.bytes_in_flight = 0;
	ep->recovery.pto_count = 0;
	ep->recovery.closing = false;
	ep->recovery.release_pending = false;

	/* Clear sent packet history */
	for (int pn_space = 0; pn_space < 3; pn_space++) {
		ep->recovery.sent_pkts_idx[pn_space] = 0;
		ep->recovery.largest_acked[pn_space] = 0;

		for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
			ep->recovery.sent_pkts[pn_space][i].in_flight = false;
			ep->recovery.sent_pkts[pn_space][i].retransmit_pending = false;
			ep->recovery.sent_pkts[pn_space][i].dplpmtud_probe = false;
			ep->recovery.sent_pkts[pn_space][i].dplpmtud_probe_size = 0U;
			ep->recovery.sent_pkts[pn_space][i].has_stream_frame = false;
			ep->recovery.sent_pkts[pn_space][i].has_reset_stream = false;
			ep->recovery.sent_pkts[pn_space][i].has_stop_sending = false;
			ep->recovery.sent_pkts[pn_space][i].level = QUIC_SECRET_LEVEL_INITIAL;
		}
	}

	k_work_init_delayable(&ep->recovery.pto_work, quic_pto_work_handler);

	NET_DBG("[EP:%p/%d] Recovery state initialized, initial SRTT=%" PRIu64 " us",
		ep, quic_get_by_ep(ep), ep->recovery.smoothed_rtt);
}

/*
 * Whether the sent-packet history can track one more in-flight stream data
 * packet at this level. The stream data send paths back off with -EAGAIN
 * when it cannot: an untracked packet could never be declared lost, and its
 * stream data would never be released from the TX buffer once acknowledged.
 *
 * QUIC_SENT_PKT_HISTORY_RESERVE slots are kept free of stream data so that
 * ack-eliciting control packets (window updates and the like), which are
 * sent from paths that cannot back off, do not have to evict an in-flight
 * stream entry either.
 */
bool quic_recovery_tx_slot_available(struct quic_endpoint *ep,
				     enum quic_secret_level level)
{
	int pn_space = level_to_pn_space(level);
	int free_slots = 0;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[pn_space][i];

		/* A lost stream entry still awaiting retransmit is not in flight
		 * but is not free either: it holds the only record of what must be
		 * re-sent until the retransmit queue drains it. Recording over it
		 * would drop that retransmission, so treat it as occupied.
		 */
		if (!info->in_flight && !info->retransmit_pending) {
			free_slots++;
			if (free_slots > QUIC_SENT_PKT_HISTORY_RESERVE) {
				break;
			}
		}
	}

	k_mutex_unlock(&ep->recovery.lock);

	return free_slots > QUIC_SENT_PKT_HISTORY_RESERVE;
}

/*
 * The idle timer also restarts when an ack-eliciting packet is sent, but
 * only for the first such packet after one was received from the peer
 * (RFC 9000 ch. 10.1). A connection is then not closed right after new
 * activity was started on it, and an endpoint that keeps sending into the
 * void still times out.
 */
static void quic_endpoint_note_ack_eliciting_tx(struct quic_endpoint *ep)
{
	int64_t now = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&ep->idle.lock);

	if (!ep->idle.ack_eliciting_sent) {
		ep->idle.ack_eliciting_sent = true;
		ep->idle.last_rx_time = now;
	}

	k_spin_unlock(&ep->idle.lock, key);
}

/* The packet carries a frame that loss recovery sends again */
static bool quic_sent_pkt_has_frame_to_resend(const struct quic_sent_pkt_info *info)
{
	return info->has_stream_frame || info->has_reset_stream || info->has_stop_sending;
}

ZTESTABLE_STATIC void quic_recovery_on_packet_sent(struct quic_endpoint *ep,
						   enum quic_secret_level level,
						   uint64_t pkt_num,
						   size_t sent_bytes,
						   bool ack_eliciting,
						   bool dplpmtud_probe,
						   uint16_t dplpmtud_probe_size)
{
	int pn_space = level_to_pn_space(level);
	uint16_t idx;
	struct quic_sent_pkt_info *info;

	if (ack_eliciting) {
		quic_endpoint_note_ack_eliciting_tx(ep);
	}

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	if (ep->recovery.closing) {
		k_mutex_unlock(&ep->recovery.lock);
		return;
	}

	idx = ep->recovery.sent_pkts_idx[pn_space];
	info = &ep->recovery.sent_pkts[pn_space][idx];

	/* Never overwrite an in-flight entry while a free slot exists.
	 * Losing an in-flight entry forgets its loss-recovery state, and for
	 * a packet carrying stream data it also drops the annotation that
	 * releases the stream TX buffer when the packet is acknowledged; the
	 * buffer then stays occupied forever and the stream wedges. The data
	 * send paths refuse to send without free slots to spare, so a full
	 * history only happens for control packets sent from paths that
	 * cannot back off; those overwrites prefer a victim without a frame
	 * that is sent again, whose loss is recoverable.
	 *
	 * A slot marked retransmit_pending is an annotated entry that loss
	 * detection has taken out of flight but whose data has not yet been
	 * copied to the retransmit queue. It is the only remaining record of
	 * that pending retransmission, so it must be preserved exactly like an
	 * in-flight entry until the queue drains it.
	 */
	if (info->in_flight || info->retransmit_pending) {
		struct quic_sent_pkt_info *victim = NULL;

		for (int i = 1; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
			uint16_t probe = (idx + i) % CONFIG_QUIC_SENT_PKT_HISTORY_SIZE;
			struct quic_sent_pkt_info *entry =
				&ep->recovery.sent_pkts[pn_space][probe];

			if (!entry->in_flight && !entry->retransmit_pending) {
				idx = probe;
				info = entry;
				break;
			}

			if (victim == NULL && !quic_sent_pkt_has_frame_to_resend(entry)) {
				victim = entry;
			}
		}

		if ((info->in_flight || info->retransmit_pending) && victim != NULL &&
		    quic_sent_pkt_has_frame_to_resend(info)) {
			info = victim;
		}
	}

	/* If we're overwriting a packet still in flight, decrement bytes_in_flight */
	if (info->in_flight) {
		NET_WARN("[EP:%p/%d] Sent packet history full, dropping state of pn=%" PRIu64
			 " (stream frame: %d)",
			 ep, quic_get_by_ep(ep), info->pkt_num, (int)info->has_stream_frame);
		ep->recovery.bytes_in_flight -= info->sent_bytes;
	}

	/* Record this packet */
	info->pkt_num = pkt_num;
	info->sent_time = k_uptime_get();
	info->level = level;
	info->sent_bytes = (uint16_t)MIN(sent_bytes, UINT16_MAX);
	info->ack_eliciting = ack_eliciting;
	info->in_flight = ack_eliciting; /* Only ack-eliciting packets count */
	info->retransmit_pending = false;
	info->dplpmtud_probe = dplpmtud_probe;
	info->dplpmtud_probe_size = dplpmtud_probe_size;
	info->has_stream_frame  = false;
	info->has_reset_stream = false;
	info->has_stop_sending = false;

	/* Update bytes in flight */
	if (ack_eliciting) {
		ep->recovery.bytes_in_flight += info->sent_bytes;
		quic_reset_pto_timer_locked(ep);
	}

	/* Advance ring buffer index */
	ep->recovery.sent_pkts_idx[pn_space] =
		(idx + 1) % CONFIG_QUIC_SENT_PKT_HISTORY_SIZE;

	NET_DBG("[EP:%p/%d] Sent pkt pn=%" PRIu64 ", %zu bytes, ack_eliciting=%d, "
		"bytes_in_flight=%" PRIu64,
		ep, quic_get_by_ep(ep), pkt_num, sent_bytes, ack_eliciting,
		ep->recovery.bytes_in_flight);

	k_mutex_unlock(&ep->recovery.lock);
}

static uint64_t quic_stream_tx_ack_seg_end(const struct quic_stream_tx_ack_segment *seg)
{
	return seg->offset + seg->len;
}

static bool quic_stream_tx_ack_mergeable(uint64_t start_a, uint64_t end_a,
					 uint64_t start_b, uint64_t end_b)
{
	return start_a <= end_b && start_b <= end_a;
}

static void quic_stream_tx_ack_merge_into(struct quic_stream_tx_ack_segment *seg,
					  uint64_t start, uint64_t end)
{
	uint64_t merged_start = MIN(seg->offset, start);
	uint64_t merged_end = MAX(quic_stream_tx_ack_seg_end(seg), end);

	seg->offset = merged_start;
	seg->len = (uint32_t)(merged_end - merged_start);
}

static void quic_stream_tx_ack_remove(struct quic_stream *stream, int index)
{
	stream->acked_ooo[index] = stream->acked_ooo[stream->acked_ooo_count - 1];
	stream->acked_ooo_count--;
}

static void quic_stream_tx_ack_compact(struct quic_stream *stream)
{
	bool progress = true;

	while (progress) {
		progress = false;

		for (int i = 0; i < stream->acked_ooo_count; i++) {
			uint64_t i_end = quic_stream_tx_ack_seg_end(&stream->acked_ooo[i]);

			for (int j = i + 1; j < stream->acked_ooo_count; j++) {
				struct quic_stream_tx_ack_segment *other =
					&stream->acked_ooo[j];
				uint64_t j_end = quic_stream_tx_ack_seg_end(other);

				if (!quic_stream_tx_ack_mergeable(stream->acked_ooo[i].offset,
								  i_end, other->offset, j_end)) {
					continue;
				}

				quic_stream_tx_ack_merge_into(&stream->acked_ooo[i],
							      other->offset, j_end);
				quic_stream_tx_ack_remove(stream, j);
				progress = true;
				break;
			}

			if (progress) {
				break;
			}
		}
	}
}

static bool quic_stream_tx_ack_try_merge(struct quic_stream *stream,
					 uint64_t start, uint64_t end)
{
	for (int i = 0; i < stream->acked_ooo_count; i++) {
		struct quic_stream_tx_ack_segment *seg = &stream->acked_ooo[i];
		uint64_t seg_end = quic_stream_tx_ack_seg_end(seg);

		if (start >= seg->offset && end <= seg_end) {
			return true;
		}

		if (quic_stream_tx_ack_mergeable(seg->offset, seg_end, start, end)) {
			quic_stream_tx_ack_merge_into(seg, start, end);
			quic_stream_tx_ack_compact(stream);
			return true;
		}
	}

	return false;
}

static bool quic_stream_tx_ack_store(struct quic_stream *stream,
				     uint64_t start, uint64_t end)
{
	if (quic_stream_tx_ack_try_merge(stream, start, end)) {
		return true;
	}

	quic_stream_tx_ack_compact(stream);

	if (quic_stream_tx_ack_try_merge(stream, start, end)) {
		return true;
	}

	if (stream->acked_ooo_count >= ARRAY_SIZE(stream->acked_ooo)) {
		return false;
	}

	stream->acked_ooo[stream->acked_ooo_count].offset = start;
	stream->acked_ooo[stream->acked_ooo_count].len = (uint32_t)(end - start);
	stream->acked_ooo_count++;

	quic_stream_tx_ack_compact(stream);

	return true;
}

ZTESTABLE_STATIC void quic_stream_advance_tx_acked_for_stream(struct quic_stream *stream,
							      uint64_t acked_start,
							      uint64_t acked_end)
{
	struct quic_stream_tx_buffer *tx;
	bool progress = true;
	size_t advance = 0U;

	if (stream == NULL) {
		return;
	}

	k_mutex_lock(&stream->tx_lock, K_FOREVER);

	if (acked_end <= acked_start) {
		goto unlock;
	}

	if (acked_end <= stream->bytes_acked) {
		goto unlock;
	}

	if (acked_start > stream->bytes_acked) {
		if (!quic_stream_tx_ack_store(stream, acked_start, acked_end)) {
			NET_WARN("[ST:%p/%d] TX ACK OOO queue full for stream %" PRIu64
				 " (offset=%" PRIu64 ", len=%" PRIu64 ")",
				 stream, quic_get_by_stream(stream), stream->id,
				 acked_start, acked_end - acked_start);
		}
	} else {
		stream->bytes_acked = MAX(stream->bytes_acked, acked_end);
	}

	while (progress && stream->acked_ooo_count > 0U) {
		progress = false;

		for (int i = 0; i < stream->acked_ooo_count; i++) {
			struct quic_stream_tx_ack_segment *seg = &stream->acked_ooo[i];
			uint64_t seg_end = quic_stream_tx_ack_seg_end(seg);

			if (seg_end <= stream->bytes_acked) {
				quic_stream_tx_ack_remove(stream, i);
				progress = true;
				break;
			}

			if (seg->offset > stream->bytes_acked) {
				continue;
			}

			stream->bytes_acked = seg_end;
			quic_stream_tx_ack_remove(stream, i);
			progress = true;
			break;
		}
	}

	tx = &stream->tx_buf;

	if (stream->bytes_acked <= tx->base_offset) {
		goto unlock;
	}

	advance = (size_t)(stream->bytes_acked - tx->base_offset);
	if (advance > tx->len) {
		advance = tx->len; /* clamp, shouldn't happen */
	}

	memmove(tx->data, tx->data + advance, tx->len - advance);
	tx->len -= advance;
	tx->base_offset += advance;

unlock:
	k_mutex_unlock(&stream->tx_lock);

	/* Signal that the stream may be writable again. Even when no buffer
	 * bytes were released (advance == 0), the acknowledged packet freed a
	 * sent-packet history slot, and a sender gated on the full history
	 * must be woken up to retry.
	 */
	k_poll_signal_raise(&stream->send.signal, 0);
}

static void quic_stream_advance_tx_acked(struct quic_endpoint *ep,
					 uint64_t stream_id,
					 uint64_t acked_start,
					 uint64_t acked_end,
					 bool fin)
{
	struct quic_stream *stream = quic_find_stream_by_id(ep, stream_id);
	bool done;

	if (stream == NULL) {
		return;
	}

	quic_stream_advance_tx_acked_for_stream(stream, acked_start, acked_end);

	k_mutex_lock(&stream->tx_lock, K_FOREVER);

	if (fin) {
		stream->tx_fin_acked = true;
	}

	done = quic_stream_tx_done(stream);

	k_mutex_unlock(&stream->tx_lock);

	/* Called under ep->recovery.lock. A closed stream that waited for
	 * this ACK is released, see quic_stream_keep_until_acked().
	 */
	if (done && quic_stream_kept_end(stream)) {
		quic_stream_unref_deferred(stream);
	}

	quic_stream_unref_deferred(stream);
}

/*
 * Scatter-gather variant of quic_send_packet().
 * Accepts a small frame header and a separate data buffer,
 * assembling them into ep->crypto.tx_buffer under ep->send_lock.
 * Avoids requiring a large frame[] on the caller's stack.
 */
static int quic_send_packet_sg(struct quic_endpoint *ep,
			       enum quic_secret_level level,
			       const uint8_t *hdr, size_t hdr_len,
			       const uint8_t *data, size_t data_len,
			       uint64_t *sent_pn_out)
{
	size_t plaintext_len = hdr_len + data_len;
	int ret;

	if (plaintext_len > sizeof(ep->crypto.tx_buffer)) {
		return -ENOBUFS;
	}

	k_mutex_lock(&ep->send_lock, K_FOREVER);

	memcpy(ep->crypto.tx_buffer, hdr, hdr_len);
	if (data_len > 0) {
		memcpy(ep->crypto.tx_buffer + hdr_len, data, data_len);
	}

	ret = quic_send_packet_from_txbuf_ex(ep, level, plaintext_len, 0U, false, false,
					     sent_pn_out);

	k_mutex_unlock(&ep->send_lock);

	return ret;
}

static int quic_send_dplpmtud_probe(struct quic_endpoint *ep, uint16_t probe_size)
{
	int ret;

	k_mutex_lock(&ep->send_lock, K_FOREVER);
	ep->crypto.tx_buffer[0] = QUIC_FRAME_TYPE_PING;
	ret = quic_send_packet_from_txbuf(ep, QUIC_SECRET_LEVEL_APPLICATION, 1,
					  probe_size, true, true);
	k_mutex_unlock(&ep->send_lock);

	return ret;
}

static int quic_dplpmtud_maybe_probe(struct quic_endpoint *ep)
{
	uint16_t probe_size;
	bool retry_immediately;
	int ret;

	for (;;) {
		retry_immediately = false;

		k_mutex_lock(&ep->recovery.lock, K_FOREVER);

		if (ep->recovery.closing || !ep->handshake.completed) {
			k_mutex_unlock(&ep->recovery.lock);
			return 0;
		}

		quic_dplpmtud_update_limit_locked(ep);

		if (net_dplpmtud_path_probe_in_flight(&ep->dplpmtud.path)) {
			k_mutex_unlock(&ep->recovery.lock);
			return 0;
		}

		ret = net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path);
		if (ret <= 0) {
			/* 0 means no probe needed; a negative value is an error. */
			k_mutex_unlock(&ep->recovery.lock);
			return 0;
		}
		probe_size = (uint16_t)ret;

		ret = net_dplpmtud_on_path_probe_sent(&ep->dplpmtud.path, probe_size);
		if (ret < 0) {
			k_mutex_unlock(&ep->recovery.lock);
			return ret;
		}

		k_mutex_unlock(&ep->recovery.lock);

		ret = quic_send_dplpmtud_probe(ep, probe_size);
		k_mutex_lock(&ep->recovery.lock, K_FOREVER);

		if (ret == 0) {
			k_mutex_unlock(&ep->recovery.lock);
			return 0;
		}

		quic_dplpmtud_on_probe_lost_locked(ep, probe_size);

		if (ret == -EMSGSIZE) {
			if (probe_size > QUIC_DPLPMTUD_BASE_PLPMTU) {
				net_dplpmtud_set_path_max_plpmtu(&ep->dplpmtud.path,
								 probe_size - 1U);
			}

			quic_dplpmtud_update_limit_locked(ep);
			retry_immediately =
				net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path) > 0;
		}

		k_mutex_unlock(&ep->recovery.lock);

		if (!retry_immediately) {
			NET_DBG("[EP:%p/%d] DPLPMTUD probe %u could not be sent (%d)",
				ep, quic_get_by_ep(ep), probe_size, ret);
			return 0;
		}
	}
}

static void quic_annotate_sent_stream(struct quic_endpoint *ep,
				      enum quic_secret_level level,
				      uint64_t pkt_num,
				      uint64_t stream_id,
				      uint64_t stream_offset,
				      uint16_t stream_data_len,
				      bool stream_fin)
{
	int pn_space = level_to_pn_space(level);
	bool found = false;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	if (ep->recovery.closing) {
		k_mutex_unlock(&ep->recovery.lock);
		return;
	}

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[pn_space][i];

		if (info->pkt_num != pkt_num) {
			continue;
		}

		info->has_stream_frame = true;
		info->stream_id = stream_id;
		info->stream_offset = stream_offset;
		info->stream_data_len = stream_data_len;
		info->stream_fin = stream_fin;
		found = true;
		break;
	}

	k_mutex_unlock(&ep->recovery.lock);

	if (!found) {
		NET_DBG("[EP:%p/%d] Cannot annotate stream frame for pn=%" PRIu64,
			ep, quic_get_by_ep(ep), pkt_num);
	}
}

/* Record the RESET_STREAM a packet carries, so that loss recovery can send it
 * again without the stream, which the application can close in the meantime.
 */
static void quic_annotate_sent_reset_stream(struct quic_endpoint *ep,
					    enum quic_secret_level level,
					    uint64_t pkt_num,
					    uint64_t stream_id,
					    uint64_t error_code,
					    uint64_t final_size)
{
	int pn_space = level_to_pn_space(level);
	bool found = false;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	if (ep->recovery.closing) {
		k_mutex_unlock(&ep->recovery.lock);
		return;
	}

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[pn_space][i];

		if (info->pkt_num != pkt_num) {
			continue;
		}

		info->has_reset_stream = true;
		info->stream_id = stream_id;
		info->reset_error_code = error_code;
		info->reset_final_size = final_size;
		found = true;
		break;
	}

	k_mutex_unlock(&ep->recovery.lock);

	if (!found) {
		NET_DBG("[EP:%p/%d] Cannot annotate RESET_STREAM for pn=%" PRIu64,
			ep, quic_get_by_ep(ep), pkt_num);
	}
}

/* A RESET_STREAM for the stream was acknowledged, which ends its sending part
 * (Reset Recvd, RFC 9000 ch. 3.1). The other packets that carry one need not
 * be sent again. Called under ep->recovery.lock.
 */
static void quic_recovery_reset_stream_acked_locked(struct quic_endpoint *ep, int pn_space,
						    uint64_t stream_id)
{
	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[pn_space][i];

		if (!info->has_reset_stream || info->stream_id != stream_id) {
			continue;
		}

		info->has_reset_stream = false;
		info->retransmit_pending = false;
	}
}

/* Record the STOP_SENDING a packet carries, so that loss recovery can send it
 * again without the stream, which the application can close in the meantime.
 */
static void quic_annotate_sent_stop_sending(struct quic_endpoint *ep,
					    enum quic_secret_level level,
					    uint64_t pkt_num,
					    uint64_t stream_id,
					    uint64_t error_code)
{
	int pn_space = level_to_pn_space(level);
	bool found = false;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	if (ep->recovery.closing) {
		k_mutex_unlock(&ep->recovery.lock);
		return;
	}

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[pn_space][i];

		if (info->pkt_num != pkt_num) {
			continue;
		}

		info->has_stop_sending = true;
		info->stream_id = stream_id;
		info->stop_sending_error_code = error_code;
		found = true;
		break;
	}

	k_mutex_unlock(&ep->recovery.lock);

	if (!found) {
		NET_DBG("[EP:%p/%d] Cannot annotate STOP_SENDING for pn=%" PRIu64,
			ep, quic_get_by_ep(ep), pkt_num);
	}
}

/* The packets that carry a STOP_SENDING for the stream need not be sent
 * again. Called under ep->recovery.lock.
 */
static void quic_recovery_stop_sending_done_locked(struct quic_endpoint *ep, int pn_space,
						   uint64_t stream_id)
{
	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[pn_space][i];

		if (!info->has_stop_sending || info->stream_id != stream_id) {
			continue;
		}

		info->has_stop_sending = false;
		info->retransmit_pending = false;
	}
}

/* The peer reset the stream, and a STOP_SENDING for it is not sent again. A
 * FIN does not end it: data of the stream can still be missing then (Size
 * Known, RFC 9000 ch. 3.2), which the peer would send again.
 */
static void quic_recovery_stop_sending_done(struct quic_endpoint *ep, uint64_t stream_id)
{
	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	quic_recovery_stop_sending_done_locked(
		ep, level_to_pn_space(QUIC_SECRET_LEVEL_APPLICATION), stream_id);
	k_mutex_unlock(&ep->recovery.lock);
}

/* Scratch buffer for stream-frame retransmission. The lost payload is copied
 * out of the stream TX buffer under tx_lock, then sent from here. It is kept in
 * .bss (not on the stack) because it is up to CONFIG_QUIC_TX_BUFFER_SIZE bytes;
 * quic_retransmit_lock serializes the two threads that can retransmit (the
 * socket-service thread on ACK-driven loss and the recovery work queue on PTO).
 * The payload must be copied and tx_lock released before sending: the send
 * records the packet under recovery.lock, while the ACK path takes recovery.lock
 * then tx_lock, so holding tx_lock across the send would invert that order.
 */
static uint8_t quic_retransmit_payload[CONFIG_QUIC_TX_BUFFER_SIZE];
static K_MUTEX_DEFINE(quic_retransmit_lock);

/* Send a lost STREAM frame again. Returns false if it needs no resending. */
static bool quic_retransmit_stream_frame(struct quic_endpoint *ep,
					 const struct quic_sent_pkt_info *lost)
{
	/* Small fixed header, 1 + 8 + 8 + 8 bytes max */
	uint8_t hdr[32];
	enum quic_secret_level level;
	size_t hdr_len = 0;
	struct quic_stream_tx_buffer *tx;
	struct quic_stream *stream;
	uint8_t frame_type;
	size_t buf_off;
	uint16_t payload_len;
	uint64_t sent_pn;
	bool resend = false;
	int ret;

	stream = quic_find_stream_by_id(ep, lost->stream_id);
	if (stream == NULL) {
		return false;
	}

	if (lost->stream_data_len > sizeof(quic_retransmit_payload)) {
		NET_WARN("[EP:%p/%d] Lost frame too large to retransmit (%u)",
			 ep, quic_get_by_ep(ep), lost->stream_data_len);
		quic_stream_unref(stream);
		return false;
	}

	level = quic_stream_send_level(ep);
	tx = &stream->tx_buf;

	k_mutex_lock(&quic_retransmit_lock, K_FOREVER);
	k_mutex_lock(&stream->tx_lock, K_FOREVER);

	/* "After sending a RESET_STREAM, an endpoint ceases transmission and
	 * retransmission of STREAM frames on the identified stream"
	 * (RFC 9000 ch. 19.4).
	 */
	if (stream->tx_reset) {
		k_mutex_unlock(&stream->tx_lock);
		k_mutex_unlock(&quic_retransmit_lock);
		quic_stream_unref(stream);
		return false;
	}

	if (lost->stream_offset < tx->base_offset) {
		k_mutex_unlock(&stream->tx_lock);
		k_mutex_unlock(&quic_retransmit_lock);
		quic_stream_unref(stream);
		return false; /* already ACKed */
	}

	buf_off = (size_t)(lost->stream_offset - tx->base_offset);
	if (buf_off + lost->stream_data_len > tx->len) {
		k_mutex_unlock(&stream->tx_lock);
		k_mutex_unlock(&quic_retransmit_lock);
		quic_stream_unref(stream);
		NET_WARN("[EP:%p/%d] Lost frame not in TX buffer",
			 ep, quic_get_by_ep(ep));
		return false;
	}

	payload_len = lost->stream_data_len;
	memcpy(quic_retransmit_payload, &tx->data[buf_off], payload_len);

	k_mutex_unlock(&stream->tx_lock);

	/* The rest only needs the copy of the payload */
	quic_stream_unref(stream);

	/* Build STREAM frame header into the small stack buffer */
	frame_type = QUIC_FRAME_TYPE_STREAM_BASE | 0x04 | 0x02;
	if (lost->stream_fin) {
		frame_type |= 0x01;
	}
	hdr[hdr_len++] = frame_type;

	ret = quic_put_len(&hdr[hdr_len], sizeof(hdr) - hdr_len, lost->stream_id);
	if (ret != 0) {
		goto unlock;
	}
	hdr_len += quic_get_varint_size(lost->stream_id);

	ret = quic_put_len(&hdr[hdr_len], sizeof(hdr) - hdr_len, lost->stream_offset);
	if (ret != 0) {
		goto unlock;
	}
	hdr_len += quic_get_varint_size(lost->stream_offset);

	ret = quic_put_len(&hdr[hdr_len], sizeof(hdr) - hdr_len, lost->stream_data_len);
	if (ret != 0) {
		goto unlock;
	}
	hdr_len += quic_get_varint_size(lost->stream_data_len);

	/* Send: header from stack, payload from the scratch buffer copied under
	 * tx_lock above.
	 */
	resend = true;
	ret = quic_send_packet_sg(ep, level, hdr, hdr_len,
				  quic_retransmit_payload, payload_len,
				  &sent_pn);
	if (ret == 0) {
		quic_annotate_sent_stream(ep, level, sent_pn,
					  lost->stream_id,
					  lost->stream_offset,
					  lost->stream_data_len,
					  lost->stream_fin);
	}

unlock:
	k_mutex_unlock(&quic_retransmit_lock);

	return resend;
}

/* Send the frame of a lost packet again. Returns false if it needs no
 * resending.
 */
static bool quic_retransmit_lost_frame(struct quic_endpoint *ep,
				       const struct quic_sent_pkt_info *lost)
{
	if (lost->has_reset_stream) {
		/* "Cancellation of stream transmission, as carried in a
		 * RESET_STREAM frame, is sent until acknowledged" (RFC 9000
		 * ch. 13.3). It is rebuilt from the values it was sent with,
		 * as its content must not change.
		 */
		(void)quic_send_reset_stream(ep, lost->stream_id, lost->reset_error_code,
					     lost->reset_final_size);
		return true;
	}

	if (lost->has_stop_sending) {
		/* "a request to cancel stream transmission, as encoded in a
		 * STOP_SENDING frame, is sent until the receiving part of the
		 * stream enters either a "Data Recvd" or "Reset Recvd" state"
		 * (RFC 9000 ch. 13.3).
		 */
		(void)quic_send_stop_sending(ep, lost->stream_id, lost->stop_sending_error_code);
		return true;
	}

	return quic_retransmit_stream_frame(ep, lost);
}

/* Maximum number of ACK ranges we track from a single ACK frame.
 * The first range is always present; additional ranges come from
 * gap+range pairs in the ACK frame (RFC 9000 Section 19.3).
 */
#define QUIC_MAX_ACK_RANGES 8

static bool pkt_num_in_ack_ranges(uint64_t pkt_num,
				  const struct quic_ack_range *ranges,
				  int count)
{
	for (int i = 0; i < count; i++) {
		if (pkt_num >= ranges[i].start && pkt_num <= ranges[i].end) {
			return true;
		}
	}

	return false;
}

static bool quic_detect_lost_packets_locked(struct quic_endpoint *ep,
					    int pn_space,
					    uint64_t largest_ack)
{
	int64_t  now_ms = k_uptime_get();
	bool lost_any = false;

	/* RFC 9002 Section 6.1.2: time threshold in milliseconds.
	 * loss_delay = max(K_TIME_THRESHOLD * SRTT, GRANULARITY)
	 * QUIC_TIME_THRESHOLD = 1125 (represents 9/8 scaled by 1000)
	 */
	uint64_t srtt_ms    = ep->recovery.smoothed_rtt / 1000U;
	uint64_t loss_delay = (srtt_ms * QUIC_TIME_THRESHOLD) / 1000U;
	bool pkt_threshold;
	bool time_threshold;

	if (loss_delay < (QUIC_GRANULARITY_US / 1000U)) {
		loss_delay = QUIC_GRANULARITY_US / 1000U;
	}

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info =
			&ep->recovery.sent_pkts[pn_space][i];

		if (!info->in_flight) {
			continue;
		}

		/* Only consider packets older than largest_ack */
		if (info->pkt_num >= largest_ack) {
			continue;
		}

		pkt_threshold  = (largest_ack >= info->pkt_num + QUIC_PACKET_THRESHOLD);
		time_threshold = ((now_ms - info->sent_time) >= (int64_t)loss_delay);

		if (!pkt_threshold && !time_threshold) {
			continue;
		}

		NET_DBG("[EP:%p/%d] Packet %" PRIu64 " declared lost "
			"(pkt_threshold=%d time_threshold=%d age=%" PRId64
			"ms delay=%" PRIu64 "ms)",
			ep, quic_get_by_ep(ep), info->pkt_num, pkt_threshold,
			time_threshold,
			(long long)(now_ms - info->sent_time),
			(unsigned long long)loss_delay);

		ep->recovery.bytes_in_flight -= info->sent_bytes;
		info->in_flight = false;
		lost_any = true;

		if (info->dplpmtud_probe) {
			quic_dplpmtud_on_probe_lost_locked(ep, info->dplpmtud_probe_size);
		}

		if (quic_sent_pkt_has_frame_to_resend(info)) {
			info->retransmit_pending = true;
		}
	}

	return lost_any;
}

static bool quic_recovery_take_pending_retransmit(struct quic_endpoint *ep,
						  struct quic_sent_pkt_info *lost)
{
	bool found = false;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	if (ep->recovery.closing) {
		k_mutex_unlock(&ep->recovery.lock);
		return false;
	}

	for (int pn_space = 0; pn_space < 3 && !found; pn_space++) {
		for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
			struct quic_sent_pkt_info *info =
				&ep->recovery.sent_pkts[pn_space][i];

			if (!info->retransmit_pending) {
				continue;
			}

			*lost = *info;
			info->retransmit_pending = false;
			found = true;
			break;
		}
	}

	k_mutex_unlock(&ep->recovery.lock);

	return found;
}

/* Re-advertise the current connection- and stream-level flow-control limits.
 *
 * RFC 9000 Section 13.3: MAX_DATA / MAX_STREAM_DATA carry the most recent limit,
 * so when a packet that may have carried one is lost the current value must be
 * re-sent. Unlike STREAM frames these control frames are not tracked for
 * retransmission, so without this a single lost limit update can permanently
 * stall a flow-control-blocked peer (it has already sent STREAM_DATA_BLOCKED for
 * the stale limit and will not repeat it).
 *
 * Streams are snapshotted under contexts_lock and the updates are sent with the
 * lock released, matching handle_stream_data_blocked_frame().
 */

static struct quic_stream *quic_readvertise_snapshot[ARRAY_SIZE(streams)];
static K_MUTEX_DEFINE(quic_readvertise_lock);

ZTESTABLE_STATIC void quic_readvertise_flow_control(struct quic_endpoint *ep)
{
	size_t count = 0;
	struct quic_context *ctx;
	struct quic_stream *stream, *tmp;

	(void)quic_send_max_data(ep);

	ctx = quic_find_context(ep);
	if (ctx == NULL) {
		return;
	}

	k_mutex_lock(&quic_readvertise_lock, K_FOREVER);

	/* ctx->streams can be mutated concurrently by stream alloc/free and endpoint
	 * teardown logic, so hold both locks while walking it. Lock order is
	 * contexts_lock -> streams_lock, matching quic_context_stream_foreach().
	 * Pin each snapshotted stream with a reference so it cannot be freed and
	 * its pool slot reused while the locks are dropped for sending; the
	 * matching unref is taken after the send below.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&streams_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->streams, stream, tmp, node) {
		if (count >= ARRAY_SIZE(quic_readvertise_snapshot)) {
			break;
		}

		if (stream->ep != ep) {
			continue;
		}

		/* We receive nothing on a send-only stream, so there is no
		 * limit to advertise, and the peer would take a
		 * MAX_STREAM_DATA for it as a connection error (RFC 9000
		 * ch. 19.10).
		 */
		if (quic_stream_id_is_send_only(ep, stream->id)) {
			continue;
		}

		/* Only pin live streams; skip any whose refcount already hit
		 * zero (being freed). Every stream placed in the snapshot has
		 * exactly one reference taken here, released after the send.
		 */
		if (!quic_stream_ref_if_used(stream)) {
			continue;
		}

		quic_readvertise_snapshot[count++] = stream;
	}

	k_mutex_unlock(&streams_lock);
	k_mutex_unlock(&contexts_lock);

	for (size_t i = 0; i < count; i++) {
		(void)quic_send_max_stream_data(ep, quic_readvertise_snapshot[i]);
		(void)quic_stream_unref(quic_readvertise_snapshot[i]);
	}

	k_mutex_unlock(&quic_readvertise_lock);
}

ZTESTABLE_STATIC void quic_recovery_on_ack_received(struct quic_endpoint *ep,
						    enum quic_secret_level level,
						    const struct quic_ack_range *ranges,
						    int range_count,
						    uint64_t ack_delay_us)
{
	int pn_space = level_to_pn_space(level);
	int64_t now = k_uptime_get();
	bool found_largest = false;
	int64_t largest_sent_time = 0;
	uint64_t largest_ack;
	struct quic_sent_pkt_info lost;
	bool readvertise_fc = false;

	if (range_count <= 0) {
		return;
	}

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	if (ep->recovery.closing) {
		k_mutex_unlock(&ep->recovery.lock);
		return;
	}

	/* The first range always contains the largest acknowledged PN */
	largest_ack = ranges[0].end;

	if (largest_ack > ep->recovery.largest_acked[pn_space]) {
		ep->recovery.largest_acked[pn_space] = largest_ack;
	}

	/* Find and mark acked packets, calculate RTT from largest_ack */
	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[pn_space][i];

		if (!info->in_flight) {
			continue;
		}

		/* Only mark packets that fall within one of the ACK ranges */
		if (!pkt_num_in_ack_ranges(info->pkt_num, ranges, range_count)) {
			continue;
		}

		/* Decrement bytes in flight */
		ep->recovery.bytes_in_flight -= info->sent_bytes;
		info->in_flight = false;

		if (info->dplpmtud_probe) {
			quic_dplpmtud_on_probe_acked_locked(ep, info->dplpmtud_probe_size);
		}

		/* Release ACKed data from TX buffer */
		if (info->has_stream_frame) {
			quic_stream_advance_tx_acked(
				ep, info->stream_id,
				info->stream_offset,
				info->stream_offset + info->stream_data_len,
				info->stream_fin);
		}

		if (info->has_reset_stream) {
			quic_recovery_reset_stream_acked_locked(ep, pn_space, info->stream_id);
		}

		/* The peer has the request and answers it with a RESET_STREAM
		 * or a FIN (RFC 9000 ch. 3.5), so the other packets that carry
		 * it need not be sent again.
		 */
		if (info->has_stop_sending) {
			quic_recovery_stop_sending_done_locked(ep, pn_space, info->stream_id);
		}

		/* Track the largest acked packet's send time for RTT */
		if (info->pkt_num == largest_ack) {
			found_largest = true;
			largest_sent_time = info->sent_time;
		}
	}

	/* Update RTT if we found the largest acked packet */
	if (found_largest && largest_sent_time > 0) {
		/* Calculate latest_rtt in microseconds */
		int64_t rtt_ms = now - largest_sent_time;
		uint64_t latest_rtt_us = (uint64_t)rtt_ms * 1000;

		ep->recovery.latest_rtt = latest_rtt_us;

		/* Update min_rtt */
		if (latest_rtt_us < ep->recovery.min_rtt) {
			ep->recovery.min_rtt = latest_rtt_us;
		}

		/* RFC 9002 Section 5.3: RTT estimation */
		if (!ep->recovery.rtt_initialized) {
			/* First RTT sample */
			ep->recovery.smoothed_rtt = latest_rtt_us;
			ep->recovery.rtt_var = latest_rtt_us / 2;
			ep->recovery.rtt_initialized = true;
		} else {
			/* Adjust ack_delay, cannot exceed max_ack_delay after handshake */
			uint64_t adjusted_rtt = latest_rtt_us;
			uint64_t rtt_diff;

			if (latest_rtt_us > ep->recovery.min_rtt + ack_delay_us) {
				adjusted_rtt = latest_rtt_us - ack_delay_us;
			}

			/* RFC 9002 equations:
			 * rtt_var = 3/4 * rtt_var + 1/4 * |smoothed_rtt - adjusted_rtt|
			 * smoothed_rtt = 7/8 * smoothed_rtt + 1/8 * adjusted_rtt
			 */

			if (ep->recovery.smoothed_rtt > adjusted_rtt) {
				rtt_diff = ep->recovery.smoothed_rtt - adjusted_rtt;
			} else {
				rtt_diff = adjusted_rtt - ep->recovery.smoothed_rtt;
			}

			ep->recovery.rtt_var = (3 * ep->recovery.rtt_var + rtt_diff) / 4;
			ep->recovery.smoothed_rtt =
				(7 * ep->recovery.smoothed_rtt + adjusted_rtt) / 8;
		}

		quic_endpoint_update_idle_pto_floor(ep);

		NET_DBG("[EP:%p/%d] RTT update: level %d, latest=%" PRIu64 " us, "
			"smoothed=%" PRIu64 " us, var=%" PRIu64	" us, "
			"min=%" PRIu64 " us, bytes_in_flight=%" PRIu64,
			ep, quic_get_by_ep(ep), level,
			ep->recovery.latest_rtt,
			ep->recovery.smoothed_rtt,
			ep->recovery.rtt_var,
			ep->recovery.min_rtt,
			ep->recovery.bytes_in_flight);
	} else {
		NET_DBG("[EP:%p/%d] ACK received: largest=%" PRIu64
			", bytes_in_flight=%" PRIu64,
			ep, quic_get_by_ep(ep), largest_ack, ep->recovery.bytes_in_flight);
	}

	/* Run loss detection after processing the ACK */
	readvertise_fc = quic_detect_lost_packets_locked(ep, pn_space, largest_ack);

	/* Reset PTO timer aspackets are moving */
	ep->recovery.pto_count = 0;
	quic_reset_pto_timer_locked(ep);
	k_mutex_unlock(&ep->recovery.lock);

	while (quic_recovery_take_pending_retransmit(ep, &lost)) {
		(void)quic_retransmit_lost_frame(ep, &lost);
	}

	/* A lost packet may have carried a MAX_DATA / MAX_STREAM_DATA update;
	 * re-advertise the current limits so a flow-control-blocked peer does
	 * not deadlock waiting for an update that is never retransmitted.
	 */
	if (readvertise_fc) {
		quic_readvertise_flow_control(ep);
	}

	(void)quic_dplpmtud_maybe_probe(ep);
}

/* RFC 9002 specifies minimum PTO count of 3 */
#define QUIC_MIN_PTO_COUNT 3

static uint8_t quic_compute_max_pto_count(uint64_t pto_base_ms)
{
	uint8_t n;

	/* Prevent division by zero */
	if (pto_base_ms == 0ULL) {
		return 0;
	}

	/* If base PTO already exceeds max, allow zero backoff */
	if (pto_base_ms >= CONFIG_QUIC_MAX_PTO_TIMEOUT_MS) {
		return 0;
	}

	/* Compute the maximum PTO count such that:
	 *   n = floor(log2(max_timeout_ms / pto_base_ms))
	 */
	n = LOG2(CONFIG_QUIC_MAX_PTO_TIMEOUT_MS / pto_base_ms);

	return MAX(QUIC_MIN_PTO_COUNT, n);
}

/* The PTO period of RFC 9002 ch. 6.2.1, without backoff */
static uint64_t quic_base_pto_ms(const struct quic_endpoint *ep)
{
	uint64_t srtt_ms = ep->recovery.smoothed_rtt / 1000U;
	uint64_t rttvar_ms = ep->recovery.rtt_var / 1000U;

	/* TODO: do not add ACK_DELAY in handshake phase */
	return srtt_ms + MAX(4U * rttvar_ms, 1U) + QUIC_MAX_ACK_DELAY_MS;
}

/* RFC 9002 Section 6.2.1 */
static uint64_t quic_compute_pto_ms(struct quic_endpoint *ep)
{
	uint64_t pto;

	pto = quic_base_pto_ms(ep);
	ep->recovery.max_pto_count = quic_compute_max_pto_count(pto);

	/* Exponential backoff */
	pto <<= ep->recovery.pto_count;

	/* Cap to a sensible maximum (e.g., 10 s) */
	return MIN(pto, (uint64_t)CONFIG_QUIC_MAX_PTO_TIMEOUT_MS);
}

static void quic_reset_pto_timer_locked(struct quic_endpoint *ep)
{
	if (ep->recovery.closing || ep->recovery.bytes_in_flight == 0) {
		k_work_cancel_delayable(&ep->recovery.pto_work);
		return;
	}

	k_work_reschedule_for_queue(&quic_recovery_work_q, &ep->recovery.pto_work,
				    K_MSEC(quic_compute_pto_ms(ep)));
}

/* Send a PING to elicit an ACK, or retransmit the oldest unACKed
 * stream, RESET_STREAM or STOP_SENDING frame if one is available.
 * RFC 9002 Section 6.2.4.
 */
ZTESTABLE_STATIC int quic_pto_probe(struct quic_endpoint *ep)
{
	int pn_space = level_to_pn_space(QUIC_SECRET_LEVEL_APPLICATION);
	struct quic_sent_pkt_info oldest = { 0 };
	bool found = false;
	bool probe_pending;
	int probe_size;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	if (ep->recovery.closing) {
		k_mutex_unlock(&ep->recovery.lock);
		return -ESHUTDOWN;
	}

	if (net_dplpmtud_path_probe_in_flight(&ep->dplpmtud.path)) {
		probe_size = net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path);

		if (probe_size > 0) {
			quic_dplpmtud_on_probe_lost_locked(ep, probe_size);
		}
	}

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info =
			&ep->recovery.sent_pkts[pn_space][i];

		if (!info->in_flight || !quic_sent_pkt_has_frame_to_resend(info)) {
			continue;
		}

		if (!found || info->sent_time < oldest.sent_time) {
			oldest = *info;
			found = true;
		}
	}

	probe_pending = ep->dplpmtud.path.in_use &&
			!net_dplpmtud_path_probe_in_flight(&ep->dplpmtud.path) &&
			net_dplpmtud_get_path_probe_size(&ep->dplpmtud.path) > 0;

	k_mutex_unlock(&ep->recovery.lock);

	if (found) {
		NET_DBG("[EP:%p/%d] PTO: retransmitting oldest frame pn=%" PRIu64,
			ep, quic_get_by_ep(ep), oldest.pkt_num);

		if (quic_retransmit_lost_frame(ep, &oldest)) {
			return 0;
		}
	}

	/* RFC 9002 Section 6.2.4: only send a probe when there is no in-flight
	 * frame to retransmit, or it needs no resending: data that is
	 * acknowledged already or on a stream that was reset. Prefer a
	 * DPLPMTUD probe over a bare PING when path MTU discovery is pending.
	 */
	if (probe_pending) {
		return quic_dplpmtud_maybe_probe(ep);
	}

	/* No frame to retransmit, send a PING to keep the connection alive
	 * and elicit an ACK.
	 */
	{
		uint8_t ping = QUIC_FRAME_TYPE_PING;

		NET_DBG("[EP:%p/%d] PTO: sending PING probe", ep, quic_get_by_ep(ep));
		return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, &ping, 1);
	}
}

static void quic_pto_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct quic_endpoint *ep = CONTAINER_OF(dwork, struct quic_endpoint,
						recovery.pto_work);
	int ret;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	/* RFC 9000 ch. 10.2.2: no probe is sent to a peer that closed */
	if (ep->recovery.closing || ep->draining) {
		k_mutex_unlock(&ep->recovery.lock);
		return;
	}

	NET_DBG("[EP:%p/%d] PTO fired (count=%u)", ep, quic_get_by_ep(ep),
		ep->recovery.pto_count);

	ep->recovery.pto_count++;

	/* Drop connection if PTO count exceeds a threshold (e.g. 10 retries) */
	if (ep->recovery.pto_count > ep->recovery.max_pto_count) {
		NET_DBG("[EP:%p/%d] Connection dropped due to excessive PTO "
			"timeouts (was %d, max %d)", ep, quic_get_by_ep(ep),
			(int)ep->recovery.pto_count,
			(int)ep->recovery.max_pto_count);
		ep->recovery.closing = true;
		k_mutex_unlock(&ep->recovery.lock);
		quic_endpoint_notify_streams_closed(ep);
		quic_recovery_schedule_release(ep);
		return;
	}

	k_mutex_unlock(&ep->recovery.lock);

	ret = quic_pto_probe(ep);
	if (ret != 0 && ret != -ESHUTDOWN) {
		k_mutex_lock(&ep->recovery.lock, K_FOREVER);
		quic_reset_pto_timer_locked(ep);
		k_mutex_unlock(&ep->recovery.lock);
	}
}

/* Our own idle timeout is the max_idle_timeout that the transport
 * parameters advertise, so that we enforce what the peer was told.
 */
ZTESTABLE_STATIC void quic_endpoint_init_idle_timeout(struct quic_endpoint *ep)
{
	uint64_t local_timeout_ms = CONFIG_QUIC_MAX_IDLE_TIMEOUT;
	int64_t now = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&ep->idle.lock);

	ep->idle.last_rx_time = now;
	ep->idle.local_max_idle_timeout_ms = local_timeout_ms;
	ep->idle.negotiated_timeout_ms = 0; /* Will be set after handshake */
	ep->idle.idle_timeout_disabled = (local_timeout_ms == 0);

	k_spin_unlock(&ep->idle.lock, key);
}

/* Start the handshake timeout. Called where the handshake starts: when a
 * client sends its first Initial, or when a server creates the endpoint for
 * the Initial of a new connection.
 */
static void quic_endpoint_init_handshake_timeout(struct quic_endpoint *ep,
						 uint64_t timeout_ms)
{
	ep->handshake.start_time = k_uptime_get();
	ep->handshake.timeout_ms = timeout_ms;
	ep->handshake.completed = false;
	ep->handshake.started = true;
}

static void quic_endpoint_handshake_complete(struct quic_endpoint *ep)
{
	int64_t duration = k_uptime_get() - ep->handshake.start_time;

	ep->handshake.completed = true;

	/* Signal any waiters that handshake is complete */
	k_sem_give(&ep->handshake.sem);

	NET_DBG("[EP:%p/%d] Handshake completed in %" PRId64 " ms", ep,
		quic_get_by_ep(ep), duration);
}

static uint16_t quic_clamp_udp_payload_size(uint64_t value)
{
	return (uint16_t)MIN(value, (uint64_t)UINT16_MAX);
}

static uint16_t quic_peer_max_udp_payload_size(const struct quic_endpoint *ep)
{
	if (ep->peer_params.max_udp_payload_size < QUIC_DPLPMTUD_BASE_PLPMTU) {
		return UINT16_MAX;
	}

	return ep->peer_params.max_udp_payload_size;
}

static bool quic_has_remote_addr(const struct quic_endpoint *ep)
{
	if (ep->remote_addr.ss_family == NET_AF_INET) {
		const struct net_sockaddr_in *sin4 =
			(const struct net_sockaddr_in *)&ep->remote_addr;

		return !net_ipv4_is_addr_unspecified(&sin4->sin_addr);
	}

	if (ep->remote_addr.ss_family == NET_AF_INET6) {
		const struct net_sockaddr_in6 *sin6 =
			(const struct net_sockaddr_in6 *)&ep->remote_addr;

		return !net_ipv6_is_addr_unspecified(&sin6->sin6_addr);
	}

	return false;
}

static uint16_t quic_dplpmtud_target_payload_size_locked(struct quic_endpoint *ep)
{
	uint16_t target = quic_get_local_max_udp_payload_size(ep);
	uint16_t peer_limit = quic_peer_max_udp_payload_size(ep);

	if (target == 0U) {
		target = QUIC_DPLPMTUD_BASE_PLPMTU;
	}

	target = MIN(target, peer_limit);

	return MAX(target, QUIC_DPLPMTUD_BASE_PLPMTU);
}

static int quic_dplpmtud_sync_path_locked(struct quic_endpoint *ep)
{
	uint16_t target = quic_dplpmtud_target_payload_size_locked(ep);

	if (!quic_has_remote_addr(ep)) {
		return -EDESTADDRREQ;
	}

	if (!ep->dplpmtud.path.in_use) {
		return net_dplpmtud_init_path(&ep->dplpmtud.path, net_sad(&ep->remote_addr),
					      target);
	}

	net_dplpmtud_set_path_max_plpmtu(&ep->dplpmtud.path, target);

	return 0;
}

static void quic_dplpmtud_update_limit_locked(struct quic_endpoint *ep)
{
	int mtu;
	int ret;

	ret = quic_dplpmtud_sync_path_locked(ep);
	if (ret < 0) {
		ep->max_tx_payload_size = QUIC_DPLPMTUD_BASE_PLPMTU;
		return;
	}

	mtu = net_dplpmtud_get_path_mtu(&ep->dplpmtud.path);
	if (mtu < 0) {
		mtu = QUIC_DPLPMTUD_BASE_PLPMTU;
	}

	ep->max_tx_payload_size = MAX(mtu, (int)QUIC_DPLPMTUD_BASE_PLPMTU);
}

static void quic_dplpmtud_on_probe_acked_locked(struct quic_endpoint *ep, uint16_t probe_size)
{
	if (net_dplpmtud_on_path_probe_acked(&ep->dplpmtud.path, probe_size) < 0) {
		return;
	}

	quic_dplpmtud_update_limit_locked(ep);
}

static void quic_dplpmtud_on_probe_lost_locked(struct quic_endpoint *ep, uint16_t probe_size)
{
	if (net_dplpmtud_on_path_probe_lost(&ep->dplpmtud.path, probe_size) < 0) {
		return;
	}

	quic_dplpmtud_update_limit_locked(ep);
}

__maybe_unused ZTESTABLE_STATIC void quic_dplpmtud_refresh_state(struct quic_endpoint *ep)
{
	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	quic_dplpmtud_update_limit_locked(ep);
	k_mutex_unlock(&ep->recovery.lock);
}

__maybe_unused ZTESTABLE_STATIC void quic_dplpmtud_on_probe_acked(struct quic_endpoint *ep,
								  uint16_t probe_size)
{
	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	quic_dplpmtud_on_probe_acked_locked(ep, probe_size);
	k_mutex_unlock(&ep->recovery.lock);
}

__maybe_unused ZTESTABLE_STATIC void quic_dplpmtud_on_probe_lost(struct quic_endpoint *ep,
								 uint16_t probe_size)
{
	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	quic_dplpmtud_on_probe_lost_locked(ep, probe_size);
	k_mutex_unlock(&ep->recovery.lock);
}

static void quic_endpoint_init(struct quic_endpoint *ep)
{
	ep->sock = -1;
	ep->parent = NULL;
	ep->peer_cid_len = 0;
	ep->my_cid_len = 0;
	ep->peer_orig_dcid_len = 0;
	memset(ep->peer_cid, 0, sizeof(ep->peer_cid));
	memset(ep->my_cid, 0, sizeof(ep->my_cid));
	memset(ep->peer_orig_dcid, 0, sizeof(ep->peer_orig_dcid));
	memset(&ep->token, 0, sizeof(ep->token));

	/* Start from QUIC's required 1200-byte UDP payload until probing
	 * validates a larger path size.
	 */
	ep->max_tx_payload_size = QUIC_DPLPMTUD_BASE_PLPMTU;

	/* Initialize flow control with default values.
	 * These will be updated when peer transport params are parsed.
	 */
	ep->tx_fc.max_data = 0;
	ep->tx_fc.bytes_sent = 0;
	ep->rx_fc.max_data = CONFIG_QUIC_INITIAL_MAX_DATA;
	ep->rx_fc.bytes_received = 0;
	ep->rx_fc.max_data_sent = CONFIG_QUIC_INITIAL_MAX_DATA;
	ep->rx_sl.max_bidi = CONFIG_QUIC_INITIAL_MAX_STREAMS_BIDI;
	ep->rx_sl.max_uni = CONFIG_QUIC_INITIAL_MAX_STREAMS_UNI;
	ep->rx_sl.open_bidi = 0;
	ep->rx_sl.open_uni = 0;
	ep->tx_sl.blocked_sent_bidi = UINT64_MAX;
	ep->tx_sl.blocked_sent_uni = UINT64_MAX;
	ep->peer_params.max_udp_payload_size = UINT16_MAX;
	ep->peer_params.parsed = false;

	ep->dplpmtud.path.in_use = false;

	quic_endpoint_init_idle_timeout(ep);

	/* The handshake timeout starts with the handshake */
	ep->handshake.timeout_ms = CONFIG_QUIC_CONNECT_TIMEOUT;
	ep->handshake.completed = false;
	ep->handshake.started = false;

	quic_recovery_init(ep);

	k_mutex_init(&ep->pending.lock);
	k_mutex_init(&ep->send_lock);
	k_sem_init(&ep->handshake.sem, 0, 1);

	tls_init(ep);
}

static uint16_t quic_get_local_max_udp_payload_size(struct quic_endpoint *ep)
{
	struct net_if *iface;
	int mtu = 0;
	int ret;
	net_socklen_t optlen = sizeof(mtu);

	if (ep->sock >= 0) {
		if (ep->remote_addr.ss_family == NET_AF_INET) {
			ret = zsock_getsockopt(ep->sock, NET_IPPROTO_IP, ZSOCK_IP_MTU,
					       &mtu, &optlen);
		} else {
			ret = zsock_getsockopt(ep->sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MTU,
					       &mtu, &optlen);
		}

		if (ret == 0 && mtu > 0) {
			goto have_mtu;
		}
	}

	iface = net_if_select_src_iface((struct net_sockaddr *)&ep->remote_addr);
	if (iface != NULL) {
		mtu = net_if_get_mtu(iface);
	} else if (ep->remote_addr.ss_family == NET_AF_INET6) {
		mtu = NET_IPV6_MTU;
	} else {
		mtu = QUIC_DPLPMTUD_BASE_PLPMTU +
		      sizeof(struct net_ipv4_hdr) + sizeof(struct net_udp_hdr);
	}

have_mtu:
	if (ep->remote_addr.ss_family == NET_AF_INET6) {
		return MAX((int)QUIC_DPLPMTUD_BASE_PLPMTU,
			   mtu - (int)sizeof(struct net_ipv6_hdr) -
			   (int)sizeof(struct net_udp_hdr));
	}

	return MAX((int)QUIC_DPLPMTUD_BASE_PLPMTU,
		   mtu - (int)sizeof(struct net_ipv4_hdr) -
		   (int)sizeof(struct net_udp_hdr));
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
static struct quic_endpoint *endpoint_alloc(struct k_mem_slab *slab, k_timeout_t timeout,
					    const char *caller, int line)
#else
static struct quic_endpoint *endpoint_alloc(struct k_mem_slab *slab, k_timeout_t timeout)
#endif
{
	struct quic_endpoint *ep = NULL;
	int ret;

	ret = k_mem_slab_alloc(slab, (void **)&ep, timeout);
	if (ret < 0) {
		return NULL;
	}

	memset(ep, 0, sizeof(struct quic_endpoint));

	ep->refcount = ATOMIC_INIT(1);
	ep->slab = slab;
	ep->slab_index = -1;

	/* Populate slab index array for debugging/logging purposes */
	ARRAY_FOR_EACH(endpoints, i) {
		if (endpoints[i] == ep) {
			ep->slab_index = i;
			break;
		}
	}

	if (ep->slab_index == -1) {
		ARRAY_FOR_EACH(endpoints, i) {
			if (endpoints[i] == NULL) {
				endpoints[i] = ep;
				ep->slab_index = i;
				break;
			}
		}
	}

	/* This should never happen since the slab size matches the array size */
	if (ep->slab_index == -1) {
		NET_ERR("[EP:%p/%d] Failed to allocate endpoint, no free slot found",
			ep, quic_get_by_ep(ep));

		k_mem_slab_free(slab, (void **)&ep);

		memset(ep, 0, sizeof(struct quic_endpoint));
		return NULL;
	}

	NET_DBG("[EP:%p/%d] Allocated endpoint from slab %p", ep, quic_get_by_ep(ep), ep->slab);

	return ep;
}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
struct quic_endpoint *endpoint_alloc_from_slab_debug(struct k_mem_slab *slab,
						     k_timeout_t timeout,
						     const char *caller, int line)
#else
struct quic_endpoint *endpoint_alloc_from_slab(struct k_mem_slab *slab,
					       k_timeout_t timeout)
#endif
{
	if (slab == NULL) {
		return NULL;
	}

#if defined(CONFIG_QUIC_LOG_LEVEL_DBG)
	return endpoint_alloc(slab, timeout, caller, line);
#else
	return endpoint_alloc(slab, timeout);
#endif
}

static void endpoint_free_uninitialized(struct quic_endpoint *ep)
{
	/* The endpoint never went through quic_endpoint_init(), so it has no
	 * references or socket to tear down. Clear the reference count so the
	 * endpoint scans skip the freed slot, as they do after the normal free
	 * path, and leave the endpoints[] slot populated; endpoint_alloc()
	 * reuses it when the slab block is allocated again.
	 */
	atomic_set(&ep->refcount, 0);
	k_mem_slab_free(ep->slab, ep);
}

static int alloc_endpoint(struct quic_context *ctx,
			  const struct net_sockaddr *remote_addr,
			  const struct net_sockaddr *local_addr,
			  k_timeout_t timeout,
			  struct quic_endpoint **ep_out)
{
	struct quic_endpoint *ep;
	int ret;

	*ep_out = NULL;

	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ep = endpoint_alloc_from_slab(&endpoints_slab, timeout);
	if (ep == NULL) {
		NET_ERR("No free endpoint available");
		ret = -ENOMEM;
		goto out;
	}

	ret = net_sockaddr_copy(&ep->remote_addr, remote_addr);
	if (ret < 0) {
		goto free_ep;
	}

	if (local_addr != NULL) {
		ret = net_sockaddr_copy(&ep->local_addr, local_addr);
		if (ret < 0) {
			goto free_ep;
		}

		if (ep->local_addr.ss_family != ep->remote_addr.ss_family) {
			ret = -EAFNOSUPPORT;
			goto free_ep;
		}
	} else if (remote_addr->sa_family == NET_AF_INET) {
		struct net_sockaddr_in *laddr_in =
			net_sin(net_sad(&ep->local_addr));

		laddr_in->sin_family = NET_AF_INET;
		laddr_in->sin_port = 0;
		laddr_in->sin_addr.s_addr = NET_INADDR_ANY;
	} else if (remote_addr->sa_family == NET_AF_INET6) {
		struct net_sockaddr_in6 *laddr_in =
			net_sin6(net_sad(&ep->local_addr));

		laddr_in->sin6_family = NET_AF_INET6;
		laddr_in->sin6_port = 0;
		net_ipaddr_copy(&laddr_in->sin6_addr, &net_in6addr_any);
	}

	if (ctx != NULL) {
		sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
		sys_slist_prepend(&ctx->endpoints, &ep->node);
	} else {
		NET_DBG("[EP:%p/%d] No context provided for new endpoint",
			ep, quic_get_by_ep(ep));
	}

	quic_endpoint_init(ep);

	*ep_out = ep;

	k_mutex_unlock(&endpoints_lock);

	return 0;

free_ep:
	endpoint_free_uninitialized(ep);
out:
	k_mutex_unlock(&endpoints_lock);
	return ret;
}

/* Create a server connection endpoint for the listener ep. The new endpoint
 * is returned in created with a reference that the caller must release.
 * Returns -ESHUTDOWN if the listening socket of ep is closed, -ENOMEM if no
 * endpoint is free, or -EAFNOSUPPORT if the remote address family does not
 * match the listener or is not supported by the build.
 */
static int quic_endpoint_create(struct quic_endpoint *ep,
				const struct net_sockaddr *remote_addr,
				net_socklen_t addrlen,
				uint8_t *peer_cid,
				uint8_t peer_cid_len,
				uint8_t *my_cid,
				uint8_t my_cid_len,
				struct quic_endpoint **created)
{
	struct quic_endpoint *new_ep;
	struct quic_context *ctx;
	int ret = 0;

	/* Closing the listening context takes contexts_lock to remove the
	 * endpoints on its list and drop their list references. Holding the
	 * lock until the new endpoint is complete means that a close sees
	 * either no endpoint or one with its parent and socket set. Before
	 * that, the list reference is the only one on the new endpoint and
	 * dropping it would free the endpoint under the caller.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);

	/* The close sets list_ref_dropped under contexts_lock. The caller
	 * checks it too, but without the lock held until here.
	 */
	if (ep->list_ref_dropped) {
		k_mutex_unlock(&contexts_lock);
		return -ESHUTDOWN;
	}

	/* The close lets go of the listening context, which hides it from
	 * the lookup, before it takes contexts_lock and sets
	 * list_ref_dropped. A listener found on no context is being closed,
	 * and a new endpoint made for it would be on no list that the close
	 * empties.
	 */
	ctx = quic_find_context(ep);
	if (ctx == NULL) {
		k_mutex_unlock(&contexts_lock);
		return -ESHUTDOWN;
	}

	/* Endpoints are freed with contexts_lock held, so none can become
	 * free while this waits. Waiting would only stall the receive path
	 * and everything else that needs the lock.
	 */
	ret = alloc_endpoint(ctx, remote_addr, net_sad(&ep->local_addr), K_NO_WAIT,
			     &new_ep);
	if (ret == 0) {
		if (peer_cid != NULL && peer_cid_len > 0 &&
		    peer_cid_len <= MAX_CONN_ID_LEN) {
			new_ep->peer_cid_len = peer_cid_len;
			memcpy(new_ep->peer_cid, peer_cid, peer_cid_len);

			/* Also store in peer CID pool as sequence 0 */
			new_ep->peer_cid_pool[0].seq_num = 0;
			new_ep->peer_cid_pool[0].cid_len = peer_cid_len;
			memcpy(new_ep->peer_cid_pool[0].cid, peer_cid, peer_cid_len);
			/* Initial CID has no stateless reset token */
			memset(new_ep->peer_cid_pool[0].stateless_reset_token, 0,
			       QUIC_RESET_TOKEN_LEN);
			new_ep->peer_cid_pool[0].active = true;
		}

		if (my_cid != NULL && my_cid_len > 0 &&
		    my_cid_len <= MAX_CONN_ID_LEN) {
			new_ep->my_cid_len = my_cid_len;
			memcpy(new_ep->my_cid, my_cid, my_cid_len);
		}

		new_ep->peer_params.initial_max_data = ep->peer_params.initial_max_data;
		new_ep->tx_fc.max_data = ep->tx_fc.max_data;
		new_ep->peer_params.initial_max_stream_data_bidi_local =
			ep->peer_params.initial_max_stream_data_bidi_local;
		new_ep->peer_params.initial_max_stream_data_bidi_remote =
			ep->peer_params.initial_max_stream_data_bidi_remote;
		new_ep->peer_params.initial_max_stream_data_uni =
			ep->peer_params.initial_max_stream_data_uni;
		new_ep->peer_params.initial_max_streams_bidi =
			ep->peer_params.initial_max_streams_bidi;
		new_ep->peer_params.initial_max_streams_uni =
			ep->peer_params.initial_max_streams_uni;
		new_ep->peer_params.max_streams_bidi = ep->peer_params.initial_max_streams_bidi;
		new_ep->peer_params.max_streams_uni = ep->peer_params.initial_max_streams_uni;
		new_ep->peer_params.max_idle_timeout = ep->peer_params.max_idle_timeout;
		new_ep->peer_params.max_udp_payload_size =
			ep->peer_params.max_udp_payload_size;
		new_ep->peer_params.parsed = ep->peer_params.parsed;
		new_ep->max_tx_payload_size = ep->max_tx_payload_size;
		new_ep->rx_sl.max_bidi = ep->rx_sl.max_bidi;
		new_ep->rx_sl.max_uni = ep->rx_sl.max_uni;

		/* Child starts with no open streams (it is a fresh connection) */
		new_ep->rx_sl.open_bidi = 0;
		new_ep->rx_sl.open_uni = 0;

		new_ep->sock = ep->sock;
		new_ep->is_server = true;
		new_ep->parent = ep;

		/* The child holds its parent, and with it the shared UDP
		 * socket, for as long as the child exists
		 */
		quic_endpoint_ref(ep);

		/* The caller's own reference, so that a close after the
		 * unlock below does not free the endpoint while the caller
		 * still uses it
		 */
		quic_endpoint_ref(new_ep);

		NET_DBG("[EP:%p/%d] Child endpoint inherits socket %d from parent %d [%p]",
			new_ep, quic_get_by_ep(new_ep), new_ep->sock, quic_get_by_ep(ep), ep);
	} else {
		NET_DBG("[EP:%p/%d] Cannot allocate new endpoint", ep, quic_get_by_ep(ep));
	}

	k_mutex_unlock(&contexts_lock);

	*created = new_ep;

	return ret;
}

static int alloc_local_endpoint(struct quic_context *ctx,
				const struct net_sockaddr *local_addr,
				struct quic_endpoint **ep_out)
{
	struct quic_endpoint *ep;
	int ret;

	*ep_out = NULL;

	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ep = endpoint_alloc_from_slab(&endpoints_slab, SLAB_ALLOC_TIMEOUT);
	if (ep == NULL) {
		NET_ERR("No free endpoint available");
		ret = -ENOMEM;
		goto out;
	}

	ret = net_sockaddr_copy(&ep->local_addr, local_addr);
	if (ret < 0) {
		goto free_ep;
	}

	if (local_addr->sa_family == NET_AF_INET) {
		struct net_sockaddr_in *raddr_in =
			net_sin(net_sad(&ep->remote_addr));

		raddr_in->sin_family = NET_AF_INET;
		raddr_in->sin_port = 0;
		raddr_in->sin_addr.s_addr = NET_INADDR_ANY;
	} else if (local_addr->sa_family == NET_AF_INET6) {
		struct net_sockaddr_in6 *raddr_in =
			net_sin6(net_sad(&ep->remote_addr));

		raddr_in->sin6_family = NET_AF_INET6;
		raddr_in->sin6_port = 0;
		net_ipaddr_copy(&raddr_in->sin6_addr, &net_in6addr_any);
	}

	sys_slist_find_and_remove(&ctx->endpoints, &ep->node);
	sys_slist_prepend(&ctx->endpoints, &ep->node);

	quic_endpoint_init(ep);

	*ep_out = ep;

	k_mutex_unlock(&endpoints_lock);

	return 0;

free_ep:
	endpoint_free_uninitialized(ep);
out:
	k_mutex_unlock(&endpoints_lock);
	return ret;
}

static int endpoint_socket_create(struct quic_endpoint *ep)
{
	const struct net_socket_service_desc *svc = NULL;
	int sock;
	int ret;
	size_t addr_len;

	sock = zsock_socket(ep->remote_addr.ss_family,
			    NET_SOCK_DGRAM,
			    NET_IPPROTO_UDP);
	if (sock < 0) {
		ret = -errno;
		goto fail;
	}

	ep->sock = sock;

	ret = pollfd_try_add(ep->remote_addr.ss_family, sock);
	if (ret < 0) {
		goto close_fail;
	}

	if (ep->local_addr.ss_family == NET_AF_INET) {
		addr_len = sizeof(struct net_sockaddr_in);
	} else {
		addr_len = sizeof(struct net_sockaddr_in6);
	}

	if (IS_ENABLED(CONFIG_QUIC_ENDPOINT_USE_IPV4_MAPPING_TO_IPV6)) {
		net_socklen_t optlen = sizeof(int);
		int opt;

		ret = zsock_getsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY,
				       &opt, &optlen);
		if (ret == 0 && opt != 0) {
			NET_DBG("[EP:%p/%d] IPV6_V6ONLY option is on for "
				"socket %d, turning it off", ep, quic_get_by_ep(ep),
				sock);

			opt = 0;
			ret = zsock_setsockopt(sock, NET_IPPROTO_IPV6,
					       ZSOCK_IPV6_V6ONLY,
					       &opt, optlen);
			if (ret < 0) {
				NET_WARN("[EP:%p/%d] Cannot turn off IPV6_V6ONLY "
					 "option for socket %d (%d)",
					 ep, quic_get_by_ep(ep), sock, -errno);
			} else {
				NET_DBG("[EP:%p/%d] Sharing same socket %d between "
					"IPv6 and IPv4",
					ep, quic_get_by_ep(ep), sock);
			}
		} else {
			NET_ERR("[EP:%p/%d] Cannot get IPV6_V6ONLY option for "
				"socket %d (%d)",
				ep, quic_get_by_ep(ep), sock, -errno);
		}
	}

	ret = zsock_bind(ep->sock, net_sad(&ep->local_addr), addr_len);
	if (ret < 0) {
		ret = -errno;
		NET_DBG("[EP:%p/%d] Cannot %s socket %d (%d)", ep, quic_get_by_ep(ep),
			"bind", ep->sock, ret);
		goto close_fail;
	}

	ret = zsock_connect(ep->sock, net_sad(&ep->remote_addr), addr_len);
	if (ret < 0) {
		ret = -errno;
		NET_DBG("[EP:%p/%d] Cannot %s socket %d (%d)", ep, quic_get_by_ep(ep),
			"connect", ep->sock, ret);
		goto close_fail;
	}

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	quic_dplpmtud_update_limit_locked(ep);
	k_mutex_unlock(&ep->recovery.lock);

	if (ep->local_addr.ss_family == NET_AF_INET) {
		NET_DBG("[EP:%p/%d] %s socket service handler for IPv%d",
			ep, quic_get_by_ep(ep), "Registering", 4);
		svc = COND_CODE_1(CONFIG_NET_IPV4, (&svc4), (NULL));
	} else if (ep->local_addr.ss_family == NET_AF_INET6) {
		NET_DBG("[EP:%p/%d] %s socket service handler for IPv%d",
			ep, quic_get_by_ep(ep), "Registering", 6);
		svc = COND_CODE_1(CONFIG_NET_IPV6, (&svc6), (NULL));
	}

	if (svc == NULL) {
		NET_ERR("[EP:%p/%d] Socket service not available for address family %d",
			ep, quic_get_by_ep(ep), ep->local_addr.ss_family);
		ret = -EAFNOSUPPORT;
		goto close_fail;
	}

	if (ep->local_addr.ss_family == NET_AF_INET && IS_ENABLED(CONFIG_NET_IPV4)) {
		ret = net_socket_service_register(svc,
				COND_CODE_1(CONFIG_NET_IPV4,
					    (quic_ipv4_pollfds), (NULL)),
				COND_CODE_1(CONFIG_NET_IPV4,
					    (ARRAY_SIZE(quic_ipv4_pollfds)), (0)),
				ep);
	} else if (ep->local_addr.ss_family == NET_AF_INET6 && IS_ENABLED(CONFIG_NET_IPV6)) {
		ret = net_socket_service_register(svc,
				COND_CODE_1(CONFIG_NET_IPV6,
					    (quic_ipv6_pollfds), (NULL)),
				COND_CODE_1(CONFIG_NET_IPV6,
					    (ARRAY_SIZE(quic_ipv6_pollfds)), (0)),
				ep);
	} else {
		ret = -EAFNOSUPPORT;
	}

	if (ret < 0) {
		NET_DBG("Cannot %sregister socket service handler (%d)", "", ret);
		goto close_fail;
	}

	return ret;

close_fail:
	zsock_close(ep->sock);
	ep->sock = -1;

fail:
	return ret;
}

#if defined(CONFIG_NET_TEST)
/* Let tests drop a reference to a context that no socket stands for */
void quic_test_context_unref(struct quic_context *ctx)
{
	(void)quic_context_unref(ctx);
}

/* Let tests drop the last reference of a stream */
void quic_test_stream_unref(struct quic_stream *stream)
{
	(void)quic_stream_unref(stream);
}

/* Let tests hold off the accept hand-over and stream release */
void quic_test_streams_lock(bool lock)
{
	if (lock) {
		k_mutex_lock(&streams_lock, K_FOREVER);
	} else {
		k_mutex_unlock(&streams_lock);
	}
}
#endif /* CONFIG_NET_TEST */

#if defined(CONFIG_NET_TEST)
/* Let tests take an endpoint from the pool, set up as a connection would */
struct quic_endpoint *quic_test_endpoint_alloc(void)
{
	struct quic_endpoint *ep;

	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ep = endpoint_alloc_from_slab(&endpoints_slab, K_NO_WAIT);
	if (ep != NULL) {
		quic_endpoint_init(ep);
	}

	k_mutex_unlock(&endpoints_lock);

	return ep;
}

/* Let tests drop a reference, which frees the endpoint with the last one */
void quic_test_endpoint_unref(struct quic_endpoint *ep)
{
	(void)quic_endpoint_unref(ep);
}

/* Let tests run the idle and handshake timeout check and wait for it */
void quic_test_check_idle_timeouts(void)
{
	struct k_work_sync sync;

	k_work_reschedule(&idle_timeout_work, K_NO_WAIT);
	(void)k_work_flush_delayable(&idle_timeout_work, &sync);
}

/* Let tests stop the idle and handshake timeout check */
void quic_test_stop_idle_timeout_checker(void)
{
	struct k_work_sync sync;

	(void)k_work_cancel_delayable_sync(&idle_timeout_work, &sync);
}

/* Let tests see whether the idle and handshake timeout check will run */
bool quic_test_idle_timeout_checker_is_pending(void)
{
	return k_work_delayable_is_pending(&idle_timeout_work);
}
#endif /* CONFIG_NET_TEST */

static struct quic_context *quic_context_init(struct quic_context *ctx)
{
	k_fifo_init(&ctx->pending.accept_q);
	k_sem_init(&ctx->pending.accept_sem, 0, 1);

	k_fifo_init(&ctx->incoming.stream_q);
	/*
	 * Use K_SEM_MAX_LIMIT so each peer-initiated stream gets its own
	 * semaphore count.  A cap of 1 would silently discard wakeups when
	 * multiple streams arrive in the same 0-RTT or coalesced packet,
	 * causing quic_stream_accept() to block even though the FIFO is
	 * non-empty.
	 */
	k_sem_init(&ctx->incoming.stream_sem, 0, K_SEM_MAX_LIMIT);
	k_poll_signal_init(&ctx->stream_credit);

	sys_slist_init(&ctx->endpoints);
	sys_slist_init(&ctx->streams);

	/* Contexts live in bss, so an unused slot reads back as fd 0. Mark it
	 * invalid until a socket is assigned, otherwise an early teardown
	 * closes fd 0.
	 */
	ctx->sock = -1;
	ctx->accept_closed = false;
	ctx->app_closed = false;
	ctx->error_code = 0;
	ctx->closed = false;
	atomic_clear(&ctx->flags);
	memset(&ctx->peer_close, 0, sizeof(ctx->peer_close));
	ctx->app_close_code = 0;

#if defined(CONFIG_NET_STATISTICS_QUIC)
	memset(&ctx->stats, 0, sizeof(ctx->stats));
	ctx->stats_started_at_ms = quic_stats_uptime_ms();
	memset(&ctx->stats_local_addr, 0, sizeof(ctx->stats_local_addr));
	memset(&ctx->stats_remote_addr, 0, sizeof(ctx->stats_remote_addr));
	ctx->stats_is_server = false;
	ctx->stats_metadata_valid = false;
#endif /* CONFIG_NET_STATISTICS_QUIC */

	return ctx;
}

static struct quic_context *quic_get(void)
{
	struct quic_context *ctx = NULL;

	k_mutex_lock(&contexts_lock, K_FOREVER);

	ARRAY_FOR_EACH(contexts, i) {
		if (quic_context_is_used(&contexts[i])) {
			continue;
		}

		quic_context_ref(&contexts[i]);
		ctx = quic_context_init(&contexts[i]);
		break;
	}

	k_mutex_unlock(&contexts_lock);

	return ctx;
}

static struct quic_stream *quic_stream_init(struct quic_stream *stream)
{
	/* Condition variable is used to avoid keeping lock for a long time
	 * when waiting data to be received
	 */
	k_condvar_init(&stream->cond.recv);
	k_mutex_init(&stream->cond.data_available);
	k_mutex_init(&stream->tx_lock);

	/* The event is used when waiting for data to be received with timeout */
	k_poll_signal_init(&stream->recv.signal);
	k_poll_event_init(&stream->recv.event, K_POLL_TYPE_SIGNAL,
			  K_POLL_MODE_NOTIFY_ONLY, &stream->recv.signal);

	/* Signal for TX buffer ready (writable) */
	k_poll_signal_init(&stream->send.signal);

	memset(&stream->rx_buf, 0, sizeof(stream->rx_buf));
	stream->rx_buf.size = sizeof(stream->rx_buf.data);
	stream->rx_buf.fin_received = false;

	memset(&stream->tx_buf, 0, sizeof(stream->tx_buf));
	stream->tx_buf.base_offset = 0;
	stream->sock = -1;

	/* Initialize flow control with default values.
	 * This should be updated when peer transport parameters are received.
	 */
	stream->remote_max_data = 16384;
	stream->bytes_sent = 0;
	stream->bytes_acked = 0;
	stream->acked_ooo_count = 0;

	/* RX flow control is initialized once the stream type is known. */
	stream->local_max_data = 0;
	stream->local_max_data_sent = 0;
	stream->fc_bytes_received = 0;
	stream->highest_offset_received = 0;
	stream->read_closed = false;
	stream->stop_sending_error_code = QUIC_ERROR_NO_ERROR;
	stream->tx_reset = false;
	stream->tx_final_size = 0;
	stream->tx_reset_error_code = 0;
	stream->tx_fin_sent = false;
	stream->tx_fin_acked = false;
	atomic_clear(&stream->tx_kept);
	stream->peer_reset_error_code = 0;
	atomic_clear(&stream->peer_reset_received);
	stream->final_size_known = false;
	stream->peer_final_size = 0;

	return stream;
}

ZTESTABLE_STATIC struct quic_stream *quic_get_stream(struct quic_context *conn)
{
	struct quic_stream *stream = NULL;

	/* The stream holds a reference to its context. A context whose
	 * count already reached zero is being released, and a stream added
	 * to it would keep pointing at it after its slot is reused.
	 */
	if (!quic_context_ref_unless_zero(conn)) {
		return NULL;
	}

	k_mutex_lock(&streams_lock, K_FOREVER);

	ARRAY_FOR_EACH(streams, i) {
		if (quic_stream_is_used(&streams[i])) {
			continue;
		}

		quic_stream_ref(&streams[i]);
		stream = quic_stream_init(&streams[i]);

		sys_slist_find_and_remove(&conn->streams, &stream->node);
		sys_slist_prepend(&conn->streams, &stream->node);

		stream->conn = conn;
		break;
	}

	k_mutex_unlock(&streams_lock);

	if (stream == NULL) {
		quic_context_unref(conn);
	}

	return stream;
}

static void entry_ready(void *obj)
{
	NET_DBG("Entered %s state", "READY");
}

static enum smf_state_result run_ready(void *obj)
{
	NET_DBG("Run %s state", "READY");

	return SMF_EVENT_HANDLED;
}

static void entry_send(void *obj)
{
	NET_DBG("Entered %s state", "SEND");
}

static enum smf_state_result run_send(void *obj)
{
	NET_DBG("Run %s state", "SEND");

	return SMF_EVENT_HANDLED;
}

static void entry_data_sent(void *obj)
{
	NET_DBG("Entered %s state", "DATA_SENT");
}

static enum smf_state_result run_data_sent(void *obj)
{
	NET_DBG("Run %s state", "DATA_SENT");

	return SMF_EVENT_HANDLED;
}

static void entry_data_recvd(void *obj)
{
	NET_DBG("Entered %s state", "DATA_RECVD");
}

static enum smf_state_result run_data_recvd(void *obj)
{
	NET_DBG("Run %s state", "DATA_RECVD");

	return SMF_EVENT_HANDLED;
}

static void entry_reset_sent(void *obj)
{
	NET_DBG("Entered %s state", "RESET_SENT");
}

static enum smf_state_result run_reset_sent(void *obj)
{
	NET_DBG("Run %s state", "RESET_SENT");

	return SMF_EVENT_HANDLED;
}

static void entry_reset_recvd(void *obj)
{
	NET_DBG("Entered %s state", "RESET_RECVD");
}

static enum smf_state_result run_reset_recvd(void *obj)
{
	NET_DBG("Run %s state", "RESET_RECVD");

	return SMF_EVENT_HANDLED;
}

static void entry_recv(void *obj)
{
	NET_DBG("Entered %s state", "RECV");
}

static enum smf_state_result run_recv(void *obj)
{
	NET_DBG("Run %s state", "RECV");

	return SMF_EVENT_HANDLED;
}

static void entry_size_known(void *obj)
{
	NET_DBG("Entered %s state", "SIZE_KNOWN");
}

static enum smf_state_result run_size_known(void *obj)
{
	NET_DBG("Run %s state", "SIZE_KNOWN");

	return SMF_EVENT_HANDLED;
}

static void entry_data_read(void *obj)
{
	NET_DBG("Entered %s state", "DATA_READ");
}

static enum smf_state_result run_data_read(void *obj)
{
	NET_DBG("Run %s state", "DATA_READ");

	return SMF_EVENT_HANDLED;
}

static void entry_reset_read(void *obj)
{
	NET_DBG("Entered %s state", "RESET_READ");
}

static enum smf_state_result run_reset_read(void *obj)
{
	NET_DBG("Run %s state", "RESET_READ");

	return SMF_EVENT_HANDLED;
}

static const struct smf_state quic_stream_bidirectional_states[] = {
	[STATE_READY] = SMF_CREATE_STATE(entry_ready, run_ready, NULL, NULL, NULL),
	[STATE_SEND] = SMF_CREATE_STATE(entry_send, run_send, NULL, NULL, NULL),
	[STATE_DATA_SENT] = SMF_CREATE_STATE(entry_data_sent, run_data_sent, NULL, NULL, NULL),
	[STATE_DATA_RECVD] = SMF_CREATE_STATE(entry_data_recvd, run_data_recvd, NULL, NULL, NULL),
	[STATE_RESET_SENT] = SMF_CREATE_STATE(entry_reset_sent, run_reset_sent, NULL, NULL, NULL),
	[STATE_RESET_RECVD] = SMF_CREATE_STATE(entry_reset_recvd, run_reset_recvd,
					       NULL, NULL, NULL),
	[STATE_RECV] = SMF_CREATE_STATE(entry_recv, run_recv, NULL, NULL, NULL),
	[STATE_SIZE_KNOWN] = SMF_CREATE_STATE(entry_size_known, run_size_known, NULL, NULL, NULL),
	[STATE_DATA_READ] = SMF_CREATE_STATE(entry_data_read, run_data_read, NULL, NULL, NULL),
	[STATE_RESET_READ] = SMF_CREATE_STATE(entry_reset_read, run_reset_read, NULL, NULL, NULL),
};

static enum quic_stream_states quic_stream_get_state(struct quic_stream *stream)
{
	const struct smf_state *state = SMF_CTX(&stream->state.ctx)->current;

	if (!IS_ARRAY_ELEMENT(quic_stream_bidirectional_states, state)) {
		NET_DBG("Stream %p in invalid state %p", stream, state);
		return -1;
	}

	return ARRAY_INDEX(quic_stream_bidirectional_states, state);
}

/*
 * Map TLS cipher suite to QUIC cipher algorithm
 */
static int tls_suite_to_quic_cipher(uint16_t cipher_suite)
{
	switch (cipher_suite) {
	case TLS_AES_128_GCM_SHA256:
		return QUIC_CIPHER_AES_128_GCM;
	case TLS_AES_256_GCM_SHA384:
		return QUIC_CIPHER_AES_256_GCM;
	case TLS_CHACHA20_POLY1305_SHA256:
		return QUIC_CIPHER_CHACHA20_POLY1305;
	default:
		return QUIC_CIPHER_AES_128_GCM;  /* Default fallback */
	}
}

/*
 * Setup ciphers with explicit hash algorithm for handshake/application levels
 */
ZTESTABLE_STATIC bool quic_setup_ciphers_ex(struct quic_ciphers *ciphers,
					    psa_algorithm_t hash_alg,
					    int cipher_algo,
					    const uint8_t *secret,
					    size_t secret_len)
{
	if (!quic_hp_setup_ex(&ciphers->hp, hash_alg, cipher_algo,
			      secret, secret_len)) {
		NET_ERR("Failed to setup HP cipher");
		return false;
	}

	if (!quic_pp_setup_ex(&ciphers->pp, hash_alg, cipher_algo,
			      secret, secret_len)) {
		psa_destroy_key(ciphers->hp.key_id);
		ciphers->hp.initialized = false;
		NET_ERR("Failed to setup PP cipher");
		return false;
	}

	return true;
}

/* Callback to deliver secrets to QUIC crypto layer */
static int quic_tls_secret_callback(void *user_data,
				    enum quic_secret_level level,
				    const uint8_t *rx_secret,
				    const uint8_t *tx_secret,
				    size_t secret_len)
{
	struct quic_endpoint *ep = user_data;
	struct quic_crypto_context *crypto_ctx;
	struct quic_tls_context *tls = &ep->crypto.tls;
	psa_algorithm_t hash_alg;
	int cipher_algo;

	if (IS_ENABLED(CONFIG_QUIC_TLS_DEBUG_KEYLOG)) {
		/* Log secrets for Wireshark */
		if (level == QUIC_SECRET_LEVEL_HANDSHAKE) {
			if (ep->is_server) {
				quic_log_tls_secret("CLIENT_HANDSHAKE_TRAFFIC_SECRET",
						    tls->client_random, rx_secret, secret_len);
				quic_log_tls_secret("SERVER_HANDSHAKE_TRAFFIC_SECRET",
						    tls->client_random, tx_secret, secret_len);
			} else {
				quic_log_tls_secret("SERVER_HANDSHAKE_TRAFFIC_SECRET",
						    tls->client_random, rx_secret, secret_len);
				quic_log_tls_secret("CLIENT_HANDSHAKE_TRAFFIC_SECRET",
						    tls->client_random, tx_secret, secret_len);
			}
		} else if (level == QUIC_SECRET_LEVEL_APPLICATION) {
			if (ep->is_server) {
				quic_log_tls_secret("CLIENT_TRAFFIC_SECRET_0",
						    tls->client_random, rx_secret, secret_len);
				quic_log_tls_secret("SERVER_TRAFFIC_SECRET_0",
						    tls->client_random, tx_secret, secret_len);
			} else {
				quic_log_tls_secret("SERVER_TRAFFIC_SECRET_0",
						    tls->client_random, rx_secret, secret_len);
				quic_log_tls_secret("CLIENT_TRAFFIC_SECRET_0",
						    tls->client_random, tx_secret, secret_len);
			}
		} else if (level == QUIC_SECRET_LEVEL_EARLY) {
			quic_log_tls_secret("CLIENT_EARLY_TRAFFIC_SECRET",
					    tls->client_random,
					    ep->is_server ? rx_secret : tx_secret,
					    secret_len);
		}
	}

	NET_DBG("TLS secret callback, level %d, secret_len=%zu", level, secret_len);

	if (tls == NULL) {
		NET_ERR("TLS context not available");
		return -EINVAL;
	}

	/* Determine hash algorithm and cipher from TLS context */
	if (tls->ks.initialized) {
		/* Get cipher parameters from the negotiated cipher suite */
		hash_alg = tls->ks.hash_alg;
		cipher_algo = tls_suite_to_quic_cipher(tls->ks.cipher_suite);
	} else {
		/* Default for Initial level */
		hash_alg = PSA_ALG_SHA_256;
		cipher_algo = QUIC_CIPHER_AES_128_GCM;
	}

	NET_DBG("Using cipher_suite=0x%04x, hash_alg=0x%08x, cipher_algo=%d",
		tls->ks.cipher_suite, hash_alg, cipher_algo);

	switch (level) {
	case QUIC_SECRET_LEVEL_INITIAL:
		crypto_ctx = &ep->crypto.initial;
		break;
	case QUIC_SECRET_LEVEL_HANDSHAKE:
		crypto_ctx = &ep->crypto.handshake;
		break;
	case QUIC_SECRET_LEVEL_APPLICATION:
		crypto_ctx = &ep->crypto.application;
		break;
	case QUIC_SECRET_LEVEL_EARLY:
		crypto_ctx = &ep->crypto.early;
		break;
	default:
		NET_ERR("Invalid secret level: %d", level);
		return -EINVAL;
	}

	/* Check if already initialized, avoid double initialization */
	if (crypto_ctx->initialized) {
		NET_DBG("Crypto context for level %d already initialized", level);
		return 0;
	}

	/* Setup RX ciphers from rx_secret */
	if (!quic_setup_ciphers_ex(&crypto_ctx->rx,
				   hash_alg,
				   cipher_algo,
				   rx_secret,
				   secret_len)) {
		NET_ERR("Failed to setup RX ciphers for level %d", level);
		return -EIO;
	}

	/* Setup TX ciphers from tx_secret */
	if (!quic_setup_ciphers_ex(&crypto_ctx->tx,
				   hash_alg,
				   cipher_algo,
				   tx_secret,
				   secret_len)) {
		NET_ERR("Failed to setup TX ciphers for level %d", level);

		/* Clean up RX on failure */
		psa_destroy_key(crypto_ctx->rx.hp.key_id);
		psa_destroy_key(crypto_ctx->rx.pp.key_id);
		crypto_ctx->rx.hp.initialized = false;
		crypto_ctx->rx.pp.initialized = false;

		return -EIO;
	}

	crypto_ctx->initialized = true;

	if (level == QUIC_SECRET_LEVEL_APPLICATION) {
		struct quic_key_update *ku = &ep->crypto.ku;

		/* Keep the generation 0 traffic secrets so later key
		 * updates can derive the next generations (RFC 9001
		 * Section 6). QUIC_HASH_MAX_LEN covers every negotiable
		 * hash, so the length always fits.
		 */
		memcpy(ku->rx_secret, rx_secret, secret_len);
		memcpy(ku->tx_secret, tx_secret, secret_len);
		ku->secret_len = secret_len;
		ku->hash_alg = hash_alg;
		ku->cipher_algo = cipher_algo;
		ku->rx_phase = 0U;
		ku->tx_phase = 0U;
		ku->rx_phase_first_pn = UINT64_MAX;
		ku->tx_phase_first_pn = 0U;
		ku->tx_phase_acked = false;
		ku->prev_rx_pp.initialized = false;
		ku->next_rx_pp.initialized = false;
		ku->initialized = true;
	}

	NET_DBG("Crypto context for level %d initialized successfully", level);

	return 0;
}

static int quic_client_endpoint_init_cids(struct quic_endpoint *ep,
					  const struct net_sockaddr *remote_addr)
{
	size_t token_len;
	int ret;

	ep->peer_cid_len = 8;
	ret = sys_csrand_get(ep->peer_cid, ep->peer_cid_len);
	if (ret != 0) {
		return ret;
	}

	ep->my_cid_len = 8;
	ret = sys_csrand_get(ep->my_cid, ep->my_cid_len);
	if (ret != 0) {
		return ret;
	}
	ep->token.client_initial_dcid_len = ep->peer_cid_len;
	memcpy(ep->token.client_initial_dcid, ep->peer_cid, ep->peer_cid_len);

	token_len = quic_token_cache_take(remote_addr, ep->token.initial,
					  sizeof(ep->token.initial));
	if (token_len > 0U) {
		ep->token.initial_len = token_len;
		ep->token.initial_type = QUIC_TOKEN_NEW;
	}

	return 0;
}

static bool quic_endpoint_on_context_list(const struct quic_endpoint *ep)
{
	/* Every context counts, also one whose reference count reached zero:
	 * it is being released and its teardown, which runs once it gets
	 * contexts_lock, unlinks the endpoint and drops the list reference
	 * itself. An unused context has no endpoints.
	 */
	for (int i = 0; i < ARRAY_SIZE(contexts); i++) {
		struct quic_endpoint *endp, *tmp;

		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&contexts[i].endpoints, endp, tmp, node) {
			if (endp == ep) {
				return true;
			}
		}
	}

	return false;
}

/*
 * Drop client endpoints left behind when a connection context was closed
 * without unlinking the endpoint (e.g. setsockopt failed before the endpoint
 * was attached to the context list).
 */
ZTESTABLE_STATIC void quic_release_orphan_client_endpoints(const struct net_sockaddr *remote_addr)
{
	struct quic_endpoint *orphans[CONFIG_QUIC_MAX_ENDPOINTS] = { 0 };
	int orphan_count = 0;

	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ARRAY_FOR_EACH(endpoints, i) {
		struct quic_endpoint *ep = endpoints[i];
		struct quic_endpoint *matched;

		/* An endpoint that a context has let go of is not an orphan,
		 * even when it is on no context: the references it still has
		 * belong to whoever is using it, for example the receive path
		 * in the middle of a packet, and they drop them themselves.
		 */
		if (ep == NULL || atomic_get(&ep->refcount) == 0 || ep->is_server ||
		    ep->sock < 0 || ep->list_ref_dropped) {
			continue;
		}

		matched = find_endpoint(remote_addr, NULL, NULL, 0, NULL, 0);
		if (matched != ep) {
			continue;
		}

		if (quic_endpoint_on_context_list(ep)) {
			continue;
		}

		ep->list_ref_dropped = true;
		orphans[orphan_count++] = ep;
	}

	k_mutex_unlock(&endpoints_lock);
	k_mutex_unlock(&contexts_lock);

	/* Drop the reference that was meant for the endpoint list, and only
	 * that one. Dropping every reference would free the endpoint under
	 * anyone still using it.
	 */
	for (int i = 0; i < orphan_count; i++) {
		quic_endpoint_unref(orphans[i]);
	}
}

#include "quic_tls.c"
#include "quic_socket.c"
#include "quic_packet.c"

/* Skip a number of variable-length integers, false when the payload ends
 * before the last of them
 */
static bool quic_skip_varints(const uint8_t *payload, size_t len, size_t *pos, uint64_t count)
{
	uint64_t value;
	int ret;

	for (uint64_t i = 0; i < count; i++) {
		ret = quic_get_len(&payload[*pos], len - *pos, &value);
		if (ret < 0) {
			return false;
		}

		*pos += ret;
	}

	return true;
}

/* Whether the payload of an Initial or a Handshake packet asks for an
 * acknowledgment, which every frame but PADDING, ACK and CONNECTION_CLOSE
 * does (RFC 9000 ch. 13.2.1). A payload that cannot be read asks for none,
 * the frame handling deals with it.
 */
ZTESTABLE_STATIC bool quic_handshake_payload_is_ack_eliciting(const uint8_t *payload, size_t len)
{
	size_t pos = 0;

	while (pos < len) {
		uint8_t type = payload[pos++];
		uint64_t range_count;
		uint64_t fields;
		int ret;

		if (type == QUIC_FRAME_TYPE_PADDING) {
			continue;
		}

		if (type != QUIC_FRAME_TYPE_ACK && type != QUIC_FRAME_TYPE_ACK_ECN) {
			return type != QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT &&
			       type != QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION;
		}

		/* Skip the ACK frame (ch. 19.3): the largest acknowledged and
		 * the delay, then the range count.
		 */
		if (!quic_skip_varints(payload, len, &pos, 2)) {
			return false;
		}

		ret = quic_get_len(&payload[pos], len - pos, &range_count);
		if (ret < 0) {
			return false;
		}

		pos += ret;

		/* Each further range takes two bytes at least */
		if (range_count > len / 2) {
			return false;
		}

		/* The first range, a gap and a length for each further range,
		 * and three ECN counts.
		 */
		fields = 1 + 2 * range_count;
		if (type == QUIC_FRAME_TYPE_ACK_ECN) {
			fields += 3;
		}

		if (!quic_skip_varints(payload, len, &pos, fields)) {
			return false;
		}
	}

	return false;
}

/* RFC 9000 ch. 13.2.1: an Initial or a Handshake packet that asks for an
 * acknowledgment gets it at once. A peer may wait for it: a server that
 * sent three times what it received goes on with the handshake only once
 * it hears from the client again (ch. 8.1).
 *
 * The acknowledgment is noted before the frames of the packet are handled,
 * so that what they make us send at that level carries it, as the
 * ServerHello does for the packet with the ClientHello: no packet of its
 * own is spent on it then, which counts for a server that may send only so
 * much to an address it has not validated yet.
 */
static void quic_handshake_ack_arm(struct quic_endpoint *ep, enum quic_secret_level level,
				   const uint8_t *payload, size_t payload_len,
				   uint64_t pkt_num)
{
	if (!quic_handshake_payload_is_ack_eliciting(payload, payload_len)) {
		return;
	}

	k_mutex_lock(&ep->send_lock, K_FOREVER);
	ep->handshake_ack[level].pkt_num = pkt_num;
	ep->handshake_ack[level].pending = true;
	k_mutex_unlock(&ep->send_lock);
}

/* The frames of the packet are handled (RFC 9000 ch. 13.1). An
 * acknowledgment that nothing has carried yet is sent on its own, unless
 * the packet was not accepted or the keys of the level are gone, in which
 * case the peer has no use for it.
 */
static void quic_handshake_ack_finish(struct quic_endpoint *ep, enum quic_secret_level level,
				      bool handled)
{
	const struct quic_crypto_context *crypto = level == QUIC_SECRET_LEVEL_INITIAL ?
						   &ep->crypto.initial : &ep->crypto.handshake;
	uint64_t pkt_num;
	bool pending;
	int ret;

	k_mutex_lock(&ep->send_lock, K_FOREVER);
	pending = ep->handshake_ack[level].pending;
	pkt_num = ep->handshake_ack[level].pkt_num;
	ep->handshake_ack[level].pending = false;
	k_mutex_unlock(&ep->send_lock);

	if (!pending || !handled || crypto->discarded) {
		return;
	}

	ret = quic_send_ack(ep, level, pkt_num);
	if (ret < 0) {
		NET_DBG("[EP:%p/%d] Failed to acknowledge packet %" PRIu64 " at level %d (%d)",
			ep, quic_get_by_ep(ep), pkt_num, level, ret);
	}
}

/*
 * Wrapper for Initial packets
 */
static int handle_initial_packet(struct quic_endpoint *ep,
				 const uint8_t *payload,
				 size_t payload_len,
				 size_t packet_len,
				 uint64_t pkt_num)
{
	int ret;

	quic_handshake_ack_arm(ep, QUIC_SECRET_LEVEL_INITIAL, payload, payload_len, pkt_num);

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_INITIAL,
					 payload, payload_len, packet_len, NULL);
	if (ret >= 0) {
		QUIC_EP_STAT_INC(ep, handshake_init_rx);
	} else {
		QUIC_EP_STAT_INC(ep, invalid_handshake);
		QUIC_EP_STAT_INC(ep, drop_rx);
	}

	quic_handshake_ack_finish(ep, QUIC_SECRET_LEVEL_INITIAL, ret == 0);

	return ret;
}

/*
 * Wrapper for Handshake packets
 */
static int handle_handshake_packet(struct quic_endpoint *ep,
				   const uint8_t *payload,
				   size_t payload_len,
				   size_t packet_len,
				   uint64_t pkt_num)
{
	int ret;

	quic_handshake_ack_arm(ep, QUIC_SECRET_LEVEL_HANDSHAKE, payload, payload_len, pkt_num);

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_HANDSHAKE,
					 payload, payload_len, packet_len, NULL);
	if (ret >= 0) {
		QUIC_EP_STAT_INC(ep, handshake_resp_rx);
	} else {
		QUIC_EP_STAT_INC(ep, invalid_handshake);
		QUIC_EP_STAT_INC(ep, drop_rx);
	}

	quic_handshake_ack_finish(ep, QUIC_SECRET_LEVEL_HANDSHAKE, ret == 0);

	return ret;
}

static int handle_0rtt_packet(struct quic_endpoint *ep,
			      const uint8_t *payload,
			      size_t payload_len,
			      size_t packet_len)
{
	int ret;

	if (!IS_ENABLED(CONFIG_QUIC_0RTT)) {
		NET_DBG("[EP:%p/%d] Dropping 0-RTT packet while support is disabled",
			ep, quic_get_by_ep(ep));
		return 0;
	}

	if (ep->is_server && !ep->crypto.tls.early_data_accepted) {
		NET_DBG("[EP:%p/%d] Ignoring 0-RTT packet before acceptance", ep,
			quic_get_by_ep(ep));
		return 0;
	}

	ret = handle_crypto_level_packet(ep, QUIC_SECRET_LEVEL_EARLY,
					 payload, payload_len, packet_len, NULL);
	if (ret >= 0) {
		QUIC_EP_STAT_INC(ep, valid_rx);
	} else {
		QUIC_EP_STAT_INC(ep, invalid_packet);
		QUIC_EP_STAT_INC(ep, drop_rx);
	}

	return ret;
}

ZTESTABLE_STATIC bool quic_early_data_is_armed(const struct quic_endpoint *ep)
{
	const struct quic_tls_context *tls;

	if (!IS_ENABLED(CONFIG_QUIC_0RTT) || ep == NULL || ep->is_server ||
	    ep->handshake.completed) {
		return false;
	}

	tls = &ep->crypto.tls;

	if (!tls->is_initialized || !tls->session_state_valid ||
	    !tls->early_data_offered ||
	    tls->early_data_rejected ||
	    tls->session_state.max_early_data_size == 0U) {
		return false;
	}

	return ep->crypto.early.initialized;
}

ZTESTABLE_STATIC int quic_mark_rejected_early_data(struct quic_endpoint *ep)
{
	struct quic_stream *stream;
	int pn_space = level_to_pn_space(QUIC_SECRET_LEVEL_EARLY);

	if (!IS_ENABLED(CONFIG_QUIC_0RTT)) {
		return 0;
	}

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);

	for (int i = 0; i < CONFIG_QUIC_SENT_PKT_HISTORY_SIZE; i++) {
		struct quic_sent_pkt_info *info = &ep->recovery.sent_pkts[pn_space][i];

		if (info->level != QUIC_SECRET_LEVEL_EARLY) {
			continue;
		}

		if (info->in_flight) {
			ep->recovery.bytes_in_flight -= info->sent_bytes;
			info->in_flight = false;
		}

		if (!info->has_stream_frame || !info->stream_fin) {
			continue;
		}

		stream = quic_find_stream_by_id(ep, info->stream_id);
		if (stream != NULL) {
			stream->replay_fin_pending = true;
			quic_stream_unref_deferred(stream);
		}
	}

	quic_reset_pto_timer_locked(ep);
	k_mutex_unlock(&ep->recovery.lock);

	return 0;
}

ZTESTABLE_STATIC enum quic_secret_level quic_stream_send_level(const struct quic_endpoint *ep)
{
	return quic_early_data_is_armed(ep) ? QUIC_SECRET_LEVEL_EARLY :
					      QUIC_SECRET_LEVEL_APPLICATION;
}

/*
 * Derive application traffic secrets after handshake completes
 */
static int derive_application_secrets(struct quic_tls_context *ctx)
{
	uint8_t zero_ikm[QUIC_HASH_MAX_LEN] = {0};
	uint8_t derived[QUIC_HASH_MAX_LEN];
	uint8_t empty_hash[QUIC_HASH_MAX_LEN];
	size_t empty_hash_len;
	psa_status_t status;
	int ret;

	/* Get hash of empty string */
	status = psa_hash_compute(ctx->ks.hash_alg, NULL, 0,
				  empty_hash, sizeof(empty_hash), &empty_hash_len);
	if (status != PSA_SUCCESS) {
		return -EIO;
	}

	/* derived_secret = Derive-Secret(handshake_secret, "derived", "") */
	ret = quic_hkdf_expand_label_ex(ctx->ks.hash_alg,
					ctx->ks.handshake_secret, ctx->ks.hash_len,
					(const uint8_t *)TLS13_LABEL_DERIVED,
					strlen(TLS13_LABEL_DERIVED),
					empty_hash, empty_hash_len,
					derived, ctx->ks.hash_len);
	if (ret != 0) {
		return ret;
	}

	/* Master Secret = HKDF-Extract(derived_secret, 0) */
	ret = quic_hkdf_extract_ex(ctx->ks.hash_alg,
				   derived, ctx->ks.hash_len,
				   zero_ikm, ctx->ks.hash_len,
				   ctx->ks.master_secret, ctx->ks.hash_len);
	if (ret != 0) {
		return ret;
	}

	/* Derive client/server application traffic secrets
	 * Per RFC 8446 Section 7.1, application traffic secrets use the
	 * transcript hash up to and including Server Finished (not Client Finished).
	 * The server_finished_transcript was saved after sending Server Finished.
	 */
	if (ctx->ks.server_finished_transcript_len == 0) {
		NET_ERR("Server Finished transcript not saved");
		return -EINVAL;
	}

	ret = quic_derive_secret_ex(ctx, ctx->ks.master_secret,
				    TLS13_LABEL_C_AP_TRAFFIC,
				    ctx->ks.server_finished_transcript,
				    ctx->ks.server_finished_transcript_len,
				    ctx->ks.client_ap_traffic_secret);
	if (ret != 0) {
		return ret;
	}

	ret = quic_derive_secret_ex(ctx, ctx->ks.master_secret,
				    TLS13_LABEL_S_AP_TRAFFIC,
				    ctx->ks.server_finished_transcript,
				    ctx->ks.server_finished_transcript_len,
				    ctx->ks.server_ap_traffic_secret);
	if (ret != 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_HEXDUMP_DBG(ctx->ks.client_ap_traffic_secret, ctx->ks.hash_len,
				"Client app traffic secret:");
		NET_HEXDUMP_DBG(ctx->ks.server_ap_traffic_secret, ctx->ks.hash_len,
				"Server app traffic secret:");
	}

	/* Notify QUIC layer of new secrets. Without the keys the connection
	 * cannot be used, so a failure here must end the handshake.
	 */
	if (ctx->secret_cb != NULL) {
		if (ctx->ep->is_server) {
			ret = ctx->secret_cb(ctx->user_data, QUIC_SECRET_LEVEL_APPLICATION,
					     ctx->ks.client_ap_traffic_secret,
					     ctx->ks.server_ap_traffic_secret,
					     ctx->ks.hash_len);
		} else {
			ret = ctx->secret_cb(ctx->user_data, QUIC_SECRET_LEVEL_APPLICATION,
					     ctx->ks.server_ap_traffic_secret,
					     ctx->ks.client_ap_traffic_secret,
					     ctx->ks.hash_len);
		}

		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int quic_send_handshake_done(struct quic_endpoint *ep)
{
	uint8_t frame[1];

	/* HANDSHAKE_DONE frame is just the frame type, no payload */
	frame[0] = QUIC_FRAME_TYPE_HANDSHAKE_DONE;

	/* Send at Application level (1-RTT / short header) */
	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, 1);
}

static int quic_send_new_token(struct quic_endpoint *ep)
{
	uint8_t token[CONFIG_QUIC_TOKEN_MAX_LEN];
	uint8_t frame[1 + 8 + CONFIG_QUIC_TOKEN_MAX_LEN];
	size_t token_len;
	size_t pos = 0U;
	int ret;

	ret = quic_build_address_token(QUIC_TOKEN_NEW,
				       net_sad(&ep->remote_addr),
				       NULL, 0,
				       token, sizeof(token), &token_len);
	if (ret != 0) {
		return ret;
	}

	frame[pos++] = QUIC_FRAME_TYPE_NEW_TOKEN;
	ret = quic_put_len(&frame[pos], sizeof(frame) - pos, token_len);
	if (ret != 0) {
		return ret;
	}

	pos += quic_get_varint_size(token_len);
	memcpy(&frame[pos], token, token_len);
	pos += token_len;

	return quic_send_packet(ep, QUIC_SECRET_LEVEL_APPLICATION, frame, pos);
}

/* Build a CONNECTION_CLOSE frame (RFC 9000 ch. 19.19), returns its length */
ZTESTABLE_STATIC int quic_build_connection_close(uint8_t *frame, size_t frame_len,
						 uint8_t type, uint64_t error_code,
						 uint64_t frame_type, const char *reason)
{
	size_t pos = 0;
	size_t reason_len = reason != NULL ? strlen(reason) : 0;
	int n;

	if (frame_len < 1) {
		return -EINVAL;
	}

	frame[pos++] = type;

	/* Error Code */
	n = quic_put_varint(&frame[pos], frame_len - pos, error_code);
	if (n <= 0) {
		return n < 0 ? n : -EINVAL;
	}
	pos += n;

	/* Frame Type that triggered a transport error (0 = unknown/not
	 * applicable), not part of an application close.
	 */
	if (type == QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT) {
		n = quic_put_varint(&frame[pos], frame_len - pos, frame_type);
		if (n <= 0) {
			return n < 0 ? n : -EINVAL;
		}
		pos += n;
	}

	/* Reason Phrase Length */
	n = quic_put_varint(&frame[pos], frame_len - pos, reason_len);
	if (n <= 0) {
		return n < 0 ? n : -EINVAL;
	}
	pos += n;

	/* Reason Phrase */
	if (reason_len > 0 && pos + reason_len <= frame_len) {
		memcpy(&frame[pos], reason, reason_len);
		pos += reason_len;
	}

	return pos;
}

/* RFC 9000 ch. 10.2.3: an application close is not sent in Initial or
 * Handshake packets, where it would reveal application state. Before the
 * application keys are in use it becomes a transport close with
 * APPLICATION_ERROR and no reason phrase.
 */
ZTESTABLE_STATIC void quic_close_frame_at_level(enum quic_secret_level level, uint8_t *type,
						uint64_t *error_code, uint64_t *frame_type,
						const char **reason)
{
	if (*type == QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION &&
	    level != QUIC_SECRET_LEVEL_APPLICATION) {
		*type = QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT;
		*error_code = QUIC_ERROR_APPLICATION_ERROR;
		*frame_type = 0;
		*reason = NULL;
	}
}

/*
 * The packet protection levels to send a CONNECTION_CLOSE frame at, highest
 * first. RFC 9000 ch. 10.2.3: "After the handshake is confirmed ..., an
 * endpoint MUST send any CONNECTION_CLOSE frames in a 1-RTT packet." Before
 * that the peer might not have the keys of the highest level yet: "an
 * endpoint SHOULD send a CONNECTION_CLOSE frame in both Handshake and 1-RTT
 * packets. A server SHOULD also send a CONNECTION_CLOSE frame in an Initial
 * packet." Keys that were discarded are no longer initialized, which leaves
 * out their level: a client discards its Initial keys when it first sends a
 * Handshake packet (RFC 9001 ch. 4.9.1).
 */
ZTESTABLE_STATIC size_t quic_close_levels(const struct quic_endpoint *ep,
					  enum quic_secret_level levels[QUIC_CLOSE_LEVELS_MAX])
{
	size_t count = 0;

	if (ep->crypto.application.initialized) {
		levels[count++] = QUIC_SECRET_LEVEL_APPLICATION;

		if (ep->handshake_confirmed) {
			return count;
		}
	}

	if (ep->crypto.handshake.initialized) {
		levels[count++] = QUIC_SECRET_LEVEL_HANDSHAKE;
	}

	if (ep->crypto.initial.initialized) {
		levels[count++] = QUIC_SECRET_LEVEL_INITIAL;
	}

	return count;
}

/**
 * Send CONNECTION_CLOSE frame to peer
 *
 * Per RFC 9000, CONNECTION_CLOSE frame format:
 * - Frame Type (0x1c for transport error, 0x1d for application error)
 * - Error Code (varint)
 * - Frame Type (varint, only for 0x1c, the frame that triggered the error)
 * - Reason Phrase Length (varint)
 * - Reason Phrase (bytes)
 *
 * For TLS alerts, use error code 0x100 + TLS_alert_code (RFC 9001 Section 4.8)
 */
ZTESTABLE_STATIC int quic_endpoint_send_close(struct quic_endpoint *ep,
					      uint8_t type,
					      uint64_t error_code,
					      uint64_t frame_type,
					      const char *reason)
{
	enum quic_secret_level levels[QUIC_CLOSE_LEVELS_MAX];
	uint8_t frame[128];
	size_t count;
	int ret = 0;

	/* RFC 9000 ch. 10.2.2: a connection the peer closed is draining, and
	 * a close of ours is not sent to it any more.
	 */
	if (ep->draining) {
		quic_recovery_begin_shutdown(ep);
		return 0;
	}

	count = quic_close_levels(ep, levels);
	if (count == 0) {
		NET_DBG("[EP:%p/%d] Skipping CONNECTION_CLOSE without crypto context",
			ep, quic_get_by_ep(ep));
		return 0;
	}

	/* Cancel any PTO work to avoid unnecessary retransmissions after
	 * connection close.
	 */
	quic_recovery_begin_shutdown(ep);

	/* The highest level comes first, and its result is the one returned */
	for (size_t i = 0; i < count; i++) {
		uint8_t level_type = type;
		uint64_t level_error_code = error_code;
		uint64_t level_frame_type = frame_type;
		const char *level_reason = reason;
		int len;
		int err;

		/* A client discards its Initial keys when it first sends a
		 * Handshake packet (RFC 9001 ch. 4.9.1), which can be the close
		 * just sent at the Handshake level.
		 */
		if (levels[i] == QUIC_SECRET_LEVEL_INITIAL && ep->crypto.initial.discarded) {
			continue;
		}

		quic_close_frame_at_level(levels[i], &level_type, &level_error_code,
					  &level_frame_type, &level_reason);

		len = quic_build_connection_close(frame, sizeof(frame), level_type,
						  level_error_code, level_frame_type,
						  level_reason);
		if (len < 0) {
			err = len;
		} else {
			NET_DBG("[EP:%p/%d] Sending CONNECTION_CLOSE (0x%02x) at level %d: "
				"error=0x%" PRIx64 ", reason=%s",
				ep, quic_get_by_ep(ep), level_type, levels[i], level_error_code,
				level_reason != NULL ? level_reason : "(none)");

			err = quic_send_packet(ep, levels[i], frame, len);
		}

		if (i == 0) {
			ret = err;
		}
	}

	return ret;
}

static int quic_endpoint_send_transport_close(struct quic_endpoint *ep,
					      uint64_t error_code,
					      uint64_t frame_type,
					      const char *reason)
{
	return quic_endpoint_send_close(ep, QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT,
					error_code, frame_type, reason);
}

static int quic_endpoint_send_application_close(struct quic_endpoint *ep,
						uint64_t error_code,
						const char *reason)
{
	return quic_endpoint_send_close(ep, QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION,
					error_code, 0, reason);
}

static int quic_endpoint_send_connection_close(struct quic_endpoint *ep,
					       uint64_t error_code,
					       const char *reason)
{
	return quic_endpoint_send_transport_close(ep, error_code, 0, reason);
}

#define QUIC_CHECK_RESUMED_TP_GE(field)							\
	do {										\
		if (ret == 0 && ep->peer_params.field < remembered->field) {		\
			NET_ERR("[EP:%p/%d] Resumed transport parameter " #field	\
				" shrank from %" PRIu64 " to %" PRIu64,			\
				ep, quic_get_by_ep(ep), remembered->field,		\
				ep->peer_params.field);					\
			ret = -EPROTO;							\
		}									\
	} while (false)

static int quic_validate_resumed_transport_params(struct quic_endpoint *ep)
{
	const struct quic_tls_context *tls = &ep->crypto.tls;
	const struct quic_session_transport_params *remembered =
		&tls->session_state.transport_params;
	int ret = 0;

	if (ep->is_server || !tls->session_state_valid || !remembered->valid ||
	    !tls->early_data_accepted) {
		goto out;
	}

	QUIC_CHECK_RESUMED_TP_GE(initial_max_data);
	QUIC_CHECK_RESUMED_TP_GE(initial_max_stream_data_bidi_local);
	QUIC_CHECK_RESUMED_TP_GE(initial_max_stream_data_bidi_remote);
	QUIC_CHECK_RESUMED_TP_GE(initial_max_stream_data_uni);
	QUIC_CHECK_RESUMED_TP_GE(initial_max_streams_bidi);
	QUIC_CHECK_RESUMED_TP_GE(initial_max_streams_uni);

#undef QUIC_CHECK_RESUMED_TP_GE

out:
	return ret;
}

/* Parse peer's transport parameters and initialize flow control */
ZTESTABLE_STATIC int parse_peer_transport_params(struct quic_endpoint *ep)
{
	struct quic_tls_context *tls = &ep->crypto.tls;
	uint8_t params[256];
	size_t params_len = sizeof(params);
	size_t pos = 0;
	bool saw_original_dcid = false;
	bool saw_initial_scid = false;
	bool saw_retry_scid = false;
	int ret;

	if (!tls->is_initialized) {
		return -EINVAL;
	}

	ret = quic_tls_get_peer_transport_params(tls, params, &params_len);
	if (ret != 0) {
		NET_DBG("[EP:%p/%d] No peer transport params available",
			ep, quic_get_by_ep(ep));
		return ret;
	}

	NET_DBG("[EP:%p/%d] Parsing peer transport params, len=%zu",
		ep, quic_get_by_ep(ep), params_len);

	/* Parse transport parameters (varint ID, varint len, value) */
	while (pos < params_len) {
		uint64_t param_id, param_len, value;
		int id_len, len_len, val_len;

		id_len = quic_get_len(&params[pos], params_len - pos, &param_id);
		if (id_len <= 0) {
			break;
		}
		pos += id_len;

		len_len = quic_get_len(&params[pos], params_len - pos, &param_len);
		if (len_len <= 0) {
			break;
		}
		pos += len_len;

		if (pos + param_len > params_len) {
			NET_ERR("[EP:%p/%d] Transport param extends beyond buffer",
				ep, quic_get_by_ep(ep));
			break;
		}

		/* Parse value as varint for most parameters */
		if (param_len > 0) {
			val_len = quic_get_len(&params[pos], param_len, &value);
			if (val_len <= 0) {
				value = 0;
			}
		} else {
			value = 0;
		}

		/* RFC 9000 ch. 4.6: a stream limit above 2^60 closes the
		 * connection with TRANSPORT_PARAMETER_ERROR
		 */
		if ((param_id == QUIC_INITIAL_MAX_STREAMS_BIDI ||
		     param_id == QUIC_INITIAL_MAX_STREAMS_UNI) &&
		    value > QUIC_MAX_STREAMS_LIMIT) {
			NET_ERR("[EP:%p/%d] Stream limit %" PRIu64 " too large",
				ep, quic_get_by_ep(ep), value);
			return -EINVAL;
		}

		switch (param_id) {
		case QUIC_ORIGINAL_DESTINATION_CONNECTION_ID:
			saw_original_dcid = true;
			if (!ep->is_server &&
			    (param_len != ep->token.client_initial_dcid_len ||
			     memcmp(&params[pos], ep->token.client_initial_dcid, param_len) != 0)) {
				NET_ERR("[EP:%p/%d] Invalid original_destination_connection_id",
					ep, quic_get_by_ep(ep));
				return -EINVAL;
			}
			break;
		case QUIC_INITIAL_SOURCE_CONNECTION_ID:
			saw_initial_scid = true;
			if (!ep->is_server &&
			    (param_len != ep->peer_cid_len ||
			     memcmp(&params[pos], ep->peer_cid, param_len) != 0)) {
				NET_ERR("[EP:%p/%d] Invalid initial_source_connection_id",
					ep, quic_get_by_ep(ep));
				return -EINVAL;
			}
			break;
		case QUIC_RETRY_SOURCE_CONNECTION_ID:
			saw_retry_scid = true;
			if (!ep->is_server &&
			    (!ep->token.retry_seen ||
			     param_len != ep->token.retry_source_cid_len ||
			     memcmp(&params[pos], ep->token.retry_source_cid, param_len) != 0)) {
				NET_ERR("[EP:%p/%d] Invalid retry_source_connection_id",
					ep, quic_get_by_ep(ep));
				return -EINVAL;
			}
			break;
		case QUIC_INITIAL_MAX_DATA:
			ep->peer_params.initial_max_data = value;
			ep->tx_fc.max_data = value;
			NET_DBG("  initial_max_data: %" PRIu64, value);
			break;
		case QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL:
			ep->peer_params.initial_max_stream_data_bidi_local = value;
			NET_DBG("  initial_max_stream_data_bidi_local: %" PRIu64, value);
			break;
		case QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE:
			ep->peer_params.initial_max_stream_data_bidi_remote = value;
			NET_DBG("  initial_max_stream_data_bidi_remote: %" PRIu64, value);
			break;
		case QUIC_INITIAL_MAX_STREAM_DATA_UNI:
			ep->peer_params.initial_max_stream_data_uni = value;
			NET_DBG("  initial_max_stream_data_uni: %" PRIu64, value);
			break;
		case QUIC_INITIAL_MAX_STREAMS_BIDI:
			ep->peer_params.initial_max_streams_bidi = value;
			ep->peer_params.max_streams_bidi = value;
			NET_DBG("  initial_max_streams_bidi: %" PRIu64, value);
			break;
		case QUIC_INITIAL_MAX_STREAMS_UNI:
			ep->peer_params.initial_max_streams_uni = value;
			ep->peer_params.max_streams_uni = value;
			NET_DBG("  initial_max_streams_uni: %" PRIu64, value);
			break;
		case QUIC_MAX_IDLE_TIMEOUT:
			ep->peer_params.max_idle_timeout = value;
			NET_DBG("  max_idle_timeout: %" PRIu64 " ms", value);
			break;
		case QUIC_MAX_UDP_PAYLOAD_SIZE:
			if (value >= 1200) {
				ep->peer_params.max_udp_payload_size =
					quic_clamp_udp_payload_size(value);
			}
			NET_DBG("  max_udp_payload_size: %" PRIu64 " (peer cap %u)",
				value, ep->peer_params.max_udp_payload_size);
			break;
		default:
			NET_DBG("  param 0x%02" PRIx64 ": %" PRIu64 " (len=%" PRIu64 ")",
				param_id, value, param_len);
			break;
		}

		pos += param_len;
	}

	if (!ep->is_server) {
		if (!saw_original_dcid || !saw_initial_scid ||
		    (ep->token.retry_seen && !saw_retry_scid) ||
		    (!ep->token.retry_seen && saw_retry_scid)) {
			NET_ERR("[EP:%p/%d] Missing or unexpected QUIC connection ID "
				"transport parameter",
				ep, quic_get_by_ep(ep));
			return -EINVAL;
		}
	}

	ret = quic_validate_resumed_transport_params(ep);
	if (ret != 0) {
		return ret;
	}

	ep->peer_params.parsed = true;

	k_mutex_lock(&ep->recovery.lock, K_FOREVER);
	quic_dplpmtud_update_limit_locked(ep);
	k_mutex_unlock(&ep->recovery.lock);

	return 0;
}

/**
 * Called server-side when a child endpoint completes the handshake.
 * Creates a new quic_context for the connection, migrates the endpoint
 * into it, and enqueues it in the listening context's pending.accept_q.
 */
ZTESTABLE_STATIC void quic_connection_accept_enqueue(struct quic_endpoint *child_ep)
{
	struct quic_context *listen_ctx;
	struct quic_context *child_ctx;
	struct quic_stream *stream, *tmp;
	struct quic_stream *queued_streams[ARRAY_SIZE(streams)];
	size_t queued_stream_count = 0U;
	size_t migrated = 0U;

	/* Only server child endpoints should be enqueued */
	if (!child_ep->is_server || child_ep->parent == NULL) {
		return;
	}

	/* Find the listening context via the parent (listening) endpoint, and
	 * hold it until the connection has been handed over: closing the
	 * listening socket at the same time could release it otherwise.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);

	listen_ctx = quic_find_context(child_ep->parent);
	if (listen_ctx != NULL && !quic_context_ref_unless_zero(listen_ctx)) {
		listen_ctx = NULL;
	}

	k_mutex_unlock(&contexts_lock);

	if (listen_ctx == NULL) {
		NET_ERR("[EP:%p/%d] Cannot find listening context for parent ep %d [%p]",
			child_ep, quic_get_by_ep(child_ep),
			quic_get_by_ep(child_ep->parent), child_ep->parent);
		return;
	}

	/* Allocate a fresh context that represents this single connection */
	child_ctx = quic_get();
	if (child_ctx == NULL) {
		NET_ERR("[EP:%p/%d] Cannot allocate context for accepted connection",
			child_ep, quic_get_by_ep(child_ep));
		quic_context_unref(listen_ctx);
		return;
	}

	child_ctx->listen = NULL;
	memset(child_ctx->stream_id_counter, 0, sizeof(child_ctx->stream_id_counter));
	child_ctx->id = connection_ids++;
	child_ctx->is_listening = false;

	/* Migrate the child endpoint from the listening context to the new one.
	 * streams_lock is taken as well: a stream whose last reference is
	 * dropped meanwhile reads its context and leaves it under that lock,
	 * so it either leaves the listening context first and is not moved,
	 * or is moved first and then leaves the connection context.
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&endpoints_lock, K_FOREVER);
	k_mutex_lock(&streams_lock, K_FOREVER);

	/* A listening socket that is closed accepts nothing any more. The
	 * endpoint stays on the listening context and is closed with it.
	 * The close sets accept_closed and takes the connections still
	 * waiting for accept under contexts_lock, and the connection is
	 * queued under the same lock below, so a connection is either not
	 * handed over or taken by the close.
	 */
	if (listen_ctx->accept_closed) {
		k_mutex_unlock(&streams_lock);
		k_mutex_unlock(&endpoints_lock);
		k_mutex_unlock(&contexts_lock);

		NET_DBG("[EP:%p/%d] Listening socket closed, connection not accepted",
			child_ep, quic_get_by_ep(child_ep));

		quic_context_unref(child_ctx);
		quic_context_unref(listen_ctx);
		return;
	}

	sys_slist_find_and_remove(&listen_ctx->endpoints, &child_ep->node);
	sys_slist_prepend(&child_ctx->endpoints, &child_ep->node);

	/* Migrate any pending streams to the new context as well. This can happen
	 * if peer streams arrive before the accepted child socket is created.
	 * Keep the original FIFO arrival order when those streams are later
	 * delivered via accept(), so control streams are not reordered behind
	 * request streams.
	 *
	 * Do NOT pre-allocate file descriptors here.  fd allocation is the
	 * exclusive responsibility of quic_stream_accept(); doing it here
	 * would cause a double-allocation (and fd leak) when quic_stream_accept()
	 * subsequently allocates another fd for the same stream.
	 */
	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&listen_ctx->streams, stream, tmp, node) {
		if (stream->conn != listen_ctx || stream->ep != child_ep) {
			continue;
		}

		NET_DBG("[EP:%p/%d] Migrating stream %p/%d from CO:%p/%d to new CO:%p/%d",
			child_ep, quic_get_by_ep(child_ep),
			stream, quic_get_by_stream(stream),
			listen_ctx, quic_get_by_conn(listen_ctx),
			child_ctx, quic_get_by_conn(child_ctx));

		sys_slist_find_and_remove(&listen_ctx->streams, &stream->node);
		sys_slist_prepend(&child_ctx->streams, &stream->node);

		/* The stream holds a reference to its context */
		quic_context_ref(child_ctx);
		migrated++;

		stream->conn = child_ctx;
		stream->ep = child_ep;
	}

	while (queued_stream_count < ARRAY_SIZE(queued_streams)) {
		stream = k_fifo_get(&listen_ctx->incoming.stream_q, K_NO_WAIT);
		if (stream == NULL) {
			break;
		}

		queued_streams[queued_stream_count++] = stream;
	}

	k_sem_reset(&listen_ctx->incoming.stream_sem);

	for (size_t i = 0U; i < queued_stream_count; i++) {
		stream = queued_streams[i];

		if (stream->ep == child_ep) {
			if (stream->conn == listen_ctx) {
				sys_slist_find_and_remove(&listen_ctx->streams, &stream->node);
				sys_slist_prepend(&child_ctx->streams, &stream->node);

				quic_context_ref(child_ctx);
				migrated++;

				stream->conn = child_ctx;
				stream->ep = child_ep;
			}

			k_fifo_put(&child_ctx->incoming.stream_q, stream);
			k_sem_give(&child_ctx->incoming.stream_sem);
		} else {
			k_fifo_put(&listen_ctx->incoming.stream_q, stream);
			k_sem_give(&listen_ctx->incoming.stream_sem);
		}
	}

	quic_stats_merge_endpoint(child_ctx, child_ep);
#if defined(CONFIG_NET_STATISTICS_QUIC)
	quic_stats_set_context_metadata(child_ctx, child_ep);
#endif /* CONFIG_NET_STATISTICS_QUIC */

	NET_DBG("[EP:%p/%d] Enqueueing accept CO:%p/%d to CO:%p/%d; parent EP:%p/%d",
		child_ep, quic_get_by_ep(child_ep),
		child_ctx, quic_get_by_conn(child_ctx),
		listen_ctx, quic_get_by_conn(listen_ctx),
		child_ep->parent, quic_get_by_ep(child_ep->parent));

	/* Make the child context reachable to accept() */
	k_fifo_put(&listen_ctx->pending.accept_q, child_ctx);
	k_sem_give(&listen_ctx->pending.accept_sem);

	k_mutex_unlock(&streams_lock);
	k_mutex_unlock(&endpoints_lock);
	k_mutex_unlock(&contexts_lock);

	/* The migrated streams no longer hold the listening context, and the
	 * handover is done
	 */
	while (migrated > 0U) {
		quic_context_unref(listen_ctx);
		migrated--;
	}

	quic_context_unref(listen_ctx);

	k_yield();
}

static int quic_handshake_complete(struct quic_endpoint *ep)
{
	struct quic_tls_context *tls = &ep->crypto.tls;
	int ret;

	if (!tls->is_initialized) {
		return -EINVAL;
	}

	/* Parse peer's transport parameters for flow control */
	ret = parse_peer_transport_params(ep);
	if (ret != 0) {
		NET_WARN("Failed to parse peer transport params: %d", ret);
		(void)quic_endpoint_send_connection_close(ep,
							  QUIC_ERROR_TRANSPORT_PARAMETER_ERROR,
							  "Invalid transport parameters");
		return ret;
	}

	quic_endpoint_negotiate_idle_timeout(ep);

	/* Derive application traffic secrets */
	ret = derive_application_secrets(tls);
	if (ret != 0) {
		NET_ERR("Failed to derive application secrets");
		return ret;
	}

	ret = quic_tls_note_handshake_complete(tls);
	if (ret != 0) {
		NET_ERR("Failed to finalize TLS resumption state");
		return ret;
	}

	/* Send HANDSHAKE_DONE frame (only server sends this). The server
	 * confirms the handshake as soon as it completes (RFC 9001
	 * Section 4.1.2).
	 */
	if (ep->is_server) {
		ep->handshake_confirmed = true;

		ret = quic_send_handshake_done(ep);
		if (ret != 0) {
			NET_ERR("Failed to send HANDSHAKE_DONE");
			return ret;
		}

		ret = quic_send_new_token(ep);
		if (ret != 0) {
			NET_WARN("[EP:%p/%d] Failed to send NEW_TOKEN (%d)",
				 ep, quic_get_by_ep(ep), ret);
		}

		if (tls->issue_session_tickets) {
			ret = quic_tls_send_new_session_ticket(tls);
			if (ret != 0 && ret != -ENOTSUP) {
				NET_WARN("[EP:%p/%d] Failed to send NewSessionTicket (%d)",
					 ep, quic_get_by_ep(ep), ret);
			}
		}
	}

	quic_recovery_discard_pn_space(ep, level_to_pn_space(QUIC_SECRET_LEVEL_INITIAL));
	quic_recovery_discard_pn_space(ep, level_to_pn_space(QUIC_SECRET_LEVEL_HANDSHAKE));

	if (ep->handshake_confirmed) {
		/* RFC 9001 ch. 4.9.2: the server has confirmed the handshake
		 * and has no further use for the Handshake keys. The client
		 * does the same when it receives HANDSHAKE_DONE.
		 */
		quic_endpoint_discard_keys(ep, QUIC_SECRET_LEVEL_HANDSHAKE);
	}

	quic_endpoint_handshake_complete(ep);

	if (IS_ENABLED(CONFIG_QUIC_0RTT) && !ep->is_server &&
	    tls->early_data_rejected) {
		ret = quic_mark_rejected_early_data(ep);
		if (ret != 0) {
			return ret;
		}

		ret = quic_prepare_rejected_early_data_replay(ep);
		if (ret != 0) {
			return ret;
		}

		ret = quic_replay_rejected_early_data(ep);
		if (ret != 0) {
			return ret;
		}
	}

	if (IS_ENABLED(CONFIG_QUIC_0RTT) && ep->crypto.early.initialized) {
		/* RFC 9001 4.9.3: discard 0-RTT keys once the handshake is
		 * complete. The client no longer needs them now that 1-RTT keys
		 * are installed, and the server must not retain them beyond a
		 * short time; any later-reordered 0-RTT packet is dropped and its
		 * data retransmitted under 1-RTT.
		 */
		quic_crypto_context_destroy(&ep->crypto.early);
	}

	(void)quic_dplpmtud_maybe_probe(ep);

	NET_DBG("[EP:%p/%d] QUIC handshake complete", ep, quic_get_by_ep(ep));

	/* For server, this will enqueue the new connection context in the
	 * listening context's accept queue.
	 * For client, this is no-op.
	 */
	quic_connection_accept_enqueue(ep);

	return 0;
}

/* Helper to encode varint in-place */
ZTESTABLE_STATIC int quic_put_varint(uint8_t *buf, size_t buf_len, uint64_t val)
{
	int size = quic_get_varint_size(val);
	int ret;

	if (buf == NULL || buf_len < size) {
		return -EINVAL;
	}

	ret = quic_put_len(buf, buf_len, val);
	if (ret != 0) {
		return ret;
	}

	return size;
}

/*
 * Find an existing stream by ID
 */
static struct quic_context *quic_find_context(struct quic_endpoint *ep)
{
	struct quic_context *ctx = NULL;

	/* Look up stream in connection's stream list */
	k_mutex_lock(&contexts_lock, K_FOREVER);

	/* Find the connection context for this endpoint */
	ARRAY_FOR_EACH(contexts, i) {
		struct quic_endpoint *endp, *tmp;

		if (!quic_context_is_used(&contexts[i])) {
			continue;
		}

		k_mutex_lock(&endpoints_lock, K_FOREVER);

		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&contexts[i].endpoints,
						  endp, tmp, node) {
			if (endp == ep) {
				ctx = &contexts[i];
				break;
			}
		}

		k_mutex_unlock(&endpoints_lock);

		if (ctx != NULL) {
			break;
		}
	}

	k_mutex_unlock(&contexts_lock);

	return ctx;
}

void quic_context_foreach(quic_context_cb_t cb, void *user_data)
{
	k_mutex_lock(&contexts_lock, K_FOREVER);

	/* Find the connection context for this endpoint */
	ARRAY_FOR_EACH(contexts, i) {
		struct quic_context *ctx = &contexts[i];

		if (!quic_context_is_used(ctx)) {
			continue;
		}

		k_mutex_unlock(&contexts_lock);

		cb(ctx, user_data);

		k_mutex_lock(&contexts_lock, K_FOREVER);
	}

	k_mutex_unlock(&contexts_lock);
}

void quic_context_endpoint_foreach(struct quic_context *ctx,
				   quic_endpoint_cb_t cb, void *user_data)
{
	struct quic_endpoint *endp, *tmp;

	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&endpoints_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->endpoints, endp, tmp, node) {
		if (!quic_endpoint_is_used(endp)) {
			continue;
		}

		cb(endp, user_data);
	}

	k_mutex_unlock(&endpoints_lock);
	k_mutex_unlock(&contexts_lock);
}

void quic_context_stream_foreach(struct quic_context *ctx,
				 quic_stream_cb_t cb, void *user_data)
{
	struct quic_stream *stream, *tmp;

	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&streams_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->streams, stream, tmp, node) {
		if (!quic_stream_is_used(stream)) {
			continue;
		}

		cb(stream, user_data);
	}

	k_mutex_unlock(&streams_lock);
	k_mutex_unlock(&contexts_lock);
}

void quic_endpoint_foreach(quic_endpoint_cb_t cb, void *user_data)
{
	k_mutex_lock(&endpoints_lock, K_FOREVER);

	ARRAY_FOR_EACH(endpoints, i) {
		if (endpoints[i] == NULL || atomic_get(&endpoints[i]->refcount) == 0) {
			continue;
		}

		cb(endpoints[i], user_data);
	}

	k_mutex_unlock(&endpoints_lock);
}

void quic_stream_foreach(quic_stream_cb_t cb, void *user_data)
{
	k_mutex_lock(&streams_lock, K_FOREVER);

	ARRAY_FOR_EACH(streams, i) {
		if (!quic_stream_is_used(&streams[i])) {
			continue;
		}

		cb(&streams[i], user_data);
	}

	k_mutex_unlock(&streams_lock);
}

/* Whether stream data ending at the given offset agrees with the final size
 * of the stream (RFC 9000 ch. 4.5). Called with the stream mutex held.
 */
static bool quic_stream_data_fits_final_size(const struct quic_stream *stream,
					     uint64_t end, bool is_fin)
{
	/* The final size cannot be below the data already received */
	if (is_fin && end < stream->highest_offset_received) {
		return false;
	}

	if (!stream->final_size_known) {
		return true;
	}

	/* Once known, the final size cannot change */
	if (is_fin) {
		return end == stream->peer_final_size;
	}

	/* No data lies beyond the final size */
	return end <= stream->peer_final_size;
}

/*
 * Deliver received data to a stream
 */
ZTESTABLE_STATIC int quic_stream_receive_data(struct quic_stream *stream,
					      uint64_t offset,
					      const uint8_t *data,
					      size_t len,
					      bool is_fin)
{
	struct quic_stream_rx_buffer *buf = &stream->rx_buf;
	struct quic_endpoint *ep = stream->ep;
	bool progress = true;
	uint64_t end;
	uint64_t new_bytes = 0;
	size_t available;
	int ret = 0;

	if (len > UINT64_MAX - offset) {
		NET_ERR("[ST:%p/%d] Stream offset overflow: offset=%" PRIu64
			" len=%zu", stream, quic_get_by_stream(stream), offset, len);
		ret = -EPROTO;
		goto connection_error;
	}

	end = offset + len;

	k_mutex_lock(&stream->cond.data_available, K_FOREVER);

	/* Checked before anything is discarded, so that it holds after a
	 * reset too.
	 */
	if (!quic_stream_data_fits_final_size(stream, end, is_fin)) {
		NET_ERR("[ST:%p/%d] Stream data against the final size: "
			"end=%" PRIu64 " received=%" PRIu64 " final=%" PRIu64,
			stream, quic_get_by_stream(stream), end, stream->highest_offset_received,
			stream->final_size_known ? stream->peer_final_size : 0U);
		k_mutex_unlock(&stream->cond.data_available);

		if (ep != NULL && ep->sock >= 0) {
			quic_endpoint_send_connection_close(ep, QUIC_ERROR_FINAL_SIZE_ERROR,
							    "stream data against the final size");
		}

		return -EPROTO;
	}

	/* Kept also when the data of the frame is discarded or held back */
	if (is_fin) {
		stream->peer_final_size = end;
		stream->final_size_known = true;
	}

	/*
	 * If the application shut down the read half (SHUT_RD), discard
	 * incoming data silently. We have already sent STOP_SENDING so the
	 * peer should stop soon; any data in flight before that arrives is
	 * simply dropped here.
	 */
	if (stream->read_closed) {
		NET_DBG("[ST:%p/%d] stream %" PRIu64 ": discarding %zu bytes "
			"(read half closed)", stream, quic_get_by_stream(stream),
			stream->id, len);
		goto unlock;
	}

	if (end > stream->local_max_data) {
		NET_ERR("[ST:%p/%d] Stream data exceeds MAX_STREAM_DATA: "
			"end=%" PRIu64 " limit=%" PRIu64,
			stream, quic_get_by_stream(stream), end, stream->local_max_data);
		ret = -EPROTO;
		goto flow_control_error;
	}

	if (end > stream->highest_offset_received) {
		/*
		 * QUIC receive flow control is based on absolute byte offsets.
		 * MAX_STREAM_DATA limits the maximum stream offset, and MAX_DATA
		 * limits the sum of offsets consumed across streams. Therefore,
		 * when a newly received frame advances the highest offset on this
		 * stream, any gap up to that offset also consumes flow-control
		 * credit. Duplicate data must not be counted twice.
		 */
		new_bytes = end - stream->highest_offset_received;
		if (ep != NULL &&
		    (new_bytes > ep->rx_fc.max_data ||
		     ep->rx_fc.bytes_received > ep->rx_fc.max_data - new_bytes)) {
			NET_ERR("[ST:%p/%d] Stream data exceeds MAX_DATA: "
				"new=%" PRIu64 " conn_used=%" PRIu64
				" conn_limit=%" PRIu64,
				stream, quic_get_by_stream(stream), new_bytes,
				ep->rx_fc.bytes_received, ep->rx_fc.max_data);
			ret = -EPROTO;
			goto flow_control_error;
		}
	}

	/* For now, just log and store if this is in-order data */
	if (offset != buf->read_offset + (buf->tail - buf->head)) {
		uint64_t expected = buf->read_offset + (buf->tail - buf->head);

		if (offset < expected) {
			/* Duplicate, already have this data, silently ignore */
			NET_DBG("[ST:%p/%d] Duplicate data at offset %" PRIu64 ", ignoring",
				stream, quic_get_by_stream(stream), offset);
			goto unlock;
		}

		/* offset > expected: out-of-order, stash it if we have room */
		bool already_stored = false;

		for (int i = 0; i < buf->ooo_count; i++) {
			if (buf->ooo[i].offset == offset) {
				already_stored = true;
				break;
			}
		}

		if (already_stored) {
			NET_DBG("[ST:%p/%d] Duplicate OOO data at offset %" PRIu64,
				stream, quic_get_by_stream(stream), offset);
			ret = -EAGAIN;
			goto unlock;
		}

		if (len > sizeof(buf->ooo[0].data)) {
			NET_ERR("[ST:%p/%d] OOO segment too large: offset=%" PRIu64
				" len=%zu max=%zu",
				stream, quic_get_by_stream(stream), offset, len,
				sizeof(buf->ooo[0].data));
			ret = -EPROTO;
			goto ooo_flow_control_error;
		}

		if (buf->ooo_count >= ARRAY_SIZE(buf->ooo)) {
			NET_ERR("[ST:%p/%d] OOO queue full at offset %" PRIu64
				" (%u slots used)",
				stream, quic_get_by_stream(stream), offset,
				buf->ooo_count);
			ret = -EPROTO;
			goto ooo_flow_control_error;
		}

		{
			struct quic_ooo_segment *seg = &buf->ooo[buf->ooo_count++];

			seg->offset = offset;
			seg->len = (uint16_t)len;
			memcpy(seg->data, data, len);
			stream->highest_offset_received =
				MAX(stream->highest_offset_received, end);
			stream->fc_bytes_received += new_bytes;
			if (ep != NULL) {
				ep->rx_fc.bytes_received += new_bytes;
			}

			NET_DBG("[ST:%p/%d] Stored OOO segment: offset=%" PRIu64
				" len=%zu slots_used=%u",
				stream, quic_get_by_stream(stream), offset, len,
				buf->ooo_count);
		}

		ret = -EAGAIN;
		goto unlock;
	}

	NET_DBG("[ST:%p/%d] Stream %" PRIu64 ": received %zu bytes at offset %" PRIu64 "%s",
		stream, quic_get_by_stream(stream), stream->id, len, offset,
		is_fin ? " (FIN)" : "");

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_HEXDUMP_DBG(data, MIN(len, 64), "Stream data (first 64 bytes):");
	}

	/* Check buffer space */
	available = buf->size - buf->tail;
	if (len > available) {
		/* Attempt to compact the buffer to reclaim space from already-read data */
		if (buf->head > 0) {
			size_t unread = buf->tail - buf->head;

			memmove(buf->data, &buf->data[buf->head], unread);
			buf->tail = unread;
			buf->head = 0;

			/* Recalculate available space */
			available = buf->size - buf->tail;
		}

		/* If it's still full, the peer exceeded our flow control
		 * window which is a protocol violation (RFC 9000, Section 4.1).
		 * We can close the connection now.
		 */
		if (len > available) {
			NET_ERR("[ST:%p/%d] Stream buffer overflow: need %zu, "
				"have %zu (flow control violated)",
				stream, quic_get_by_stream(stream),
				len, available);

			k_mutex_unlock(&stream->cond.data_available);

			if (ep != NULL && ep->sock >= 0) {
				quic_endpoint_send_connection_close(
					ep,
					QUIC_ERROR_FLOW_CONTROL_ERROR,
					"stream data exceeds rx buffer");
			}

			return -EPROTO;
		}
	}

	/* Copy data to buffer */
	memcpy(&buf->data[buf->tail], data, len);
	buf->tail += len;

	/* Update flow control tracking */
	stream->highest_offset_received = MAX(stream->highest_offset_received, end);
	stream->fc_bytes_received += new_bytes;
	if (ep != NULL) {
		ep->rx_fc.bytes_received += new_bytes;
	}

	/* Flow control window updates are sent when the application consumes
	 * data via recv(). This allows proper backpressure, if the app can't
	 * keep up, we don't tell the peer to send more data.
	 */

	/* Replay: keep delivering OOO segments that are now in order */
	while (progress && buf->ooo_count > 0) {
		uint64_t next;
		size_t avail;
		size_t copy;

		progress = false;
		next = buf->read_offset + (buf->tail - buf->head);

		for (int i = 0; i < buf->ooo_count; i++) {
			struct quic_ooo_segment *seg = &buf->ooo[i];

			if (seg->offset != next) {
				continue;
			}

			/* This segment is now in order, so deliver it.
			 * Do not truncate OOO segments: if it does not fit yet,
			 * keep it queued and retry after more data is consumed.
			 */
			avail = buf->size - buf->tail;
			if ((size_t)seg->len > avail && buf->head > 0U) {
				size_t unread = buf->tail - buf->head;

				memmove(buf->data, &buf->data[buf->head], unread);
				buf->tail = unread;
				buf->head = 0U;
				avail = buf->size - buf->tail;
			}

			if ((size_t)seg->len > avail) {
				continue;
			}

			copy = (size_t)seg->len;
			memcpy(&buf->data[buf->tail], seg->data, copy);
			buf->tail += copy;

			/* Remove from queue by replacing with last entry */
			buf->ooo[i] = buf->ooo[buf->ooo_count - 1];
			buf->ooo_count--;

			progress = true;
			break;
		}
	}

	if (is_fin) {
		buf->fin_received = true;

		/* Mark stream as having received all data */
		smf_set_state(SMF_CTX(&stream->state.ctx),
			      &quic_stream_bidirectional_states[STATE_SIZE_KNOWN]);
	}

	/* Signal waiting readers */
	k_poll_signal_raise(&stream->recv.signal, 0);
	k_condvar_signal(&stream->cond.recv);

unlock:
	k_mutex_unlock(&stream->cond.data_available);

	return ret;

flow_control_error:
	k_mutex_unlock(&stream->cond.data_available);

	if (ep != NULL && ep->sock >= 0) {
		quic_endpoint_send_connection_close(ep,
						    QUIC_ERROR_FLOW_CONTROL_ERROR,
						    "stream data exceeds flow control");
	}

	return ret;

connection_error:
	if (ep != NULL && ep->sock >= 0) {
		quic_endpoint_send_connection_close(ep,
						    QUIC_ERROR_FLOW_CONTROL_ERROR,
						    "stream data exceeds flow control");
	}

	return ret;

ooo_flow_control_error:
	k_mutex_unlock(&stream->cond.data_available);

	if (ep != NULL && ep->sock >= 0) {
		quic_endpoint_send_connection_close(
			ep, QUIC_ERROR_FLOW_CONTROL_ERROR,
			"out-of-order stream data exceeds receive capacity");
	}

	return ret;
}

/*
 * Find an existing stream by ID. The stream is returned with a reference,
 * which the caller drops with quic_stream_unref(), so that the stream cannot
 * be released while the caller uses it.
 */
ZTESTABLE_STATIC struct quic_stream *quic_find_stream(struct quic_context *ctx,
						      struct quic_endpoint *ep,
						      uint64_t stream_id)
{
	struct quic_stream *stream, *tmp, *found = NULL;

	/* Look up stream in connection's stream list, which is changed
	 * under streams_lock
	 */
	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&streams_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->streams, stream, tmp, node) {
		/* A stream ID is only unique within one connection. The
		 * streams of all connections that are not accepted yet are
		 * kept in the listening context, so the endpoint has to
		 * match too, or data would be delivered to a stream of
		 * another peer that happens to use the same ID.
		 */
		if (stream->id != stream_id || stream->conn != ctx ||
		    stream->ep != ep) {
			continue;
		}

		if (!quic_stream_ref_if_used(stream)) {
			continue;
		}

		found = stream;
		break;
	}

	k_mutex_unlock(&streams_lock);
	k_mutex_unlock(&contexts_lock);

	return found;
}

/* Find stream by ID using only endpoint (searches all contexts). The stream is
 * returned with a reference, as quic_find_stream() does.
 */
static struct quic_stream *quic_find_stream_by_id(struct quic_endpoint *ep,
						  uint64_t stream_id)
{
	struct quic_stream *stream, *tmp, *found = NULL;
	int i;

	k_mutex_lock(&contexts_lock, K_FOREVER);
	k_mutex_lock(&streams_lock, K_FOREVER);

	for (i = 0; i < ARRAY_SIZE(contexts); i++) {
		struct quic_context *ctx = &contexts[i];

		if (!quic_context_is_used(ctx)) {
			continue;
		}

		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&ctx->streams, stream, tmp, node) {
			if (stream->id == stream_id && stream->ep == ep &&
			    quic_stream_ref_if_used(stream)) {
				found = stream;
				goto out;
			}
		}
	}

out:
	k_mutex_unlock(&streams_lock);
	k_mutex_unlock(&contexts_lock);
	return found;
}

/*
 * Create a new stream initiated by the peer
 */
static struct quic_stream *quic_create_stream_from_peer(struct quic_context *ctx,
							struct quic_endpoint *ep,
							uint64_t stream_id)
{
	struct quic_stream *stream;
	bool is_bidi;

	/* Allocate a new stream */
	stream = quic_get_stream(ctx);
	if (stream == NULL) {
		NET_DBG("[CO:%p/%d] No available stream slots", ctx, quic_get_by_conn(ctx));
		QUIC_EP_STAT_INC(ep, alloc_failed);
		quic_stats_update_stream_open_failed();
		return NULL;
	}

	stream->id = stream_id;
	stream->ep = ep;

	/* Determine stream type from ID (RFC 9000 Section 2.1):
	 * Bit 0: 0 = client-initiated, 1 = server-initiated
	 * Bit 1: 0 = bidirectional, 1 = unidirectional
	 */
	stream->type = stream_id & 0x03;
	is_bidi = (stream->type & 0x02) == 0;

	/* Initialize stream-level flow control from peer transport params */
	if (ep->peer_params.parsed) {
		if (is_bidi) {
			/* Peer-initiated bidi stream: use bidi_local for our TX limit */
			stream->remote_max_data =
				ep->peer_params.initial_max_stream_data_bidi_local;
		} else {
			/* Peer-initiated uni stream: peer sends, we receive */
			stream->remote_max_data = 0;
		}
	} else {
		/* Default if params not yet parsed */
		stream->remote_max_data = CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE;
	}

	/* Set local limits for receiving data on this stream */
	stream->local_max_data = quic_stream_local_rx_limit(ep, stream->type);
	stream->fc_bytes_received = 0;
	stream->highest_offset_received = 0;
	stream->local_max_data_sent = stream->local_max_data;

	stream->tx_buf.base_offset = 0;
	stream->tx_buf.len = 0;
	stream->acked_ooo_count = 0;

	quic_stats_update_stream_opened();

	NET_DBG("[ST:%p/%d] Created stream %" PRIu64 " (type=%d) from peer, remote_max=%" PRIu64,
		stream, quic_get_by_stream(stream), stream_id, stream->type,
		stream->remote_max_data);

	smf_set_initial(SMF_CTX(&stream->state.ctx),
			&quic_stream_bidirectional_states[STATE_RECV]);

	return stream;
}

#if defined(CONFIG_QUIC_0RTT)
static int quic_buffer_deferred_0rtt_packet(struct quic_pkt *pkt)
{
	struct quic_endpoint *ep = pkt->ep;
	struct quic_deferred_0rtt_packet *deferred;

	if (!ep->is_server) {
		return -EINVAL;
	}

	if (ep->deferred_0rtt.count >= ARRAY_SIZE(ep->deferred_0rtt.packets)) {
		return -ENOBUFS;
	}

	deferred = &ep->deferred_0rtt.packets[ep->deferred_0rtt.count++];
	deferred->len = pkt->len;
	deferred->total_len = pkt->total_len;
	deferred->pn_offset = pkt->pn_offset;
	memcpy(deferred->data, pkt->data, pkt->total_len);

	return 0;
}

static int quic_flush_deferred_0rtt_packets(struct quic_endpoint *ep)
{
	struct quic_crypto_context *crypto_ctx;

	if (!ep->is_server || ep->deferred_0rtt.count == 0U) {
		return 0;
	}

	if (!ep->crypto.tls.early_data_accepted) {
		if (ep->crypto.tls.early_data_rejected || ep->handshake.completed) {
			ep->deferred_0rtt.count = 0U;
		}

		return 0;
	}

	crypto_ctx = quic_get_crypto_context_by_level(ep, QUIC_SECRET_LEVEL_EARLY);
	if (crypto_ctx == NULL || !crypto_ctx->initialized) {
		return 0;
	}

	while (ep->deferred_0rtt.count > 0U) {
		struct quic_deferred_0rtt_packet *deferred = &ep->deferred_0rtt.packets[0];
		struct quic_pkt *pkt;

		pkt = quic_pkt_alloc(&quic_pkts, K_MSEC(CONFIG_QUIC_PKT_ALLOC_TIMEOUT));
		if (pkt == NULL) {
			return -ENOMEM;
		}

		pkt->ep = ep;
		pkt->old_ep = ep->parent;
		pkt->ptype = QUIC_PACKET_TYPE_0RTT;
		pkt->htype = QUIC_HEADER_TYPE_LONG;
		pkt->pn_offset = deferred->pn_offset;
		pkt->pos = 0U;
		pkt->len = deferred->len;
		pkt->total_len = deferred->total_len;
		memcpy(pkt->data, deferred->data, deferred->total_len);

		quic_endpoint_ref(pkt->ep);
		k_fifo_put(&quic_queue, pkt);

		ep->deferred_0rtt.count--;
		if (ep->deferred_0rtt.count > 0U) {
			memmove(&ep->deferred_0rtt.packets[0],
				&ep->deferred_0rtt.packets[1],
				ep->deferred_0rtt.count *
					sizeof(ep->deferred_0rtt.packets[0]));
		}
	}

	return 0;
}
#else
static int quic_flush_deferred_0rtt_packets(struct quic_endpoint *ep)
{
	ARG_UNUSED(ep);

	return 0;
}
#endif /* CONFIG_QUIC_0RTT */

static void process_pkt(struct quic_pkt *pkt)
{
	int ret = 0;

	ret = quic_flush_deferred_crypto(pkt->ep);
	if (ret < 0) {
		NET_WARN("[EP:%p/%d] Failed to flush deferred CRYPTO before "
			 "packet processing (%d)",
			 pkt->ep, quic_get_by_ep(pkt->ep), ret);
	}

	switch (pkt->ptype) {
	case QUIC_PACKET_TYPE_INITIAL:
		ret = handle_initial_packet(pkt->ep,
					    pkt->data,
					    pkt->len,
					    pkt->total_len,
					    pkt->pkt_num);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] %s packet handling failure (%d)",
				pkt->ep, quic_get_by_ep(pkt->ep), "Initial", ret);
			if (!pkt->ep->handshake.completed) {
				quic_endpoint_notify_streams_closed(pkt->ep);
			}
		} else if (ret == 1) {
			NET_DBG("[EP:%p/%d] Connection closing after %s packet",
				pkt->ep, quic_get_by_ep(pkt->ep), "Initial");
			quic_endpoint_drop_list_ref(pkt->ep);
		}

		if (ret == 0) {
			int flush_ret = quic_flush_deferred_0rtt_packets(pkt->ep);

			if (flush_ret < 0) {
				NET_WARN("[EP:%p/%d] Failed to flush deferred 0-RTT packets (%d)",
					 pkt->ep, quic_get_by_ep(pkt->ep), flush_ret);
			}
		}

		break;

	case QUIC_PACKET_TYPE_HANDSHAKE:
		ret = handle_handshake_packet(pkt->ep,
					      pkt->data,
					      pkt->len,
					      pkt->total_len,
					      pkt->pkt_num);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] %s packet handling failure (%d)",
				pkt->ep, quic_get_by_ep(pkt->ep), "Handshake", ret);

			if (ret == -EACCES) {
				(void)quic_endpoint_send_connection_close(pkt->ep,
					QUIC_ERROR_CRYPTO_BASE +
						QUIC_CRYPTO_ERROR_CERTIFICATE_REQUIRED,
					"Certificate required");
			}

			if (!pkt->ep->handshake.completed) {
				quic_endpoint_notify_streams_closed(pkt->ep);
			}

		} else if (ret == 1) {
			NET_DBG("[EP:%p/%d] Connection closing after %s packet",
				pkt->ep, quic_get_by_ep(pkt->ep), "Handshake");
			quic_endpoint_drop_list_ref(pkt->ep);
		}

		if (ret == 0) {
			int flush_ret = quic_flush_deferred_0rtt_packets(pkt->ep);

			if (flush_ret < 0) {
				NET_WARN("[EP:%p/%d] Failed to flush deferred 0-RTT packets (%d)",
					 pkt->ep, quic_get_by_ep(pkt->ep), flush_ret);
			}
		}

		break;

	case QUIC_PACKET_TYPE_0RTT:
		ret = handle_0rtt_packet(pkt->ep,
					 pkt->data,
					 pkt->len,
					 pkt->total_len);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] %s packet handling failure (%d)",
				pkt->ep, quic_get_by_ep(pkt->ep), "0-RTT", ret);
			if (!pkt->ep->handshake.completed) {
				quic_endpoint_notify_streams_closed(pkt->ep);
			}
		} else if (ret == 1) {
			NET_DBG("[EP:%p/%d] Connection closing after %s packet",
				pkt->ep, quic_get_by_ep(pkt->ep), "0-RTT");
			quic_endpoint_drop_list_ref(pkt->ep);
		}
		break;

	case QUIC_PACKET_TYPE_1RTT:
		/* Short header / 1-RTT packet */
		ret = handle_1rtt_packet(pkt);
		if (ret == -EACCES) {
			NET_DBG("[EP:%p/%d] %s packet handling failure (%d)",
				pkt->ep, quic_get_by_ep(pkt->ep), "1-RTT", ret);

			(void)quic_endpoint_send_connection_close(pkt->ep,
					QUIC_ERROR_CRYPTO_BASE +
						QUIC_CRYPTO_ERROR_CERTIFICATE_REQUIRED,
					"Certificate required");
		} else {
			ret = 0;
		}
		break;

	default:
		NET_WARN("[EP:%p/%d] Unknown packet type: %d", pkt->ep,
			 quic_get_by_ep(pkt->ep), pkt->ptype);
		break;
	}

	if (ret < 0) {
		quic_endpoint_drop_list_ref(pkt->ep);
	}
}

/* This is called by Quic handler thread and it will decrypt the header and process
 * the packet further.
 */
/*
 * Restart the idle timer of an endpoint for a packet that was received and
 * authenticated (RFC 9000 ch. 10.1). It must be the endpoint the packet is
 * for, not the one that owns the UDP socket, which a server shares between
 * all of its connections. And it must not be done for a packet that failed
 * to decrypt, or anyone who knows the addresses and the connection ID could
 * keep the connection from ever timing out.
 *
 * The timer restarts also while the idle timeout is disabled. With our own
 * value 0 it stays disabled until the peer's transport parameters are
 * processed, and from then on the idle period counts from the last packet,
 * not from the start of the connection.
 */
ZTESTABLE_STATIC void quic_endpoint_restart_idle_timer(struct quic_endpoint *ep)
{
	int64_t now = k_uptime_get();
	k_spinlock_key_t key = k_spin_lock(&ep->idle.lock);

	ep->idle.last_rx_time = now;
	ep->idle.ack_eliciting_sent = false;

	k_spin_unlock(&ep->idle.lock, key);
}

static bool process_long_header_msg(struct quic_pkt *pkt)
{
	enum quic_packet_type ptype = pkt->ptype;
	struct quic_endpoint *ep = pkt->ep;
	int pos = 0;
	uint8_t *buf = &pkt->data[pos];
	struct quic_decrypted_packet decrypted;
	int ret;

	/* Plaintext buffer for decrypted frames */
	uint8_t plaintext[CONFIG_QUIC_ENDPOINT_PENDING_DATA_LEN];

	NET_DBG("[EP:%p/%d] %s long header packet, len %zu bytes",
		ep, quic_get_by_ep(ep),
		ptype == QUIC_PACKET_TYPE_INITIAL ? "Initial" :
		ptype == QUIC_PACKET_TYPE_HANDSHAKE ? "Handshake" :
		ptype == QUIC_PACKET_TYPE_0RTT ? "0-RTT" : "Unknown",
		pkt->total_len);

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_HEXDUMP_DBG(buf, pkt->total_len, "Msg:");
	}

	if ((ptype == QUIC_PACKET_TYPE_INITIAL && ep->crypto.initial.discarded) ||
	    (ptype == QUIC_PACKET_TYPE_HANDSHAKE && ep->crypto.handshake.discarded)) {
		/* The keys of this level are gone (RFC 9001 ch. 4.9). A late
		 * or retransmitted packet cannot be read any more and is of
		 * no use, drop it and leave the connection alone.
		 */
		NET_DBG("[EP:%p/%d] Dropping packet for a discarded key level",
			ep, quic_get_by_ep(ep));
		QUIC_EP_STAT_INC(ep, drop_rx);
		goto fail;
	}

	if (ptype == QUIC_PACKET_TYPE_INITIAL) {
		if (ep->crypto.initial.rx.hp.key_id == 0) {
			if (!quic_conn_init_setup(ep,
						  ep->token.retry_used ?
						  ep->my_cid : ep->peer_orig_dcid,
						  ep->token.retry_used ?
						  ep->my_cid_len : ep->peer_orig_dcid_len)) {
				NET_DBG("[EP:%p/%d] Cannot setup initial connection ID",
					ep, quic_get_by_ep(ep));
				QUIC_EP_STAT_INC(ep, invalid_key);
				QUIC_EP_STAT_INC(ep, drop_rx);
				goto fail;
			}

			NET_DBG("[EP:%p/%d] Init connection setup done", ep,
				quic_get_by_ep(ep));
		}
	}

	NET_DBG("[EP:%p/%d] Payload length: %zu, pn_offset: %zu", ep,
		quic_get_by_ep(ep), pkt->len, pkt->pn_offset);

	/*
	 * The actual packet we need to decrypt:
	 * - Starts at buf[0]
	 * - Has total length of: pn_offset + payload_length
	 *
	 * NOT the entire 1200-byte UDP payload (which may have padding)
	 */

	if (pkt->total_len > pkt->len + pkt->pn_offset) {
		NET_DBG("[EP:%p/%d] Actual packet length %zu exceeds calculated length %zu",
			ep, quic_get_by_ep(ep), pkt->total_len, pkt->len + pkt->pn_offset);
		QUIC_EP_STAT_INC(ep, invalid_packet_len);
		QUIC_EP_STAT_INC(ep, drop_rx);
		goto fail;
	}

#if defined(CONFIG_QUIC_0RTT)
	if (ptype == QUIC_PACKET_TYPE_0RTT) {
		struct quic_crypto_context *crypto_ctx;

		crypto_ctx = quic_get_crypto_context_by_level(ep, QUIC_SECRET_LEVEL_EARLY);
		if (crypto_ctx == NULL || !crypto_ctx->initialized) {
			/* Before the handshake completes, hold the packet until the
			 * early keys are installed. Afterwards the 0-RTT keys have
			 * been discarded (RFC 9001 4.9.3), so drop any late or
			 * reordered 0-RTT packet; its data is retransmitted at 1-RTT.
			 */
			if (ep->handshake.completed) {
				NET_DBG("[EP:%p/%d] Dropping 0-RTT packet after handshake",
					ep, quic_get_by_ep(ep));
				QUIC_EP_STAT_INC(ep, drop_rx);
				goto fail;
			}

			ret = quic_buffer_deferred_0rtt_packet(pkt);
			if (ret < 0) {
				NET_DBG("[EP:%p/%d] Failed to defer 0-RTT packet (%d)",
					ep, quic_get_by_ep(ep), ret);
				QUIC_EP_STAT_INC(ep, alloc_failed);
				QUIC_EP_STAT_INC(ep, drop_rx);
				goto fail;
			}

			NET_DBG("[EP:%p/%d] Deferred 0-RTT packet until early keys are ready",
				ep, quic_get_by_ep(ep));
			return false;
		}
	}
#endif /* CONFIG_QUIC_0RTT */

	/*
	 * Decrypt the complete packet:
	 * 1. Remove header protection
	 * 2. Reconstruct packet number
	 * 3. Decrypt payload with AEAD
	 */
	ret = quic_decrypt_packet(ep,
				  buf,
				  pkt->total_len,
				  pkt->pn_offset,
				  ptype,
				  plaintext, sizeof(plaintext),
				  &decrypted);
	if (ret != 0) {
		NET_DBG("[EP:%p/%d] Packet decryption failed (%d)", ep,
			quic_get_by_ep(ep), ret);

		if ((ptype == QUIC_PACKET_TYPE_INITIAL && ep->crypto.initial.discarded) ||
		    (ptype == QUIC_PACKET_TYPE_HANDSHAKE && ep->crypto.handshake.discarded)) {
			/* The keys were discarded while this packet was being
			 * handled, which is not an error of the connection.
			 */
			goto fail;
		}

		goto free_ep;
	}

	quic_endpoint_restart_idle_timer(ep);

	pkt->pkt_num = decrypted.packet_number;

	if (ptype == QUIC_PACKET_TYPE_HANDSHAKE) {
		quic_endpoint_validate_address(ep);

		if (ep->is_server && !ep->crypto.initial.discarded) {
			/* RFC 9001 ch. 4.9.1: a server discards the Initial
			 * keys when it first successfully processes a
			 * Handshake packet.
			 */
			quic_endpoint_discard_keys(ep, QUIC_SECRET_LEVEL_INITIAL);
		}
	}

	NET_DBG("[EP:%p/%d] Decrypted packet %" PRIu64 ", payload %zu bytes", ep,
		quic_get_by_ep(ep), decrypted.packet_number, decrypted.payload_len);

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_HEXDUMP_DBG(decrypted.payload, decrypted.payload_len,
				"Decrypted payload:");
	}

	if (!ep->crypto.initial.initialized && !ep->crypto.initial.discarded) {
		if (!quic_conn_init_setup(ep, ep->peer_orig_dcid,
					  ep->peer_orig_dcid_len)) {
			NET_ERR("[EP:%p/%d] Failed to setup Initial crypto for new endpoint",
				ep, quic_get_by_ep(ep));
			QUIC_EP_STAT_INC(ep, invalid_key);
			QUIC_EP_STAT_INC(ep, drop_rx);
			goto free_ep;
		}

		NET_DBG("[EP:%p/%d] Initialized Initial crypto for new endpoint", ep,
			quic_get_by_ep(ep));
	}

	/* Clone the TLS context from the old endpoint in order to get things set by
	 * setsockopt() to that existing TLS context.
	 */
	if (!ep->crypto.tls.is_initialized) {
		int clone_ret = quic_tls_clone(&ep->crypto.tls, &pkt->old_ep->crypto.tls);

		if (clone_ret != 0) {
			NET_ERR("[EP:%p/%d] Failed to clone TLS context for Initial", ep,
				quic_get_by_ep(ep));
			QUIC_EP_STAT_INC(ep, invalid_handshake);
			QUIC_EP_STAT_INC(ep, drop_rx);
			goto free_ep;
		}

		ep->crypto.tls.ep = ep;

		quic_tls_set_callbacks(&ep->crypto.tls,
				       quic_tls_secret_callback,
				       quic_tls_send_callback,
				       ep);

		NET_DBG("[EP:%p/%d] Created TLS context for Initial processing", ep,
			quic_get_by_ep(ep));
	}

	/*
	 * Store decrypted payload in endpoint's pending buffer and overwrite
	 * the original encrypted data.
	 */
	memcpy(&pkt->data[0], decrypted.payload, decrypted.payload_len);
	pkt->len = decrypted.payload_len;

	return true;

free_ep:
	quic_endpoint_drop_list_ref(ep);
	return false;

fail:
	return false;
}

static bool process_short_header_msg(struct quic_pkt *pkt)
{
	struct quic_endpoint *ep = pkt->ep;
	struct quic_crypto_context *crypto_ctx;
	struct quic_decrypted_packet decrypted;
	uint8_t plaintext[CONFIG_QUIC_ENDPOINT_PENDING_DATA_LEN];
	int ret;

	NET_DBG("[EP:%p/%d] Short header packet, len %zu bytes", ep,
		quic_get_by_ep(ep), pkt->len);

	/* Get crypto context for APPLICATION level (1-RTT) */
	crypto_ctx = quic_get_crypto_context_by_level(ep, QUIC_SECRET_LEVEL_APPLICATION);
	if (crypto_ctx == NULL || !crypto_ctx->initialized) {
		/* A reordered 1-RTT packet can arrive before this endpoint finishes
		 * installing application keys from the peer's handshake flight.
		 * Ignore it without charging invalid-key/drop statistics.
		 */
		NET_DBG("[%p] Application crypto context still not ready for endpoint %d",
			ep, quic_get_by_ep(ep));
		return false;
	}

	/* Decrypt the packet */
	ret = quic_decrypt_packet(ep, pkt->data, pkt->len, pkt->pn_offset,
				  QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext),
				  &decrypted);
	if (ret != 0) {
		NET_ERR("Failed to decrypt short header packet: %d", ret);
		return false;
	}

	quic_endpoint_restart_idle_timer(ep);

	NET_DBG("[EP:%p/%d] Decrypted short header packet %" PRIu64 ", payload %zu bytes",
		ep, quic_get_by_ep(ep), decrypted.packet_number, decrypted.payload_len);

	/* Update packet with decrypted data */
	memcpy(&pkt->data[0], decrypted.payload, decrypted.payload_len);
	pkt->len = decrypted.payload_len;
	pkt->pkt_num = decrypted.packet_number;

	return true;
}

static void process_one_msg(struct quic_pkt *pkt)
{
	bool ret;

	if (pkt->htype == QUIC_HEADER_TYPE_LONG) {
		ret = process_long_header_msg(pkt);
	} else {
		/* Short header packet, process directly */
		ret = process_short_header_msg(pkt);
	}

	if (ret) {
		process_pkt(pkt);
	}
}

static void quic_service_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		struct quic_pkt *pkt;

		pkt = k_fifo_get(&quic_queue, K_FOREVER);

		NET_DBG("Processing packet %p", pkt);

		/* The reference taken when the packet was queued is kept
		 * until the packet is handled. Handling it can end the
		 * connection and wake the application, which may close the
		 * socket and open another one at once: without the reference
		 * the endpoint could go away, or be handed out again for the
		 * new connection, under the packet.
		 */
		if (pkt->ep->list_ref_dropped || pkt->ep->sock < 0) {
			NET_DBG("Endpoint %p released while in queue",
				pkt->ep);
		} else {
			process_one_msg(pkt);
		}

		quic_endpoint_unref(pkt->ep);
		quic_pkt_unref(pkt);
	}
}

/*
 * RFC 9001 Section 5.8 defines the QUIC v1 Retry Integrity Tag as
 * AEAD_AES_128_GCM with an empty plaintext and fixed key/nonce values.
 * The RFC notes these constants come from HKDF-Expand-Label using the
 * version-specific Retry secret; we embed the final key/IV directly here.
 */
static int quic_compute_retry_integrity_tag(const uint8_t *pseudo_packet,
					    size_t pseudo_packet_len,
					    uint8_t tag[QUIC_TOKEN_TAG_LEN])
{
	static const uint8_t retry_key[16] = {
		0xbe, 0x0c, 0x69, 0x0b, 0x9f, 0x66, 0x57, 0x5a,
		0x1d, 0x76, 0x6b, 0x54, 0xe3, 0x68, 0xc8, 0x4e,
	};
	static const uint8_t retry_nonce[12] = {
		0x46, 0x15, 0x99, 0xd3, 0x5d, 0x63,
		0x2b, 0xf2, 0x23, 0x98, 0x25, 0xbb,
	};
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id = 0;
	psa_status_t status;
	size_t out_len;

	psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT);
	psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
	psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attributes, sizeof(retry_key) * 8);

	status = psa_import_key(&attributes, retry_key, sizeof(retry_key), &key_id);
	if (status != PSA_SUCCESS) {
		return -EIO;
	}

	status = psa_aead_encrypt(key_id, PSA_ALG_GCM,
				  retry_nonce, sizeof(retry_nonce),
				  pseudo_packet, pseudo_packet_len,
				  NULL, 0,
				  tag, QUIC_TOKEN_TAG_LEN, &out_len);
	psa_destroy_key(key_id);

	if (status != PSA_SUCCESS || out_len != QUIC_TOKEN_TAG_LEN) {
		return -EIO;
	}

	return 0;
}

/*
 * RFC 9001 Section 5.8 Figure 8 defines the Retry Pseudo-Packet used as
 * AEAD associated data: prepend ODCID length and ODCID to the Retry
 * packet with the final 16-byte integrity tag removed.
 */
static int quic_build_retry_pseudo_packet(const struct quic_long_header_info *info,
					  const uint8_t *orig_dcid,
					  uint8_t orig_dcid_len,
					  uint8_t *pseudo_packet,
					  size_t pseudo_packet_len,
					  size_t *out_len)
{
	size_t needed_len;

	needed_len = 1U + orig_dcid_len + info->total_len - QUIC_TOKEN_TAG_LEN;
	if (needed_len > pseudo_packet_len) {
		return -ENOBUFS;
	}

	pseudo_packet[0] = orig_dcid_len;
	memcpy(&pseudo_packet[1], orig_dcid, orig_dcid_len);
	memcpy(&pseudo_packet[1 + orig_dcid_len], info->packet,
	       info->total_len - QUIC_TOKEN_TAG_LEN);
	*out_len = needed_len;

	return 0;
}

static int quic_validate_retry_packet(const struct quic_long_header_info *info,
				      const uint8_t *orig_dcid,
				      uint8_t orig_dcid_len)
{
	uint8_t pseudo_packet[1 + MAX_CONN_ID_LEN + MAX_QUIC_HEADER_SIZE +
			      CONFIG_QUIC_TOKEN_MAX_LEN];
	uint8_t expected_tag[QUIC_TOKEN_TAG_LEN];
	size_t pseudo_len;
	int ret;

	ret = quic_build_retry_pseudo_packet(info, orig_dcid, orig_dcid_len,
					     pseudo_packet, sizeof(pseudo_packet),
					     &pseudo_len);
	if (ret != 0) {
		return ret;
	}

	ret = quic_compute_retry_integrity_tag(pseudo_packet, pseudo_len, expected_tag);
	if (ret != 0) {
		return ret;
	}

	return mbedtls_ct_memcmp(expected_tag,
				 info->packet + info->total_len - QUIC_TOKEN_TAG_LEN,
				 QUIC_TOKEN_TAG_LEN) == 0 ? 0 : -EACCES;
}

static int quic_send_retry(struct quic_endpoint *ep,
			   const struct net_sockaddr *addr,
			   net_socklen_t addrlen,
			   const struct quic_long_header_info *info)
{
	uint8_t packet[MAX_QUIC_HEADER_SIZE + CONFIG_QUIC_TOKEN_MAX_LEN + QUIC_TOKEN_TAG_LEN];
	uint8_t pseudo_packet[1 + MAX_CONN_ID_LEN + sizeof(packet)];
	uint8_t retry_scid[MAX_MY_CONN_ID_LEN];
	size_t token_len;
	size_t pseudo_len;
	size_t pos = 0U;
	uint8_t first_byte;
	int ret;
	ssize_t sent;

	ret = quic_build_address_token(QUIC_TOKEN_RETRY, addr,
				       info->dst_conn_id, info->dst_conn_id_len,
				       &packet[MAX_QUIC_HEADER_SIZE],
				       sizeof(packet) - MAX_QUIC_HEADER_SIZE,
				       &token_len);
	if (ret != 0) {
		QUIC_EP_STAT_INC(ep, drop_tx);
		return ret;
	}

	ret = sys_csrand_get(retry_scid, sizeof(retry_scid));
	if (ret != 0) {
		QUIC_EP_STAT_INC(ep, drop_tx);
		return ret;
	}

	sys_rand_get(&first_byte, sizeof(first_byte));

	packet[pos++] = QUIC_LONG_HEADER_RETRY | (first_byte & 0x0f);
	packet[pos++] = (QUIC_VERSION_1 >> 24) & 0xff;
	packet[pos++] = (QUIC_VERSION_1 >> 16) & 0xff;
	packet[pos++] = (QUIC_VERSION_1 >> 8) & 0xff;
	packet[pos++] = QUIC_VERSION_1 & 0xff;
	packet[pos++] = info->src_conn_id_len;
	memcpy(&packet[pos], info->src_conn_id, info->src_conn_id_len);
	pos += info->src_conn_id_len;
	packet[pos++] = sizeof(retry_scid);
	memcpy(&packet[pos], retry_scid, sizeof(retry_scid));
	pos += sizeof(retry_scid);
	memcpy(&packet[pos], &packet[MAX_QUIC_HEADER_SIZE], token_len);
	pos += token_len;

	/* RFC 9001 Section 5.8: ODCID length + ODCID + Retry packet without
	 * the final integrity tag.
	 */
	pseudo_packet[0] = info->dst_conn_id_len;
	memcpy(&pseudo_packet[1], info->dst_conn_id, info->dst_conn_id_len);
	memcpy(&pseudo_packet[1 + info->dst_conn_id_len], packet, pos);
	pseudo_len = 1 + info->dst_conn_id_len + pos;

	ret = quic_compute_retry_integrity_tag(pseudo_packet, pseudo_len,
					       &packet[pos]);
	if (ret != 0) {
		QUIC_EP_STAT_INC(ep, drop_tx);
		return ret;
	}

	pos += QUIC_TOKEN_TAG_LEN;

	sent = zsock_sendto(ep->sock, packet, pos, 0, addr, addrlen);
	if (sent < 0) {
		QUIC_EP_STAT_INC(ep, drop_tx);
		return -errno;
	}

	if (sent != (ssize_t)pos) {
		QUIC_EP_STAT_INC(ep, drop_tx);
		return -EIO;
	}

	QUIC_EP_STAT_INC(ep, handshake_resp_tx);

	return 0;
}

ZTESTABLE_STATIC int quic_client_handle_retry(struct quic_endpoint *ep,
					      const struct quic_long_header_info *info)
{
	int ret;

	/* RFC 9000 only permits Retry before the client processes the first
	 * server flight, and at most once per connection attempt.
	 */
	if (ep->token.retry_seen ||
	    ep->crypto.tls.state != QUIC_TLS_STATE_WAIT_SERVER_HELLO ||
	    !ep->crypto.tls.client_hello_prepared) {
		return -EPROTO;
	}

	ret = quic_validate_retry_packet(info,
					 ep->token.client_initial_dcid,
					 ep->token.client_initial_dcid_len);
	if (ret != 0) {
		return ret;
	}

	quic_endpoint_set_initial_token(ep, QUIC_TOKEN_RETRY,
					info->token, info->token_len);

	ep->token.retry_seen = true;
	ep->token.retry_source_cid_len = info->src_conn_id_len;
	memcpy(ep->token.retry_source_cid, info->src_conn_id, info->src_conn_id_len);
	ep->peer_cid_len = info->src_conn_id_len;
	memcpy(ep->peer_cid, info->src_conn_id, info->src_conn_id_len);

	quic_crypto_context_destroy(&ep->crypto.initial);

	if (!quic_conn_init_setup(ep, ep->peer_cid, ep->peer_cid_len)) {
		return -EIO;
	}

	return quic_tls_client_retry(&ep->crypto.tls);
}

static int validate_address_token(struct quic_endpoint *ep,
				  const struct net_sockaddr *addr,
				  net_socklen_t addrlen,
				  struct quic_long_header_info *info,
				  struct quic_token_validation *validation)
{
	int ret;

	ret = quic_validate_address_token(addr, info->token, info->token_len,
					  validation);
	if (ret != 0) {
		if (IS_ENABLED(CONFIG_QUIC_SERVER_RETRY) &&
		    validation->type != QUIC_TOKEN_RETRY) {
			ret = quic_send_retry(ep, addr, addrlen, info);
			if (ret < 0) {
				NET_WARN("[EP:%p/%d] Failed to send Retry (%d)",
					 ep, quic_get_by_ep(ep), ret);
			}

			return 1;
		}

		return -EINVAL;
	}

	return 0;
}

/* Both the long and short header processing functions make rudimentary
 * checks and then store the remaining packet data in the endpoint's
 * pending buffer for further processing done by QUIC handler thread.
 */
ZTESTABLE_STATIC int process_long_header(struct quic_endpoint *ep,
					 struct net_sockaddr *addr,
					 net_socklen_t addrlen,
					 struct quic_long_header_info *info,
					 size_t datagram_len)
{
	uint8_t dst_conn_id[MAX_CONN_ID_LEN];
	uint8_t src_conn_id[MAX_CONN_ID_LEN];
	uint8_t my_cid[MAX_CONN_ID_LEN];
	struct quic_endpoint *existing_ep;
	struct quic_endpoint *looked_up;
	struct quic_endpoint *created = NULL;
	struct quic_pkt *pkt;
	enum quic_packet_type ptype;
	int dst_conn_id_len;
	int src_conn_id_len;
	int my_cid_len = 0;
	bool retry_used = false;
	int ret;

	if (info == NULL || info->packet == NULL) {
		return -EINVAL;
	}

	ptype = info->ptype;
	dst_conn_id_len = info->dst_conn_id_len;
	src_conn_id_len = info->src_conn_id_len;
	memcpy(dst_conn_id, info->dst_conn_id, dst_conn_id_len);
	memcpy(src_conn_id, info->src_conn_id, src_conn_id_len);

	NET_DBG("[EP:%p/%d] Packet type: %s, first byte: 0x%02x",
		ep, quic_get_by_ep(ep),
		ptype == QUIC_PACKET_TYPE_INITIAL ? "initial" :
		ptype == QUIC_PACKET_TYPE_0RTT ? "0-RTT" :
		ptype == QUIC_PACKET_TYPE_HANDSHAKE ? "handshake" :
		ptype == QUIC_PACKET_TYPE_RETRY ? "retry" : "unknown",
		info->packet[0]);

	NET_HEXDUMP_DBG(dst_conn_id, dst_conn_id_len, "Destination Conn ID:");
	NET_HEXDUMP_DBG(src_conn_id, src_conn_id_len, "Source Conn ID:");

	if (info->version != QUIC_VERSION_1) {
		if (info->version == QUIC_VERSION_NEGOTIATION) {
			NET_DBG("[EP:%p/%d] Ignoring Version Negotiation packet",
				ep, quic_get_by_ep(ep));
			return 1;
		}

		NET_DBG("[EP:%p/%d] Unsupported QUIC version: 0x%08x",
			ep, quic_get_by_ep(ep), info->version);

		/* RFC 9000 Section 6.1: do not answer a datagram smaller than
		 * the minimum Initial size. Replying to a tiny datagram makes
		 * this a free packet generator aimed at any spoofed address.
		 */
		if (datagram_len < MAX_QUIC_MIN_INITIAL_SIZE) {
			NET_DBG("[EP:%p/%d] Not sending Version Negotiation for a "
				"%zu byte datagram", ep, quic_get_by_ep(ep), datagram_len);
			QUIC_EP_STAT_INC(ep, drop_rx);
			return 1;
		}

		if (quic_send_version_negotiation(ep, addr, addrlen,
						  src_conn_id, src_conn_id_len,
						  dst_conn_id, dst_conn_id_len) < 0) {
			NET_WARN("[EP:%p/%d] Failed to send Version Negotiation for version 0x%08x",
				 ep, quic_get_by_ep(ep), info->version);
		}

		return 1;
	}

	if (ptype == QUIC_PACKET_TYPE_INITIAL &&
	    dst_conn_id_len < QUIC_INITIAL_DCID_MIN_LEN) {
		NET_WARN("[EP:%p/%d] Dropping Initial packet with too-short DCID len %d",
			 ep, quic_get_by_ep(ep), dst_conn_id_len);
		QUIC_EP_STAT_INC(ep, invalid_packet);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -EINVAL;
	}

	/* All the crypto stuff is done in a separate thread.
	 * We next find the correct endpoint and pass the data to it.
	 */
	/* The lookup returns the endpoint with a reference held. It is tracked
	 * in looked_up and released at the out label; existing_ep may be
	 * reassigned to a freshly created endpoint below, which carries its
	 * own reference, so the two must not be conflated.
	 */
	looked_up = quic_endpoint_lookup(addr, net_sad(&ep->local_addr),
					 src_conn_id, src_conn_id_len,
					 dst_conn_id, dst_conn_id_len);
	existing_ep = looked_up;
	if (ptype == QUIC_PACKET_TYPE_RETRY) {
		if (existing_ep == NULL || existing_ep->is_server) {
			ret = 1;
			goto out;
		}

		ret = quic_client_handle_retry(existing_ep, info);
		if (ret != 0) {
			QUIC_EP_STAT_INC(existing_ep, invalid_packet);
			QUIC_EP_STAT_INC(existing_ep, drop_rx);
			goto out;
		}

		QUIC_EP_STAT_INC(existing_ep, handshake_resp_rx);

		ret = 1;
		goto out;
	}

	if (existing_ep == NULL) {
		struct quic_token_validation validation;
		struct quic_endpoint *new_ep;
		bool token_validated = false;

		/* Only an Initial packet starts a connection, and the address
		 * validation and the datagram size check below are applied to
		 * Initial packets only. Any other long header packet that
		 * matches no connection is dropped (RFC 9000 ch. 5.2.2):
		 * creating an endpoint for it would let anyone fill the
		 * endpoint table with packets that pass none of those checks.
		 * 0-RTT packets that arrive ahead of their Initial packet are
		 * not buffered, the client sends that data again.
		 */
		if (ptype != QUIC_PACKET_TYPE_INITIAL) {
			NET_DBG("[EP:%p/%d] Dropping long header packet type %d "
				"for an unknown connection",
				ep, quic_get_by_ep(ep), ptype);
			QUIC_EP_STAT_INC(ep, peer_not_found);
			QUIC_EP_STAT_INC(ep, drop_rx);
			ret = 1;
			goto out;
		}

		/* Make sure that the initial packet's UDP datagram is at least
		 * 1200 bytes long (RFC 9000 Section 14.1) to prevent
		 * amplification attacks.
		 */
		if (ptype == QUIC_PACKET_TYPE_INITIAL && datagram_len < 1200) {
			NET_DBG("[EP:%p/%d] Initial datagram too short: %zu bytes",
				ep, quic_get_by_ep(ep), datagram_len);
			QUIC_EP_STAT_INC(ep, invalid_packet_len);
			QUIC_EP_STAT_INC(ep, drop_rx);
			ret = -EINVAL;
			goto out;
		}

		/* A listener whose listening socket is closed starts no new
		 * connections. Nothing could accept them, and each one would
		 * hold the listener, and so its address, until it times out.
		 * The listener lives on only for the connections it had when
		 * the socket was closed. The close sets list_ref_dropped
		 * under contexts_lock. This check spares the Retry and the
		 * token for a connection that cannot be accepted, and
		 * quic_endpoint_create() checks again with the lock held
		 * through the creation.
		 */
		if (ep->is_server && ep->parent == NULL) {
			bool closed;

			k_mutex_lock(&contexts_lock, K_FOREVER);
			closed = ep->list_ref_dropped;
			k_mutex_unlock(&contexts_lock);

			if (closed) {
				NET_DBG("[EP:%p/%d] Listener is closed, dropping Initial packet",
					ep, quic_get_by_ep(ep));
				QUIC_EP_STAT_INC(ep, drop_rx);
				ret = 1;
				goto out;
			}
		}

		if (ptype == QUIC_PACKET_TYPE_INITIAL && ep->is_server) {
			if (info->token_len == 0U) {
				if (IS_ENABLED(CONFIG_QUIC_SERVER_RETRY)) {
					ret = quic_send_retry(ep, addr, addrlen, info);
					if (ret < 0) {
						NET_WARN("[EP:%p/%d] Failed to send Retry (%d)",
							 ep, quic_get_by_ep(ep), ret);
					}

					ret = 1;
					goto out;
				}
			} else {
				ret = validate_address_token(ep, addr, addrlen,
							     info, &validation);
				if (ret != 0) {
					if (ret < 0) {
						QUIC_EP_STAT_INC(ep, invalid_packet);
						QUIC_EP_STAT_INC(ep, drop_rx);
					}

					goto out;
				}

				token_validated = true;
				retry_used = validation.type == QUIC_TOKEN_RETRY;
			}
		}

		/*
		 * Server generates its own CID for the client to use.
		 * This is different from the DCID the client used in Initial.
		 */
		if (retry_used) {
			my_cid_len = dst_conn_id_len;
			memcpy(my_cid, dst_conn_id, my_cid_len);
		} else {
			my_cid_len = MAX_MY_CONN_ID_LEN;
			ret = sys_csrand_get(my_cid, my_cid_len);
			if (ret != 0) {
				QUIC_EP_STAT_INC(ep, drop_rx);
				goto out;
			}
		}

		NET_HEXDUMP_DBG(my_cid, my_cid_len, "Recipient generated CID:");

		ret = quic_endpoint_create(ep, addr, addrlen,
					   src_conn_id, src_conn_id_len,
					   my_cid, my_cid_len, &new_ep);
		if (ret == -ESHUTDOWN) {
			NET_DBG("[EP:%p/%d] Listener is closed, dropping Initial packet",
				ep, quic_get_by_ep(ep));
			QUIC_EP_STAT_INC(ep, drop_rx);
			ret = 1;
			goto out;
		}

		if (ret < 0) {
			NET_DBG("[EP:%p/%d] Cannot create new endpoint",
				ep, quic_get_by_ep(ep));
			QUIC_EP_STAT_INC(ep, alloc_failed);
			QUIC_EP_STAT_INC(ep, drop_rx);
			ret = -ENOMEM;
			goto out;
		}

		created = new_ep;

		/* The Initial that created the endpoint starts the handshake */
		quic_endpoint_init_handshake_timeout(new_ep, CONFIG_QUIC_CONNECT_TIMEOUT);

		/* Save the original DCID as it is used during handshake process */
		if (new_ep->peer_orig_dcid_len == 0) {
			if (retry_used) {
				new_ep->peer_orig_dcid_len = validation.orig_dcid_len;
				memcpy(new_ep->peer_orig_dcid, validation.orig_dcid,
				       validation.orig_dcid_len);
				new_ep->token.retry_used = true;
			} else {
				new_ep->peer_orig_dcid_len = dst_conn_id_len;
				memcpy(new_ep->peer_orig_dcid, dst_conn_id, dst_conn_id_len);
			}
		}

		NET_DBG("[EP:%p/%d] New endpoint", new_ep, quic_get_by_ep(new_ep));

		NET_HEXDUMP_DBG(new_ep->peer_orig_dcid,
				new_ep->peer_orig_dcid_len,
				"Original DCID:");

		existing_ep = new_ep;

#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
		new_ep->anti_amplification.validated = token_validated;
#endif

		/* The handshake timeout counts from the creation of the
		 * endpoint, so the checker has to run from here on
		 */
		quic_start_idle_timeout_checker();
	} else {
		NET_DBG("[EP:%p/%d] Existing endpoint", existing_ep,
			quic_get_by_ep(existing_ep));

		/* For client endpoints receiving server's response, update peer_cid
		 * to the server's SCID from the packet. This happens on the first
		 * response when the client learns the server's actual connection ID.
		 */
		if (!existing_ep->is_server && src_conn_id_len > 0) {
			if (existing_ep->peer_cid_len == 0 ||
			    memcmp(existing_ep->peer_cid, src_conn_id, src_conn_id_len) != 0) {
				NET_DBG("[EP:%p/%d] Updating peer_cid to server's SCID",
					existing_ep, quic_get_by_ep(existing_ep));
				existing_ep->peer_cid_len = src_conn_id_len;
				memcpy(existing_ep->peer_cid, src_conn_id, src_conn_id_len);
			}
		}
	}

	quic_endpoint_note_unvalidated_rx(existing_ep, info->total_len);

	if (info->total_len > sizeof(((struct quic_pkt *)0)->data)) {
		NET_DBG("Packet too large: %zu > %zu", info->total_len,
			sizeof(((struct quic_pkt *)0)->data));
		QUIC_EP_STAT_INC(existing_ep, invalid_packet_len);
		QUIC_EP_STAT_INC(existing_ep, drop_rx);
		ret = -ENOBUFS;
		goto out;
	}

	/*
	 * Queue packet for processing
	 */
	pkt = quic_pkt_alloc(&quic_pkts, K_MSEC(CONFIG_QUIC_PKT_ALLOC_TIMEOUT));
	if (pkt == NULL) {
		NET_DBG("Cannot allocate QUIC packet");
		QUIC_EP_STAT_INC(existing_ep, alloc_failed);
		QUIC_EP_STAT_INC(existing_ep, drop_rx);
		ret = -ENOMEM;
		goto out;
	}

	pkt->ep = existing_ep;
	pkt->old_ep = ep;
	pkt->ptype = ptype;
	pkt->htype = QUIC_HEADER_TYPE_LONG;
	pkt->pn_offset = info->pn_offset;
	pkt->pos = 0;
	pkt->len = info->payload_len;
	pkt->total_len = info->total_len;
	memcpy(pkt->data, info->packet, info->total_len);

	/* The queued packet needs its own reference; the lookup reference, if
	 * any, is released through the out label below.
	 */
	quic_endpoint_ref(pkt->ep);

	/* Quic thread will process the packet further like decrypt it etc */

	NET_DBG("Queueing packet %p", pkt);

	k_fifo_put(&quic_queue, pkt);

	/* Let also the QUIC service thread run to process the packets */
	k_yield();

	ret = 0;
out:
	/* Release the reference the lookup took, if it found an endpoint, or
	 * the one quic_endpoint_create() returned a new endpoint with
	 */
	if (looked_up != NULL) {
		quic_endpoint_unref(looked_up);
	}

	if (created != NULL) {
		quic_endpoint_unref(created);
	}

	return ret;
}

static int process_short_header(struct quic_endpoint *ep,
				struct net_sockaddr *addr,
				net_socklen_t addrlen,
				uint8_t *buf,
				size_t len,
				bool force_queue)
{
	/*
	 * Short header format (RFC 9000 Section 17.3):
	 * - First byte (1): Form(0) + Fixed(1) + Spin + Reserved + Key Phase + PN Length
	 * - DCID (known length from connection state)
	 * - Packet Number (1-4, encoded length in first byte)
	 * - [Encrypted Payload]
	 */
	struct quic_endpoint *target_ep;
	struct quic_crypto_context *crypto_ctx;
	struct quic_decrypted_packet decrypted;
	uint8_t first_byte;
	uint8_t *dcid;
	size_t dcid_len;
	size_t pn_offset;
	uint8_t plaintext[1500];
	bool ack_only = false;
	int ret;

	ARG_UNUSED(addrlen);

	if (len < 1) {
		QUIC_EP_STAT_INC(ep, invalid_packet_len);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -EINVAL;
	}

	first_byte = buf[0];

	/* Verify it's a short header (bit 7 = 0) with fixed bit set (bit 6 = 1) */
	if ((first_byte & 0x80) != 0) {
		NET_ERR("Not a short header packet");
		QUIC_EP_STAT_INC(ep, invalid_packet);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -EINVAL;
	}
	if ((first_byte & 0x40) == 0) {
		NET_ERR("Fixed bit not set in short header");
		QUIC_EP_STAT_INC(ep, invalid_packet);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -EINVAL;
	}

	/*
	 * For short headers, DCID is our connection ID. We need to find the
	 * endpoint that has this as its my_cid. Use the parent endpoint's CID
	 * length as a hint, then search for the actual endpoint.
	 */
	dcid_len = ep->my_cid_len;
	if (dcid_len == 0) {
		/* Try a common default CID length */
		dcid_len = 8;
	}

	if (len < 1 + dcid_len + 1) {
		NET_ERR("Short header packet too small for CID");
		QUIC_EP_STAT_INC(ep, invalid_packet_len);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return -EINVAL;
	}

	dcid = &buf[1];

	/* Look up the endpoint by DCID (which is our my_cid). The lookup
	 * returns the endpoint with a reference held, released via the out
	 * label below on every path from here on.
	 */
	target_ep = quic_endpoint_lookup(addr, NULL, NULL, 0, dcid, dcid_len);
	if (target_ep == NULL) {
		NET_DBG("No endpoint found for short header DCID");
		QUIC_EP_STAT_INC(ep, peer_not_found);
		QUIC_EP_STAT_INC(ep, drop_rx);
		return 0; /* Silently ignore, might be for unknown connection */
	}
	if (target_ep->sock == -1) {
		NET_DBG("No endpoint found for short header DCID");
		QUIC_EP_STAT_INC(ep, peer_not_found);
		QUIC_EP_STAT_INC(ep, drop_rx);
		ret = 0; /* Silently ignore, might be for unknown connection */
		goto out;
	}

	quic_endpoint_note_unvalidated_rx(target_ep, len);

	pn_offset = 1 + target_ep->my_cid_len;

	/* Get crypto context for APPLICATION level (1-RTT) */
	crypto_ctx = quic_get_crypto_context_by_level(target_ep, QUIC_SECRET_LEVEL_APPLICATION);
	if (force_queue || crypto_ctx == NULL || !crypto_ctx->initialized) {
		struct quic_pkt *pkt;

		NET_DBG("[EP:%p/%d] Queueing short header packet for endpoint (%s)",
			target_ep, quic_get_by_ep(target_ep),
			force_queue ? "coalesced with long header" :
			"crypto context not ready");

		/* Queue packet for processing by quic_service thread.
		 * This is required when the packet arrives coalesced with
		 * a long header packet in the same datagram, because the
		 * long header needs to be processed first (e.g., to complete
		 * the handshake and derive application keys).
		 */
		pkt = quic_pkt_alloc(&quic_pkts, K_MSEC(CONFIG_QUIC_PKT_ALLOC_TIMEOUT));
		if (pkt == NULL) {
			NET_DBG("Cannot allocate QUIC packet for short header");
			QUIC_EP_STAT_INC(target_ep, alloc_failed);
			QUIC_EP_STAT_INC(target_ep, drop_rx);
			ret = -ENOMEM;
			goto out;
		}

		pkt->ep = target_ep;
		pkt->old_ep = ep;
		pkt->ptype = QUIC_PACKET_TYPE_1RTT;
		pkt->htype = QUIC_HEADER_TYPE_SHORT;
		pkt->pn_offset = pn_offset;
		pkt->pos = 0;
		pkt->len = len;
		pkt->total_len = len;
		memcpy(pkt->data, buf, len);

		/* The queued packet needs its own reference; the lookup
		 * reference is released through the out label below.
		 */
		quic_endpoint_ref(pkt->ep);

		k_fifo_put(&quic_queue, pkt);
		k_yield();

		ret = 0;
		goto out;
	}

	/* Decrypt the packet, use value > 3 to get application (1-RTT) crypto
	 * context. The lookup reference keeps the endpoint alive across the
	 * decryption and frame handling below.
	 */
	ret = quic_decrypt_packet(target_ep, buf, len, pn_offset,
				  QUIC_PACKET_TYPE_1RTT,
				  plaintext, sizeof(plaintext),
				  &decrypted);
	if (ret != 0) {
		if (ret == -EPROTO) {
			/* Peer flipped the key phase before the handshake was
			 * confirmed (RFC 9001 Section 6.1). Terminate the
			 * connection instead of rotating keys.
			 */
			quic_endpoint_send_transport_close(
				target_ep, QUIC_ERROR_KEY_UPDATE_ERROR, 0,
				"Key update before handshake confirmed");
		}
		NET_ERR("[EP:%p/%d] Failed to decrypt short header packet: %d",
			target_ep, quic_get_by_ep(target_ep), ret);
		goto out;
	}

	quic_endpoint_restart_idle_timer(target_ep);

	NET_DBG("[EP:%p/%d] Short header packet %" PRIu64 ", payload %zu bytes",
		target_ep, quic_get_by_ep(target_ep), decrypted.packet_number,
		decrypted.payload_len);

	/* Process frames at APPLICATION level */
	ret = handle_crypto_level_packet(target_ep, QUIC_SECRET_LEVEL_APPLICATION,
					 decrypted.payload, decrypted.payload_len, len,
					 &ack_only);
	/* EAGAIN indicates out-of-order data. Packet was valid, fall through to ACK */
	if (ret < 0 && ret != -EAGAIN) {
		NET_DBG("Short header packet handling failure (%d)", ret);
		QUIC_EP_STAT_INC(target_ep, drop_rx);
		quic_endpoint_notify_streams_closed(target_ep);
		goto out;
	} else if (ret > 0) {
		QUIC_EP_STAT_INC(target_ep, valid_rx);
		/* The peer closed the connection, which is draining: its
		 * packet is not acknowledged (RFC 9000 ch. 10.2.2).
		 */
		NET_DBG("[EP:%p/%d] Connection closing after short header packet",
			target_ep, quic_get_by_ep(target_ep));

		quic_endpoint_notify_streams_closed(target_ep);
		ret = 0;
		goto out;
	}

	QUIC_EP_STAT_INC(target_ep, valid_rx);

	/* Send ACK for 1-RTT packets, but NOT for ACK-only packets.
	 * Per RFC 9000 Section 13.2.1: "A sender MUST NOT send an ACK frame
	 * in response to a packet containing only ACK frames."
	 */
	if (!ack_only) {
		NET_DBG("[EP:%p/%d] Sending ACK for short header packet %" PRIu64,
			target_ep, quic_get_by_ep(target_ep), decrypted.packet_number);

		quic_send_ack(target_ep, QUIC_SECRET_LEVEL_APPLICATION,
			      decrypted.packet_number);
	}

	/* If the refcount is 1, then it means that the endpoint is being
	 * closed and we are the last one holding a reference.
	 */
	if (atomic_get(&target_ep->refcount) == 1) {
		NET_DBG("[EP:%p/%d] Endpoint closing",
			target_ep, quic_get_by_ep(target_ep));
	}

	ret = 0;
out:
	/* Release the reference the lookup took for us. */
	quic_endpoint_unref(target_ep);

	return ret;
}

/*
 * Parse a long header to determine the total packet length.
 * Returns total packet size including header.
 */
ZTESTABLE_STATIC int quic_parse_long_header(struct quic_long_header_info *info,
					    uint8_t *data, size_t data_len)
{
	enum quic_packet_type ptype;
	uint64_t payload_len;
	int varint_size;
	size_t pos;

	if (info == NULL || data == NULL || data_len < 7) {
		return -EINVAL;
	}

	memset(info, 0, sizeof(*info));
	info->packet = data;

	/* First byte + Version (4 bytes) */
	pos = 5;

	ptype = quic_get_long_packet_type(data[0]);
	info->ptype = ptype;
	info->version = sys_get_be32(&data[1]);

	/* DCID length and DCID */
	info->dst_conn_id_len = data[pos++];
	if (info->dst_conn_id_len > MAX_CONN_ID_LEN) {
		return -EINVAL;
	}

	info->dst_conn_id = &data[pos];
	pos += info->dst_conn_id_len;
	if (pos >= data_len) {
		return -EINVAL;
	}

	/* SCID length and SCID */
	info->src_conn_id_len = data[pos++];
	if (info->src_conn_id_len > MAX_CONN_ID_LEN) {
		return -EINVAL;
	}

	info->src_conn_id = &data[pos];
	pos += info->src_conn_id_len;
	if (pos > data_len) {
		return -EINVAL;
	}

	if (ptype == QUIC_PACKET_TYPE_INITIAL) {
		uint64_t token_len = 0;

		varint_size = quic_get_len(&data[pos], data_len - pos, &token_len);
		if (varint_size < 0) {
			return -EINVAL;
		}

		pos += varint_size;

		if (pos + token_len > data_len) {
			return -EINVAL;
		}

		if (token_len > CONFIG_QUIC_TOKEN_MAX_LEN) {
			return -ENOBUFS;
		}

		info->token = &data[pos];
		info->token_len = token_len;
		pos += token_len;

		if (pos >= data_len) {
			return -EINVAL;
		}

		/* Length field (varint), this is PN length + encrypted payload + tag */
		varint_size = quic_get_len(&data[pos], data_len - pos, &payload_len);
		if (varint_size < 0) {
			return -EINVAL;
		}

		pos += varint_size;

		info->pn_offset = pos;
		info->payload_len = payload_len;
		info->total_len = pos + payload_len;

		return info->total_len <= data_len ? 0 : -EINVAL;
	}

	if (ptype == QUIC_PACKET_TYPE_RETRY) {
		if (data_len < pos + QUIC_TOKEN_TAG_LEN) {
			return -EINVAL;
		}

		info->token = &data[pos];
		info->token_len = data_len - pos - QUIC_TOKEN_TAG_LEN;
		if (info->token_len > CONFIG_QUIC_TOKEN_MAX_LEN) {
			return -ENOBUFS;
		}

		info->total_len = data_len;
		info->payload_len = 0U;
		info->pn_offset = 0U;
		return 0;
	}

	if (pos >= data_len) {
		return -EINVAL;
	}

	varint_size = quic_get_len(&data[pos], data_len - pos, &payload_len);
	if (varint_size < 0) {
		return -EINVAL;
	}

	pos += varint_size;
	info->pn_offset = pos;
	info->payload_len = payload_len;
	info->total_len = pos + payload_len;

	return info->total_len <= data_len ? 0 : -EINVAL;
}

/*
 * Handle a complete UDP datagram which may contain coalesced QUIC packets.
 *
 * RFC 9000 Section 12.2: Multiple QUIC packets can be coalesced into a
 * single UDP datagram. Each packet is processed independently.
 */
static int handle_datagram(struct quic_endpoint *ep,
			   uint8_t *data, size_t data_len,
			   struct net_sockaddr *src_addr,
			   net_socklen_t addr_len,
			   int *packets_seen)
{
	size_t offset = 0;
	int packets_processed = 0;
	int seen = 0;
	bool long_header_queued = false;
	int ret;

	while (offset < data_len) {
		uint8_t first_byte = data[offset];
		size_t total_len;

		/* Skip padding bytes (0x00) between coalesced packets */
		if (first_byte == 0x00) {
			offset++;
			continue;
		}

		seen++;

		if (quic_is_long_header(first_byte)) {
			struct quic_long_header_info info;

			/* Long header packet, need to parse to find length */
			ret = quic_parse_long_header(&info, data + offset, data_len - offset);
			if (ret < 0) {
				NET_DBG("Failed to get long header packet length:  %d", ret);
				QUIC_EP_STAT_INC(ep, invalid_packet_len);
				QUIC_EP_STAT_INC(ep, drop_rx);
				break;
			}

			total_len = info.total_len;
		} else {
			/* Short header packet, consumes rest of datagram */
			total_len = data_len - offset;
		}

		if (offset + total_len > data_len) {
			NET_ERR("Total packet length %zu exceeds datagram at offset %zu",
				total_len, offset);
			QUIC_EP_STAT_INC(ep, invalid_packet_len);
			QUIC_EP_STAT_INC(ep, drop_rx);
			break;
		}

		/* Process this single packet based on header type */
		if (quic_is_long_header(first_byte)) {
			struct quic_long_header_info info;

			ret = quic_parse_long_header(&info, data + offset, data_len - offset);
			if (ret < 0) {
				NET_DBG("Failed to parse long header at offset %zu: %d",
					offset, ret);
				break;
			}

			ret = process_long_header(ep, src_addr, addr_len,
						  &info,
						  data_len);
			if (ret == 0) {
				long_header_queued = true;
			}
		} else {
			/* If a long header packet was queued earlier in this
			 * datagram, force-queue the short header packet too.
			 * The long header may complete the handshake and derive
			 * application keys that this packet needs for decryption.
			 * Processing order is preserved via the FIFO queue.
			 */
			ret = process_short_header(ep, src_addr, addr_len,
						   data + offset, total_len,
						   long_header_queued);
		}
		if (ret < 0) {
			NET_DBG("Failed to process packet at offset %zu: %d", offset, ret);
			break;
		}

		offset += total_len;
		packets_processed++;
	}

	if (packets_seen != NULL) {
		*packets_seen = seen;
	}

	return packets_processed > 0 ? packets_processed :  -EINVAL;
}

static void receive_data(int sock, struct quic_endpoint *ep_hint)
{
	/* Socket service will call this one packet at a time so we can use
	 * the buffer in endpoint pending data.
	 */
	struct net_sockaddr_in6 addr;
	net_socklen_t addrlen = sizeof(addr);
	struct quic_endpoint *ep;
	ssize_t len;
	int packets;
	int packets_seen = 0;

	/* The ep_hint from socket service user_data may not be correct if multiple
	 * endpoints share the same socket service. Look up the endpoint by socket.
	 * Both sources hand back a borrowed pointer, so take a reference that is
	 * released on every path below; find_endpoint_by_sock() already did so for
	 * the endpoint it returned.
	 */
	ep = find_endpoint_by_sock(sock);
	if (ep == NULL) {
		/* Fall back to the hint, pinning it too, or give up if it is
		 * already being torn down.
		 */
		ep = ep_hint;
		if (ep == NULL || !quic_endpoint_ref_unless_zero(ep)) {
			NET_DBG("No endpoint found for socket %d", sock);
			return;
		}

		NET_DBG("Fallback to EP %p/%d when using socket %d",
			ep, quic_get_by_ep(ep), sock);
	}

	ep->pending.len = 0;
	ep->pending.pos = 0;

	/* The socket service can report a socket that has nothing to read:
	 * a poll result of a closed socket can be delivered for a new socket
	 * that got the same descriptor. A blocking read would then stop the
	 * service thread, and with it every QUIC socket, until that socket
	 * receives something.
	 */
	len = zsock_recvfrom(sock, ep->pending.data, sizeof(ep->pending.data),
			     ZSOCK_MSG_DONTWAIT, (struct net_sockaddr *)&addr, &addrlen);
	if (len <= 0) {
		if (len < 0) {
			NET_DBG("recv (%d)", -errno);
		}

		goto out;
	}

	if (IS_ENABLED(CONFIG_QUIC_LOG_LEVEL_DBG)) {
		char addr_str[NET_INET6_ADDRSTRLEN];

		zsock_inet_ntop(addr.sin6_family, &addr.sin6_addr,
				addr_str, sizeof(addr_str));

		NET_DBG("[EP:%p/%d] Connection from %s%s%s:%d (%d)",
			ep, quic_get_by_ep(ep),
			addr.sin6_family == NET_AF_INET6 ? "[" : "",
			addr_str,
			addr.sin6_family == NET_AF_INET6 ? "]" : "",
			net_ntohs(addr.sin6_port), sock);
	}

	if (ep->remote_addr.ss_family != addr.sin6_family) {
		NET_ERR("[EP:%p/%d] Address family mismatch: endpoint %d vs packet %d",
			ep, quic_get_by_ep(ep), ep->remote_addr.ss_family, addr.sin6_family);
		QUIC_EP_STAT_INC(ep, invalid_packet);
		QUIC_EP_STAT_INC(ep, drop_rx);
		goto out;
	}

	ep->pending.len = len;
	ep->pending.pos = 0;

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		char addr_str[NET_INET6_ADDRSTRLEN];
		char *str;

		str = net_addr_ntop(addr.sin6_family, &addr.sin6_addr,
				    addr_str, sizeof(addr_str));
		if (str != NULL) {
			net_hexdump(str, ep->pending.data, ep->pending.len);
		}
	}

	sock_obj_core_update_recv_stats(sock, ep->pending.len);

	packets = handle_datagram(ep, ep->pending.data, ep->pending.len,
				  (struct net_sockaddr *)&addr, addrlen,
				  &packets_seen);
	quic_stats_update_packets_rx(packets_seen);

	if (packets < 0) {
		NET_DBG("[EP:%p/%d] Failed to handle QUIC datagram (%d)", ep,
			quic_get_by_ep(ep), packets);
	} else {
		NET_DBG("[EP:%p/%d] Read %d QUIC packet%sfrom datagram", ep,
			quic_get_by_ep(ep), packets,
			packets > 1 ? "s " : " ");
	}

out:
	/* Release the reference taken for this endpoint above. */
	quic_endpoint_unref(ep);
}

#if defined(CONFIG_NET_TEST)
/* Let tests run the socket service handler for a socket */
void quic_test_receive_data(int sock, struct quic_endpoint *ep_hint)
{
	receive_data(sock, ep_hint);
}
#endif /* CONFIG_NET_TEST */

static void quic_svc_handler(struct net_socket_service_event *pev)
{
	struct zsock_pollfd *pfd = &pev->event;

	receive_data(pfd->fd, pev->user_data);
}

/* Initialize TLS subsystem. */
static void tls_subsystem_init(void)
{
#if !defined(CONFIG_ENTROPY_HAS_DRIVER)
	NET_WARN("No entropy device on the system, "
		 "TLS communication is insecure!");
#endif

#if defined(MBEDTLS_SSL_CACHE_C)
	mbedtls_ssl_cache_init(&server_cache);
#endif
}

static void init_quic_service(void)
{
	k_tid_t tid;
	static struct k_thread quic_thread;

	static K_KERNEL_STACK_DEFINE(quic_thread_stack,
				     CONFIG_QUIC_SERVICE_STACK_SIZE);

	tid = k_thread_create(&quic_thread,
			      quic_thread_stack,
			      K_KERNEL_STACK_SIZEOF(quic_thread_stack),
			      (k_thread_entry_t)quic_service_thread, NULL, NULL, NULL,
			      CLAMP(CONFIG_QUIC_SERVICE_THREAD_PRIO,
				    K_HIGHEST_APPLICATION_THREAD_PRIO,
				    K_LOWEST_APPLICATION_THREAD_PRIO), 0, K_NO_WAIT);

	k_thread_name_set(tid, "quic_service");
}

static void init_quic_recovery_service(void)
{
	k_work_queue_start(&quic_recovery_work_q, quic_recovery_work_q_stack,
			   K_KERNEL_STACK_SIZEOF(quic_recovery_work_q_stack),
			   CLAMP(CONFIG_QUIC_SERVICE_THREAD_PRIO,
				 K_HIGHEST_APPLICATION_THREAD_PRIO,
				 K_LOWEST_APPLICATION_THREAD_PRIO),
			   NULL);
	k_thread_name_set(quic_recovery_work_q.thread_id, "quic_recovery");
}

/**
 * @brief Internal initialization function for QUIC library.
 *
 * Called by the network layer init procedure.
 *
 * @note This function is not exposed in a public header, as it's for internal
 * use and should therefore not be exposed to applications.
 */
void net_quic_init(void)
{
#if defined(CONFIG_NET_IPV4)
	ARRAY_FOR_EACH_PTR(quic_ipv4_pollfds, sockfd) {
		sockfd->fd = -1;
	}
#endif

#if defined(CONFIG_NET_IPV6)
	ARRAY_FOR_EACH_PTR(quic_ipv6_pollfds, sockfd) {
		sockfd->fd = -1;
	}
#endif

	tls_subsystem_init();
	init_quic_recovery_service();
	init_quic_service();

	if (quic_token_ensure_secret() != 0) {
		NET_ERR("Cannot seed address validation token secret");
	}
}

#if defined(CONFIG_QUIC_TLS_DEBUG_KEYLOG)

#define KEYLOG_PREFIX "QUIC_KEYLOG: "

/*
 * Log TLS secrets in NSS Key Log format for Wireshark decryption.
 * Format: <label> <client_random_hex> <secret_hex>
 *
 * Labels for TLS 1.3/QUIC:
 * - CLIENT_HANDSHAKE_TRAFFIC_SECRET
 * - SERVER_HANDSHAKE_TRAFFIC_SECRET
 * - CLIENT_TRAFFIC_SECRET_0
 * - SERVER_TRAFFIC_SECRET_0
 * - EXPORTER_SECRET
 */
static void quic_log_tls_secret(const char *label,
				const uint8_t *client_random,
				const uint8_t *secret,
				size_t secret_len)
{
	char line[256];
	char *p = line;

	p += snprintk(p, sizeof(line), "%s ", label);

	/* Client random (32 bytes as hex) */
	for (int i = 0; i < 32; i++) {
		p += snprintk(p, sizeof(line) - (p - line), "%02x", client_random[i]);
	}

	*p++ = ' ';

	/* Secret (as hex) */
	for (size_t i = 0; i < secret_len; i++) {
		p += snprintk(p, sizeof(line) - (p - line), "%02x", secret[i]);
	}

	*p++ = '\n';
	*p = '\0';

	printk("%s%s", KEYLOG_PREFIX, line);
}
#endif /* CONFIG_QUIC_TLS_DEBUG_KEYLOG */

ZTESTABLE_STATIC struct quic_context *quic_get_context(int sock)
{
	struct quic_context *ctx;

	ctx = zvfs_get_fd_obj(sock,
			      (const struct fd_op_vtable *)&quic_ctx_fd_op_vtable,
			      ENOENT);
	if (ctx == NULL) {
		errno = ENOENT;
		return NULL;
	}

	if (!PART_OF_ARRAY(contexts, ctx)) {
		errno = EINVAL;
		return NULL;
	}

	return ctx;
}
