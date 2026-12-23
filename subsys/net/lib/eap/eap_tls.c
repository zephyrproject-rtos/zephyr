/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * EAP-TLS method after RFC 5216, limited to TLS 1.2.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/logging/log.h>
#include <zephyr/net/eap_peer.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <mbedtls/pk.h>
#include <mbedtls/platform.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#if defined(CONFIG_MBEDTLS_DEBUG)
#include <zephyr_mbedtls_priv.h>
#endif

#include "tls_internal.h"

LOG_MODULE_DECLARE(net_eap_peer, CONFIG_EAP_PEER_LOG_LEVEL);

/* Flags octet at the start of the Type-Data */
#define EAP_TLS_FLAG_LENGTH BIT(7)
#define EAP_TLS_FLAG_MORE   BIT(6)
#define EAP_TLS_FLAG_START  BIT(5)

#define EAP_TLS_FLAGS_LEN   1U
#define EAP_TLS_MSG_LEN_LEN 4U

struct eap_tls {
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	mbedtls_x509_crt ca_chain;
	mbedtls_x509_crt own_cert;
	mbedtls_pk_context priv_key;
	/* TLS data of the request in process that the handshake has not read yet */
	const uint8_t *rx;
	size_t rx_len;
	/* TLS data the handshake produced and how much of it was sent. The first fragment
	 * of a response tells the length of all of it, so it is collected before any of
	 * it is sent.
	 */
	uint8_t *tx_buf;
	size_t tx_size;
	size_t tx_len;
	size_t tx_sent;
	bool started;
	bool handshake_done;
	bool failed;
};

static void eap_tls_tx_free(struct eap_tls *tls)
{
	mbedtls_free(tls->tx_buf);

	tls->tx_buf = NULL;
	tls->tx_size = 0U;
	tls->tx_len = 0U;
	tls->tx_sent = 0U;
}

static int eap_tls_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
	struct eap_tls *tls = ctx;
	size_t count = MIN(len, tls->rx_len);

	if (count == 0U) {
		return MBEDTLS_ERR_SSL_WANT_READ;
	}

	memcpy(buf, tls->rx, count);
	tls->rx += count;
	tls->rx_len -= count;

	return (int)count;
}

static int eap_tls_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
	struct eap_tls *tls = ctx;

	if (len > tls->tx_size - tls->tx_len) {
		size_t size = tls->tx_len + len;
		uint8_t *tx_buf = mbedtls_calloc(1, size);

		if (tx_buf == NULL) {
			LOG_ERR("No memory for %zu octets of TLS messages", size);
			return MBEDTLS_ERR_SSL_ALLOC_FAILED;
		}

		if (tls->tx_len > 0U) {
			memcpy(tx_buf, tls->tx_buf, tls->tx_len);
		}

		mbedtls_free(tls->tx_buf);
		tls->tx_buf = tx_buf;
		tls->tx_size = size;
	}

	memcpy(&tls->tx_buf[tls->tx_len], buf, len);
	tls->tx_len += len;

	return (int)len;
}

static int crt_add(mbedtls_x509_crt *chain, const struct tls_credential *cred)
{
	/* The certificate is copied, the credential may be deleted during the handshake */
	int ret = mbedtls_x509_crt_parse(chain, cred->buf, cred->len);

	if (ret != 0) {
		LOG_ERR("Failed to parse the certificate of tag %d (-0x%04x)", cred->tag, -ret);
		return -EINVAL;
	}

	return 0;
}

static int priv_key_set(struct eap_tls *tls, const struct tls_credential *cred)
{
	if (mbedtls_pk_parse_key(&tls->priv_key, cred->buf, cred->len, NULL, 0) != 0) {
		LOG_ERR("Failed to parse the key of tag %d", cred->tag);
		return -EINVAL;
	}

	return 0;
}

static int priv_key_psa_set(struct eap_tls *tls, const struct tls_credential *cred)
{
	psa_key_id_t key_id;

	if (cred->len != sizeof(key_id)) {
		LOG_ERR("Invalid PSA key identifier in tag %d", cred->tag);
		return -EINVAL;
	}

	memcpy(&key_id, cred->buf, sizeof(key_id));

	/* The key stays in PSA, the handshake only refers to it for the signature */
	if (mbedtls_pk_wrap_psa(&tls->priv_key, mbedtls_svc_key_id_make(0, key_id)) != 0) {
		LOG_ERR("PSA key 0x%x of tag %d is not usable", key_id, cred->tag);
		return -EINVAL;
	}

	return 0;
}

static int credentials_set(struct eap_tls *tls, const struct net_eap_peer_config *cfg)
{
	bool ca_cert = false;
	bool own_cert = false;
	bool priv_key = false;
	int ret = 0;

	credentials_lock();

	for (size_t i = 0; i < cfg->sec_tag_count; i++) {
		sec_tag_t tag = cfg->sec_tags[i];

		for (struct tls_credential *cred = credential_next_get(tag, NULL); cred != NULL;
		     cred = credential_next_get(tag, cred)) {
			switch (cred->type) {
			case TLS_CREDENTIAL_CA_CERTIFICATE:
				ret = crt_add(&tls->ca_chain, cred);
				ca_cert = true;
				break;
			case TLS_CREDENTIAL_PUBLIC_CERTIFICATE:
				ret = crt_add(&tls->own_cert, cred);
				own_cert = true;
				break;
			case TLS_CREDENTIAL_PRIVATE_KEY:
			case TLS_CREDENTIAL_PRIVATE_KEY_PSA:
				if (priv_key) {
					LOG_ERR("More than one private key, in tag %d", tag);
					ret = -EINVAL;
				} else if (cred->type == TLS_CREDENTIAL_PRIVATE_KEY) {
					ret = priv_key_set(tls, cred);
				} else {
					ret = priv_key_psa_set(tls, cred);
				}
				priv_key = true;
				break;
			default:
				/* Not used by the method */
				break;
			}

			if (ret != 0) {
				goto unlock;
			}
		}
	}

unlock:
	credentials_unlock();

	/* What was added before a failure is released with the session */
	if (ret != 0) {
		return ret;
	}

	if (!ca_cert) {
		LOG_ERR("No CA certificate to verify the authentication server with");
		return -ENOENT;
	}

	if (own_cert != priv_key) {
		LOG_ERR("Certificate and private key have to be configured together");
		return -ENOENT;
	}

	mbedtls_ssl_conf_ca_chain(&tls->conf, &tls->ca_chain, NULL);

	if (own_cert &&
	    mbedtls_ssl_conf_own_cert(&tls->conf, &tls->own_cert, &tls->priv_key) != 0) {
		return -ENOMEM;
	}

	return 0;
}

#if defined(MBEDTLS_SSL_MAX_FRAGMENT_LENGTH)
/* The largest record length that can be negotiated for the record buffers, if they are
 * smaller than the records a server sends by default.
 */
static unsigned char eap_tls_mfl_code(void)
{
	size_t len = MIN(MBEDTLS_SSL_IN_CONTENT_LEN, MBEDTLS_SSL_OUT_CONTENT_LEN);

	if (len >= 16384U || len < 512U) {
		return MBEDTLS_SSL_MAX_FRAG_LEN_NONE;
	} else if (len >= 4096U) {
		return MBEDTLS_SSL_MAX_FRAG_LEN_4096;
	} else if (len >= 2048U) {
		return MBEDTLS_SSL_MAX_FRAG_LEN_2048;
	} else if (len >= 1024U) {
		return MBEDTLS_SSL_MAX_FRAG_LEN_1024;
	} else {
		return MBEDTLS_SSL_MAX_FRAG_LEN_512;
	}
}
#endif /* MBEDTLS_SSL_MAX_FRAGMENT_LENGTH */

static void eap_tls_free(struct eap_tls *tls)
{
	mbedtls_ssl_free(&tls->ssl);
	mbedtls_ssl_config_free(&tls->conf);
	mbedtls_x509_crt_free(&tls->ca_chain);
	mbedtls_x509_crt_free(&tls->own_cert);
	mbedtls_pk_free(&tls->priv_key);
	eap_tls_tx_free(tls);

	mbedtls_free(tls);
}

static int eap_tls_init(struct net_eap_peer *peer, void **data)
{
	struct eap_tls *tls;
	int ret;

	/* A session only lives for the time of an authentication */
	tls = mbedtls_calloc(1, sizeof(*tls));
	if (tls == NULL) {
		LOG_ERR("No memory for an EAP-TLS session");
		return -ENOMEM;
	}

	mbedtls_ssl_init(&tls->ssl);
	mbedtls_ssl_config_init(&tls->conf);
	mbedtls_x509_crt_init(&tls->ca_chain);
	mbedtls_x509_crt_init(&tls->own_cert);
	mbedtls_pk_init(&tls->priv_key);

	if (mbedtls_ssl_config_defaults(&tls->conf, MBEDTLS_SSL_IS_CLIENT,
					MBEDTLS_SSL_TRANSPORT_STREAM,
					MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
		ret = -ENOMEM;
		goto error;
	}

	/* The peer only goes on when the certificate of the server was verified */
	mbedtls_ssl_conf_authmode(&tls->conf, MBEDTLS_SSL_VERIFY_REQUIRED);

	/* TLS 1.3 changes the end of the EAP-TLS exchange (RFC 9190) */
	mbedtls_ssl_conf_max_tls_version(&tls->conf, MBEDTLS_SSL_VERSION_TLS1_2);

#if defined(MBEDTLS_SSL_MAX_FRAGMENT_LENGTH)
	/* The server is free to send records that exceed the input buffer otherwise */
	if (mbedtls_ssl_conf_max_frag_len(&tls->conf, eap_tls_mfl_code()) != 0) {
		ret = -EINVAL;
		goto error;
	}
#endif

#if defined(CONFIG_MBEDTLS_DEBUG)
	mbedtls_ssl_conf_dbg(&tls->conf, zephyr_mbedtls_debug, NULL);
#endif

	ret = credentials_set(tls, peer->cfg);
	if (ret != 0) {
		goto error;
	}

	if (mbedtls_ssl_setup(&tls->ssl, &tls->conf) != 0 ||
	    mbedtls_ssl_set_hostname(&tls->ssl, peer->cfg->server_name) != 0) {
		ret = -ENOMEM;
		goto error;
	}

	mbedtls_ssl_set_bio(&tls->ssl, tls, eap_tls_bio_send, eap_tls_bio_recv, NULL);

	*data = tls;

	return 0;

error:
	eap_tls_free(tls);

	return ret;
}

static void eap_tls_deinit(struct net_eap_peer *peer, void *data)
{
	ARG_UNUSED(peer);

	eap_tls_free(data);
}

/* Run the handshake on the TLS data of a request. */
static void eap_tls_handshake(struct eap_tls *tls, const uint8_t *data, size_t len)
{
	int ret;

	if (tls->handshake_done) {
		/* Nothing is expected from the server any more */
		return;
	}

	tls->rx = data;
	tls->rx_len = len;

	ret = mbedtls_ssl_handshake(&tls->ssl);

	tls->rx = NULL;
	tls->rx_len = 0U;

	if (ret == 0) {
		LOG_DBG("Handshake complete, %s", mbedtls_ssl_get_ciphersuite(&tls->ssl));
		tls->handshake_done = true;
	} else if (ret != MBEDTLS_ERR_SSL_WANT_READ) {
		LOG_ERR("Handshake failed (-0x%04x), certificate verification flags 0x%x", -ret,
			(unsigned int)mbedtls_ssl_get_verify_result(&tls->ssl));
		tls->failed = true;
	} else {
		/* The server has more to send */
	}
}

/* Write the next fragment of the pending TLS data, or an acknowledgment without data.
 * Returns the length of the Type-Data.
 */
static size_t eap_tls_response(struct eap_tls *tls, uint8_t *resp, size_t resp_size)
{
	size_t max_len = MIN(resp_size, CONFIG_EAP_PEER_TLS_FRAGMENT_SIZE - NET_EAP_TYPE_HDR_LEN);
	size_t remaining = tls->tx_len - tls->tx_sent;
	size_t count = remaining;
	size_t len = 0U;
	uint8_t flags = 0U;

	if (EAP_TLS_FLAGS_LEN + remaining > max_len) {
		flags |= EAP_TLS_FLAG_MORE;
		count = max_len - EAP_TLS_FLAGS_LEN;

		if (tls->tx_sent == 0U) {
			flags |= EAP_TLS_FLAG_LENGTH;
			count -= EAP_TLS_MSG_LEN_LEN;
		}
	}

	resp[len] = flags;
	len += EAP_TLS_FLAGS_LEN;

	if ((flags & EAP_TLS_FLAG_LENGTH) != 0U) {
		sys_put_be32(tls->tx_len, &resp[len]);
		len += EAP_TLS_MSG_LEN_LEN;
	}

	if (count > 0U) {
		memcpy(&resp[len], &tls->tx_buf[tls->tx_sent], count);
		len += count;
		tls->tx_sent += count;
	}

	if (tls->tx_sent == tls->tx_len) {
		eap_tls_tx_free(tls);
	}

	return len;
}

static void eap_tls_process(struct net_eap_peer *peer, void *data, const uint8_t *req, size_t len,
			    uint8_t *resp, size_t resp_size,
			    struct net_eap_peer_method_result *result)
{
	struct eap_tls *tls = data;
	uint8_t flags;

	ARG_UNUSED(peer);

	if (len < EAP_TLS_FLAGS_LEN || resp_size <= EAP_TLS_FLAGS_LEN + EAP_TLS_MSG_LEN_LEN) {
		result->ignore = true;
		return;
	}

	flags = req[0];
	req += EAP_TLS_FLAGS_LEN;
	len -= EAP_TLS_FLAGS_LEN;

	if ((flags & EAP_TLS_FLAG_LENGTH) != 0U) {
		/* The total length is of no use, the handshake reads the data as it comes */
		if (len < EAP_TLS_MSG_LEN_LEN) {
			result->ignore = true;
			return;
		}

		req += EAP_TLS_MSG_LEN_LEN;
		len -= EAP_TLS_MSG_LEN_LEN;
	}

	/* The exchange starts with one Start request. While a response is being sent in
	 * fragments, the server only acknowledges.
	 */
	if (((flags & EAP_TLS_FLAG_START) != 0U) == tls->started ||
	    (tls->tx_sent > 0U && len > 0U)) {
		result->ignore = true;
		return;
	}

	tls->started = true;

	if (!tls->failed && tls->tx_sent == 0U) {
		eap_tls_handshake(tls, req, len);

		if (tls->failed && tls->tx_len == 0U) {
			/* No alert to send. The server that sent one waits for a response
			 * without data before it ends the conversation with a Failure.
			 */
			resp[0] = 0U;
			result->resp_len = EAP_TLS_FLAGS_LEN;
			result->state = NET_EAP_PEER_METHOD_DONE;
			result->decision = NET_EAP_PEER_DECISION_FAIL;
			return;
		}
	}

	if ((flags & EAP_TLS_FLAG_MORE) != 0U) {
		/* Acknowledge the fragment, the pending TLS data is sent after the last one */
		resp[0] = 0U;
		result->resp_len = EAP_TLS_FLAGS_LEN;
	} else {
		result->resp_len = eap_tls_response(tls, resp, resp_size);
	}

	if (tls->failed) {
		result->state = NET_EAP_PEER_METHOD_DONE;
		result->decision = NET_EAP_PEER_DECISION_FAIL;
	} else if (tls->handshake_done && tls->tx_len == 0U) {
		/* The server still decides whether it admits the peer it authenticated */
		result->state = NET_EAP_PEER_METHOD_DONE;
		result->decision = NET_EAP_PEER_DECISION_COND_SUCC;
	} else {
		/* The server may end the handshake with an EAP Failure at any point */
		result->state = NET_EAP_PEER_METHOD_MAY_CONT;
		result->decision = NET_EAP_PEER_DECISION_FAIL;
	}
}

NET_EAP_PEER_METHOD_DEFINE(eap_tls, NET_EAP_TYPE_TLS, eap_tls_init, eap_tls_deinit,
			   eap_tls_process);
