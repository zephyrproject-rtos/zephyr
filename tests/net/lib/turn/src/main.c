/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 *
 * The TURN allocation against responses a test builds with the STUN codec.
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>
#include <zephyr/net/turn.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define MSG_SIZE 1200U

/* How long a permission lasts, in milliseconds (RFC 8656 section 9). */
#define PERMISSION_LIFETIME_MS 300000U

#define USERNAME "user"
#define PASSWORD "pass"
#define REALM    "realm"
#define NONCE    "f//499k954d6OL34oL9FSTvy64sA"
/* A nonce with the cookie of RFC 8489 section 9.2 and the features "Password
 * algorithms" (AAAB), both features (AAAD) or "Username anonymity" (AAAC).
 */
#define NONCE_ALGORITHMS "obMatJos2AAAB" NONCE
#define NONCE_BOTH       "obMatJos2AAAD" NONCE
#define NONCE_ANONYMITY  "obMatJos2AAAC" NONCE

/* PASSWORD-ALGORITHMS as RFC 8489 section 18.3.2 numbers it: the responses carry it under this
 * number, not under STUN_ATTR_PASSWORD_ALGORITHMS.
 */
#define WIRE_ATTR_PASSWORD_ALGORITHMS 0x8002U

/* MD5("user:realm:pass"), the example of RFC 8489 section 9.2.2. */
static const uint8_t md5_key[STUN_LONG_TERM_KEY_LEN] = {
	0x84, 0x93, 0xfb, 0xc5, 0x3b, 0xa5, 0x82, 0xfb,
	0x4c, 0x04, 0x4c, 0x45, 0x6b, 0xdc, 0x40, 0xeb,
};

/* PASSWORD-ALGORITHMS values: SHA-256 then MD5, MD5 then SHA-256, MD5 alone,
 * one algorithm nobody has and SHA-256 with half an entry after it.
 */
static const uint8_t algorithms_sha256_md5[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00};
static const uint8_t algorithms_md5_sha256[] = {0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00};
static const uint8_t algorithms_md5[] = {0x00, 0x01, 0x00, 0x00};
static const uint8_t algorithms_cut_short[] = {0x00, 0x02, 0x00, 0x00, 0x00, 0x01};
static const uint8_t algorithms_unknown[] = {0x77, 0x77, 0x00, 0x00};

static const uint8_t txid1[STUN_TXID_SIZE] = {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
static const uint8_t txid2[STUN_TXID_SIZE] = {2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2};
static const uint8_t txid3[STUN_TXID_SIZE] = {3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3};

static struct net_sockaddr_storage server;
static struct net_sockaddr_storage relayed;
static struct net_sockaddr_storage mapped;
static struct turn_allocation alloc;
static struct stun_txn_step step;
static uint8_t response[MSG_SIZE];

/* What a response carries besides its type. */
struct response_spec {
	uint16_t error_code;
	const char *realm;
	const char *nonce;
	const uint8_t *algorithms;
	size_t algorithms_len;
	const struct net_sockaddr *relayed;
	/* An XOR-RELAYED-ADDRESS value to add as it is, 20 bytes. */
	const uint8_t *relayed_raw;
	const struct net_sockaddr *mapped;
	bool has_lifetime;
	uint32_t lifetime_s;
	/* Sign with MESSAGE-INTEGRITY if sha256 is false, else with
	 * MESSAGE-INTEGRITY-SHA256; no key, no integrity.
	 */
	const uint8_t *key;
	size_t key_len;
	bool sha256;
	/* The type of one more attribute, with four bytes of value; 0 for none. */
	uint16_t extra_attr;
};

static void addr_set_ipv4(struct net_sockaddr_storage *addr, uint8_t last, uint16_t port)
{
	struct net_sockaddr_in *sin4 = net_sin(net_sad(addr));
	const uint8_t bytes[] = {192, 0, 2, last};

	memset(addr, 0, sizeof(*addr));
	sin4->sin_family = NET_AF_INET;
	sin4->sin_port = net_htons(port);
	memcpy(&sin4->sin_addr, bytes, sizeof(bytes));
}

static void addr_set_ipv6(struct net_sockaddr_in6 *addr, uint8_t last, uint16_t port)
{
	const uint8_t bytes[16] = {0x20, 0x01, 0x0d, 0xb8, [15] = last};

	memset(addr, 0, sizeof(*addr));
	addr->sin6_family = NET_AF_INET6;
	addr->sin6_port = net_htons(port);
	memcpy(&addr->sin6_addr, bytes, sizeof(bytes));
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);
	memset(&alloc, 0, sizeof(alloc));
	memset(&step, 0, sizeof(step));
	addr_set_ipv4(&server, 1U, 3478U);
	addr_set_ipv4(&relayed, 2U, 49152U);
	addr_set_ipv4(&mapped, 3U, 40000U);
}

ZTEST_SUITE(turn, NULL, NULL, before_each, NULL, NULL);

/* Build the response of the server to the request in flight: its method and
 * transaction id, the class given by the error code, and what the spec lists.
 * Returns the length.
 */
static size_t respond(const struct response_spec *spec)
{
	uint16_t method = stun_msg_type_get_method(sys_get_be16(step.tx));
	enum stun_class cls = (spec->error_code == 0U) ? STUN_CLASS_SUCCESS : STUN_CLASS_ERROR;
	uint8_t value[sizeof(uint32_t)] = {0};
	struct stun_builder b = {0};
	int len = 0;

	zassert_ok(stun_builder_init(&b, response, sizeof(response),
				     stun_msg_type_compose(method, cls),
				     step.tx + STUN_HEADER_SIZE - STUN_TXID_SIZE));
	if (spec->error_code != 0U) {
		zassert_ok(stun_add_error_code(&b, spec->error_code, "error"));
	}
	if (spec->realm != NULL) {
		zassert_ok(stun_add_attr(&b, STUN_ATTR_REALM, (const uint8_t *)spec->realm,
					 strlen(spec->realm)));
	}
	if (spec->nonce != NULL) {
		zassert_ok(stun_add_attr(&b, STUN_ATTR_NONCE, (const uint8_t *)spec->nonce,
					 strlen(spec->nonce)));
	}
	if (spec->algorithms != NULL) {
		zassert_ok(stun_add_attr(&b, WIRE_ATTR_PASSWORD_ALGORITHMS, spec->algorithms,
					 spec->algorithms_len));
	}
	if (spec->relayed != NULL) {
		zassert_ok(stun_add_xor_address(&b, TURN_ATTR_XOR_RELAYED_ADDRESS, spec->relayed));
	}
	if (spec->relayed_raw != NULL) {
		zassert_ok(stun_add_attr(&b, TURN_ATTR_XOR_RELAYED_ADDRESS, spec->relayed_raw,
					 20U));
	}
	if (spec->has_lifetime) {
		sys_put_be32(spec->lifetime_s, value);
		zassert_ok(stun_add_attr(&b, TURN_ATTR_LIFETIME, value, sizeof(value)));
	}
	if (spec->mapped != NULL) {
		zassert_ok(stun_add_xor_mapped_address(&b, spec->mapped));
	}
	if (spec->extra_attr != 0U) {
		zassert_ok(stun_add_attr(&b, spec->extra_attr, value, sizeof(value)));
	}

	if (spec->key == NULL) {
		len = stun_finish_plain(&b);
	} else if (spec->sha256) {
		zassert_ok(stun_add_integrity_sha256(&b, spec->key, spec->key_len));
		len = stun_finish_plain(&b);
	} else {
		len = stun_finish(&b, spec->key, spec->key_len);
	}
	zassert_true(len > 0, "the response is not built (%d)", len);
	return (size_t)len;
}

/* Build the response and give it to the allocation as coming from the server. */
static int deliver(const struct response_spec *spec)
{
	size_t len = respond(spec);

	return turn_allocation_on_datagram(&alloc, net_sad(&server), response, len);
}

/* The success response to an Allocate request, signed with the key. */
static struct response_spec allocate_success(const uint8_t *key, size_t key_len, bool sha256)
{
	struct response_spec spec = {
		.relayed = net_sad(&relayed),
		.mapped = net_sad(&mapped),
		.has_lifetime = true,
		.lifetime_s = 600U,
		.key = key,
		.key_len = key_len,
		.sha256 = sha256,
	};

	return spec;
}

/* Does the request in flight carry the attribute? Its value is returned. */
static bool request_has(uint16_t attr_type, const uint8_t **value, uint16_t *value_len)
{
	struct stun_msg m = {0};

	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	return stun_find_attr(&m, attr_type, value, value_len) == 0;
}

/* Start an allocation, take a 401 with the realm, the nonce and the
 * algorithms given, and answer it with the credentials.
 */
static void allocate_until_authenticated(const char *nonce, const uint8_t *algorithms,
					 size_t algorithms_len)
{
	const struct response_spec challenge = {
		.error_code = 401U,
		.realm = REALM,
		.nonce = nonce,
		.algorithms = algorithms,
		.algorithms_len = algorithms_len,
	};

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, "test", 0U, &step));
	zassert_ok(deliver(&challenge));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_ok(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid2, 0U, &step));
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);
	zassert_equal(step.action, STUN_TXN_SEND);
}

/* Make an allocation with the MD5 key and MESSAGE-INTEGRITY. */
static void allocate_md5(void)
{
	struct response_spec success = allocate_success(md5_key, sizeof(md5_key), false);

	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
}

/* A server that asks for no credentials: the first request, which carries
 * REQUESTED-TRANSPORT and SOFTWARE and no credentials, is answered with the
 * allocation.
 */
ZTEST(turn, test_allocate_without_credentials)
{
	struct response_spec success = allocate_success(NULL, 0U, false);
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, "test", 0U, &step));
	zassert_equal(step.action, STUN_TXN_SEND);
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);

	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type, stun_msg_type_compose(TURN_METHOD_ALLOCATE, STUN_CLASS_REQUEST));
	zassert_mem_equal(m.txid, txid1, sizeof(txid1));
	zassert_true(m.has_fingerprint);
	zassert_false(m.has_integrity);
	zassert_false(m.has_integrity_sha256);
	zassert_is_null(m.username);
	zassert_true(request_has(TURN_ATTR_REQUESTED_TRANSPORT, &value, &value_len));
	zassert_equal(value_len, 4U);
	zassert_equal(sys_get_be32(value), 0x11000000UL, "not UDP");
	zassert_true(request_has(STUN_ATTR_SOFTWARE, &value, &value_len));
	zassert_false(request_has(STUN_ATTR_REALM, &value, &value_len));
	zassert_false(request_has(STUN_ATTR_NONCE, &value, &value_len));

	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.lifetime_s, 600U);
	zassert_equal(alloc.expires_ms, 600U * MSEC_PER_SEC);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.relayed), net_sad(&relayed)));
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.mapped), net_sad(&mapped)));
	zassert_ok(turn_allocation_next_step(&alloc, 0U, &step));
	zassert_equal(step.action, STUN_TXN_DONE);
}

/* A 401 with a realm and a nonce: the request goes out again with a new
 * transaction id, USERNAME, REALM, NONCE and MESSAGE-INTEGRITY under the MD5
 * key, and the signed success response makes the allocation.
 */
ZTEST(turn, test_allocate_with_md5_key)
{
	struct response_spec success = allocate_success(md5_key, sizeof(md5_key), false);
	const struct response_spec challenge = {.error_code = 401U, .realm = REALM, .nonce = NONCE};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&challenge));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_equal(alloc.error_code, 401U);
	zassert_equal(turn_allocation_next_step(&alloc, 0U, &step), -EACCES);
	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&server), response, 20U),
		      -EALREADY);

	zassert_ok(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid2, 0U, &step));
	zassert_equal(step.action, STUN_TXN_SEND);
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type, stun_msg_type_compose(TURN_METHOD_ALLOCATE, STUN_CLASS_REQUEST));
	zassert_mem_equal(m.txid, txid2, sizeof(txid2));
	zassert_equal(m.username_len, strlen(USERNAME));
	zassert_mem_equal(m.username, USERNAME, strlen(USERNAME));
	zassert_true(request_has(STUN_ATTR_REALM, &value, &value_len));
	zassert_equal(value_len, strlen(REALM));
	zassert_mem_equal(value, REALM, strlen(REALM));
	zassert_true(request_has(STUN_ATTR_NONCE, &value, &value_len));
	zassert_equal(value_len, strlen(NONCE));
	zassert_mem_equal(value, NONCE, strlen(NONCE));
	zassert_true(request_has(TURN_ATTR_REQUESTED_TRANSPORT, &value, &value_len));
	zassert_false(request_has(STUN_ATTR_PASSWORD_ALGORITHMS, &value, &value_len));
	zassert_false(request_has(STUN_ATTR_PASSWORD_ALGORITHM, &value, &value_len));
	zassert_false(request_has(STUN_ATTR_USERHASH, &value, &value_len));
	zassert_true(m.has_integrity);
	zassert_false(m.has_integrity_sha256);
	zassert_ok(stun_verify_integrity(&m, md5_key, sizeof(md5_key)));

	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.lifetime_s, 600U);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.relayed), net_sad(&relayed)));
}

/* A server of RFC 8489 that lists its password algorithms and asks for an
 * anonymous user name: the request carries USERHASH, the list as received, the
 * first algorithm of it this build has and MESSAGE-INTEGRITY-SHA256 alone.
 */
ZTEST(turn, test_allocate_with_password_algorithms)
{
	uint8_t key[STUN_LONG_TERM_KEY_SHA256_LEN] = {0};
	struct response_spec success = {0};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};

	zassert_ok(stun_long_term_key_sha256(USERNAME, REALM, PASSWORD, key));

	allocate_until_authenticated(NONCE_BOTH, algorithms_sha256_md5,
				     sizeof(algorithms_sha256_md5));
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_is_null(m.username);
	zassert_true(request_has(STUN_ATTR_USERHASH, &value, &value_len));
	zassert_equal(value_len, 32U);
	zassert_true(request_has(STUN_ATTR_PASSWORD_ALGORITHMS, &value, &value_len));
	zassert_equal(value_len, sizeof(algorithms_sha256_md5));
	zassert_mem_equal(value, algorithms_sha256_md5, sizeof(algorithms_sha256_md5));
	zassert_true(request_has(STUN_ATTR_PASSWORD_ALGORITHM, &value, &value_len));
	zassert_equal(value_len, 4U);
	zassert_equal(sys_get_be16(value), STUN_PASSWORD_ALGORITHM_SHA256);
	zassert_false(m.has_integrity);
	zassert_true(m.has_integrity_sha256);
	zassert_ok(stun_verify_integrity_sha256(&m, key, sizeof(key),
						STUN_INTEGRITY_SHA256_MAX_LEN));

	/* A response signed with MESSAGE-INTEGRITY is not the one asked for. */
	success = allocate_success(key, sizeof(key), false);
	zassert_equal(deliver(&success), -EBADMSG);
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);

	success = allocate_success(key, sizeof(key), true);
	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
}

/* USERHASH is SHA-256(username ":" realm): the value of the sample request of
 * RFC 8489 Appendix B.1 for its user name and realm.
 */
ZTEST(turn, test_userhash_of_rfc8489)
{
	/* The six katakana characters of the RFC, in UTF-8. */
	static const char username[] = "\xe3\x83\x9e\xe3\x83\x88\xe3\x83\xaa"
				       "\xe3\x83\x83\xe3\x82\xaf\xe3\x82\xb9";
	static const uint8_t expected[] = {
		0x4a, 0x3c, 0xf3, 0x8f, 0xef, 0x69, 0x92, 0xbd, 0xa9, 0x52, 0xc6,
		0x78, 0x04, 0x17, 0xda, 0x0f, 0x24, 0x81, 0x94, 0x15, 0x56, 0x9e,
		0x60, 0xb2, 0x05, 0xc4, 0x6e, 0x41, 0x40, 0x7f, 0x17, 0x04,
	};
	const struct response_spec challenge = {
		.error_code = 401U,
		.realm = "example.org",
		.nonce = NONCE_ANONYMITY,
	};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&challenge));
	zassert_ok(turn_allocation_authenticate(&alloc, username, "TheMatrIX", txid2, 0U, &step));
	zassert_true(request_has(STUN_ATTR_USERHASH, &value, &value_len));
	zassert_equal(value_len, sizeof(expected));
	zassert_mem_equal(value, expected, sizeof(expected));
}

/* SHA-256 is taken from a list that has MD5 before it (RFC 8656 section 6),
 * and MD5 from a list that has it alone.
 */
ZTEST(turn, test_password_algorithm_choice)
{
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;

	allocate_until_authenticated(NONCE_ALGORITHMS, algorithms_md5_sha256,
				     sizeof(algorithms_md5_sha256));
	zassert_true(request_has(STUN_ATTR_PASSWORD_ALGORITHM, &value, &value_len));
	zassert_equal(sys_get_be16(value), STUN_PASSWORD_ALGORITHM_SHA256);
	zassert_true(request_has(STUN_ATTR_USERNAME, &value, &value_len));

	if (!IS_ENABLED(CONFIG_PSA_WANT_ALG_MD5)) {
		return;
	}
	memset(&alloc, 0, sizeof(alloc));
	allocate_until_authenticated(NONCE_ALGORITHMS, algorithms_md5, sizeof(algorithms_md5));
	zassert_true(request_has(STUN_ATTR_PASSWORD_ALGORITHM, &value, &value_len));
	zassert_equal(sys_get_be16(value), STUN_PASSWORD_ALGORITHM_MD5);
}

/* Challenges that cannot be answered fail the allocation: a nonce that
 * announces password algorithms without the list, a list with no algorithm
 * this build has, a list that is cut short after an algorithm the build has,
 * a realm that does not fit and a 401 without a nonce.
 */
ZTEST(turn, test_challenges_that_fail)
{
	static char long_realm[CONFIG_TURN_REALM_MAX_LEN + 2];
	const struct response_spec challenges[] = {
		{.error_code = 401U, .realm = REALM, .nonce = NONCE_ALGORITHMS},
		{.error_code = 401U,
		 .realm = REALM,
		 .nonce = NONCE_ALGORITHMS,
		 .algorithms = algorithms_unknown,
		 .algorithms_len = sizeof(algorithms_unknown)},
		{.error_code = 401U,
		 .realm = REALM,
		 .nonce = NONCE_ALGORITHMS,
		 .algorithms = algorithms_cut_short,
		 .algorithms_len = sizeof(algorithms_cut_short)},
		{.error_code = 401U, .realm = long_realm, .nonce = NONCE},
		{.error_code = 401U, .realm = REALM},
	};
	const enum turn_allocation_fail expected[] = {
		TURN_ALLOCATION_FAIL_BAD_RESPONSE,
		TURN_ALLOCATION_FAIL_UNSUPPORTED,
		TURN_ALLOCATION_FAIL_BAD_RESPONSE,
		TURN_ALLOCATION_FAIL_NO_ROOM,
		TURN_ALLOCATION_FAIL_BAD_RESPONSE,
	};

	memset(long_realm, 'r', sizeof(long_realm) - 1U);

	ARRAY_FOR_EACH(challenges, i) {
		memset(&alloc, 0, sizeof(alloc));
		zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
		zassert_ok(deliver(&challenges[i]), "challenge %zu", i);
		zexpect_equal(alloc.state, TURN_ALLOCATION_FAILED, "challenge %zu", i);
		zexpect_equal(alloc.fail, expected[i], "challenge %zu", i);
		zexpect_equal(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid2, 0U,
							   &step),
			      -EPERM, "challenge %zu", i);
	}
}

/* A second 401, to the request that carried the credentials, means the server
 * does not accept them.
 */
ZTEST(turn, test_credentials_refused)
{
	const struct response_spec challenge = {.error_code = 401U, .realm = REALM, .nonce = NONCE};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&challenge));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_UNAUTHENTICATED);
	zassert_equal(alloc.error_code, 401U);
	zassert_ok(turn_allocation_next_step(&alloc, 0U, &step));
	zassert_equal(step.action, STUN_TXN_FAILED);
}

/* A response to the signed request that is not signed, or signed with another
 * key, is dropped and the request is sent again; when nothing better comes the
 * allocation fails with the integrity reason, not with a timeout.
 */
ZTEST(turn, test_unauthentic_responses_are_dropped)
{
	static const uint8_t other_key[STUN_LONG_TERM_KEY_LEN] = {1};
	struct response_spec success = allocate_success(NULL, 0U, false);
	const struct response_spec bad_request = {.error_code = 400U};
	uint32_t now_ms = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_equal(deliver(&success), -EBADMSG);
	zassert_equal(deliver(&bad_request), -EBADMSG);
	success = allocate_success(other_key, sizeof(other_key), false);
	zassert_equal(deliver(&success), -EBADMSG);
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);

	/* Carry out the schedule to its end. */
	for (int i = 0; i < 100 && alloc.state == TURN_ALLOCATION_IN_FLIGHT; i++) {
		zassert_ok(turn_allocation_next_step(&alloc, now_ms, &step));
		if (step.action == STUN_TXN_WAIT) {
			now_ms = step.wait_until_ms;
		}
	}
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_INTEGRITY);
}

/* A server that never answers: the request is sent as many times as a Binding
 * request, and the allocation fails with a timeout.
 */
ZTEST(turn, test_allocate_timeout)
{
	uint32_t transmissions = 1U;
	uint32_t now_ms = 0U;

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, now_ms, &step));
	for (int i = 0; i < 100 && alloc.state == TURN_ALLOCATION_IN_FLIGHT; i++) {
		zassert_ok(turn_allocation_next_step(&alloc, now_ms, &step));
		if (step.action == STUN_TXN_SEND) {
			transmissions++;
		} else if (step.action == STUN_TXN_WAIT) {
			now_ms = step.wait_until_ms;
		}
	}
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_TIMEOUT);
	zassert_equal(transmissions, CONFIG_STUN_MAX_TRANSMITS);
}

/* A 438 with a new nonce: the request goes out again with that nonce. After
 * more of them in a row than the client follows, the allocation fails.
 */
ZTEST(turn, test_stale_nonce)
{
	static const char new_nonce[] = "a-new-nonce-of-the-server";
	struct response_spec success = allocate_success(md5_key, sizeof(md5_key), false);
	const struct response_spec stale = {
		.error_code = 438U,
		.realm = REALM,
		.nonce = new_nonce,
	};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_ok(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid3, 0U, &step));
	zassert_true(request_has(STUN_ATTR_NONCE, &value, &value_len));
	zassert_equal(value_len, strlen(new_nonce));
	zassert_mem_equal(value, new_nonce, strlen(new_nonce));
	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);

	/* A server that keeps saying 438 is not followed for ever. */
	memset(&alloc, 0, sizeof(alloc));
	allocate_until_authenticated(NONCE, NULL, 0U);
	for (int i = 0; i < 10 && alloc.state != TURN_ALLOCATION_FAILED; i++) {
		zassert_ok(deliver(&stale));
		if (alloc.state == TURN_ALLOCATION_CHALLENGED) {
			zassert_ok(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid3,
								0U, &step));
		}
	}
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_ERROR_RESPONSE);
	zassert_equal(alloc.error_code, 438U);
}

/* A signed error response ends the allocation with its code. */
ZTEST(turn, test_allocate_error_response)
{
	const struct response_spec quota = {
		.error_code = 486U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&quota));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_ERROR_RESPONSE);
	zassert_equal(alloc.error_code, 486U);
	zassert_equal(turn_refresh_start(&alloc, 0U, txid3, 0U, &step), -EPERM);
}

/* A success response without the relayed address or the lifetime cannot be
 * used: the allocation the server made can be deleted, not refreshed.
 */
ZTEST(turn, test_allocate_success_without_what_it_needs)
{
	struct response_spec success = allocate_success(NULL, 0U, false);
	const struct response_spec released = {.has_lifetime = true};

	success.relayed = NULL;
	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_BAD_RESPONSE);
	zassert_equal(turn_refresh_start(&alloc, 600U, txid2, 0U, &step), -EPERM);
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);

	success = allocate_success(NULL, 0U, false);
	success.has_lifetime = false;
	memset(&alloc, 0, sizeof(alloc));
	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_BAD_RESPONSE);
	zassert_equal(turn_refresh_start(&alloc, 600U, txid2, 0U, &step), -EPERM);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_BAD_RESPONSE);

	zassert_ok(turn_refresh_start(&alloc, 0U, txid2, 0U, &step));
	zassert_ok(deliver(&released));
	zassert_equal(alloc.state, TURN_ALLOCATION_RELEASED);
}

/* A relayed address of a family this build has no stack for fails the
 * allocation, and the allocation the server holds can still be deleted.
 */
ZTEST(turn, test_relayed_address_of_another_family)
{
	struct response_spec success = allocate_success(NULL, 0U, false);
	const struct response_spec released = {.has_lifetime = true};
	/* An IPv6 address: the family 0x02, the port and 16 bytes of address. */
	static const uint8_t relayed6[20] = {0x00, 0x02, 0xe1, 0x12};

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		ztest_test_skip();
	}

	success.relayed = NULL;
	success.relayed_raw = relayed6;
	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_ADDRESS_FAMILY);
	zassert_equal(turn_refresh_start(&alloc, 600U, txid2, 0U, &step), -EPERM);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_ADDRESS_FAMILY);

	zassert_ok(turn_refresh_start(&alloc, 0U, txid2, 0U, &step));
	zassert_ok(deliver(&released));
	zassert_equal(alloc.state, TURN_ALLOCATION_RELEASED);
}

/* A Refresh request carries LIFETIME and the credentials of the allocation
 * from its first transmission; the response sets the lifetime.
 */
ZTEST(turn, test_refresh)
{
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 1200U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_md5();
	zassert_ok(turn_refresh_start(&alloc, 1800U, txid3, 0U, &step));
	zassert_equal(step.action, STUN_TXN_SEND);
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type, stun_msg_type_compose(TURN_METHOD_REFRESH, STUN_CLASS_REQUEST));
	zassert_mem_equal(m.txid, txid3, sizeof(txid3));
	zassert_true(request_has(TURN_ATTR_LIFETIME, &value, &value_len));
	zassert_equal(sys_get_be32(value), 1800U);
	zassert_false(request_has(TURN_ATTR_REQUESTED_TRANSPORT, &value, &value_len));
	zassert_ok(stun_verify_integrity(&m, md5_key, sizeof(md5_key)));

	zassert_ok(deliver(&refreshed));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.lifetime_s, 1200U);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.relayed), net_sad(&relayed)));
}

/* The allocation runs out its lifetime after the start of the Allocate or
 * Refresh transaction that last succeeded, on a clock that wraps as well; a
 * Refresh transaction that failed leaves the time, and a lifetime too long for
 * the clock is cut.
 */
ZTEST(turn, test_allocation_expiry)
{
	struct response_spec success = allocate_success(md5_key, sizeof(md5_key), false);
	const struct response_spec challenge = {.error_code = 401U, .realm = REALM, .nonce = NONCE};
	struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 1200U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec refused = {
		.error_code = 500U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const uint32_t near_wrap = UINT32_MAX - 999U;
	uint32_t expires_ms = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, "test", 1000U, &step));
	zassert_ok(deliver(&challenge));
	zassert_ok(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid2, 7000U, &step));
	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.expires_ms, 7000U + 600U * MSEC_PER_SEC);

	zassert_ok(turn_refresh_start(&alloc, 1200U, txid3, near_wrap, &step));
	zassert_ok(deliver(&refreshed));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.expires_ms, near_wrap + 1200U * MSEC_PER_SEC);
	expires_ms = alloc.expires_ms;

	zassert_ok(turn_refresh_start(&alloc, 1200U, txid1, 50000U, &step));
	zassert_ok(deliver(&refused));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.expires_ms, expires_ms);

	refreshed.lifetime_s = UINT32_MAX;
	zassert_ok(turn_refresh_start(&alloc, 1200U, txid2, 60000U, &step));
	zassert_ok(deliver(&refreshed));
	zassert_equal(alloc.lifetime_s, UINT32_MAX);
	zassert_equal(alloc.expires_ms, 60000U + (INT32_MAX / MSEC_PER_SEC) * MSEC_PER_SEC);
}

/* A Refresh request with a lifetime of 0 deletes the allocation, and so does
 * a 437 to it; a 437 to a request that refreshes means the allocation is gone.
 */
ZTEST(turn, test_release)
{
	const struct response_spec released = {
		.has_lifetime = true,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec mismatch = {
		.error_code = 437U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_md5();
	zassert_ok(turn_refresh_start(&alloc, 0U, txid3, 0U, &step));
	zassert_ok(deliver(&released));
	zassert_equal(alloc.state, TURN_ALLOCATION_RELEASED);
	zassert_equal(alloc.lifetime_s, 0U);
	zassert_ok(turn_allocation_next_step(&alloc, 0U, &step));
	zassert_equal(step.action, STUN_TXN_DONE);
	zassert_equal(turn_refresh_start(&alloc, 0U, txid3, 0U, &step), -EPERM);

	memset(&alloc, 0, sizeof(alloc));
	allocate_md5();
	zassert_ok(turn_refresh_start(&alloc, 0U, txid3, 0U, &step));
	zassert_ok(deliver(&mismatch));
	zassert_equal(alloc.state, TURN_ALLOCATION_RELEASED);

	memset(&alloc, 0, sizeof(alloc));
	allocate_md5();
	zassert_ok(turn_refresh_start(&alloc, 600U, txid3, 0U, &step));
	zassert_ok(deliver(&mismatch));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_ERROR_RESPONSE);
	zassert_equal(alloc.error_code, 437U);
	zassert_equal(turn_refresh_start(&alloc, 0U, txid3, 0U, &step), -EPERM);
}

/* A 438 to a Refresh request: the same request goes out again with the new
 * nonce.
 */
ZTEST(turn, test_refresh_stale_nonce)
{
	static const char new_nonce[] = "a-new-nonce-of-the-server";
	const struct response_spec stale = {.error_code = 438U, .nonce = new_nonce};
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 900U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_md5();
	zassert_ok(turn_refresh_start(&alloc, 900U, txid3, 0U, &step));
	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_ok(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid1, 0U, &step));
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type, stun_msg_type_compose(TURN_METHOD_REFRESH, STUN_CLASS_REQUEST));
	zassert_true(request_has(TURN_ATTR_LIFETIME, &value, &value_len));
	zassert_equal(sys_get_be32(value), 900U);
	zassert_true(request_has(STUN_ATTR_NONCE, &value, &value_len));
	zassert_mem_equal(value, new_nonce, strlen(new_nonce));
	zassert_true(request_has(STUN_ATTR_REALM, &value, &value_len));
	zassert_mem_equal(value, REALM, strlen(REALM));

	zassert_ok(deliver(&refreshed));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.lifetime_s, 900U);
}

/* A 438 that would change the realm, the password algorithm or the user name
 * anonymity is dropped and the request stays as it was; the 438 of the server
 * that follows is taken, and with no other answer the transaction fails as one
 * whose answers failed the integrity check.
 */
ZTEST(turn, test_stale_nonce_keeps_credentials)
{
	static const char new_nonce[] = NONCE_BOTH "2";
	const struct response_spec forged[] = {
		{.error_code = 438U, .realm = "evil", .nonce = "plain-nonce"},
		{.error_code = 438U, .realm = REALM, .nonce = "plain-nonce"},
		{.error_code = 438U, .nonce = NONCE_BOTH},
		{.error_code = 438U,
		 .nonce = NONCE_ALGORITHMS,
		 .algorithms = algorithms_sha256_md5,
		 .algorithms_len = sizeof(algorithms_sha256_md5)},
		{.error_code = 438U,
		 .nonce = NONCE_BOTH,
		 .algorithms = algorithms_md5,
		 .algorithms_len = sizeof(algorithms_md5)},
		{.error_code = 438U,
		 .realm = "evil",
		 .nonce = NONCE_BOTH,
		 .algorithms = algorithms_sha256_md5,
		 .algorithms_len = sizeof(algorithms_sha256_md5)},
	};
	const struct response_spec stale = {
		.error_code = 438U,
		.nonce = new_nonce,
		.algorithms = algorithms_sha256_md5,
		.algorithms_len = sizeof(algorithms_sha256_md5),
	};
	uint8_t request[TURN_REQUEST_SIZE] = {0};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	size_t request_len = 0U;
	uint32_t now_ms = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_until_authenticated(NONCE_BOTH, algorithms_sha256_md5,
				     sizeof(algorithms_sha256_md5));
	request_len = step.tx_len;
	memcpy(request, step.tx, request_len);

	ARRAY_FOR_EACH(forged, i) {
		zassert_equal(deliver(&forged[i]), -EBADMSG, "438 number %zu is taken", i);
		zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);
		zassert_equal(step.tx_len, request_len);
		zassert_mem_equal(step.tx, request, request_len);
	}

	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_ok(turn_allocation_authenticate(&alloc, NULL, NULL, txid3, 0U, &step));
	zassert_true(request_has(STUN_ATTR_NONCE, &value, &value_len));
	zassert_mem_equal(value, new_nonce, strlen(new_nonce));
	zassert_true(request_has(STUN_ATTR_USERHASH, &value, &value_len));
	zassert_true(request_has(STUN_ATTR_PASSWORD_ALGORITHM, &value, &value_len));
	zassert_equal(sys_get_be16(value), STUN_PASSWORD_ALGORITHM_SHA256);

	zassert_equal(deliver(&forged[0]), -EBADMSG);
	for (int i = 0; i < 100 && alloc.state == TURN_ALLOCATION_IN_FLIGHT; i++) {
		zassert_ok(turn_allocation_next_step(&alloc, now_ms, &step));
		if (step.action == STUN_TXN_WAIT) {
			now_ms = step.wait_until_ms;
		}
	}
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_INTEGRITY);
}

/* After a 438 the request is signed again with the key the allocation has,
 * without the user name and the password; after a 401 there is no key yet.
 */
ZTEST(turn, test_stale_nonce_without_password)
{
	static const char new_nonce[] = "a-new-nonce-of-the-server";
	const struct response_spec challenge = {.error_code = 401U, .realm = REALM, .nonce = NONCE};
	const struct response_spec stale = {.error_code = 438U, .nonce = new_nonce};
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 900U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&challenge));
	zassert_equal(turn_allocation_authenticate(&alloc, NULL, NULL, txid2, 0U, &step), -EINVAL);
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);

	memset(&alloc, 0, sizeof(alloc));
	allocate_md5();
	zassert_ok(turn_refresh_start(&alloc, 900U, txid3, 0U, &step));
	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_equal(turn_allocation_authenticate(&alloc, USERNAME, NULL, txid1, 0U, &step),
		      -EINVAL);
	zassert_equal(turn_allocation_authenticate(&alloc, NULL, PASSWORD, txid1, 0U, &step),
		      -EINVAL);
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);

	zassert_ok(turn_allocation_authenticate(&alloc, NULL, NULL, txid1, 0U, &step));
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);
	zassert_equal(step.action, STUN_TXN_SEND);
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type, stun_msg_type_compose(TURN_METHOD_REFRESH, STUN_CLASS_REQUEST));
	zassert_mem_equal(m.txid, txid1, sizeof(txid1));
	zassert_ok(stun_verify_integrity(&m, md5_key, sizeof(md5_key)));
	zassert_true(request_has(STUN_ATTR_NONCE, &value, &value_len));
	zassert_equal(value_len, strlen(new_nonce));
	zassert_mem_equal(value, new_nonce, strlen(new_nonce));
	zassert_true(request_has(STUN_ATTR_USERNAME, &value, &value_len));
	zassert_equal(value_len, strlen(USERNAME));
	zassert_mem_equal(value, USERNAME, strlen(USERNAME));

	zassert_ok(deliver(&refreshed));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.lifetime_s, 900U);
}

/* A 401 or a 438 with a comprehension-required attribute nobody understands
 * fails the transaction (RFC 8489 section 6.3.4); with a comprehension-optional
 * one it is a challenge as any other.
 */
ZTEST(turn, test_challenge_with_unknown_attribute)
{
	struct response_spec challenge = {.error_code = 401U, .realm = REALM, .nonce = NONCE};
	struct response_spec stale = {.error_code = 438U, .nonce = "a-new-nonce"};

	challenge.extra_attr = 0x8030U;
	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&challenge));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);

	challenge.extra_attr = 0x0030U;
	memset(&alloc, 0, sizeof(alloc));
	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&challenge));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_BAD_RESPONSE);
	zassert_equal(alloc.error_code, 401U);

	if (!IS_ENABLED(CONFIG_PSA_WANT_ALG_MD5)) {
		return;
	}
	stale.extra_attr = 0x8030U;
	memset(&alloc, 0, sizeof(alloc));
	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);

	stale.extra_attr = 0x0030U;
	memset(&alloc, 0, sizeof(alloc));
	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_BAD_RESPONSE);
	zassert_equal(alloc.error_code, 438U);

	challenge.extra_attr = 0x0030U;
	memset(&alloc, 0, sizeof(alloc));
	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&challenge));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_BAD_RESPONSE);
}

/* The attributes the client sends are known to it: a server that sends one
 * back in a 401 or in a success response is answered as any other.
 */
ZTEST(turn, test_response_with_an_attribute_of_the_request)
{
	static const uint16_t types[] = {
		STUN_ATTR_USERHASH,
		STUN_ATTR_PASSWORD_ALGORITHM,
		TURN_ATTR_REQUESTED_TRANSPORT,
	};

	ARRAY_FOR_EACH(types, i) {
		struct response_spec challenge = {
			.error_code = 401U,
			.realm = REALM,
			.nonce = NONCE,
			.extra_attr = types[i],
		};
		struct response_spec success = allocate_success(md5_key, sizeof(md5_key), false);

		memset(&alloc, 0, sizeof(alloc));
		zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
		zassert_ok(deliver(&challenge));
		zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED, "attribute 0x%04x",
			      types[i]);

		if (!IS_ENABLED(CONFIG_PSA_WANT_ALG_MD5)) {
			continue;
		}
		success.extra_attr = types[i];
		zassert_ok(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid2, 0U,
							&step));
		zassert_ok(deliver(&success));
		zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED, "attribute 0x%04x",
			      types[i]);
	}
}

/* Without MD5 in the PSA Crypto API a server that lists no password algorithm
 * cannot be answered: the key is not computed and the challenge stands.
 */
ZTEST(turn, test_md5_missing)
{
	const struct response_spec challenge = {.error_code = 401U, .realm = REALM, .nonce = NONCE};

	if (IS_ENABLED(CONFIG_PSA_WANT_ALG_MD5)) {
		ztest_test_skip();
	}

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_ok(deliver(&challenge));
	zassert_equal(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid2, 0U, &step),
		      -EIO);
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
}

/* Datagrams that are not the answer change nothing: one from another address,
 * one with another transaction id, a Binding response and a damaged one.
 */
ZTEST(turn, test_other_datagrams_are_ignored)
{
	struct response_spec success = allocate_success(NULL, 0U, false);
	struct net_sockaddr_storage other = {0};
	size_t len = 0U;

	addr_set_ipv4(&other, 9U, 3478U);
	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	len = respond(&success);

	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&other), response, len),
		      -EACCES);

	response[STUN_HEADER_SIZE - 1U] ^= 0xffU;
	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len),
		      -ENOENT);
	response[STUN_HEADER_SIZE - 1U] ^= 0xffU;

	sys_put_be16(STUN_BINDING_SUCCESS_RESPONSE, response);
	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len),
		      -ENOENT);

	len = respond(&success);
	response[len - 1U] ^= 0xffU;
	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len),
		      -EBADMSG);
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);

	len = respond(&success);
	zassert_ok(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
}

/* A SOFTWARE of the largest size is sent; a longer one and one that is not
 * well-formed UTF-8 are refused and leave the allocation as it was.
 */
ZTEST(turn, test_software_argument)
{
	char software[TURN_SOFTWARE_MAX_LEN + 2U] = {0};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;

	memset(software, 'a', TURN_SOFTWARE_MAX_LEN + 1U);
	zassert_equal(turn_allocate_start(&alloc, net_sad(&server), txid1, software, 0U, &step),
		      -EINVAL);
	zassert_equal(turn_allocate_start(&alloc, net_sad(&server), txid1, "caf\xe9", 0U, &step),
		      -EINVAL);
	zassert_equal(alloc.state, TURN_ALLOCATION_IDLE);

	software[TURN_SOFTWARE_MAX_LEN] = '\0';
	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, software, 0U, &step));
	zassert_true(request_has(STUN_ATTR_SOFTWARE, &value, &value_len));
	zassert_equal(value_len, TURN_SOFTWARE_MAX_LEN);
	zassert_equal(turn_allocate_start(&alloc, net_sad(&server), txid2, "caf\xe9", 0U, &step),
		      -EINVAL);
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);
}

/* Calls with a NULL argument, in the wrong state or with a server address that
 * cannot be used are refused.
 */
ZTEST(turn, test_bad_arguments)
{
	struct net_sockaddr_storage no_port = {0};

	addr_set_ipv4(&no_port, 1U, 0U);

	zassert_equal(turn_allocate_start(NULL, net_sad(&server), txid1, NULL, 0U, &step),
		      -EINVAL);
	zassert_equal(turn_allocate_start(&alloc, NULL, txid1, NULL, 0U, &step), -EINVAL);
	zassert_equal(turn_allocate_start(&alloc, net_sad(&server), NULL, NULL, 0U, &step),
		      -EINVAL);
	zassert_equal(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, NULL),
		      -EINVAL);
	zassert_equal(turn_allocate_start(&alloc, net_sad(&no_port), txid1, NULL, 0U, &step),
		      -EINVAL);
	zassert_equal(alloc.state, TURN_ALLOCATION_IDLE);

	zassert_equal(turn_allocation_next_step(&alloc, 0U, &step), -EPERM);
	zassert_equal(turn_allocation_next_step(NULL, 0U, &step), -EINVAL);
	zassert_equal(turn_allocation_authenticate(&alloc, USERNAME, PASSWORD, txid2, 0U, &step),
		      -EPERM);
	zassert_equal(turn_refresh_start(&alloc, 0U, txid2, 0U, &step), -EPERM);
	zassert_equal(turn_refresh_start(NULL, 0U, txid2, 0U, &step), -EINVAL);
	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&server), response, 20U),
		      -EALREADY);
	zassert_equal(turn_allocation_on_datagram(NULL, net_sad(&server), response, 20U),
		      -EINVAL);

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, NULL, 0U, &step));
	zassert_equal(turn_allocate_start(&alloc, net_sad(&server), txid2, NULL, 0U, &step),
		      -EALREADY);
	zassert_equal(turn_refresh_start(&alloc, 0U, txid2, 0U, &step), -EALREADY);
}

/* A permission for a peer: the request carries its address and the
 * credentials, and the success response puts it into the table for 300
 * seconds from the start of the transaction. A second one for the same IP
 * address, on another port, refreshes the same entry.
 */
ZTEST(turn, test_create_permission)
{
	const struct response_spec permitted = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage got;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 1000U, &step));
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);
	zassert_equal(step.action, STUN_TXN_SEND);
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type,
		      stun_msg_type_compose(TURN_METHOD_CREATE_PERMISSION, STUN_CLASS_REQUEST));
	zassert_ok(stun_get_xor_address(&m, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&got)));
	zassert_true(net_sockaddr_cmp(net_sad(&got), net_sad(&peer)));
	zassert_ok(stun_verify_integrity(&m, md5_key, sizeof(md5_key)));

	zassert_ok(deliver(&permitted));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_ok(turn_allocation_next_step(&alloc, 1000U, &step));
	zassert_equal(step.action, STUN_TXN_DONE);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.permissions[0].peer), net_sad(&peer)));
	zassert_equal(alloc.permissions[0].expires_ms, 1000U + PERMISSION_LIFETIME_MS);
	zassert_equal(alloc.expires_ms, 600U * MSEC_PER_SEC);

	addr_set_ipv4(&peer, 10U, 6000U);
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid1, 2000U, &step));
	zassert_ok(deliver(&permitted));
	zassert_equal(alloc.permissions[0].expires_ms, 2000U + PERMISSION_LIFETIME_MS);
	zassert_equal(alloc.permissions[1].peer.ss_family, NET_AF_UNSPEC);
}

/* A refused permission, a timeout and a 401 leave the allocation in
 * ALLOCATED: the step and fail tell the outcome, and the allocation is
 * refreshed afterwards. A 437 means the allocation is gone with its
 * permissions.
 */
ZTEST(turn, test_create_permission_fails)
{
	const struct response_spec permitted = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec forbidden = {
		.error_code = 403U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec unauthenticated = {
		.error_code = 401U,
		.realm = REALM,
		.nonce = NONCE,
	};
	const struct response_spec mismatch = {
		.error_code = 437U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer_a;
	struct net_sockaddr_storage peer_b;
	uint32_t now_ms = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer_a, 10U, 5000U);
	addr_set_ipv4(&peer_b, 11U, 5000U);
	allocate_md5();
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer_a), txid3, 0U, &step));
	zassert_ok(deliver(&permitted));

	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer_b), txid1, 0U, &step));
	zassert_ok(deliver(&forbidden));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_ERROR_RESPONSE);
	zassert_equal(alloc.error_code, 403U);
	zassert_ok(turn_allocation_next_step(&alloc, 0U, &step));
	zassert_equal(step.action, STUN_TXN_FAILED);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.permissions[0].peer), net_sad(&peer_a)));
	zassert_equal(alloc.permissions[1].peer.ss_family, NET_AF_UNSPEC);

	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer_b), txid1, now_ms, &step));
	for (int i = 0; i < 100 && alloc.state == TURN_ALLOCATION_IN_FLIGHT; i++) {
		zassert_ok(turn_allocation_next_step(&alloc, now_ms, &step));
		if (step.action == STUN_TXN_WAIT) {
			now_ms = step.wait_until_ms;
		}
	}
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_TIMEOUT);
	zassert_equal(step.action, STUN_TXN_FAILED);

	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer_b), txid1, now_ms, &step));
	zassert_ok(deliver(&unauthenticated));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_UNAUTHENTICATED);

	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, now_ms, &step));
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_NONE);

	memset(&alloc, 0, sizeof(alloc));
	allocate_md5();
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer_a), txid3, 0U, &step));
	zassert_ok(deliver(&permitted));
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer_b), txid1, 0U, &step));
	zassert_ok(deliver(&mismatch));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.error_code, 437U);
	zassert_equal(alloc.permissions[0].peer.ss_family, NET_AF_UNSPEC);
	zassert_equal(turn_refresh_start(&alloc, 0U, txid2, 0U, &step), -EPERM);
	zassert_equal(turn_create_permission_start(&alloc, net_sad(&peer_a), txid3, 0U, &step),
		      -EPERM);
}

/* A 438 to a CreatePermission request: the same request, with the peer, goes
 * out again with the new nonce, and the permission counts from that one.
 */
ZTEST(turn, test_create_permission_stale_nonce)
{
	const struct response_spec stale = {
		.error_code = 438U,
		.realm = REALM,
		.nonce = "a-new-nonce-of-the-server",
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec permitted = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage got;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 1000U, &step));
	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_ok(turn_allocation_authenticate(&alloc, NULL, NULL, txid1, 5000U, &step));
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type,
		      stun_msg_type_compose(TURN_METHOD_CREATE_PERMISSION, STUN_CLASS_REQUEST));
	zassert_ok(stun_get_xor_address(&m, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&got)));
	zassert_true(net_sockaddr_cmp(net_sad(&got), net_sad(&peer)));
	zassert_ok(deliver(&permitted));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.permissions[0].expires_ms, 5000U + PERMISSION_LIFETIME_MS);
}

/* A full table takes no permission of a new IP address, but refreshes one it
 * holds; once a permission has run out, its entry is free again. A success
 * response that carries XOR-PEER-ADDRESS is taken.
 */
ZTEST(turn, test_create_permission_table_full)
{
	const struct response_spec permitted = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec permitted_echo = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
		.extra_attr = TURN_ATTR_XOR_PEER_ADDRESS,
	};
	struct net_sockaddr_storage peer;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_md5();
	for (uint8_t i = 0U; i < CONFIG_TURN_MAX_PERMISSIONS; i++) {
		addr_set_ipv4(&peer, 10U + i, 5000U);
		zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 0U, &step));
		zassert_ok(deliver(&permitted));
		zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_NONE);
	}
	addr_set_ipv4(&peer, 100U, 5000U);
	zassert_equal(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 1000U, &step),
		      -ENOSPC);
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);

	addr_set_ipv4(&peer, 10U, 7000U);
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 1000U, &step));
	zassert_ok(deliver(&permitted_echo));
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_NONE);
	zassert_equal(alloc.permissions[0].expires_ms, 1000U + PERMISSION_LIFETIME_MS);

	addr_set_ipv4(&peer, 100U, 5000U);
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid3,
						PERMISSION_LIFETIME_MS, &step));
	zassert_ok(deliver(&permitted));
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_NONE);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.permissions[1].peer), net_sad(&peer)));
}

/* Deleting the allocation lets its permissions go; arguments a CreatePermission
 * request cannot take are refused.
 */
ZTEST(turn, test_create_permission_arguments)
{
	const struct response_spec permitted = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec released = {
		.has_lifetime = true,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer;
	struct net_sockaddr_in6 peer6 = {.sin6_family = NET_AF_INET6, .sin6_port = 1U};
	struct stun_txn_step other = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	zassert_equal(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 0U, &step),
		      -EPERM);
	allocate_md5();
	zassert_equal(turn_create_permission_start(NULL, net_sad(&peer), txid3, 0U, &step),
		      -EINVAL);
	zassert_equal(turn_create_permission_start(&alloc, NULL, txid3, 0U, &step), -EINVAL);
	zassert_equal(turn_create_permission_start(&alloc, net_sad(&peer), NULL, 0U, &step),
		      -EINVAL);
	zassert_equal(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 0U, NULL),
		      -EINVAL);
	zassert_equal(turn_create_permission_start(&alloc, (struct net_sockaddr *)&peer6, txid3,
						   0U, &step),
		      -EINVAL);

	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 0U, &step));
	zassert_equal(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 0U, &other),
		      -EALREADY);
	zassert_equal(turn_refresh_start(&alloc, 600U, txid2, 0U, &other), -EALREADY);
	zassert_ok(deliver(&permitted));

	zassert_ok(turn_refresh_start(&alloc, 0U, txid2, 0U, &step));
	zassert_ok(deliver(&released));
	zassert_equal(alloc.state, TURN_ALLOCATION_RELEASED);
	zassert_equal(alloc.permissions[0].peer.ss_family, NET_AF_UNSPEC);
	zassert_equal(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 0U, &step),
		      -EPERM);
}

/* A permission on an IPv6 relayed address: the request carries the IPv6 peer,
 * a second request for the same address on another port refreshes the same
 * entry, and an IPv4 peer is refused.
 */
ZTEST(turn, test_create_permission_ipv6)
{
	struct response_spec success = allocate_success(md5_key, sizeof(md5_key), false);
	const struct response_spec permitted = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_in6 relayed6;
	struct net_sockaddr_in6 peer6;
	struct net_sockaddr_storage peer4;
	struct net_sockaddr_storage got;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);
	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv6(&relayed6, 2U, 49152U);
	addr_set_ipv6(&peer6, 10U, 5000U);
	success.relayed = (const struct net_sockaddr *)&relayed6;
	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&success));
	zassert_equal(alloc.relayed.ss_family, NET_AF_INET6);

	zassert_ok(turn_create_permission_start(&alloc, (const struct net_sockaddr *)&peer6, txid3,
						0U, &step));
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_ok(stun_get_xor_address(&m, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&got)));
	zassert_true(net_sockaddr_cmp(net_sad(&got), (const struct net_sockaddr *)&peer6));
	zassert_ok(deliver(&permitted));
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.permissions[0].peer),
				      (const struct net_sockaddr *)&peer6));

	peer6.sin6_port = net_htons(6000U);
	zassert_ok(turn_create_permission_start(&alloc, (const struct net_sockaddr *)&peer6, txid1,
						1000U, &step));
	zassert_ok(deliver(&permitted));
	zassert_equal(alloc.permissions[0].expires_ms, 1000U + PERMISSION_LIFETIME_MS);
	zassert_equal(alloc.permissions[1].peer.ss_family, NET_AF_UNSPEC);

	addr_set_ipv4(&peer4, 10U, 5000U);
	zassert_equal(turn_create_permission_start(&alloc, net_sad(&peer4), txid3, 0U, &step),
		      -EINVAL);
}

/* The largest request fits: ChannelBind for an IPv6 peer with SOFTWARE of
 * 96 bytes, the longest user name, realm and nonce, a PASSWORD-ALGORITHMS value
 * of 16 bytes and the SHA-256 key fills the request buffer exactly.
 */
ZTEST(turn, test_largest_request)
{
	static const uint8_t algorithms[TURN_PASSWORD_ALGORITHMS_MAX_LEN] = {
		0x00, 0x02, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
		0x77, 0x77, 0x00, 0x00, 0x77, 0x78, 0x00, 0x00,
	};
	static char software[TURN_SOFTWARE_MAX_LEN + 1];
	static char username[CONFIG_TURN_USERNAME_MAX_LEN + 1];
	static char realm[CONFIG_TURN_REALM_MAX_LEN + 1];
	static char nonce[CONFIG_TURN_NONCE_MAX_LEN + 1];
	uint8_t key[STUN_LONG_TERM_KEY_SHA256_LEN] = {0};
	struct response_spec challenge = {
		.error_code = 401U,
		.algorithms = algorithms,
		.algorithms_len = sizeof(algorithms),
	};
	struct response_spec success = allocate_success(NULL, 0U, true);
	struct response_spec permitted = {.sha256 = true};
	struct net_sockaddr_in6 relayed6;
	struct net_sockaddr_in6 peer6;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);

	memset(software, 's', sizeof(software) - 1U);
	memset(username, 'u', sizeof(username) - 1U);
	memset(realm, 'r', sizeof(realm) - 1U);
	memset(nonce, 'n', sizeof(nonce) - 1U);
	challenge.realm = realm;
	challenge.nonce = nonce;
	zassert_ok(stun_long_term_key_sha256(username, realm, PASSWORD, key));
	addr_set_ipv6(&relayed6, 2U, 49152U);
	addr_set_ipv6(&peer6, 10U, 5000U);
	success.relayed = (const struct net_sockaddr *)&relayed6;
	success.key = key;
	success.key_len = sizeof(key);
	permitted.key = key;
	permitted.key_len = sizeof(key);

	zassert_ok(turn_allocate_start(&alloc, net_sad(&server), txid1, software, 0U, &step));
	zassert_ok(deliver(&challenge));
	zassert_ok(turn_allocation_authenticate(&alloc, username, PASSWORD, txid2, 0U, &step));
	zassert_ok(deliver(&success));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);

	zassert_ok(turn_channel_bind_start(&alloc, (const struct net_sockaddr *)&peer6, txid3, 0U,
					   &step));
	zassert_equal(step.tx_len, TURN_REQUEST_SIZE);
	zassert_ok(deliver(&permitted));
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_NONE);
}

/* A transaction that starts once a permission has run out lets its entry go: a
 * Refresh just before the end keeps it, one at the end empties it.
 */
ZTEST(turn, test_permission_runs_out)
{
	const struct response_spec permitted = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 600U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 0U, &step));
	zassert_ok(deliver(&permitted));
	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, PERMISSION_LIFETIME_MS - 1U, &step));
	zassert_ok(deliver(&refreshed));
	zassert_equal(alloc.permissions[0].peer.ss_family, NET_AF_INET);
	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, PERMISSION_LIFETIME_MS, &step));
	zassert_equal(alloc.permissions[0].peer.ss_family, NET_AF_UNSPEC);
}

static const uint8_t payload[] = {'h', 'e', 'l', 'l', 'o'};

/* Give the peer a permission, the transaction starting at now_ms. */
static void permit(const struct net_sockaddr *peer, uint32_t now_ms)
{
	const struct response_spec permitted = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};

	zassert_ok(turn_create_permission_start(&alloc, peer, txid3, now_ms, &step));
	zassert_ok(deliver(&permitted));
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_NONE);
}

/* What a Data indication carries besides its type. */
struct data_spec {
	const struct net_sockaddr *peer;
	/* An XOR-PEER-ADDRESS value to add as it is, 20 bytes. */
	const uint8_t *peer_raw;
	bool has_data;
	const uint8_t *data;
	size_t data_len;
	/* The type of one more attribute, with four bytes of value; 0 for none. */
	uint16_t extra_attr;
};

/* Build a Data indication of the server into the response buffer. Returns the length. */
static size_t data_indication(const struct data_spec *spec)
{
	static const uint8_t txid[STUN_TXID_SIZE] = {4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4};
	uint8_t value[sizeof(uint32_t)] = {0};
	struct stun_builder b = {0};
	int len = 0;

	zassert_ok(stun_builder_init(&b, response, sizeof(response),
				     stun_msg_type_compose(TURN_METHOD_DATA, STUN_CLASS_INDICATION),
				     txid));
	if (spec->peer != NULL) {
		zassert_ok(stun_add_xor_address(&b, TURN_ATTR_XOR_PEER_ADDRESS, spec->peer));
	}
	if (spec->peer_raw != NULL) {
		zassert_ok(stun_add_attr(&b, TURN_ATTR_XOR_PEER_ADDRESS, spec->peer_raw, 20U));
	}
	if (spec->has_data) {
		zassert_ok(stun_add_attr(&b, TURN_ATTR_DATA, spec->data, spec->data_len));
	}
	if (spec->extra_attr != 0U) {
		zassert_ok(stun_add_attr(&b, spec->extra_attr, value, sizeof(value)));
	}
	len = stun_finish_plain(&b);
	zassert_true(len > 0, "the indication is not built (%d)", len);
	return (size_t)len;
}

/* A Send indication carries the peer with its port, the data and FINGERPRINT,
 * and no credentials. It goes to any port of an IP address with a permission
 * in force, and to no other IP address.
 */
ZTEST(turn, test_send_indication)
{
	static const uint8_t txid[STUN_TXID_SIZE] = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage other;
	struct net_sockaddr_storage got;
	uint8_t buf[MSG_SIZE] = {0};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};
	int len = 0;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	addr_set_ipv4(&other, 11U, 5000U);
	allocate_md5();
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid, 0U,
				      buf, sizeof(buf)),
		      -EPERM);
	permit(net_sad(&peer), 0U);

	len = turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid, 1000U, buf,
			      sizeof(buf));
	zassert_true(len > 0, "no indication (%d)", len);
	zassert_ok(stun_parse(buf, (size_t)len, &m));
	zassert_equal(m.type, stun_msg_type_compose(TURN_METHOD_SEND, STUN_CLASS_INDICATION));
	zassert_mem_equal(m.txid, txid, sizeof(txid));
	zassert_ok(stun_get_xor_address(&m, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&got)));
	zassert_true(net_sockaddr_cmp(net_sad(&got), net_sad(&peer)));
	zassert_ok(stun_find_attr(&m, TURN_ATTR_DATA, &value, &value_len));
	zassert_equal(value_len, sizeof(payload));
	zassert_mem_equal(value, payload, sizeof(payload));
	zassert_true(m.has_fingerprint);
	zassert_ok(stun_verify_fingerprint(&m));
	zassert_false(m.has_integrity);
	zassert_false(m.has_integrity_sha256);
	zassert_is_null(m.username);

	addr_set_ipv4(&peer, 10U, 6000U);
	len = turn_send_build(&alloc, net_sad(&peer), NULL, 0U, txid, 1000U, buf, sizeof(buf));
	zassert_true(len > 0, "no indication (%d)", len);
	zassert_ok(stun_parse(buf, (size_t)len, &m));
	zassert_ok(stun_find_attr(&m, TURN_ATTR_DATA, &value, &value_len));
	zassert_equal(value_len, 0U);

	zassert_equal(turn_send_build(&alloc, net_sad(&other), payload, sizeof(payload), txid,
				      1000U, buf, sizeof(buf)),
		      -EPERM);
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid,
				      PERMISSION_LIFETIME_MS, buf, sizeof(buf)),
		      -EPERM);
}

/* Data goes out while a request is in flight and after a 438, and not after
 * the allocation is deleted. Arguments the indication cannot take are refused.
 */
ZTEST(turn, test_send_indication_states)
{
	static const uint8_t txid[STUN_TXID_SIZE] = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
	const struct response_spec stale = {
		.error_code = 438U,
		.realm = REALM,
		.nonce = "a-new-nonce-of-the-server",
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec released = {
		.has_lifetime = true,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer;
	uint8_t buf[MSG_SIZE] = {0};
	int len = 0;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	permit(net_sad(&peer), 0U);

	zassert_equal(turn_send_build(NULL, net_sad(&peer), payload, sizeof(payload), txid, 0U, buf,
				      sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_send_build(&alloc, NULL, payload, sizeof(payload), txid, 0U, buf,
				      sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), NULL, 1U, txid, 0U, buf, sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), payload, UINT16_MAX + 1U, txid, 0U,
				      buf, sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), NULL, 0U,
				      buf, sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid, 0U,
				      NULL, sizeof(buf)),
		      -EINVAL);
	len = turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid, 0U, buf,
			      sizeof(buf));
	zassert_true(len > 0, "no indication (%d)", len);
	for (size_t size = 0U; size < (size_t)len; size++) {
		zassert_true(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid,
					     0U, buf, size) < 0,
			     "an indication in %zu bytes", size);
	}

	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, 0U, &step));
	zassert_true(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid, 0U,
				     buf, sizeof(buf)) > 0);
	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_true(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid, 0U,
				     buf, sizeof(buf)) > 0);

	memset(&alloc, 0, sizeof(alloc));
	allocate_md5();
	permit(net_sad(&peer), 0U);
	zassert_ok(turn_refresh_start(&alloc, 0U, txid2, 0U, &step));
	zassert_ok(deliver(&released));
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid, 0U,
				      buf, sizeof(buf)),
		      -EPERM);
}

/* A Data indication from a peer with a permission, on any port of its IP
 * address, gives the peer and the data, which stays in the datagram. Empty data
 * and an unknown comprehension-optional attribute are taken.
 */
ZTEST(turn, test_data_indication)
{
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage sender;
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	addr_set_ipv4(&sender, 10U, 6000U);
	allocate_md5();
	permit(net_sad(&peer), 0U);

	len = data_indication(&(struct data_spec){
		.peer = net_sad(&sender),
		.has_data = true,
		.data = payload,
		.data_len = sizeof(payload),
		.extra_attr = 0x8030U,
	});
	zassert_ok(turn_data_parse(&alloc, net_sad(&server), response, len, 1000U, &got, &data,
				   &data_len));
	zassert_true(net_sockaddr_cmp(net_sad(&got), net_sad(&sender)));
	zassert_equal(data_len, sizeof(payload));
	zassert_mem_equal(data, payload, sizeof(payload));
	zassert_true(data > response && data < response + len);

	len = data_indication(&(struct data_spec){
		.peer = net_sad(&sender),
		.has_data = true,
	});
	zassert_ok(turn_data_parse(&alloc, net_sad(&server), response, len, 1000U, &got, &data,
				   &data_len));
	zassert_equal(data_len, 0U);
}

/* A permission is in force only until the allocation runs out: after that no
 * Send indication is built and no Data indication is taken, and a Refresh
 * transaction that succeeds brings the permission back.
 */
ZTEST(turn, test_permissions_end_with_the_allocation)
{
	static const uint8_t txid[STUN_TXID_SIZE] = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 600U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const uint32_t permit_ms = 400U * MSEC_PER_SEC;
	const uint32_t end_ms = 600U * MSEC_PER_SEC;
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	uint8_t buf[MSG_SIZE] = {0};
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	zassert_equal(alloc.expires_ms, end_ms);
	permit(net_sad(&peer), permit_ms);
	zassert_equal(alloc.permissions[0].expires_ms, permit_ms + PERMISSION_LIFETIME_MS);
	len = data_indication(&(struct data_spec){
		.peer = net_sad(&peer),
		.has_data = true,
		.data = payload,
		.data_len = sizeof(payload),
	});

	zassert_true(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid,
				     end_ms - 1U, buf, sizeof(buf)) > 0);
	zassert_ok(turn_data_parse(&alloc, net_sad(&server), response, len, end_ms - 1U, &got,
				   &data, &data_len));

	zassert_equal(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid,
				      end_ms, buf, sizeof(buf)),
		      -EPERM);
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, end_ms, &got, &data,
				      &data_len),
		      -EPERM);

	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, end_ms, &step));
	zassert_ok(deliver(&refreshed));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_true(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid,
				     end_ms + 1U, buf, sizeof(buf)) > 0);
}

/* Data indications that are refused: from elsewhere than the server, without
 * the peer or the data, an ICMP report, with a comprehension-required attribute
 * nobody understands, with a broken FINGERPRINT, and from an IP address
 * without a permission in force, before its permission is granted included.
 */
ZTEST(turn, test_data_indication_refused)
{
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage other;
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	addr_set_ipv4(&other, 11U, 5000U);
	allocate_md5();
	zassert_ok(turn_create_permission_start(&alloc, net_sad(&peer), txid3, 0U, &step));
	len = data_indication(&(struct data_spec){
		.peer = net_sad(&peer), .has_data = true, .data = payload,
		.data_len = sizeof(payload),
	});
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -EPERM);
	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));

	len = data_indication(&(struct data_spec){
		.peer = net_sad(&peer), .has_data = true, .data = payload,
		.data_len = sizeof(payload),
	});
	zassert_equal(turn_data_parse(&alloc, net_sad(&peer), response, len, 0U, &got, &data,
				      &data_len),
		      -EACCES);
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len,
				      PERMISSION_LIFETIME_MS, &got, &data, &data_len),
		      -EPERM);
	response[len - 1U] ^= 0x01U;
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -EBADMSG);

	len = data_indication(&(struct data_spec){.has_data = true, .data = payload,
						  .data_len = sizeof(payload)});
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -EBADMSG);
	len = data_indication(&(struct data_spec){.peer = net_sad(&peer)});
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -EBADMSG);
	/* ICMP (RFC 8656 section 18.13) in place of DATA. */
	len = data_indication(&(struct data_spec){.peer = net_sad(&peer), .extra_attr = 0x8004U});
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -EBADMSG);
	len = data_indication(&(struct data_spec){
		.peer = net_sad(&peer), .has_data = true, .data = payload,
		.data_len = sizeof(payload), .extra_attr = 0x0030U,
	});
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -EBADMSG);
	len = data_indication(&(struct data_spec){
		.peer = net_sad(&other), .has_data = true, .data = payload,
		.data_len = sizeof(payload),
	});
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -EPERM);

	zassert_equal(turn_data_parse(NULL, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -EINVAL);
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, NULL, &data,
				      &data_len),
		      -EINVAL);
}

/* Each datagram from the server goes to turn_data_parse() first and, on
 * -ENOENT, to turn_allocation_on_datagram(): a Data indication with no
 * transaction in flight and with one, and the response to a Refresh request.
 */
ZTEST(turn, test_datagram_routing)
{
	static const uint8_t txid[STUN_TXID_SIZE] = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 600U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage got;
	uint8_t buf[MSG_SIZE] = {0};
	const uint8_t *data = NULL;
	size_t data_len = 0U;
	size_t len = 0U;
	int send_len = 0;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	permit(net_sad(&peer), 0U);

	len = data_indication(&(struct data_spec){
		.peer = net_sad(&peer), .has_data = true, .data = payload,
		.data_len = sizeof(payload),
	});
	zassert_ok(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				   &data_len));
	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len),
		      -EALREADY);

	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, 0U, &step));
	zassert_ok(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				   &data_len));
	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len),
		      -ENOENT);

	len = respond(&refreshed);
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -ENOENT);
	zassert_ok(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);

	send_len = turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid, 0U, buf,
				   sizeof(buf));
	zassert_true(send_len > 0, "no indication (%d)", send_len);
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), buf, (size_t)send_len, 0U, &got,
				      &data, &data_len),
		      -ENOENT);
}

/* The attributes of an indication fit the 16-bit Length of the header: with an
 * IPv4 peer, DATA and FINGERPRINT, 65508 bytes of data do, one more does not.
 */
ZTEST(turn, test_send_indication_length)
{
	static const uint8_t txid[STUN_TXID_SIZE] = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
	static uint8_t data[65509];
	static uint8_t buf[STUN_HEADER_SIZE + 65536];
	struct net_sockaddr_storage peer;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	permit(net_sad(&peer), 0U);
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), data, sizeof(data) - 1U, txid, 0U,
				      buf, sizeof(buf)),
		      STUN_HEADER_SIZE + 65532);
	zassert_equal(turn_send_build(&alloc, net_sad(&peer), data, sizeof(data), txid, 0U, buf,
				      sizeof(buf)),
		      -EMSGSIZE);
}

/* Send and Data with an IPv6 peer on an IPv6 relayed address. */
ZTEST(turn, test_send_and_data_ipv6)
{
	static const uint8_t txid[STUN_TXID_SIZE] = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
	struct response_spec success = allocate_success(md5_key, sizeof(md5_key), false);
	struct net_sockaddr_in6 relayed6;
	struct net_sockaddr_in6 peer6;
	struct net_sockaddr_storage got;
	uint8_t buf[MSG_SIZE] = {0};
	const uint8_t *data = NULL;
	size_t data_len = 0U;
	struct stun_msg m = {0};
	size_t len = 0U;
	int send_len = 0;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);
	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv6(&relayed6, 2U, 49152U);
	addr_set_ipv6(&peer6, 10U, 5000U);
	success.relayed = (const struct net_sockaddr *)&relayed6;
	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&success));
	permit((const struct net_sockaddr *)&peer6, 0U);

	send_len = turn_send_build(&alloc, (const struct net_sockaddr *)&peer6, payload,
				   sizeof(payload), txid, 0U, buf, sizeof(buf));
	zassert_true(send_len > 0, "no indication (%d)", send_len);
	zassert_ok(stun_parse(buf, (size_t)send_len, &m));
	zassert_ok(stun_get_xor_address(&m, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&got)));
	zassert_true(net_sockaddr_cmp(net_sad(&got), (const struct net_sockaddr *)&peer6));

	len = data_indication(&(struct data_spec){
		.peer = (const struct net_sockaddr *)&peer6, .has_data = true, .data = payload,
		.data_len = sizeof(payload),
	});
	zassert_ok(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				   &data_len));
	zassert_true(net_sockaddr_cmp(net_sad(&got), (const struct net_sockaddr *)&peer6));
	zassert_equal(data_len, sizeof(payload));
}

/* A Data indication with an IPv6 peer is refused as malformed by a build
 * without IPv6, and for want of a permission by one with it.
 */
ZTEST(turn, test_data_indication_ipv6_peer)
{
	static const uint8_t peer_raw[20] = {0x00, 0x02, 0x12, 0x34, [19] = 0x01};
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_md5();
	len = data_indication(&(struct data_spec){
		.peer_raw = peer_raw, .has_data = true, .data = payload,
		.data_len = sizeof(payload),
	});
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      IS_ENABLED(CONFIG_NET_IPV6) ? -EPERM : -EBADMSG);
}

/* Channels as RFC 8656 numbers them: the tests write and read them under these
 * numbers, not under the names of turn.h.
 */
#define WIRE_METHOD_CHANNEL_BIND 0x009U
#define WIRE_ATTR_CHANNEL_NUMBER 0x000CU
#define WIRE_CHANNEL_FIRST       0x4000U
/* How long a channel binding lasts and how long after that its entry keeps its
 * peer, in milliseconds (RFC 8656 section 12).
 */
#define CHANNEL_LIFETIME_MS      600000U
#define CHANNEL_REUSE_WAIT_MS    300000U

/* Bind a channel to the peer, the transaction starting at now_ms. */
static void bind_channel(const struct net_sockaddr *peer, uint32_t now_ms)
{
	const struct response_spec bound = {
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};

	zassert_ok(turn_channel_bind_start(&alloc, peer, txid3, now_ms, &step));
	zassert_ok(deliver(&bound));
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_NONE);
}

/* Write a ChannelData message of the server into the response buffer, with
 * pad_len bytes after the data. Returns the length of the datagram.
 */
static size_t channel_data(uint16_t number, const uint8_t *data, uint16_t data_len, size_t pad_len)
{
	sys_put_be16(number, response);
	sys_put_be16(data_len, response + 2U);
	memcpy(response + 4U, data, data_len);
	memset(response + 4U + data_len, 0, pad_len);
	return 4U + data_len + pad_len;
}

/* A channel for a peer: the request carries the number of the first entry, the
 * address and port of the peer and the credentials, and the success response
 * puts the peer into the entry for 600 seconds and its permission into the
 * table for 300 seconds, both from the start of the transaction. Another port
 * of the same IP address gets the next channel and the same permission; the
 * first peer keeps its channel when it is bound again. A success response that
 * carries CHANNEL-NUMBER is taken.
 */
ZTEST(turn, test_channel_bind)
{
	static const uint8_t first[] = {0x40, 0x00, 0x00, 0x00};
	static const uint8_t second[] = {0x40, 0x01, 0x00, 0x00};
	struct net_sockaddr_storage peer_a;
	struct net_sockaddr_storage peer_b;
	struct net_sockaddr_storage got;
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer_a, 10U, 5000U);
	addr_set_ipv4(&peer_b, 10U, 6000U);
	allocate_md5();
	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer_a), txid3, 1000U, &step));
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);
	zassert_equal(step.action, STUN_TXN_SEND);
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type, stun_msg_type_compose(WIRE_METHOD_CHANNEL_BIND, STUN_CLASS_REQUEST));
	zassert_ok(stun_find_attr(&m, WIRE_ATTR_CHANNEL_NUMBER, &value, &value_len));
	zassert_mem_equal(value, first, sizeof(first));
	zassert_equal(value_len, sizeof(first));
	zassert_ok(stun_get_xor_address(&m, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&got)));
	zassert_true(net_sockaddr_cmp(net_sad(&got), net_sad(&peer_a)));
	zassert_ok(stun_verify_integrity(&m, md5_key, sizeof(md5_key)));
	zassert_equal(alloc.channels[0].peer.ss_family, NET_AF_UNSPEC);

	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_ok(turn_allocation_next_step(&alloc, 1000U, &step));
	zassert_equal(step.action, STUN_TXN_DONE);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.channels[0].peer), net_sad(&peer_a)));
	zassert_equal(alloc.channels[0].expires_ms, 1000U + CHANNEL_LIFETIME_MS);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.permissions[0].peer), net_sad(&peer_a)));
	zassert_equal(alloc.permissions[0].expires_ms, 1000U + PERMISSION_LIFETIME_MS);

	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer_b), txid1, 2000U, &step));
	zassert_true(request_has(WIRE_ATTR_CHANNEL_NUMBER, &value, &value_len));
	zassert_mem_equal(value, second, sizeof(second));
	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.channels[1].peer), net_sad(&peer_b)));
	zassert_equal(alloc.channels[1].expires_ms, 2000U + CHANNEL_LIFETIME_MS);
	zassert_equal(alloc.permissions[0].expires_ms, 2000U + PERMISSION_LIFETIME_MS);
	zassert_equal(alloc.permissions[1].peer.ss_family, NET_AF_UNSPEC);

	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer_a), txid2, 3000U, &step));
	zassert_true(request_has(WIRE_ATTR_CHANNEL_NUMBER, &value, &value_len));
	zassert_mem_equal(value, first, sizeof(first));
	zassert_ok(deliver(&(struct response_spec){
		.key = md5_key,
		.key_len = sizeof(md5_key),
		.extra_attr = WIRE_ATTR_CHANNEL_NUMBER,
	}));
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_NONE);
	zassert_equal(alloc.channels[0].expires_ms, 3000U + CHANNEL_LIFETIME_MS);
	zassert_equal(alloc.channels[1].expires_ms, 2000U + CHANNEL_LIFETIME_MS);
}

/* A refused binding and a timeout leave the allocation in ALLOCATED, without
 * an entry and without a permission: the step and fail tell the outcome. A 437
 * means the allocation is gone with its channel bindings.
 */
ZTEST(turn, test_channel_bind_fails)
{
	const struct response_spec bad_request = {
		.error_code = 400U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const struct response_spec mismatch = {
		.error_code = 437U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer_a;
	struct net_sockaddr_storage peer_b;
	uint32_t now_ms = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer_a, 10U, 5000U);
	addr_set_ipv4(&peer_b, 11U, 5000U);
	allocate_md5();
	bind_channel(net_sad(&peer_a), 0U);

	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer_b), txid1, 0U, &step));
	zassert_ok(deliver(&bad_request));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_ERROR_RESPONSE);
	zassert_equal(alloc.error_code, 400U);
	zassert_ok(turn_allocation_next_step(&alloc, 0U, &step));
	zassert_equal(step.action, STUN_TXN_FAILED);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.channels[0].peer), net_sad(&peer_a)));
	zassert_equal(alloc.channels[1].peer.ss_family, NET_AF_UNSPEC);
	zassert_equal(alloc.permissions[1].peer.ss_family, NET_AF_UNSPEC);

	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer_b), txid1, now_ms, &step));
	for (int i = 0; i < 100 && alloc.state == TURN_ALLOCATION_IN_FLIGHT; i++) {
		zassert_ok(turn_allocation_next_step(&alloc, now_ms, &step));
		if (step.action == STUN_TXN_WAIT) {
			now_ms = step.wait_until_ms;
		}
	}
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(alloc.fail, TURN_ALLOCATION_FAIL_TIMEOUT);
	zassert_equal(step.action, STUN_TXN_FAILED);
	zassert_equal(alloc.channels[1].peer.ss_family, NET_AF_UNSPEC);
	zassert_equal(alloc.permissions[1].peer.ss_family, NET_AF_UNSPEC);

	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer_b), txid1, now_ms, &step));
	zassert_ok(deliver(&mismatch));
	zassert_equal(alloc.state, TURN_ALLOCATION_FAILED);
	zassert_equal(alloc.error_code, 437U);
	zassert_equal(alloc.channels[0].peer.ss_family, NET_AF_UNSPEC);
	zassert_equal(alloc.permissions[0].peer.ss_family, NET_AF_UNSPEC);
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&peer_a), txid3, now_ms, &step),
		      -EPERM);
}

/* A 438 to a ChannelBind request: the same request, with the channel and the
 * peer, goes out again with the new nonce, and the binding counts from that
 * one.
 */
ZTEST(turn, test_channel_bind_stale_nonce)
{
	static const uint8_t second[] = {0x40, 0x01, 0x00, 0x00};
	const struct response_spec stale = {
		.error_code = 438U,
		.realm = REALM,
		.nonce = "a-new-nonce-of-the-server",
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer_a;
	struct net_sockaddr_storage peer_b;
	struct net_sockaddr_storage got;
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg m = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer_a, 10U, 5000U);
	addr_set_ipv4(&peer_b, 11U, 5000U);
	allocate_md5();
	bind_channel(net_sad(&peer_a), 0U);
	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer_b), txid3, 1000U, &step));
	zassert_ok(deliver(&stale));
	zassert_equal(alloc.state, TURN_ALLOCATION_CHALLENGED);
	zassert_ok(turn_allocation_authenticate(&alloc, NULL, NULL, txid1, 5000U, &step));
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_equal(m.type, stun_msg_type_compose(WIRE_METHOD_CHANNEL_BIND, STUN_CLASS_REQUEST));
	zassert_ok(stun_find_attr(&m, WIRE_ATTR_CHANNEL_NUMBER, &value, &value_len));
	zassert_mem_equal(value, second, sizeof(second));
	zassert_ok(stun_get_xor_address(&m, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&got)));
	zassert_true(net_sockaddr_cmp(net_sad(&got), net_sad(&peer_b)));
	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.channels[1].peer), net_sad(&peer_b)));
	zassert_equal(alloc.channels[1].expires_ms, 5000U + CHANNEL_LIFETIME_MS);
	zassert_equal(alloc.permissions[1].expires_ms, 5000U + PERMISSION_LIFETIME_MS);
}

/* A full table takes no other peer, also while a binding that has run out
 * keeps its entry: for 300 seconds only its own peer is bound again, to the
 * same channel. After that the entry and its channel go to another peer. A
 * peer whose IP address finds no room among the permissions is not bound.
 */
ZTEST(turn, test_channel_entries)
{
	static const uint8_t first[] = {0x40, 0x00, 0x00, 0x00};
	const uint32_t free_ms = CHANNEL_LIFETIME_MS + CHANNEL_REUSE_WAIT_MS;
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage other;
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	allocate_md5();
	for (uint16_t i = 0U; i < CONFIG_TURN_MAX_CHANNELS; i++) {
		addr_set_ipv4(&peer, 10U, 5000U + i);
		bind_channel(net_sad(&peer), 0U);
	}
	addr_set_ipv4(&other, 10U, 9000U);
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&other), txid3, 1000U, &step),
		      -ENOSPC);
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&other), txid3, free_ms - 1U, &step),
		      -ENOSPC);

	addr_set_ipv4(&peer, 10U, 5000U);
	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer), txid3, free_ms - 1U, &step));
	zassert_true(request_has(WIRE_ATTR_CHANNEL_NUMBER, &value, &value_len));
	zassert_mem_equal(value, first, sizeof(first));
	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));
	zassert_equal(alloc.channels[0].expires_ms, free_ms - 1U + CHANNEL_LIFETIME_MS);

	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&other), txid3, free_ms, &step));
	zassert_true(request_has(WIRE_ATTR_CHANNEL_NUMBER, &value, &value_len));
	zassert_equal(sys_get_be16(value), WIRE_CHANNEL_FIRST + 1U);
	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.channels[1].peer), net_sad(&other)));

	memset(&alloc, 0, sizeof(alloc));
	allocate_md5();
	for (uint8_t i = 0U; i < CONFIG_TURN_MAX_PERMISSIONS; i++) {
		addr_set_ipv4(&peer, 10U + i, 5000U);
		permit(net_sad(&peer), 0U);
	}
	addr_set_ipv4(&other, 100U, 5000U);
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&other), txid3, 1000U, &step),
		      -ENOSPC);
	zassert_equal(alloc.channels[0].peer.ss_family, NET_AF_UNSPEC);
}

/* Arguments a ChannelBind request cannot take are refused, and deleting the
 * allocation lets its channel bindings go.
 */
ZTEST(turn, test_channel_bind_arguments)
{
	const struct response_spec released = {
		.has_lifetime = true,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer;
	struct net_sockaddr_in6 peer6 = {.sin6_family = NET_AF_INET6, .sin6_port = 1U};
	struct stun_txn_step other = {0};

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&peer), txid3, 0U, &step), -EPERM);
	allocate_md5();
	zassert_equal(turn_channel_bind_start(NULL, net_sad(&peer), txid3, 0U, &step), -EINVAL);
	zassert_equal(turn_channel_bind_start(&alloc, NULL, txid3, 0U, &step), -EINVAL);
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&peer), NULL, 0U, &step), -EINVAL);
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&peer), txid3, 0U, NULL), -EINVAL);
	zassert_equal(turn_channel_bind_start(&alloc, (struct net_sockaddr *)&peer6, txid3, 0U,
					      &step),
		      -EINVAL);

	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer), txid3, 0U, &step));
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&peer), txid3, 0U, &other),
		      -EALREADY);
	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));

	zassert_ok(turn_refresh_start(&alloc, 0U, txid2, 0U, &step));
	zassert_ok(deliver(&released));
	zassert_equal(alloc.state, TURN_ALLOCATION_RELEASED);
	zassert_equal(alloc.channels[0].peer.ss_family, NET_AF_UNSPEC);
	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&peer), txid3, 0U, &step), -EPERM);
}

/* A ChannelData message to the peer of a channel: the number, the length and
 * the data, without padding. One is built for the address and port the channel
 * is bound to only, with or without data, and with a transaction in flight.
 */
ZTEST(turn, test_channel_data_build)
{
	static const uint8_t message[] = {0x40, 0x01, 0x00, 0x05, 'h', 'e', 'l', 'l', 'o'};
	static const uint8_t empty[] = {0x40, 0x01, 0x00, 0x00};
	struct net_sockaddr_storage peer_a;
	struct net_sockaddr_storage peer_b;
	struct net_sockaddr_storage unbound;
	uint8_t buf[sizeof(message) + 1U];
	int len = 0;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer_a, 10U, 5000U);
	addr_set_ipv4(&peer_b, 10U, 6000U);
	addr_set_ipv4(&unbound, 10U, 7000U);
	allocate_md5();
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer_b), payload, sizeof(payload),
					      0U, buf, sizeof(buf)),
		      -EPERM);
	bind_channel(net_sad(&peer_a), 0U);
	bind_channel(net_sad(&peer_b), 0U);

	memset(buf, 0xAA, sizeof(buf));
	len = turn_channel_data_build(&alloc, net_sad(&peer_b), payload, sizeof(payload), 0U, buf,
				      sizeof(buf));
	zassert_equal(len, sizeof(message));
	zassert_mem_equal(buf, message, sizeof(message));
	zassert_equal(buf[sizeof(message)], 0xAA);

	len = turn_channel_data_build(&alloc, net_sad(&peer_b), NULL, 0U, 0U, buf, sizeof(buf));
	zassert_equal(len, sizeof(empty));
	zassert_mem_equal(buf, empty, sizeof(empty));

	zassert_equal(turn_channel_data_build(&alloc, net_sad(&unbound), payload, sizeof(payload),
					      0U, buf, sizeof(buf)),
		      -EPERM);
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer_b), payload, sizeof(payload),
					      0U, buf, sizeof(message) - 1U),
		      -EMSGSIZE);
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer_b), payload, sizeof(payload),
					      0U, buf, 3U),
		      -EMSGSIZE);
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer_b), payload, sizeof(payload),
					      0U, buf, sizeof(message)),
		      sizeof(message));

	zassert_equal(turn_channel_data_build(NULL, net_sad(&peer_b), payload, sizeof(payload), 0U,
					      buf, sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_channel_data_build(&alloc, NULL, payload, sizeof(payload), 0U, buf,
					      sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer_b), payload, sizeof(payload),
					      0U, NULL, sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer_b), NULL, 1U, 0U, buf,
					      sizeof(buf)),
		      -EINVAL);
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer_b), payload, 65536U, 0U, buf,
					      sizeof(buf)),
		      -EINVAL);

	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, 0U, &step));
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer_b), payload, sizeof(payload),
					      0U, buf, sizeof(buf)),
		      sizeof(message));
}

/* A ChannelData message of the server gives the peer of its channel and the
 * data, with or without bytes after the data. One that is not from the server,
 * is cut short, or is on a channel without a binding is refused, and so is one
 * that arrives before the ChannelBind transaction has succeeded.
 */
ZTEST(turn, test_channel_data_parse)
{
	struct net_sockaddr_storage peer_a;
	struct net_sockaddr_storage peer_b;
	struct net_sockaddr_storage elsewhere;
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer_a, 10U, 5000U);
	addr_set_ipv4(&peer_b, 11U, 6000U);
	addr_set_ipv4(&elsewhere, 9U, 3478U);
	allocate_md5();
	bind_channel(net_sad(&peer_a), 0U);

	zassert_ok(turn_channel_bind_start(&alloc, net_sad(&peer_b), txid1, 0U, &step));
	len = channel_data(WIRE_CHANNEL_FIRST + 1U, payload, sizeof(payload), 0U);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      &data, &data_len),
		      -EPERM);
	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));

	len = channel_data(WIRE_CHANNEL_FIRST + 1U, payload, sizeof(payload), 0U);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					   &data, &data_len));
	zassert_true(net_sockaddr_cmp(net_sad(&got), net_sad(&peer_b)));
	zassert_equal(data_len, sizeof(payload));
	zassert_mem_equal(data, payload, sizeof(payload));
	zassert_equal_ptr(data, response + 4U);

	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 3U);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					   &data, &data_len));
	zassert_true(net_sockaddr_cmp(net_sad(&got), net_sad(&peer_a)));
	zassert_equal(data_len, sizeof(payload));

	len = channel_data(WIRE_CHANNEL_FIRST, payload, 0U, 0U);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					   &data, &data_len));
	zassert_equal(data_len, 0U);

	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&elsewhere), response, len, 0U, &got,
					      &data, &data_len),
		      -EACCES);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len - 1U, 0U,
					      &got, &data, &data_len),
		      -EBADMSG);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, 3U, 0U, &got,
					      &data, &data_len),
		      -EBADMSG);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, 0U, 0U, &got,
					      &data, &data_len),
		      -ENOENT);

	len = channel_data(WIRE_CHANNEL_FIRST + 2U, payload, sizeof(payload), 0U);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      &data, &data_len),
		      -EPERM);
	len = channel_data(0x4FFFU, payload, sizeof(payload), 0U);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      &data, &data_len),
		      -EPERM);
	len = channel_data(0x5000U, payload, sizeof(payload), 0U);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      &data, &data_len),
		      -ENOENT);
	len = channel_data(0x3FFFU, payload, sizeof(payload), 0U);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      &data, &data_len),
		      -ENOENT);

	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);
	zassert_equal(turn_channel_data_parse(NULL, net_sad(&server), response, len, 0U, &got,
					      &data, &data_len),
		      -EINVAL);
	zassert_equal(turn_channel_data_parse(&alloc, NULL, response, len, 0U, &got, &data,
					      &data_len),
		      -EINVAL);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), NULL, len, 0U, &got, &data,
					      &data_len),
		      -EINVAL);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, NULL,
					      &data, &data_len),
		      -EINVAL);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      NULL, &data_len),
		      -EINVAL);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      &data, NULL),
		      -EINVAL);
}

/* The data of a channel passes while its binding, the permission of its peer
 * and the allocation are all in force. A ChannelBind transaction refreshes the
 * first two, a CreatePermission transaction the permission alone.
 */
ZTEST(turn, test_channel_runs_out)
{
	static const uint8_t txid[STUN_TXID_SIZE] = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5};
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 3600U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const uint32_t permit_ms = 400U * MSEC_PER_SEC;
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	uint8_t buf[MSG_SIZE] = {0};
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	zassert_equal(alloc.expires_ms, 600U * MSEC_PER_SEC);
	bind_channel(net_sad(&peer), 0U);
	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);

	/* The permission of the peer runs out before the binding. */
	zassert_true(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					     PERMISSION_LIFETIME_MS - 1U, buf, sizeof(buf)) > 0);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len,
					   PERMISSION_LIFETIME_MS - 1U, &got, &data, &data_len));
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					      PERMISSION_LIFETIME_MS, buf, sizeof(buf)),
		      -EPERM);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len,
					      PERMISSION_LIFETIME_MS, &got, &data, &data_len),
		      -EPERM);

	/* The allocation runs out with the binding and a new permission in force. */
	permit(net_sad(&peer), permit_ms);
	zassert_true(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					     alloc.expires_ms - 1U, buf, sizeof(buf)) > 0);
	zassert_ok(turn_refresh_start(&alloc, 3600U, txid2, alloc.expires_ms - 1U, &step));
	zassert_ok(deliver(&refreshed));
	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);

	/* The binding runs out with the permission and the allocation in force. */
	zassert_true(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					     CHANNEL_LIFETIME_MS - 1U, buf, sizeof(buf)) > 0);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len,
					   CHANNEL_LIFETIME_MS - 1U, &got, &data, &data_len));
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					      CHANNEL_LIFETIME_MS, buf, sizeof(buf)),
		      -EPERM);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len,
					      CHANNEL_LIFETIME_MS, &got, &data, &data_len),
		      -EPERM);
	zassert_true(turn_send_build(&alloc, net_sad(&peer), payload, sizeof(payload), txid,
				     CHANNEL_LIFETIME_MS, buf, sizeof(buf)) > 0);

	/* Bound again, the channel carries data for 600 seconds more. */
	bind_channel(net_sad(&peer), CHANNEL_LIFETIME_MS);
	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);
	zassert_true(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					     CHANNEL_LIFETIME_MS + 1U, buf, sizeof(buf)) > 0);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len,
					   CHANNEL_LIFETIME_MS + 1U, &got, &data, &data_len));
}

/* The channels end with the allocation: once it has run out, no ChannelData
 * message is built or taken, and a Refresh transaction that succeeds brings
 * the binding back.
 */
ZTEST(turn, test_channels_end_with_the_allocation)
{
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 600U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	const uint32_t bind_ms = 400U * MSEC_PER_SEC;
	const uint32_t end_ms = 600U * MSEC_PER_SEC;
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	uint8_t buf[MSG_SIZE] = {0};
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	zassert_equal(alloc.expires_ms, end_ms);
	bind_channel(net_sad(&peer), bind_ms);
	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);

	zassert_true(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					     end_ms - 1U, buf, sizeof(buf)) > 0);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len, end_ms - 1U,
					   &got, &data, &data_len));
	zassert_equal(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					      end_ms, buf, sizeof(buf)),
		      -EPERM);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, end_ms,
					      &got, &data, &data_len),
		      -EPERM);

	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, end_ms, &step));
	zassert_ok(deliver(&refreshed));
	zassert_true(turn_channel_data_build(&alloc, net_sad(&peer), payload, sizeof(payload),
					     end_ms, buf, sizeof(buf)) > 0);
	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len, end_ms, &got,
					   &data, &data_len));
}

/* A ChannelData message is no Data indication and no response, and neither of
 * those is a ChannelData message: each parser returns -ENOENT for what is not
 * its own.
 */
ZTEST(turn, test_channel_datagram_routing)
{
	const struct response_spec refreshed = {
		.has_lifetime = true,
		.lifetime_s = 600U,
		.key = md5_key,
		.key_len = sizeof(md5_key),
	};
	struct net_sockaddr_storage peer;
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv4(&peer, 10U, 5000U);
	allocate_md5();
	bind_channel(net_sad(&peer), 0U);

	zassert_ok(turn_refresh_start(&alloc, 600U, txid2, 0U, &step));
	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					   &data, &data_len));
	zassert_equal(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				      &data_len),
		      -ENOENT);
	zassert_equal(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len),
		      -ENOENT);
	zassert_equal(alloc.state, TURN_ALLOCATION_IN_FLIGHT);

	len = data_indication(&(struct data_spec){
		.peer = net_sad(&peer), .has_data = true, .data = payload,
		.data_len = sizeof(payload),
	});
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      &data, &data_len),
		      -ENOENT);
	zassert_ok(turn_data_parse(&alloc, net_sad(&server), response, len, 0U, &got, &data,
				   &data_len));

	len = respond(&refreshed);
	zassert_equal(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					      &data, &data_len),
		      -ENOENT);
	zassert_ok(turn_allocation_on_datagram(&alloc, net_sad(&server), response, len));
	zassert_equal(alloc.state, TURN_ALLOCATION_ALLOCATED);
}

/* A channel for an IPv6 peer on an IPv6 relayed address: the request, the
 * message to the peer and the one from it.
 */
ZTEST(turn, test_channel_ipv6)
{
	struct response_spec success = allocate_success(md5_key, sizeof(md5_key), false);
	struct net_sockaddr_in6 relayed6;
	struct net_sockaddr_in6 peer6;
	struct net_sockaddr_storage peer4;
	struct net_sockaddr_storage got;
	const uint8_t *data = NULL;
	uint8_t buf[MSG_SIZE] = {0};
	struct stun_msg m = {0};
	size_t data_len = 0U;
	size_t len = 0U;

	Z_TEST_SKIP_IFNDEF(CONFIG_NET_IPV6);
	Z_TEST_SKIP_IFNDEF(CONFIG_PSA_WANT_ALG_MD5);

	addr_set_ipv6(&relayed6, 2U, 49152U);
	addr_set_ipv6(&peer6, 10U, 5000U);
	addr_set_ipv4(&peer4, 10U, 5000U);
	success.relayed = (const struct net_sockaddr *)&relayed6;
	allocate_until_authenticated(NONCE, NULL, 0U);
	zassert_ok(deliver(&success));

	zassert_equal(turn_channel_bind_start(&alloc, net_sad(&peer4), txid3, 0U, &step), -EINVAL);
	zassert_ok(turn_channel_bind_start(&alloc, (const struct net_sockaddr *)&peer6, txid3, 0U,
					   &step));
	zassert_ok(stun_parse(step.tx, step.tx_len, &m));
	zassert_ok(stun_get_xor_address(&m, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&got)));
	zassert_true(net_sockaddr_cmp(net_sad(&got), (const struct net_sockaddr *)&peer6));
	zassert_ok(deliver(&(struct response_spec){.key = md5_key, .key_len = sizeof(md5_key)}));
	zassert_true(net_sockaddr_cmp(net_sad(&alloc.channels[0].peer),
				      (const struct net_sockaddr *)&peer6));

	zassert_equal(turn_channel_data_build(&alloc, (const struct net_sockaddr *)&peer6, payload,
					      sizeof(payload), 0U, buf, sizeof(buf)),
		      4 + sizeof(payload));
	len = channel_data(WIRE_CHANNEL_FIRST, payload, sizeof(payload), 0U);
	zassert_ok(turn_channel_data_parse(&alloc, net_sad(&server), response, len, 0U, &got,
					   &data, &data_len));
	zassert_true(net_sockaddr_cmp(net_sad(&got), (const struct net_sockaddr *)&peer6));
	zassert_equal(data_len, sizeof(payload));
}
