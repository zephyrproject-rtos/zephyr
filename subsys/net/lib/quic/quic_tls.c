/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* TLS Alert levels */
#define TLS_ALERT_LEVEL_WARNING	1
#define TLS_ALERT_LEVEL_FATAL	2

/* TLS Alert descriptions. Used for QUIC error codes (0x100 + alert) per RFC 9001 */
#define TLS_ALERT_CLOSE_NOTIFY			0
#define TLS_ALERT_UNEXPECTED_MESSAGE		10
#define TLS_ALERT_BAD_RECORD_MAC		20
#define TLS_ALERT_HANDSHAKE_FAILURE		40
#define TLS_ALERT_CERTIFICATE_REQUIRED		116
#define TLS_ALERT_NO_APPLICATION_PROTOCOL	120

static int build_default_transport_params(struct quic_tls_context *ctx);
static int quic_derive_secret(struct quic_tls_context *ctx,
			      const uint8_t *secret,
			      const char *label,
			      uint8_t *out);
static int tls_emit_client_early_traffic_secret(struct quic_tls_context *ctx);

#define QUIC_SESSION_TICKET_NONCE_LEN 8U
#define QUIC_SESSION_TICKET_ID_LEN 32U
#define QUIC_SESSION_TICKET_LIFETIME_SEC 86400U
#define QUIC_SESSION_TICKET_CACHE_SIZE 8U
/* RFC 8446 8.2: window around the expected ticket age within which a 0-RTT
 * resumption is considered fresh enough to accept early data.
 */
#define QUIC_SESSION_TICKET_AGE_WINDOW_MS 10000U
/* RFC 9001 4.6.1: in QUIC the NewSessionTicket early_data extension
 * max_early_data_size MUST be 0xffffffff. The real amount of early data a
 * client may send is bounded by the connection's flow-control limits
 * (transport parameters), not by this field. A client MUST treat any other
 * value as a connection error. The server's configured value is only an
 * enable signal used to decide whether to offer 0-RTT on issued tickets.
 */
#define QUIC_TLS_EARLY_DATA_SENTINEL 0xFFFFFFFFU
/* Maximum negotiated ALPN protocol name remembered per server ticket so that
 * 0-RTT can be refused if a resuming ClientHello negotiates a different ALPN
 * (RFC 8446 4.2.11 / RFC 9001 4.6.1). Longer names disable 0-RTT for the
 * ticket rather than being truncated.
 */
#define QUIC_SESSION_TICKET_ALPN_MAX_LEN 32U
/* Wire bytes the ClientHello writes between the pre_shared_key identities field
 * and the first PskBinderEntry value: a 2-byte binders vector length plus a
 * 1-byte binder length prefix. RFC 8446 4.2.11.2 computes the binder over the
 * ClientHello truncated at the end of the identities field, i.e. before these
 * bytes, so the transcript ends this many bytes before the binder value.
 */
#define QUIC_TLS_PSK_BINDERS_HEADER_LEN 3U

struct quic_server_ticket_entry {
	uint8_t ticket[QUIC_SESSION_TICKET_ID_LEN];
	uint8_t psk[QUIC_MAX_RESUMPTION_PSK_LEN];
	uint64_t issued_at_ms;
	uint32_t ticket_lifetime;
	uint32_t ticket_age_add;
	uint32_t max_early_data_size;
	uint16_t cipher_suite;
	uint16_t ticket_len;
	uint16_t psk_len;
	bool valid;
	/* Negotiated ALPN when the ticket was issued (empty if none). A resuming
	 * ClientHello that negotiates a different ALPN must not get 0-RTT.
	 */
	char negotiated_alpn[QUIC_SESSION_TICKET_ALPN_MAX_LEN];
};

static struct quic_server_ticket_entry quic_server_ticket_cache[QUIC_SESSION_TICKET_CACHE_SIZE];
static uint8_t quic_server_ticket_cache_replace_idx;
static K_MUTEX_DEFINE(quic_server_ticket_cache_lock);

static bool quic_0rtt_enabled(void)
{
	return IS_ENABLED(CONFIG_QUIC_0RTT);
}

/**
 * Add intermediate certificate to chain by sec_tag
 */
static int quic_tls_add_cert_chain(struct quic_tls_context *ctx,
				   sec_tag_t tag)
{
	if (ctx == NULL) {
		return -EINVAL;
	}

	if (ctx->cert_chain_count >= CONFIG_QUIC_TLS_MAX_CERT_CHAIN_DEPTH) {
		return -ENOBUFS;
	}

	for (size_t i = 0; i < ctx->cert_chain_count; i++) {
		if (ctx->cert_chain_tags[i] == tag) {
			/* Tag already in chain, ignore */
			return 0;
		}
	}

	ctx->cert_chain_tags[ctx->cert_chain_count] = tag;
	ctx->cert_chain_count++;

	return 0;
}

/**
 * Delete intermediate certificate from chain by sec_tag
 */
static int quic_tls_del_cert_chain(struct quic_tls_context *ctx,
				   const sec_tag_t *tag)
{
	if (ctx == NULL) {
		return -EINVAL;
	}

	if (tag == NULL) {
		/* Clear entire chain if tag is NULL */
		ctx->cert_chain_count = 0;
		return 0;
	}

	/* Find and remove the specified tag */
	for (size_t i = 0; i < ctx->cert_chain_count; i++) {
		if (ctx->cert_chain_tags[i] == *tag) {
			/* Shift remaining tags down */
			for (size_t j = i; j < ctx->cert_chain_count - 1; j++) {
				ctx->cert_chain_tags[j] = ctx->cert_chain_tags[j + 1];
			}

			ctx->cert_chain_count--;
			return 0;
		}
	}

	return -ENOENT;
}

#if defined(MBEDTLS_PK_PARSE_C)
static bool check_key_type(const mbedtls_pk_context *pk)
{
	psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_type_t key_type;
	psa_algorithm_t alg;
	bool st = false;
	int ret;

	ret = mbedtls_pk_get_psa_attributes(pk, PSA_KEY_USAGE_SIGN_HASH, &attributes);
	if (ret != 0) {
		/* key doesn't support signing at all */
		goto error;
	}

	key_type = psa_get_key_type(&attributes);
	alg = psa_get_key_algorithm(&attributes);

	if (!PSA_KEY_TYPE_IS_ECC(key_type) || !PSA_ALG_IS_ECDSA(alg)) {
		/* not an ECDSA-capable key */
		psa_reset_key_attributes(&attributes);
		goto error;
	}

	psa_reset_key_attributes(&attributes);
	st = true;

error:
	return st;
}
#endif /* MBEDTLS_PK_PARSE_C */

static int quic_tls_effective_verify_level(const struct quic_tls_context *ctx)
{
	if (ctx->options.verify_level != -1) {
		return ctx->options.verify_level;
	}

	if (ctx->ep != NULL && !ctx->ep->is_server) {
		return MBEDTLS_SSL_VERIFY_REQUIRED;
	}

	return MBEDTLS_SSL_VERIFY_NONE;
}

#if defined(MBEDTLS_X509_CRT_PARSE_C)
/* Add the certificates that follow the first one in the certificate list of
 * a Certificate message to the chain of the peer: they are what leads from
 * its certificate to a trusted one. The message was checked by
 * parse_certificate(). The certificates are read in place, so the chain is
 * freed before the message goes away. One that cannot be read ends the chain
 * there, and the verification decides whether what there is will do.
 */
static void add_peer_chain_certificates(mbedtls_x509_crt *chain, const uint8_t *msg,
					size_t msg_len)
{
	size_t pos = 1U + msg[0]; /* Request context */
	size_t list_end;
	int i = 0;

	list_end = pos + 3U + sys_get_be24(&msg[pos]);
	if (list_end > msg_len) {
		return;
	}

	pos += 3U;

	while (pos + 3U <= list_end) {
		size_t cert_len = sys_get_be24(&msg[pos]);
		int ret;

		pos += 3U;
		if (cert_len + 2U > list_end - pos) {
			return;
		}

		/* The first certificate is the one of the peer itself, which
		 * the limit does not count, as for a chain of our own.
		 */
		if (i > CONFIG_QUIC_TLS_MAX_CERT_CHAIN_DEPTH) {
			NET_DBG("Peer certificate chain cut after %d certificates", i - 1);
			return;
		}

		if (i > 0) {
			ret = mbedtls_x509_crt_parse_der_nocopy(chain, &msg[pos], cert_len);
			if (ret != 0) {
				NET_DBG("Failed to parse certificate %d of the peer: -0x%04x",
					i, -ret);
				return;
			}
		}

		pos += cert_len;
		pos += 2U + sys_get_be16(&msg[pos]); /* Extensions */
		i++;
	}
}
#endif /* MBEDTLS_X509_CRT_PARSE_C */

/*
 * Verify peer certificate using mbedtls
 * Called when processing Certificate message from peer
 */
static int verify_peer_certificate(struct quic_tls_context *ctx,
				   const uint8_t *cert_data, size_t cert_len,
				   const uint8_t *msg, size_t msg_len)
{
#if defined(MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_x509_crt peer_crt;
	uint32_t flags = 0;
	int verify_level = quic_tls_effective_verify_level(ctx);
	int ret;
	psa_key_attributes_t pk_attr = PSA_KEY_ATTRIBUTES_INIT;
	mbedtls_svc_key_id_t pub_key_id = MBEDTLS_SVC_KEY_ID_INIT;
	psa_status_t status;
	size_t pubkey_len = 0;

	mbedtls_x509_crt_init(&peer_crt);

	/* Parse peer certificate */
	ret = mbedtls_x509_crt_parse_der(&peer_crt, cert_data, cert_len);
	if (ret != 0) {
		NET_DBG("Failed to parse peer certificate: -0x%04x", -ret);
		ret = -EINVAL;
		goto out;
	}

	add_peer_chain_certificates(&peer_crt, msg, msg_len);

	/* Verify against CA chain if available */
	if (ctx->ca_cert) {
		const char *cn = NULL;

		/* Match the certificate against the name we asked for. Only a
		 * client has a name to check; a server authenticates its peer
		 * by the certificate alone.
		 */
		if (!ctx->ep->is_server && ctx->options.hostname[0] != '\0') {
			cn = ctx->options.hostname;
		} else if (!ctx->ep->is_server &&
			   verify_level == MBEDTLS_SSL_VERIFY_REQUIRED) {
			NET_WARN("No TLS_HOSTNAME set, peer certificate is accepted for "
				 "any name it was issued for");
		}

		ret = mbedtls_x509_crt_verify(&peer_crt, &ctx->ca_chain, NULL,
					      cn, &flags, NULL, NULL);
		if (ret != 0) {
			NET_WARN("Certificate verification failed: -0x%04x, flags=0x%08x",
				 -ret, flags);

			if (verify_level == MBEDTLS_SSL_VERIFY_REQUIRED) {
				ret = -EACCES;
				goto out;
			}

			ret = 0;
		}
	} else {
		if (verify_level == MBEDTLS_SSL_VERIFY_REQUIRED) {
			NET_WARN("No CA certificate configured for required peer verification");
			ret = -EACCES;
			goto out;
		}

		NET_WARN("No CA certificate configured, skipping verification");
	}

	/* Extract peer's public key for signature verification */
	status = mbedtls_pk_get_psa_attributes(&peer_crt.pk,
					       PSA_KEY_USAGE_VERIFY_HASH,
					       &pk_attr);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to get PSA attributes from peer cert pk: %d", status);
		goto out;
	}

	/* Check it's actually an ECC key */
	if (!PSA_KEY_TYPE_IS_ECC(psa_get_key_type(&pk_attr))) {
		NET_DBG("Peer certificate public key is not ECC");
		psa_reset_key_attributes(&pk_attr);
		goto out;
	}

	status = mbedtls_pk_import_into_psa(&peer_crt.pk, &pk_attr, &pub_key_id);
	psa_reset_key_attributes(&pk_attr);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to import peer public key into PSA: %d", status);
		goto out;
	}

	/* psa_export_public_key gives uncompressed point: 04 || X || Y */
	status = psa_export_public_key(pub_key_id,
				       ctx->peer_public_key,
				       sizeof(ctx->peer_public_key),
				       &pubkey_len);
	psa_destroy_key(pub_key_id);

	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to export peer public key: %d", status);
		goto out;
	}

	ctx->peer_public_key_len = pubkey_len;
	NET_DBG("Extracted peer public key, len=%zu", pubkey_len);

out:
	mbedtls_x509_crt_free(&peer_crt);
	return ret;
#else
	return -ENOTSUP;
#endif
}

/* Helper to update transcript hash */
static int transcript_update(struct quic_tls_context *ctx,
			     const uint8_t *data, size_t len)
{
	psa_status_t status;

	/* Also keep raw copy for debugging/verification */
	if (ctx->transcript_len + len > sizeof(ctx->transcript_buffer)) {
		NET_DBG("Transcript buffer overflow");
		return -ENOBUFS;
	}

	memcpy(&ctx->transcript_buffer[ctx->transcript_len], data, len);
	ctx->transcript_len += len;

	status = psa_hash_update(&ctx->ks.transcript_hash, data, len);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to update transcript hash (%d)", status);
		return -EIO;
	}

	return 0;
}

/* Get current transcript hash value */
static int transcript_hash_get(struct quic_tls_context *ctx,
			       uint8_t *hash, size_t *hash_len)
{
	psa_hash_operation_t clone = PSA_HASH_OPERATION_INIT;
	psa_status_t status;

	/* Clone the operation to get intermediate hash */
	status = psa_hash_clone(&ctx->ks.transcript_hash, &clone);
	if (status != PSA_SUCCESS) {
		return -EIO;
	}

	status = psa_hash_finish(&clone, hash, ctx->ks.hash_len, hash_len);
	if (status != PSA_SUCCESS) {
		psa_hash_abort(&clone);
		return -EIO;
	}

	return 0;
}

static int tls_cipher_suite_hash_params(uint16_t cipher_suite,
					psa_algorithm_t *hash_alg,
					size_t *hash_len)
{
	switch (cipher_suite) {
	case TLS_AES_128_GCM_SHA256:
	case TLS_CHACHA20_POLY1305_SHA256:
		*hash_alg = PSA_ALG_SHA_256;
		*hash_len = 32;
		return 0;
	case TLS_AES_256_GCM_SHA384:
		*hash_alg = PSA_ALG_SHA_384;
		*hash_len = 48;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static bool tls_external_psk_cipher_supported(uint16_t cipher_suite)
{
	return cipher_suite == TLS_AES_128_GCM_SHA256;
}

/*
 * Check a cipher suite against the list the application set with
 * TLS_CIPHERSUITE_LIST. An empty list means the application did not restrict
 * anything, so every suite we implement is allowed.
 */
static bool tls_suite_allowed(const struct quic_tls_context *ctx, uint16_t cipher_suite)
{
	if (ctx->options.ciphersuites[0] == 0) {
		return true;
	}

	ARRAY_FOR_EACH(ctx->options.ciphersuites, i) {
		if (ctx->options.ciphersuites[i] == 0) {
			break;
		}

		if ((uint16_t)ctx->options.ciphersuites[i] == cipher_suite) {
			return true;
		}
	}

	return false;
}

/*
 * Check a cipher suite against those offered in the ClientHello we sent.
 * The offer can be narrower than the configured list: an external PSK
 * excludes suites whose hash does not match the key.
 */
static bool tls_suite_offered(const struct quic_tls_context *ctx, uint16_t cipher_suite)
{
	for (uint8_t i = 0; i < ctx->offered_suite_count; i++) {
		if (ctx->offered_suites[i] == cipher_suite) {
			return true;
		}
	}

	return false;
}

static int tls_compute_hmac(psa_algorithm_t hash_alg,
			    const uint8_t *key, size_t key_len,
			    const uint8_t *data, size_t data_len,
			    uint8_t *out, size_t out_size, size_t *out_len)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hmac_key_id = 0;
	psa_status_t status;

	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_HMAC(hash_alg));
	psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);

	status = psa_import_key(&attr, key, key_len, &hmac_key_id);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to import HMAC key: %d", status);
		return -EIO;
	}

	status = psa_mac_compute(hmac_key_id, PSA_ALG_HMAC(hash_alg),
				 data, data_len,
				 out, out_size, out_len);
	psa_destroy_key(hmac_key_id);

	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to compute HMAC: %d", status);
		return -EIO;
	}

	return 0;
}

static int tls_compute_psk_binder(const uint8_t *psk, size_t psk_len,
				  bool resumption,
				  psa_algorithm_t hash_alg,
				  size_t hash_len,
				  const uint8_t *truncated_ch,
				  size_t truncated_ch_len,
				  uint8_t *binder, size_t binder_len)
{
	/* RFC 8446 Section 7.1: the binder key label depends on where the
	 * PSK came from - "res binder" for a session ticket PSK and
	 * "ext binder" for an externally provisioned one.
	 */
	const char *label = resumption ? TLS13_LABEL_RES_BINDER : TLS13_LABEL_EXT_BINDER;
	uint8_t early_secret[QUIC_HASH_MAX_LEN];
	uint8_t binder_key[QUIC_HASH_MAX_LEN];
	uint8_t finished_key[QUIC_HASH_MAX_LEN];
	uint8_t transcript_hash[QUIC_HASH_MAX_LEN];
	uint8_t empty_hash[QUIC_HASH_MAX_LEN];
	size_t empty_hash_len;
	size_t transcript_hash_len;
	size_t computed_len;
	psa_status_t status;
	int ret;

	if (binder_len < hash_len) {
		return -ENOBUFS;
	}

	status = psa_hash_compute(hash_alg, NULL, 0,
				  empty_hash, sizeof(empty_hash),
				  &empty_hash_len);
	if (status != PSA_SUCCESS) {
		return -EIO;
	}

	ret = quic_hkdf_extract_ex(hash_alg, NULL, 0,
				   psk, psk_len,
				   early_secret, hash_len);
	if (ret != 0) {
		goto cleanup;
	}

	ret = quic_hkdf_expand_label_ex(hash_alg,
					early_secret, hash_len,
					(const uint8_t *)label, strlen(label),
					empty_hash, empty_hash_len,
					binder_key, hash_len);
	if (ret != 0) {
		goto cleanup;
	}

	ret = quic_hkdf_expand_label_ex(hash_alg,
					binder_key, hash_len,
					(const uint8_t *)TLS13_LABEL_FINISHED,
					strlen(TLS13_LABEL_FINISHED),
					NULL, 0,
					finished_key, hash_len);
	if (ret != 0) {
		goto cleanup;
	}

	status = psa_hash_compute(hash_alg,
				  truncated_ch, truncated_ch_len,
				  transcript_hash, sizeof(transcript_hash),
				  &transcript_hash_len);
	if (status != PSA_SUCCESS) {
		ret = -EIO;
		goto cleanup;
	}

	ret = tls_compute_hmac(hash_alg, finished_key, hash_len,
			       transcript_hash, transcript_hash_len,
			       binder, binder_len, &computed_len);
	if (ret != 0) {
		goto cleanup;
	}

	if (computed_len != hash_len) {
		ret = -EIO;
	}

cleanup:
	/* The intermediate PSK-derived key material must not linger on the
	 * stack after the binder is computed.
	 */
	crypto_zero(early_secret, sizeof(early_secret));
	crypto_zero(binder_key, sizeof(binder_key));
	crypto_zero(finished_key, sizeof(finished_key));

	return ret;
}

static int tls_derive_resumption_psk(struct quic_tls_context *ctx,
				     const uint8_t *ticket_nonce,
				     size_t ticket_nonce_len,
				     uint8_t *psk,
				     size_t psk_size)
{
	if (ctx->resumption_master_secret_len == 0U) {
		return -EINVAL;
	}

	if (psk_size < ctx->ks.hash_len) {
		return -ENOBUFS;
	}

	return quic_hkdf_expand_label_ex(ctx->ks.hash_alg,
					 ctx->resumption_master_secret,
					 ctx->resumption_master_secret_len,
					 (const uint8_t *)TLS13_LABEL_RESUMPTION,
					 strlen(TLS13_LABEL_RESUMPTION),
					 ticket_nonce, ticket_nonce_len,
					 psk, ctx->ks.hash_len);
}

static uint32_t tls_client_ticket_age(const struct quic_tls_context *ctx)
{
	uint64_t now_ms;
	uint64_t age_ms;

	if (!ctx->session_state_valid) {
		return 0U;
	}

	now_ms = k_uptime_get();
	if (now_ms <= ctx->session_state.issue_time_ms) {
		age_ms = 0U;
	} else {
		age_ms = now_ms - ctx->session_state.issue_time_ms;
	}

	if (age_ms > UINT32_MAX) {
		age_ms = UINT32_MAX;
	}

	return (uint32_t)age_ms + ctx->session_state.ticket_age_add;
}

static bool tls_server_ticket_entry_expired(const struct quic_server_ticket_entry *entry)
{
	uint64_t age_ms;

	if (!entry->valid) {
		return true;
	}

	age_ms = k_uptime_get() - entry->issued_at_ms;

	return age_ms > ((uint64_t)entry->ticket_lifetime * MSEC_PER_SEC);
}

ZTESTABLE_STATIC bool tls_server_ticket_cache_lookup(const uint8_t *ticket, size_t ticket_len,
						     struct quic_server_ticket_entry *match)
{
	bool found = false;

	k_mutex_lock(&quic_server_ticket_cache_lock, K_FOREVER);

	for (size_t i = 0; i < ARRAY_SIZE(quic_server_ticket_cache); i++) {
		struct quic_server_ticket_entry *entry = &quic_server_ticket_cache[i];

		if (!entry->valid) {
			continue;
		}

		if (tls_server_ticket_entry_expired(entry)) {
			entry->valid = false;
			crypto_zero(entry->psk, sizeof(entry->psk));
			continue;
		}

		if (entry->ticket_len == ticket_len &&
		    mbedtls_ct_memcmp(entry->ticket, ticket, ticket_len) == 0) {
			if (match != NULL) {
				*match = *entry;
			}
			found = true;
			break;
		}
	}

	k_mutex_unlock(&quic_server_ticket_cache_lock);

	return found;
}

ZTESTABLE_STATIC int tls_server_ticket_cache_store(const uint8_t *ticket, size_t ticket_len,
					 const uint8_t *psk, size_t psk_len,
					 uint16_t cipher_suite,
					 uint32_t ticket_lifetime,
					 uint32_t ticket_age_add,
					 uint32_t max_early_data_size,
					 const char *alpn)
{
	struct quic_server_ticket_entry *entry;

	if (ticket_len > QUIC_SESSION_TICKET_ID_LEN || psk_len > QUIC_MAX_RESUMPTION_PSK_LEN) {
		return -ENOBUFS;
	}

	k_mutex_lock(&quic_server_ticket_cache_lock, K_FOREVER);

	entry = &quic_server_ticket_cache[quic_server_ticket_cache_replace_idx];
	quic_server_ticket_cache_replace_idx =
		(quic_server_ticket_cache_replace_idx + 1U) % ARRAY_SIZE(quic_server_ticket_cache);

	memset(entry, 0, sizeof(*entry));
	memcpy(entry->ticket, ticket, ticket_len);
	memcpy(entry->psk, psk, psk_len);
	entry->issued_at_ms = k_uptime_get();
	entry->ticket_lifetime = ticket_lifetime;
	entry->ticket_age_add = ticket_age_add;
	entry->max_early_data_size = max_early_data_size;
	entry->cipher_suite = cipher_suite;
	entry->ticket_len = ticket_len;
	entry->psk_len = psk_len;
	entry->valid = true;

	/* Remember the negotiated ALPN so 0-RTT can be refused on a resuming
	 * ClientHello that negotiates a different one. A name that does not fit
	 * is left empty, which disables 0-RTT for this ticket rather than
	 * risking a truncated match.
	 */
	if (alpn != NULL && strlen(alpn) < sizeof(entry->negotiated_alpn)) {
		strcpy(entry->negotiated_alpn, alpn);
	}

	k_mutex_unlock(&quic_server_ticket_cache_lock);

	return 0;
}

/* Invalidate a server session ticket so it can only be used once. Called after
 * the PSK binder is verified, making resumption (and hence 0-RTT) single-use:
 * a replayed ClientHello will no longer find the ticket (RFC 8446 8.1).
 *
 * Note: the lookup (during ClientHello parsing) and this consume are separate
 * locked operations. Their single-use guarantee relies on QUIC packets being
 * processed one at a time on the quic_service thread, so a replayed ClientHello
 * is only handled after the original has already consumed the ticket. If packet
 * processing ever becomes multi-threaded, the lookup and consume must be merged
 * into a single atomic claim.
 */
ZTESTABLE_STATIC void tls_server_ticket_cache_consume(const uint8_t *ticket, size_t ticket_len)
{
	k_mutex_lock(&quic_server_ticket_cache_lock, K_FOREVER);

	for (size_t i = 0; i < ARRAY_SIZE(quic_server_ticket_cache); i++) {
		struct quic_server_ticket_entry *entry = &quic_server_ticket_cache[i];

		if (entry->valid && entry->ticket_len == ticket_len &&
		    mbedtls_ct_memcmp(entry->ticket, ticket, ticket_len) == 0) {
			entry->valid = false;
			crypto_zero(entry->psk, sizeof(entry->psk));
			break;
		}
	}

	k_mutex_unlock(&quic_server_ticket_cache_lock);
}

/* RFC 8446 8.2: a resumed 0-RTT is only fresh enough to accept early data if
 * the age the client reports for the ticket is close to the age the server
 * expects. Returns true when the reported age is within the allowed window.
 */
ZTESTABLE_STATIC bool tls_ticket_age_acceptable(uint64_t issued_at_ms,
						uint32_t ticket_age_add,
						uint32_t obfuscated_ticket_age,
						uint64_t now_ms)
{
	uint32_t reported_age_ms = obfuscated_ticket_age - ticket_age_add;
	uint64_t actual_age_ms = (now_ms > issued_at_ms) ? (now_ms - issued_at_ms) : 0U;
	uint64_t diff;

	if ((uint64_t)reported_age_ms > actual_age_ms) {
		diff = (uint64_t)reported_age_ms - actual_age_ms;
	} else {
		diff = actual_age_ms - (uint64_t)reported_age_ms;
	}

	return diff <= QUIC_SESSION_TICKET_AGE_WINDOW_MS;
}

static int tls_derive_resumption_master_secret(struct quic_tls_context *ctx)
{
	int ret;

	if (ctx->resumption_master_secret_len == ctx->ks.hash_len &&
	    ctx->resumption_master_secret_len != 0U) {
		return 0;
	}

	ret = quic_derive_secret(ctx, ctx->ks.master_secret, TLS13_LABEL_RES_MASTER,
				 ctx->resumption_master_secret);
	if (ret != 0) {
		return ret;
	}

	ctx->resumption_master_secret_len = ctx->ks.hash_len;

	return 0;
}

static int quic_tls_get_session_state(struct quic_tls_context *ctx,
				      struct quic_session_state *state)
{
	if (!ctx->session_state_valid) {
		return -ENOENT;
	}

	*state = ctx->session_state;
	if (!quic_0rtt_enabled()) {
		state->max_early_data_size = 0U;
	}

	return 0;
}

static void quic_tls_snapshot_session_transport_params(struct quic_tls_context *ctx)
{
	struct quic_endpoint *ep = ctx->ep;
	struct quic_session_transport_params *params = &ctx->session_state.transport_params;

	memset(params, 0, sizeof(*params));

	if (ep == NULL || !ep->peer_params.parsed) {
		return;
	}

	params->valid = true;
	params->initial_max_data = ep->peer_params.initial_max_data;
	params->initial_max_stream_data_bidi_local =
		ep->peer_params.initial_max_stream_data_bidi_local;
	params->initial_max_stream_data_bidi_remote =
		ep->peer_params.initial_max_stream_data_bidi_remote;
	params->initial_max_stream_data_uni = ep->peer_params.initial_max_stream_data_uni;
	params->initial_max_streams_bidi = ep->peer_params.initial_max_streams_bidi;
	params->initial_max_streams_uni = ep->peer_params.initial_max_streams_uni;
	params->max_idle_timeout = ep->peer_params.max_idle_timeout;
	params->max_udp_payload_size = ep->peer_params.max_udp_payload_size;
}

static void quic_tls_restore_session_transport_params(struct quic_tls_context *ctx)
{
	struct quic_endpoint *ep = ctx->ep;
	const struct quic_session_transport_params *params = &ctx->session_state.transport_params;

	if (ep == NULL || !params->valid) {
		return;
	}

	ep->peer_params.initial_max_data = params->initial_max_data;
	ep->peer_params.initial_max_stream_data_bidi_local =
		params->initial_max_stream_data_bidi_local;
	ep->peer_params.initial_max_stream_data_bidi_remote =
		params->initial_max_stream_data_bidi_remote;
	ep->peer_params.initial_max_stream_data_uni = params->initial_max_stream_data_uni;
	ep->peer_params.initial_max_streams_bidi = params->initial_max_streams_bidi;
	ep->peer_params.initial_max_streams_uni = params->initial_max_streams_uni;
	ep->peer_params.max_streams_bidi = params->initial_max_streams_bidi;
	ep->peer_params.max_streams_uni = params->initial_max_streams_uni;
	ep->peer_params.max_idle_timeout = params->max_idle_timeout;
	ep->peer_params.max_udp_payload_size = params->max_udp_payload_size;
	ep->peer_params.parsed = true;
	ep->tx_fc.max_data = params->initial_max_data;
}

static int quic_tls_set_session_state(struct quic_tls_context *ctx,
				      const struct quic_session_state *state)
{
	if (ctx->ep->is_server) {
		return -EINVAL;
	}

	if (state->version != QUIC_SESSION_STATE_VERSION) {
		return -EINVAL;
	}

	if (state->ticket_len == 0U || state->ticket_len > QUIC_MAX_SESSION_TICKET_LEN ||
	    state->psk_len == 0U || state->psk_len > QUIC_MAX_RESUMPTION_PSK_LEN) {
		return -EINVAL;
	}

	if (state->transport_params.valid &&
	    state->transport_params.max_udp_payload_size < 1200U) {
		return -EINVAL;
	}

	ctx->session_state = *state;
	if (!quic_0rtt_enabled()) {
		ctx->session_state.max_early_data_size = 0U;
	}
	ctx->session_state_valid = true;
	ctx->psk = ctx->session_state.psk;
	ctx->psk_len = ctx->session_state.psk_len;
	ctx->psk_identity = ctx->session_state.ticket;
	ctx->psk_identity_len = ctx->session_state.ticket_len;
	ctx->psk_configured = true;
	ctx->psk_is_resumption = true;
	quic_tls_restore_session_transport_params(ctx);

	return 0;
}

/*
 * Derive-Secret (RFC 8446 Section 7.1)
 * Derive-Secret(Secret, Label, Messages) =
 *     HKDF-Expand-Label(Secret, Label, Transcript-Hash(Messages), Hash.length)
 */
static int quic_derive_secret(struct quic_tls_context *ctx,
			      const uint8_t *secret,
			      const char *label,
			      uint8_t *out)
{
	uint8_t transcript[QUIC_HASH_MAX_LEN];
	size_t transcript_len;
	int ret;

	ret = transcript_hash_get(ctx, transcript, &transcript_len);
	if (ret != 0) {
		return ret;
	}

	return quic_hkdf_expand_label_ex(ctx->ks.hash_alg,
					 secret, ctx->ks.hash_len,
					 (const uint8_t *)label, strlen(label),
					 transcript, transcript_len,
					 out, ctx->ks.hash_len);
}

/* Derive secret using a provided transcript hash (not the current one) */
static int quic_derive_secret_ex(struct quic_tls_context *ctx,
				 const uint8_t *secret,
				 const char *label,
				 const uint8_t *transcript,
				 size_t transcript_len,
				 uint8_t *out)
{
	return quic_hkdf_expand_label_ex(ctx->ks.hash_alg,
					 secret, ctx->ks.hash_len,
					 (const uint8_t *)label, strlen(label),
					 transcript, transcript_len,
					 out, ctx->ks.hash_len);
}

static int tls_emit_client_early_traffic_secret(struct quic_tls_context *ctx)
{
	uint8_t client_early_traffic_secret[QUIC_HASH_MAX_LEN];
	int ret;

	if (!quic_0rtt_enabled() || ctx->secret_cb == NULL) {
		return 0;
	}

	if ((!ctx->ep->is_server && !ctx->early_data_offered) ||
	    (ctx->ep->is_server && !ctx->early_data_accepted)) {
		return 0;
	}

	ret = quic_derive_secret(ctx, ctx->ks.early_secret,
				 TLS13_LABEL_C_E_TRAFFIC,
				 client_early_traffic_secret);
	if (ret == 0) {
		ret = ctx->secret_cb(ctx->user_data, QUIC_SECRET_LEVEL_EARLY,
				     client_early_traffic_secret,
				     client_early_traffic_secret,
				     ctx->ks.hash_len);
	}

	crypto_zero(client_early_traffic_secret, sizeof(client_early_traffic_secret));

	return ret;
}

/*
 * Generate an ephemeral ECDH key pair for a specific named group into the
 * provided key id / public-key buffer.
 */
static int generate_ecdh_keypair_group(uint16_t group, psa_key_id_t *key_id,
				       uint8_t *pub, size_t pub_size, size_t *pub_len)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;

	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_DERIVE);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDH);

	if (group == MBEDTLS_SSL_IANA_TLS_GROUP_X25519) {
		psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_MONTGOMERY));
		psa_set_key_bits(&attr, 255);
	} else if (group == MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1) {
		psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
		psa_set_key_bits(&attr, 256);
	} else {
		return -ENOTSUP;
	}

	status = psa_generate_key(&attr, key_id);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to generate ECDH key for group 0x%04x (%d)", group, status);
		return -EIO;
	}

	status = psa_export_public_key(*key_id, pub, pub_size, pub_len);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to export public key (%d)", status);
		psa_destroy_key(*key_id);
		*key_id = 0;
		return -EIO;
	}

	return 0;
}

/*
 * Generate ECDH key pair for the context's selected group into ctx->ecdh_*.
 * Used by the server (for the client-selected group) and as the client's
 * primary offer.
 */
static int generate_ecdh_keypair(struct quic_tls_context *ctx)
{
	uint16_t group = ctx->ks.key_exchange_group;
	int ret;

	if (group != MBEDTLS_SSL_IANA_TLS_GROUP_X25519 &&
	    group != MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1) {
		/* Default to secp256r1 for client-initiated connections */
		group = MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1;
		ctx->ks.key_exchange_group = group;
	}

	ret = generate_ecdh_keypair_group(group, &ctx->ecdh_key_id,
					  ctx->ecdh_public_key,
					  sizeof(ctx->ecdh_public_key),
					  &ctx->ecdh_public_key_len);
	if (ret != 0) {
		return ret;
	}

	NET_DBG("Generated ECDH keypair for group 0x%04x, pubkey len %zu",
		group, ctx->ecdh_public_key_len);

	return 0;
}

/*
 * Compute ECDH shared secret
 */
static int compute_shared_secret(struct quic_tls_context *ctx)
{
	psa_status_t status;
	size_t secret_len;

	NET_DBG("Computing shared secret: our key_id=%u, peer_pubkey_len=%zu, group=0x%04x",
		(unsigned int)ctx->ecdh_key_id, ctx->peer_public_key_len,
		ctx->ks.key_exchange_group);

	if (ctx->peer_public_key_len == 0) {
		NET_DBG("Peer public key not set!");
		return -EINVAL;
	}

	status = psa_raw_key_agreement(PSA_ALG_ECDH,
				       ctx->ecdh_key_id,
				       ctx->peer_public_key,
				       ctx->peer_public_key_len,
				       ctx->shared_secret,
				       sizeof(ctx->shared_secret),
				       &secret_len);
	if (status != PSA_SUCCESS) {
		NET_DBG("ECDH key agreement failed (%d)", status);
		return -EIO;
	}

	/* The ephemeral private key has no use after the key agreement.
	 * Release it now instead of holding its key slot for the lifetime
	 * of the connection.
	 */
	(void)psa_destroy_key(ctx->ecdh_key_id);
	ctx->ecdh_key_id = 0;

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_HEXDUMP_DBG(ctx->shared_secret, secret_len, "ECDH shared secret:");
	}

	return 0;
}

static const char *cipher_suite_name(uint16_t suite)
{
	if (suite == TLS_AES_128_GCM_SHA256) {
		return "TLS_AES_128_GCM_SHA256";
	} else if (suite == TLS_AES_256_GCM_SHA384) {
		return "TLS_AES_256_GCM_SHA384";
	} else if (suite == TLS_CHACHA20_POLY1305_SHA256) {
		return "TLS_CHACHA20_POLY1305_SHA256";
	} else {
		return "Unknown";
	}
}

static const char *key_group_name(uint16_t group)
{
	if (group == MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1) {
		return "secp256r1";
	} else if (group == MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1) {
		return "secp384r1";
	} else if (group == MBEDTLS_SSL_IANA_TLS_GROUP_SECP521R1) {
		return "secp521r1";
	} else if (group == MBEDTLS_SSL_IANA_TLS_GROUP_X25519) {
		return "x25519";
	} else if (group == MBEDTLS_SSL_IANA_TLS_GROUP_X448) {
		return "x448";
	} else {
		return "Unknown";
	}
}

static void check_alpn_list(struct quic_tls_context *ctx,
			    const uint8_t *data,
			    size_t alpn_pos,
			    uint8_t proto_len)
{
	for (int i = 0; ctx->options.alpn_list[i] != NULL; i++) {
		size_t our_len = strlen(ctx->options.alpn_list[i]);

		if (our_len == proto_len &&
		    memcmp(&data[alpn_pos], ctx->options.alpn_list[i], proto_len) == 0) {
			ctx->negotiated_alpn = ctx->options.alpn_list[i];

			if (IS_ENABLED(CONFIG_QUIC_LOG_LEVEL_DBG)) {
				struct quic_endpoint *ep = CONTAINER_OF(ctx,
									struct quic_endpoint,
									crypto.tls);
				struct quic_context *quic_ctx = quic_find_context(ep);

				NET_DBG("[%p] ALPN negotiated: %s",
					quic_ctx, ctx->negotiated_alpn);
			}

			break;
		}
	}
}

static bool handle_key_share_ext(struct quic_tls_context *ctx,
				 uint16_t group,
				 const uint8_t *key,
				 size_t key_len,
				 size_t shares_pos,
				 size_t shares_end)
{
	/* Support both x25519 (preferred) and secp256r1 */
	if (group == MBEDTLS_SSL_IANA_TLS_GROUP_X25519) {
		/* x25519 key is always 32 bytes */
		if (key_len == 32 &&
		    shares_pos + 4 + key_len <= shares_end) {
			memcpy(ctx->peer_public_key, key, key_len);
			ctx->peer_public_key_len = key_len;
			ctx->ks.key_exchange_group = group;
			NET_DBG("Selected x25519 key exchange");
			return true;
		}
	} else if (group == MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1) {
		/* secp256r1 uncompressed point is 65 bytes (04 || x || y) */
		if (key_len <= sizeof(ctx->peer_public_key) &&
		    shares_pos + 4 + key_len <= shares_end) {
			memcpy(ctx->peer_public_key, key, key_len);
			ctx->peer_public_key_len = key_len;
			ctx->ks.key_exchange_group = group;
			NET_DBG("Selected secp256r1 key exchange");
			return true;
		}
	}

	return false;
}

/*
 * Parse ClientHello message
 */
/* Result of parsing the pre_shared_key ClientHello extension. */
struct quic_psk_offer {
	bool matched_session_ticket;
	bool verified_binder;
	uint32_t matched_max_early_data_size;
	uint32_t obfuscated_ticket_age;
	struct quic_server_ticket_entry matched_entry;
};

/*
 * Parse the pre_shared_key ClientHello extension: locate a matching PSK
 * identity (an external PSK or a cached session ticket) and verify its binder
 * against the truncated ClientHello transcript. On a verified match the
 * resumption PSK is installed into ctx and the outcome is reported through
 * "offer" so the caller can apply the resumption/0-RTT policy. Returns 0 on
 * success (including "no matching identity"), or a negative error on a
 * malformed extension or binder failure.
 */
static int parse_pre_shared_key_ext(struct quic_tls_context *ctx,
				    const uint8_t *data, size_t pos, size_t ext_len,
				    const uint8_t *full_msg, size_t full_msg_len,
				    bool offered_psk_dhe,
				    uint16_t selected_psk_cipher_suite,
				    struct quic_psk_offer *offer)
{
	size_t identities_len;
	size_t identities_pos;
	size_t identities_end;
	size_t binders_len;
	size_t binders_pos;
	size_t binders_end;
	size_t matched_binder_offset = SIZE_MAX;
	size_t matched_binder_len = 0U;
	uint16_t matched_identity_idx = UINT16_MAX;
	uint16_t identity_idx = 0U;
	psa_algorithm_t psk_hash_alg;
	size_t psk_hash_len;
	uint8_t expected_binder[QUIC_HASH_MAX_LEN];
	uint8_t matched_ticket_psk[QUIC_MAX_RESUMPTION_PSK_LEN];
	size_t matched_ticket_psk_len = 0U;
	const uint8_t *matched_psk;
	size_t matched_psk_len;
	int ret = 0;

	if (ext_len < 4U) {
		return -EINVAL;
	}

	identities_len = ((size_t)data[pos] << 8) | data[pos + 1];
	identities_pos = pos + 2;
	identities_end = identities_pos + identities_len;

	if (identities_end + 2U > pos + ext_len) {
		return -EINVAL;
	}

	while (identities_pos + 6U <= identities_end) {
		size_t identity_len = ((size_t)data[identities_pos] << 8) |
				      data[identities_pos + 1];
		const uint8_t *age;
		struct quic_server_ticket_entry entry;

		identities_pos += 2;
		if (identities_pos + identity_len + 4U > identities_end) {
			ret = -EINVAL;
			goto out;
		}

		/* Obfuscated ticket age follows the identity. */
		age = &data[identities_pos + identity_len];

		if (matched_identity_idx != UINT16_MAX) {
			identities_pos += identity_len + 4;
			identity_idx++;
			continue;
		}

		if (ctx->psk_configured && identity_len == ctx->psk_identity_len &&
		    memcmp(&data[identities_pos], ctx->psk_identity, identity_len) == 0) {
			matched_identity_idx = identity_idx;
		} else if (tls_server_ticket_cache_lookup(&data[identities_pos],
							  identity_len, &entry)) {
			matched_identity_idx = identity_idx;
			offer->matched_session_ticket = true;
			offer->matched_max_early_data_size = entry.max_early_data_size;
			matched_ticket_psk_len = entry.psk_len;
			memcpy(matched_ticket_psk, entry.psk, matched_ticket_psk_len);

			/* Keep the matched ticket (for single-use consume and the
			 * expected age) and the client's obfuscated ticket age (4
			 * bytes after the identity, bounds-checked above) for the
			 * freshness check.
			 */
			offer->matched_entry = entry;
			offer->obfuscated_ticket_age = sys_get_be32(age);

			/* Drop the transient PSK copy in the lookup scratch entry;
			 * the persistent copies (matched_ticket_psk and
			 * offer->matched_entry.psk) are wiped at "out".
			 */
			crypto_zero(entry.psk, sizeof(entry.psk));
		}

		identities_pos += identity_len + 4;
		identity_idx++;
	}

	if (identities_pos != identities_end) {
		ret = -EINVAL;
		goto out;
	}

	binders_len = ((size_t)data[identities_end] << 8) | data[identities_end + 1];
	binders_pos = identities_end + 2;
	binders_end = binders_pos + binders_len;
	identity_idx = 0U;

	if (binders_end > pos + ext_len) {
		ret = -EINVAL;
		goto out;
	}

	while (binders_pos + 1U <= binders_end) {
		size_t binder_len = data[binders_pos++];

		if (binders_pos + binder_len > binders_end) {
			ret = -EINVAL;
			goto out;
		}

		if (identity_idx == matched_identity_idx) {
			matched_binder_offset = binders_pos;
			matched_binder_len = binder_len;
		}

		binders_pos += binder_len;
		identity_idx++;
	}

	if (binders_pos != binders_end) {
		ret = -EINVAL;
		goto out;
	}

	if (matched_identity_idx == UINT16_MAX) {
		goto out;
	}

	psk_hash_alg = PSA_ALG_SHA_256;
	psk_hash_len = 32U;

	if (matched_binder_len != psk_hash_len) {
		ret = -EBADMSG;
		goto out;
	}

	if (4U + matched_binder_offset > full_msg_len) {
		ret = -EINVAL;
		goto out;
	}

	if (!offered_psk_dhe || selected_psk_cipher_suite == 0U) {
		ret = -ENOTSUP;
		goto out;
	}

	matched_psk = offer->matched_session_ticket ? matched_ticket_psk : ctx->psk;
	matched_psk_len = offer->matched_session_ticket ? matched_ticket_psk_len : ctx->psk_len;

	/* RFC 8446 4.2.11.2: the binder covers the ClientHello truncated at the
	 * end of the identities field (before the binders vector), regardless of
	 * which identity matched.
	 */
	if (tls_compute_psk_binder(matched_psk, matched_psk_len,
				   offer->matched_session_ticket,
				   psk_hash_alg, psk_hash_len,
				   full_msg, 4U + identities_end,
				   expected_binder, sizeof(expected_binder)) != 0) {
		ret = -EIO;
		goto out;
	}

	if (mbedtls_ct_memcmp(expected_binder, &data[matched_binder_offset],
			      psk_hash_len) != 0) {
		ret = -EBADMSG;
		goto out;
	}

	offer->verified_binder = true;
	if (offer->matched_session_ticket) {
		memcpy(ctx->session_state.psk, matched_ticket_psk, matched_ticket_psk_len);
		ctx->psk = ctx->session_state.psk;
		ctx->psk_len = matched_ticket_psk_len;
		ctx->psk_configured = true;
		ctx->psk_is_resumption = true;
	}

out:
	/* The resumption PSK must not linger on the handshake stack after use.
	 * matched_ticket_psk holds the working copy; offer->matched_entry.psk is
	 * the copy propagated to the caller, which only needs the ticket id, age
	 * and ALPN from that entry, not the PSK.
	 */
	crypto_zero(matched_ticket_psk, sizeof(matched_ticket_psk));
	crypto_zero(offer->matched_entry.psk, sizeof(offer->matched_entry.psk));

	return ret;
}

ZTESTABLE_STATIC int parse_client_hello(struct quic_tls_context *ctx,
					const uint8_t *data, size_t len,
					const uint8_t *full_msg, size_t full_msg_len)
{
#define MIN_TLS_CLIENT_HELLO_SIZE 38
	size_t pos = 0;
	uint16_t legacy_version;
	uint8_t session_id_len;
	uint16_t cipher_suites_len;
	uint16_t selected_cipher_suite = 0;
	uint16_t selected_psk_cipher_suite = 0;
	uint8_t compression_len;
	uint16_t extensions_len;
	size_t ext_end;
	bool saw_psk_ke_modes = false;
	bool offered_psk_dhe = false;
	bool got_pre_shared_key = false;
	bool offered_early_data = false;
	struct quic_psk_offer psk_offer = {0};
	const char *psk_mode = "";
	int ret;

	if (len < MIN_TLS_CLIENT_HELLO_SIZE) {
		return -EINVAL;
	}

	/* Legacy version (2 bytes), should be 0x0303 for TLS 1.2 */
	legacy_version = (data[pos] << 8) | data[pos + 1];
	pos += 2;

	if (legacy_version != 0x0303) {
		NET_WARN("Unexpected legacy version: 0x%04x", legacy_version);
		return -EINVAL;
	}

	/* Client random (32 bytes) */
	memcpy(ctx->client_random, &data[pos], 32);
	pos += 32;

	/* Legacy session ID */
	if (pos + 1 > len) {
		return -EINVAL;
	}

	session_id_len = data[pos++];
	if (pos + session_id_len > len) {
		return -EINVAL;
	}
	pos += session_id_len;

	/* Cipher suites */
	if (pos + 2 > len) {
		return -EINVAL;
	}

	cipher_suites_len = (data[pos] << 8) | data[pos + 1];
	pos += 2;

	/* The list is a sequence of 2-byte suites, so an odd length is
	 * malformed and would make the loop below read one byte too far.
	 */
	if ((cipher_suites_len % 2U) != 0U || pos + cipher_suites_len > len) {
		return -EINVAL;
	}

	/* Find a supported cipher suite */
	for (size_t i = 0; i < cipher_suites_len; i += 2) {
		uint16_t suite = (data[pos + i] << 8) | data[pos + i + 1];

		if (!tls_suite_allowed(ctx, suite)) {
			continue;
		}

		if (suite == TLS_AES_128_GCM_SHA256 ||
		    suite == TLS_AES_256_GCM_SHA384) {
			if (selected_cipher_suite == 0U) {
				selected_cipher_suite = suite;
			}

			if (selected_psk_cipher_suite == 0U &&
			    tls_external_psk_cipher_supported(suite)) {
				selected_psk_cipher_suite = suite;
			}
		}
	}

	if (selected_cipher_suite == 0U) {
		NET_DBG("No supported cipher suite found");
		return -ENOTSUP;
	}

	pos += cipher_suites_len;

	/* Legacy compression methods */
	if (pos + 1 > len) {
		return -EINVAL;
	}

	compression_len = data[pos++];
	if (pos + compression_len > len) {
		return -EINVAL;
	}
	pos += compression_len;

	/* Extensions */
	if (pos + 2 > len) {
		return -EINVAL;
	}

	extensions_len = (data[pos] << 8) | data[pos + 1];
	pos += 2;

	if (pos + extensions_len > len) {
		return -EINVAL;
	}

	/* Parse extensions */
	ext_end = pos + extensions_len;
	ctx->psk_offered = false;
	ctx->use_psk_key_schedule = false;
	ctx->early_data_offered = false;
	ctx->early_data_accepted = false;
	ctx->early_data_rejected = false;

	while (pos + 4 <= ext_end) {
		uint16_t ext_type = (data[pos] << 8) | data[pos + 1];
		uint16_t ext_len = (data[pos + 2] << 8) | data[pos + 3];

		pos += 4;

		if (pos + ext_len > ext_end) {
			break;
		}

		switch (ext_type) {
		case TLS_EXT_ALPN:
			NET_DBG("ALPN extension present, len: %d", ext_len);
			/* Parse ALPN extension and select matching protocol */
			if (ext_len >= 2) {
				uint16_t alpn_list_len = (data[pos] << 8) | data[pos + 1];
				size_t alpn_pos = pos + 2;
				size_t alpn_end = pos + 2 + alpn_list_len;

				if (alpn_end > pos + ext_len) {
					alpn_end = pos + ext_len;
				}

				/* Iterate through client's ALPN list */
				while (alpn_pos < alpn_end) {
					uint8_t proto_len = data[alpn_pos++];

					if (alpn_pos + proto_len > alpn_end) {
						break;
					}

					/* Check against our configured ALPN list */
					check_alpn_list(ctx, data, alpn_pos, proto_len);

					if (ctx->negotiated_alpn != NULL) {
						break;
					}

					alpn_pos += proto_len;
				}
			}
			break;

		case TLS_EXT_SUPPORTED_VERSIONS:
			if (ext_len >= 3) {
				size_t ver_pos = pos + 1;
				uint16_t version = (data[ver_pos] << 8) | data[ver_pos + 1];

				if (version != 0x0304) {  /* TLS 1.3 */
					NET_DBG("Unsupported TLS version: 0x%04x", version);
					return -ENOTSUP;
				}

				NET_DBG("Supported version %s (0x%04x)", "TLS1.3", version);
			}
			break;

		case TLS_EXT_KEY_SHARE:
			/* Parse key share extension to get peer's public key */
			if (ext_len >= 4) {
				/* First 2 bytes:  client_shares length */
				size_t shares_pos = pos + 2;
				size_t shares_end = pos + ext_len;

				while (shares_pos + 4 <= shares_end) {
					uint16_t group = (data[shares_pos] << 8) |
							 data[shares_pos + 1];
					uint16_t key_len = (data[shares_pos + 2] << 8) |
							   data[shares_pos + 3];

					NET_DBG("Key share group %s (0x%04x), len: %d",
						key_group_name(group), group, key_len);

					if (handle_key_share_ext(ctx, group, &data[shares_pos + 4],
								 key_len, shares_pos, shares_end)) {
						break;
					}

					shares_pos += 4 + key_len;
				}
			}
			break;

		case TLS_EXT_QUIC_TRANSPORT_PARAMS:
			if (ext_len <= sizeof(ctx->peer_tp)) {
				NET_DBG("QUIC TP extension present, len: %d", ext_len);
				memcpy(ctx->peer_tp, &data[pos], ext_len);
				ctx->peer_tp_len = ext_len;
			}
			break;

		case TLS_EXT_PSK_KEY_EXCHANGE_MODES:
			saw_psk_ke_modes = true;
			for (size_t mode_pos = pos + 1; mode_pos < pos + ext_len; mode_pos++) {
				if (data[mode_pos] == TLS_PSK_KE_MODE_PSK_DHE_KE) {
					offered_psk_dhe = true;
					break;
				}
			}
			break;

		case TLS_EXT_EARLY_DATA:
			offered_early_data = true;
			break;

		case TLS_EXT_PRE_SHARED_KEY:
			got_pre_shared_key = true;
			ret = parse_pre_shared_key_ext(ctx, data, pos, ext_len,
						       full_msg, full_msg_len,
						       offered_psk_dhe,
						       selected_psk_cipher_suite,
						       &psk_offer);
			if (ret != 0) {
				return ret;
			}
			break;

		default:
			break;
		}

		pos += ext_len;
	}

	/* If server has ALPN configured but no protocol matched, reject */
	if (ctx->options.alpn_list[0] != NULL && ctx->negotiated_alpn == NULL) {
		NET_DBG("No matching ALPN protocol found");
		return -ENOPROTOOPT;  /* Specific error for ALPN mismatch */
	}

	if (offered_early_data && !got_pre_shared_key) {
		return -EINVAL;
	}

	if (psk_offer.verified_binder) {
		if (!saw_psk_ke_modes || !offered_psk_dhe) {
			return -ENOTSUP;
		}

		ctx->psk_offered = true;
		ctx->use_psk_key_schedule = true;
		ctx->early_data_offered = quic_0rtt_enabled() && offered_early_data;
		ctx->early_data_accepted = quic_0rtt_enabled() &&
			offered_early_data &&
			psk_offer.matched_session_ticket &&
			psk_offer.matched_max_early_data_size > 0U &&
			ctx->max_early_data_size >= psk_offer.matched_max_early_data_size;

		if (psk_offer.matched_session_ticket) {
			const char *cur_alpn =
				ctx->negotiated_alpn != NULL ? ctx->negotiated_alpn : "";

			/* Single-use: now that the binder is verified, drop the
			 * ticket so a replayed ClientHello cannot resume or
			 * replay 0-RTT (RFC 8446 8.1).
			 */
			tls_server_ticket_cache_consume(psk_offer.matched_entry.ticket,
							psk_offer.matched_entry.ticket_len);

			/* RFC 8446 8.2: only accept 0-RTT within a freshness
			 * window around the expected ticket age.
			 */
			if (ctx->early_data_accepted &&
			    !tls_ticket_age_acceptable(psk_offer.matched_entry.issued_at_ms,
						       psk_offer.matched_entry.ticket_age_add,
						       psk_offer.obfuscated_ticket_age,
						       k_uptime_get())) {
				ctx->early_data_accepted = false;
			}

			/* RFC 8446 4.2.11 / RFC 9001 4.6.1: 0-RTT is only valid if
			 * the resuming handshake negotiates the same ALPN as the
			 * connection that issued the ticket.
			 */
			if (ctx->early_data_accepted &&
			    strcmp(cur_alpn, psk_offer.matched_entry.negotiated_alpn) != 0) {
				NET_DBG("Refusing 0-RTT: ALPN changed on resumption");
				ctx->early_data_accepted = false;
			}
		}

		ctx->early_data_rejected = offered_early_data && !ctx->early_data_accepted;
	}

	ctx->ks.cipher_suite = ctx->use_psk_key_schedule ?
		selected_psk_cipher_suite : selected_cipher_suite;

	if (ctx->ks.cipher_suite == 0U) {
		return -ENOTSUP;
	}

	if (ctx->use_psk_key_schedule) {
		psk_mode = psk_offer.matched_session_ticket ?
			" with resumed PSK" : " with external PSK";
	}

	NET_DBG("Selected cipher suite %s (0x%04x)%s",
		cipher_suite_name(ctx->ks.cipher_suite),
		ctx->ks.cipher_suite, psk_mode);

	return 0;
}

/*
 * Build ClientHello message (TLS 1.3 format for QUIC)
 *
 * ClientHello {
 *   ProtocolVersion legacy_version = 0x0303;    // TLS 1.2
 *   Random random;
 *   opaque legacy_session_id<0..32>;            // empty for QUIC
 *   CipherSuite cipher_suites<2..2^16-2>;
 *   opaque legacy_compression_methods<1..2^8-1>; // single null byte
 *   Extension extensions<8..2^16-1>;
 * }
 */
static int build_client_hello(struct quic_tls_context *ctx,
			      uint8_t *buf, size_t buf_size, size_t *out_len,
			      size_t *binder_offset)
{
	size_t pos = 0;
	size_t ext_start;
	size_t ext_len;
	size_t ks_ext_len;
	size_t cipher_suites_len;
	bool have_x25519;
	int ret;

	if (buf_size < 256) {
		return -ENOBUFS;
	}

	if (binder_offset != NULL) {
		*binder_offset = SIZE_MAX;
	}

	/* Legacy version: TLS 1.2 (0x0303) */
	buf[pos++] = 0x03;
	buf[pos++] = 0x03;

	/* Client random (32 bytes) */
	if (!ctx->client_hello_prepared) {
		ret = sys_csrand_get(ctx->client_random, 32);
		if (ret != 0) {
			return ret;
		}
	}
	memcpy(&buf[pos], ctx->client_random, 32);
	pos += 32;

	/* Legacy session ID (empty for QUIC) */
	buf[pos++] = 0;

	/* Cipher suites (2 bytes length + suites).
	 * TLS_CHACHA20_POLY1305_SHA256 is deliberately not offered, see
	 * quic_hp_mask().
	 */
	static const uint16_t candidate_suites[] = {
		TLS_AES_128_GCM_SHA256,
		TLS_AES_256_GCM_SHA384,
	};
	size_t suites_len_pos;

	suites_len_pos = pos;
	pos += 2;
	cipher_suites_len = 0U;
	ctx->offered_suite_count = 0U;

	ARRAY_FOR_EACH(candidate_suites, i) {
		/* An external PSK constrains the suite to one whose hash
		 * matches the configured key.
		 */
		if (ctx->psk_configured &&
		    !tls_external_psk_cipher_supported(candidate_suites[i])) {
			continue;
		}

		if (!tls_suite_allowed(ctx, candidate_suites[i])) {
			continue;
		}

		buf[pos++] = (candidate_suites[i] >> 8) & 0xFF;
		buf[pos++] = candidate_suites[i] & 0xFF;
		cipher_suites_len += 2U;

		/* Record the offer so the ServerHello check can insist the
		 * server picked one of these (RFC 8446 ch. 4.1.3).
		 */
		ctx->offered_suites[ctx->offered_suite_count++] = candidate_suites[i];
	}

	if (cipher_suites_len == 0U) {
		NET_DBG("No cipher suite left after applying the configured list");
		return -ENOTSUP;
	}

	buf[suites_len_pos] = (cipher_suites_len >> 8) & 0xFF;
	buf[suites_len_pos + 1] = cipher_suites_len & 0xFF;

	/* Legacy compression methods (single null byte) */
	buf[pos++] = 0x01;  /* length */
	buf[pos++] = 0x00;  /* null compression */

	/* Extensions */
	ext_start = pos;
	pos += 2;  /* Reserve for extensions length */

	/* server_name (SNI, RFC 6066) when a hostname has been configured. */
	if (ctx->options.hostname[0] != '\0') {
		size_t host_len = strlen(ctx->options.hostname);
		size_t name_list_len = 1 + 2 + host_len; /* type + host_len + host */
		size_t sni_needed = 9 + host_len; /* ext hdr + list len + name hdr + host */

		if (pos + sni_needed > buf_size) {
			return -ENOBUFS;
		}

		buf[pos++] = 0x00;
		buf[pos++] = TLS_EXT_SERVER_NAME;
		buf[pos++] = ((2 + name_list_len) >> 8) & 0xFF;
		buf[pos++] = (2 + name_list_len) & 0xFF;
		buf[pos++] = (name_list_len >> 8) & 0xFF;
		buf[pos++] = name_list_len & 0xFF;
		buf[pos++] = 0x00; /* NameType: host_name */
		buf[pos++] = (host_len >> 8) & 0xFF;
		buf[pos++] = host_len & 0xFF;
		memcpy(&buf[pos], ctx->options.hostname, host_len);
		pos += host_len;
	}

	/* supported_versions (7) and signature_algorithms (8) are fixed-size
	 * and written back to back.
	 */
	if (pos + 15 > buf_size) {
		return -ENOBUFS;
	}

	/* supported_versions extension (mandatory for TLS 1.3) */
	buf[pos++] = 0x00;
	buf[pos++] = 0x2b;  /* Extension type: supported_versions */
	buf[pos++] = 0x00;
	buf[pos++] = 0x03;  /* Extension length */
	buf[pos++] = 0x02;  /* Supported versions length */
	buf[pos++] = 0x03;
	buf[pos++] = 0x04;  /* TLS 1.3 */

	/* signature_algorithms extension */
	buf[pos++] = 0x00;
	buf[pos++] = 0x0d;  /* Extension type: signature_algorithms */
	buf[pos++] = 0x00;
	buf[pos++] = 0x04;  /* Extension length */
	buf[pos++] = 0x00;
	buf[pos++] = 0x02;  /* Algorithms length */
	buf[pos++] = 0x04;
	buf[pos++] = 0x03;  /* ecdsa_secp256r1_sha256 */

	/* Generate the ECDH offers for key_share. secp256r1 (P-256) is
	 * universally available and is the mandatory offer, kept in
	 * ecdh_key_id2. x25519 is best-effort (some PSA backends lack it) and,
	 * when available, is the primary offer in ecdh_key_id. The peer selects
	 * one in its ServerHello; the other is destroyed there.
	 */
	if (!ctx->client_hello_prepared) {
		ret = generate_ecdh_keypair_group(MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1,
						  &ctx->ecdh_key_id2,
						  ctx->ecdh_public_key2,
						  sizeof(ctx->ecdh_public_key2),
						  &ctx->ecdh_public_key2_len);
		if (ret != 0) {
			return ret;
		}

		ctx->ks.key_exchange_group = MBEDTLS_SSL_IANA_TLS_GROUP_X25519;
		if (generate_ecdh_keypair(ctx) != 0) {
			/* No x25519 support: fall back to a secp256r1-only offer. */
			ctx->ecdh_key_id = 0;
			ctx->ecdh_public_key_len = 0;
			ctx->ks.key_exchange_group = MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1;
		}
	}

	have_x25519 = (ctx->ecdh_public_key_len > 0);

	/* supported_groups extension: secp256r1 always, x25519 when available. */
	{
		size_t groups_len = (have_x25519 ? 2U : 0U) + 2U;

		if (pos + 6 + groups_len > buf_size) {
			return -ENOBUFS;
		}

		buf[pos++] = 0x00;
		buf[pos++] = 0x0a;  /* Extension type: supported_groups */
		buf[pos++] = ((2 + groups_len) >> 8) & 0xFF;
		buf[pos++] = (2 + groups_len) & 0xFF;
		buf[pos++] = (groups_len >> 8) & 0xFF;
		buf[pos++] = groups_len & 0xFF;
		if (have_x25519) {
			buf[pos++] = 0x00;
			buf[pos++] = 0x1d;  /* x25519 (preferred) */
		}
		buf[pos++] = 0x00;
		buf[pos++] = 0x17;  /* secp256r1 */
	}

	/* key_share extension: secp256r1 always, x25519 when available. */
	{
		size_t entry_x25519 = have_x25519 ? (2 + 2 + ctx->ecdh_public_key_len) : 0;
		size_t entry_secp = 2 + 2 + ctx->ecdh_public_key2_len;
		size_t ks_list_len = entry_x25519 + entry_secp;
		size_t ks_needed = 6 + ks_list_len; /* ext hdr + list len + entries */

		if (pos + ks_needed > buf_size) {
			return -ENOBUFS;
		}

		buf[pos++] = 0x00;
		buf[pos++] = 0x33;  /* Extension type: key_share */
		ks_ext_len = 2 + ks_list_len;  /* list len field + entries */
		buf[pos++] = (ks_ext_len >> 8) & 0xFF;
		buf[pos++] = ks_ext_len & 0xFF;
		buf[pos++] = (ks_list_len >> 8) & 0xFF;
		buf[pos++] = ks_list_len & 0xFF;

		/* x25519 entry */
		if (have_x25519) {
			buf[pos++] = 0x00;
			buf[pos++] = 0x1d;
			buf[pos++] = (ctx->ecdh_public_key_len >> 8) & 0xFF;
			buf[pos++] = ctx->ecdh_public_key_len & 0xFF;
			memcpy(&buf[pos], ctx->ecdh_public_key, ctx->ecdh_public_key_len);
			pos += ctx->ecdh_public_key_len;
		}

		/* secp256r1 entry */
		buf[pos++] = 0x00;
		buf[pos++] = 0x17;
		buf[pos++] = (ctx->ecdh_public_key2_len >> 8) & 0xFF;
		buf[pos++] = ctx->ecdh_public_key2_len & 0xFF;
		memcpy(&buf[pos], ctx->ecdh_public_key2, ctx->ecdh_public_key2_len);
		pos += ctx->ecdh_public_key2_len;
	}

	/* ALPN extension (if configured) */
	if (ctx->options.alpn_list[0] != NULL) {
		size_t alpn_list_len = 0;

		/* Calculate total ALPN list length */
		for (int i = 0; ctx->options.alpn_list[i] != NULL; i++) {
			alpn_list_len += 1 + strlen(ctx->options.alpn_list[i]);
		}

		if (pos + 6 + alpn_list_len > buf_size) {
			return -ENOBUFS;
		}

		buf[pos++] = 0x00;
		buf[pos++] = 0x10;  /* Extension type: ALPN */
		buf[pos++] = ((alpn_list_len + 2) >> 8) & 0xFF;
		buf[pos++] = (alpn_list_len + 2) & 0xFF;
		buf[pos++] = (alpn_list_len >> 8) & 0xFF;
		buf[pos++] = alpn_list_len & 0xFF;

		for (int i = 0; ctx->options.alpn_list[i] != NULL; i++) {
			size_t proto_len = strlen(ctx->options.alpn_list[i]);

			buf[pos++] = proto_len;
			memcpy(&buf[pos], ctx->options.alpn_list[i], proto_len);
			pos += proto_len;
		}
	}

	/* Build transport parameters if not already set */
	if (ctx->local_tp_len == 0) {
		ret = build_default_transport_params(ctx);
		if (ret != 0) {
			return ret;
		}
	}

	/* QUIC transport parameters extension */
	if (pos + 4 + ctx->local_tp_len > buf_size) {
		return -ENOBUFS;
	}

	buf[pos++] = 0x00;
	buf[pos++] = 0x39;  /* Extension type: quic_transport_parameters */
	buf[pos++] = (ctx->local_tp_len >> 8) & 0xFF;
	buf[pos++] = ctx->local_tp_len & 0xFF;
	memcpy(&buf[pos], ctx->local_tp, ctx->local_tp_len);
	pos += ctx->local_tp_len;

	if (ctx->psk_configured) {
		size_t identities_len;
		size_t ext_data_len;
		uint32_t obfuscated_ticket_age = tls_client_ticket_age(ctx);

		/* psk_key_exchange_modes extension (required with pre_shared_key) */
		if (pos + 6 > buf_size) {
			return -ENOBUFS;
		}

		buf[pos++] = 0x00;
		buf[pos++] = TLS_EXT_PSK_KEY_EXCHANGE_MODES;
		buf[pos++] = 0x00;
		buf[pos++] = 0x02;
		buf[pos++] = 0x01;
		buf[pos++] = TLS_PSK_KE_MODE_PSK_DHE_KE;

		if (quic_0rtt_enabled() && ctx->early_data_offered) {
			/* early_data extension is advertised in ClientHello only when armed. */
			if (pos + 4 > buf_size) {
				return -ENOBUFS;
			}

			buf[pos++] = 0x00;
			buf[pos++] = TLS_EXT_EARLY_DATA;
			buf[pos++] = 0x00;
			buf[pos++] = 0x00;
		}

		/* pre_shared_key MUST be the final ClientHello extension. */
		identities_len = 2 + ctx->psk_identity_len + 4;
		ext_data_len = 2 + identities_len + 2 + 1 + ctx->ks.hash_len;

		if (pos + 4 + ext_data_len > buf_size) {
			return -ENOBUFS;
		}

		buf[pos++] = 0x00;
		buf[pos++] = TLS_EXT_PRE_SHARED_KEY;
		buf[pos++] = (ext_data_len >> 8) & 0xFF;
		buf[pos++] = ext_data_len & 0xFF;

		buf[pos++] = (identities_len >> 8) & 0xFF;
		buf[pos++] = identities_len & 0xFF;
		buf[pos++] = (ctx->psk_identity_len >> 8) & 0xFF;
		buf[pos++] = ctx->psk_identity_len & 0xFF;
		memcpy(&buf[pos], ctx->psk_identity, ctx->psk_identity_len);
		pos += ctx->psk_identity_len;

		buf[pos++] = (obfuscated_ticket_age >> 24) & 0xFF;
		buf[pos++] = (obfuscated_ticket_age >> 16) & 0xFF;
		buf[pos++] = (obfuscated_ticket_age >> 8) & 0xFF;
		buf[pos++] = obfuscated_ticket_age & 0xFF;

		buf[pos++] = 0x00;
		buf[pos++] = (1 + ctx->ks.hash_len) & 0xFF;
		buf[pos++] = ctx->ks.hash_len;

		if (binder_offset != NULL) {
			*binder_offset = pos;
		}

		memset(&buf[pos], 0, ctx->ks.hash_len);
		pos += ctx->ks.hash_len;
	}

	/* Fill in extensions length */
	ext_len = pos - ext_start - 2;
	buf[ext_start] = (ext_len >> 8) & 0xFF;
	buf[ext_start + 1] = ext_len & 0xFF;

	ctx->client_hello_prepared = true;
	*out_len = pos;

	NET_DBG("Built ClientHello, %zu bytes", pos);

	return 0;
}

/*
 * Build ServerHello message
 */
static int build_server_hello(struct quic_tls_context *ctx,
			      uint8_t *buf, size_t buf_size, size_t *out_len)
{
	size_t pos = 0;
	size_t ext_start;
	size_t ks_len;
	size_t ext_len;
	int ret;

	if (buf_size < 128) {
		return -ENOBUFS;
	}

	/* Legacy version: TLS 1.2 */
	buf[pos++] = 0x03;
	buf[pos++] = 0x03;

	/* Server random */
	ret = sys_csrand_get(ctx->server_random, 32);
	if (ret != 0) {
		return ret;
	}
	memcpy(&buf[pos], ctx->server_random, 32);
	pos += 32;

	/* Legacy session ID echo (empty for QUIC) */
	buf[pos++] = 0;

	/* Cipher suite */
	buf[pos++] = (ctx->ks.cipher_suite >> 8) & 0xFF;
	buf[pos++] = ctx->ks.cipher_suite & 0xFF;

	/* Legacy compression method */
	buf[pos++] = 0;

	/* Extensions */
	ext_start = pos;
	pos += 2;  /* Reserve for extensions length */

	/* supported_versions extension (mandatory for TLS 1.3) */
	buf[pos++] = 0x00;
	buf[pos++] = 0x2b;  /* Extension type: supported_versions */
	buf[pos++] = 0x00;
	buf[pos++] = 0x02;  /* Extension length */
	buf[pos++] = 0x03;
	buf[pos++] = 0x04;  /* TLS 1.3 */

	/* key_share extension */
	buf[pos++] = 0x00;
	buf[pos++] = 0x33;  /* Extension type: key_share */

	ks_len = 2 + 2 + ctx->ecdh_public_key_len;
	buf[pos++] = (ks_len >> 8) & 0xFF;
	buf[pos++] = ks_len & 0xFF;
	buf[pos++] = (ctx->ks.key_exchange_group >> 8) & 0xFF;
	buf[pos++] = ctx->ks.key_exchange_group & 0xFF;
	buf[pos++] = (ctx->ecdh_public_key_len >> 8) & 0xFF;
	buf[pos++] = ctx->ecdh_public_key_len & 0xFF;
	memcpy(&buf[pos], ctx->ecdh_public_key, ctx->ecdh_public_key_len);
	pos += ctx->ecdh_public_key_len;

	if (ctx->use_psk_key_schedule) {
		buf[pos++] = 0x00;
		buf[pos++] = TLS_EXT_PRE_SHARED_KEY;
		buf[pos++] = 0x00;
		buf[pos++] = 0x02;
		buf[pos++] = 0x00;
		buf[pos++] = 0x00;
	}

	/* Fill in extensions length */
	ext_len = pos - ext_start - 2;
	buf[ext_start] = (ext_len >> 8) & 0xFF;
	buf[ext_start + 1] = ext_len & 0xFF;

	*out_len = pos;

	return 0;
}

#define TLS_HANDSHAKE_HEADER_LEN 4U

/* The QUIC service thread builds these replies serially, and the send
 * callback copies each message before the buffer is reused.
 */
static uint8_t tls_tx_buf[DIV_ROUND_UP(CONFIG_QUIC_CRYPTO_RX_BUFFER_SIZE, 2)];

/*
 * Wrap a message with its handshake header. The caller may build the body
 * directly after the header.
 */
static int wrap_handshake_message(uint8_t msg_type,
				  const uint8_t *msg, size_t msg_len,
				  uint8_t *out, size_t out_size, size_t *out_len)
{
	if (out_size < msg_len + TLS_HANDSHAKE_HEADER_LEN) {
		return -ENOBUFS;
	}

	out[0] = msg_type;
	out[1] = (msg_len >> 16) & 0xFF;
	out[2] = (msg_len >> 8) & 0xFF;
	out[3] = msg_len & 0xFF;
	if (msg != &out[TLS_HANDSHAKE_HEADER_LEN]) {
		memcpy(&out[TLS_HANDSHAKE_HEADER_LEN], msg, msg_len);
	}

	*out_len = msg_len + TLS_HANDSHAKE_HEADER_LEN;

	return 0;
}

/*
 * Initialize key schedule after cipher suite selection
 */
static int key_schedule_init(struct quic_tls_context *ctx)
{
	psa_status_t status;
	uint8_t zero_psk[QUIC_HASH_MAX_LEN] = {0};
	const uint8_t *psk = zero_psk;
	size_t psk_len;
	int ret;

	ret = tls_cipher_suite_hash_params(ctx->ks.cipher_suite,
					 &ctx->ks.hash_alg,
					 &ctx->ks.hash_len);
	if (ret != 0) {
		return ret;
	}

	psk_len = ctx->ks.hash_len;

	if (ctx->use_psk_key_schedule) {
		if (!ctx->psk_configured || ctx->psk == NULL || ctx->psk_len == 0U) {
			return -EINVAL;
		}

		if (!tls_external_psk_cipher_supported(ctx->ks.cipher_suite)) {
			NET_DBG("External PSK requires a SHA-256 TLS 1.3 cipher suite");
			return -ENOTSUP;
		}

		psk = ctx->psk;
		psk_len = ctx->psk_len;
	}

	/* Initialize transcript hash operation to zero/clean state */
	ctx->ks.transcript_hash = psa_hash_operation_init();

	status = psa_hash_setup(&ctx->ks.transcript_hash, ctx->ks.hash_alg);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to setup transcript hash (%d)", status);
		return -EIO;
	}

	/* Early Secret = HKDF-Extract(0, PSK) */
	if (quic_hkdf_extract_ex(ctx->ks.hash_alg, NULL, 0,
				 psk, psk_len,
				 ctx->ks.early_secret, ctx->ks.hash_len) != 0) {
		NET_DBG("Failed to derive early secret");
		return -EIO;
	}

	ctx->ks.initialized = true;

	return 0;
}

/*
 * Derive handshake secrets after ECDH
 */
static int derive_handshake_secrets(struct quic_tls_context *ctx)
{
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

	/* derived_secret = Derive-Secret(early_secret, "derived", "") */
	ret = quic_hkdf_expand_label_ex(ctx->ks.hash_alg,
					ctx->ks.early_secret, ctx->ks.hash_len,
					(const uint8_t *)TLS13_LABEL_DERIVED,
					strlen(TLS13_LABEL_DERIVED),
					empty_hash, empty_hash_len,
					derived, ctx->ks.hash_len);
	if (ret != 0) {
		return ret;
	}

	/* Handshake Secret = HKDF-Extract(derived_secret, ECDHE) */
	ret = quic_hkdf_extract_ex(ctx->ks.hash_alg,
				   derived, ctx->ks.hash_len,
				   ctx->shared_secret, 32,
				   ctx->ks.handshake_secret, ctx->ks.hash_len);
	if (ret != 0) {
		return ret;
	}

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		LOG_HEXDUMP_DBG(ctx->ks.handshake_secret, ctx->ks.hash_len,
				"Handshake secret:");
	}

	/* Derive client/server handshake traffic secrets */
	ret = quic_derive_secret(ctx, ctx->ks.handshake_secret,
				 TLS13_LABEL_C_HS_TRAFFIC,
				 ctx->ks.client_hs_traffic_secret);
	if (ret != 0) {
		return ret;
	}

	ret = quic_derive_secret(ctx, ctx->ks.handshake_secret,
				 TLS13_LABEL_S_HS_TRAFFIC,
				 ctx->ks.server_hs_traffic_secret);
	if (ret != 0) {
		return ret;
	}

	/* Notify QUIC layer of new secrets. Without the keys the handshake
	 * cannot continue, so a failure here must end it.
	 */
	if (ctx->secret_cb != NULL) {
		ret = ctx->secret_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
				     ctx->ep->is_server ? ctx->ks.client_hs_traffic_secret :
							  ctx->ks.server_hs_traffic_secret,
				     ctx->ep->is_server ? ctx->ks.server_hs_traffic_secret :
							  ctx->ks.client_hs_traffic_secret,
				     ctx->ks.hash_len);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

/*
 * Build default server transport parameters (RFC 9000 Section 18)
 *
 * These must be sent in EncryptedExtensions for QUIC to work.
 */
static int build_default_transport_params(struct quic_tls_context *ctx)
{
	uint8_t *buf = ctx->local_tp;
	size_t pos = 0;
	size_t max_len = sizeof(ctx->local_tp);
	size_t max_payload_size;
	int val_size;
	int ret;

	/*
	 * Transport parameters are encoded as a sequence of:
	 *   parameter_id (varint)
	 *   parameter_length (varint)
	 *   parameter_value (bytes)
	 */

	/* TODO: use limits from Kconfig or API instead of hardcoding. Also change
	 *       to use quic_put_len() instead of hand crafted values.
	 */

	/* original_destination_connection_id, server must echo client's DCID */
	if (ctx->ep != NULL && ctx->ep->peer_orig_dcid_len > 0) {
		if (pos + 2 + ctx->ep->peer_orig_dcid_len > max_len) {
			return -ENOBUFS;
		}

		buf[pos++] = QUIC_ORIGINAL_DESTINATION_CONNECTION_ID;
		buf[pos++] = ctx->ep->peer_orig_dcid_len;  /* length */
		memcpy(&buf[pos], ctx->ep->peer_orig_dcid, ctx->ep->peer_orig_dcid_len);
		pos += ctx->ep->peer_orig_dcid_len;
	}

	/* initial_source_connection_id, this is our CID */
	if (ctx->ep != NULL && ctx->ep->my_cid_len > 0) {
		if (pos + 2 + ctx->ep->my_cid_len > max_len) {
			return -ENOBUFS;
		}

		buf[pos++] = QUIC_INITIAL_SOURCE_CONNECTION_ID;
		buf[pos++] = ctx->ep->my_cid_len;  /* length */
		memcpy(&buf[pos], ctx->ep->my_cid, ctx->ep->my_cid_len);
		pos += ctx->ep->my_cid_len;
	}

	/* retry_source_connection_id, only when Retry was used */
	if (ctx->ep != NULL && ctx->ep->token.retry_used && ctx->ep->my_cid_len > 0) {
		if (pos + 2 + ctx->ep->my_cid_len > max_len) {
			return -ENOBUFS;
		}

		buf[pos++] = QUIC_RETRY_SOURCE_CONNECTION_ID;
		buf[pos++] = ctx->ep->my_cid_len;
		memcpy(&buf[pos], ctx->ep->my_cid, ctx->ep->my_cid_len);
		pos += ctx->ep->my_cid_len;
	}

	/* max_idle_timeout (0x01) in milliseconds */
	ret = quic_put_varint(&buf[pos], max_len - pos, 0x01);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	val_size = quic_get_varint_size(CONFIG_QUIC_MAX_IDLE_TIMEOUT);
	ret = quic_put_varint(&buf[pos], max_len - pos, val_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ret = quic_put_varint(&buf[pos], max_len - pos, CONFIG_QUIC_MAX_IDLE_TIMEOUT);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	/* max_udp_payload_size (0x03) */
	ret = quic_put_varint(&buf[pos], max_len - pos, 0x03);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	max_payload_size = quic_get_local_max_udp_payload_size(ctx->ep);

	val_size = quic_get_varint_size(max_payload_size);
	ret = quic_put_varint(&buf[pos], max_len - pos, val_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ret = quic_put_varint(&buf[pos], max_len - pos, max_payload_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	/* initial_max_data (0x04), connection-level flow control */
	ret = quic_put_varint(&buf[pos], max_len - pos, 0x04);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	val_size = quic_get_varint_size(CONFIG_QUIC_INITIAL_MAX_DATA);
	ret = quic_put_varint(&buf[pos], max_len - pos, val_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ret = quic_put_varint(&buf[pos], max_len - pos,
			      CONFIG_QUIC_INITIAL_MAX_DATA);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	/* initial_max_stream_data_bidi_local (0x05) */
	ret = quic_put_varint(&buf[pos], max_len - pos, 0x05);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	val_size = quic_get_varint_size(CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL);
	ret = quic_put_varint(&buf[pos], max_len - pos, val_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ret = quic_put_varint(&buf[pos], max_len - pos,
			      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_LOCAL);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	/* initial_max_stream_data_bidi_remote (0x06) */
	ret = quic_put_varint(&buf[pos], max_len - pos, 0x06);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	val_size = quic_get_varint_size(CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE);
	ret = quic_put_varint(&buf[pos], max_len - pos, val_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ret = quic_put_varint(&buf[pos], max_len - pos,
			      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_BIDI_REMOTE);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	/* initial_max_stream_data_uni (0x07) */
	ret = quic_put_varint(&buf[pos], max_len - pos, 0x07);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	val_size = quic_get_varint_size(CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_UNI);
	ret = quic_put_varint(&buf[pos], max_len - pos, val_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ret = quic_put_varint(&buf[pos], max_len - pos,
			      CONFIG_QUIC_INITIAL_MAX_STREAM_DATA_UNI);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	/* initial_max_streams_bidi (0x08) */
	ret = quic_put_varint(&buf[pos], max_len - pos, 0x08);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	val_size = quic_get_varint_size(CONFIG_QUIC_INITIAL_MAX_STREAMS_BIDI);
	ret = quic_put_varint(&buf[pos], max_len - pos, val_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ret = quic_put_varint(&buf[pos], max_len - pos,
			      CONFIG_QUIC_INITIAL_MAX_STREAMS_BIDI);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	/* initial_max_streams_uni (0x09) */
	ret = quic_put_varint(&buf[pos], max_len - pos, 0x09);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	val_size = quic_get_varint_size(CONFIG_QUIC_INITIAL_MAX_STREAMS_UNI);
	ret = quic_put_varint(&buf[pos], max_len - pos, val_size);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ret = quic_put_varint(&buf[pos], max_len - pos,
			      CONFIG_QUIC_INITIAL_MAX_STREAMS_UNI);
	if (ret <= 0) {
		return -ENOBUFS;
	}
	pos += ret;

	ctx->local_tp_len = pos;

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_DBG("Built transport parameters, len=%zu", pos);
		NET_HEXDUMP_DBG(ctx->local_tp, ctx->local_tp_len, "Transport params:");
	}

	return 0;
}

/*
 * Build EncryptedExtensions message
 * Must include QUIC transport parameters (extension type 0x39)
 */
static int build_encrypted_extensions(struct quic_tls_context *ctx,
				      uint8_t *buf, size_t buf_size,
				      size_t *out_len)
{
	size_t pos = 0;
	size_t ext_len_pos;
	size_t total_ext_len;

	/* Extensions length placeholder */
	ext_len_pos = pos;
	pos += 2;

	/* ALPN extension (type 0x10) if we negotiated a protocol */
	if (ctx->negotiated_alpn != NULL) {
		uint16_t proto_list_len;
		size_t alpn_len = strlen(ctx->negotiated_alpn);
		size_t ext_data_len = 2 + 1 + alpn_len; /* list len + proto len + proto */

		if (pos + 4 + ext_data_len > buf_size) {
			return -ENOBUFS;
		}

		/* Extension type: ALPN (0x0010) */
		buf[pos++] = 0x00;
		buf[pos++] = 0x10;

		/* Extension length */
		buf[pos++] = (ext_data_len >> 8) & 0xFF;
		buf[pos++] = ext_data_len & 0xFF;

		/* ALPN protocol list length (2 bytes) */
		proto_list_len = 1 + alpn_len;

		buf[pos++] = (proto_list_len >> 8) & 0xFF;
		buf[pos++] = proto_list_len & 0xFF;

		/* Protocol name length (1 byte) + protocol name */
		buf[pos++] = alpn_len;
		memcpy(&buf[pos], ctx->negotiated_alpn, alpn_len);
		pos += alpn_len;

		NET_DBG("Added ALPN extension: %s", ctx->negotiated_alpn);
	}

	if (quic_0rtt_enabled() && ctx->early_data_accepted) {
		if (pos + 4 > buf_size) {
			return -ENOBUFS;
		}

		buf[pos++] = 0x00;
		buf[pos++] = TLS_EXT_EARLY_DATA;
		buf[pos++] = 0x00;
		buf[pos++] = 0x00;
	}

	/* QUIC Transport Parameters extension (type 0x39) */
	if (ctx->local_tp_len > 0) {
		if (pos + 4 + ctx->local_tp_len > buf_size) {
			return -ENOBUFS;
		}

		/* Extension type:  quic_transport_parameters */
		buf[pos++] = 0x00;
		buf[pos++] = 0x39;

		/* Extension length */
		buf[pos++] = (ctx->local_tp_len >> 8) & 0xFF;
		buf[pos++] = ctx->local_tp_len & 0xFF;

		/* Extension data */
		memcpy(&buf[pos], ctx->local_tp, ctx->local_tp_len);
		pos += ctx->local_tp_len;
	}

	/* Fill in total extensions length */
	total_ext_len = pos - ext_len_pos - 2;
	buf[ext_len_pos] = (total_ext_len >> 8) & 0xFF;
	buf[ext_len_pos + 1] = total_ext_len & 0xFF;

	*out_len = pos;
	return 0;
}

/*
 * Build Certificate message with full chain (TLS 1.3 format)
 *
 * Certificate {
 *   opaque certificate_request_context<0..2^8-1>;
 *   CertificateEntry certificate_list<0..2^24-1>;
 * }
 *
 * CertificateEntry {
 *   opaque cert_data<1..2^24-1>;
 *   Extension extensions<0..2^16-1>;
 * }
 */
#if !defined(MBEDTLS_X509_CRT_PARSE_C)
static int build_certificate(struct quic_tls_context *ctx,
			     uint8_t *buf, size_t buf_size,
			     size_t *out_len)
{
	size_t pos = 0;
	size_t cert_list_len_pos;
	size_t cert_list_len;

	/* Certificate request context
	 * - Empty (0 length) for server certificate
	 * - Non-empty for client certificate (echoes server's CertificateRequest context)
	 */
	if (ctx->server_requested_cert && ctx->cert_request_context_len > 0) {
		/* Client certificate, include context from CertificateRequest */
		buf[pos++] = ctx->cert_request_context_len;
		memcpy(&buf[pos], ctx->cert_request_context, ctx->cert_request_context_len);
		pos += ctx->cert_request_context_len;
	} else {
		/* Server certificate, empty context */
		buf[pos++] = 0;
	}

	/* Certificate list length placeholder (3 bytes) */
	cert_list_len_pos = pos;
	pos += 3;

	/* Add each intermediate certificate in the chain, resolved from sec_tags */
	credentials_lock();

	for (size_t i = 0; i < ctx->cert_chain_count; i++) {
		struct tls_credential *cred;

		cred = credential_get(ctx->cert_chain_tags[i],
				      TLS_CREDENTIAL_CA_CERTIFICATE);
		if (cred == NULL) {
			cred = credential_get(ctx->cert_chain_tags[i],
					      TLS_CREDENTIAL_PUBLIC_CERTIFICATE);
		}

		if (cred == NULL || cred->buf == NULL || cred->len == 0) {
			NET_DBG("No certificate found for chain tag %d",
				ctx->cert_chain_tags[i]);
			credentials_unlock();
			return -ENOENT;
		}

		if (pos + 3 + cred->len + 2 > buf_size) {
			NET_DBG("Certificate buffer overflow at chain index %zu", i);
			credentials_unlock();
			return -ENOBUFS;
		}

		/* cert_data length (3 bytes, big-endian) */
		buf[pos++] = (cred->len >> 16) & 0xFF;
		buf[pos++] = (cred->len >> 8) & 0xFF;
		buf[pos++] = cred->len & 0xFF;

		/* cert_data */
		memcpy(&buf[pos], cred->buf, cred->len);
		pos += cred->len;

		/* Extensions (empty for now) */
		buf[pos++] = 0x00;
		buf[pos++] = 0x00;
	}

	credentials_unlock();

	/* Fill in certificate list length */
	cert_list_len = pos - cert_list_len_pos - 3;
	buf[cert_list_len_pos] = (cert_list_len >> 16) & 0xFF;
	buf[cert_list_len_pos + 1] = (cert_list_len >> 8) & 0xFF;
	buf[cert_list_len_pos + 2] = cert_list_len & 0xFF;

	*out_len = pos;

	NET_DBG("Built Certificate message with %zu certs, total %zu bytes",
		ctx->cert_chain_count, pos);

	return 0;
}
#else /* !MBEDTLS_X509_CRT_PARSE_C */
/*
 * This version iterates over the mbedtls_x509_crt chain structure
 * instead of using raw certificate pointers.
 */
static int build_certificate(struct quic_tls_context *ctx,
			     uint8_t *buf, size_t buf_size,
			     size_t *out_len)
{
	size_t pos = 0;
	size_t cert_list_len_pos;
	size_t cert_list_len;
	mbedtls_x509_crt *cert;
	size_t cert_count = 0;

	/* Certificate request context
	 * - Empty (0 length) for server certificate
	 * - Non-empty for client certificate (echoes server's CertificateRequest context)
	 */
	if (ctx->server_requested_cert && ctx->cert_request_context_len > 0) {
		/* Client certificate, include context from CertificateRequest */
		buf[pos++] = ctx->cert_request_context_len;
		memcpy(&buf[pos], ctx->cert_request_context, ctx->cert_request_context_len);
		pos += ctx->cert_request_context_len;
	} else {
		/* Server certificate, empty context */
		buf[pos++] = 0;
	}

	/* Certificate list length placeholder (3 bytes) */
	cert_list_len_pos = pos;
	pos += 3;

	/* Iterate over the certificate chain using mbedtls_x509_crt linked list */
	for (cert = &ctx->own_cert; cert != NULL; cert = cert->next) {
		/* Skip if this cert entry has no data */
		if (cert->raw.len == 0) {
			continue;
		}

		if (pos + 3 + cert->raw.len + 2 > buf_size) {
			NET_DBG("Certificate buffer overflow at chain index %zu", cert_count);
			return -ENOBUFS;
		}

		/* cert_data length (3 bytes, big-endian) */
		buf[pos++] = (cert->raw.len >> 16) & 0xFF;
		buf[pos++] = (cert->raw.len >> 8) & 0xFF;
		buf[pos++] = cert->raw.len & 0xFF;

		/* cert_data, use the DER-encoded certificate from mbedtls structure */
		memcpy(&buf[pos], cert->raw.p, cert->raw.len);
		pos += cert->raw.len;

		/* Extensions (empty for now) */
		buf[pos++] = 0x00;
		buf[pos++] = 0x00;

		cert_count++;
	}

	/* Fill in certificate list length */
	cert_list_len = pos - cert_list_len_pos - 3;
	buf[cert_list_len_pos] = (cert_list_len >> 16) & 0xFF;
	buf[cert_list_len_pos + 1] = (cert_list_len >> 8) & 0xFF;
	buf[cert_list_len_pos + 2] = cert_list_len & 0xFF;

	*out_len = pos;

	NET_DBG("Built Certificate message with %zu certs, total %zu bytes",
		cert_count, pos);

	return 0;
}
#endif /* !MBEDTLS_X509_CRT_PARSE_C */

/*
 * Convert raw ECDSA signature (r||s) to DER-encoded ASN.1 format.
 * TLS 1.3 requires DER encoding: SEQUENCE { INTEGER r, INTEGER s }
 *
 * @param raw_sig Raw signature (r || s), typically 64 bytes for P-256
 * @param raw_len Length of raw signature
 * @param der_sig Output buffer for DER-encoded signature
 * @param der_size Size of output buffer
 * @param der_len Output: actual length of DER signature
 * @return 0 on success, negative on error
 */
static int ecdsa_raw_to_der(const uint8_t *raw_sig, size_t raw_len,
			    uint8_t *der_sig, size_t der_size, size_t *der_len)
{
	size_t half = raw_len / 2;
	const uint8_t *r = raw_sig;
	const uint8_t *s = raw_sig + half;
	size_t r_len = half;
	size_t s_len = half;
	size_t pos = 0;
	size_t r_pad, s_pad;
	size_t seq_len;

	/* Skip leading zeros but keep at least one byte */
	while (r_len > 1 && r[0] == 0) {
		r++;
		r_len--;
	}
	while (s_len > 1 && s[0] == 0) {
		s++;
		s_len--;
	}

	/* Add padding byte if high bit is set (to keep it positive) */
	r_pad = (r[0] & 0x80) ? 1 : 0;
	s_pad = (s[0] & 0x80) ? 1 : 0;

	seq_len = 2 + r_len + r_pad + 2 + s_len + s_pad;

	/* Check output buffer size */
	if (der_size < 2 + seq_len) {
		return -ENOBUFS;
	}

	/* SEQUENCE tag and length */
	der_sig[pos++] = 0x30;
	if (seq_len < 128) {
		der_sig[pos++] = seq_len;
	} else {
		/* For signatures, length should fit in one byte */
		return -EINVAL;
	}

	/* INTEGER r */
	der_sig[pos++] = 0x02;
	der_sig[pos++] = r_len + r_pad;
	if (r_pad) {
		der_sig[pos++] = 0x00;
	}
	memcpy(&der_sig[pos], r, r_len);
	pos += r_len;

	/* INTEGER s */
	der_sig[pos++] = 0x02;
	der_sig[pos++] = s_len + s_pad;
	if (s_pad) {
		der_sig[pos++] = 0x00;
	}
	memcpy(&der_sig[pos], s, s_len);
	pos += s_len;

	*der_len = pos;
	return 0;
}

/*
 * Build CertificateVerify message
 */
static int build_certificate_verify(struct quic_tls_context *ctx,
				    uint8_t *buf, size_t buf_size,
				    size_t *out_len)
{
	/*
	 * CertificateVerify contains a signature over:
	 * - 64 spaces (0x20)
	 * - "TLS 1.3, server CertificateVerify" or "TLS 1.3, client CertificateVerify"
	 * - 0x00
	 * - transcript hash
	 */
	static const char server_context[] = TLS13_SIG_CONTEXT_SERVER;
	static const char client_context[] = TLS13_SIG_CONTEXT_CLIENT;
	const char *context_string;
	size_t context_len;
	uint8_t transcript[QUIC_HASH_MAX_LEN];
	size_t transcript_len;
	uint8_t to_sign[TLS13_CERT_VERIFY_PADDING_LEN +
			sizeof(server_context) + QUIC_HASH_MAX_LEN];
	size_t to_sign_len;
	uint8_t signature[PSA_SIGNATURE_MAX_SIZE];
	size_t signature_len;
	size_t key_bits;
	psa_key_attributes_t key_attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_algorithm_t sig_hash_alg;
	uint16_t sig_alg_id;
	uint8_t der_sig[PSA_SIGNATURE_MAX_SIZE];
	size_t der_len;
	psa_status_t attr_status;
	psa_status_t status;
	int ret;
	size_t pos = 0;

	/* Use correct context string based on whether we are server or client */
	if (ctx->ep->is_server) {
		context_string = server_context;
		context_len = sizeof(server_context);
	} else {
		context_string = client_context;
		context_len = sizeof(client_context);
	}

	/* Build content to sign */
	memset(to_sign, TLS13_CERT_VERIFY_PADDING_BYTE, TLS13_CERT_VERIFY_PADDING_LEN);
	to_sign_len = TLS13_CERT_VERIFY_PADDING_LEN;

	memcpy(&to_sign[to_sign_len], context_string, context_len);
	to_sign_len += context_len; /* includes null terminator */

	ret = transcript_hash_get(ctx, transcript, &transcript_len);
	if (ret != 0) {
		return ret;
	}

	memcpy(&to_sign[to_sign_len], transcript, transcript_len);
	to_sign_len += transcript_len;

	/* For TLS 1.3 CertificateVerify, the signature algorithm is determined by
	 * the key type, NOT the cipher suite's hash. Query the key to determine
	 * the correct hash algorithm.
	 */
	attr_status = psa_get_key_attributes(ctx->signing_key_id, &key_attr);
	if (attr_status != PSA_SUCCESS) {
		NET_DBG("Failed to get signing key attributes: %d", attr_status);
		return -EIO;
	}

	key_bits = psa_get_key_bits(&key_attr);
	psa_reset_key_attributes(&key_attr);

	/* Determine hash algorithm based on EC key size:
	 * - P-256 (256 bits) -> SHA-256
	 * - P-384 (384 bits) -> SHA-384
	 */
	if (key_bits == 256) {
		sig_hash_alg = PSA_ALG_SHA_256;
		sig_alg_id = 0x0403; /* ecdsa_secp256r1_sha256 */
	} else if (key_bits == 384) {
		sig_hash_alg = PSA_ALG_SHA_384;
		sig_alg_id = 0x0503; /* ecdsa_secp384r1_sha384 */
	} else {
		NET_DBG("Unsupported EC key size: %zu bits", key_bits);
		return -EINVAL;
	}

	NET_DBG("CertificateVerify: to_sign_len=%zu, transcript_len=%zu, key_bits=%zu",
		to_sign_len, transcript_len, key_bits);

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_HEXDUMP_DBG(to_sign, MIN(to_sign_len, 128), "Content to sign (first 128):");
		NET_HEXDUMP_DBG(transcript, transcript_len, "Transcript hash:");
	}

	/* Sign the content directly, ECDSA will hash internally with key-appropriate hash */
	status = psa_sign_message(ctx->signing_key_id,
				  PSA_ALG_ECDSA(sig_hash_alg),
				  to_sign, to_sign_len,
				  signature, sizeof(signature),
				  &signature_len);
	if (status != PSA_SUCCESS) {
		NET_DBG("psa_sign_message failed: %d", status);
		return -EIO;
	}

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_DBG("Raw signature length: %zu", signature_len);
		NET_HEXDUMP_DBG(signature, signature_len, "Raw ECDSA signature:");
	}

	/* Convert raw ECDSA signature to DER format for TLS */
	ret = ecdsa_raw_to_der(signature, signature_len, der_sig, sizeof(der_sig), &der_len);
	if (ret != 0) {
		NET_DBG("Failed to convert signature to DER: %d", ret);
		return ret;
	}

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_DBG("DER signature length: %zu", der_len);
		NET_HEXDUMP_DBG(der_sig, der_len, "DER-encoded signature:");
	}

	/* Build CertificateVerify message */
	/* Use sig_alg_id determined earlier from key size */
	NET_DBG("Using signature algorithm 0x%04x", sig_alg_id);
	buf[pos++] = (sig_alg_id >> 8) & 0xFF;
	buf[pos++] = sig_alg_id & 0xFF;

	/* Signature length (DER-encoded) */
	buf[pos++] = (der_len >> 8) & 0xFF;
	buf[pos++] = der_len & 0xFF;

	/* DER-encoded signature */
	memcpy(&buf[pos], der_sig, der_len);
	pos += der_len;

	NET_DBG("CertificateVerify message length: %zu", pos);

	*out_len = pos;
	return 0;
}

/*
 * Build CertificateRequest message (TLS 1.3)
 *
 * CertificateRequest {
 *   opaque certificate_request_context<0..2^8-1>;
 *   Extension extensions<2.. 2^16-1>;
 * }
 *
 * Required extension: signature_algorithms
 */
static int build_certificate_request(struct quic_tls_context *ctx,
				     uint8_t *buf, size_t buf_size,
				     size_t *out_len)
{
	size_t pos = 0;
	size_t ext_len_pos;
	size_t sig_algs_len_pos;
	size_t sig_algs_data_len;
	size_t ext_len;
	int ret;

	/* Certificate request context (can be used to correlate request/response).
	 * Using a random 8-byte context. The peer echoes this back, so it must
	 * not expose the state of a non-cryptographic generator.
	 */
	buf[pos++] = QUIC_CERT_REQ_CONTEXT_LEN;  /* context length */
	ret = sys_csrand_get(&buf[pos], QUIC_CERT_REQ_CONTEXT_LEN);
	if (ret != 0) {
		return ret;
	}

	/* Save context for later verification */
	memcpy(ctx->cert_request_context, &buf[pos], QUIC_CERT_REQ_CONTEXT_LEN);
	ctx->cert_request_context_len = QUIC_CERT_REQ_CONTEXT_LEN;
	pos += QUIC_CERT_REQ_CONTEXT_LEN;

	/* Extensions length placeholder */
	ext_len_pos = pos;
	pos += 2;

	/* signature_algorithms extension (required) */
	buf[pos++] = 0x00;
	buf[pos++] = 0x0D;  /* signature_algorithms type */

	sig_algs_len_pos = pos;
	pos += 2;  /* extension length placeholder */
	pos += 2;  /* supported_signature_algorithms length placeholder */

	/* List supported signature algorithms */
	/* ecdsa_secp256r1_sha256 (0x0403) */
	buf[pos++] = 0x04;
	buf[pos++] = 0x03;

	/* ecdsa_secp384r1_sha384 (0x0503) */
	buf[pos++] = 0x05;
	buf[pos++] = 0x03;

	/* rsa_pss_rsae_sha256 (0x0804) */
	buf[pos++] = 0x08;
	buf[pos++] = 0x04;

	/* Fill in lengths */
	sig_algs_data_len = pos - sig_algs_len_pos - 4;
	buf[sig_algs_len_pos] = 0x00;
	buf[sig_algs_len_pos + 1] = (sig_algs_data_len + 2) & 0xFF;
	buf[sig_algs_len_pos + 2] = 0x00;
	buf[sig_algs_len_pos + 3] = sig_algs_data_len & 0xFF;

	/* Fill in total extensions length */
	ext_len = pos - ext_len_pos - 2;
	buf[ext_len_pos] = (ext_len >> 8) & 0xFF;
	buf[ext_len_pos + 1] = ext_len & 0xFF;

	*out_len = pos;

	NET_DBG("Built CertificateRequest message, %zu bytes", pos);

	return 0;
}

/*
 * Build Finished message
 */
static int build_finished(struct quic_tls_context *ctx,
			  uint8_t *buf, size_t buf_size,
			  size_t *out_len)
{
	/*
	 * Finished = HMAC(finished_key, transcript_hash)
	 * finished_key = HKDF-Expand-Label(server_hs_traffic_secret, "finished", "", hash_len)
	 */
	uint8_t finished_key[QUIC_HASH_MAX_LEN];
	uint8_t transcript[QUIC_HASH_MAX_LEN];
	size_t transcript_len;
	uint8_t verify_data[QUIC_HASH_MAX_LEN];
	size_t verify_data_len;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hmac_key_id;
	psa_status_t status;
	int ret;

	/* Derive finished_key */
	ret = quic_hkdf_expand_label_ex(ctx->ks.hash_alg,
					ctx->ks.server_hs_traffic_secret,
					ctx->ks.hash_len,
					(const uint8_t *)"finished",
					sizeof("finished") - 1,
					NULL, 0,
					finished_key, ctx->ks.hash_len);
	if (ret != 0) {
		NET_DBG("Failed to derive finished_key: %d", ret);
		return ret;
	}

	/* Get current transcript hash */
	ret = transcript_hash_get(ctx, transcript, &transcript_len);
	if (ret != 0) {
		NET_DBG("Failed to get transcript hash: %d", ret);
		return ret;
	}

	/* Compute HMAC */
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_HMAC(ctx->ks.hash_alg));
	psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);

	status = psa_import_key(&attr, finished_key, ctx->ks.hash_len, &hmac_key_id);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to import HMAC key: %d", status);
		return -EIO;
	}

	status = psa_mac_compute(hmac_key_id,
				 PSA_ALG_HMAC(ctx->ks.hash_alg),
				 transcript, transcript_len,
				 verify_data, ctx->ks.hash_len,
				 &verify_data_len);

	psa_destroy_key(hmac_key_id);

	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to compute HMAC: %d", status);
		return -EIO;
	}

	/* Copy verify_data to output */
	if (verify_data_len > buf_size) {
		return -ENOBUFS;
	}

	memcpy(buf, verify_data, verify_data_len);
	*out_len = verify_data_len;

	return 0;
}

/*
 * Build client's Finished message
 * Uses client_hs_traffic_secret instead of server_hs_traffic_secret
 */
static int build_client_finished(struct quic_tls_context *ctx,
				 uint8_t *buf, size_t buf_size,
				 size_t *out_len)
{
	uint8_t finished_key[QUIC_HASH_MAX_LEN];
	uint8_t transcript[QUIC_HASH_MAX_LEN];
	size_t transcript_len;
	uint8_t verify_data[QUIC_HASH_MAX_LEN];
	size_t verify_data_len;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hmac_key_id;
	psa_status_t status;
	int ret;

	/* Derive finished_key from CLIENT handshake traffic secret */
	ret = quic_hkdf_expand_label_ex(ctx->ks.hash_alg,
					ctx->ks.client_hs_traffic_secret,
					ctx->ks.hash_len,
					(const uint8_t *)"finished",
					sizeof("finished") - 1,
					NULL, 0,
					finished_key, ctx->ks.hash_len);
	if (ret != 0) {
		NET_DBG("Failed to derive client finished_key: %d", ret);
		return ret;
	}

	/* Get current transcript hash */
	ret = transcript_hash_get(ctx, transcript, &transcript_len);
	if (ret != 0) {
		NET_DBG("Failed to get transcript hash: %d", ret);
		return ret;
	}

	/* Compute HMAC */
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_HMAC(ctx->ks.hash_alg));
	psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);

	status = psa_import_key(&attr, finished_key, ctx->ks.hash_len, &hmac_key_id);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to import HMAC key: %d", status);
		return -EIO;
	}

	status = psa_mac_compute(hmac_key_id,
				 PSA_ALG_HMAC(ctx->ks.hash_alg),
				 transcript, transcript_len,
				 verify_data, ctx->ks.hash_len,
				 &verify_data_len);

	psa_destroy_key(hmac_key_id);

	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to compute HMAC: %d", status);
		return -EIO;
	}

	if (verify_data_len > buf_size) {
		return -ENOBUFS;
	}

	memcpy(buf, verify_data, verify_data_len);
	*out_len = verify_data_len;

	return 0;
}

/*
 * Verify a Finished message received from the peer (RFC 8446 Section 4.4.4)
 *
 * verify_data = HMAC(finished_key, transcript_hash), where finished_key comes
 * from the peer's handshake traffic secret and the transcript covers every
 * handshake message up to but not including this one. The caller must not have
 * added the Finished message to the transcript yet.
 */
static int verify_peer_finished(struct quic_tls_context *ctx,
				const uint8_t *msg, size_t msg_len)
{
	const uint8_t *peer_secret;
	uint8_t finished_key[QUIC_HASH_MAX_LEN];
	uint8_t transcript[QUIC_HASH_MAX_LEN];
	size_t transcript_len;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t hmac_key_id;
	psa_status_t status;
	int ret;

	if (msg_len != ctx->ks.hash_len) {
		NET_DBG("Finished is %zu bytes, expected %zu", msg_len, ctx->ks.hash_len);
		return -EBADMSG;
	}

	/* A server verifies the client's Finished and vice versa. */
	peer_secret = ctx->ep->is_server ? ctx->ks.client_hs_traffic_secret :
					   ctx->ks.server_hs_traffic_secret;

	ret = quic_hkdf_expand_label_ex(ctx->ks.hash_alg,
					peer_secret, ctx->ks.hash_len,
					(const uint8_t *)TLS13_LABEL_FINISHED,
					strlen(TLS13_LABEL_FINISHED),
					NULL, 0,
					finished_key, ctx->ks.hash_len);
	if (ret != 0) {
		NET_DBG("Failed to derive peer finished_key: %d", ret);
		return ret;
	}

	ret = transcript_hash_get(ctx, transcript, &transcript_len);
	if (ret != 0) {
		NET_DBG("Failed to get transcript hash: %d", ret);
		goto out;
	}

	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_MESSAGE);
	psa_set_key_algorithm(&attr, PSA_ALG_HMAC(ctx->ks.hash_alg));
	psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);

	status = psa_import_key(&attr, finished_key, ctx->ks.hash_len, &hmac_key_id);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to import HMAC key: %d", status);
		ret = -EIO;
		goto out;
	}

	/* psa_mac_verify() compares in constant time. */
	status = psa_mac_verify(hmac_key_id, PSA_ALG_HMAC(ctx->ks.hash_alg),
				transcript, transcript_len, msg, msg_len);

	psa_destroy_key(hmac_key_id);

	if (status != PSA_SUCCESS) {
		NET_DBG("Peer Finished did not verify (%d)", status);
		ret = -EBADMSG;
		goto out;
	}

	ret = 0;
out:
	crypto_zero(finished_key, sizeof(finished_key));
	crypto_zero(transcript, sizeof(transcript));

	return ret;
}

/*
 * Send client's Certificate and CertificateVerify messages
 * Called when server requested client authentication via CertificateRequest
 *
 * The receive buffer still holds CRYPTO bytes for retransmission checks.
 * Build each outgoing message in the transmit buffer after its header.
 */
ZTESTABLE_STATIC int send_client_certificate(struct quic_tls_context *ctx)
{
	uint8_t *wrapped = tls_tx_buf;
	size_t wrapped_size = sizeof(tls_tx_buf);
	uint8_t *msg_buf = wrapped + TLS_HANDSHAKE_HEADER_LEN;
	size_t msg_buf_size = wrapped_size - TLS_HANDSHAKE_HEADER_LEN;
	size_t msg_len, wrapped_len;
	int ret;

	/* Send Certificate message */
	if (ctx->my_cert != NULL && ctx->my_cert_len > 0 && ctx->signing_key_id != 0) {
		ret = build_certificate(ctx, msg_buf, msg_buf_size, &msg_len);
		if (ret != 0) {
			NET_DBG("Failed to build client Certificate: %d", ret);
			return ret;
		}

		ret = wrap_handshake_message(TLS_HS_CERTIFICATE,
					     msg_buf, msg_len,
					     wrapped, wrapped_size,
					     &wrapped_len);
		if (ret != 0) {
			return ret;
		}

		ret = transcript_update(ctx, wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}

		if (ctx->send_cb != NULL) {
			ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
					   wrapped, wrapped_len);
			if (ret != 0) {
				NET_DBG("Failed to send client Certificate: %d", ret);
				return ret;
			}
		}

		NET_DBG("[%p] Client sent Certificate", ctx->ep);

		/* Send CertificateVerify */
		ret = build_certificate_verify(ctx, msg_buf, msg_buf_size, &msg_len);
		if (ret != 0) {
			NET_DBG("Failed to build client CertificateVerify: %d", ret);
			return ret;
		}

		ret = wrap_handshake_message(TLS_HS_CERTIFICATE_VERIFY,
					     msg_buf, msg_len,
					     wrapped, wrapped_size,
					     &wrapped_len);
		if (ret != 0) {
			return ret;
		}

		ret = transcript_update(ctx, wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}

		if (ctx->send_cb != NULL) {
			ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
					   wrapped, wrapped_len);
			if (ret != 0) {
				NET_DBG("Failed to send client CertificateVerify: %d", ret);
				return ret;
			}
		}

		NET_DBG("[%p] Client sent CertificateVerify", ctx->ep);
	} else {
		/* No client certificate available, send empty Certificate message */
		ret = build_certificate(ctx, msg_buf, msg_buf_size, &msg_len);
		if (ret != 0) {
			NET_DBG("Failed to build empty client Certificate: %d", ret);
			return ret;
		}

		ret = wrap_handshake_message(TLS_HS_CERTIFICATE,
					     msg_buf, msg_len,
					     wrapped, wrapped_size,
					     &wrapped_len);
		if (ret != 0) {
			return ret;
		}

		ret = transcript_update(ctx, wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}

		if (ctx->send_cb != NULL) {
			ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
					   wrapped, wrapped_len);
			if (ret != 0) {
				NET_DBG("Failed to send empty client Certificate: %d", ret);
				return ret;
			}
		}

		NET_DBG("[%p] Client sent empty Certificate (no client cert configured)", ctx->ep);
	}

	return 0;
}

/*
 * Send client's Finished message
 */
static int send_client_finished(struct quic_tls_context *ctx)
{
	uint8_t msg_buf[64];
	uint8_t wrapped[72];
	size_t msg_len, wrapped_len;
	int ret;

	ret = build_client_finished(ctx, msg_buf, sizeof(msg_buf), &msg_len);
	if (ret != 0) {
		NET_DBG("Failed to build client Finished: %d", ret);
		return ret;
	}

	ret = wrap_handshake_message(TLS_HS_FINISHED,
				     msg_buf, msg_len,
				     wrapped, sizeof(wrapped),
				     &wrapped_len);
	if (ret != 0) {
		return ret;
	}

	/* Update transcript with client Finished */
	ret = transcript_update(ctx, wrapped, wrapped_len);
	if (ret != 0) {
		return ret;
	}

	/* Send at HANDSHAKE level */
	if (ctx->send_cb != NULL) {
		ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
				   wrapped, wrapped_len);
		if (ret != 0) {
			NET_DBG("Failed to send client Finished: %d", ret);
			return ret;
		}
	}

	NET_DBG("[EP:%p/%d] Client send finished", ctx->ep, quic_get_by_ep(ctx->ep));

	return 0;
}

ZTESTABLE_STATIC int parse_new_session_ticket(struct quic_tls_context *ctx,
					      const uint8_t *msg, size_t msg_len)
{
	size_t pos = 0;
	size_t ticket_nonce_pos;
	size_t ticket_pos;
	uint32_t ticket_lifetime;
	uint32_t ticket_age_add;
	uint32_t max_early_data_size = 0U;
	uint8_t ticket_nonce_len;
	uint16_t ticket_len;
	uint16_t extensions_len;
	size_t extensions_end;
	int ret;

	if (ctx->ep->is_server) {
		return -EINVAL;
	}

	if (msg_len < 13U) {
		return -EINVAL;
	}

	ret = tls_derive_resumption_master_secret(ctx);
	if (ret != 0) {
		return ret;
	}

	ticket_lifetime = ((uint32_t)msg[pos] << 24) |
			  ((uint32_t)msg[pos + 1] << 16) |
			  ((uint32_t)msg[pos + 2] << 8) |
			  (uint32_t)msg[pos + 3];
	pos += 4;

	ticket_age_add = ((uint32_t)msg[pos] << 24) |
			 ((uint32_t)msg[pos + 1] << 16) |
			 ((uint32_t)msg[pos + 2] << 8) |
			 (uint32_t)msg[pos + 3];
	pos += 4;

	ticket_nonce_len = msg[pos++];
	ticket_nonce_pos = pos;
	if (pos + ticket_nonce_len + 2U > msg_len) {
		return -EINVAL;
	}

	ticket_len = ((uint16_t)msg[pos + ticket_nonce_len] << 8) |
		     msg[pos + ticket_nonce_len + 1];
	if (ticket_len == 0U || ticket_len > QUIC_MAX_SESSION_TICKET_LEN) {
		return -EINVAL;
	}

	if (pos + ticket_nonce_len + 2U + ticket_len + 2U > msg_len) {
		return -EINVAL;
	}

	pos += ticket_nonce_len;
	pos += 2;
	ticket_pos = pos;

	pos += ticket_len;

	extensions_len = ((uint16_t)msg[pos] << 8) | msg[pos + 1];
	pos += 2;
	if (pos + extensions_len > msg_len) {
		return -EINVAL;
	}

	extensions_end = pos + extensions_len;
	while (pos + 4U <= extensions_end) {
		uint16_t ext_type = ((uint16_t)msg[pos] << 8) | msg[pos + 1];
		uint16_t ext_len = ((uint16_t)msg[pos + 2] << 8) | msg[pos + 3];

		pos += 4;
		if (pos + ext_len > extensions_end) {
			return -EINVAL;
		}

		if (ext_type == TLS_EXT_EARLY_DATA) {
			if (ext_len != 4U) {
				return -EINVAL;
			}

			max_early_data_size = ((uint32_t)msg[pos] << 24) |
					      ((uint32_t)msg[pos + 1] << 16) |
					      ((uint32_t)msg[pos + 2] << 8) |
					      (uint32_t)msg[pos + 3];

			/* RFC 9001 4.6.1: in QUIC this MUST be the fixed sentinel;
			 * any other value is a PROTOCOL_VIOLATION.
			 */
			if (max_early_data_size != QUIC_TLS_EARLY_DATA_SENTINEL) {
				NET_DBG("Invalid NewSessionTicket max_early_data_size %u",
					max_early_data_size);
				return -EPROTO;
			}
		}

		pos += ext_len;
	}

	if (pos != extensions_end) {
		return -EINVAL;
	}

	memset(&ctx->session_state, 0, sizeof(ctx->session_state));
	ctx->session_state.version = QUIC_SESSION_STATE_VERSION;
	ctx->session_state.cipher_suite = ctx->ks.cipher_suite;
	ctx->session_state.ticket_lifetime = ticket_lifetime;
	ctx->session_state.ticket_age_add = ticket_age_add;
	ctx->session_state.max_early_data_size =
		quic_0rtt_enabled() ? max_early_data_size : 0U;
	ctx->session_state.issue_time_ms = k_uptime_get();
	ctx->session_state.ticket_len = ticket_len;
	ctx->session_state.psk_len = ctx->ks.hash_len;
	memcpy(ctx->session_state.ticket, &msg[ticket_pos], ticket_len);
	ret = tls_derive_resumption_psk(ctx, &msg[ticket_nonce_pos], ticket_nonce_len,
					ctx->session_state.psk,
					sizeof(ctx->session_state.psk));
	if (ret != 0) {
		memset(&ctx->session_state, 0, sizeof(ctx->session_state));
		return ret;
	}

	quic_tls_snapshot_session_transport_params(ctx);
	ctx->session_state_valid = true;

	NET_DBG("[EP:%p/%d] Stored session ticket (%u bytes)",
		ctx->ep, quic_get_by_ep(ctx->ep), ticket_len);

	return 0;
}

static int quic_tls_send_new_session_ticket(struct quic_tls_context *ctx)
{
	uint8_t msg[96];
	uint8_t wrapped[104];
	uint8_t ticket_nonce[QUIC_SESSION_TICKET_NONCE_LEN];
	uint8_t ticket[QUIC_SESSION_TICKET_ID_LEN];
	uint8_t ticket_psk[QUIC_MAX_RESUMPTION_PSK_LEN];
	size_t pos = 0;
	size_t wrapped_len;
	uint32_t ticket_age_add;
	int ret;

	if (!tls_external_psk_cipher_supported(ctx->ks.cipher_suite)) {
		return -ENOTSUP;
	}

	ret = tls_derive_resumption_master_secret(ctx);
	if (ret != 0) {
		return ret;
	}

	ret = sys_csrand_get(ticket_nonce, sizeof(ticket_nonce));
	if (ret != 0) {
		return ret;
	}

	ret = sys_csrand_get(ticket, sizeof(ticket));
	if (ret != 0) {
		return ret;
	}

	ret = sys_csrand_get(&ticket_age_add, sizeof(ticket_age_add));
	if (ret != 0) {
		return ret;
	}

	ret = tls_derive_resumption_psk(ctx, ticket_nonce, sizeof(ticket_nonce),
					ticket_psk, sizeof(ticket_psk));
	if (ret != 0) {
		crypto_zero(ticket_psk, sizeof(ticket_psk));
		return ret;
	}

	ret = tls_server_ticket_cache_store(ticket, sizeof(ticket),
					    ticket_psk, ctx->ks.hash_len,
					    ctx->ks.cipher_suite,
					    QUIC_SESSION_TICKET_LIFETIME_SEC,
					    ticket_age_add,
					    quic_0rtt_enabled() ?
					    ctx->max_early_data_size : 0U,
					    ctx->negotiated_alpn);

	/* The resumption PSK now lives in the ticket cache; drop the stack copy. */
	crypto_zero(ticket_psk, sizeof(ticket_psk));

	if (ret != 0) {
		return ret;
	}

	msg[pos++] = (QUIC_SESSION_TICKET_LIFETIME_SEC >> 24) & 0xFF;
	msg[pos++] = (QUIC_SESSION_TICKET_LIFETIME_SEC >> 16) & 0xFF;
	msg[pos++] = (QUIC_SESSION_TICKET_LIFETIME_SEC >> 8) & 0xFF;
	msg[pos++] = QUIC_SESSION_TICKET_LIFETIME_SEC & 0xFF;
	msg[pos++] = (ticket_age_add >> 24) & 0xFF;
	msg[pos++] = (ticket_age_add >> 16) & 0xFF;
	msg[pos++] = (ticket_age_add >> 8) & 0xFF;
	msg[pos++] = ticket_age_add & 0xFF;
	msg[pos++] = sizeof(ticket_nonce);
	memcpy(&msg[pos], ticket_nonce, sizeof(ticket_nonce));
	pos += sizeof(ticket_nonce);
	msg[pos++] = 0x00;
	msg[pos++] = sizeof(ticket);
	memcpy(&msg[pos], ticket, sizeof(ticket));
	pos += sizeof(ticket);

	if (quic_0rtt_enabled() && ctx->max_early_data_size > 0U) {
		/* RFC 9001 4.6.1: QUIC always advertises the fixed sentinel; the
		 * server's configured byte cap is kept locally in the ticket
		 * cache and enforced per received early-data STREAM frame.
		 */
		msg[pos++] = 0x00;
		msg[pos++] = 0x08;
		msg[pos++] = 0x00;
		msg[pos++] = TLS_EXT_EARLY_DATA;
		msg[pos++] = 0x00;
		msg[pos++] = 0x04;
		msg[pos++] = (QUIC_TLS_EARLY_DATA_SENTINEL >> 24) & 0xFF;
		msg[pos++] = (QUIC_TLS_EARLY_DATA_SENTINEL >> 16) & 0xFF;
		msg[pos++] = (QUIC_TLS_EARLY_DATA_SENTINEL >> 8) & 0xFF;
		msg[pos++] = QUIC_TLS_EARLY_DATA_SENTINEL & 0xFF;
	} else {
		msg[pos++] = 0x00;
		msg[pos++] = 0x00;
	}

	ret = wrap_handshake_message(TLS_HS_NEW_SESSION_TICKET,
				     msg, pos,
				     wrapped, sizeof(wrapped), &wrapped_len);
	if (ret != 0) {
		return ret;
	}

	if (ctx->send_cb != NULL) {
		ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_APPLICATION,
				   wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int quic_tls_note_handshake_complete(struct quic_tls_context *ctx)
{
	return tls_derive_resumption_master_secret(ctx);
}

/* RFC 8446 ch. 4.3.2: a server that authenticates with a PSK does not
 * send a CertificateRequest.
 */
static bool server_requests_client_cert(const struct quic_tls_context *ctx)
{
	return !ctx->use_psk_key_schedule && ctx->options.verify_level > 0;
}

/*
 * Build and send EncryptedExtensions, Certificate, CertificateVerify, Finished
 *
 * Preserve received CRYPTO bytes for retransmission checks.
 */
static int send_server_handshake_flight(struct quic_tls_context *ctx)
{
	uint8_t *wrapped = tls_tx_buf;
	size_t wrapped_size = sizeof(tls_tx_buf);
	uint8_t *msg_buf = wrapped + TLS_HANDSHAKE_HEADER_LEN;
	size_t msg_buf_size = wrapped_size - TLS_HANDSHAKE_HEADER_LEN;
	size_t msg_len, wrapped_len;
	int ret;

	/* 1. EncryptedExtensions (must include QUIC transport parameters) */
	ret = build_encrypted_extensions(ctx, msg_buf, msg_buf_size, &msg_len);
	if (ret != 0) {
		return ret;
	}

	ret = wrap_handshake_message(TLS_HS_ENCRYPTED_EXTENSIONS,
				     msg_buf, msg_len,
				     wrapped, wrapped_size,
				     &wrapped_len);
	if (ret != 0) {
		return ret;
	}

	ret = transcript_update(ctx, wrapped, wrapped_len);
	if (ret != 0) {
		return ret;
	}

	if (ctx->send_cb != NULL) {
		ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
				   wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}
	}

	/* 2. CertificateRequest (optional, if we want client cert) */
	if (server_requests_client_cert(ctx)) {
		ret = build_certificate_request(ctx, msg_buf, msg_buf_size, &msg_len);
		if (ret != 0) {
			return ret;
		}

		ret = wrap_handshake_message(TLS_HS_CERTIFICATE_REQUEST,
					     msg_buf, msg_len,
					     wrapped, wrapped_size, &wrapped_len);
		if (ret != 0) {
			return ret;
		}

		ret = transcript_update(ctx, wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}

		if (ctx->send_cb != NULL) {
			ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
					   wrapped, wrapped_len);
			if (ret != 0) {
				return ret;
			}
		}

		/* Update state to expect client certificate */
		if (ctx->options.verify_level == MBEDTLS_SSL_VERIFY_REQUIRED) {
			ctx->expecting_client_cert = true;
		}
	}

	/* 3. Certificate (if we have one with a valid signing key) */
	if (!ctx->use_psk_key_schedule &&
	    ctx->my_cert != NULL && ctx->my_cert_len > 0 && ctx->signing_key_id != 0) {
		ret = build_certificate(ctx, msg_buf, msg_buf_size, &msg_len);
		if (ret != 0) {
			return ret;
		}

		ret = wrap_handshake_message(TLS_HS_CERTIFICATE,
					     msg_buf, msg_len,
					     wrapped, wrapped_size, &wrapped_len);
		if (ret != 0) {
			return ret;
		}

		ret = transcript_update(ctx, wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}

		if (ctx->send_cb != NULL) {
			ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
					   wrapped, wrapped_len);
			if (ret != 0) {
				return ret;
			}
		}

		/* 4. CertificateVerify */
		ret = build_certificate_verify(ctx, msg_buf, msg_buf_size, &msg_len);
		if (ret != 0) {
			return ret;
		}

		ret = wrap_handshake_message(TLS_HS_CERTIFICATE_VERIFY,
					     msg_buf, msg_len,
					     wrapped, wrapped_size, &wrapped_len);
		if (ret != 0) {
			return ret;
		}

		ret = transcript_update(ctx, wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}

		if (ctx->send_cb != NULL) {
			ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
					   wrapped, wrapped_len);
			if (ret != 0) {
				return ret;
			}
		}
	}

	/* 5. Finished */
	ret = build_finished(ctx, msg_buf, msg_buf_size, &msg_len);
	if (ret != 0) {
		return ret;
	}

	ret = wrap_handshake_message(TLS_HS_FINISHED,
				     msg_buf, msg_len,
				     wrapped, wrapped_size,
				     &wrapped_len);
	if (ret != 0) {
		return ret;
	}

	ret = transcript_update(ctx, wrapped, wrapped_len);
	if (ret != 0) {
		return ret;
	}

	/* Save transcript hash after Server Finished for app secret derivation */
	ret = transcript_hash_get(ctx, ctx->ks.server_finished_transcript,
				  &ctx->ks.server_finished_transcript_len);
	if (ret != 0) {
		NET_DBG("Failed to save Server Finished transcript hash");
		return ret;
	}

	if (ctx->send_cb != NULL) {
		ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_HANDSHAKE,
				   wrapped, wrapped_len);
		if (ret != 0) {
			return ret;
		}
	}

	/* Server can derive application secrets immediately after sending Finished.
	 * Unlike TLS over TCP, in QUIC the server doesn't wait for client's Finished
	 * to start using 1-RTT keys, both sides derive the same secrets.
	 */
	ret = derive_application_secrets(ctx);
	if (ret != 0) {
		NET_DBG("Failed to derive application secrets: %d", ret);
		return ret;
	}

	return 0;
}

/*
 * Parse ServerHello message (client side)
 *
 * ServerHello format:
 * - legacy_version: 0x0303 (TLS 1.2)
 * - random: 32 bytes
 * - legacy_session_id_echo: 1 byte length + data
 * - cipher_suite: 2 bytes
 * - legacy_compression_method: 1 byte (0x00)
 * - extensions: 2 bytes length + extension data
 */
ZTESTABLE_STATIC int parse_server_hello(struct quic_tls_context *ctx,
					const uint8_t *msg, size_t msg_len)
{
	size_t pos = 0;
	uint8_t session_id_len;
	uint16_t cipher_suite;
	size_t extensions_len;
	size_t extensions_end;
	bool got_key_share = false;
	bool got_version = false;
	bool server_selected_psk = false;

	if (msg_len < 38) {
		NET_DBG("ServerHello too short");
		return -EINVAL;
	}

	/* Legacy version (skip) */
	pos += 2;

	/* Server random */
	memcpy(ctx->server_random, &msg[pos], 32);
	pos += 32;

	/* Legacy session ID echo */
	session_id_len = msg[pos++];
	if (pos + session_id_len > msg_len) {
		return -EINVAL;
	}
	pos += session_id_len;

	/* Cipher suite */
	if (pos + 2 > msg_len) {
		return -EINVAL;
	}
	cipher_suite = (msg[pos] << 8) | msg[pos + 1];
	pos += 2;

	/* Verify cipher suite matches what we offered */
	if (cipher_suite != TLS_AES_128_GCM_SHA256 &&
	    cipher_suite != TLS_AES_256_GCM_SHA384) {
		NET_DBG("Unsupported cipher suite 0x%04x", cipher_suite);
		return -ENOTSUP;
	}

	/* RFC 8446 ch. 4.1.3: the server must select a suite from our offer.
	 * The offer already excludes suites the application filtered out
	 * and, with an external PSK, suites whose hash does not match the
	 * key, so checking the recorded offer covers the configured list and
	 * keeps a server that declines the PSK from picking a suite the PSK
	 * offer left out.
	 */
	if (!tls_suite_offered(ctx, cipher_suite)) {
		NET_DBG("Server selected cipher suite 0x%04x which was not offered",
			cipher_suite);
		return -ENOTSUP;
	}
	ctx->ks.cipher_suite = cipher_suite;

	NET_DBG("Server selected cipher suite 0x%04x", cipher_suite);

	/* Legacy compression method (skip) */
	if (pos >= msg_len) {
		return -EINVAL;
	}
	pos++;

	/* Extensions length */
	if (pos + 2 > msg_len) {
		return -EINVAL;
	}
	extensions_len = (msg[pos] << 8) | msg[pos + 1];
	pos += 2;

	if (pos + extensions_len > msg_len) {
		return -EINVAL;
	}
	extensions_end = pos + extensions_len;

	/* Parse extensions */
	while (pos + 4 <= extensions_end) {
		uint16_t ext_type = (msg[pos] << 8) | msg[pos + 1];
		uint16_t ext_len = (msg[pos + 2] << 8) | msg[pos + 3];

		pos += 4;
		if (pos + ext_len > extensions_end) {
			return -EINVAL;
		}

		switch (ext_type) {
		case TLS_EXT_SUPPORTED_VERSIONS:
			if (ext_len >= 2) {
				uint16_t version = (msg[pos] << 8) | msg[pos + 1];

				if (version != 0x0304) {
					NET_DBG("Server selected non-TLS 1.3 version 0x%04x",
						version);
					return -ENOTSUP;
				}
				got_version = true;
			}
			break;

		case TLS_EXT_KEY_SHARE:
			if (ext_len >= 4) {
				uint16_t group = (msg[pos] << 8) | msg[pos + 1];
				uint16_t key_len = (msg[pos + 2] << 8) | msg[pos + 3];

				if (pos + 4 + key_len > extensions_end) {
					return -EINVAL;
				}

				if (key_len > sizeof(ctx->peer_public_key)) {
					return -ENOBUFS;
				}

				/* Select the offered ephemeral matching the server's
				 * chosen group and destroy the unused one.
				 */
				if (group == MBEDTLS_SSL_IANA_TLS_GROUP_X25519) {
					if (ctx->ecdh_key_id2 != 0) {
						psa_destroy_key(ctx->ecdh_key_id2);
						ctx->ecdh_key_id2 = 0;
					}
				} else if (group == MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1 &&
					   ctx->ecdh_key_id2 != 0) {
					if (ctx->ecdh_key_id != 0) {
						psa_destroy_key(ctx->ecdh_key_id);
					}
					ctx->ecdh_key_id = ctx->ecdh_key_id2;
					ctx->ecdh_key_id2 = 0;
					memcpy(ctx->ecdh_public_key, ctx->ecdh_public_key2,
					       ctx->ecdh_public_key2_len);
					ctx->ecdh_public_key_len = ctx->ecdh_public_key2_len;
				} else {
					NET_DBG("Unsupported key share group 0x%04x", group);
					return -ENOTSUP;
				}
				ctx->ks.key_exchange_group = group;

				/* Store server's public key */
				memcpy(ctx->peer_public_key, &msg[pos + 4], key_len);
				ctx->peer_public_key_len = key_len;
				got_key_share = true;

				NET_DBG("Got server key share group 0x%04x, len: %u",
					group, key_len);
			}
			break;

		case TLS_EXT_PRE_SHARED_KEY:
			if (!ctx->psk_offered || ext_len != 2U) {
				return -EINVAL;
			}

			if (((uint16_t)msg[pos] << 8) | msg[pos + 1]) {
				return -ENOTSUP;
			}

			server_selected_psk = true;
			break;

		default:
			/* Ignore unknown extensions */
			break;
		}

		pos += ext_len;
	}

	if (!got_version) {
		NET_DBG("ServerHello missing supported_versions extension");
		return -EINVAL;
	}

	if (!got_key_share) {
		NET_DBG("ServerHello missing key_share extension");
		return -EINVAL;
	}

	if (server_selected_psk && !tls_external_psk_cipher_supported(cipher_suite)) {
		return -ENOTSUP;
	}

	ctx->use_psk_key_schedule = server_selected_psk;

	return 0;
}

/*
 * Parse EncryptedExtensions message (client side)
 *
 * EncryptedExtensions format:
 * - extensions length: 2 bytes
 * - extensions: variable
 *
 * For QUIC, the transport parameters extension is critical.
 */
ZTESTABLE_STATIC int parse_encrypted_extensions(struct quic_tls_context *ctx,
						const uint8_t *msg, size_t msg_len)
{
	size_t pos = 0;
	size_t extensions_len;
	size_t extensions_end;
	bool saw_early_data = false;
	bool saw_alpn = false;

	if (msg_len < 2) {
		NET_DBG("EncryptedExtensions too short");
		return -EINVAL;
	}

	/* Extensions length */
	extensions_len = (msg[pos] << 8) | msg[pos + 1];
	pos += 2;

	if (pos + extensions_len > msg_len) {
		return -EINVAL;
	}
	extensions_end = pos + extensions_len;

	/* Parse extensions */
	while (pos + 4 <= extensions_end) {
		uint16_t ext_type = (msg[pos] << 8) | msg[pos + 1];
		uint16_t ext_len = (msg[pos + 2] << 8) | msg[pos + 3];

		pos += 4;
		if (pos + ext_len > extensions_end) {
			return -EINVAL;
		}

		switch (ext_type) {
		case TLS_EXT_EARLY_DATA:
			/* RFC 8446 ch. 4.2: an early_data reply the client did
			 * not ask for ends the handshake with
			 * unsupported_extension.
			 */
			if (!quic_0rtt_enabled() || !ctx->early_data_offered) {
				return -EPROTONOSUPPORT;
			}

			if (ext_len != 0U) {
				return -EINVAL;
			}

			saw_early_data = true;
			break;

		case TLS_EXT_QUIC_TRANSPORT_PARAMS:
			if (ext_len <= sizeof(ctx->peer_tp)) {
				NET_DBG("Got server transport params, len: %u", ext_len);
				memcpy(ctx->peer_tp, &msg[pos], ext_len);
				ctx->peer_tp_len = ext_len;
			}
			break;

		case TLS_EXT_ALPN: {
			size_t list_len;
			uint8_t proto_len;

			/* RFC 8446 ch. 4.2: one extension block holds at most
			 * one extension of each type.
			 */
			if (saw_alpn) {
				NET_DBG("Second ALPN extension from the server");
				return -EINVAL;
			}

			/* RFC 8446 ch. 4.2: a reply to an extension the client
			 * did not send ends the handshake with
			 * unsupported_extension.
			 */
			if (ctx->options.alpn_list[0] == NULL) {
				NET_DBG("ALPN chosen by the server but none offered");
				return -EPROTONOSUPPORT;
			}

			/* RFC 7301 ch. 3.1: the server names exactly one
			 * protocol, so the list holds one non-empty name.
			 */
			if (ext_len < 3U) {
				return -EINVAL;
			}

			list_len = (msg[pos] << 8) | msg[pos + 1];
			proto_len = msg[pos + 2];

			if (proto_len == 0U || list_len != ext_len - 2U ||
			    list_len != 1U + proto_len) {
				return -EINVAL;
			}

			ctx->negotiated_alpn = NULL;
			check_alpn_list(ctx, msg, pos + 3U, proto_len);
			if (ctx->negotiated_alpn == NULL) {
				NET_DBG("Server chose ALPN %.*s that was not offered",
					proto_len, &msg[pos + 3U]);
				return -ENOPROTOOPT;
			}

			saw_alpn = true;
			break;
		}

		default:
			/* Ignore unknown extensions */
			break;
		}

		pos += ext_len;
	}

	/* RFC 9001 ch. 8.1: a client that offered protocols closes the
	 * connection with no_application_protocol when none was chosen.
	 */
	if (ctx->options.alpn_list[0] != NULL && !saw_alpn) {
		NET_DBG("Server chose no ALPN protocol");
		return -ENOPROTOOPT;
	}

	ctx->early_data_accepted = quic_0rtt_enabled() &&
		ctx->early_data_offered && saw_early_data;
	ctx->early_data_rejected = ctx->early_data_offered && !saw_early_data;

	return 0;
}

/*
 * Handle ServerHello message on client side
 */
static int handle_server_hello(struct quic_tls_context *ctx,
			       const uint8_t *msg, size_t msg_len,
			       const uint8_t *full_msg, size_t full_msg_len)
{
	uint16_t old_cipher_suite = ctx->ks.cipher_suite;
	psa_algorithm_t old_hash_alg = ctx->ks.hash_alg;
	bool old_use_psk = ctx->use_psk_key_schedule;
	size_t saved_transcript_len;
	int ret;

	/* Save transcript length before ServerHello, this is the ClientHello */
	saved_transcript_len = ctx->transcript_len;

	/* Parse ServerHello to extract server's key share and cipher suite */
	ret = parse_server_hello(ctx, msg, msg_len);
	if (ret != 0) {
		return ret;
	}

	/* Check if server selected a cipher suite with different hash algorithm.
	 * If so, we need to reinitialize the key schedule with the new hash
	 * algorithm and re-hash the ClientHello from the transcript buffer.
	 */
	if (ctx->ks.cipher_suite != old_cipher_suite ||
	    ctx->use_psk_key_schedule != old_use_psk) {
		psa_algorithm_t new_hash_alg;

		/* Determine new hash algorithm */
		switch (ctx->ks.cipher_suite) {
		case TLS_AES_256_GCM_SHA384:
			new_hash_alg = PSA_ALG_SHA_384;
			break;
		case TLS_AES_128_GCM_SHA256:
		case TLS_CHACHA20_POLY1305_SHA256:
		default:
			new_hash_alg = PSA_ALG_SHA_256;
			break;
		}

		if (new_hash_alg != old_hash_alg ||
		    ctx->use_psk_key_schedule != old_use_psk) {
			psa_status_t status;

			NET_DBG("Cipher suite changed from 0x%04x to 0x%04x, "
				"reinitializing key schedule",
				old_cipher_suite, ctx->ks.cipher_suite);

			/* Abort the old transcript hash */
			psa_hash_abort(&ctx->ks.transcript_hash);

			/* Reinitialize key schedule with new cipher suite */
			ret = key_schedule_init(ctx);
			if (ret != 0) {
				NET_DBG("Failed to reinit key schedule: %d", ret);
				return ret;
			}

			/* Re-hash the ClientHello from transcript buffer */
			status = psa_hash_update(&ctx->ks.transcript_hash,
						 ctx->transcript_buffer,
						 saved_transcript_len);
			if (status != PSA_SUCCESS) {
				NET_DBG("Failed to re-hash ClientHello (%d)", status);
				return -EIO;
			}
		}
	}

	/* Update transcript with ServerHello */
	ret = transcript_update(ctx, full_msg, full_msg_len);
	if (ret != 0) {
		return ret;
	}

	/* Compute shared secret using server's public key */
	ret = compute_shared_secret(ctx);
	if (ret != 0) {
		return ret;
	}

	/* Derive handshake secrets */
	ret = derive_handshake_secrets(ctx);
	if (ret != 0) {
		return ret;
	}

	NET_DBG("[%p] Client processed ServerHello, handshake keys derived", ctx->ep);

	ctx->state = QUIC_TLS_STATE_WAIT_ENCRYPTED_EXTENSIONS;

	return 0;
}

/*
 * Process ClientHello and generate server response
 */
static int handle_client_hello(struct quic_tls_context *ctx,
			       const uint8_t *msg, size_t msg_len,
			       const uint8_t *full_msg, size_t full_msg_len)
{
	uint8_t *wrapped = tls_tx_buf;
	size_t wrapped_size = sizeof(tls_tx_buf);
	uint8_t *server_hello = wrapped + TLS_HANDSHAKE_HEADER_LEN;
	size_t server_hello_size = wrapped_size - TLS_HANDSHAKE_HEADER_LEN;
	size_t sh_len, wrapped_len;
	int ret;

	ret = parse_client_hello(ctx, msg, msg_len, full_msg, full_msg_len);
	if (ret != 0) {
		/* In QUIC, TLS alerts are sent via CONNECTION_CLOSE frames
		 * with error code 0x100 + TLS_alert_code (RFC 9001 Section 4.8)
		 */
		if (ctx->ep != NULL) {
			if (ret == -ENOPROTOOPT) {
				/* ALPN mismatch, TLS alert 120 (no_application_protocol) */
				quic_endpoint_send_connection_close(ctx->ep,
					QUIC_ERROR_CRYPTO_BASE + TLS_ALERT_NO_APPLICATION_PROTOCOL,
					"No matching ALPN protocol");
			} else {
				/* Generic handshake failure, TLS alert 40 */
				quic_endpoint_send_connection_close(ctx->ep,
					QUIC_ERROR_CRYPTO_BASE + TLS_ALERT_HANDSHAKE_FAILURE,
					"TLS handshake failure");
			}
		}
		return ret;
	}

	/* Build default transport parameters if not already set */
	if (ctx->local_tp_len == 0) {
		ret = build_default_transport_params(ctx);
		if (ret != 0) {
			NET_DBG("Failed to build transport parameters: %d", ret);
			return ret;
		}
	}

	/* Initialize key schedule with selected cipher */
	ret = key_schedule_init(ctx);
	if (ret != 0) {
		return ret;
	}

	/* Generate our ECDH key pair */
	ret = generate_ecdh_keypair(ctx);
	if (ret != 0) {
		return ret;
	}

	/* Compute shared secret */
	ret = compute_shared_secret(ctx);
	if (ret != 0) {
		return ret;
	}

	/* Update transcript with ClientHello (full message with header) */
	ret = transcript_update(ctx, full_msg, full_msg_len);
	if (ret != 0) {
		return ret;
	}

	ret = tls_emit_client_early_traffic_secret(ctx);
	if (ret != 0) {
		return ret;
	}

	/* Build ServerHello */
	ret = build_server_hello(ctx, server_hello, server_hello_size, &sh_len);
	if (ret != 0) {
		return ret;
	}

	ret = wrap_handshake_message(TLS_HS_SERVER_HELLO,
				     server_hello, sh_len,
				     wrapped, wrapped_size,
				     &wrapped_len);
	if (ret != 0) {
		return ret;
	}

	/* Update transcript with ServerHello */
	ret = transcript_update(ctx, wrapped, wrapped_len);
	if (ret != 0) {
		return ret;
	}

	/* Derive handshake secrets */
	ret = derive_handshake_secrets(ctx);
	if (ret != 0) {
		return ret;
	}

	/* Send ServerHello via callback (Initial level) */
	if (ctx->send_cb != NULL) {
		ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_INITIAL,
				   wrapped, wrapped_len);
		if (ret != 0) {
			NET_DBG("Failed to send ServerHello:  %d", ret);
			return ret;
		}
	}

	/*
	 * Now send the rest at HANDSHAKE level.
	 * The handshake secrets were just installed by derive_handshake_secrets().
	 */
	ret = send_server_handshake_flight(ctx);
	if (ret != 0) {
		NET_DBG("Failed to send server handshake flight: %d", ret);
		return ret;
	}

	ctx->state = server_requests_client_cert(ctx) ? QUIC_TLS_STATE_WAIT_CERT :
							 QUIC_TLS_STATE_WAIT_FINISHED;

	return 0;
}

/*
 * Parse Certificate message from peer
 */
ZTESTABLE_STATIC int parse_certificate(struct quic_tls_context *ctx,
				       const uint8_t *data, size_t len)
{
	size_t pos = 0;
	uint8_t context_len;
	uint32_t cert_list_len;
	int cert_count = 0;
	size_t cert_list_end;
	int verify_level = quic_tls_effective_verify_level(ctx);

	if (len < 4) {
		return -EINVAL;
	}

	/* Certificate request context */
	context_len = data[pos++];
	if (pos + context_len > len) {
		return -EINVAL;
	}

	/* If we sent a CertificateRequest, verify the context matches */
	if (ctx->expecting_client_cert && ctx->cert_request_context_len > 0) {
		if (context_len != ctx->cert_request_context_len ||
		    memcmp(&data[pos], ctx->cert_request_context, context_len) != 0) {
			NET_DBG("Certificate context mismatch");
			return -EINVAL;
		}
	}

	pos += context_len;

	/* Certificate list length (3 bytes) */
	if (pos + 3 > len) {
		return -EINVAL;
	}

	cert_list_len = ((uint32_t)data[pos] << 16) |
			((uint32_t)data[pos + 1] << 8) |
			 (uint32_t)data[pos + 2];
	pos += 3;

	if (pos + cert_list_len > len) {
		NET_DBG("Certificate list truncated");
		return -EINVAL;
	}

	ctx->peer_cert_len = 0;
	ctx->peer_cert_verified = false;

	/* Empty certificate list is only valid when peer auth is optional. */
	if (cert_list_len == 0) {
		if (verify_level == MBEDTLS_SSL_VERIFY_REQUIRED) {
			NET_DBG("Peer certificate required but not provided");
			return -EACCES;
		}

		if (ctx->expecting_client_cert) {
			NET_DBG("Client did not provide certificate (client auth optional)");
		} else {
			NET_DBG("Peer sent empty certificate");
		}

		return 0;
	}

	/* Parse certificate entries */
	cert_list_end = pos + cert_list_len;

	while (pos < cert_list_end) {
		uint32_t cert_data_len;
		uint16_t extensions_len;

		/* cert_data length */
		if (pos + 3 > cert_list_end) {
			return -EINVAL;
		}

		cert_data_len = ((uint32_t)data[pos] << 16) |
			((uint32_t)data[pos + 1] << 8) |
			(uint32_t)data[pos + 2];
		pos += 3;

		if (pos + cert_data_len > cert_list_end) {
			return -EINVAL;
		}

		/* Store first certificate (end-entity cert) for verification */
		if (cert_count == 0) {
			if (cert_data_len > sizeof(ctx->peer_cert)) {
				NET_DBG("Peer certificate too large:  %u > %zu",
					cert_data_len, sizeof(ctx->peer_cert));
				return -ENOBUFS;
			}

			memcpy(ctx->peer_cert, &data[pos], cert_data_len);
			ctx->peer_cert_len = cert_data_len;

			NET_DBG("Stored peer certificate, %u bytes", cert_data_len);
		}

		pos += cert_data_len;
		cert_count++;

		/* Extensions */
		if (pos + 2 > cert_list_end) {
			return -EINVAL;
		}

		extensions_len = ((uint16_t)data[pos] << 8) | data[pos + 1];
		pos += 2;

		/* Skip extensions for now */
		if (pos + extensions_len > cert_list_end) {
			return -EINVAL;
		}

		pos += extensions_len;
	}

	NET_DBG("Parsed %d certificates from peer", cert_count);

	return 0;
}

/*
 * Parse CertificateRequest message (client-side)
 */
static int parse_certificate_request(struct quic_tls_context *ctx,
						    const uint8_t *data, size_t len)
{
	size_t pos = 0;
	uint8_t context_len;
	uint16_t extensions_len;
	size_t ext_end;

	if (len < 3) {
		return -EINVAL;
	}

	/* Certificate request context, save for response */
	context_len = data[pos++];
	if (pos + context_len > len) {
		return -EINVAL;
	}

	if (context_len > sizeof(ctx->cert_request_context)) {
		return -ENOBUFS;
	}

	memcpy(ctx->cert_request_context, &data[pos], context_len);
	ctx->cert_request_context_len = context_len;
	pos += context_len;

	/* Extensions */
	if (pos + 2 > len) {
		return -EINVAL;
	}

	extensions_len = ((uint16_t)data[pos] << 8) | data[pos + 1];
	pos += 2;

	if (pos + extensions_len > len) {
		return -EINVAL;
	}

	/* Parse extensions to find signature_algorithms */
	ext_end = pos + extensions_len;

	while (pos + 4 <= ext_end) {
		uint16_t ext_type = ((uint16_t)data[pos] << 8) | data[pos + 1];
		uint16_t ext_len = ((uint16_t)data[pos + 2] << 8) | data[pos + 3];

		pos += 4;

		if (pos + ext_len > ext_end) {
			break;
		}

		if (ext_type == 0x000D) {  /* signature_algorithms */
			NET_DBG("Server requested client certificate with signature_algorithms");
			/* TODO: Store acceptable algorithms */
		}

		pos += ext_len;
	}

	ctx->server_requested_cert = true;

	NET_DBG("Received CertificateRequest, context_len=%u", context_len);

	return 0;
}

/*
 * Extract public key from DER-encoded X. 509 certificate using mbedtls
 */
static int extract_pubkey_from_cert(const uint8_t *cert, size_t cert_len,
				    uint8_t *pubkey, size_t pubkey_size,
				    size_t *pubkey_len)
{
#if defined(MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_x509_crt crt;
	psa_key_attributes_t pk_attr = PSA_KEY_ATTRIBUTES_INIT;
	mbedtls_svc_key_id_t pub_key_id = MBEDTLS_SVC_KEY_ID_INIT;
	psa_status_t status;
	int ret = 0;

	mbedtls_x509_crt_init(&crt);

	ret = mbedtls_x509_crt_parse_der(&crt, cert, cert_len);
	if (ret != 0) {
		NET_DBG("Failed to parse certificate for pubkey extraction: -0x%04x", -ret);
		mbedtls_x509_crt_free(&crt);
		return -EINVAL;
	}

	status = mbedtls_pk_get_psa_attributes(&crt.pk, PSA_KEY_USAGE_VERIFY_HASH, &pk_attr);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to get PSA attributes from cert pk: %d", status);
		ret = -EINVAL;
		goto out;
	}

	if (!PSA_KEY_TYPE_IS_ECC(psa_get_key_type(&pk_attr))) {
		NET_DBG("Certificate does not contain an EC key");
		psa_reset_key_attributes(&pk_attr);
		ret = -EINVAL;
		goto out;
	}

	status = mbedtls_pk_import_into_psa(&crt.pk, &pk_attr, &pub_key_id);
	psa_reset_key_attributes(&pk_attr);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to import cert public key into PSA: %d", status);
		ret = -EINVAL;
		goto out;
	}

	/* psa_export_public_key gives uncompressed point: 04 || X || Y */
	status = psa_export_public_key(pub_key_id, pubkey, pubkey_size, pubkey_len);
	psa_destroy_key(pub_key_id);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to export public key: %d", status);
		ret = -EINVAL;
		goto out;
	}

out:
	mbedtls_x509_crt_free(&crt);
	return ret;
#else
	return -ENOTSUP;
#endif
}

/* Convert DER-encoded ECDSA signature to raw concatenated r||s format for PSA */
static int ecdsa_der_to_raw(const uint8_t *der, size_t der_len,
			    uint8_t *raw, size_t raw_size, size_t *raw_len,
			    /* scalar_len = 32 for P-256, 48 for P-384 */
			    size_t scalar_len)
{
	size_t pos = 0;

	/* SEQUENCE */
	if (pos >= der_len) {
		return -EINVAL;
	}

	if (der[pos++] != 0x30) {
		return -EINVAL;
	}

	/* Skip length (could be 1 or 2 bytes) */
	if (pos >= der_len) {
		return -EINVAL;
	}

	if (der[pos] & 0x80) {
		pos += (der[pos] & 0x7f) + 1;
	} else {
		pos++;
	}

	if (raw_size < 2 * scalar_len) {
		return -ENOMEM;
	}

	memset(raw, 0, 2 * scalar_len);

	for (int i = 0; i < 2; i++) {
		size_t out_off = i * scalar_len;
		size_t int_len;

		/* INTEGER tag */
		if (pos >= der_len) {
			return -EINVAL;
		}

		if (der[pos++] != 0x02) {
			return -EINVAL;
		}

		if (pos >= der_len) {
			return -EINVAL;
		}

		int_len = der[pos++];

		if (pos + int_len > der_len) {
			return -EINVAL;
		}

		/* Strip leading zero padding (DER uses it to signal positive) */
		while (int_len > scalar_len && der[pos] == 0x00) {
			pos++;
			int_len--;
		}

		if (int_len > scalar_len) {
			return -EINVAL;
		}

		/* Right-align into the output slot */
		memcpy(&raw[out_off + scalar_len - int_len], &der[pos], int_len);
		pos += int_len;
	}

	*raw_len = 2 * scalar_len;

	return 0;
}

/*
 * Verify signature using public key from X.509 certificate
 */
static int verify_signature_with_cert(const uint8_t *cert, size_t cert_len,
				      uint16_t sig_alg,
				      const uint8_t *data, size_t data_len,
				      const uint8_t *sig, size_t sig_len)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t key_id = 0;
	psa_status_t status;
	psa_algorithm_t alg;
	int ret = 0;
	uint8_t pubkey[65];  /* Max size for uncompressed P-256 point */
	size_t pubkey_len;
	uint8_t raw_sig[96]; /* 2 * 48 for P-384 max */
	size_t raw_sig_len;
	size_t scalar_len = (sig_alg == MBEDTLS_TLS1_3_SIG_ECDSA_SECP384R1_SHA384) ? 48 : 32;

	/* Determine PSA algorithm from TLS signature algorithm */
	switch (sig_alg) {
	case MBEDTLS_TLS1_3_SIG_ECDSA_SECP256R1_SHA256: /* 0x0403 */
		alg = PSA_ALG_ECDSA(PSA_ALG_SHA_256);
		break;
	case MBEDTLS_TLS1_3_SIG_ECDSA_SECP384R1_SHA384: /* 0x0503 */
		alg = PSA_ALG_ECDSA(PSA_ALG_SHA_384);
		break;
	case MBEDTLS_TLS1_3_SIG_RSA_PSS_RSAE_SHA256:    /* 0x0804 */
		alg = PSA_ALG_RSA_PSS(PSA_ALG_SHA_256);
		break;
	default:
		NET_DBG("Unsupported signature algorithm:  0x%04x", sig_alg);
		return -ENOTSUP;
	}

	/* Extract public key from DER-encoded X.509 certificate */
	/* TODO/FIXME: This is a simplified extraction, we need
	 * proper ASN.1 parsing or use mbedtls_x509_crt_parse
	 */
	ret = extract_pubkey_from_cert(cert, cert_len, pubkey, sizeof(pubkey), &pubkey_len);
	if (ret != 0) {
		NET_DBG("Failed to extract public key from certificate");
		return ret;
	}

	/* Import public key */
	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_MESSAGE);
	psa_set_key_algorithm(&attr, alg);
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_PUBLIC_KEY(PSA_ECC_FAMILY_SECP_R1));

	status = psa_import_key(&attr, pubkey, pubkey_len, &key_id);
	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to import public key:  %d", status);
		return -EIO;
	}

	ret = ecdsa_der_to_raw(sig, sig_len, raw_sig, sizeof(raw_sig),
			       &raw_sig_len, scalar_len);
	if (ret != 0) {
		NET_DBG("Failed to convert DER signature to raw: %d", ret);
		psa_destroy_key(key_id);
		return ret;
	}

	/* Verify signature */
	status = psa_verify_message(key_id, alg, data, data_len, raw_sig, raw_sig_len);

	psa_destroy_key(key_id);

	if (status != PSA_SUCCESS) {
		NET_DBG("Signature verification failed: %d", status);
		return -EBADMSG;
	}

	return 0;
}

/*
 * Verify CertificateVerify message
 */
static int verify_certificate_verify(struct quic_tls_context *ctx,
				     const uint8_t *data, size_t len)
{
	static const char server_context[] = "TLS 1.3, server CertificateVerify";
	static const char client_context[] = "TLS 1.3, client CertificateVerify";
	const char *context_string;
	size_t context_len;
	uint16_t sig_alg;
	uint16_t sig_len;
	size_t pos = 0;
	uint8_t transcript[QUIC_HASH_MAX_LEN];
	size_t transcript_len;
	uint8_t to_verify[64 + 34 + QUIC_HASH_MAX_LEN];  /* 64 spaces + context + hash */
	size_t to_verify_len;
	int ret;

	if (len < 4) {
		return -EINVAL;
	}

	/* Signature algorithm */
	sig_alg = ((uint16_t)data[pos] << 8) | data[pos + 1];
	pos += 2;

	/* Signature length */
	sig_len = ((uint16_t)data[pos] << 8) | data[pos + 1];
	pos += 2;

	if (pos + sig_len > len) {
		return -EINVAL;
	}

	NET_DBG("CertificateVerify: sig_alg=0x%04x, sig_len=%u", sig_alg, sig_len);

	/* Determine context string based on who sent this */
	if (ctx->ep->is_server) {
		/* We're server, so this is from client */
		context_string = client_context;
	} else {
		/* We're client, so this is from server */
		context_string = server_context;
	}

	context_len = strlen(context_string) + 1;  /* Include null terminator */

	/* Get transcript hash at this point (before CertificateVerify message).
	 * This is called BEFORE transcript_update, so we get the correct hash.
	 */
	ret = transcript_hash_get(ctx, transcript, &transcript_len);
	if (ret != 0) {
		return ret;
	}

	/* Build content that was signed:
	 * - 64 bytes of 0x20 (space)
	 * - context string with null terminator
	 * - transcript hash
	 */
	memset(to_verify, 0x20, 64);
	to_verify_len = 64;

	memcpy(&to_verify[to_verify_len], context_string, context_len);
	to_verify_len += context_len;

	memcpy(&to_verify[to_verify_len], transcript, transcript_len);
	to_verify_len += transcript_len;

	/* Verify signature using peer's public key from certificate */
	if (ctx->peer_cert_len == 0) {
		NET_DBG("No peer certificate to verify signature");
		return -EINVAL;
	}

	/* Extract public key from peer certificate and verify */
	/* This requires parsing the X.509 certificate */
	ret = verify_signature_with_cert(ctx->peer_cert, ctx->peer_cert_len,
					 sig_alg,
					 to_verify, to_verify_len,
					 &data[pos], sig_len);
	if (ret != 0) {
		return ret;
	}

	NET_DBG("CertificateVerify signature verified successfully");

	return 0;
}

/*
 * RFC 8446 ch. 4: "A peer which receives a handshake message in an
 * unexpected order MUST abort the handshake with an "unexpected_message"
 * alert." The state tells which message may come next, and the message
 * must be carried at the encryption level that belongs to it.
 */
ZTESTABLE_STATIC int tls_check_message_order(const struct quic_tls_context *ctx,
					     enum quic_secret_level level,
					     uint8_t msg_type)
{
	enum quic_secret_level expected_level = QUIC_SECRET_LEVEL_HANDSHAKE;
	bool is_server = ctx->ep->is_server;
	bool allowed = false;

	switch (ctx->state) {
	case QUIC_TLS_STATE_WAIT_CLIENT_HELLO:
		expected_level = QUIC_SECRET_LEVEL_INITIAL;
		allowed = is_server && msg_type == TLS_HS_CLIENT_HELLO;
		break;

	case QUIC_TLS_STATE_WAIT_SERVER_HELLO:
		expected_level = QUIC_SECRET_LEVEL_INITIAL;
		allowed = !is_server && msg_type == TLS_HS_SERVER_HELLO;
		break;

	case QUIC_TLS_STATE_WAIT_ENCRYPTED_EXTENSIONS:
		allowed = !is_server && msg_type == TLS_HS_ENCRYPTED_EXTENSIONS;
		break;

	case QUIC_TLS_STATE_WAIT_CERT:
		/* A client takes one CertificateRequest before the Certificate */
		allowed = msg_type == TLS_HS_CERTIFICATE ||
			  (!is_server && !ctx->server_requested_cert &&
			   msg_type == TLS_HS_CERTIFICATE_REQUEST);
		break;

	case QUIC_TLS_STATE_WAIT_CERT_VERIFY:
		allowed = msg_type == TLS_HS_CERTIFICATE_VERIFY;
		break;

	case QUIC_TLS_STATE_WAIT_FINISHED:
		allowed = msg_type == TLS_HS_FINISHED;
		break;

	case QUIC_TLS_STATE_CONNECTED:
		/* RFC 9001 ch. 4.4: "clients MUST treat receipt of such
		 * messages as a connection error of type PROTOCOL_VIOLATION".
		 */
		if (!is_server && msg_type == TLS_HS_CERTIFICATE_REQUEST) {
			return -EPROTO;
		}

		expected_level = QUIC_SECRET_LEVEL_APPLICATION;
		allowed = !is_server && msg_type == TLS_HS_NEW_SESSION_TICKET;
		break;

	default:
		break;
	}

	if (!allowed || level != expected_level) {
		NET_DBG("[%p] Unexpected handshake message %u at level %d in state %d",
			ctx, msg_type, level, ctx->state);
		return -ENOMSG;
	}

	return 0;
}

/*
 * Process a single handshake message
 */
ZTESTABLE_STATIC int process_handshake_message(struct quic_tls_context *ctx,
					       uint8_t msg_type,
					       const uint8_t *msg, size_t msg_len,
					       const uint8_t *full_msg, size_t full_msg_len)
{
	int ret;

	NET_DBG("Processing handshake message type %d, len %zu", msg_type, msg_len);

	switch (msg_type) {
	case TLS_HS_CLIENT_HELLO:
		if (!ctx->ep->is_server) {
			return -EINVAL;
		}
		return handle_client_hello(ctx, msg, msg_len, full_msg, full_msg_len);

	case TLS_HS_SERVER_HELLO:
		if (ctx->ep->is_server) {
			return -EINVAL;
		}
		return handle_server_hello(ctx, msg, msg_len, full_msg, full_msg_len);

	case TLS_HS_ENCRYPTED_EXTENSIONS:
		/* Parse transport parameters and other extensions */
		if (!ctx->ep->is_server) {
			ret = parse_encrypted_extensions(ctx, msg, msg_len);
			if (ret != 0) {
				NET_DBG("Failed to parse EncryptedExtensions: %d", ret);
				return ret;
			}
		}
		/* Update transcript */
		ret = transcript_update(ctx, full_msg, full_msg_len);
		if (ret != 0) {
			return ret;
		}

		/* RFC 8446 ch. 4.4.2: no Certificate in a PSK handshake */
		ctx->state = ctx->use_psk_key_schedule ? QUIC_TLS_STATE_WAIT_FINISHED :
							 QUIC_TLS_STATE_WAIT_CERT;
		break;

	case TLS_HS_CERTIFICATE:
		ret = transcript_update(ctx, full_msg, full_msg_len);
		if (ret != 0) {
			return ret;
		}

		/* Parse the Certificate message to extract peer's certificate */
		ret = parse_certificate(ctx, msg, msg_len);
		if (ret != 0) {
			NET_DBG("Failed to parse Certificate message: %d", ret);
			return ret;
		}

		/* Verify the peer certificate against CA chain if configured */
		if (ctx->peer_cert_len > 0) {
			ret = verify_peer_certificate(ctx, ctx->peer_cert, ctx->peer_cert_len,
						      msg, msg_len);
			if (ret != 0) {
				NET_DBG("Peer certificate verification failed: %d", ret);
				return ret;
			}
		}

		/* An empty Certificate is followed by no CertificateVerify */
		ctx->state = ctx->peer_cert_len > 0 ? QUIC_TLS_STATE_WAIT_CERT_VERIFY :
						      QUIC_TLS_STATE_WAIT_FINISHED;
		break;

	case TLS_HS_CERTIFICATE_VERIFY:
		/* Verify signature BEFORE updating transcript, since
		 * the signature is over the transcript up to this point
		 */
		ret = verify_certificate_verify(ctx, msg, msg_len);
		if (ret != 0) {
			NET_DBG("CertificateVerify verification failed: %d", ret);
			return ret;
		}

		ctx->peer_cert_verified = true;

		ret = transcript_update(ctx, full_msg, full_msg_len);
		if (ret != 0) {
			return ret;
		}

		ctx->state = QUIC_TLS_STATE_WAIT_FINISHED;
		break;

	case TLS_HS_CERTIFICATE_REQUEST:
		/* Server is requesting client certificate (client-side only) */
		if (ctx->ep->is_server) {
			NET_DBG("Server received CertificateRequest, invalid in server context");
			return -EINVAL;
		}

		ret = parse_certificate_request(ctx, msg, msg_len);
		if (ret != 0) {
			NET_DBG("Failed to parse CertificateRequest: %d", ret);
			return ret;
		}

		ret = transcript_update(ctx, full_msg, full_msg_len);
		if (ret != 0) {
			return ret;
		}
		break;

	case TLS_HS_FINISHED:
		NET_DBG("[%p] HS finished", ctx);
		if (!ctx->use_psk_key_schedule &&
		    quic_tls_effective_verify_level(ctx) == MBEDTLS_SSL_VERIFY_REQUIRED &&
		    ctx->peer_cert_len == 0) {
			NET_DBG("Peer certificate required but not provided");
			return -EACCES;
		}

		/* A certificate on its own proves nothing: it is public, so
		 * anyone can replay it. Only CertificateVerify shows the peer
		 * holds the matching private key, and nothing else in this
		 * switch enforces that it arrived.
		 */
		if (ctx->peer_cert_len > 0 && !ctx->peer_cert_verified) {
			NET_DBG("Peer sent a certificate but no CertificateVerify");
			return -EACCES;
		}

		/* Verify before the transcript is extended, since verify_data
		 * covers everything up to but not including this message.
		 */
		ret = verify_peer_finished(ctx, msg, msg_len);
		if (ret != 0) {
			NET_DBG("Finished verification failed: %d", ret);
			return ret;
		}

		/* Update transcript with Finished message */
		ret = transcript_update(ctx, full_msg, full_msg_len);
		if (ret != 0) {
			return ret;
		}

		/* For client receiving server's Finished, save the transcript hash
		 * for application secret derivation (RFC 8446 Section 7.1),
		 * then send client's Finished to complete the handshake.
		 */
		if (!ctx->ep->is_server) {
			ret = transcript_hash_get(ctx, ctx->ks.server_finished_transcript,
						  &ctx->ks.server_finished_transcript_len);
			if (ret != 0) {
				NET_DBG("Failed to save server finished transcript");
				return ret;
			}

			/* If server requested client certificate, send it before Finished */
			if (ctx->server_requested_cert) {
				ret = send_client_certificate(ctx);
				if (ret != 0) {
					NET_DBG("Failed to send client certificate: %d", ret);
					return ret;
				}
			}

			/* Send client's Finished message to server */
			ret = send_client_finished(ctx);
			if (ret != 0) {
				NET_DBG("Failed to send client Finished: %d", ret);
				return ret;
			}
		}

		ctx->state = QUIC_TLS_STATE_CONNECTED;
		return 1;  /* Handshake complete */

	case TLS_HS_NEW_SESSION_TICKET:
		ret = parse_new_session_ticket(ctx, msg, msg_len);
		if (ret != 0) {
			NET_DBG("Failed to parse NewSessionTicket: %d", ret);
			return ret;
		}
		break;

	case TLS_HS_KEY_UPDATE:
		/* RFC 9001 Section 6: the TLS KeyUpdate message MUST NOT be used
		 * in QUIC, and its receipt is a connection error of type 0x010a,
		 * the unexpected_message alert (QUIC does its own key update via
		 * the key phase bit).
		 */
		NET_DBG("[%p] Rejecting TLS KeyUpdate (prohibited in QUIC)", ctx);
		return -ENOMSG;

	default:
		NET_DBG("Unknown handshake message type (%d)", msg_type);
		break;
	}

	return 0;
}

ZTESTABLE_STATIC void quic_tls_free(struct quic_tls_context *ctx)
{
	if (ctx->ecdh_key_id != 0) {
		psa_destroy_key(ctx->ecdh_key_id);
		ctx->ecdh_key_id = 0;
	}

	if (ctx->ecdh_key_id2 != 0) {
		/* Unselected client key_share offer (handshake aborted before
		 * ServerHello selected a group).
		 */
		psa_destroy_key(ctx->ecdh_key_id2);
		ctx->ecdh_key_id2 = 0;
	}

	if (ctx->signing_key_id != 0) {
		psa_destroy_key(ctx->signing_key_id);
	}

	if (ctx->ks.initialized) {
		psa_hash_abort(&ctx->ks.transcript_hash);
	}

	/* Clear sensitive data */
	/* These are the last writes to this memory before the endpoint slot is
	 * released, so a plain memset() is a dead store the compiler may drop.
	 */
	crypto_zero(ctx->shared_secret, sizeof(ctx->shared_secret));
	crypto_zero(ctx->resumption_master_secret, sizeof(ctx->resumption_master_secret));
	crypto_zero(&ctx->session_state, sizeof(ctx->session_state));
	crypto_zero(&ctx->ks, sizeof(ctx->ks));
	ctx->client_hello_prepared = false;
	ctx->session_state_valid = false;
	ctx->resumption_master_secret_len = 0U;
}

/*
 * Get next packet number for the given encryption level
 * and increment the counter.
 */
static uint64_t get_next_packet_number(struct quic_endpoint *ep,
				       enum quic_secret_level level)
{
	uint64_t pn;

	switch (level) {
	case QUIC_SECRET_LEVEL_INITIAL:
		pn = ep->tx_pn.initial++;
		break;
	case QUIC_SECRET_LEVEL_HANDSHAKE:
		pn = ep->tx_pn.handshake++;
		break;
	case QUIC_SECRET_LEVEL_EARLY:
	case QUIC_SECRET_LEVEL_APPLICATION:
	default:
		pn = ep->tx_pn.application++;
		break;
	}

	return pn;
}

/*
 * Determine packet number encoding length based on value.
 * RFC 9000 Section 17.1 recommends encoding at least one more
 * byte than needed for the actual value.
 */
static size_t get_pn_length(uint64_t pn)
{
	if (pn < 0x80) {
		return 1;
	} else if (pn < 0x4000) {
		return 2;
	} else if (pn < 0x200000) {
		return 3;
	}

	return 4;
}

/*
 * Calculate padding needed to meet minimum packet size requirements.
 *
 * RFC 9000 Section 14.1:  A client MUST expand the payload of all UDP
 * datagrams carrying Initial packets to at least the smallest allowed
 * maximum datagram size of 1200 bytes.
 */
static size_t calculate_padding_for_level(struct quic_endpoint *ep,
					  enum quic_secret_level level,
					  size_t current_payload_len,
					  size_t pn_len)
{
	size_t min_packet_size;
	size_t header_estimate;
	size_t current_total;
	size_t min_plaintext_for_hp;
	size_t token_len = 0;
	size_t padding = 0;

	/*
	 * Header protection sample is 16 bytes starting at (4 - pn_len) bytes
	 * into the ciphertext. With typical pn_len=1, sample starts at byte 3.
	 * Ciphertext = plaintext + 16 (AEAD tag).
	 * We need: sample_offset + 16 <= ciphertext_len
	 *          (4 - pn_len) + 16 <= plaintext_len + 16
	 *          4 - pn_len <= plaintext_len
	 * With pn_len=1: plaintext >= 3 bytes
	 * To be safe (pn_len can be 1-4), require at least 4 bytes of plaintext.
	 */
	min_plaintext_for_hp = QUIC_HP_MAX_PN_LEN; /* 4 bytes */
	if (current_payload_len < min_plaintext_for_hp) {
		padding = min_plaintext_for_hp - current_payload_len;
	}

	/* Only client Initial packets require padding to 1200 bytes */
	if (level != QUIC_SECRET_LEVEL_INITIAL || ep->is_server) {
		return padding;
	}

	min_packet_size = 1200;

	if (ep->token.initial_type != QUIC_TOKEN_NONE) {
		token_len = ep->token.initial_len;
	}

	/* Estimate header size:
	 * 1 (first byte) + 4 (version) + 1 (DCID len) + DCID +
	 * 1 (SCID len) + SCID + varint(token len) + token +
	 * varint(length) + PN
	 */
	header_estimate = 1 + 4 + 1 + ep->peer_cid_len + 1 + ep->my_cid_len +
			  quic_get_varint_size(token_len) + token_len +
			  quic_get_varint_size(current_payload_len + padding + pn_len +
					       QUIC_AEAD_TAG_LEN) +
			  pn_len;

	current_total = header_estimate + current_payload_len + padding + QUIC_AEAD_TAG_LEN;

	if (current_total >= min_packet_size) {
		return padding;
	}

	return padding + (min_packet_size - current_total);
}

/*
 * Build Initial packet header (RFC 9000 Section 17.2.2)
 *
 * Initial Packet {
 *   Header Form (1) = 1,
 *   Fixed Bit (1) = 1,
 *   Long Packet Type (2) = 0,
 *   Reserved Bits (2),
 *   Packet Number Length (2),
 *   Version (32),
 *   Destination Connection ID Length (8),
 *   Destination Connection ID (0..160),
 *   Source Connection ID Length (8),
 *   Source Connection ID (0..160),
 *   Token Length (i),
 *   Token (...),
 *   Length (i),
 *   Packet Number (8..32),
 * }
 */
static int build_initial_header(struct quic_endpoint *ep,
				uint64_t packet_number,
				size_t pn_len,
				size_t payload_len,
				const uint8_t *token, size_t token_len,
				uint8_t *out, size_t out_size,
				size_t *out_len, size_t *pn_offset)
{
	size_t pos = 0;
	size_t length_val;
	int token_len_size;
	int ret;

	/* First byte: 1 1 00 RR PP
	 * Header Form = 1 (long)
	 * Fixed Bit = 1
	 * Long Packet Type = 0 (Initial)
	 * Reserved = 0 (will be protected)
	 * Packet Number Length = pn_len - 1
	 */
	if (pos >= out_size) {
		return -ENOBUFS;
	}

	out[pos++] = QUIC_LONG_HEADER_INITIAL | ((pn_len - 1) & 0x03);

	/* Version (4 bytes, big-endian) */
	if (pos + 4 > out_size) {
		return -ENOBUFS;
	}

	out[pos++] = (QUIC_VERSION_1 >> 24) & 0xFF;
	out[pos++] = (QUIC_VERSION_1 >> 16) & 0xFF;
	out[pos++] = (QUIC_VERSION_1 >> 8) & 0xFF;
	out[pos++] = QUIC_VERSION_1 & 0xFF;

	/* Destination Connection ID Length (1 byte) + DCID */
	if (pos + 1 + ep->peer_cid_len > out_size) {
		return -ENOBUFS;
	}

	out[pos++] = ep->peer_cid_len;
	if (ep->peer_cid_len > 0) {
		memcpy(&out[pos], ep->peer_cid, ep->peer_cid_len);
		pos += ep->peer_cid_len;
	}

	/* Source Connection ID Length (1 byte) + SCID */
	if (pos + 1 + ep->my_cid_len > out_size) {
		return -ENOBUFS;
	}

	out[pos++] = ep->my_cid_len;
	if (ep->my_cid_len > 0) {
		memcpy(&out[pos], ep->my_cid, ep->my_cid_len);
		pos += ep->my_cid_len;
	}

	/* Token Length (variable-length integer) + Token */
	if (token == NULL) {
		token_len = 0;
	}

	token_len_size = quic_get_varint_size(token_len);
	if (pos + token_len_size + token_len > out_size) {
		return -ENOBUFS;
	}

	ret = quic_put_len(&out[pos], out_size - pos, token_len);
	if (ret != 0) {
		return ret;
	}

	pos += token_len_size;

	if (token_len > 0) {
		memcpy(&out[pos], token, token_len);
		pos += token_len;
	}

	/*
	 * Length field (variable-length integer)
	 * Contains:  packet number length + encrypted payload length (with tag)
	 *
	 * Use 2-byte encoding (0x40 prefix) to ensure consistent sample offset
	 * for header protection. This works for lengths up to 16383.
	 */
	length_val = pn_len + payload_len;
	if (length_val > 0x3FFF) {
		/* Need 4-byte encoding for very large packets */
		if (pos + 4 > out_size) {
			return -ENOBUFS;
		}
		out[pos++] = 0x80 | ((length_val >> 24) & 0x3F);
		out[pos++] = (length_val >> 16) & 0xFF;
		out[pos++] = (length_val >> 8) & 0xFF;
		out[pos++] = length_val & 0xFF;
	} else {
		/* 2-byte encoding */
		if (pos + 2 > out_size) {
			return -ENOBUFS;
		}
		out[pos++] = 0x40 | ((length_val >> 8) & 0x3F);
		out[pos++] = length_val & 0xFF;
	}

	/* Record packet number offset (before writing PN) */
	*pn_offset = pos;

	/* Packet Number (1-4 bytes, big-endian) */
	if (pos + pn_len > out_size) {
		return -ENOBUFS;
	}

	for (size_t i = 0; i < pn_len; i++) {
		out[pos++] = (packet_number >> (8 * (pn_len - 1 - i))) & 0xFF;
	}

	*out_len = pos;

	return 0;
}

/*
 * Build Handshake packet header (RFC 9000 Section 17.2.4)
 *
 * Handshake Packet {
 *   Header Form (1) = 1,
 *   Fixed Bit (1) = 1,
 *   Long Packet Type (2) = 2,
 *   Reserved Bits (2),
 *   Packet Number Length (2),
 *   Version (32),
 *   Destination Connection ID Length (8),
 *   Destination Connection ID (0..160),
 *   Source Connection ID Length (8),
 *   Source Connection ID (0..160),
 *   Length (i),
 *   Packet Number (8..32),
 * }
 *
 * Note: Handshake packets don't have a Token field (unlike Initial).
 */
static int build_handshake_header(struct quic_endpoint *ep,
				  uint64_t packet_number,
				  size_t pn_len,
				  size_t payload_len,
				  uint8_t *out, size_t out_size,
				  size_t *out_len, size_t *pn_offset)
{
	size_t pos = 0;
	size_t length_val;

	/* First byte:  1 1 10 RR PP
	 * Header Form = 1 (long)
	 * Fixed Bit = 1
	 * Long Packet Type = 2 (Handshake)
	 * Reserved = 0 (will be protected)
	 * Packet Number Length = pn_len - 1
	 */
	if (pos >= out_size) {
		return -ENOBUFS;
	}

	out[pos++] = QUIC_LONG_HEADER_HANDSHAKE | ((pn_len - 1) & 0x03);

	/* Version (4 bytes, big-endian) */
	if (pos + 4 > out_size) {
		return -ENOBUFS;
	}
	out[pos++] = (QUIC_VERSION_1 >> 24) & 0xFF;
	out[pos++] = (QUIC_VERSION_1 >> 16) & 0xFF;
	out[pos++] = (QUIC_VERSION_1 >> 8) & 0xFF;
	out[pos++] = QUIC_VERSION_1 & 0xFF;

	/* Destination Connection ID Length (1 byte) + DCID */
	if (pos + 1 + ep->peer_cid_len > out_size) {
		return -ENOBUFS;
	}

	out[pos++] = ep->peer_cid_len;
	if (ep->peer_cid_len > 0) {
		memcpy(&out[pos], ep->peer_cid, ep->peer_cid_len);
		pos += ep->peer_cid_len;
	}

	/* Source Connection ID Length (1 byte) + SCID */
	if (pos + 1 + ep->my_cid_len > out_size) {
		return -ENOBUFS;
	}

	out[pos++] = ep->my_cid_len;
	if (ep->my_cid_len > 0) {
		memcpy(&out[pos], ep->my_cid, ep->my_cid_len);
		pos += ep->my_cid_len;
	}

	/*
	 * Length field (variable-length integer)
	 * Use 2-byte encoding for consistency with Initial packets.
	 */
	length_val = pn_len + payload_len;
	if (length_val > 0x3FFF) {
		/* 4-byte encoding */
		if (pos + 4 > out_size) {
			return -ENOBUFS;
		}
		out[pos++] = 0x80 | ((length_val >> 24) & 0x3F);
		out[pos++] = (length_val >> 16) & 0xFF;
		out[pos++] = (length_val >> 8) & 0xFF;
		out[pos++] = length_val & 0xFF;
	} else {
		/* 2-byte encoding */
		if (pos + 2 > out_size) {
			return -ENOBUFS;
		}
		out[pos++] = 0x40 | ((length_val >> 8) & 0x3F);
		out[pos++] = length_val & 0xFF;
	}

	/* Record packet number offset */
	*pn_offset = pos;

	/* Packet Number (1-4 bytes, big-endian) */
	if (pos + pn_len > out_size) {
		return -ENOBUFS;
	}

	for (size_t i = 0; i < pn_len; i++) {
		out[pos++] = (packet_number >> (8 * (pn_len - 1 - i))) & 0xFF;
	}

	*out_len = pos;

	return 0;
}

/*
 * Build 0-RTT packet header (RFC 9000 Section 17.2.3)
 *
 * 0-RTT Packet {
 *   Header Form (1) = 1,
 *   Fixed Bit (1) = 1,
 *   Long Packet Type (2) = 1,
 *   Reserved Bits (2),
 *   Packet Number Length (2),
 *   Version (32),
 *   Destination Connection ID Length (8),
 *   Destination Connection ID (0..160),
 *   Source Connection ID Length (8),
 *   Source Connection ID (0..160),
 *   Length (i),
 *   Packet Number (8..32),
 * }
 */
static int build_0rtt_header(struct quic_endpoint *ep,
			     uint64_t packet_number,
			     size_t pn_len,
			     size_t payload_len,
			     uint8_t *out, size_t out_size,
			     size_t *out_len, size_t *pn_offset)
{
	size_t pos = 0;
	size_t length_val;

	if (pos >= out_size) {
		return -ENOBUFS;
	}

	out[pos++] = QUIC_LONG_HEADER_0RTT | ((pn_len - 1) & 0x03);

	if (pos + 4 > out_size) {
		return -ENOBUFS;
	}
	out[pos++] = (QUIC_VERSION_1 >> 24) & 0xFF;
	out[pos++] = (QUIC_VERSION_1 >> 16) & 0xFF;
	out[pos++] = (QUIC_VERSION_1 >> 8) & 0xFF;
	out[pos++] = QUIC_VERSION_1 & 0xFF;

	if (pos + 1 + ep->peer_cid_len > out_size) {
		return -ENOBUFS;
	}

	out[pos++] = ep->peer_cid_len;
	if (ep->peer_cid_len > 0) {
		memcpy(&out[pos], ep->peer_cid, ep->peer_cid_len);
		pos += ep->peer_cid_len;
	}

	if (pos + 1 + ep->my_cid_len > out_size) {
		return -ENOBUFS;
	}

	out[pos++] = ep->my_cid_len;
	if (ep->my_cid_len > 0) {
		memcpy(&out[pos], ep->my_cid, ep->my_cid_len);
		pos += ep->my_cid_len;
	}

	length_val = pn_len + payload_len;
	if (length_val > 0x3FFF) {
		if (pos + 4 > out_size) {
			return -ENOBUFS;
		}
		out[pos++] = 0x80 | ((length_val >> 24) & 0x3F);
		out[pos++] = (length_val >> 16) & 0xFF;
		out[pos++] = (length_val >> 8) & 0xFF;
		out[pos++] = length_val & 0xFF;
	} else {
		if (pos + 2 > out_size) {
			return -ENOBUFS;
		}
		out[pos++] = 0x40 | ((length_val >> 8) & 0x3F);
		out[pos++] = length_val & 0xFF;
	}

	*pn_offset = pos;

	if (pos + pn_len > out_size) {
		return -ENOBUFS;
	}

	for (size_t i = 0; i < pn_len; i++) {
		out[pos++] = (packet_number >> (8 * (pn_len - 1 - i))) & 0xFF;
	}

	*out_len = pos;

	return 0;
}

/*
 * Build short (1-RTT) packet header (RFC 9000 Section 17.3)
 *
 * 1-RTT Packet {
 *   Header Form (1) = 0,
 *   Fixed Bit (1) = 1,
 *   Spin Bit (1),
 *   Reserved Bits (2),
 *   Key Phase (1),
 *   Packet Number Length (2),
 *   Destination Connection ID (0..160),
 *   Packet Number (8..32),
 * }
 */
static int build_short_header(struct quic_endpoint *ep,
			      uint64_t packet_number,
			      size_t pn_len,
			      uint8_t *out, size_t out_size,
			      size_t *out_len, size_t *pn_offset)
{
	size_t pos = 0;

	/* First byte: 0 1 S RR K PP
	 * Header Form = 0 (short)
	 * Fixed Bit = 1
	 * Spin Bit = 0 (TODO: implement latency spin bit)
	 * Reserved = 0 (will be protected)
	 * Key Phase = current TX key phase (RFC 9001 Section 6)
	 * Packet Number Length = pn_len - 1
	 */
	if (pos >= out_size) {
		return -ENOBUFS;
	}

	out[pos++] = 0x40 |
		     (ep->crypto.ku.tx_phase != 0U ? QUIC_SHORT_KEY_PHASE_MASK : 0U) |
		     ((pn_len - 1) & 0x03);

	/* Destination Connection ID (no length prefix in short header) */
	if (pos + ep->peer_cid_len > out_size) {
		return -ENOBUFS;
	}

	if (ep->peer_cid_len > 0) {
		memcpy(&out[pos], ep->peer_cid, ep->peer_cid_len);
		pos += ep->peer_cid_len;
	}

	/* Record packet number offset */
	*pn_offset = pos;

	/* Packet Number (1-4 bytes, big-endian) */
	if (pos + pn_len > out_size) {
		return -ENOBUFS;
	}

	for (size_t i = 0; i < pn_len; i++) {
		out[pos++] = (packet_number >> (8 * (pn_len - 1 - i))) & 0xFF;
	}

	*out_len = pos;

	return 0;
}

/*
 * Build packet header for the specified encryption level.
 */
static int build_packet_header(struct quic_endpoint *ep,
			       enum quic_secret_level level,
			       uint64_t packet_number,
			       size_t pn_len,
			       size_t payload_len,
			       uint8_t *out, size_t out_size,
			       size_t *header_len, size_t *pn_offset)
{
	switch (level) {
	case QUIC_SECRET_LEVEL_INITIAL:
		return build_initial_header(ep, packet_number, pn_len,
					    payload_len,
					    ep->token.initial_type != QUIC_TOKEN_NONE ?
					    ep->token.initial : NULL,
					    ep->token.initial_type != QUIC_TOKEN_NONE ?
					    ep->token.initial_len : 0,
					    out, out_size,
					    header_len, pn_offset);
	case QUIC_SECRET_LEVEL_HANDSHAKE:
		return build_handshake_header(ep, packet_number, pn_len,
					      payload_len,
					      out, out_size,
					      header_len, pn_offset);
	case QUIC_SECRET_LEVEL_EARLY:
		return build_0rtt_header(ep, packet_number, pn_len,
					 payload_len,
					 out, out_size,
					 header_len, pn_offset);
	case QUIC_SECRET_LEVEL_APPLICATION:
		return build_short_header(ep, packet_number, pn_len,
					  out, out_size,
					  header_len, pn_offset);
	default:
		break;
	}

	return -EINVAL;
}

/*
 * Get crypto context by encryption level
 */
static struct quic_crypto_context *
quic_get_crypto_context_by_level(struct quic_endpoint *ep,
				 enum quic_secret_level level)
{
	struct quic_crypto_context *ctx;

	switch (level) {
	case QUIC_SECRET_LEVEL_INITIAL:
		ctx = &ep->crypto.initial;
		break;
	case QUIC_SECRET_LEVEL_HANDSHAKE:
		ctx = &ep->crypto.handshake;
		break;
	case QUIC_SECRET_LEVEL_EARLY:
		ctx = &ep->crypto.early;
		break;
	case QUIC_SECRET_LEVEL_APPLICATION:
		ctx = &ep->crypto.application;
		break;
	default:
		NET_DBG("Invalid encryption level: %d", level);
		return NULL;
	}

	if (!ctx->initialized) {
		NET_DBG("Crypto context not initialized for level %d", level);
		NET_DBG("  ctx=%p, initialized=%d", ctx, ctx->initialized);
		NET_DBG("  tx.hp.initialized=%d, tx.pp.initialized=%d",
			ctx->tx.hp.initialized, ctx->tx.pp.initialized);
		NET_DBG("  rx.hp.initialized=%d, rx.pp.initialized=%d",
			ctx->rx.hp.initialized, ctx->rx.pp.initialized);
		return NULL;
	}

	return ctx;
}

/*
 * Apply header protection when header and payload are in separate buffers
 *
 * The sample for HP mask generation is taken from the ciphertext,
 * starting at offset (4 - pn_len) to account for variable PN length.
 */
static int quic_apply_header_protection_split(uint8_t *header, size_t header_len,
					      size_t pn_offset, size_t pn_len,
					      const uint8_t *ciphertext,
					      size_t ciphertext_len,
					      psa_key_id_t hp_key_id,
					      int cipher_algo)
{
	uint8_t mask[QUIC_HP_MASK_LEN];
	uint8_t sample[QUIC_HP_SAMPLE_LEN];
	size_t sample_offset;
	int ret;

	/*
	 * Sample location (RFC 9001 Section 5.4.2):
	 * sample_offset = pn_offset + 4
	 *
	 * Since pn_offset is within header, and ciphertext starts right after
	 * the packet number, the sample is at:
	 * ciphertext[4 - pn_len]
	 *
	 * This works because:
	 * - Header ends at header_len (which is pn_offset + pn_len)
	 * - Sample starts 4 bytes after pn_offset
	 * - So sample is at (pn_offset + 4) - header_len = 4 - pn_len bytes into ciphertext
	 */
	sample_offset = QUIC_HP_MAX_PN_LEN - pn_len;

	if (sample_offset + QUIC_HP_SAMPLE_LEN > ciphertext_len) {
		NET_DBG("Ciphertext too short for HP sample");
		return -EINVAL;
	}

	memcpy(sample, &ciphertext[sample_offset], QUIC_HP_SAMPLE_LEN);

	/* Generate mask */
	ret = quic_hp_mask(hp_key_id, cipher_algo, sample, mask);
	if (ret != 0) {
		return ret;
	}

	/* Mask first byte of header */
	if ((header[0] & 0x80) != 0) {
		/* Long header:  mask lower 4 bits */
		header[0] ^= (mask[0] & 0x0F);
	} else {
		/* Short header: mask lower 5 bits */
		header[0] ^= (mask[0] & 0x1F);
	}

	/* Mask packet number bytes */
	for (size_t i = 0; i < pn_len; i++) {
		header[pn_offset + i] ^= mask[1 + i];
	}

	return 0;
}

ZTESTABLE_STATIC int quic_send_packet(struct quic_endpoint *ep,
				      enum quic_secret_level level,
				      const uint8_t *payload,
				      size_t payload_len);
static int quic_send_packet_with_pn(struct quic_endpoint *ep,
				    enum quic_secret_level level,
				    const uint8_t *payload,
				    size_t payload_len,
				    uint64_t *sent_pn_out);

#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
static struct quic_deferred_crypto_payload *
quic_pending_crypto_payload(struct quic_endpoint *ep, enum quic_secret_level level)
{
	if (ep == NULL || level > QUIC_SECRET_LEVEL_HANDSHAKE) {
		return NULL;
	}

	return &ep->crypto.pending[level];
}

static int quic_queue_deferred_crypto_payload(struct quic_endpoint *ep,
					      enum quic_secret_level level,
					      size_t payload_len,
					      size_t data_len)
{
	struct quic_deferred_crypto_payload *pending;

	pending = quic_pending_crypto_payload(ep, level);
	if (pending == NULL) {
		return -EAGAIN;
	}

	if (payload_len > sizeof(pending->data) - pending->len) {
		NET_ERR("[EP:%p/%d] Deferred CRYPTO payload overflow at level %d "
			"(pending=%zu, new=%zu, max=%zu)",
			ep, quic_get_by_ep(ep), level,
			pending->len, payload_len, sizeof(pending->data));
		return -ENOBUFS;
	}

	memcpy(&pending->data[pending->len], ep->crypto.tx_buffer, payload_len);
	pending->len += payload_len;
	pending->valid = true;
	ep->crypto.stream[level].tx_offset += data_len;

	NET_DBG("[EP:%p/%d] Deferred %zu CRYPTO bytes at level %d "
		"(queued payload=%zu)",
		ep, quic_get_by_ep(ep), data_len, level, pending->len);

	return 0;
}

/*
 * Deferred CRYPTO payloads are owned by the QUIC worker thread.
 * Flushes happen from packet processing after RX credit has already been
 * recorded, or when address validation occurs on that same thread.
 */
int quic_flush_deferred_crypto(struct quic_endpoint *ep)
{
	enum quic_secret_level level;
	int ret;

	if (ep == NULL) {
		return -EINVAL;
	}

	for (level = QUIC_SECRET_LEVEL_INITIAL;
	     level <= QUIC_SECRET_LEVEL_HANDSHAKE;
	     level++) {
		struct quic_deferred_crypto_payload *pending =
			quic_pending_crypto_payload(ep, level);

		if (pending == NULL || !pending->valid || pending->len == 0U) {
			continue;
		}

		ret = quic_send_packet(ep, level, pending->data, pending->len);
		if (ret == -EAGAIN) {
			return 0;
		}

		if (ret < 0) {
			NET_WARN("[EP:%p/%d] Failed to flush deferred CRYPTO payload "
				 "at level %d (%d)",
				 ep, quic_get_by_ep(ep), level, ret);
			return ret;
		}

		pending->len = 0U;
		pending->valid = false;
	}

	return 0;
}
#else
int quic_flush_deferred_crypto(struct quic_endpoint *ep)
{
	ARG_UNUSED(ep);

	return 0;
}
#endif /* CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT */

/* Write an ACK frame for one packet (RFC 9000 ch. 19.3), returns its length */
static int quic_put_ack_frame(uint8_t *buf, size_t size, uint64_t largest_pn)
{
	size_t pos = 0;
	int n;

	/* The type, and after the packet number the ACK delay, the range
	 * count and the first range, all zero for this one packet.
	 */
	if (size < 1U + 3U) {
		return -ENOBUFS;
	}

	buf[pos++] = QUIC_FRAME_TYPE_ACK;

	n = quic_put_varint(&buf[pos], size - pos - 3U, largest_pn);
	if (n <= 0) {
		return n < 0 ? n : -ENOBUFS;
	}

	pos += n;
	buf[pos++] = 0;
	buf[pos++] = 0;
	buf[pos++] = 0;

	return (int)pos;
}

/* Write the acknowledgment that is pending at an Initial or a Handshake
 * level, so that it goes out with what is being sent there. Returns the
 * length of the frame, 0 when none is pending or it does not fit. Called
 * with send_lock held.
 */
ZTESTABLE_STATIC size_t quic_take_handshake_ack(struct quic_endpoint *ep,
						enum quic_secret_level level,
						uint8_t *buf, size_t size)
{
	int len;

	if (level != QUIC_SECRET_LEVEL_INITIAL && level != QUIC_SECRET_LEVEL_HANDSHAKE) {
		return 0;
	}

	if (!ep->handshake_ack[level].pending) {
		return 0;
	}

	len = quic_put_ack_frame(buf, size, ep->handshake_ack[level].pkt_num);
	if (len <= 0) {
		return 0;
	}

	ep->handshake_ack[level].pending = false;

	return (size_t)len;
}

/*
 * Build CRYPTO frame directly into endpoint's TX buffer
 * Returns pointer to where TLS data should be written
 */
static uint8_t *quic_prepare_crypto_frame(struct quic_endpoint *ep,
					  enum quic_secret_level level,
					  size_t data_len,
					  size_t *frame_header_len)
{
	uint32_t offset = ep->crypto.stream[level].tx_offset;
	uint8_t *buf = ep->crypto.tx_buffer;
	size_t pos = 0;
	int offset_size, len_size;

	/* Frame type */
	buf[pos++] = QUIC_FRAME_TYPE_CRYPTO;

	/* Offset */
	offset_size = quic_get_varint_size(offset);
	quic_put_len(&buf[pos], sizeof(ep->crypto.tx_buffer) - pos, offset);
	pos += offset_size;

	/* Length */
	len_size = quic_get_varint_size(data_len);
	quic_put_len(&buf[pos], sizeof(ep->crypto.tx_buffer) - pos, data_len);
	pos += len_size;

	*frame_header_len = pos;

	/* Return pointer where caller should write TLS data */
	return &buf[pos];
}

/*
 * Send a QUIC packet using scatter-gather I/O.
 *
 * Plaintext is assembled in ep->crypto.tx_buffer by the caller while
 * holding ep->send_lock. Uses zsock_sendmsg() so the stack copies header
 * and ciphertext into a net_pkt before this call returns.
 */
static int quic_send_packet_from_txbuf_ex(struct quic_endpoint *ep,
					  enum quic_secret_level level,
					  size_t payload_len,
					  size_t target_datagram_len,
					  bool dont_fragment,
					  bool dplpmtud_probe,
					  uint64_t *sent_pn_out)
{
	struct quic_crypto_context *crypto_ctx;
	uint8_t header[MAX_QUIC_HEADER_SIZE];
	size_t header_len;
	size_t pn_offset;
	size_t ciphertext_len;
	size_t plaintext_len;
	uint64_t packet_number;
	size_t pn_len;
	size_t padding;
	size_t extra_padding = 0;
	int ret;
	ssize_t sent;
	size_t total_len;
	bool ack_eliciting;
	uint8_t control[NET_CMSG_SPACE(sizeof(int))] = { 0 };
	struct net_cmsghdr *cmsg;
	int dont_fragment_value = 1;

	/* Encrypted payload goes into endpoint's tx_buffer */
	uint8_t *ciphertext = ep->crypto.tx_buffer;
	size_t ciphertext_size = sizeof(ep->crypto.tx_buffer);

	/* RFC 9000 ch. 10.2.2: nothing is sent to a peer that closed */
	if (ep->draining) {
		return -ENOTCONN;
	}

	/* Track sent packet for RTT measurement.
	 * Determine if packet is ack-eliciting by checking first frame type.
	 * ACK frames (0x02, 0x03), PADDING (0x00) and CONNECTION_CLOSE frames
	 * are not ack-eliciting. Do this check before encryption since frame
	 * types are visible in plaintext.
	 */
	ack_eliciting = true;

	if (payload_len > 0) {
		uint8_t first_frame = ep->crypto.tx_buffer[0];

		if (first_frame == QUIC_FRAME_TYPE_PADDING ||
		    first_frame == QUIC_FRAME_TYPE_ACK ||
		    first_frame == QUIC_FRAME_TYPE_ACK_ECN ||
		    first_frame == QUIC_FRAME_TYPE_CONNECTION_CLOSE_TRANSPORT ||
		    first_frame == QUIC_FRAME_TYPE_CONNECTION_CLOSE_APPLICATION) {
			/* Could be ACK-only or padding-only packet */
			ack_eliciting = false;

			/* TODO: Check if there are other frames after ACK */
		}
	}

	/* Nothing is sent at a level whose keys were discarded (RFC 9001
	 * ch. 4.9), and nothing sent there could still matter to the peer.
	 * This has to be checked on the context itself: the lookup below
	 * does not return a context without keys.
	 */
	if ((level == QUIC_SECRET_LEVEL_INITIAL && ep->crypto.initial.discarded) ||
	    (level == QUIC_SECRET_LEVEL_HANDSHAKE && ep->crypto.handshake.discarded)) {
		NET_DBG("[EP:%p/%d] Not sending at discarded level %d",
			ep, quic_get_by_ep(ep), level);
		return 0;
	}

	/* Get crypto context */
	crypto_ctx = quic_get_crypto_context_by_level(ep, level);
	if (crypto_ctx == NULL || !crypto_ctx->initialized) {
		NET_DBG("Crypto context not initialized for level %d", level);

		if (level == QUIC_SECRET_LEVEL_HANDSHAKE ||
		    level == QUIC_SECRET_LEVEL_APPLICATION ||
		    level == QUIC_SECRET_LEVEL_EARLY) {
			return -EAGAIN;
		}

		QUIC_EP_STAT_INC(ep, invalid_key);
		QUIC_EP_STAT_INC(ep, drop_tx);
		return -EINVAL;
	}

	/* Get next packet number */
	packet_number = get_next_packet_number(ep, level);
	pn_len = get_pn_length(packet_number);

	/* Calculate plaintext size with padding */
	plaintext_len = payload_len;
	padding = calculate_padding_for_level(ep, level, payload_len, pn_len);
	plaintext_len += padding;

	/* Build header */
	ret = build_packet_header(ep, level, packet_number, pn_len,
				  plaintext_len + QUIC_AEAD_TAG_LEN,
				  header, sizeof(header),
				  &header_len, &pn_offset);
	if (ret != 0) {
		NET_DBG("Failed to build packet header (%d)", ret);
		QUIC_EP_STAT_INC(ep, drop_tx);
		return ret;
	}

	if (target_datagram_len > 0U) {
		size_t current_total = header_len + plaintext_len + QUIC_AEAD_TAG_LEN;

		if (target_datagram_len < current_total) {
			return -EMSGSIZE;
		}

		extra_padding = target_datagram_len - current_total;
		plaintext_len += extra_padding;
		padding += extra_padding;

		if (extra_padding > 0U) {
			ret = build_packet_header(ep, level, packet_number, pn_len,
						  plaintext_len + QUIC_AEAD_TAG_LEN,
						  header, sizeof(header),
						  &header_len, &pn_offset);
			if (ret != 0) {
				NET_DBG("Failed to rebuild packet header (%d)", ret);
				return ret;
			}

			current_total = header_len + plaintext_len + QUIC_AEAD_TAG_LEN;
			if (target_datagram_len < current_total) {
				return -EMSGSIZE;
			}

			extra_padding = target_datagram_len - current_total;
			plaintext_len += extra_padding;
			padding += extra_padding;
		}
	}

	/* Verify we have space for ciphertext */
	if (plaintext_len + QUIC_AEAD_TAG_LEN > ciphertext_size) {
		QUIC_EP_STAT_INC(ep, drop_tx);
		return -ENOBUFS;
	}

	total_len = header_len + plaintext_len + QUIC_AEAD_TAG_LEN;

	/* This is checked before the encryption, which is done in place: a
	 * CRYPTO frame that does not fit the budget is queued from the TX
	 * buffer.
	 */
	if (!quic_endpoint_can_send_unvalidated(ep, total_len)) {
#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
		NET_WARN("[EP:%p/%d] Anti-amplification budget exhausted "
			 "(rx=%" PRIu32 ", tx=%" PRIu32 ", attempted=%zu)",
			 ep, quic_get_by_ep(ep),
			 ep->anti_amplification.bytes_received,
			 ep->anti_amplification.bytes_sent,
			 total_len);
#endif
		QUIC_EP_STAT_INC(ep, drop_tx);
		return -EAGAIN;
	}

	/*
	 * For AEAD encryption, we need header as AAD.
	 * The payload needs to be in a buffer we can pass to PSA.
	 * We'll build plaintext temporarily in tx_buffer, then encrypt in-place.
	 */
	if (padding > 0) {
		memset(&ciphertext[payload_len], 0, padding);
	}

	/* Encrypt:  plaintext in ciphertext buffer -> ciphertext in same buffer */
	ret = quic_encrypt_payload(&crypto_ctx->tx.pp,
				   packet_number,
				   header, header_len,
				   ciphertext, plaintext_len,
				   ciphertext, ciphertext_size,
				   &ciphertext_len);
	if (ret != 0) {
		NET_DBG("Failed to encrypt payload (%d)", ret);
		QUIC_EP_STAT_INC(ep, drop_tx);
		return ret;
	}

	/*
	 * Now we need to apply header protection.
	 * The sample is taken from ciphertext at offset (4 - pn_len) from start.
	 * Since header and ciphertext are separate, we need to handle this carefully.
	 *
	 * Sample offset in ciphertext = 4 - pn_len (because PN is at end of header)
	 * For typical pn_len=1, sample starts at ciphertext[3]
	 */
	ret = quic_apply_header_protection_split(header, header_len, pn_offset, pn_len,
						 ciphertext, ciphertext_len,
						 crypto_ctx->tx.hp.key_id,
						 crypto_ctx->tx.hp.cipher_algo);
	if (ret != 0) {
		NET_DBG("Failed to apply header protection (%d)", ret);
		QUIC_EP_STAT_INC(ep, drop_tx);
		return ret;
	}

	total_len = header_len + ciphertext_len;

	/* Send using scatter-gather I/O */
	struct net_iovec iov[2] = {
		{ .iov_base = header, .iov_len = header_len },
		{ .iov_base = ciphertext, .iov_len = ciphertext_len },
	};

	struct net_msghdr msg = {
		.msg_name = &ep->remote_addr,
		.msg_namelen = ep->remote_addr.ss_family == NET_AF_INET ?
			       sizeof(struct net_sockaddr_in) :
			       sizeof(struct net_sockaddr_in6),
		.msg_iov = iov,
		.msg_iovlen = 2,
		.msg_control = NULL,
		.msg_controllen = 0,
		.msg_flags = 0,
	};

	NET_DBG("[EP:%p/%d] Sending %zu bytes to %s%s%s:%d on socket %d",
		ep, quic_get_by_ep(ep), header_len + ciphertext_len,
		ep->remote_addr.ss_family == NET_AF_INET6 ? "[" : "",
		net_sprint_addr(ep->remote_addr.ss_family,
				ep->remote_addr.ss_family == NET_AF_INET ?
				(void *)&net_sin(net_sad(&ep->remote_addr))->sin_addr :
				(void *)&net_sin6(net_sad(&ep->remote_addr))->sin6_addr),
		ep->remote_addr.ss_family == NET_AF_INET6 ? "]" : "",
		net_ntohs(ep->remote_addr.ss_family == NET_AF_INET ?
		      net_sin(net_sad(&ep->remote_addr))->sin_port :
		      net_sin6(net_sad(&ep->remote_addr))->sin6_port),
		ep->sock);

	if (dont_fragment) {
		msg.msg_control = control;
		msg.msg_controllen = sizeof(control);

		cmsg = NET_CMSG_FIRSTHDR(&msg);
		if (cmsg == NULL) {
			return -EINVAL;
		}

		cmsg->cmsg_len = NET_CMSG_LEN(sizeof(dont_fragment_value));
		cmsg->cmsg_level = ep->remote_addr.ss_family == NET_AF_INET ?
				   NET_IPPROTO_IP : NET_IPPROTO_IPV6;
		cmsg->cmsg_type = ep->remote_addr.ss_family == NET_AF_INET ?
				  ZSOCK_IP_DONTFRAG : ZSOCK_IPV6_DONTFRAG;
		memcpy(NET_CMSG_DATA(cmsg), &dont_fragment_value,
		       sizeof(dont_fragment_value));
	}

	sent = zsock_sendmsg(ep->sock, &msg, 0);
	if (sent < 0) {
		ret = -errno;
		goto out;
	}

	/* XXX: TODO: Handle partial sends properly */
	if ((size_t)sent != total_len) {
		NET_WARN("Partial send: %zd of %zu bytes", sent, total_len);
		QUIC_EP_STAT_INC(ep, drop_tx);
	}

	quic_endpoint_note_unvalidated_tx(ep, MIN((size_t)sent, total_len));

	quic_recovery_on_packet_sent(ep, level, packet_number, total_len, ack_eliciting,
				      dplpmtud_probe, dplpmtud_probe ? total_len : 0U);
	if (sent_pn_out != NULL) {
		*sent_pn_out = packet_number;
	}

	switch (level) {
	case QUIC_SECRET_LEVEL_INITIAL:
		QUIC_EP_STAT_INC(ep, handshake_init_tx);
		break;
	case QUIC_SECRET_LEVEL_HANDSHAKE:
		QUIC_EP_STAT_INC(ep, handshake_resp_tx);
		break;
	case QUIC_SECRET_LEVEL_EARLY:
	case QUIC_SECRET_LEVEL_APPLICATION:
		QUIC_EP_STAT_INC(ep, valid_tx);
		break;
	default:
		break;
	}

	NET_DBG("[EP:%p/%d] Sent %zd bytes at level %d, pn=%" PRIu64 ", ack-eliciting=%d",
		ep, quic_get_by_ep(ep), sent, level, packet_number, ack_eliciting);

	if (level == QUIC_SECRET_LEVEL_HANDSHAKE && !ep->is_server &&
	    !ep->crypto.initial.discarded) {
		/* RFC 9001 ch. 4.9.1: a client discards the Initial keys when
		 * it first sends a Handshake packet.
		 */
		quic_endpoint_discard_keys(ep, QUIC_SECRET_LEVEL_INITIAL);
	}

	ret = 0;

out:
	if (ret < 0) {
		NET_DBG("Failed to send packet (%d)", ret);
		QUIC_EP_STAT_INC(ep, drop_tx);
		return ret;
	}

	return 0;
}

static int quic_send_packet_from_txbuf(struct quic_endpoint *ep,
				       enum quic_secret_level level,
				       size_t payload_len,
				       size_t target_datagram_len,
				       bool dont_fragment,
				       bool dplpmtud_probe)
{
	return quic_send_packet_from_txbuf_ex(ep, level, payload_len,
					      target_datagram_len, dont_fragment,
					      dplpmtud_probe, NULL);
}

ZTESTABLE_STATIC int quic_send_packet(struct quic_endpoint *ep,
				      enum quic_secret_level level,
				      const uint8_t *payload,
				      size_t payload_len)
{
	return quic_send_packet_with_pn(ep, level, payload, payload_len, NULL);
}

static int quic_send_packet_with_pn(struct quic_endpoint *ep,
				    enum quic_secret_level level,
				    const uint8_t *payload,
				    size_t payload_len,
				    uint64_t *sent_pn_out)
{
	int ret;

	if (payload_len > sizeof(ep->crypto.tx_buffer)) {
		return -ENOBUFS;
	}

	k_mutex_lock(&ep->send_lock, K_FOREVER);
	memcpy(ep->crypto.tx_buffer, payload, payload_len);

	ret = quic_send_packet_from_txbuf_ex(ep, level, payload_len, 0U, false, false,
					     sent_pn_out);

	k_mutex_unlock(&ep->send_lock);

	return ret;
}

/*
 * Finalize and send the prepared frame
 */
static int quic_send_prepared_frame(struct quic_endpoint *ep,
				    enum quic_secret_level level,
				    size_t frame_header_len,
				    size_t data_len,
				    size_t trailer_len)
{
	size_t total_frame_len = frame_header_len + data_len + trailer_len;
	int ret;

	ret = quic_send_packet_from_txbuf(ep, level, total_frame_len, 0U, false, false);
	if (ret == -EAGAIN) {
#if defined(CONFIG_QUIC_SERVER_ANTI_AMPLIFICATION_LIMIT)
		return quic_queue_deferred_crypto_payload(ep, level,
							 total_frame_len,
							 data_len);
#else
		return ret;
#endif
	}

	if (ret == 0) {
		ep->crypto.stream[level].tx_offset += data_len;
	}

	return ret;
}

/* Room for frames in a packet of a level. The datagram stays within the
 * size that the path is known to carry (RFC 9000 ch. 14.2), and the payload
 * within the TX buffer, where the AEAD tag follows it.
 */
static size_t quic_packet_frame_room(struct quic_endpoint *ep, enum quic_secret_level level)
{
	size_t room = sizeof(ep->crypto.tx_buffer) - QUIC_AEAD_TAG_LEN;
	size_t datagram_len = ep->max_tx_payload_size;
	size_t overhead;

	if (level == QUIC_SECRET_LEVEL_APPLICATION) {
		/* Short header: the first byte and the connection ID */
		overhead = 1U + ep->peer_cid_len;
	} else {
		/* Long header: the first byte, the version, both connection
		 * IDs with their lengths and a Length field of two bytes.
		 */
		overhead = 1U + 4U + 1U + ep->peer_cid_len + 1U + ep->my_cid_len + 2U;

		if (level == QUIC_SECRET_LEVEL_INITIAL) {
			size_t token_len = ep->token.initial_type != QUIC_TOKEN_NONE ?
					   ep->token.initial_len : 0U;

			overhead += quic_get_varint_size(token_len) + token_len;
		}
	}

	overhead += QUIC_HP_MAX_PN_LEN + QUIC_AEAD_TAG_LEN;
	if (overhead >= datagram_len) {
		return 0;
	}

	return MIN(room, datagram_len - overhead);
}

/* TLS send callback: sends a handshake message as CRYPTO data */
ZTESTABLE_STATIC int quic_tls_send_callback(void *user_data,
					    enum quic_secret_level level,
					    const uint8_t *data, size_t len)
{
	struct quic_endpoint *ep = user_data;
	size_t frame_header_len;
	size_t sent = 0;
	size_t overhead;
	size_t ack_len;
	size_t chunk;
	size_t room;
	uint8_t *dest;
	int ret = 0;

	if (ep == NULL || data == NULL || len == 0) {
		return -EINVAL;
	}

	/* Get current offset for this crypto stream */
	if (level < QUIC_SECRET_LEVEL_INITIAL || level > QUIC_SECRET_LEVEL_APPLICATION) {
		return -EINVAL;
	}

	NET_DBG("TLS send callback: level=%d, len=%zu", level, len);

	k_mutex_lock(&ep->send_lock, K_FOREVER);

	room = quic_packet_frame_room(ep, level);

	/* A message that does not fit a packet is spread over several, each
	 * with a CRYPTO frame for its part of it (RFC 9000 ch. 19.6).
	 */
	while (sent < len) {
		/* The frame type, the offset and a length of two bytes */
		overhead = 1U + quic_get_varint_size(ep->crypto.stream[level].tx_offset) + 2U;
		if (room <= overhead) {
			ret = -ENOBUFS;
			break;
		}

		chunk = MIN(len - sent, room - overhead);

		/* Prepare frame header, get destination for TLS data */
		dest = quic_prepare_crypto_frame(ep, level, chunk, &frame_header_len);
		if (dest == NULL) {
			ret = -ENOBUFS;
			break;
		}

		/* Copy TLS data into frame */
		memcpy(dest, &data[sent], chunk);

		/* A packet of the peer that waits for its acknowledgment at
		 * this level gets it with this one, where the frame fits.
		 * The frame follows the CRYPTO frame: the first frame is what
		 * tells that the packet has to be acknowledged in turn.
		 *
		 * The frames behind the one that this replies to are not
		 * handled yet, while a packet is acknowledged only once all
		 * of its frames are (RFC 9000 ch. 13.1). Should one of them
		 * fail, the handshake ends and the connection with it, so
		 * the peer has no use for what was acknowledged.
		 */
		ack_len = quic_take_handshake_ack(ep, level, dest + chunk,
						  room - frame_header_len - chunk);

		/* Send */
		ret = quic_send_prepared_frame(ep, level, frame_header_len, chunk, ack_len);
		if (ret != 0) {
			if (ack_len > 0U) {
				/* The packet was neither sent nor queued, so
				 * the acknowledgment is pending again.
				 */
				ep->handshake_ack[level].pending = true;
			}

			break;
		}

		sent += chunk;
	}

	k_mutex_unlock(&ep->send_lock);

	return ret;
}

static void quic_tls_set_callbacks(struct quic_tls_context *ctx,
				   quic_tls_secret_cb secret_cb,
				   quic_tls_send_cb send_cb,
				   void *user_data)
{
	ctx->secret_cb = secret_cb;
	ctx->send_cb = send_cb;
	ctx->user_data = user_data;
}

static int quic_tls_process(struct quic_tls_context *ctx,
			    enum quic_secret_level level,
			    const uint8_t *data,
			    size_t len,
			    size_t *consumed)
{
	size_t pos = 0;
	int ret;

	NET_DBG("Processing TLS data, level %d, len %zu", level, len);

	if (IS_ENABLED(CONFIG_QUIC_TXRX_DEBUG)) {
		NET_HEXDUMP_DBG(data, MIN(len, 64), "TLS data (first 64 bytes):");
	}

	/* Parse handshake messages */
	while (pos + 4 <= len) {
		uint8_t msg_type = data[pos];
		uint32_t msg_len = ((uint32_t)data[pos + 1] << 16) |
				   ((uint32_t)data[pos + 2] << 8) |
				   (uint32_t)data[pos + 3];

		if (pos + 4 + msg_len > len) {
			/* Incomplete message, we need more data from CRYPTO reassembly.
			 * This is expected during handshake when data arrives fragmented.
			 * Return bytes consumed so far and in-progress status.
			 */
			NET_DBG("Incomplete handshake message: have %zu, need %u",
				len - pos, 4 + msg_len);

			if (consumed) {
				*consumed = pos;
			}

			return QUIC_HANDSHAKE_IN_PROGRESS;
		}

		ret = tls_check_message_order(ctx, level, msg_type);
		if (ret == 0) {
			/* Process message, pass both body and full message with header */
			ret = process_handshake_message(ctx, msg_type,
							&data[pos + 4], msg_len,
							&data[pos], 4 + msg_len);
		}

		if (ret < 0) {
			if (consumed) {
				*consumed = pos;
			}
			return ret;
		}

		if (ret == 1) {
			/* Handshake complete */
			if (consumed) {
				*consumed = pos + 4 + msg_len;
			}
			return QUIC_HANDSHAKE_COMPLETED;
		}

		pos += 4 + msg_len;
	}

	if (consumed) {
		*consumed = pos;
	}
	return QUIC_HANDSHAKE_IN_PROGRESS;
}

static int quic_tls_send_client_hello(struct quic_tls_context *ctx,
				      bool update_transcript)
{
	struct quic_endpoint *ep;
	size_t buf_size;
	uint8_t *client_hello;
	size_t client_hello_size;
	uint8_t *wrapped;
	size_t wrapped_size;
	size_t binder_offset;
	size_t ch_len, wrapped_len;
	int ret;

	if (ctx == NULL || ctx->ep == NULL) {
		return -EINVAL;
	}

	ep = ctx->ep;
	buf_size = sizeof(ep->crypto.rx_buffer);
	client_hello = ep->crypto.rx_buffer;
	client_hello_size = buf_size / 2;
	wrapped = ep->crypto.rx_buffer + client_hello_size;
	wrapped_size = buf_size - client_hello_size;

	if (ctx->ep->is_server) {
		NET_DBG("%s called on server context", __func__);
		return -EINVAL;
	}

	/* Build ClientHello */
	ret = build_client_hello(ctx, client_hello, client_hello_size, &ch_len,
				 &binder_offset);
	if (ret != 0) {
		NET_DBG("Failed to build ClientHello: %d", ret);
		return ret;
	}

	/* Wrap in handshake message format */
	ret = wrap_handshake_message(TLS_HS_CLIENT_HELLO,
				     client_hello, ch_len,
				     wrapped, wrapped_size, &wrapped_len);
	if (ret != 0) {
		NET_DBG("Failed to wrap ClientHello: %d", ret);
		return ret;
	}

	if (binder_offset != SIZE_MAX) {
		uint8_t binder[QUIC_HASH_MAX_LEN];

		/* RFC 8446 4.2.11.2: truncate the transcript at the end of the
		 * identities field, i.e. before the binders vector length and
		 * binder length prefix that precede the binder value.
		 */
		ret = tls_compute_psk_binder(ctx->psk, ctx->psk_len,
					     ctx->psk_is_resumption,
					     ctx->ks.hash_alg, ctx->ks.hash_len,
					     wrapped,
					     4U + binder_offset -
						     QUIC_TLS_PSK_BINDERS_HEADER_LEN,
					     binder, sizeof(binder));
		if (ret != 0) {
			NET_DBG("Failed to compute PSK binder: %d", ret);
			return ret;
		}

		memcpy(&client_hello[binder_offset], binder, ctx->ks.hash_len);
		memcpy(&wrapped[4 + binder_offset], binder, ctx->ks.hash_len);
	}

	if (update_transcript) {
		ret = transcript_update(ctx, wrapped, wrapped_len);
		if (ret != 0) {
			NET_DBG("Failed to update transcript: %d", ret);
			return ret;
		}

		ret = tls_emit_client_early_traffic_secret(ctx);
		if (ret != 0) {
			NET_DBG("Failed to derive early traffic secret: %d", ret);
			return ret;
		}
	}

	/* Send ClientHello via CRYPTO frame at Initial level */
	if (ctx->send_cb != NULL) {
		ret = ctx->send_cb(ctx->user_data, QUIC_SECRET_LEVEL_INITIAL,
				   wrapped, wrapped_len);
		if (ret < 0) {
			NET_DBG("[EP:%p/%d] Failed to send ClientHello: %d",
				ctx->ep, quic_get_by_ep(ctx->ep), ret);
			return ret;
		}
	}

	return 0;
}

/*
 * Start client TLS handshake by building and sending ClientHello
 *
 * This should be called when the client wants to initiate a QUIC connection.
 * It builds the ClientHello, wraps it in a handshake message, and sends it
 * via the send callback (which will wrap it in a CRYPTO frame).
 *
 * Uses endpoint's rx_buffer as scratch space to avoid large stack allocations.
 */
ZTESTABLE_STATIC int quic_tls_client_start(struct quic_tls_context *ctx)
{
	int ret;

	if (ctx == NULL || ctx->ep == NULL) {
		return -EINVAL;
	}

	if (ctx->state != QUIC_TLS_STATE_INITIAL) {
		NET_DBG("Invalid TLS state for client start: %d", ctx->state);
		return -EINVAL;
	}

	NET_DBG("[EP:%p/%d] Starting client TLS handshake", ctx->ep,
		quic_get_by_ep(ctx->ep));

	/* Initialize key schedule (will be updated when we receive ServerHello) */
	ctx->ks.cipher_suite = TLS_AES_128_GCM_SHA256;
	ctx->psk_offered = ctx->psk_configured;
	ctx->use_psk_key_schedule = ctx->psk_configured;
	ctx->early_data_offered = quic_0rtt_enabled() &&
		ctx->session_state_valid &&
		(ctx->session_state.max_early_data_size > 0U);
	ctx->early_data_accepted = false;
	ctx->early_data_rejected = false;
	ret = key_schedule_init(ctx);
	if (ret != 0) {
		NET_DBG("Failed to initialize key schedule: %d", ret);
		return ret;
	}

	ret = quic_tls_send_client_hello(ctx, true);
	if (ret != 0) {
		return ret;
	}

	ctx->state = QUIC_TLS_STATE_WAIT_SERVER_HELLO;

	NET_DBG("[EP:%p/%d] ClientHello sent, waiting for ServerHello",
		ctx->ep, quic_get_by_ep(ctx->ep));

	return 0;
}

static int quic_tls_client_retry(struct quic_tls_context *ctx)
{
	struct quic_endpoint *ep;

	ep = ctx->ep;

	ep->crypto.stream[QUIC_SECRET_LEVEL_INITIAL].tx_offset = 0U;
	quic_recovery_discard_pn_space(ep, level_to_pn_space(QUIC_SECRET_LEVEL_INITIAL));

	return quic_tls_send_client_hello(ctx, false);
}

static int quic_tls_get_peer_transport_params(struct quic_tls_context *ctx,
					      uint8_t *params, size_t *len)
{
	if (ctx->peer_tp_len == 0) {
		return -ENOENT;
	}

	if (*len < ctx->peer_tp_len) {
		return -ENOBUFS;
	}

	memcpy(params, ctx->peer_tp, ctx->peer_tp_len);
	*len = ctx->peer_tp_len;

	return 0;
}

#if defined(MBEDTLS_X509_CRT_PARSE_C)
static bool crt_is_pem(const unsigned char *buf, size_t buflen)
{
	return (buflen != 0 && buf[buflen - 1] == '\0' &&
		strstr((const char *)buf, "-----BEGIN CERTIFICATE-----") != NULL);
}
#endif

static int tls_add_ca_certificate(struct quic_tls_context *tls,
				  struct tls_credential *ca_cert)
{
#if defined(MBEDTLS_X509_CRT_PARSE_C)
	int err;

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
		NET_DBG("Failed to parse CA certificate, err: -0x%x", -err);
		return -EINVAL;
	}

	return 0;
#else
	return -ENOTSUP;
#endif /* MBEDTLS_X509_CRT_PARSE_C */
}

static void tls_set_ca_chain(struct quic_tls_context *tls)
{
#if defined(MBEDTLS_X509_CRT_PARSE_C)
	tls->ca_cert = true;
#endif /* MBEDTLS_X509_CRT_PARSE_C */
}

static int tls_add_own_cert(struct quic_tls_context *tls,
			    struct tls_credential *own_cert)
{
#if defined(MBEDTLS_X509_CRT_PARSE_C)
#define TMP_BUF_LEN 128
	char tmp_buf[TMP_BUF_LEN];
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

	NET_DBG("Own certificate parsed successfully:");

	err = mbedtls_x509_dn_gets(tmp_buf, sizeof(tmp_buf), &tls->own_cert.subject);
	NET_DBG("  Subject: %s", err > 0 ? tmp_buf : "N/A");

	err = mbedtls_x509_dn_gets(tmp_buf, sizeof(tmp_buf), &tls->own_cert.issuer);
	NET_DBG("   Issuer: %s", err > 0 ? tmp_buf : "N/A");

	tls->my_cert = own_cert->buf;
	tls->my_cert_len = own_cert->len;

	return 0;
#endif /* MBEDTLS_X509_CRT_PARSE_C */

	return -ENOTSUP;
}

static int tls_set_private_key(struct quic_tls_context *tls,
			       struct tls_credential *priv_key)
{
#if defined(MBEDTLS_X509_CRT_PARSE_C)
	int err;
#if defined(MBEDTLS_PK_PARSE_C)
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;
#endif

	if (tls->signing_key_id != 0) {
		psa_destroy_key(tls->signing_key_id);
		tls->signing_key_id = 0;
	}

	mbedtls_pk_free(&tls->priv_key);
	mbedtls_pk_init(&tls->priv_key);

	err = mbedtls_pk_parse_key(&tls->priv_key, priv_key->buf,
				   priv_key->len, NULL, 0);
	if (err != 0) {
		mbedtls_pk_free(&tls->priv_key);
		mbedtls_pk_init(&tls->priv_key);
		return -EINVAL;
	}

#if defined(MBEDTLS_PK_PARSE_C)
	if (!check_key_type(&tls->priv_key)) {
		NET_DBG("Private key must be ECDSA for TLS 1.3");
		mbedtls_pk_free(&tls->priv_key);
		mbedtls_pk_init(&tls->priv_key);
		return -EINVAL;
	}

	psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE |
				       PSA_KEY_USAGE_SIGN_HASH);
	psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_ANY_HASH));
	psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
	psa_set_key_bits(&attr, 256);

	status = mbedtls_pk_import_into_psa(&tls->priv_key, &attr,
						    &tls->signing_key_id);

	psa_reset_key_attributes(&attr);

	if (status != PSA_SUCCESS) {
		NET_DBG("Failed to import signing key: %d", status);
		mbedtls_pk_free(&tls->priv_key);
		mbedtls_pk_init(&tls->priv_key);
		return -EIO;
	}

	NET_DBG("Signing key imported successfully, key_id=%u",
		tls->signing_key_id);
#endif /* MBEDTLS_PK_PARSE_C */

	return 0;
#endif /* MBEDTLS_X509_CRT_PARSE_C */

	return -ENOTSUP;
}

static int tls_set_psk(struct quic_tls_context *tls,
		       struct tls_credential *psk,
		       struct tls_credential *psk_id)
{
#if defined(MBEDTLS_SSL_HANDSHAKE_WITH_PSK_ENABLED)
	if (tls->psk_configured) {
		return -EALREADY;
	}

	tls->psk = psk->buf;
	tls->psk_len = psk->len;
	tls->psk_identity = psk_id->buf;
	tls->psk_identity_len = psk_id->len;
	tls->psk_configured = true;
	tls->psk_is_resumption = false;

	return 0;
#else
	return -ENOTSUP;
#endif /* MBEDTLS_SSL_HANDSHAKE_WITH_PSK_ENABLED */
}

static int tls_set_credential(struct quic_tls_context *tls,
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

	case TLS_CREDENTIAL_PSK:
	{
		struct tls_credential *psk_id =
			credential_get(cred->tag, TLS_CREDENTIAL_PSK_ID);
		if (!psk_id) {
			return -ENOENT;
		}

		return tls_set_psk(tls, cred, psk_id);
	}

	case TLS_CREDENTIAL_PSK_ID:
		/* Ignore PSK ID, it will be used together with PSK */
		break;

	default:
		return -EINVAL;
	}

	return 0;
}

static int quic_tls_mbedtls_set_credentials(struct quic_tls_context *tls)
{
	struct tls_credential *cred;
	sec_tag_t tag;
	int i, err = 0;
	bool tag_found, ca_cert_present = false;

	credentials_lock();

	for (i = 0; i < tls->options.sec_tag_list.sec_tag_count; i++) {
		tag = tls->options.sec_tag_list.sec_tags[i];
		cred = NULL;
		tag_found = false;

		while ((cred = credential_next_get(tag, cred)) != NULL) {
			tag_found = true;

			err = tls_set_credential(tls, cred);
			if (err != 0) {
				NET_DBG("Failed to set credential of type %d on tag %d (%d)",
					cred->type, tag, err);
				goto exit;
			}

			if (cred->type == TLS_CREDENTIAL_CA_CERTIFICATE) {
				ca_cert_present = true;
			}
		}

		if (!tag_found) {
			NET_DBG("No credentials found for sec tag %d", tag);
			err = -ENOENT;
			goto exit;
		}
	}

exit:
	credentials_unlock();

	if (err == 0) {
		if (ca_cert_present) {
			tls_set_ca_chain(tls);
		}
	}

	return err;
}

static int tls_check_cert(struct tls_credential *cert)
{
#if defined(MBEDTLS_X509_CRT_PARSE_C)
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
		char errbuf[128];

#if defined(CONFIG_MBEDTLS_DEBUG)
		mbedtls_strerror(err, errbuf, sizeof(errbuf));
#else
		snprintf(errbuf, sizeof(errbuf), "<error string unavailable>");
#endif

		NET_DBG("Failed to parse %s on tag %d, err: -0x%x (%s)",
			"certificate", cert->tag, -err, errbuf);
		return -EINVAL;
	}

	mbedtls_x509_crt_free(&cert_ctx);

	return err;
#else
	NET_WARN("TLS with certificates disabled. "
		 "Reconfigure mbed TLS to support certificate based key exchange.");

	return -ENOTSUP;
#endif /* MBEDTLS_X509_CRT_PARSE_C */
}

static int tls_check_priv_key(struct tls_credential *priv_key)
{
#if defined(MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_pk_context key_ctx;
	int err;

	mbedtls_pk_init(&key_ctx);

	err = mbedtls_pk_parse_key(&key_ctx, priv_key->buf,
				   priv_key->len, NULL, 0);
	if (err != 0) {
		char errbuf[128];

#if defined(CONFIG_MBEDTLS_DEBUG)
		mbedtls_strerror(err, errbuf, sizeof(errbuf));
#else
		snprintf(errbuf, sizeof(errbuf), "<error string unavailable>");
#endif

		NET_DBG("Failed to parse %s on tag %d, err: -0x%x (%s)",
			"private key", priv_key->tag, -err, errbuf);
		err = -EINVAL;
	}

	mbedtls_pk_free(&key_ctx);

	return err;
#else
	NET_WARN("TLS with certificates disabled. "
		 "Reconfigure mbed TLS to support certificate based key exchange.");

	return -ENOTSUP;
#endif /* MBEDTLS_X509_CRT_PARSE_C */
}

static int tls_check_psk(struct tls_credential *psk)
{
#if defined(MBEDTLS_SSL_HANDSHAKE_WITH_PSK_ENABLED)
	struct tls_credential *psk_id;

	psk_id = credential_get(psk->tag, TLS_CREDENTIAL_PSK_ID);
	if (psk_id == NULL) {
		NET_ERR("No matching PSK ID found for tag %d", psk->tag);
		return -EINVAL;
	}

	if (psk->len == 0 || psk_id->len == 0) {
		NET_ERR("PSK or PSK ID empty on tag %d", psk->tag);
		return -EINVAL;
	}

	return 0;
#else
	NET_WARN("TLS with PSK disabled. "
		 "Reconfigure mbed TLS to support PSK based key exchange.");

	return -ENOTSUP;
#endif
}

static int tls_check_credentials(const sec_tag_t *sec_tags, int sec_tag_count)
{
	int err = 0;

	credentials_lock();

	for (int i = 0; i < sec_tag_count; i++) {
		sec_tag_t tag = sec_tags[i];
		struct tls_credential *cred = NULL;
		bool tag_found = false;

		while ((cred = credential_next_get(tag, cred)) != NULL) {
			tag_found = true;

			switch (cred->type) {
			case TLS_CREDENTIAL_CA_CERTIFICATE:
				__fallthrough;
			case TLS_CREDENTIAL_PUBLIC_CERTIFICATE:
				err = tls_check_cert(cred);
				if (err != 0) {
					NET_DBG("Cannot validate certificate on tag %d", tag);
					goto exit;
				}

				break;
			case TLS_CREDENTIAL_PRIVATE_KEY:
				err = tls_check_priv_key(cred);
				if (err != 0) {
					NET_DBG("Cannot validate private key on tag %d", tag);
					goto exit;
				}

				break;
			case TLS_CREDENTIAL_PSK:
				err = tls_check_psk(cred);
				if (err != 0) {
					NET_DBG("Cannot validate psk on tag %d", tag);
					goto exit;
				}

				break;
			case TLS_CREDENTIAL_PSK_ID:
				/* Ignore PSK ID, it will be verified together with PSK */
				break;
			default:
				return -EINVAL;
			}
		}

		/* If no credential is found with such a tag, report an error. */
		if (!tag_found) {
			NET_DBG("No TLS credential found with tag %d", tag);
			err = -ENOENT;
			goto exit;
		}
	}

exit:
	credentials_unlock();

	return err;
}

static int tls_opt_sec_tag_list_set(struct quic_tls_context *context,
				    const void *optval, net_socklen_t optlen)
{
	int sec_tag_cnt;
	int ret;

	if (optval == NULL) {
		return -EINVAL;
	}

	if (optlen % sizeof(sec_tag_t) != 0) {
		return -EINVAL;
	}

	sec_tag_cnt = optlen / sizeof(sec_tag_t);
	if (sec_tag_cnt > ARRAY_SIZE(context->options.sec_tag_list.sec_tags)) {
		return -EINVAL;
	}

	ret = tls_check_credentials((const sec_tag_t *)optval, sec_tag_cnt);
	if (ret < 0) {
		NET_DBG("Invalid credentials in sec_tag_list (%d)", ret);
		return ret;
	}

	memcpy(context->options.sec_tag_list.sec_tags, optval, optlen);
	context->options.sec_tag_list.sec_tag_count = sec_tag_cnt;

	NET_DBG("Configured %d sec tags to TLS context %p", sec_tag_cnt, context);

	if (context->is_initialized) {
#if defined(MBEDTLS_X509_CRT_PARSE_C)
		if (context->signing_key_id != 0) {
			psa_destroy_key(context->signing_key_id);
			context->signing_key_id = 0;
		}

		context->ca_cert = false;
		context->my_cert = NULL;
		context->my_cert_len = 0;

		mbedtls_x509_crt_free(&context->ca_chain);
		mbedtls_x509_crt_free(&context->own_cert);
		mbedtls_pk_free(&context->priv_key);

		mbedtls_x509_crt_init(&context->ca_chain);
		mbedtls_x509_crt_init(&context->own_cert);
		mbedtls_pk_init(&context->priv_key);
#endif

		ret = quic_tls_mbedtls_set_credentials(context);
		if (ret != 0) {
			NET_DBG("Cannot refresh credentials (%d)", ret);
			return ret;
		}
	}

	return 0;
}

static int tls_opt_hostname_set(struct quic_tls_context *context,
				const void *optval, net_socklen_t optlen)
{
	if (context == NULL) {
		return -EINVAL;
	}

	/* Clearing the hostname (NULL / zero length) disables SNI. */
	if (optval == NULL || optlen == 0) {
		context->options.hostname[0] = '\0';
		return 0;
	}

	/* optlen counts the hostname bytes (not NUL-terminated by the caller). */
	if (optlen >= sizeof(context->options.hostname)) {
		return -EINVAL;
	}

	memcpy(context->options.hostname, optval, optlen);
	context->options.hostname[optlen] = '\0';

	return 0;
}

static int tls_opt_ciphersuite_list_set(struct quic_tls_context *context,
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

	return 0;
}

static int tls_opt_alpn_list_set(struct quic_tls_context *context,
				 const void *optval, net_socklen_t optlen)
{
	int alpn_cnt;

	if (ALPN_MAX_PROTOCOLS == 0) {
		return -EINVAL;
	}

	if (optval == NULL) {
		return -EINVAL;
	}

	if (optlen % sizeof(const char *) != 0) {
		return -EINVAL;
	}

	alpn_cnt = optlen / sizeof(const char *);

	/* alpn list must be NULL terminated, so leave room for the terminator. */
	if (alpn_cnt + 1 > ARRAY_SIZE(context->options.alpn_list)) {
		return -EINVAL;
	}

	/* NOTE: this relies to the fact that the ALPN list points to const
	 * strings and not to other variables. So this is ok
	 *   const char *alpn_list[] = {"h3", "hq-29", NULL};
	 * but this is not
	 *   const char *alpn_list[] = {http3, other_var, NULL};
	 */
	memcpy(context->options.alpn_list, optval, optlen);
	context->options.alpn_list[alpn_cnt] = NULL;

	if (IS_ENABLED(CONFIG_QUIC_LOG_LEVEL_DBG)) {
		struct quic_endpoint *ep = CONTAINER_OF(context,
							struct quic_endpoint,
							crypto.tls);
		struct quic_context *quic_ctx = quic_find_context(ep);

		NET_DBG("[TLS:%p] Configured ALPN list:", quic_ctx);

		for (int i = 0; i < alpn_cnt; i++) {
			if (context->options.alpn_list[i] == NULL) {
				break;
			}

			NET_DBG("    ALPN[%d]: %s", i, context->options.alpn_list[i]);
		}
	}

	return 0;
}

static int tls_opt_peer_verify_set(struct quic_tls_context *context,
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

static int tls_opt_cert_nocopy_set(struct quic_tls_context *context,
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

#if defined(CONFIG_QUIC_TLS_CERT_VERIFY_CALLBACK)
static int tls_opt_cert_verify_callback_set(struct quic_tls_context *context,
					    const void *optval,
					    net_socklen_t optlen)
{
	struct tls_cert_verify_cb *cert_verify;

	if (!optval) {
		return -EINVAL;
	}

	if (optlen != sizeof(struct tls_cert_verify_cb)) {
		return -EINVAL;
	}

	cert_verify = (struct tls_cert_verify_cb *)optval;
	if (cert_verify->cb == NULL) {
		return -EINVAL;
	}

	context->options.cert_verify = *cert_verify;

	return 0;
}
#else /* CONFIG_QUIC_TLS_CERT_VERIFY_CALLBACK */
static int tls_opt_cert_verify_callback_set(struct quic_tls_context *context,
					    const void *optval,
					    net_socklen_t optlen)
{
	NET_WARN("TLS_CERT_VERIFY_CALLBACK option requires "
		 "CONFIG_QUIC_TLS_CERT_VERIFY_CALLBACK enabled");

	return -ENOPROTOOPT;
}
#endif /* CONFIG_QUIC_TLS_CERT_VERIFY_CALLBACK */

/**
 * Initialize a TLS context (embedded in endpoint, no allocation needed)
 */
static void quic_tls_context_init(struct quic_tls_context *tls)
{
	tls->options.verify_level = -1;
	tls->ks.key_exchange_group = MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1;

	k_sem_init(&tls->tls_established, 0, 1);

#if defined(MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_x509_crt_init(&tls->ca_chain);
	mbedtls_x509_crt_init(&tls->own_cert);
	mbedtls_pk_init(&tls->priv_key);
#endif

	NET_DBG("Initialized TLS context %p", tls);
}

/* Clone TLS context settings from source to target (both embedded). */
static int quic_tls_clone(struct quic_tls_context *target_tls,
			  struct quic_tls_context *source_tls)
{
	if (source_tls == NULL || target_tls == NULL) {
		return -EINVAL;
	}

	/* Clear target and copy settings from source */
	memset(target_tls, 0, sizeof(*target_tls));

	target_tls->tls_version = source_tls->tls_version;
	target_tls->type = source_tls->type;
	target_tls->issue_session_tickets = source_tls->issue_session_tickets;
	target_tls->max_early_data_size = source_tls->max_early_data_size;

	memcpy(&target_tls->options, &source_tls->options,
	       sizeof(target_tls->options));

	memcpy(target_tls->cert_chain_tags, source_tls->cert_chain_tags,
	       sizeof(target_tls->cert_chain_tags));
	target_tls->cert_chain_count = source_tls->cert_chain_count;

	return 0;
}

static int quic_tls_init(struct quic_tls_context *tls, bool is_server)
{
	int ret;

	ret = quic_tls_mbedtls_set_credentials(tls);
	if (ret != 0) {
		NET_DBG("Cannot set credentials (%d)", ret);
		goto out;
	}

#if defined(MBEDTLS_X509_CRT_PARSE_C)
	/* Parse intermediate certificates from cert_chain_tags into the
	 * own_cert mbedtls chain so build_certificate() includes them.
	 */
	if (tls->cert_chain_count > 0) {
		credentials_lock();

		for (size_t i = 0; i < tls->cert_chain_count; i++) {
			struct tls_credential *cred;

			cred = credential_get(tls->cert_chain_tags[i],
					      TLS_CREDENTIAL_CA_CERTIFICATE);
			if (cred == NULL) {
				cred = credential_get(tls->cert_chain_tags[i],
						      TLS_CREDENTIAL_PUBLIC_CERTIFICATE);
			}

			if (cred == NULL || cred->buf == NULL || cred->len == 0) {
				NET_DBG("No certificate for chain tag %d",
					tls->cert_chain_tags[i]);
				credentials_unlock();
				ret = -ENOENT;
				goto out;
			}

			ret = mbedtls_x509_crt_parse(&tls->own_cert,
						     cred->buf, cred->len);
			if (ret != 0) {
				NET_DBG("Failed to parse chain cert tag %d: "
					"-0x%04x", tls->cert_chain_tags[i],
					-ret);
				credentials_unlock();
				ret = -EINVAL;
				goto out;
			}

			NET_DBG("Added intermediate cert tag %d to chain",
				tls->cert_chain_tags[i]);
		}

		credentials_unlock();
	}
#endif /* MBEDTLS_X509_CRT_PARSE_C */

	NET_DBG("[EP:%p/%d] TLS credentials set", tls->ep, quic_get_by_ep(tls->ep));

	tls->is_initialized = true;
	tls->state = is_server ? QUIC_TLS_STATE_WAIT_CLIENT_HELLO :
				 QUIC_TLS_STATE_INITIAL;

out:
	return ret;
}

static void quic_tls_cleanup(struct quic_tls_context *tls)
{
	if (tls == NULL) {
		return;
	}

	if (tls->is_initialized) {
		quic_tls_free(tls);
	}

#if defined(MBEDTLS_X509_CRT_PARSE_C)
	mbedtls_x509_crt_free(&tls->ca_chain);
	mbedtls_x509_crt_free(&tls->own_cert);
	mbedtls_pk_free(&tls->priv_key);
#endif

	NET_DBG("[EP:%p/%d] TLS %p context cleaned up",
		tls->ep, quic_get_by_ep(tls->ep), tls);

	tls->is_initialized = false;
}

static struct quic_tls_context *tls_init(struct quic_endpoint *ep)
{
	struct quic_tls_context *tls = &ep->crypto.tls;

	memset(&ep->crypto.initial, 0, sizeof(ep->crypto.initial));
	memset(&ep->crypto.early, 0, sizeof(ep->crypto.early));

	/* Clear and initialize the embedded TLS context */
	memset(tls, 0, sizeof(*tls));
	quic_tls_context_init(tls);

	NET_DBG("[EP:%p/%d] Initialized TLS %p", ep, quic_get_by_ep(ep), tls);

	tls->ep = ep;

	quic_tls_set_callbacks(tls,
			       quic_tls_secret_callback,
			       quic_tls_send_callback,
			       ep);

	return tls;
}
