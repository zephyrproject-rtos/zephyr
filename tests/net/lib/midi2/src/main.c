/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/crypto/crypto.h>
#include <zephyr/kernel.h>
#include <zephyr/net/midi2.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define HOST_PORT 5673

#define CMD_INVITATION                 0x01
#define CMD_INVITATION_WITH_AUTH       0x02
#define CMD_INVITATION_WITH_USER_AUTH  0x03
#define CMD_INVITATION_REPLY_ACCEPTED  0x10
#define CMD_INVITATION_REPLY_USER_AUTH 0x13
#define CMD_BYE                        0xF0
#define CMD_BYE_REPLY                  0xF1
#define CMD_NAK                        0x8F
#define CMD_UMP_DATA                   0xFF
#define CAP_INV_WITH_USER_AUTH         BIT(1)
#define AUTH_STATE_FIRST_REQUEST       0x00
#define AUTH_STATE_INCORRECT_DIGEST    0x01
#define BYE_AUTH_FAILED                0x43
#define NAK_COMMAND_NOT_EXPECTED       0x02
#define NAK_COMMAND_MALFORMED          0x03

#define DIGEST_SIZE      32
#define REPLY_TIMEOUT_MS 1000

#define TEST_USER     "user"
#define TEST_PASSWORD "secret"

/* "bobby" needs zero padding, and is listed before "bobb", a prefix of it */
NETMIDI2_EP_DEFINE_WITH_USERS(host_ep, "zt", NULL, 0,
			      {.name = TEST_USER, .password = TEST_PASSWORD},
			      {.name = "bobby", .password = "pw1"},
			      {.name = "bobb", .password = "pw2"});

K_MSGQ_DEFINE(rx_umps, sizeof(struct midi_ump), 64, 4);

static void test_rx_cb(struct netmidi2_session *session, const struct midi_ump ump)
{
	ARG_UNUSED(session);
	zassert_ok(k_msgq_put(&rx_umps, &ump, K_NO_WAIT));
}

struct client {
	int sock;
	uint8_t nonce[NETMIDI2_NONCE_SIZE];
};

static void client_send(const struct client *c, const uint8_t *buf, size_t len)
{
	struct net_sockaddr_in host = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(HOST_PORT),
	};
	ssize_t ret;

	zassert_equal(zsock_inet_pton(NET_AF_INET, "127.0.0.1", &host.sin_addr), 1);
	ret = zsock_sendto(c->sock, buf, len, 0, (struct net_sockaddr *)&host, sizeof(host));
	zassert_equal(ret, len, "sendto failed (%d)", -errno);
}

static size_t client_recv(const struct client *c, uint8_t *buf, size_t size)
{
	struct zsock_pollfd pfd = {.fd = c->sock, .events = ZSOCK_POLLIN};
	ssize_t ret;

	zassert_equal(zsock_poll(&pfd, 1, REPLY_TIMEOUT_MS), 1, "No reply from host");
	ret = zsock_recv(c->sock, buf, size, 0);
	zassert_true(ret >= 8, "Short reply (%d)", ret);
	zassert_mem_equal(buf, "MIDI", 4);

	return ret;
}

static void client_open(struct client *c)
{
	c->sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(c->sock >= 0, "Cannot create client socket (%d)", -errno);
}

/* Send an invitation and store the nonce from the authentication request */
static void client_invite(struct client *c)
{
	uint8_t pkt[8] = {'M', 'I', 'D', 'I'};
	uint8_t reply[64];
	size_t len;

	sys_put_be32((CMD_INVITATION << 24) | CAP_INV_WITH_USER_AUTH, &pkt[4]);
	client_send(c, pkt, sizeof(pkt));

	len = client_recv(c, reply, sizeof(reply));
	zassert_equal(reply[4], CMD_INVITATION_REPLY_USER_AUTH);
	zassert_equal(reply[7], AUTH_STATE_FIRST_REQUEST);
	zassert_true(len >= 8 + NETMIDI2_NONCE_SIZE);
	memcpy(c->nonce, &reply[8], NETMIDI2_NONCE_SIZE);
}

/*
 * Send an invitation with authentication, with the user name zero padded to
 * a word boundary. Return the reply command code and store the reply's
 * command specific data byte 2 (the authentication state) in *csd2.
 */
static uint8_t client_auth_cmd(const struct client *c, uint8_t cmd,
			       const uint8_t digest[DIGEST_SIZE], const char *user, uint8_t *csd2,
			       uint8_t reply[64])
{
	uint8_t pkt[8 + DIGEST_SIZE + 16] = {'M', 'I', 'D', 'I'};
	size_t user_words = DIV_ROUND_UP(strlen(user), 4);

	zassert_true(user_words * 4 <= 16);
	sys_put_be32((cmd << 24) | ((DIGEST_SIZE / 4 + user_words) << 16), &pkt[4]);
	memcpy(&pkt[8], digest, DIGEST_SIZE);
	memcpy(&pkt[8 + DIGEST_SIZE], user, strlen(user));
	client_send(c, pkt, 8 + DIGEST_SIZE + 4 * user_words);

	client_recv(c, reply, 64);
	*csd2 = reply[7];

	return reply[4];
}

/* Send a user authentication and return the reply command code */
static uint8_t client_auth(const struct client *c, const uint8_t digest[DIGEST_SIZE],
			   const char *user, uint8_t *auth_state)
{
	uint8_t reply[64];

	return client_auth_cmd(c, CMD_INVITATION_WITH_USER_AUTH, digest, user, auth_state, reply);
}

/* End the session with Bye, so that it does not hold a host client slot */
static void client_bye(struct client *c)
{
	uint8_t pkt[8] = {'M', 'I', 'D', 'I'};
	uint8_t reply[64];

	sys_put_be32(CMD_BYE << 24, &pkt[4]);
	client_send(c, pkt, sizeof(pkt));

	client_recv(c, reply, sizeof(reply));
	zexpect_equal(reply[4], CMD_BYE_REPLY);
	zsock_close(c->sock);
}

static void compute_user_digest(const uint8_t nonce[NETMIDI2_NONCE_SIZE], const char *user,
				const char *password, uint8_t out[DIGEST_SIZE])
{
	const struct device *dev = device_get_binding(CONFIG_CRYPTO_MBEDTLS_SHIM_DRV_NAME);
	struct hash_ctx ctx = {0};
	struct hash_pkt hash = {.ctx = &ctx, .out_buf = out};

	zassert_not_null(dev);
	ctx.flags = crypto_query_hwcaps(dev);
	zassert_ok(hash_begin_session(dev, &ctx, CRYPTO_HASH_ALGO_SHA256));

	hash.in_buf = (uint8_t *)nonce;
	hash.in_len = NETMIDI2_NONCE_SIZE;
	zassert_ok(hash_update(&ctx, &hash));
	hash.in_buf = (uint8_t *)user;
	hash.in_len = strlen(user);
	zassert_ok(hash_update(&ctx, &hash));
	hash.in_buf = (uint8_t *)password;
	hash.in_len = strlen(password);
	zassert_ok(hash_compute(&ctx, &hash));

	hash_free_session(dev, &ctx);
}

static void compute_digest(const uint8_t nonce[NETMIDI2_NONCE_SIZE], uint8_t out[DIGEST_SIZE])
{
	compute_user_digest(nonce, TEST_USER, TEST_PASSWORD, out);
}

/*
 * A digest that authenticated one session must not authenticate another
 * session that names a user who is not in the user list.
 */
ZTEST(netmidi2, test_unknown_user_rejected)
{
	struct client legit, other;
	uint8_t digest[DIGEST_SIZE];
	uint8_t state;

	client_open(&legit);
	client_open(&other);

	client_invite(&legit);
	client_invite(&other);

	compute_digest(legit.nonce, digest);
	zassert_equal(client_auth(&legit, digest, TEST_USER, &state), CMD_INVITATION_REPLY_ACCEPTED,
		      "Valid user was not accepted");

	zassert_equal(client_auth(&other, digest, "nobody", &state), CMD_INVITATION_REPLY_USER_AUTH,
		      "Unknown user was accepted");
	zassert_equal(state, AUTH_STATE_INCORRECT_DIGEST);

	zsock_close(legit.sock);
	zsock_close(other.sock);
}

/* An unknown user must be rejected even when the client sends a zero digest. */
ZTEST(netmidi2, test_unknown_user_zero_digest_rejected)
{
	static const uint8_t digest[DIGEST_SIZE];
	struct client c;
	uint8_t state;

	client_open(&c);
	client_invite(&c);

	zexpect_equal(client_auth(&c, digest, "nobody", &state), CMD_INVITATION_REPLY_USER_AUTH,
		      "Unknown user was accepted");
	zexpect_equal(state, AUTH_STATE_INCORRECT_DIGEST);

	zsock_close(c.sock);
}

/* Authenticate as a user with the correct digest and expect acceptance */
static void check_user_accepted(const char *user, const char *password)
{
	uint8_t digest[DIGEST_SIZE];
	struct client c;
	uint8_t state;

	client_open(&c);
	client_invite(&c);

	compute_user_digest(c.nonce, user, password, digest);
	zexpect_equal(client_auth(&c, digest, user, &state), CMD_INVITATION_REPLY_ACCEPTED,
		      "User \"%s\" was not accepted", user);

	client_bye(&c);
}

/* A user name that needs zero padding is found */
ZTEST(netmidi2, test_padded_user_name_accepted)
{
	check_user_accepted("bobby", "pw1");
}

/* A user is found even when an earlier user's name starts with its name */
ZTEST(netmidi2, test_user_listed_after_longer_name_accepted)
{
	check_user_accepted("bobb", "pw2");
}

/*
 * Send the correct digest of a listed user, but with a different name, and
 * expect a rejection.
 */
static void check_name_rejected(const char *name, const char *user, const char *password)
{
	uint8_t digest[DIGEST_SIZE];
	struct client c;
	uint8_t state;

	client_open(&c);
	client_invite(&c);

	compute_user_digest(c.nonce, user, password, digest);
	zexpect_equal(client_auth(&c, digest, name, &state), CMD_INVITATION_REPLY_USER_AUTH,
		      "Name \"%s\" was accepted as user \"%s\"", name, user);
	zexpect_equal(state, AUTH_STATE_INCORRECT_DIGEST);

	zsock_close(c.sock);
}

/*
 * A name that fills its last payload word, so it has no zero padding, is not
 * a longer user name that it is a prefix of.
 */
ZTEST(netmidi2, test_user_name_prefix_rejected)
{
	check_name_rejected("bobb", "bobby", "pw1");
}

/* An empty name is not the first user in the list */
ZTEST(netmidi2, test_empty_user_name_rejected)
{
	check_name_rejected("", TEST_USER, TEST_PASSWORD);
}

/*
 * The host asked for Invitation with User Authentication. An Invitation with
 * Authentication ends the pending session with Bye (Authentication failed),
 * so the old nonce is no longer accepted and a new Invitation starts again.
 */
ZTEST(netmidi2, test_invitation_with_auth_on_user_ep_rejected)
{
	uint8_t digest[DIGEST_SIZE];
	uint8_t reply[64];
	struct client c;
	uint8_t state;

	client_open(&c);
	client_invite(&c);
	compute_digest(c.nonce, digest);

	zexpect_equal(client_auth_cmd(&c, CMD_INVITATION_WITH_AUTH, digest, "", &state, reply),
		      CMD_BYE, "Invitation with Authentication did not get Bye");
	/* The Bye Reason is command specific data byte 1 */
	zexpect_equal(reply[6], BYE_AUTH_FAILED);

	/* The pending session is gone, so a valid digest for its nonce is not expected */
	zexpect_equal(client_auth_cmd(&c, CMD_INVITATION_WITH_USER_AUTH, digest, TEST_USER, &state,
				      reply),
		      CMD_NAK, "Session stayed pending after the Bye");
	zexpect_equal(reply[6], NAK_COMMAND_NOT_EXPECTED);

	client_invite(&c);
	compute_digest(c.nonce, digest);
	zexpect_equal(client_auth(&c, digest, TEST_USER, &state), CMD_INVITATION_REPLY_ACCEPTED,
		      "New invitation after the Bye was not accepted");

	client_bye(&c);
}

static void client_connect(struct client *c)
{
	uint8_t digest[DIGEST_SIZE];
	uint8_t state;

	k_msgq_purge(&rx_umps);
	client_open(c);
	client_invite(c);
	compute_digest(c->nonce, digest);
	zassert_equal(client_auth(c, digest, TEST_USER, &state), CMD_INVITATION_REPLY_ACCEPTED,
		      "Valid user was not accepted");
}

/*
 * Repeated UMP Data Commands with already-processed sequence numbers (FEC
 * repeats) must be skipped without re-delivering the UMP payload.
 * See M2-124-UM: 5.6 Sequence Numbers, 7.2 Mechanisms for Protecting Data
 * Stream Integrity, 7.2.2 Forward Error Correction (FEC).
 */
ZTEST(netmidi2, test_ump_data_fec_duplicates_skipped)
{
	uint8_t pkt1[12] = {'M', 'I', 'D', 'I'};
	uint8_t pkt2[20] = {'M', 'I', 'D', 'I'};
	struct midi_ump ump;
	struct client c;

	client_connect(&c);

	sys_put_be32((CMD_UMP_DATA << 24) | (1U << 16) | 0U, &pkt1[4]);
	sys_put_be32(0x20903c7fU, &pkt1[8]);
	client_send(&c, pkt1, sizeof(pkt1));

	zassert_ok(k_msgq_get(&rx_umps, &ump, K_MSEC(REPLY_TIMEOUT_MS)));
	zexpect_equal(ump.data[0], 0x20903c7fU);

	/* Bundle FEC repeat of seq 0 followed by new seq 1 in one UDP packet */
	sys_put_be32((CMD_UMP_DATA << 24) | (1U << 16) | 0U, &pkt2[4]);
	sys_put_be32(0x20903c7fU, &pkt2[8]);
	sys_put_be32((CMD_UMP_DATA << 24) | (1U << 16) | 1U, &pkt2[12]);
	sys_put_be32(0x20803c00U, &pkt2[16]);
	client_send(&c, pkt2, sizeof(pkt2));

	zassert_ok(k_msgq_get(&rx_umps, &ump, K_MSEC(REPLY_TIMEOUT_MS)));
	zexpect_equal(ump.data[0], 0x20803c00U);
	zexpect_equal(k_msgq_num_used_get(&rx_umps), 0U, "Duplicate FEC UMP was delivered");

	client_bye(&c);
}

/*
 * A Zero-Length UMP Data Command (idle keep-alive) must be accepted without
 * sending a NAK, and must advance the expected Rx sequence number.
 * See M2-124-UM: 7.2.1 Declaring Idle Period: Zero Length UMP Data Command.
 */
ZTEST(netmidi2, test_ump_data_zero_length_accepted)
{
	uint8_t pkt_idle[8] = {'M', 'I', 'D', 'I'};
	uint8_t pkt_note[12] = {'M', 'I', 'D', 'I'};
	struct midi_ump ump;
	struct client c;

	client_connect(&c);

	sys_put_be32((CMD_UMP_DATA << 24) | (0U << 16) | 0U, &pkt_idle[4]);
	client_send(&c, pkt_idle, sizeof(pkt_idle));

	sys_put_be32((CMD_UMP_DATA << 24) | (1U << 16) | 1U, &pkt_note[4]);
	sys_put_be32(0x20903c7fU, &pkt_note[8]);
	client_send(&c, pkt_note, sizeof(pkt_note));

	zassert_ok(k_msgq_get(&rx_umps, &ump, K_MSEC(REPLY_TIMEOUT_MS)));
	zexpect_equal(ump.data[0], 0x20903c7fU);
	zexpect_equal(k_msgq_num_used_get(&rx_umps), 0U);

	/* Expect BYE_REPLY rather than a queued NAK for the zero-length packet */
	client_bye(&c);
}

/*
 * A UMP Data Command may carry multiple UMPs (up to 64 words), while a
 * truncated UMP must be rejected with NAK (Command Malformed).
 * See M2-124-UM: 7.1 UMP Data Command, A.1.3 UDP Packet with multiple UMP
 * messages.
 */
ZTEST(netmidi2, test_ump_data_multi_ump_and_truncated)
{
	uint8_t pkt_multi[20] = {'M', 'I', 'D', 'I'};
	uint8_t pkt_trunc[16] = {'M', 'I', 'D', 'I'};
	uint8_t pkt_valid[12] = {'M', 'I', 'D', 'I'};
	uint8_t reply[64];
	struct midi_ump ump;
	struct client c;

	client_connect(&c);

	/* 32-bit MIDI 1.0 UMP (1 word) + 64-bit MIDI 2.0 UMP (2 words) */
	sys_put_be32((CMD_UMP_DATA << 24) | (3U << 16) | 0U, &pkt_multi[4]);
	sys_put_be32(0x20903c7fU, &pkt_multi[8]);
	sys_put_be32(0x40903c00U, &pkt_multi[12]);
	sys_put_be32(0x80000000U, &pkt_multi[16]);
	client_send(&c, pkt_multi, sizeof(pkt_multi));

	zassert_ok(k_msgq_get(&rx_umps, &ump, K_MSEC(REPLY_TIMEOUT_MS)));
	zexpect_equal(ump.data[0], 0x20903c7fU);

	zassert_ok(k_msgq_get(&rx_umps, &ump, K_MSEC(REPLY_TIMEOUT_MS)));
	zexpect_equal(ump.data[0], 0x40903c00U);
	zexpect_equal(ump.data[1], 0x80000000U);
	zexpect_equal(k_msgq_num_used_get(&rx_umps), 0U);

	/*
	 * Valid 32-bit UMP followed by a truncated 64-bit UMP (only 1 of 2
	 * words present): must be rejected without delivering the first UMP
	 * or advancing rx_ump_seq.
	 */
	sys_put_be32((CMD_UMP_DATA << 24) | (2U << 16) | 1U, &pkt_trunc[4]);
	sys_put_be32(0x20903c7fU, &pkt_trunc[8]);
	sys_put_be32(0x40903c00U, &pkt_trunc[12]);
	client_send(&c, pkt_trunc, sizeof(pkt_trunc));

	client_recv(&c, reply, sizeof(reply));
	zexpect_equal(reply[4], CMD_NAK);
	zexpect_equal(reply[6], NAK_COMMAND_MALFORMED);
	zexpect_equal(k_msgq_num_used_get(&rx_umps), 0U,
		      "Partial UMP delivered from malformed cmd");

	/* Sequence 1 must still be accepted since the malformed packet did not advance seq */
	sys_put_be32((CMD_UMP_DATA << 24) | (1U << 16) | 1U, &pkt_valid[4]);
	sys_put_be32(0x20803c00U, &pkt_valid[8]);
	client_send(&c, pkt_valid, sizeof(pkt_valid));

	zassert_ok(k_msgq_get(&rx_umps, &ump, K_MSEC(REPLY_TIMEOUT_MS)));
	zexpect_equal(ump.data[0], 0x20803c00U);
	zexpect_equal(k_msgq_num_used_get(&rx_umps), 0U);

	client_bye(&c);
}

/*
 * A maximum-size 64-word UMP Data Command (264 bytes including UDP and
 * command headers) must be received and delivered in full.
 * See M2-124-UM: 7.1 UMP Data Command / Table 29.
 */
ZTEST(netmidi2, test_ump_data_max_64_words)
{
	uint8_t pkt[4 + 4 + (64 * 4)] = {'M', 'I', 'D', 'I'};
	struct midi_ump ump;
	struct client c;

	client_connect(&c);

	sys_put_be32((CMD_UMP_DATA << 24) | (64U << 16) | 0U, &pkt[4]);
	for (uint32_t i = 0U; i < 64U; i++) {
		sys_put_be32(0x2090007fU | (i << 8), &pkt[8 + (i * 4U)]);
	}
	client_send(&c, pkt, sizeof(pkt));

	for (uint32_t i = 0U; i < 64U; i++) {
		zassert_ok(k_msgq_get(&rx_umps, &ump, K_MSEC(REPLY_TIMEOUT_MS)));
		zexpect_equal(ump.data[0], 0x2090007fU | (i << 8));
	}
	zexpect_equal(k_msgq_num_used_get(&rx_umps), 0U);

	client_bye(&c);
}

static void *netmidi2_setup(void)
{
	host_ep.addr4.sin_port = net_htons(HOST_PORT);
	host_ep.rx_packet_cb = test_rx_cb;
	zassert_ok(netmidi2_host_ep_start(&host_ep));

	return NULL;
}

ZTEST_SUITE(netmidi2, NULL, netmidi2_setup, NULL, NULL, NULL);
