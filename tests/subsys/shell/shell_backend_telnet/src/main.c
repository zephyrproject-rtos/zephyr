/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/net/loopback.h>
#include <zephyr/net/socket.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_telnet.h>

#include <string.h>

#define IAC  0xFF
#define NOP  0xF1
#define WILL 0xFB
#define DO   0xFD
#define ECHO 0x01

/* Time to wait for the socket service thread to deliver a segment. */
#define RX_TIMEOUT_MS 2000
#define RX_POLL_MS    10

struct shell_telnet_fixture {
	const struct shell *sh;
	struct shell_telnet *ctx;
	int sock;
};

static struct shell_telnet_fixture fixture;

static int telnet_connect_client(void)
{
	struct net_sockaddr_in addr = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(CONFIG_SHELL_TELNET_PORT),
	};
	int sock;
	int ret;

	ret = net_addr_pton(NET_AF_INET, "127.0.0.1", &addr.sin_addr);
	zassert_equal(ret, 0, "net_addr_pton failed");

	sock = zsock_socket(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP);
	zassert_true(sock >= 0, "socket failed: %d", errno);

	ret = zsock_connect(sock, (struct net_sockaddr *)&addr, sizeof(addr));
	zassert_equal(ret, 0, "connect failed: %d", errno);

	return sock;
}

static void *telnet_setup(void)
{
	fixture.sh = shell_backend_telnet_get_ptr();
	zassert_not_null(fixture.sh, "telnet backend not registered");

	fixture.ctx = (struct shell_telnet *)fixture.sh->iface->ctx;

	/* The shell thread drains rx_buf as soon as the backend reports
	 * data. Keep it suspended so the tests can inspect what the IAC
	 * filter left in the buffer, including segments that fill it.
	 */
	k_thread_suspend(fixture.sh->ctx->tid);

	fixture.sock = telnet_connect_client();

	return &fixture;
}

static void telnet_after(void *data)
{
	struct shell_telnet_fixture *f = data;

#if defined(CONFIG_NET_LOOPBACK_SIMULATE_PACKET_DROP)
	(void)loopback_set_packet_drop_ratio(0.0f);
#endif

	k_mutex_lock(&f->ctx->rx_lock, K_FOREVER);
	f->ctx->rx_len = 0;
	memset(f->ctx->rx_buf, 0, sizeof(f->ctx->rx_buf));
	k_mutex_unlock(&f->ctx->rx_lock);
}

static void telnet_teardown(void *data)
{
	struct shell_telnet_fixture *f = data;

#if defined(CONFIG_NET_LOOPBACK_SIMULATE_PACKET_DROP)
	(void)loopback_set_packet_drop_ratio(0.0f);
#endif

	if (f->sock >= 0) {
		(void)zsock_close(f->sock);
		f->sock = -1;
	}
	k_thread_resume(f->sh->ctx->tid);
}

static size_t rx_len_get(struct shell_telnet_fixture *f)
{
	size_t len;

	k_mutex_lock(&f->ctx->rx_lock, K_FOREVER);
	len = f->ctx->rx_len;
	k_mutex_unlock(&f->ctx->rx_lock);

	return len;
}

#if defined(CONFIG_SHELL_TELNET_KEEPALIVE)
static uint32_t session_get(struct shell_telnet_fixture *f)
{
	uint32_t session;

	k_mutex_lock(&f->ctx->tx_lock, K_FOREVER);
	session = f->ctx->session;
	k_mutex_unlock(&f->ctx->tx_lock);

	return session;
}
#endif

/* Send one segment and check the bytes the filter stored for the shell. */
static void send_and_check_sock(struct shell_telnet_fixture *f, int sock, const uint8_t *tx,
				size_t tx_len, const uint8_t *expected, size_t expected_len)
{
	uint8_t rx_buf[CONFIG_SHELL_CMD_BUFF_SIZE];
	size_t rx_len;
	uint8_t cmd_len;
	ssize_t sent;

	sent = zsock_send(sock, tx, tx_len, 0);
	zassert_equal(sent, (ssize_t)tx_len, "send returned %zd", sent);

	for (int i = 0; i < RX_TIMEOUT_MS / RX_POLL_MS; i++) {
		if (rx_len_get(f) == expected_len) {
			break;
		}
		k_msleep(RX_POLL_MS);
	}

	/* Let any trailing command bytes be processed too. */
	k_msleep(RX_POLL_MS * 5);

	k_mutex_lock(&f->ctx->rx_lock, K_FOREVER);
	rx_len = f->ctx->rx_len;
	cmd_len = f->ctx->cmd_len;
	memcpy(rx_buf, f->ctx->rx_buf, sizeof(rx_buf));
	k_mutex_unlock(&f->ctx->rx_lock);

	zassert_equal(rx_len, expected_len, "rx_len %zu, expected %zu", rx_len, expected_len);
	zassert_equal(cmd_len, 0, "command state not reset (%u)", cmd_len);
	zassert_mem_equal(rx_buf, expected, expected_len, "filtered data mismatch");
}

static void send_and_check(struct shell_telnet_fixture *f, const uint8_t *tx, size_t tx_len,
			   const uint8_t *expected, size_t expected_len)
{
	send_and_check_sock(f, f->sock, tx, tx_len, expected, expected_len);
}

#if defined(CONFIG_SHELL_TELNET_KEEPALIVE)
static bool sockaddr_matches(const struct net_sockaddr_storage *a,
			     const struct net_sockaddr_storage *b)
{
	if (a->ss_family != b->ss_family) {
		return false;
	}

#if defined(CONFIG_NET_IPV4)
	if (a->ss_family == NET_AF_INET) {
		const struct net_sockaddr_in *a4 = (const struct net_sockaddr_in *)a;
		const struct net_sockaddr_in *b4 = (const struct net_sockaddr_in *)b;

		return a4->sin_port == b4->sin_port &&
		       memcmp(&a4->sin_addr, &b4->sin_addr, sizeof(a4->sin_addr)) == 0;
	}
#endif

	return false;
}

static int find_server_client_fd(struct shell_telnet_fixture *f, int client_sock)
{
	struct net_sockaddr_storage local_addr = {0};
	net_socklen_t local_len = sizeof(local_addr);
	int cand_fds[SHELL_TELNET_POLLFD_COUNT];
	int ret;

	ret = zsock_getsockname(client_sock, (struct net_sockaddr *)&local_addr, &local_len);
	zassert_equal(ret, 0, "getsockname failed: %d", errno);

	k_mutex_lock(&f->ctx->tx_lock, K_FOREVER);
	for (size_t i = 0; i < SHELL_TELNET_POLLFD_COUNT; i++) {
		cand_fds[i] = f->ctx->fds[i].fd;
	}
	k_mutex_unlock(&f->ctx->tx_lock);

	for (size_t i = 0; i < SHELL_TELNET_POLLFD_COUNT; i++) {
		struct net_sockaddr_storage peer_addr = {0};
		net_socklen_t peer_len = sizeof(peer_addr);

		if (cand_fds[i] < 0) {
			continue;
		}

		if (zsock_getpeername(cand_fds[i], (struct net_sockaddr *)&peer_addr,
				      &peer_len) == 0 &&
		    sockaddr_matches(&local_addr, &peer_addr)) {
			return cand_fds[i];
		}
	}

	return -1;
}
static void assert_socket_option(int sock, int level, int option, int expected)
{
	int actual = -1;
	net_socklen_t len = sizeof(actual);
	int ret;

	ret = zsock_getsockopt(sock, level, option, &actual, &len);
	zassert_equal(ret, 0, "getsockopt(%d) failed: %d", option, errno);
	zassert_equal(len, sizeof(actual), "unexpected option length %u", len);
	zassert_equal(actual, expected, "option %d got %d, expected %d", option, actual, expected);
}
#endif

ZTEST_F(shell_telnet, test_data_only)
{
	static const uint8_t tx[] = "hello";

	send_and_check(fixture, tx, sizeof(tx) - 1, tx, sizeof(tx) - 1);
}

ZTEST_F(shell_telnet, test_iac_between_data)
{
	static const uint8_t tx[] = {'a', 'b', 'c', IAC, WILL, ECHO, 'd',
				     'e', 'f', IAC, NOP, 'g',  'h'};
	static const uint8_t expected[] = "abcdefgh";

	send_and_check(fixture, tx, sizeof(tx), expected, sizeof(expected) - 1);
}

ZTEST_F(shell_telnet, test_iac_at_start)
{
	static const uint8_t tx[] = {IAC, DO, ECHO, 'a', 'b', 'c'};
	static const uint8_t expected[] = "abc";

	send_and_check(fixture, tx, sizeof(tx), expected, sizeof(expected) - 1);
}

ZTEST_F(shell_telnet, test_iac_at_end)
{
	static const uint8_t tx[] = {'a', 'b', 'c', IAC, DO, ECHO};
	static const uint8_t expected[] = "abc";

	send_and_check(fixture, tx, sizeof(tx), expected, sizeof(expected) - 1);
}

/* A segment that fills rx_buf, with a command before its last data byte.
 * Removing the command must only move the bytes that follow it; moving
 * the whole logical length instead runs past rx_buf into the fields
 * after it.
 */
ZTEST_F(shell_telnet, test_iac_near_end_of_full_buffer)
{
	uint8_t tx[CONFIG_SHELL_CMD_BUFF_SIZE];
	uint8_t expected[CONFIG_SHELL_CMD_BUFF_SIZE - 3];
	const size_t prefix = sizeof(tx) - 4;

	memset(tx, 'A', prefix);
	tx[prefix] = IAC;
	tx[prefix + 1] = DO;
	tx[prefix + 2] = ECHO;
	tx[prefix + 3] = 'D';

	memset(expected, 'A', prefix);
	expected[prefix] = 'D';

	send_and_check(fixture, tx, sizeof(tx), expected, sizeof(expected));
}

#if defined(CONFIG_SHELL_TELNET_KEEPALIVE)
ZTEST_F(shell_telnet, test_keepalive_socket_options)
{
	static const uint8_t ping[] = "ka";
	int server_fd;

	/* Confirm the backend has accepted the client connection. */
	send_and_check(fixture, ping, sizeof(ping) - 1, ping, sizeof(ping) - 1);

	server_fd = find_server_client_fd(fixture, fixture->sock);
	zassert_true(server_fd >= 0, "Could not locate accepted telnet client fd");

	assert_socket_option(server_fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_KEEPALIVE, 1);
	assert_socket_option(server_fd, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPIDLE,
			     CONFIG_SHELL_TELNET_KEEPALIVE_IDLE);
	assert_socket_option(server_fd, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPINTVL,
			     CONFIG_SHELL_TELNET_KEEPALIVE_INTVL);
	assert_socket_option(server_fd, NET_IPPROTO_TCP, ZSOCK_TCP_KEEPCNT,
			     CONFIG_SHELL_TELNET_KEEPALIVE_CNT);
}

ZTEST_F(shell_telnet, test_keepalive_idle_reachable_stays_connected)
{
	static const uint8_t before[] = "idle1";
	static const uint8_t after[] = "idle2";
	uint32_t session_before;
	const int32_t budget_ms =
		(CONFIG_SHELL_TELNET_KEEPALIVE_IDLE +
		 CONFIG_SHELL_TELNET_KEEPALIVE_INTVL * CONFIG_SHELL_TELNET_KEEPALIVE_CNT) * 1000;

	send_and_check(fixture, before, sizeof(before) - 1, before, sizeof(before) - 1);
	session_before = session_get(fixture);

	k_mutex_lock(&fixture->ctx->rx_lock, K_FOREVER);
	fixture->ctx->rx_len = 0;
	k_mutex_unlock(&fixture->ctx->rx_lock);

	/* Stay quiet past the full keepalive detection budget (budget + 2 s). */
	k_msleep(budget_ms + 2000);

	zassert_equal(session_get(fixture), session_before,
		      "Reachable idle client session was unexpectedly closed");
	send_and_check(fixture, after, sizeof(after) - 1, after, sizeof(after) - 1);
}
#endif

#if defined(CONFIG_SHELL_TELNET_KEEPALIVE) && defined(CONFIG_NET_LOOPBACK_SIMULATE_PACKET_DROP)
ZTEST_F(shell_telnet, test_keepalive_silent_loss_recovery)
{
	static const uint8_t payload_a[] = "clientA";
	static const uint8_t payload_b[] = "clientB";
	uint32_t session_a;
	uint32_t session_retired;
	int dropped_before;
	int dropped_after;
	int client_a = fixture->sock;
	int client_b = -1;
	int ret;
	const int32_t deadline_s = CONFIG_SHELL_TELNET_KEEPALIVE_IDLE +
		(CONFIG_SHELL_TELNET_KEEPALIVE_INTVL * CONFIG_SHELL_TELNET_KEEPALIVE_CNT) + 5;
	const int32_t deadline_ms = deadline_s * MSEC_PER_SEC;
	int64_t deadline;

	/* Step 1: Verify Client A works and settle traffic. */
	send_and_check_sock(fixture, client_a, payload_a, sizeof(payload_a) - 1,
			    payload_a, sizeof(payload_a) - 1);
	session_a = session_get(fixture);

	k_mutex_lock(&fixture->ctx->rx_lock, K_FOREVER);
	fixture->ctx->rx_len = 0;
	memset(fixture->ctx->rx_buf, 0, sizeof(fixture->ctx->rx_buf));
	k_mutex_unlock(&fixture->ctx->rx_lock);

	k_msleep(200);

	/* Step 2 & 3: Drop 100% of loopback packets while keeping Client A open. */
	dropped_before = loopback_get_num_dropped_packets();
	ret = loopback_set_packet_drop_ratio(1.0f);
	zassert_equal(ret, 0, "Failed to enable loopback packet drop: %d", ret);

	/* Step 4: Wait for keepalive probes to retire Client A's session. */
	deadline = k_uptime_get() + deadline_ms;
	while (session_get(fixture) == session_a && k_uptime_get() < deadline) {
		k_msleep(50);
	}

	session_retired = session_get(fixture);
	dropped_after = loopback_get_num_dropped_packets();

	/* Restore delivery before assertions so cleanup is always clean. */
	ret = loopback_set_packet_drop_ratio(0.0f);
	zassert_equal(ret, 0, "Failed to restore loopback delivery: %d", ret);

	zassert_not_equal(session_retired, session_a,
			  "Vanished client session was not retired by keepalive");
	zassert_true(dropped_after > dropped_before,
		     "Expected dropped keepalive probes (%d -> %d)", dropped_before, dropped_after);

	/* Step 5: Keep Client A open while connecting Client B to prove no FIN helped. */
	client_b = telnet_connect_client();
	send_and_check_sock(fixture, client_b, payload_b, sizeof(payload_b) - 1,
			    payload_b, sizeof(payload_b) - 1);
	zassert_not_equal(session_get(fixture), session_retired,
			  "Replacement client session did not advance");

	/* Hand Client B to fixture and close stale Client A. */
	fixture->sock = client_b;
	(void)zsock_close(client_a);
}
#endif

ZTEST_SUITE(shell_telnet, NULL, telnet_setup, NULL, telnet_after, telnet_teardown);
