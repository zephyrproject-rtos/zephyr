/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/crypto/crypto.h>
#include <zephyr/net/midi2.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define HOST_PORT   5673
#define SECRET_PORT 5674
#define EXTRA_PORT  5675

#define CMD_INVITATION                 0x01
#define CMD_INVITATION_WITH_AUTH       0x02
#define CMD_INVITATION_WITH_USER_AUTH  0x03
#define CMD_INVITATION_REPLY_ACCEPTED  0x10
#define CMD_INVITATION_REPLY_AUTH      0x12
#define CMD_INVITATION_REPLY_USER_AUTH 0x13
#define CMD_BYE                        0xF0
#define CMD_BYE_REPLY                  0xF1
#define CMD_NAK                        0x8F
#define CAP_INV_WITH_AUTH              BIT(0)
#define CAP_INV_WITH_USER_AUTH         BIT(1)
#define AUTH_STATE_FIRST_REQUEST       0x00
#define AUTH_STATE_INCORRECT_DIGEST    0x01
#define BYE_AUTH_FAILED                0x43
#define NAK_COMMAND_NOT_EXPECTED       0x02

#define DIGEST_SIZE      32
#define REPLY_TIMEOUT_MS 1000

#define TEST_USER     "user"
#define TEST_PASSWORD "secret"
#define TEST_SECRET   "shared"

/* "bobby" needs zero padding, and is listed before "bobb", a prefix of it */
NETMIDI2_EP_DEFINE_WITH_USERS(host_ep, "zt", NULL, 0,
			      {.name = TEST_USER, .password = TEST_PASSWORD},
			      {.name = "bobby", .password = "pw1"},
			      {.name = "bobb", .password = "pw2"});

/* Hosted next to host_ep, CONFIG_NETMIDI2_HOST_MAX_ENDPOINTS is 2 */
NETMIDI2_EP_DEFINE_WITH_AUTH(secret_ep, "zs", NULL, 0, TEST_SECRET);

/* One endpoint more than CONFIG_NETMIDI2_HOST_MAX_ENDPOINTS */
NETMIDI2_EP_DEFINE(extra_ep, "zx", NULL, 0);

struct client {
	int sock;
	uint16_t port;
	uint8_t nonce[NETMIDI2_NONCE_SIZE];
};

static void client_send(const struct client *c, const uint8_t *buf, size_t len)
{
	struct net_sockaddr_in host = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(c->port),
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

/* Open a client of the endpoint that listens on port */
static void client_open_port(struct client *c, uint16_t port)
{
	c->port = port;
	c->sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(c->sock >= 0, "Cannot create client socket (%d)", -errno);
}

static void client_open(struct client *c)
{
	client_open_port(c, HOST_PORT);
}

/*
 * Send an invitation with the capabilities caps, expect the authentication
 * request reply_cmd and store its nonce.
 */
static void client_invite_caps(struct client *c, uint8_t caps, uint8_t reply_cmd)
{
	uint8_t pkt[8] = {'M', 'I', 'D', 'I'};
	uint8_t reply[64];
	size_t len;

	sys_put_be32((CMD_INVITATION << 24) | caps, &pkt[4]);
	client_send(c, pkt, sizeof(pkt));

	len = client_recv(c, reply, sizeof(reply));
	zassert_equal(reply[4], reply_cmd);
	zassert_equal(reply[7], AUTH_STATE_FIRST_REQUEST);
	zassert_true(len >= 8 + NETMIDI2_NONCE_SIZE);
	memcpy(c->nonce, &reply[8], NETMIDI2_NONCE_SIZE);
}

/* Send an invitation to the user authentication endpoint and store the nonce */
static void client_invite(struct client *c)
{
	client_invite_caps(c, CAP_INV_WITH_USER_AUTH, CMD_INVITATION_REPLY_USER_AUTH);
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

/*
 * Both endpoints receive. Establish a session with the shared secret
 * endpoint, which was started second, and then with the user endpoint.
 */
ZTEST(netmidi2, test_shared_secret_ep_accepted)
{
	uint8_t digest[DIGEST_SIZE];
	uint8_t reply[64];
	struct client c;
	uint8_t state;

	client_open_port(&c, SECRET_PORT);
	client_invite_caps(&c, CAP_INV_WITH_AUTH, CMD_INVITATION_REPLY_AUTH);

	compute_user_digest(c.nonce, "", TEST_SECRET, digest);
	zexpect_equal(client_auth_cmd(&c, CMD_INVITATION_WITH_AUTH, digest, "", &state, reply),
		      CMD_INVITATION_REPLY_ACCEPTED, "Shared secret was not accepted");

	client_bye(&c);

	check_user_accepted(TEST_USER, TEST_PASSWORD);
}

/*
 * The host asked for Invitation with Authentication. An Invitation with User
 * Authentication ends the pending session with Bye (Authentication failed),
 * so the old nonce is no longer accepted and a new Invitation starts again.
 */
ZTEST(netmidi2, test_invitation_with_user_auth_on_secret_ep_rejected)
{
	uint8_t digest[DIGEST_SIZE];
	uint8_t reply[64];
	struct client c;
	uint8_t state;

	client_open_port(&c, SECRET_PORT);
	client_invite_caps(&c, CAP_INV_WITH_AUTH | CAP_INV_WITH_USER_AUTH,
			   CMD_INVITATION_REPLY_AUTH);

	compute_user_digest(c.nonce, "", TEST_SECRET, digest);
	zexpect_equal(client_auth_cmd(&c, CMD_INVITATION_WITH_USER_AUTH, digest, TEST_USER, &state,
				      reply),
		      CMD_BYE, "Invitation with User Authentication did not get Bye");
	/* The Bye Reason is command specific data byte 1 */
	zexpect_equal(reply[6], BYE_AUTH_FAILED);

	/* The pending session is gone, so a valid digest for its nonce is not expected */
	zexpect_equal(client_auth_cmd(&c, CMD_INVITATION_WITH_AUTH, digest, "", &state, reply),
		      CMD_NAK, "Session stayed pending after the Bye");
	zexpect_equal(reply[6], NAK_COMMAND_NOT_EXPECTED);

	client_invite_caps(&c, CAP_INV_WITH_AUTH | CAP_INV_WITH_USER_AUTH,
			   CMD_INVITATION_REPLY_AUTH);
	compute_user_digest(c.nonce, "", TEST_SECRET, digest);
	zexpect_equal(client_auth_cmd(&c, CMD_INVITATION_WITH_AUTH, digest, "", &state, reply),
		      CMD_INVITATION_REPLY_ACCEPTED,
		      "New invitation after the Bye was not accepted");

	client_bye(&c);
}

/*
 * Starting one endpoint more than CONFIG_NETMIDI2_HOST_MAX_ENDPOINTS fails
 * and closes the socket it opened, so its port is free again.
 */
ZTEST(netmidi2, test_endpoint_limit)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(EXTRA_PORT),
	};
	int sock;

	extra_ep.addr4.sin_port = net_htons(EXTRA_PORT);
	zexpect_equal(netmidi2_host_ep_start(&extra_ep), -ENOMEM,
		      "Endpoint over the limit was started");

	sock = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	zassert_true(sock >= 0, "Cannot create socket (%d)", -errno);
	zexpect_ok(zsock_bind(sock, (struct net_sockaddr *)&addr, sizeof(addr)),
		   "Port of the failed endpoint is still bound (%d)", -errno);
	zsock_close(sock);
}

static void *netmidi2_setup(void)
{
	host_ep.addr4.sin_port = net_htons(HOST_PORT);
	zassert_ok(netmidi2_host_ep_start(&host_ep));

	secret_ep.addr4.sin_port = net_htons(SECRET_PORT);
	zassert_ok(netmidi2_host_ep_start(&secret_ep));

	return NULL;
}

ZTEST_SUITE(netmidi2, NULL, netmidi2_setup, NULL, NULL, NULL);
