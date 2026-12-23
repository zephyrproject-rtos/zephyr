/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Runs the EAP-TLS method of the EAP peer against an EAP-TLS server made of an Mbed TLS
 * server and the fragmentation of RFC 5216.
 */

#include <string.h>

#include <zephyr/net/eap_peer.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#include "test_credentials.h"

#define FLAG_LENGTH BIT(7)
#define FLAG_MORE   BIT(6)
#define FLAG_START  BIT(5)

#define TAG_CA       1
#define TAG_PEER     2
#define TAG_OTHER_CA 3
#define TAG_PEER_PSA 4

#define SERVER_NAME "radius.example.com"

#define PKT_BUF_SIZE    1500U
#define SERVER_BUF_SIZE 4096U
#define MAX_ROUNDS      64U

struct eap_server {
	mbedtls_ssl_context ssl;
	mbedtls_ssl_config conf;
	mbedtls_x509_crt ca_chain;
	mbedtls_x509_crt cert;
	mbedtls_pk_context key;
	const uint8_t *rx;
	size_t rx_len;
	size_t tx_len;
	size_t tx_sent;
	/* Maximum length of the requests */
	size_t fragment_size;
	bool handshake_done;
	bool failed;
	/* Send a Failure after a handshake that succeeded */
	bool reject;
	uint8_t id;
	uint8_t tx_buf[SERVER_BUF_SIZE];
};

struct eap_tls_fixture {
	struct net_eap_peer peer;
	size_t resp_size;
	size_t resp_len;
	struct eap_server server;
	/* Fragments of the longest response the peer sent, and what they add up to */
	unsigned int peer_fragments;
	size_t peer_msg_len;
	size_t peer_msg_received;
	/* Whether the peer answered the alert of the server with a response without data */
	bool alert_acked;
	uint8_t resp_data[PKT_BUF_SIZE];
	uint8_t req[PKT_BUF_SIZE];
};

static int server_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
	struct eap_server *server = ctx;
	size_t count = MIN(len, server->rx_len);

	if (count == 0U) {
		return MBEDTLS_ERR_SSL_WANT_READ;
	}

	memcpy(buf, server->rx, count);
	server->rx += count;
	server->rx_len -= count;

	return (int)count;
}

static int server_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
	struct eap_server *server = ctx;

	zassert_true(len <= sizeof(server->tx_buf) - server->tx_len, "Server buffer too small");

	memcpy(&server->tx_buf[server->tx_len], buf, len);
	server->tx_len += len;

	return (int)len;
}

static void server_init(struct eap_server *server, const char *client_ca, size_t client_ca_len,
			size_t fragment_size)
{
	memset(server, 0, sizeof(*server));
	server->fragment_size = fragment_size;

	mbedtls_ssl_init(&server->ssl);
	mbedtls_ssl_config_init(&server->conf);
	mbedtls_x509_crt_init(&server->ca_chain);
	mbedtls_x509_crt_init(&server->cert);
	mbedtls_pk_init(&server->key);

	zassert_ok(mbedtls_ssl_config_defaults(&server->conf, MBEDTLS_SSL_IS_SERVER,
					       MBEDTLS_SSL_TRANSPORT_STREAM,
					       MBEDTLS_SSL_PRESET_DEFAULT));
	zassert_ok(mbedtls_x509_crt_parse(&server->ca_chain, client_ca, client_ca_len));
	zassert_ok(
		mbedtls_x509_crt_parse(&server->cert, test_server_cert, sizeof(test_server_cert)));
	zassert_ok(mbedtls_pk_parse_key(&server->key, test_server_key, sizeof(test_server_key),
					NULL, 0));

	mbedtls_ssl_conf_authmode(&server->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
	mbedtls_ssl_conf_ca_chain(&server->conf, &server->ca_chain, NULL);
	zassert_ok(mbedtls_ssl_conf_own_cert(&server->conf, &server->cert, &server->key));

	zassert_ok(mbedtls_ssl_setup(&server->ssl, &server->conf));
	mbedtls_ssl_set_bio(&server->ssl, server, server_bio_send, server_bio_recv, NULL);
}

static void server_free(struct eap_server *server)
{
	mbedtls_ssl_free(&server->ssl);
	mbedtls_ssl_config_free(&server->conf);
	mbedtls_x509_crt_free(&server->ca_chain);
	mbedtls_x509_crt_free(&server->cert);
	mbedtls_pk_free(&server->key);
}

static size_t outcome_build(struct eap_server *server, uint8_t *pkt, enum net_eap_code code)
{
	pkt[0] = code;
	pkt[1] = server->id;
	sys_put_be16(NET_EAP_HDR_LEN, &pkt[2]);

	return NET_EAP_HDR_LEN;
}

/* Build the next EAP-TLS request, with a fragment of the pending TLS data if there is any. */
static size_t request_build(struct eap_server *server, uint8_t *pkt, uint8_t flags)
{
	size_t max_len = server->fragment_size - NET_EAP_TYPE_HDR_LEN - 1U;
	size_t remaining = server->tx_len - server->tx_sent;
	size_t count = remaining;
	size_t pos = NET_EAP_TYPE_HDR_LEN + 1U;

	if (remaining > max_len) {
		flags |= FLAG_MORE;
		count = max_len;

		if (server->tx_sent == 0U) {
			flags |= FLAG_LENGTH;
			count -= sizeof(uint32_t);
		}
	}

	if ((flags & FLAG_LENGTH) != 0U) {
		sys_put_be32(server->tx_len, &pkt[pos]);
		pos += sizeof(uint32_t);
	}

	memcpy(&pkt[pos], &server->tx_buf[server->tx_sent], count);
	pos += count;

	server->tx_sent += count;
	if (server->tx_sent == server->tx_len) {
		server->tx_len = 0U;
		server->tx_sent = 0U;
	}

	server->id++;

	pkt[0] = NET_EAP_CODE_REQUEST;
	pkt[1] = server->id;
	sys_put_be16(pos, &pkt[2]);
	pkt[4] = NET_EAP_TYPE_TLS;
	pkt[5] = flags;

	return pos;
}

/* Process an EAP-TLS response and build the packet the server sends next. */
static size_t server_step(struct eap_tls_fixture *fixture, uint8_t *pkt)
{
	struct eap_server *server = &fixture->server;
	const uint8_t *data = fixture->resp_data;
	size_t len = fixture->resp_len;
	uint8_t flags;
	int ret;

	zassert_true(len > NET_EAP_TYPE_HDR_LEN, "Response without flags");
	zassert_true(len <= CONFIG_EAP_PEER_TLS_FRAGMENT_SIZE, "Response of %zu octets", len);
	zassert_equal(data[0], NET_EAP_CODE_RESPONSE);
	zassert_equal(data[1], server->id);
	zassert_equal(sys_get_be16(&data[2]), len);
	zassert_equal(data[4], NET_EAP_TYPE_TLS);

	flags = data[5];
	data += NET_EAP_TYPE_HDR_LEN + 1U;
	len -= NET_EAP_TYPE_HDR_LEN + 1U;

	zassert_equal(flags & FLAG_START, 0U, "Start flag in a response");

	if ((flags & FLAG_LENGTH) != 0U) {
		zassert_true(len >= sizeof(uint32_t));
		zassert_equal(fixture->peer_msg_received, 0U, "Length in a later fragment");
		fixture->peer_msg_len = sys_get_be32(data);
		fixture->peer_fragments = 0U;
		data += sizeof(uint32_t);
		len -= sizeof(uint32_t);
	}

	if (fixture->peer_msg_len > 0U) {
		fixture->peer_fragments++;
		fixture->peer_msg_received += len;

		if ((flags & FLAG_MORE) == 0U) {
			zassert_equal(fixture->peer_msg_received, fixture->peer_msg_len,
				      "Fragments do not add up to the announced length");
			fixture->peer_msg_len = 0U;
			fixture->peer_msg_received = 0U;
		}
	} else {
		zassert_equal(flags & FLAG_MORE, 0U, "First fragment without the length");
	}

	if (server->tx_sent > 0U) {
		zassert_equal(len, 0U, "Data in the acknowledgment of a fragment");
		return request_build(server, pkt, 0U);
	}

	if (len > 0U && !server->failed) {
		server->rx = data;
		server->rx_len = len;
		ret = mbedtls_ssl_handshake(&server->ssl);
		server->rx = NULL;
		server->rx_len = 0U;

		if (ret == 0) {
			server->handshake_done = true;
		} else if (ret != MBEDTLS_ERR_SSL_WANT_READ) {
			server->failed = true;
		} else {
			/* More to come from the peer */
		}
	}

	if ((flags & FLAG_MORE) != 0U) {
		/* Acknowledge the fragment */
		server->id++;
		pkt[0] = NET_EAP_CODE_REQUEST;
		pkt[1] = server->id;
		sys_put_be16(NET_EAP_TYPE_HDR_LEN + 1U, &pkt[2]);
		pkt[4] = NET_EAP_TYPE_TLS;
		pkt[5] = 0U;

		return NET_EAP_TYPE_HDR_LEN + 1U;
	}

	if (server->tx_len > 0U) {
		return request_build(server, pkt, 0U);
	}

	if (server->handshake_done) {
		return outcome_build(server, pkt,
				     server->reject ? NET_EAP_CODE_FAILURE : NET_EAP_CODE_SUCCESS);
	}

	zassert_true(server->failed, "Server has nothing to send");

	/* The server sent its alert, and only now ends the conversation */
	fixture->alert_acked = (len == 0U);

	return outcome_build(server, pkt, NET_EAP_CODE_FAILURE);
}

/* Hand the request in the fixture to the peer. */
static enum net_eap_peer_result peer_input(struct eap_tls_fixture *fixture, size_t len)
{
	return net_eap_peer_input(&fixture->peer, fixture->req, len, fixture->resp_data,
				  fixture->resp_size, &fixture->resp_len);
}

/* Run a conversation from the request of len octets in the fixture to its outcome. */
static enum net_eap_peer_result conversation_continue(struct eap_tls_fixture *fixture, size_t len)
{
	enum net_eap_peer_result result = NET_EAP_PEER_IGNORE;

	for (unsigned int i = 0; i < MAX_ROUNDS; i++) {
		result = peer_input(fixture, len);
		if (result != NET_EAP_PEER_RESPONSE) {
			return result;
		}

		len = server_step(fixture, fixture->req);
	}

	zassert_unreachable("Conversation does not end");

	return result;
}

/* Run a conversation from the EAP-TLS Start request to its outcome. */
static enum net_eap_peer_result conversation_run(struct eap_tls_fixture *fixture)
{
	return conversation_continue(fixture,
				     request_build(&fixture->server, fixture->req, FLAG_START));
}

static void conversation_setup(struct eap_tls_fixture *fixture,
			       const struct net_eap_peer_config *cfg, bool trusted_peer,
			       size_t server_fragment_size, size_t peer_buf_size)
{
	if (trusted_peer) {
		server_init(&fixture->server, test_ca_cert, sizeof(test_ca_cert),
			    server_fragment_size);
	} else {
		server_init(&fixture->server, test_other_ca_cert, sizeof(test_other_ca_cert),
			    server_fragment_size);
	}

	zassert_true(peer_buf_size <= sizeof(fixture->resp_data));
	fixture->resp_size = peer_buf_size;
	fixture->resp_len = 0U;
	net_eap_peer_init(&fixture->peer, cfg);
}

static void *eap_tls_setup(void)
{
	static struct eap_tls_fixture fixture;
	static psa_key_id_t key_id;
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	mbedtls_pk_context key;

	zassert_ok(tls_credential_add(TAG_CA, TLS_CREDENTIAL_CA_CERTIFICATE, test_ca_cert,
				      sizeof(test_ca_cert)));
	zassert_ok(tls_credential_add(TAG_OTHER_CA, TLS_CREDENTIAL_CA_CERTIFICATE,
				      test_other_ca_cert, sizeof(test_other_ca_cert)));
	zassert_ok(tls_credential_add(TAG_PEER, TLS_CREDENTIAL_PUBLIC_CERTIFICATE, test_peer_cert,
				      sizeof(test_peer_cert)));
	zassert_ok(tls_credential_add(TAG_PEER, TLS_CREDENTIAL_PRIVATE_KEY, test_peer_key,
				      sizeof(test_peer_key)));

	/* The same key again, held by PSA and referenced by its identifier */
	mbedtls_pk_init(&key);
	zassert_ok(mbedtls_pk_parse_key(&key, test_peer_key, sizeof(test_peer_key), NULL, 0));
	zassert_ok(mbedtls_pk_get_psa_attributes(&key, PSA_KEY_USAGE_SIGN_HASH, &attr));
	zassert_ok(mbedtls_pk_import_into_psa(&key, &attr, &key_id));
	mbedtls_pk_free(&key);

	zassert_ok(tls_credential_add(TAG_PEER_PSA, TLS_CREDENTIAL_PUBLIC_CERTIFICATE,
				      test_peer_cert, sizeof(test_peer_cert)));
	zassert_ok(tls_credential_add(TAG_PEER_PSA, TLS_CREDENTIAL_PRIVATE_KEY_PSA, &key_id,
				      sizeof(key_id)));

	return &fixture;
}

static void eap_tls_before(void *f)
{
	struct eap_tls_fixture *fixture = f;

	fixture->peer_fragments = 0U;
	fixture->peer_msg_len = 0U;
	fixture->peer_msg_received = 0U;
	fixture->alert_acked = false;
}

static void eap_tls_after(void *f)
{
	struct eap_tls_fixture *fixture = f;

	net_eap_peer_reset(&fixture->peer);
	server_free(&fixture->server);
}

ZTEST_SUITE(eap_tls, NULL, eap_tls_setup, eap_tls_before, eap_tls_after, NULL);

static const sec_tag_t tags_default[] = {TAG_CA, TAG_PEER};

ZTEST_F(eap_tls, test_success)
{
	const struct net_eap_peer_config cfg = {
		.sec_tags = tags_default,
		.sec_tag_count = ARRAY_SIZE(tags_default),
	};

	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);

	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_SUCCESS);
	zexpect_true(fixture->server.handshake_done);
	zexpect_equal(mbedtls_ssl_get_verify_result(&fixture->server.ssl), 0U,
		      "The server did not verify the certificate of the peer");
}

ZTEST_F(eap_tls, test_success_fragmented)
{
	const struct net_eap_peer_config cfg = {
		.sec_tags = tags_default,
		.sec_tag_count = ARRAY_SIZE(tags_default),
	};

	/* Short packets in both directions */
	conversation_setup(fixture, &cfg, true, 100U, 128U);

	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_SUCCESS);
	zexpect_true(fixture->peer_fragments > 1U, "The peer did not fragment its messages");
}

ZTEST_F(eap_tls, test_success_psa_key)
{
	static const sec_tag_t tags[] = {TAG_CA, TAG_PEER_PSA};
	const struct net_eap_peer_config cfg = {
		.sec_tags = tags,
		.sec_tag_count = ARRAY_SIZE(tags),
	};

	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);

	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_SUCCESS);
}

ZTEST_F(eap_tls, test_server_name)
{
	struct net_eap_peer_config cfg = {
		.sec_tags = tags_default,
		.sec_tag_count = ARRAY_SIZE(tags_default),
		.server_name = SERVER_NAME,
	};

	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);
	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_SUCCESS);

	eap_tls_after(fixture);

	cfg.server_name = "other.example.com";
	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);
	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_FAILURE);
	zexpect_false(fixture->server.handshake_done);
}

ZTEST_F(eap_tls, test_untrusted_server)
{
	static const sec_tag_t tags[] = {TAG_OTHER_CA, TAG_PEER};
	const struct net_eap_peer_config cfg = {
		.sec_tags = tags,
		.sec_tag_count = ARRAY_SIZE(tags),
	};

	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);

	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_FAILURE);
	zexpect_false(fixture->server.handshake_done);
}

ZTEST_F(eap_tls, test_peer_rejected)
{
	const struct net_eap_peer_config cfg = {
		.sec_tags = tags_default,
		.sec_tag_count = ARRAY_SIZE(tags_default),
	};

	conversation_setup(fixture, &cfg, false, PKT_BUF_SIZE, PKT_BUF_SIZE);

	/* The Failure only follows the response to the alert of the server */
	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_FAILURE);
	zexpect_true(fixture->server.failed);
	zexpect_true(fixture->alert_acked, "Alert of the server not acknowledged");
}

ZTEST_F(eap_tls, test_rejected_after_handshake)
{
	const struct net_eap_peer_config cfg = {
		.sec_tags = tags_default,
		.sec_tag_count = ARRAY_SIZE(tags_default),
	};

	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);
	fixture->server.reject = true;

	/* The server authenticated the peer and does not admit it */
	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_FAILURE);
	zexpect_true(fixture->server.handshake_done);
}

ZTEST_F(eap_tls, test_success_during_handshake)
{
	const struct net_eap_peer_config cfg = {
		.sec_tags = tags_default,
		.sec_tag_count = ARRAY_SIZE(tags_default),
	};
	size_t len;

	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);

	len = request_build(&fixture->server, fixture->req, FLAG_START);
	zassert_equal(peer_input(fixture, len), NET_EAP_PEER_RESPONSE);

	/* The server was not authenticated yet */
	len = outcome_build(&fixture->server, fixture->req, NET_EAP_CODE_SUCCESS);
	zexpect_equal(peer_input(fixture, len), NET_EAP_PEER_FAILURE);
}

ZTEST_F(eap_tls, test_start_expected)
{
	const struct net_eap_peer_config cfg = {
		.sec_tags = tags_default,
		.sec_tag_count = ARRAY_SIZE(tags_default),
	};
	size_t len;

	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);

	/* TLS data before the exchange started */
	len = request_build(&fixture->server, fixture->req, 0U);
	zexpect_equal(peer_input(fixture, len), NET_EAP_PEER_IGNORE);

	len = request_build(&fixture->server, fixture->req, FLAG_START);
	zassert_equal(peer_input(fixture, len), NET_EAP_PEER_RESPONSE);

	/* A second Start */
	len = request_build(&fixture->server, fixture->req, FLAG_START);
	zexpect_equal(peer_input(fixture, len), NET_EAP_PEER_IGNORE);
}

static void expect_nak(struct eap_tls_fixture *fixture)
{
	size_t len = request_build(&fixture->server, fixture->req, FLAG_START);

	zassert_equal(peer_input(fixture, len), NET_EAP_PEER_RESPONSE);
	zassert_equal(fixture->resp_len, NET_EAP_TYPE_HDR_LEN + 1U);
	zexpect_equal(fixture->resp_data[4], NET_EAP_TYPE_NAK);
	zexpect_equal(fixture->resp_data[5], 0U, "Alternative method offered");
}

ZTEST_F(eap_tls, test_missing_credentials)
{
	static const sec_tag_t tags_no_ca[] = {TAG_PEER};
	static const sec_tag_t tags_no_key[] = {TAG_CA, TAG_OTHER_CA};
	static const sec_tag_t tags_two_keys[] = {TAG_CA, TAG_PEER, TAG_PEER_PSA};
	struct net_eap_peer_config cfg = {
		.sec_tags = tags_no_ca,
		.sec_tag_count = ARRAY_SIZE(tags_no_ca),
	};

	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);
	expect_nak(fixture);

	/* Two private keys leave open which one belongs to the certificate */
	eap_tls_after(fixture);
	cfg.sec_tags = tags_two_keys;
	cfg.sec_tag_count = ARRAY_SIZE(tags_two_keys);
	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);
	expect_nak(fixture);

	/* Without a certificate of its own the peer leaves it to the server to refuse it */
	eap_tls_after(fixture);
	cfg.sec_tags = tags_no_key;
	cfg.sec_tag_count = ARRAY_SIZE(tags_no_key);
	conversation_setup(fixture, &cfg, true, PKT_BUF_SIZE, PKT_BUF_SIZE);
	zexpect_equal(conversation_run(fixture), NET_EAP_PEER_FAILURE);
}
