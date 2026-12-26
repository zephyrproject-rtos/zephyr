/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-License-Identifier: Apache-2.0
 */

/* Websocket client tests over a real TCP connection on the loopback
 * interface. The frame tests in main.c feed data straight into the parser
 * with CONFIG_NET_TEST, which stubs out the socket I/O of the websocket
 * library; the cases here need that I/O, so they build only in the scenario
 * that turns CONFIG_NET_TEST off. A server thread completes the handshake and
 * then drives the connection.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_WEBSOCKET_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/websocket.h>
#include <zephyr/net/tls_credentials.h>
#include <zephyr/sys/base64.h>

#include <psa/crypto.h>

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
#include <mbedtls/ssl.h>
#endif

#include "websocket_internal.h"

#define SERVER_ADDR "::1"

/* base64 of a SHA-1 digest */
#define ACCEPT_KEY_LEN 28

/* The client always offers a base64 encoded 16 byte key */
#define CLIENT_KEY_LEN 24

#define SRV_STACK_SIZE 4096
#define SRV_DONE_TIMEOUT K_SECONDS(5)
#define SRV_REPLY_TIMEOUT_MS 1000
#define CONNECT_TIMEOUT_MS 2000
#define RECV_TIMEOUT_MS 2000
#define SEND_TIMEOUT_MS 500
#define STALL_RELEASE_TIMEOUT K_SECONDS(10)

/* Enough rounds of this to fill the receive window the scenario configures,
 * with margin for whatever the stack buffers on top of it.
 */
#define SEND_CHUNK_LEN 256
#define SEND_CHUNKS_MAX 64

#define TMP_BUF_LEN 256
#define RECV_BUF_LEN 64

/* What the server keeps of the bytes it reads back from the client */
#define SRV_RX_BUF_LEN 2048

/* How long the server stops reading in SRV_PAUSE */
#define SRV_PAUSE_MS 300

static const char rsp_fmt[] =
	"HTTP/1.1 101 Switching Protocols\r\n"
	"Upgrade: websocket\r\n"
	"Connection: Upgrade\r\n"
	"Sec-WebSocket-Accept: %s\r\n\r\n";

/* What the server does once the handshake is complete */
enum srv_mode {
	SRV_SILENT,		/* nothing, wait for the client to go away */
	SRV_CLOSE,		/* send an empty CLOSE frame */
	SRV_CLOSE_FRAGMENTED,	/* send a CLOSE frame with the FIN bit clear */
	SRV_STALL,		/* stop reading until released, then drain */
	SRV_FRAMES,		/* check that client frames are not interleaved */
	SRV_PAUSE,		/* stop reading for SRV_PAUSE_MS, then drain */
};

/* FIN + CLOSE, no payload, unmasked */
static const uint8_t close_frame[] = { 0x88, 0x00 };

/* CLOSE without FIN. RFC 6455 5.5 forbids fragmenting control frames, but a
 * peer may send one anyway and the client must not come apart over it.
 */
static const uint8_t close_frame_fragmented[] = { 0x08, 0x00 };

static enum srv_mode srv_mode;

/* Use TLS sockets on both sides */
static bool use_tls;

static K_SEM_DEFINE(srv_done, 0, 1);
static K_SEM_DEFINE(srv_release, 0, 1);
static K_THREAD_STACK_DEFINE(srv_stack, SRV_STACK_SIZE);
static struct k_thread srv_thread;

static int srv_listen_sock = -1;
static int client_sock = -1;

/* How many CLOSE frames the server read back from the client */
static int srv_close_frames;

/* How many of those CLOSE frames had the FIN bit set */
static int srv_final_close_frames;

/* How many bytes the server read back from the client in all */
static size_t srv_drained;

/* What the frame checker in SRV_FRAMES mode saw */
static int srv_frames;
static int srv_corrupt;
static K_SEM_DEFINE(srv_frames_done, 0, 1);

/* Payload length of the frames the concurrent senders produce. The server
 * reads slowly, so the receive window fills up and a frame takes more than
 * one TCP write; two unsynchronized senders would then interleave their bytes
 * inside a frame.
 */
#define TX_PAYLOAD_LEN 512

/* How many frames each of the two senders sends */
#define TX_FRAMES 16

#define TX_FRAME_COUNT (2 * TX_FRAMES)

/* The first bytes the server read back from the client */
static uint8_t srv_rx_buf[SRV_RX_BUF_LEN];

/* Each test uses its own port so a lingering connection from the previous one
 * cannot make bind() fail.
 */
static uint16_t srv_port = 9101;

static uint8_t tmp_buf[TMP_BUF_LEN];
static uint8_t recv_buf[RECV_BUF_LEN];
static uint8_t send_buf[SEND_CHUNK_LEN];

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
#define PSK_TAG 1

static const uint8_t psk[] = {0x01, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
			      0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
static const char psk_id[] = "websocket_test";

/* Open a TLS socket that uses the test PSK */
static int open_tls_sock(void)
{
	static const sec_tag_t sec_tags[] = {PSK_TAG};
	/* One fixed cipher suite, as the TLS test depends on record sizes */
	static const int ciphers[] = {MBEDTLS_TLS_PSK_WITH_AES_256_CBC_SHA384};
	int sock;
	int ret;

	sock = zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TLS_1_2);
	zassert_true(sock >= 0, "TLS socket failed (%d)", errno);

	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_SEC_TAG_LIST, sec_tags,
			       sizeof(sec_tags));
	zassert_equal(ret, 0, "failed to set the TLS sec tag (%d)", errno);

	ret = zsock_setsockopt(sock, ZSOCK_SOL_TLS, ZSOCK_TLS_CIPHERSUITE_LIST, ciphers,
			       sizeof(ciphers));
	zassert_equal(ret, 0, "failed to set the cipher suite (%d)", errno);

	return sock;
}
#endif /* CONFIG_NET_SOCKETS_SOCKOPT_TLS */

/* Open a TCP socket, or a TLS socket when the test asks for TLS */
static int open_sock(void)
{
#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
	if (use_tls) {
		return open_tls_sock();
	}
#endif

	return zsock_socket(NET_AF_INET6, NET_SOCK_STREAM, NET_IPPROTO_TCP);
}

/* Derive the Sec-WebSocket-Accept value from the key the client offered, the
 * way RFC 6455 section 4.2.2 describes it.
 */
static int compute_accept(const char *request, char *out, size_t out_len)
{
	static const char key_hdr[] = "Sec-WebSocket-Key: ";
	char buf[CLIENT_KEY_LEN + sizeof(WS_MAGIC) - 1];
	uint8_t digest[WS_SHA1_OUTPUT_LEN];
	size_t digest_len;
	size_t olen;
	const char *key;

	key = strstr(request, key_hdr);
	if (key == NULL) {
		return -ENOENT;
	}

	key += sizeof(key_hdr) - 1;

	memcpy(buf, key, CLIENT_KEY_LEN);
	memcpy(buf + CLIENT_KEY_LEN, WS_MAGIC, sizeof(WS_MAGIC) - 1);

	if (psa_hash_compute(PSA_ALG_SHA_1, (const uint8_t *)buf, sizeof(buf),
			     digest, sizeof(digest),
			     &digest_len) != PSA_SUCCESS) {
		return -EIO;
	}

	if (base64_encode(out, out_len, &olen, digest, digest_len) != 0) {
		return -ENOMEM;
	}

	return 0;
}

/* Count the CLOSE frames in a byte run of client frames, or with final_only
 * only those with the FIN bit set. Client frames are masked, so each carries
 * four mask bytes after the length.
 */
static int count_close_frames(const uint8_t *buf, size_t len, bool final_only)
{
	size_t pos = 0;
	int count = 0;

	while (pos + 2 <= len) {
		uint8_t opcode = buf[pos] & 0x0f;
		size_t plen = buf[pos + 1] & 0x7f;
		size_t hdr = 2 + ((buf[pos + 1] & 0x80) ? 4 : 0);

		if (plen >= 126) {
			/* Not expected from the cases here */
			break;
		}

		if (opcode == WEBSOCKET_OPCODE_CLOSE && (!final_only || (buf[pos] & 0x80) != 0)) {
			count++;
		}

		pos += hdr + plen;
	}

	return count;
}

/* Read whatever the client sends until it closes the connection or goes
 * quiet, and count the CLOSE frames in it.
 */
static void srv_read_reply(int sock)
{
	struct zsock_timeval tv = {
		.tv_sec = SRV_REPLY_TIMEOUT_MS / 1000,
		.tv_usec = (SRV_REPLY_TIMEOUT_MS % 1000) * 1000,
	};
	size_t received = 0;
	int ret;

	(void)zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv,
			       sizeof(tv));

	while (true) {
		if (received < sizeof(srv_rx_buf)) {
			ret = zsock_recv(sock, srv_rx_buf + received, sizeof(srv_rx_buf) - received,
					 0);
		} else {
			/* Keep draining so the client is never left with a
			 * full window, but there is nothing left to inspect.
			 */
			ret = zsock_recv(sock, send_buf, sizeof(send_buf), 0);
		}

		if (ret <= 0) {
			break;
		}

		srv_drained += ret;
		received = MIN(received + ret, sizeof(srv_rx_buf));
	}

	srv_close_frames = count_close_frames(srv_rx_buf, received, false);
	srv_final_close_frames = count_close_frames(srv_rx_buf, received, true);
}

/* Read client frames until all of them arrived and check that every text
 * frame carries one sender's payload untouched. Bytes from both senders in
 * one frame, or a frame of the wrong length, mean the frames were
 * interleaved.
 */
static void srv_check_frames(int sock)
{
	static uint8_t buf[8192];
	struct zsock_timeval tv = {
		.tv_sec = 2,
		.tv_usec = 0,
	};
	size_t have = 0;
	int frames = 0;
	int corrupt = 0;

	(void)zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_RCVTIMEO, &tv,
			       sizeof(tv));

	while (frames < TX_FRAME_COUNT) {
		size_t plen;
		size_t hdr;
		uint8_t opcode;
		uint8_t mask[4];
		uint8_t *payload;
		int ret;

		if (have < 2) {
			goto read_more;
		}

		opcode = buf[0] & 0x0f;
		plen = buf[1] & 0x7f;
		hdr = 2;

		/* Client frames are masked */
		if ((buf[1] & 0x80) == 0) {
			corrupt++;
			break;
		}

		if (plen == 126) {
			if (have < 4) {
				goto read_more;
			}

			plen = ((size_t)buf[2] << 8) | buf[3];
			hdr = 4;
		} else if (plen == 127) {
			if (have < 10) {
				goto read_more;
			}

			plen = ((size_t)buf[6] << 24) |
			       ((size_t)buf[7] << 16) |
			       ((size_t)buf[8] << 8) | buf[9];
			hdr = 10;
		}

		if (opcode == WEBSOCKET_OPCODE_CLOSE) {
			break;
		}

		if (have < hdr + 4 + plen) {
			goto read_more;
		}

		if (opcode != WEBSOCKET_OPCODE_DATA_TEXT ||
		    plen != TX_PAYLOAD_LEN) {
			corrupt++;
			break;
		}

		memcpy(mask, buf + hdr, sizeof(mask));
		payload = buf + hdr + 4;

		for (size_t i = 0; i < plen; i++) {
			payload[i] ^= mask[i % 4];
		}

		for (size_t i = 1; i < plen; i++) {
			if (payload[i] != payload[0]) {
				corrupt++;
				goto out;
			}
		}

		if (payload[0] != 'A' && payload[0] != 'B') {
			corrupt++;
			goto out;
		}

		frames++;
		have -= hdr + 4 + plen;
		memmove(buf, buf + hdr + 4 + plen, have);
		continue;

read_more:
		if (have == sizeof(buf)) {
			corrupt++;
			break;
		}

		ret = zsock_recv(sock, buf + have,
				 MIN(sizeof(buf) - have, 128), 0);
		if (ret <= 0) {
			break;
		}

		have += ret;

		/* Read slowly so the receive window fills and the senders
		 * have to wait in the middle of a frame.
		 */
		k_msleep(1);
	}

out:
	srv_frames = frames;
	srv_corrupt = corrupt;
	k_sem_give(&srv_frames_done);
}

struct tx_sender {
	int ws;
	char fill;
	int frame;
	int ret;
};

static void tx_thread_fn(void *p1, void *p2, void *p3)
{
	struct tx_sender *sender = p1;
	uint8_t payload[TX_PAYLOAD_LEN];

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	memset(payload, sender->fill, sizeof(payload));
	sender->frame = 0;
	sender->ret = 0;

	for (int i = 0; i < TX_FRAMES; i++) {
		sender->ret = websocket_send_msg(sender->ws, payload,
						 sizeof(payload),
						 WEBSOCKET_OPCODE_DATA_TEXT, true,
						 true, SEND_TIMEOUT_MS);
		if (sender->ret != sizeof(payload)) {
			sender->frame = i;
			return;
		}
	}

	sender->ret = 0;
}

static K_THREAD_STACK_DEFINE(tx_stack_a, 4096);
static K_THREAD_STACK_DEFINE(tx_stack_b, 4096);
static struct k_thread tx_thread_a;
static struct k_thread tx_thread_b;

static void srv_thread_fn(void *p1, void *p2, void *p3)
{
	char request[512];
	char response[256];
	char accept[ACCEPT_KEY_LEN + 1];
	int received = 0;
	int sock;
	int ret;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	sock = zsock_accept(srv_listen_sock, NULL, NULL);
	if (sock < 0) {
		goto out;
	}

	/* Read until the end of the request headers */
	while (received < (int)sizeof(request) - 1) {
		ret = zsock_recv(sock, request + received,
				 sizeof(request) - 1 - received, 0);
		if (ret <= 0) {
			goto close;
		}

		received += ret;
		request[received] = '\0';

		if (strstr(request, "\r\n\r\n") != NULL) {
			break;
		}
	}

	if (compute_accept(request, accept, sizeof(accept)) < 0) {
		goto close;
	}

	ret = snprintk(response, sizeof(response), rsp_fmt, accept);
	(void)zsock_send(sock, response, ret, 0);

	switch (srv_mode) {
	case SRV_CLOSE:
		(void)zsock_send(sock, close_frame, sizeof(close_frame), 0);
		break;
	case SRV_CLOSE_FRAGMENTED:
		(void)zsock_send(sock, close_frame_fragmented,
				 sizeof(close_frame_fragmented), 0);
		break;
	case SRV_STALL:
		/* Leave everything the client sends in the receive window */
		(void)k_sem_take(&srv_release, STALL_RELEASE_TIMEOUT);
		break;
	case SRV_FRAMES:
		srv_check_frames(sock);
		break;
	case SRV_PAUSE:
		k_msleep(SRV_PAUSE_MS);
		break;
	default:
		break;
	}

	srv_read_reply(sock);

close:
	(void)zsock_close(sock);
out:
	k_sem_give(&srv_done);
}

static void srv_start(struct net_sockaddr_in6 *addr)
{
	int ret;

	memset(addr, 0, sizeof(*addr));
	addr->sin6_family = NET_AF_INET6;
	addr->sin6_port = net_htons(srv_port);
	zassert_equal(zsock_inet_pton(NET_AF_INET6, SERVER_ADDR,
				      &addr->sin6_addr), 1,
		      "inet_pton failed");

	srv_listen_sock = open_sock();
	zassert_true(srv_listen_sock >= 0, "server socket failed (%d)", errno);

	ret = zsock_bind(srv_listen_sock, (struct net_sockaddr *)addr,
			 sizeof(*addr));
	zassert_equal(ret, 0, "server bind failed (%d)", errno);

	ret = zsock_listen(srv_listen_sock, 1);
	zassert_equal(ret, 0, "server listen failed (%d)", errno);

	k_sem_reset(&srv_done);
	k_sem_reset(&srv_release);
	k_sem_reset(&srv_frames_done);
	srv_close_frames = 0;
	srv_final_close_frames = 0;
	srv_drained = 0;
	srv_frames = 0;
	srv_corrupt = 0;
	memset(srv_rx_buf, 0, sizeof(srv_rx_buf));

	(void)k_thread_create(&srv_thread, srv_stack,
			      K_THREAD_STACK_SIZEOF(srv_stack),
			      srv_thread_fn, NULL, NULL, NULL,
			      k_thread_priority_get(k_current_get()), 0,
			      K_NO_WAIT);
}

static void srv_stop(void)
{
	zassert_equal(k_sem_take(&srv_done, SRV_DONE_TIMEOUT), 0,
		      "server thread did not finish");

	if (srv_listen_sock >= 0) {
		(void)zsock_close(srv_listen_sock);
		srv_listen_sock = -1;
	}

	(void)k_thread_join(&srv_thread, K_SECONDS(1));

	/* Let the connection leave TIME_WAIT so the rounds do not pile up
	 * TCP contexts.
	 */
	k_msleep(CONFIG_NET_TCP_TIME_WAIT_DELAY + 50);
}

/* Start a server in the given mode and complete a handshake against it.
 * Returns the websocket fd.
 */
static int ws_connect(enum srv_mode mode)
{
	struct websocket_request wreq = { 0 };
	struct net_sockaddr_in6 addr;
	int ws;
	int ret;

	srv_mode = mode;
	srv_port++;
	srv_start(&addr);

	client_sock = open_sock();
	zassert_true(client_sock >= 0, "client socket failed (%d)", errno);

	ret = zsock_connect(client_sock, (struct net_sockaddr *)&addr,
			    sizeof(addr));
	zassert_equal(ret, 0, "client connect failed (%d)", errno);

	wreq.host = SERVER_ADDR;
	wreq.url = "/ws";
	wreq.tmp_buf = tmp_buf;
	wreq.tmp_buf_len = sizeof(tmp_buf);

	ws = websocket_connect(client_sock, &wreq, CONNECT_TIMEOUT_MS, NULL);

	return ws;
}

static void client_close(void)
{
	/* websocket_disconnect() releases the websocket fd only, the socket it
	 * was handed stays with us.
	 */
	if (client_sock >= 0) {
		(void)zsock_close(client_sock);
		client_sock = -1;
	}
}

/* Receive the peer's CLOSE, hang up, and check that the client answered it
 * with exactly one CLOSE frame of its own.
 */
static void peer_close_round(enum srv_mode mode)
{
	uint32_t msg_type = 0;
	uint64_t remaining = 0;
	int ws;
	int ret;

	ws = ws_connect(mode);
	zassert_true(ws >= 0, "websocket_connect() failed (%d)", ws);

	ret = websocket_recv_msg(ws, recv_buf, sizeof(recv_buf), &msg_type,
				 &remaining, RECV_TIMEOUT_MS);
	zassert_equal(ret, 0, "expected an empty CLOSE, got %d", ret);
	zassert_true((msg_type & WEBSOCKET_FLAG_CLOSE) != 0,
		     "message type 0x%x is not CLOSE", msg_type);

	ret = websocket_disconnect(ws);
	zassert_equal(ret, 0, "websocket_disconnect() failed (%d)", ret);

	client_close();
	srv_stop();

	zassert_equal(srv_close_frames, 1,
		      "client sent %d CLOSE frames, expected 1",
		      srv_close_frames);
}

/* Every connection must hand its context back, so running more rounds than
 * there are contexts fails on a leaked slot.
 */
#define ROUNDS (CONFIG_WEBSOCKET_MAX_CONTEXTS + 1)

ZTEST(net_websocket_loopback, test_peer_close_releases_context)
{
	for (int i = 0; i < ROUNDS; i++) {
		peer_close_round(SRV_CLOSE);
	}
}

ZTEST(net_websocket_loopback, test_peer_fragmented_close_releases_context)
{
	for (int i = 0; i < ROUNDS; i++) {
		peer_close_round(SRV_CLOSE_FRAGMENTED);
	}
}

/* Send a CLOSE frame from the application, hang up, and check the CLOSE
 * frames the peer got. One of them, and only one, must be final. After a final
 * CLOSE frame the disconnect sends no second one. A CLOSE frame with the FIN
 * bit clear does not count, as RFC 6455 5.5 forbids fragmented control frames:
 * the disconnect still sends its own final one, so the peer gets two.
 */
static void app_close_round(bool final)
{
	int expected = final ? 1 : 2;
	int ws;
	int ret;

	ws = ws_connect(SRV_SILENT);
	zassert_true(ws >= 0, "websocket_connect() failed (%d)", ws);

	ret = websocket_send_msg(ws, NULL, 0, WEBSOCKET_OPCODE_CLOSE, true, final, SEND_TIMEOUT_MS);
	zassert_equal(ret, 0, "CLOSE send failed (%d)", ret);

	ret = websocket_disconnect(ws);
	zassert_equal(ret, 0, "websocket_disconnect() failed (%d)", ret);

	client_close();
	srv_stop();

	zassert_equal(srv_final_close_frames, 1, "client sent %d final CLOSE frames, expected 1",
		      srv_final_close_frames);
	zassert_equal(srv_close_frames, expected, "client sent %d CLOSE frames, expected %d",
		      srv_close_frames, expected);
}

/* The peer_close_round() after each application close takes a context that
 * sent a CLOSE frame before: its disconnect must still send one.
 */
ZTEST(net_websocket_loopback, test_app_close_sent_once)
{
	for (int i = 0; i < ROUNDS; i++) {
		app_close_round(true);
		peer_close_round(SRV_CLOSE);
	}
}

ZTEST(net_websocket_loopback, test_app_fragmented_close_disconnect_sends_close)
{
	app_close_round(false);
}

/* The CLOSE frame of the application fills the receive window of a peer that
 * does not read. websocket_disconnect() must not wait for the window to open.
 */
ZTEST(net_websocket_loopback, test_app_close_full_window)
{
	static uint8_t payload[125];
	int64_t start;
	int64_t elapsed;
	int ws;
	int ret;

	/* Seven 131 byte frames, one 101 byte frame and the 6 byte CLOSE frame,
	 * each with 2 header and 4 mask bytes.
	 */
	BUILD_ASSERT(CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE == 7 * 131 + 101 + 6);

	ws = ws_connect(SRV_STALL);
	zassert_true(ws >= 0, "websocket_connect() failed (%d)", ws);

	for (int i = 0; i < 8; i++) {
		size_t len = (i < 7) ? sizeof(payload) : 95;

		ret = websocket_send_msg(ws, payload, len, WEBSOCKET_OPCODE_DATA_BINARY, true, true,
					 SEND_TIMEOUT_MS);
		zassert_equal(ret, (int)len, "send %d failed (%d)", i, ret);
		k_msleep(20);
	}

	ret = websocket_send_msg(ws, NULL, 0, WEBSOCKET_OPCODE_CLOSE, true, true, SEND_TIMEOUT_MS);
	zassert_equal(ret, 0, "CLOSE send failed (%d)", ret);
	k_msleep(100);

	start = k_uptime_get();
	ret = websocket_disconnect(ws);
	elapsed = k_uptime_delta(&start);

	k_sem_give(&srv_release);
	client_close();
	srv_stop();

	zexpect_equal(ret, 0, "websocket_disconnect() failed (%d)", ret);
	zexpect_true(elapsed < SEND_TIMEOUT_MS, "websocket_disconnect() waited %lld ms", elapsed);
	zexpect_equal(srv_drained, CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE,
		      "server drained %zu bytes, expected %d", srv_drained,
		      CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE);
}

/* The receive window of the peer is full, so a CLOSE frame with a zero timeout
 * does not go out. It does not count as sent: when the peer reads again,
 * websocket_disconnect() must send the CLOSE frame.
 */
ZTEST(net_websocket_loopback, test_app_close_not_sent_disconnect_sends_close)
{
	static uint8_t payload[122];
	int ws;
	int ret;

	/* Eight frames, each with 2 header and 4 mask bytes */
	BUILD_ASSERT(CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE == 8 * (2 + 4 + sizeof(payload)));

	ws = ws_connect(SRV_STALL);
	zassert_true(ws >= 0, "websocket_connect() failed (%d)", ws);

	for (int i = 0; i < 8; i++) {
		ret = websocket_send_msg(ws, payload, sizeof(payload), WEBSOCKET_OPCODE_DATA_BINARY,
					 true, true, SEND_TIMEOUT_MS);
		zassert_equal(ret, sizeof(payload), "send %d failed (%d)", i, ret);
		k_msleep(20);
	}

	ret = websocket_send_msg(ws, NULL, 0, WEBSOCKET_OPCODE_CLOSE, true, true, 0);
	zassert_equal(ret, -EAGAIN, "CLOSE send to a full window returned %d", ret);

	k_sem_give(&srv_release);

	ret = websocket_disconnect(ws);
	zassert_equal(ret, 0, "websocket_disconnect() failed (%d)", ret);

	client_close();
	srv_stop();

	zassert_equal(srv_final_close_frames, 1, "client sent %d final CLOSE frames, expected 1",
		      srv_final_close_frames);
}

/* A masked frame carrying SEND_CHUNK_LEN bytes: 2 byte header, 4 byte mask */
#define SEND_FRAME_LEN (2 + 4 + SEND_CHUNK_LEN)

/* The timeout passed to websocket_send_msg() bounds the call: the server
 * stops reading, the client fills the receive window, and the send that no
 * longer fits has to give up with -ETIMEDOUT when that timeout expires.
 *
 * An expired timeout leaves the peer with whatever part of the frame went
 * out, here the head of it since the window is not a multiple of the frame
 * length. From then on the connection must refuse to send anything, including
 * the CLOSE frame, or the peer would read it as the rest of that frame.
 */
ZTEST(net_websocket_loopback, test_send_timeout_wins_over_socket)
{
	int64_t start = 0;
	int64_t elapsed = 0;
	int sent;
	int ws;
	int ret = 0;

	ws = ws_connect(SRV_STALL);
	zassert_true(ws >= 0, "websocket_connect() failed (%d)", ws);

	for (sent = 0; sent < SEND_CHUNKS_MAX; sent++) {
		start = k_uptime_get();
		ret = websocket_send_msg(ws, send_buf, sizeof(send_buf),
					 WEBSOCKET_OPCODE_DATA_BINARY, true,
					 true, SEND_TIMEOUT_MS);
		elapsed = k_uptime_delta(&start);

		if (ret == -ETIMEDOUT) {
			break;
		}

		zassert_equal(ret, sizeof(send_buf), "send %d failed (%d)",
			      sent, ret);
	}

	zassert_equal(ret, -ETIMEDOUT, "no timeout after %d chunks (%d)",
		      sent, ret);
	zassert_true(elapsed >= SEND_TIMEOUT_MS, "gave up after %lld ms",
		     elapsed);
	zassert_true(elapsed < SEND_TIMEOUT_MS * 4, "gave up after %lld ms",
		     elapsed);

	/* The timeout expired mid-stream, so the connection is no good for
	 * sending.
	 */
	ret = websocket_send_msg(ws, send_buf, sizeof(send_buf),
				 WEBSOCKET_OPCODE_DATA_BINARY, true, true,
				 SEND_TIMEOUT_MS);
	zassert_equal(ret, -EPIPE, "send on a torn connection returned %d", ret);

	k_sem_give(&srv_release);

	ret = websocket_disconnect(ws);
	zassert_equal(ret, 0, "websocket_disconnect() failed (%d)", ret);

	client_close();
	srv_stop();

	/* TCP fills the window exactly, so the server got the complete frames
	 * and the head of the torn one, and nothing after it: a CLOSE frame
	 * would show up as six bytes more.
	 */
	zassert_equal(srv_drained, CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE,
		      "server drained %zu bytes, expected %d", srv_drained,
		      CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE);
}

/* Two threads send whole messages on the same websocket. While one of them
 * waits for the socket to accept the rest of a frame, the other one must not
 * get its bytes into that frame, so every frame the peer parses carries one
 * sender's payload untouched.
 */
ZTEST(net_websocket_loopback, test_concurrent_sends_keep_frames_intact)
{
	struct tx_sender a = { .fill = 'A' };
	struct tx_sender b = { .fill = 'B' };
	int ws;

	ws = ws_connect(SRV_FRAMES);
	zassert_true(ws >= 0, "websocket_connect() failed (%d)", ws);

	a.ws = ws;
	b.ws = ws;

	k_thread_create(&tx_thread_a, tx_stack_a,
			K_THREAD_STACK_SIZEOF(tx_stack_a), tx_thread_fn, &a,
			NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_thread_create(&tx_thread_b, tx_stack_b,
			K_THREAD_STACK_SIZEOF(tx_stack_b), tx_thread_fn, &b,
			NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);

	int joined;

	joined = k_thread_join(&tx_thread_a, K_SECONDS(20));
	zassert_equal(joined, 0, "sender A did not finish (%d)", joined);
	joined = k_thread_join(&tx_thread_b, K_SECONDS(20));
	zassert_equal(joined, 0, "sender B did not finish (%d)", joined);

	zassert_equal(k_sem_take(&srv_frames_done, K_SECONDS(5)), 0,
		      "the server did not receive all frames");
	zassert_equal(srv_corrupt, 0, "%d frames were interleaved",
		      srv_corrupt);
	zassert_equal(a.ret, 0, "sender A failed at frame %d (%d)", a.frame,
		      a.ret);
	zassert_equal(b.ret, 0, "sender B failed at frame %d (%d)", b.frame,
		      b.ret);
	zassert_equal(srv_frames, TX_FRAME_COUNT,
		      "the server got %d frames, expected %d", srv_frames,
		      TX_FRAME_COUNT);

	(void)websocket_disconnect(ws);
	client_close();
	srv_stop();
}

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
#define TLS_PAYLOAD_LEN 400
#define TLS_FRAMES      2

/* Unmasked frame: 2 byte header and 16 bit length */
#define TLS_FRAME_HDR_LEN 4
#define TLS_FRAME_LEN     (TLS_FRAME_HDR_LEN + TLS_PAYLOAD_LEN)

/* A TLS record of the fixed cipher suite (TLS 1.2, AES-256-CBC, SHA-384 MAC)
 * has a 5 byte header, a 16 byte IV, the data, a 48 byte MAC and the padding
 * to the 16 byte AES block. websocket_send_msg() writes the frame header and
 * the payload as two records.
 */
#define TLS_HDR_RECORD_LEN     85  /* record of the 4 byte frame header */
#define TLS_PAYLOAD_RECORD_LEN 485 /* record of the 400 byte payload */

/* The server does not read, so the client can send one receive window of
 * records. The window must have room for the first frame and the header
 * record of the second frame, but not for the payload record of the second
 * frame. Then the send stops between the two records of the second frame.
 */
BUILD_ASSERT(2 * TLS_HDR_RECORD_LEN + TLS_PAYLOAD_RECORD_LEN <= CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE,
	     "no room for the header record of the second frame");
BUILD_ASSERT(2 * TLS_HDR_RECORD_LEN + 2 * TLS_PAYLOAD_RECORD_LEN >
		     CONFIG_NET_TCP_MAX_RECV_WINDOW_SIZE,
	     "room for the payload record of the second frame");

/* Masked CLOSE frame without payload, from websocket_disconnect() */
#define CLOSE_FRAME_LEN 6

#define TLS_SEND_TIMEOUT_MS 2000

static uint8_t tls_payload[TLS_PAYLOAD_LEN];

/* websocket_send_msg() writes the frame header and the payload with one
 * sendmsg() and MSG_DONTWAIT, and after EAGAIN waits for the socket to become
 * writable and tries again. The server does not read for a short time, so the
 * payload of the second frame fills the receive window and stops part way
 * after its header went out. When the server reads again, the rest of the
 * frame must go out once: the server must get the two frames and the CLOSE
 * frame of the disconnect, and nothing else.
 */
ZTEST(net_websocket_loopback, test_tls_send_after_full_window)
{
	const uint8_t frame_hdr[TLS_FRAME_HDR_LEN] = {
		0x80 | WEBSOCKET_OPCODE_DATA_BINARY,
		126,
		TLS_PAYLOAD_LEN >> 8,
		TLS_PAYLOAD_LEN & 0xff,
	};
	int64_t start = 0;
	int64_t elapsed = 0;
	int ws;
	int ret;

	for (size_t i = 0; i < sizeof(tls_payload); i++) {
		tls_payload[i] = (uint8_t)(i * 7U + 3U);
	}

	use_tls = true;
	ws = ws_connect(SRV_PAUSE);
	zassert_true(ws >= 0, "websocket_connect() failed (%d)", ws);

	for (int i = 0; i < TLS_FRAMES; i++) {
		start = k_uptime_get();
		ret = websocket_send_msg(ws, tls_payload, sizeof(tls_payload),
					 WEBSOCKET_OPCODE_DATA_BINARY, false, true,
					 TLS_SEND_TIMEOUT_MS);
		elapsed = k_uptime_delta(&start);
		zassert_equal(ret, sizeof(tls_payload), "send %d failed (%d)", i, ret);
	}

	ret = websocket_disconnect(ws);
	zassert_equal(ret, 0, "websocket_disconnect() failed (%d)", ret);

	client_close();
	srv_stop();

	printk("last send took %lld ms, server got %zu bytes, expected %d\n", elapsed, srv_drained,
	       TLS_FRAMES * TLS_FRAME_LEN + CLOSE_FRAME_LEN);

	zassert_true(elapsed >= SRV_PAUSE_MS / 2,
		     "the window was never full, the test proves nothing");
	zassert_equal(srv_drained, TLS_FRAMES * TLS_FRAME_LEN + CLOSE_FRAME_LEN,
		      "server got %zu bytes, expected %d", srv_drained,
		      TLS_FRAMES * TLS_FRAME_LEN + CLOSE_FRAME_LEN);

	for (int i = 0; i < TLS_FRAMES; i++) {
		const uint8_t *frame = srv_rx_buf + i * TLS_FRAME_LEN;

		zassert_mem_equal(frame, frame_hdr, sizeof(frame_hdr), "invalid header of frame %d",
				  i);
		zassert_mem_equal(frame + TLS_FRAME_HDR_LEN, tls_payload, sizeof(tls_payload),
				  "invalid payload of frame %d", i);
	}

	zassert_equal(srv_rx_buf[TLS_FRAMES * TLS_FRAME_LEN], 0x80 | WEBSOCKET_OPCODE_CLOSE,
		      "no CLOSE frame after the frames (0x%02x)",
		      srv_rx_buf[TLS_FRAMES * TLS_FRAME_LEN]);
}
#endif /* CONFIG_NET_SOCKETS_SOCKOPT_TLS */

static void lb_before(void *arg)
{
	ARG_UNUSED(arg);

	use_tls = false;
	memset(tmp_buf, 0, sizeof(tmp_buf));
	memset(recv_buf, 0, sizeof(recv_buf));
}

static void lb_after(void *arg)
{
	ARG_UNUSED(arg);

	client_close();

	if (srv_listen_sock >= 0) {
		(void)zsock_close(srv_listen_sock);
		srv_listen_sock = -1;
	}

	/* A failed test may have left the server stalled; release it and
	 * outwait the stall so the next test gets a thread that is done.
	 */
	k_sem_give(&srv_release);
	(void)k_thread_join(&srv_thread, K_SECONDS(15));
}

static void *lb_setup(void)
{
	k_thread_system_pool_assign(k_current_get());

	zassert_equal(psa_crypto_init(), PSA_SUCCESS, "psa_crypto_init failed");

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
	zassert_equal(tls_credential_add(PSK_TAG, TLS_CREDENTIAL_PSK, psk, sizeof(psk)), 0,
		      "failed to add the PSK");
	zassert_equal(tls_credential_add(PSK_TAG, TLS_CREDENTIAL_PSK_ID, psk_id, strlen(psk_id)), 0,
		      "failed to add the PSK ID");
#endif

	return NULL;
}

ZTEST_SUITE(net_websocket_loopback, NULL, lb_setup, lb_before, lb_after, NULL);
