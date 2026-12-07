/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/net/coap_client_tcp.h>
#include <zephyr/ztest.h>

#include "stubs.h"

#define TCP_TEST_FD         1
#define TCP_LAST_BLOCK_LEN  10
#define TCP_MAX_SENT        4

static struct coap_client_tcp tcp_client;
static K_SEM_DEFINE(tcp_sem, 0, 1);

static int tcp_result;
static size_t tcp_offsets[4];
static int tcp_callback_count;
static bool tcp_got_last_block;

/* Block2 options of the sent requests and number of Block2 options in the first one */
static int tcp_sent_block2[TCP_MAX_SENT];
static int tcp_sent_cnt;
static int tcp_first_block2_count;

/* The fake server answers each request with the next block of a representation of
 * tcp_nblocks blocks, the last one of TCP_LAST_BLOCK_LEN bytes.
 */
static uint8_t tcp_req_token[COAP_TOKEN_MAX_LEN];
static uint8_t tcp_req_tkl;
static bool tcp_resp_pending;
static int tcp_serve_cnt;
static int tcp_nblocks;
static int tcp_start_num;
static enum coap_block_size tcp_szx;

int z_impl_zsock_close(int sock)
{
	return 0;
}

static ssize_t tcp_fake_send(int sock, void *buf, size_t len, int flags,
			     const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	uint8_t copy[MAX_COAP_TCP_MSG_LEN];
	struct coap_packet req;
	struct coap_option opts[2];

	zassert_true(len <= sizeof(copy));
	memcpy(copy, buf, len);
	zassert_ok(coap_tcp_packet_parse(&req, copy, len, NULL, 0));

	if (tcp_sent_cnt < TCP_MAX_SENT) {
		if (tcp_sent_cnt == 0) {
			tcp_first_block2_count =
				coap_find_options(&req, COAP_OPTION_BLOCK2, opts, ARRAY_SIZE(opts));
		}
		tcp_sent_block2[tcp_sent_cnt] = coap_get_option_int(&req, COAP_OPTION_BLOCK2);
		tcp_sent_cnt++;
	}

	tcp_req_tkl = coap_tcp_header_get_token(&req, tcp_req_token);
	tcp_resp_pending = true;
	set_socket_events(sock, ZSOCK_POLLIN);

	return len;
}

static ssize_t tcp_fake_recv(int sock, void *buf, size_t max_len, int flags,
			     struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	struct coap_packet response;
	uint16_t block_len = coap_block_size_to_bytes(tcp_szx);
	bool more = tcp_serve_cnt < (tcp_nblocks - 1);
	uint8_t payload[128];

	if (!tcp_resp_pending) {
		clear_socket_events(sock, ZSOCK_POLLIN);
		errno = EAGAIN;
		return -1;
	}
	tcp_resp_pending = false;
	clear_socket_events(sock, ZSOCK_POLLIN);

	zassert_true(tcp_serve_cnt < tcp_nblocks, "Too many block requests");
	zassert_true(block_len <= sizeof(payload) || !more);

	memset(payload, 'A' + tcp_serve_cnt, sizeof(payload));

	zassert_ok(coap_tcp_packet_init(&response, buf, max_len, tcp_req_tkl, tcp_req_token,
					COAP_RESPONSE_CODE_CONTENT));
	zassert_ok(coap_append_option_int(&response, COAP_OPTION_BLOCK2,
					  ((tcp_start_num + tcp_serve_cnt) << 4) |
						  (more ? BIT(3) : 0) | tcp_szx));
	zassert_ok(coap_packet_append_payload_marker(&response));
	zassert_ok(coap_packet_append_payload(&response, payload,
					      more ? block_len : TCP_LAST_BLOCK_LEN));
	zassert_ok(coap_tcp_packet_update_len(&response));

	tcp_serve_cnt++;

	return response.offset;
}

static void tcp_callback(const struct coap_client_response_data *data, void *user_data)
{
	tcp_result = data->result_code;

	if (data->result_code >= 0 && tcp_callback_count < ARRAY_SIZE(tcp_offsets)) {
		tcp_offsets[tcp_callback_count] = data->offset;
		tcp_callback_count++;
	}
	if (data->last_block) {
		tcp_got_last_block = (data->result_code >= 0);
		k_sem_give(&tcp_sem);
	}
}

static void tcp_setup_get_request(struct coap_client_tcp_request *req, int nblocks,
				  int start_num, enum coap_block_size szx)
{
	tcp_nblocks = nblocks;
	tcp_start_num = start_num;
	tcp_szx = szx;

	*req = (struct coap_client_tcp_request){
		.method = COAP_METHOD_GET,
		.path = "test",
		.cb = tcp_callback,
	};
}

static void tcp_block2_option(struct coap_client_tcp_request *req, uint8_t value)
{
	req->options[0] = (struct coap_client_tcp_option){
		.code = COAP_OPTION_BLOCK2,
		.len = (value != 0U) ? 1 : 0,
		.value = {value},
	};
	req->num_options = 1;
}

static void *tcp_suite_setup(void)
{
	zassert_ok(coap_client_tcp_init(&tcp_client, NULL));

	return NULL;
}

static void tcp_test_setup(void *data)
{
	DO_FOREACH_FAKE(RESET_FAKE);
	FFF_RESET_HISTORY();
	z_impl_zsock_sendto_fake.custom_fake = tcp_fake_send;
	z_impl_zsock_recvfrom_fake.custom_fake = tcp_fake_recv;
	clear_socket_events(TCP_TEST_FD, ZSOCK_POLLIN | ZSOCK_POLLOUT | ZSOCK_POLLERR);

	tcp_client.fd = TCP_TEST_FD;
	tcp_client.recv_offset = 0;
	memset(tcp_client.requests, 0, sizeof(tcp_client.requests));

	tcp_result = 0;
	tcp_callback_count = 0;
	tcp_got_last_block = false;
	tcp_sent_cnt = 0;
	tcp_first_block2_count = 0;
	tcp_resp_pending = false;
	tcp_serve_cnt = 0;
	k_sem_reset(&tcp_sem);
}

static void tcp_test_after(void *data)
{
	coap_client_tcp_cancel_requests(&tcp_client);
	tcp_client.fd = -1;
}

ZTEST_SUITE(coap_client_tcp, NULL, tcp_suite_setup, tcp_test_setup, tcp_test_after, NULL);

/* Only the size: block 0 at the requested size */
ZTEST(coap_client_tcp, test_block2_size_without_options)
{
	struct coap_client_tcp_request req;

	tcp_setup_get_request(&req, 2, 0, COAP_BLOCK_64);
	req.block2_size = 64;

	zassert_ok(coap_client_tcp_req(&tcp_client, &req));
	zassert_ok(k_sem_take(&tcp_sem, K_SECONDS(5)));
	zassert_true(tcp_got_last_block);
	zassert_equal(tcp_sent_block2[0], COAP_BLOCK_64);
	zassert_equal(tcp_sent_block2[1], (1 << 4) | COAP_BLOCK_64);
	zassert_equal(tcp_offsets[0], 0);
	zassert_equal(tcp_offsets[1], 64);
}

/* A size that differs from the one of the Block2 option */
ZTEST(coap_client_tcp, test_block2_size_conflicts_with_option)
{
	struct coap_client_tcp_request req;

	tcp_setup_get_request(&req, 2, 2, COAP_BLOCK_64);
	tcp_block2_option(&req, (2 << 4) | COAP_BLOCK_64);
	req.block2_size = 128;
	zassert_equal(coap_client_tcp_req(&tcp_client, &req), -EINVAL);
	zassert_equal(tcp_sent_cnt, 0);
}

/* A BERT Block2 option passed as the only option lets the server answer with BERT */
ZTEST(coap_client_tcp, test_block2_bert_option_only)
{
	struct coap_client_tcp_request req;

	tcp_setup_get_request(&req, 1, 0, COAP_BLOCK_BERT);
	tcp_block2_option(&req, COAP_BLOCK_BERT);

	zassert_ok(coap_client_tcp_req(&tcp_client, &req));
	zassert_ok(k_sem_take(&tcp_sem, K_SECONDS(5)));
	zassert_true(tcp_got_last_block);
	zassert_equal(tcp_sent_block2[0], COAP_BLOCK_BERT);
	zassert_equal(tcp_offsets[0], 0);
}

/* A server answering with a larger block than requested fails the request */
ZTEST(coap_client_tcp, test_block2_rejects_larger_block)
{
	struct coap_client_tcp_request req;

	tcp_setup_get_request(&req, 3, 0, COAP_BLOCK_128);
	req.block2_size = 64;

	zassert_ok(coap_client_tcp_req(&tcp_client, &req));
	zassert_ok(k_sem_take(&tcp_sem, K_SECONDS(5)));
	zassert_equal(tcp_result, -EBADMSG);
	zassert_equal(tcp_callback_count, 0);
}

/* An out-of-range number of extra options is rejected instead of read out of bounds */
ZTEST(coap_client_tcp, test_too_many_options)
{
	struct coap_client_tcp_request req;

	tcp_setup_get_request(&req, 1, 0, COAP_BLOCK_64);
	req.num_options = MAX_TCP_EXTRA_OPTIONS + 1;

	zassert_equal(coap_client_tcp_req(&tcp_client, &req), -EINVAL);
	zassert_equal(tcp_sent_cnt, 0);
}
