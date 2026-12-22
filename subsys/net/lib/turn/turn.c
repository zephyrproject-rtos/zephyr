/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-FileCopyrightText: Copyright (c) 2026 Kirill Shypachov
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * TURN allocation, RFC 8656 sections 7 to 10: the Allocate, Refresh and
 * CreatePermission transactions with the long-term credential mechanism of
 * RFC 8489 section 9.2.
 * Section 11: the Send and Data indications.
 * Section 12: the ChannelBind transaction and the ChannelData message.
 * No sockets and no clock: the caller moves the bytes and tells the time.
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/logging/log.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/stun.h>
#include <zephyr/net/turn.h>
#include <zephyr/sys/base64.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_utf8.h>

LOG_MODULE_REGISTER(net_turn, CONFIG_TURN_LOG_LEVEL);

/* 437 (Allocation Mismatch) (RFC 8656 section 19). */
#define ERROR_ALLOCATION_MISMATCH 437U

/* A NONCE of a server of RFC 8489 starts with this and the base64 of the 24
 * bits of its security features (RFC 8489 section 9.2).
 */
#define NONCE_COOKIE            "obMatJos2"
#define NONCE_COOKIE_LEN        (sizeof(NONCE_COOKIE) - 1U)
#define NONCE_FEATURES_B64_LEN  4U
#define NONCE_FEATURES_LEN      3U
/* Bit 0 and bit 1 of the features, counted from the least significant bit
 * (RFC 8489 section 18.1 as corrected by erratum 6290).
 */
#define FEATURE_PASSWORD_ALGORITHMS BIT(0)
#define FEATURE_USERNAME_ANONYMITY  BIT(1)

/* REQUESTED-TRANSPORT of a UDP allocation: protocol 17 in the first byte
 * (RFC 8656 section 18.8).
 */
#define REQUESTED_TRANSPORT_UDP 0x11000000UL

/* How many 438 (Stale Nonce) responses in a row a request is sent again after. */
#define STALE_NONCE_MAX 3U

/* How long a permission lasts: 300 seconds (RFC 8656 section 9). */
#define PERMISSION_LIFETIME_MS 300000U

/* How long a channel binding lasts, and how long after that its number and its
 * peer go to no other binding: 600 and 300 seconds (RFC 8656 section 12).
 */
#define CHANNEL_LIFETIME_MS   600000U
#define CHANNEL_REUSE_WAIT_MS 300000U

BUILD_ASSERT(TURN_CHANNEL_NUMBER_MIN + CONFIG_TURN_MAX_CHANNELS - 1 <= TURN_CHANNEL_NUMBER_MAX);

BUILD_ASSERT(CONFIG_TURN_USERNAME_MAX_LEN >= STUN_USERHASH_LEN);

/* Can the allocation be made on this server? Its family has to be one this
 * build has a stack for, and it has to have a port and an address that is not
 * the unspecified one, 0.0.0.0 or ::.
 */
static int server_addr_check(const struct net_sockaddr *server)
{
	if (IS_ENABLED(CONFIG_NET_IPV4) && server->sa_family == NET_AF_INET) {
		if (net_sin(server)->sin_port == 0U ||
		    net_ipv4_is_addr_unspecified(&net_sin(server)->sin_addr)) {
			return -EINVAL;
		}
		return 0;
	}
	if (IS_ENABLED(CONFIG_NET_IPV6) && server->sa_family == NET_AF_INET6) {
		if (net_sin6(server)->sin6_port == 0U ||
		    net_ipv6_is_addr_unspecified(&net_sin6(server)->sin6_addr)) {
			return -EINVAL;
		}
		return 0;
	}
	return -EAFNOSUPPORT;
}

/* End the transaction as failed and keep the reason. A CreatePermission or
 * ChannelBind transaction leaves an allocation the server holds in ALLOCATED.
 */
static void transaction_failed(struct turn_allocation *a, enum turn_allocation_fail why,
			       uint16_t error_code)
{
	if ((a->method == TURN_METHOD_CREATE_PERMISSION ||
	     a->method == TURN_METHOD_CHANNEL_BIND) &&
	    a->server_holds_allocation) {
		a->state = TURN_ALLOCATION_ALLOCATED;
	} else {
		a->state = TURN_ALLOCATION_FAILED;
	}
	a->fail = why;
	a->error_code = error_code;
}

/* The server holds no allocation any more, and no permission and no channel
 * binding with it.
 */
static void allocation_clear_server_state(struct turn_allocation *a)
{
	a->server_holds_allocation = false;
	memset(a->permissions, 0, sizeof(a->permissions));
	memset(a->channels, 0, sizeof(a->channels));
}

/* Is the IP address of a the one of b? A permission is for an IP address,
 * whatever the port (RFC 8656 section 9).
 */
static bool peer_ip_equal(const struct net_sockaddr *a, const struct net_sockaddr *b)
{
	if (a->sa_family != b->sa_family) {
		return false;
	}
	if (IS_ENABLED(CONFIG_NET_IPV4) && a->sa_family == NET_AF_INET) {
		return net_ipv4_addr_cmp(&net_sin(a)->sin_addr, &net_sin(b)->sin_addr);
	}
	if (IS_ENABLED(CONFIG_NET_IPV6) && a->sa_family == NET_AF_INET6) {
		return net_ipv6_addr_cmp(&net_sin6(a)->sin6_addr, &net_sin6(b)->sin6_addr);
	}
	return false;
}

/* Does the entry hold a permission that has not run out? */
static bool permission_is_active(const struct turn_permission *p, uint32_t now_ms)
{
	bool holds_peer = p->peer.ss_family != NET_AF_UNSPEC;
	/* Negative once the time has passed, also across a wrap of the clock. */
	int32_t remaining_ms = (int32_t)(p->expires_ms - now_ms);

	return holds_peer && remaining_ms > 0;
}

/* Is a permission in force for the IP address of the peer? */
static bool permitted(const struct turn_allocation *a, const struct net_sockaddr *peer,
		      uint32_t now_ms)
{
	/* None is once the allocation has run out (RFC 8656 section 9). */
	if ((int32_t)(a->expires_ms - now_ms) <= 0) {
		return false;
	}
	for (size_t i = 0U; i < ARRAY_SIZE(a->permissions); i++) {
		const struct turn_permission *p = &a->permissions[i];

		if (permission_is_active(p, now_ms) && peer_ip_equal(net_sad(&p->peer), peer)) {
			return true;
		}
	}
	return false;
}

/* Empty the entries whose permission has run out. */
static void permissions_sweep(struct turn_allocation *a, uint32_t now_ms)
{
	for (size_t i = 0U; i < ARRAY_SIZE(a->permissions); i++) {
		if (!permission_is_active(&a->permissions[i], now_ms)) {
			memset(&a->permissions[i], 0, sizeof(a->permissions[i]));
		}
	}
}

/* The entry of the IP address of the peer, else an empty one, else NULL. */
static struct turn_permission *permission_entry(struct turn_allocation *a,
						const struct net_sockaddr *peer)
{
	struct turn_permission *empty = NULL;

	for (size_t i = 0U; i < ARRAY_SIZE(a->permissions); i++) {
		struct turn_permission *p = &a->permissions[i];

		if (p->peer.ss_family == NET_AF_UNSPEC) {
			if (empty == NULL) {
				empty = p;
			}
		} else if (peer_ip_equal(net_sad(&p->peer), peer)) {
			return p;
		}
	}
	return empty;
}

/* Does the entry hold a channel binding that has not run out? */
static bool channel_is_active(const struct turn_channel *c, uint32_t now_ms)
{
	bool holds_peer = c->peer.ss_family != NET_AF_UNSPEC;
	/* Negative once the time has passed, also across a wrap of the clock. */
	int32_t remaining_ms = (int32_t)(c->expires_ms - now_ms);

	return holds_peer && remaining_ms > 0;
}

/* The number of the channel with a binding in force for the address and port of
 * the peer, 0 if there is none.
 */
static uint16_t channel_number(const struct turn_allocation *a, const struct net_sockaddr *peer,
			       uint32_t now_ms)
{
	for (size_t i = 0U; i < ARRAY_SIZE(a->channels); i++) {
		const struct turn_channel *c = &a->channels[i];

		if (channel_is_active(c, now_ms) && net_sockaddr_cmp(net_sad(&c->peer), peer)) {
			return (uint16_t)(TURN_CHANNEL_NUMBER_MIN + i);
		}
	}
	return 0U;
}

/* Empty the entries whose binding ran out 300 seconds ago or earlier. */
static void channels_sweep(struct turn_allocation *a, uint32_t now_ms)
{
	for (size_t i = 0U; i < ARRAY_SIZE(a->channels); i++) {
		struct turn_channel *c = &a->channels[i];

		if ((int32_t)(c->expires_ms + CHANNEL_REUSE_WAIT_MS - now_ms) <= 0) {
			memset(c, 0, sizeof(*c));
		}
	}
}

/* The entry of the address and port of the peer, else an empty one, else NULL. */
static struct turn_channel *channel_entry(struct turn_allocation *a,
					  const struct net_sockaddr *peer)
{
	struct turn_channel *empty = NULL;

	for (size_t i = 0U; i < ARRAY_SIZE(a->channels); i++) {
		struct turn_channel *c = &a->channels[i];

		if (c->peer.ss_family == NET_AF_UNSPEC) {
			if (empty == NULL) {
				empty = c;
			}
		} else if (net_sockaddr_cmp(net_sad(&c->peer), peer)) {
			return c;
		}
	}
	return empty;
}

/* Fill the step with an order to send the request of the transaction. */
static void step_set_send(const struct turn_allocation *a, struct stun_txn_step *step)
{
	step->action = STUN_TXN_SEND;
	step->tx = a->req;
	step->tx_len = a->req_len;
}

/* Read the security features of a nonce: 0 if it does not start with the nonce
 * cookie.
 */
static uint32_t nonce_features(const uint8_t *nonce, size_t nonce_len)
{
	uint8_t features[NONCE_FEATURES_LEN] = {0};
	size_t written = 0U;

	if (nonce_len < NONCE_COOKIE_LEN + NONCE_FEATURES_B64_LEN ||
	    memcmp(nonce, NONCE_COOKIE, NONCE_COOKIE_LEN) != 0) {
		return 0U;
	}
	if (base64_decode(features, sizeof(features), &written, nonce + NONCE_COOKIE_LEN,
			  NONCE_FEATURES_B64_LEN) != 0 ||
	    written != sizeof(features)) {
		return 0U;
	}
	return sys_get_be24(features);
}

/* Can this build compute the key of the password algorithm? */
static bool algorithm_supported(uint16_t algorithm)
{
	if (algorithm == STUN_PASSWORD_ALGORITHM_SHA256) {
		return IS_ENABLED(CONFIG_PSA_WANT_ALG_SHA_256);
	}
	if (algorithm == STUN_PASSWORD_ALGORITHM_MD5) {
		return IS_ENABLED(CONFIG_PSA_WANT_ALG_MD5);
	}
	return false;
}

/* Choose the algorithm of a PASSWORD-ALGORITHMS value: SHA-256 if the value
 * lists it and this build has it, wherever MD5 stands (RFC 8656 section 6),
 * else the first one this build has (RFC 8489 section 9.2.5).
 * Returns 0, -ENOTSUP if there is none, or -EBADMSG if the value is malformed.
 */
static int algorithm_choose(const uint8_t *value, size_t value_len, uint16_t *algorithm)
{
	uint16_t first = 0U;
	bool has_first = false;
	bool has_sha256 = false;
	size_t offset = 0U;

	/* An entry of PASSWORD-ALGORITHMS: the algorithm and the length of its
	 * parameters, then the parameters (RFC 8489 section 14.11).
	 */
	while (offset < value_len) {
		uint16_t entry = 0U;
		size_t params_len = 0U;

		if (value_len - offset < STUN_PASSWORD_ALGORITHM_MIN_LEN) {
			return -EBADMSG;
		}
		params_len = ROUND_UP(sys_get_be16(value + offset + sizeof(uint16_t)), 4U);
		if (params_len > value_len - offset - STUN_PASSWORD_ALGORITHM_MIN_LEN) {
			return -EBADMSG;
		}
		entry = sys_get_be16(value + offset);
		if (algorithm_supported(entry)) {
			if (!has_first) {
				first = entry;
				has_first = true;
			}
			if (entry == STUN_PASSWORD_ALGORITHM_SHA256) {
				has_sha256 = true;
			}
		}
		offset += STUN_PASSWORD_ALGORITHM_MIN_LEN + params_len;
	}
	if (!has_first) {
		return -ENOTSUP;
	}
	*algorithm = has_sha256 ? STUN_PASSWORD_ALGORITHM_SHA256 : first;
	return 0;
}

/* Build the request of the method of the transaction into a->req: SOFTWARE,
 * what the method takes and, once the allocation has a key, the credentials and
 * the message integrity (RFC 8489 sections 9.2.3 and 9.2.5).
 */
static int request_build(struct turn_allocation *a, const uint8_t txid[STUN_TXID_SIZE])
{
	uint16_t type = stun_msg_type_compose(a->method, STUN_CLASS_REQUEST);
	uint8_t value[sizeof(uint32_t)] = {0};
	struct stun_builder req = {0};
	int rc = 0;

	rc = stun_builder_init(&req, a->req, sizeof(a->req), type, txid);
	if (rc != 0) {
		return rc;
	}
	if (a->software != NULL) {
		(void)stun_add_software(&req, a->software);
	}

	if (a->method == TURN_METHOD_ALLOCATE) {
		sys_put_be32(REQUESTED_TRANSPORT_UDP, value);
		(void)stun_add_attr(&req, TURN_ATTR_REQUESTED_TRANSPORT, value, sizeof(value));
	} else if (a->method == TURN_METHOD_REFRESH) {
		sys_put_be32(a->req_lifetime_s, value);
		(void)stun_add_attr(&req, TURN_ATTR_LIFETIME, value, sizeof(value));
	} else if (a->method == TURN_METHOD_CHANNEL_BIND) {
		/* The number, then two bytes that are 0 (RFC 8656 section 18.1). */
		sys_put_be32((uint32_t)a->channel << 16, value);
		(void)stun_add_attr(&req, TURN_ATTR_CHANNEL_NUMBER, value, sizeof(value));
		(void)stun_add_xor_address(&req, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&a->peer));
	} else {
		(void)stun_add_xor_address(&req, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&a->peer));
	}

	a->signed_request = a->key_len != 0U;
	if (!a->signed_request) {
		rc = stun_finish_plain(&req);
	} else {
		uint16_t user_type = a->anonymous ? STUN_ATTR_USERHASH : STUN_ATTR_USERNAME;

		(void)stun_add_attr(&req, user_type, a->user, a->user_len);
		(void)stun_add_attr(&req, STUN_ATTR_REALM, (const uint8_t *)a->realm,
				    strlen(a->realm));
		(void)stun_add_attr(&req, STUN_ATTR_NONCE, a->nonce, a->nonce_len);

		if (a->algorithms_len == 0U) {
			rc = stun_finish(&req, a->key, a->key_len);
		} else {
			/* A server that lists its password algorithms gets the
			 * list back, the one chosen, and MESSAGE-INTEGRITY-SHA256
			 * alone.
			 */
			sys_put_be32((uint32_t)a->algorithm << 16, value);
			(void)stun_add_attr(&req, STUN_ATTR_PASSWORD_ALGORITHMS, a->algorithms,
					    a->algorithms_len);
			(void)stun_add_attr(&req, STUN_ATTR_PASSWORD_ALGORITHM, value,
					    sizeof(value));
			(void)stun_add_integrity_sha256(&req, a->key, a->key_len);
			rc = stun_finish_plain(&req);
		}
	}
	/* A call that failed above is remembered by the builder and returned here. */
	if (rc < 0) {
		return rc;
	}
	a->req_len = (size_t)rc;
	return 0;
}

/* Build the request, start its timer and give it to send. Permissions that have
 * run out are let go here, and the channel entries that may be used again.
 */
static int transaction_start(struct turn_allocation *a, const uint8_t txid[STUN_TXID_SIZE],
			     uint32_t now_ms, struct stun_txn_step *step)
{
	int rc = request_build(a, txid);

	if (rc != 0) {
		return rc;
	}
	rc = stun_txn_timer_start(&a->timer, now_ms, NULL);
	if (rc != 0) {
		return rc;
	}
	permissions_sweep(a, now_ms);
	channels_sweep(a, now_ms);
	a->start_ms = now_ms;
	a->state = TURN_ALLOCATION_IN_FLIGHT;
	a->fail = TURN_ALLOCATION_FAIL_NONE;
	a->error_code = 0U;
	a->integrity_failed = false;
	step_set_send(a, step);
	return 0;
}

int turn_allocate_start(struct turn_allocation *a, const struct net_sockaddr *server,
			const uint8_t txid[STUN_TXID_SIZE], const char *software, uint32_t now_ms,
			struct stun_txn_step *step)
{
	int rc = 0;

	if (step != NULL) {
		memset(step, 0, sizeof(*step));
	}
	if (a == NULL || server == NULL || txid == NULL || step == NULL) {
		return -EINVAL;
	}
	rc = server_addr_check(server);
	if (rc != 0) {
		return rc;
	}
	if (software != NULL) {
		size_t software_len = strlen(software);

		/* What passes here is taken by stun_add_software() in every request. */
		if (software_len > TURN_SOFTWARE_MAX_LEN ||
		    !utf8_is_valid(software, software_len)) {
			return -EINVAL;
		}
	}
	if (a->state == TURN_ALLOCATION_IN_FLIGHT) {
		return -EALREADY;
	}

	memset(a, 0, sizeof(*a));
	(void)net_sockaddr_copy(&a->server, server);
	a->software = software;
	a->method = TURN_METHOD_ALLOCATE;
	rc = transaction_start(a, txid, now_ms, step);
	if (rc != 0) {
		memset(a, 0, sizeof(*a));
	}
	return rc;
}

int turn_allocation_authenticate(struct turn_allocation *a, const char *username,
				 const char *password, const uint8_t txid[STUN_TXID_SIZE],
				 uint32_t now_ms, struct stun_txn_step *step)
{
	uint8_t key[STUN_LONG_TERM_KEY_SHA256_LEN] = {0};
	uint8_t user[sizeof(a->user)] = {0};
	size_t user_len = 0U;
	size_t key_len = 0U;
	int rc = 0;

	if (step != NULL) {
		memset(step, 0, sizeof(*step));
	}
	if (a == NULL || txid == NULL || step == NULL) {
		return -EINVAL;
	}
	if (a->state != TURN_ALLOCATION_CHALLENGED) {
		return -EPERM;
	}
	/* After a 438 the allocation has its key and its user name: only the nonce is new. */
	if (username == NULL && password == NULL && a->key_len != 0U) {
		return transaction_start(a, txid, now_ms, step);
	}
	if (username == NULL || password == NULL) {
		return -EINVAL;
	}
	if (strlen(username) > CONFIG_TURN_USERNAME_MAX_LEN) {
		return -EINVAL;
	}

	if (a->algorithm == STUN_PASSWORD_ALGORITHM_SHA256) {
		key_len = STUN_LONG_TERM_KEY_SHA256_LEN;
		rc = stun_long_term_key_sha256(username, a->realm, password, key);
	} else {
		key_len = STUN_LONG_TERM_KEY_LEN;
		rc = stun_long_term_key(username, a->realm, password, key);
	}
	if (rc != 0) {
		return rc;
	}

	if (a->anonymous) {
		user_len = STUN_USERHASH_LEN;
		rc = stun_userhash(username, a->realm, user);
		if (rc != 0) {
			return rc;
		}
	} else {
		user_len = strlen(username);
		memcpy(user, username, user_len);
	}

	memcpy(a->key, key, sizeof(a->key));
	a->key_len = key_len;
	memcpy(a->user, user, sizeof(a->user));
	a->user_len = user_len;
	rc = transaction_start(a, txid, now_ms, step);
	if (rc != 0) {
		/* The challenge stands, the credentials are not kept. */
		memset(a->key, 0, sizeof(a->key));
		a->key_len = 0U;
	}
	return rc;
}

int turn_refresh_start(struct turn_allocation *a, uint32_t lifetime_s,
		       const uint8_t txid[STUN_TXID_SIZE], uint32_t now_ms,
		       struct stun_txn_step *step)
{
	if (step != NULL) {
		memset(step, 0, sizeof(*step));
	}
	if (a == NULL || txid == NULL || step == NULL) {
		return -EINVAL;
	}
	if (a->state == TURN_ALLOCATION_IN_FLIGHT) {
		return -EALREADY;
	}
	if (!a->server_holds_allocation || a->state == TURN_ALLOCATION_CHALLENGED) {
		return -EPERM;
	}
	/* An allocation whose relayed address is not known can only be deleted. */
	if (lifetime_s != 0U && a->relayed.ss_family == NET_AF_UNSPEC) {
		return -EPERM;
	}

	a->method = TURN_METHOD_REFRESH;
	a->req_lifetime_s = lifetime_s;
	a->stale_count = 0U;
	return transaction_start(a, txid, now_ms, step);
}

int turn_create_permission_start(struct turn_allocation *a, const struct net_sockaddr *peer,
				 const uint8_t txid[STUN_TXID_SIZE], uint32_t now_ms,
				 struct stun_txn_step *step)
{
	if (step != NULL) {
		memset(step, 0, sizeof(*step));
	}
	if (a == NULL || peer == NULL || txid == NULL || step == NULL) {
		return -EINVAL;
	}
	if (a->state == TURN_ALLOCATION_IN_FLIGHT) {
		return -EALREADY;
	}
	if (a->state != TURN_ALLOCATION_ALLOCATED) {
		return -EPERM;
	}
	/* A peer of the family of the relayed address only (RFC 8656 section 10.1). */
	if (peer->sa_family != a->relayed.ss_family) {
		return -EINVAL;
	}
	permissions_sweep(a, now_ms);
	if (permission_entry(a, peer) == NULL) {
		return -ENOSPC;
	}

	(void)net_sockaddr_copy(&a->peer, peer);
	a->method = TURN_METHOD_CREATE_PERMISSION;
	a->stale_count = 0U;
	return transaction_start(a, txid, now_ms, step);
}

int turn_channel_bind_start(struct turn_allocation *a, const struct net_sockaddr *peer,
			    const uint8_t txid[STUN_TXID_SIZE], uint32_t now_ms,
			    struct stun_txn_step *step)
{
	const struct turn_channel *c = NULL;

	if (step != NULL) {
		memset(step, 0, sizeof(*step));
	}
	if (a == NULL || peer == NULL || txid == NULL || step == NULL) {
		return -EINVAL;
	}
	if (a->state == TURN_ALLOCATION_IN_FLIGHT) {
		return -EALREADY;
	}
	if (a->state != TURN_ALLOCATION_ALLOCATED) {
		return -EPERM;
	}
	/* A peer of the family of the relayed address only (RFC 8656 section 12.1). */
	if (peer->sa_family != a->relayed.ss_family) {
		return -EINVAL;
	}
	permissions_sweep(a, now_ms);
	channels_sweep(a, now_ms);
	c = channel_entry(a, peer);
	if (c == NULL || permission_entry(a, peer) == NULL) {
		return -ENOSPC;
	}

	(void)net_sockaddr_copy(&a->peer, peer);
	a->channel = (uint16_t)(TURN_CHANNEL_NUMBER_MIN + (c - a->channels));
	a->method = TURN_METHOD_CHANNEL_BIND;
	a->stale_count = 0U;
	return transaction_start(a, txid, now_ms, step);
}

int turn_allocation_next_step(struct turn_allocation *a, uint32_t now_ms,
			      struct stun_txn_step *step)
{
	enum stun_txn_timer_event event = STUN_TXN_TIMER_WAIT;

	if (step != NULL) {
		memset(step, 0, sizeof(*step));
	}
	if (a == NULL || step == NULL) {
		return -EINVAL;
	}

	switch (a->state) {
	case TURN_ALLOCATION_IDLE:
		return -EPERM;
	case TURN_ALLOCATION_CHALLENGED:
		return -EACCES;
	case TURN_ALLOCATION_ALLOCATED:
		/* A CreatePermission or ChannelBind transaction that failed leaves ALLOCATED. */
		if (a->fail != TURN_ALLOCATION_FAIL_NONE) {
			step->action = STUN_TXN_FAILED;
			return 0;
		}
		step->action = STUN_TXN_DONE;
		return 0;
	case TURN_ALLOCATION_RELEASED:
		step->action = STUN_TXN_DONE;
		return 0;
	case TURN_ALLOCATION_FAILED:
		step->action = STUN_TXN_FAILED;
		return 0;
	default:
		break;
	}

	event = stun_txn_timer_refresh(&a->timer, now_ms);
	if (event == STUN_TXN_TIMER_WAIT) {
		step->action = STUN_TXN_WAIT;
		step->wait_until_ms = a->timer.deadline_ms;
		return 0;
	}
	if (event == STUN_TXN_TIMER_TIMEOUT) {
		/* Answers that failed the integrity check are not a silent
		 * server (RFC 8489 section 9.2.5).
		 */
		transaction_failed(a,
				   a->integrity_failed ? TURN_ALLOCATION_FAIL_INTEGRITY
						       : TURN_ALLOCATION_FAIL_TIMEOUT,
				   0U);
		step->action = STUN_TXN_FAILED;
		return 0;
	}

	step_set_send(a, step);
	return 0;
}

/* Keep the realm, the nonce and the password algorithms of a 401 or 438
 * response and choose the algorithm of the key, then wait for the credentials
 * (RFC 8489 section 9.2.5). A response that cannot be answered fails the
 * transaction.
 */
static void challenge_take(struct turn_allocation *a, const struct stun_msg *msg,
			   uint16_t error_code)
{
	const uint8_t *algorithms = NULL;
	const uint8_t *realm = NULL;
	const uint8_t *nonce = NULL;
	uint16_t algorithms_len = 0U;
	uint16_t algorithm = STUN_PASSWORD_ALGORITHM_MD5;
	uint16_t realm_len = 0U;
	uint16_t nonce_len = 0U;
	uint32_t features = 0U;
	bool has_algorithms = false;
	int rc = 0;

	if (stun_find_attr(msg, STUN_ATTR_NONCE, &nonce, &nonce_len) != 0 || nonce_len == 0U) {
		transaction_failed(a, TURN_ALLOCATION_FAIL_BAD_RESPONSE, error_code);
		return;
	}
	/* A 438 may leave the realm out: the one of the 401 stands. */
	if (stun_find_attr(msg, STUN_ATTR_REALM, &realm, &realm_len) != 0) {
		if (!a->has_challenge) {
			transaction_failed(a, TURN_ALLOCATION_FAIL_BAD_RESPONSE, error_code);
			return;
		}
	} else if (realm_len == 0U || memchr(realm, '\0', realm_len) != NULL ||
		   !utf8_is_valid((const char *)realm, realm_len)) {
		transaction_failed(a, TURN_ALLOCATION_FAIL_BAD_RESPONSE, error_code);
		return;
	}
	has_algorithms = stun_find_attr(msg, STUN_ATTR_PASSWORD_ALGORITHMS, &algorithms,
					&algorithms_len) == 0;

	/* A nonce that announces password algorithms, and no list of them: an
	 * attacker may have taken the list away.
	 */
	features = nonce_features(nonce, nonce_len);
	if ((features & FEATURE_PASSWORD_ALGORITHMS) != 0U && !has_algorithms) {
		transaction_failed(a, TURN_ALLOCATION_FAIL_BAD_RESPONSE, error_code);
		return;
	}

	if (nonce_len > sizeof(a->nonce) || realm_len > sizeof(a->realm) - 1U ||
	    (has_algorithms && algorithms_len > sizeof(a->algorithms))) {
		transaction_failed(a, TURN_ALLOCATION_FAIL_NO_ROOM, error_code);
		return;
	}
	if (has_algorithms) {
		rc = algorithm_choose(algorithms, algorithms_len, &algorithm);
		if (rc != 0) {
			transaction_failed(a,
					   (rc == -ENOTSUP) ? TURN_ALLOCATION_FAIL_UNSUPPORTED
							    : TURN_ALLOCATION_FAIL_BAD_RESPONSE,
					   error_code);
			return;
		}
	} else {
		algorithms_len = 0U;
	}

	memcpy(a->nonce, nonce, nonce_len);
	a->nonce_len = nonce_len;
	if (realm != NULL) {
		memcpy(a->realm, realm, realm_len);
		a->realm[realm_len] = '\0';
	}
	if (algorithms_len != 0U) {
		memcpy(a->algorithms, algorithms, algorithms_len);
	}
	a->algorithms_len = algorithms_len;
	a->algorithm = algorithm;
	a->anonymous = (features & FEATURE_USERNAME_ANONYMITY) != 0U;
	a->has_challenge = true;
	a->state = TURN_ALLOCATION_CHALLENGED;
	a->error_code = error_code;
}

/* Does a 438 keep the realm, the password algorithm and the user name anonymity in use?
 * One that does not could lower them: the bid-down of RFC 8489 section 9.2.1.
 */
static bool stale_nonce_keeps_credentials(const struct turn_allocation *a,
					  const struct stun_msg *msg)
{
	uint16_t algorithm = STUN_PASSWORD_ALGORITHM_MD5;
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	bool anonymous = false;

	if (stun_find_attr(msg, STUN_ATTR_REALM, &value, &value_len) == 0 &&
	    (value_len != strlen(a->realm) || memcmp(value, a->realm, value_len) != 0)) {
		return false;
	}
	/* A 438 without a nonce is left to challenge_take(). */
	if (stun_find_attr(msg, STUN_ATTR_NONCE, &value, &value_len) == 0) {
		anonymous = (nonce_features(value, value_len) & FEATURE_USERNAME_ANONYMITY) != 0U;
		if (anonymous != a->anonymous) {
			return false;
		}
	}
	if (stun_find_attr(msg, STUN_ATTR_PASSWORD_ALGORITHMS, &value, &value_len) != 0) {
		return a->algorithms_len == 0U;
	}
	return a->algorithms_len != 0U && algorithm_choose(value, value_len, &algorithm) == 0 &&
	       algorithm == a->algorithm;
}

/* Does the response pass the integrity check of the kind the request carried? */
static bool response_authentic(const struct turn_allocation *a, const struct stun_msg *msg)
{
	if (a->algorithms_len != 0U) {
		return stun_verify_integrity_sha256(msg, a->key, a->key_len,
						    STUN_INTEGRITY_SHA256_MAX_LEN) == 0;
	}
	return stun_verify_integrity(msg, a->key, a->key_len) == 0;
}

/* Read LIFETIME (RFC 8656 section 18.2). */
static bool lifetime_get(const struct stun_msg *msg, uint32_t *lifetime_s)
{
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;

	if (stun_find_attr(msg, TURN_ATTR_LIFETIME, &value, &value_len) != 0 ||
	    value_len != sizeof(uint32_t)) {
		return false;
	}
	*lifetime_s = sys_get_be32(value);
	return true;
}

/* Count the time the allocation runs out from the start of the transaction. The
 * time is capped at the longest one a 32-bit clock that wraps can be compared with.
 */
static void expiry_set(struct turn_allocation *a)
{
	a->expires_ms = a->start_ms + MIN(a->lifetime_s, INT32_MAX / MSEC_PER_SEC) * MSEC_PER_SEC;
}

/* End an Allocate transaction with the allocation the server made
 * (RFC 8656 section 7.3).
 */
static void allocate_succeeded(struct turn_allocation *a, const struct stun_msg *msg)
{
	int rc = 0;

	a->server_holds_allocation = true;
	rc = stun_get_xor_address(msg, TURN_ATTR_XOR_RELAYED_ADDRESS, net_sad(&a->relayed));
	if (rc == -EAFNOSUPPORT) {
		memset(&a->relayed, 0, sizeof(a->relayed));
		transaction_failed(a, TURN_ALLOCATION_FAIL_ADDRESS_FAMILY, 0U);
		return;
	}
	if (rc != 0 || !lifetime_get(msg, &a->lifetime_s)) {
		memset(&a->relayed, 0, sizeof(a->relayed));
		transaction_failed(a, TURN_ALLOCATION_FAIL_BAD_RESPONSE, 0U);
		return;
	}
	if (stun_get_xor_mapped_address(msg, net_sad(&a->mapped)) != 0) {
		memset(&a->mapped, 0, sizeof(a->mapped));
	}
	expiry_set(a);
	a->state = TURN_ALLOCATION_ALLOCATED;
}

/* End a Refresh transaction: the allocation lives on with the lifetime the
 * server gave, or is gone if the request asked for none (RFC 8656 section 8.3).
 */
static void refresh_succeeded(struct turn_allocation *a, const struct stun_msg *msg)
{
	if (a->req_lifetime_s == 0U) {
		allocation_clear_server_state(a);
		a->lifetime_s = 0U;
		a->state = TURN_ALLOCATION_RELEASED;
		return;
	}
	if (!lifetime_get(msg, &a->lifetime_s)) {
		transaction_failed(a, TURN_ALLOCATION_FAIL_BAD_RESPONSE, 0U);
		return;
	}
	expiry_set(a);
	a->state = TURN_ALLOCATION_ALLOCATED;
}

/* End a CreatePermission transaction: the permission of the peer runs out 300
 * seconds after the start of the transaction (RFC 8656 section 9).
 */
static void permission_succeeded(struct turn_allocation *a)
{
	/* turn_create_permission_start() made sure of an entry, and only this
	 * transaction fills entries until it ends.
	 */
	struct turn_permission *p = permission_entry(a, net_sad(&a->peer));

	if (p != NULL) {
		(void)net_sockaddr_copy(&p->peer, net_sad(&a->peer));
		p->expires_ms = a->start_ms + PERMISSION_LIFETIME_MS;
	}
	a->state = TURN_ALLOCATION_ALLOCATED;
}

/* End a ChannelBind transaction: the binding of the channel of the request runs
 * out 600 seconds after the start of the transaction, and the permission of its
 * peer is installed or refreshed (RFC 8656 section 12.3).
 */
static void channel_succeeded(struct turn_allocation *a)
{
	struct turn_channel *c = &a->channels[a->channel - TURN_CHANNEL_NUMBER_MIN];

	(void)net_sockaddr_copy(&c->peer, net_sad(&a->peer));
	c->expires_ms = a->start_ms + CHANNEL_LIFETIME_MS;
	permission_succeeded(a);
}

int turn_allocation_on_datagram(struct turn_allocation *a, const struct net_sockaddr *from,
				const uint8_t *buf, size_t len)
{
	static const uint16_t known[] = {
		TURN_ATTR_CHANNEL_NUMBER,
		TURN_ATTR_LIFETIME,
		TURN_ATTR_XOR_PEER_ADDRESS,
		TURN_ATTR_XOR_RELAYED_ADDRESS,
		TURN_ATTR_REQUESTED_TRANSPORT,
		STUN_ATTR_PASSWORD_ALGORITHM,
		STUN_ATTR_USERHASH,
	};
	enum stun_class cls = STUN_CLASS_REQUEST;
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	uint16_t error_code = 0U;
	struct stun_msg msg = {0};

	if (a == NULL || from == NULL || buf == NULL) {
		return -EINVAL;
	}
	if (a->state != TURN_ALLOCATION_IN_FLIGHT) {
		return -EALREADY;
	}

	/* Whatever is not the server's answer is ignored: a datagram from
	 * elsewhere must not end the transaction.
	 */
	if (!stun_is_response(a->req, a->req_len, buf, len)) {
		return -ENOENT;
	}
	if (!net_sockaddr_cmp(from, net_sad(&a->server))) {
		return -EACCES;
	}
	if (stun_parse(buf, len, &msg) != 0 ||
	    (msg.has_fingerprint && stun_verify_fingerprint(&msg) != 0)) {
		return -EBADMSG;
	}
	cls = stun_msg_type_get_class(msg.type);
	error_code = (cls == STUN_CLASS_ERROR && msg.has_error_code) ? msg.error_code : 0U;

	/* The two responses that ask for the request again are not signed
	 * (RFC 8489 section 9.2.4). One with an attribute nobody understands
	 * fails the transaction before it is looked at (RFC 8489 section 6.3.4).
	 */
	if ((error_code == STUN_ERROR_UNAUTHENTICATED ||
	     (error_code == STUN_ERROR_STALE_NONCE && a->signed_request)) &&
	    stun_unknown_attrs(&msg, known, ARRAY_SIZE(known), NULL, 0U) != 0) {
		transaction_failed(a, TURN_ALLOCATION_FAIL_BAD_RESPONSE, error_code);
		return 0;
	}
	if (error_code == STUN_ERROR_UNAUTHENTICATED && !a->signed_request) {
		challenge_take(a, &msg, error_code);
		return 0;
	}
	if (error_code == STUN_ERROR_UNAUTHENTICATED) {
		transaction_failed(a, TURN_ALLOCATION_FAIL_UNAUTHENTICATED, error_code);
		return 0;
	}
	if (error_code == STUN_ERROR_STALE_NONCE && a->signed_request) {
		if (!stale_nonce_keeps_credentials(a, &msg)) {
			a->integrity_failed = true;
			return -EBADMSG;
		}
		a->stale_count++;
		if (a->stale_count > STALE_NONCE_MAX) {
			transaction_failed(a, TURN_ALLOCATION_FAIL_ERROR_RESPONSE, error_code);
			return 0;
		}
		challenge_take(a, &msg, error_code);
		return 0;
	}

	/* Any other response to a request with credentials has to pass the
	 * integrity check, or it is dropped and the transaction goes on. So is
	 * one whose nonce announces password algorithms it does not list
	 * (RFC 8489 section 9.2.5).
	 */
	if (a->signed_request && !response_authentic(a, &msg)) {
		a->integrity_failed = true;
		return -EBADMSG;
	}
	if (stun_find_attr(&msg, STUN_ATTR_NONCE, &value, &value_len) == 0 &&
	    (nonce_features(value, value_len) & FEATURE_PASSWORD_ALGORITHMS) != 0U &&
	    stun_find_attr(&msg, STUN_ATTR_PASSWORD_ALGORITHMS, &value, &value_len) != 0) {
		return -EBADMSG;
	}

	/* The server has answered, and that ends the transaction one way or the
	 * other (RFC 8489 sections 6.3.3 and 6.3.4).
	 */
	if (stun_unknown_attrs(&msg, known, ARRAY_SIZE(known), NULL, 0U) != 0) {
		transaction_failed(a, TURN_ALLOCATION_FAIL_BAD_RESPONSE, error_code);
		return 0;
	}
	if (cls == STUN_CLASS_ERROR) {
		/* The allocation a request other than Allocate is about is gone
		 * (RFC 8656 section 5); for a request to delete it that is
		 * success (RFC 8656 section 8.3).
		 */
		if (a->method != TURN_METHOD_ALLOCATE && error_code == ERROR_ALLOCATION_MISMATCH) {
			allocation_clear_server_state(a);
			if (a->method == TURN_METHOD_REFRESH && a->req_lifetime_s == 0U) {
				a->lifetime_s = 0U;
				a->state = TURN_ALLOCATION_RELEASED;
				return 0;
			}
		}
		transaction_failed(a, TURN_ALLOCATION_FAIL_ERROR_RESPONSE, error_code);
		return 0;
	}

	if (a->method == TURN_METHOD_ALLOCATE) {
		allocate_succeeded(a, &msg);
	} else if (a->method == TURN_METHOD_REFRESH) {
		refresh_succeeded(a, &msg);
	} else if (a->method == TURN_METHOD_CHANNEL_BIND) {
		channel_succeeded(a);
	} else {
		permission_succeeded(a);
	}
	return 0;
}

int turn_send_build(const struct turn_allocation *a, const struct net_sockaddr *peer,
		    const uint8_t *data, size_t data_len, const uint8_t txid[STUN_TXID_SIZE],
		    uint32_t now_ms, uint8_t *buf, size_t buf_size)
{
	uint16_t type = stun_msg_type_compose(TURN_METHOD_SEND, STUN_CLASS_INDICATION);
	struct stun_builder ind = {0};
	int rc = 0;

	if (a == NULL || peer == NULL || txid == NULL || buf == NULL) {
		return -EINVAL;
	}
	/* Data only to a peer with a permission (RFC 8656 section 11.1). */
	if (!permitted(a, peer, now_ms)) {
		return -EPERM;
	}

	rc = stun_builder_init(&ind, buf, buf_size, type, txid);
	if (rc != 0) {
		return rc;
	}
	rc = stun_add_xor_address(&ind, TURN_ATTR_XOR_PEER_ADDRESS, peer);
	if (rc != 0) {
		return rc;
	}
	rc = stun_add_attr(&ind, TURN_ATTR_DATA, data, data_len);
	if (rc != 0) {
		return rc;
	}
	return stun_finish_plain(&ind);
}

int turn_data_parse(const struct turn_allocation *a, const struct net_sockaddr *from,
		    const uint8_t *buf, size_t len, uint32_t now_ms,
		    struct net_sockaddr_storage *peer, const uint8_t **data, size_t *data_len)
{
	static const uint16_t known[] = {
		TURN_ATTR_XOR_PEER_ADDRESS,
		TURN_ATTR_DATA,
	};
	uint16_t type = stun_msg_type_compose(TURN_METHOD_DATA, STUN_CLASS_INDICATION);
	struct net_sockaddr_storage sender = {0};
	const uint8_t *value = NULL;
	uint16_t value_len = 0U;
	struct stun_msg msg = {0};

	if (a == NULL || from == NULL || buf == NULL || peer == NULL || data == NULL ||
	    data_len == NULL) {
		return -EINVAL;
	}
	if (!stun_has_valid_header(buf, len) || sys_get_be16(buf) != type) {
		return -ENOENT;
	}
	if (!net_sockaddr_cmp(from, net_sad(&a->server))) {
		return -EACCES;
	}
	if (stun_parse(buf, len, &msg) != 0 ||
	    (msg.has_fingerprint && stun_verify_fingerprint(&msg) != 0)) {
		return -EBADMSG;
	}

	/* RFC 8489 section 6.3.2, then RFC 8656 section 11.4: the peer, its
	 * permission, the data.
	 */
	if (stun_unknown_attrs(&msg, known, ARRAY_SIZE(known), NULL, 0U) != 0 ||
	    stun_get_xor_address(&msg, TURN_ATTR_XOR_PEER_ADDRESS, net_sad(&sender)) != 0) {
		return -EBADMSG;
	}
	if (!permitted(a, net_sad(&sender), now_ms)) {
		return -EPERM;
	}
	if (stun_find_attr(&msg, TURN_ATTR_DATA, &value, &value_len) != 0) {
		return -EBADMSG;
	}

	memcpy(peer, &sender, sizeof(*peer));
	*data = value;
	*data_len = value_len;
	return 0;
}

int turn_channel_data_build(const struct turn_allocation *a, const struct net_sockaddr *peer,
			    const uint8_t *data, size_t data_len, uint32_t now_ms, uint8_t *buf,
			    size_t buf_size)
{
	uint16_t number = 0U;

	if (a == NULL || peer == NULL || buf == NULL || (data == NULL && data_len != 0U) ||
	    data_len > UINT16_MAX) {
		return -EINVAL;
	}
	number = channel_number(a, peer, now_ms);
	if (number == 0U || !permitted(a, peer, now_ms)) {
		return -EPERM;
	}
	if (buf_size < TURN_CHANNEL_DATA_HEADER_SIZE ||
	    buf_size - TURN_CHANNEL_DATA_HEADER_SIZE < data_len) {
		return -EMSGSIZE;
	}

	sys_put_be16(number, buf);
	sys_put_be16((uint16_t)data_len, buf + sizeof(uint16_t));
	if (data_len != 0U) {
		memcpy(buf + TURN_CHANNEL_DATA_HEADER_SIZE, data, data_len);
	}
	return (int)(TURN_CHANNEL_DATA_HEADER_SIZE + data_len);
}

int turn_channel_data_parse(const struct turn_allocation *a, const struct net_sockaddr *from,
			    const uint8_t *buf, size_t len, uint32_t now_ms,
			    struct net_sockaddr_storage *peer, const uint8_t **data,
			    size_t *data_len)
{
	const struct turn_channel *c = NULL;
	size_t index = 0U;

	if (a == NULL || from == NULL || buf == NULL || peer == NULL || data == NULL ||
	    data_len == NULL) {
		return -EINVAL;
	}
	/* The first byte tells a ChannelData message from the others on the
	 * socket (RFC 8656 section 12).
	 */
	if (len == 0U || buf[0] < (TURN_CHANNEL_NUMBER_MIN >> 8) ||
	    buf[0] > (TURN_CHANNEL_NUMBER_MAX >> 8)) {
		return -ENOENT;
	}
	if (!net_sockaddr_cmp(from, net_sad(&a->server))) {
		return -EACCES;
	}
	/* A datagram may be longer than the message: padding (RFC 8656 section 12.5). */
	if (len < TURN_CHANNEL_DATA_HEADER_SIZE ||
	    len - TURN_CHANNEL_DATA_HEADER_SIZE < sys_get_be16(buf + sizeof(uint16_t))) {
		return -EBADMSG;
	}

	index = sys_get_be16(buf) - TURN_CHANNEL_NUMBER_MIN;
	if (index >= ARRAY_SIZE(a->channels)) {
		return -EPERM;
	}
	c = &a->channels[index];
	if (!channel_is_active(c, now_ms) || !permitted(a, net_sad(&c->peer), now_ms)) {
		return -EPERM;
	}

	memcpy(peer, &c->peer, sizeof(*peer));
	*data = buf + TURN_CHANNEL_DATA_HEADER_SIZE;
	*data_len = sys_get_be16(buf + sizeof(uint16_t));
	return 0;
}
