/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Basalte bv
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/net/eap_peer.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define TYPE_MD5_CHALLENGE 4U
#define TYPE_MOCK_A        200U
#define TYPE_MOCK_B        NET_EAP_TYPE_EXPERIMENTAL

#define RESP_BUF_SIZE 64U

/* The first octet of a request tells the mock method how to behave. */
#define MOCK_CONTINUE      'c'
#define MOCK_MAY_CONTINUE  'm'
#define MOCK_SUCCEED       's'
#define MOCK_FAIL_SILENTLY 'f'
#define MOCK_FAIL          'F'
#define MOCK_IGNORE        'i'

struct mock_state {
	int init_err;
	unsigned int init_count;
	unsigned int deinit_count;
	unsigned int process_count;
};

static struct mock_state mock;

static const struct net_eap_peer_config config = {
	.identity = "user@example.com",
};

struct eap_peer_fixture {
	struct net_eap_peer peer;
	uint8_t resp[RESP_BUF_SIZE];
	size_t resp_size;
	size_t resp_len;
};

static int mock_init(struct net_eap_peer *peer, void **data)
{
	ARG_UNUSED(peer);

	if (mock.init_err != 0) {
		return mock.init_err;
	}

	mock.init_count++;
	*data = &mock;

	return 0;
}

static void mock_deinit(struct net_eap_peer *peer, void *data)
{
	ARG_UNUSED(peer);

	zassert_equal_ptr(data, &mock);
	mock.deinit_count++;
}

static void mock_process(struct net_eap_peer *peer, void *data, const uint8_t *req, size_t len,
			 uint8_t *resp, size_t resp_size, struct net_eap_peer_method_result *result)
{
	ARG_UNUSED(peer);

	zassert_equal_ptr(data, &mock);
	zassert_true(len > 0U);
	zassert_true(len <= resp_size);
	zassert_equal(result->resp_len, 0U, "Response length not zero on entry");

	mock.process_count++;

	switch (req[0]) {
	case MOCK_CONTINUE:
		result->state = NET_EAP_PEER_METHOD_CONT;
		break;
	case MOCK_MAY_CONTINUE:
		result->state = NET_EAP_PEER_METHOD_MAY_CONT;
		result->decision = NET_EAP_PEER_DECISION_COND_SUCC;
		break;
	case MOCK_SUCCEED:
		result->state = NET_EAP_PEER_METHOD_DONE;
		result->decision = NET_EAP_PEER_DECISION_UNCOND_SUCC;
		break;
	case MOCK_FAIL_SILENTLY:
		result->state = NET_EAP_PEER_METHOD_DONE;
		result->decision = NET_EAP_PEER_DECISION_FAIL;
		return;
	case MOCK_FAIL:
		result->state = NET_EAP_PEER_METHOD_DONE;
		result->decision = NET_EAP_PEER_DECISION_FAIL;
		break;
	default:
		result->ignore = true;
		return;
	}

	/* Echo the request */
	memcpy(resp, req, len);
	result->resp_len = len;
}

NET_EAP_PEER_METHOD_DEFINE(mock_a, TYPE_MOCK_A, mock_init, mock_deinit, mock_process);
NET_EAP_PEER_METHOD_DEFINE(mock_b, TYPE_MOCK_B, mock_init, mock_deinit, mock_process);

static enum net_eap_peer_result input(struct eap_peer_fixture *fixture, uint8_t code, uint8_t id,
				      const uint8_t *body, size_t body_len)
{
	uint8_t pkt[32];

	zassert_true(NET_EAP_HDR_LEN + body_len <= sizeof(pkt));

	pkt[0] = code;
	pkt[1] = id;
	sys_put_be16(NET_EAP_HDR_LEN + body_len, &pkt[2]);
	if (body_len > 0U) {
		memcpy(&pkt[NET_EAP_HDR_LEN], body, body_len);
	}

	return net_eap_peer_input(&fixture->peer, pkt, NET_EAP_HDR_LEN + body_len, fixture->resp,
				  fixture->resp_size, &fixture->resp_len);
}

static enum net_eap_peer_result request(struct eap_peer_fixture *fixture, uint8_t id, uint8_t type,
					const char *data)
{
	uint8_t body[16];
	size_t len = strlen(data);

	zassert_true(len < sizeof(body));

	body[0] = type;
	memcpy(&body[1], data, len);

	return input(fixture, NET_EAP_CODE_REQUEST, id, body, len + 1U);
}

static void expect_response(struct eap_peer_fixture *fixture, uint8_t id, uint8_t type,
			    const void *data, size_t len)
{
	const uint8_t *resp = fixture->resp;

	zassert_equal(fixture->resp_len, NET_EAP_TYPE_HDR_LEN + len, "Unexpected length %zu",
		      fixture->resp_len);
	zexpect_equal(resp[0], NET_EAP_CODE_RESPONSE);
	zexpect_equal(resp[1], id);
	zexpect_equal(sys_get_be16(&resp[2]), fixture->resp_len);
	zexpect_equal(resp[4], type);
	zexpect_mem_equal(&resp[NET_EAP_TYPE_HDR_LEN], data, len);
}

static void *eap_peer_setup(void)
{
	static struct eap_peer_fixture fixture;

	return &fixture;
}

static void eap_peer_before(void *f)
{
	struct eap_peer_fixture *fixture = f;

	mock = (struct mock_state){0};
	memset(fixture->resp, 0, sizeof(fixture->resp));
	fixture->resp_size = sizeof(fixture->resp);
	fixture->resp_len = 0U;
	net_eap_peer_init(&fixture->peer, &config);
}

ZTEST_SUITE(eap_peer, NULL, eap_peer_setup, eap_peer_before, NULL, NULL);

ZTEST_F(eap_peer, test_identity)
{
	zassert_equal(request(fixture, 7U, NET_EAP_TYPE_IDENTITY, "Who?"), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 7U, NET_EAP_TYPE_IDENTITY, config.identity,
			strlen(config.identity));
}

ZTEST_F(eap_peer, test_identity_too_long)
{
	fixture->resp_size = NET_EAP_TYPE_HDR_LEN + strlen(config.identity) - 1U;

	zexpect_equal(request(fixture, 1U, NET_EAP_TYPE_IDENTITY, ""), NET_EAP_PEER_IGNORE);

	/* No room for anything but the header */
	fixture->resp_size = NET_EAP_TYPE_HDR_LEN;
	zexpect_equal(request(fixture, 1U, NET_EAP_TYPE_NOTIFICATION, ""), NET_EAP_PEER_IGNORE);
}

ZTEST_F(eap_peer, test_malformed)
{
	const uint8_t identity[] = {NET_EAP_CODE_REQUEST,  1U,    0U,   5U,
				    NET_EAP_TYPE_IDENTITY, 0xaaU, 0xbbU};
	uint8_t pkt[sizeof(identity)];

	/* Shorter than the header */
	zexpect_equal(net_eap_peer_input(&fixture->peer, identity, 3U, fixture->resp,
					 fixture->resp_size, &fixture->resp_len),
		      NET_EAP_PEER_IGNORE);

	/* Length field beyond the received data */
	memcpy(pkt, identity, sizeof(pkt));
	sys_put_be16(sizeof(pkt) + 1U, &pkt[2]);
	zexpect_equal(net_eap_peer_input(&fixture->peer, pkt, sizeof(pkt), fixture->resp,
					 fixture->resp_size, &fixture->resp_len),
		      NET_EAP_PEER_IGNORE);

	/* Length field shorter than the header */
	sys_put_be16(NET_EAP_HDR_LEN - 1U, &pkt[2]);
	zexpect_equal(net_eap_peer_input(&fixture->peer, pkt, sizeof(pkt), fixture->resp,
					 fixture->resp_size, &fixture->resp_len),
		      NET_EAP_PEER_IGNORE);

	/* A request without a type */
	zexpect_equal(input(fixture, NET_EAP_CODE_REQUEST, 1U, NULL, 0U), NET_EAP_PEER_IGNORE);

	/* A peer does not process responses or unknown codes */
	memcpy(pkt, identity, sizeof(pkt));
	pkt[0] = NET_EAP_CODE_RESPONSE;
	zexpect_equal(net_eap_peer_input(&fixture->peer, pkt, sizeof(pkt), fixture->resp,
					 fixture->resp_size, &fixture->resp_len),
		      NET_EAP_PEER_IGNORE);
	pkt[0] = 5U;
	zexpect_equal(net_eap_peer_input(&fixture->peer, pkt, sizeof(pkt), fixture->resp,
					 fixture->resp_size, &fixture->resp_len),
		      NET_EAP_PEER_IGNORE);

	/* Octets after the packet are padding */
	zassert_equal(net_eap_peer_input(&fixture->peer, identity, sizeof(identity), fixture->resp,
					 fixture->resp_size, &fixture->resp_len),
		      NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 1U, NET_EAP_TYPE_IDENTITY, config.identity,
			strlen(config.identity));
}

ZTEST_F(eap_peer, test_notification)
{
	zassert_equal(request(fixture, 3U, NET_EAP_TYPE_NOTIFICATION, "Hello"),
		      NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 3U, NET_EAP_TYPE_NOTIFICATION, NULL, 0U);

	/* Notifications are answered within a method as well */
	zassert_equal(request(fixture, 4U, TYPE_MOCK_A, "c"), NET_EAP_PEER_RESPONSE);
	zassert_equal(request(fixture, 5U, NET_EAP_TYPE_NOTIFICATION, "Again"),
		      NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 5U, NET_EAP_TYPE_NOTIFICATION, NULL, 0U);
	zexpect_equal(mock.process_count, 1U);
}

ZTEST_F(eap_peer, test_nak_unknown_method)
{
	const uint8_t methods[] = {TYPE_MOCK_A, TYPE_MOCK_B};

	zassert_equal(request(fixture, 2U, TYPE_MD5_CHALLENGE, "challenge"), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 2U, NET_EAP_TYPE_NAK, methods, sizeof(methods));
	zexpect_equal(mock.init_count, 0U);

	/* The authenticator may go on with an acceptable method */
	zassert_equal(request(fixture, 3U, TYPE_MOCK_B, "c"), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 3U, TYPE_MOCK_B, "c", 1U);
}

ZTEST_F(eap_peer, test_nak_unusable_method)
{
	const uint8_t methods[] = {TYPE_MOCK_B};

	mock.init_err = -ENOENT;

	zassert_equal(request(fixture, 2U, TYPE_MOCK_A, "c"), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 2U, NET_EAP_TYPE_NAK, methods, sizeof(methods));
	zexpect_equal(mock.process_count, 0U);
}

ZTEST_F(eap_peer, test_method_success)
{
	zassert_equal(request(fixture, 1U, NET_EAP_TYPE_IDENTITY, ""), NET_EAP_PEER_RESPONSE);
	zassert_equal(request(fixture, 2U, TYPE_MOCK_A, "c1"), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 2U, TYPE_MOCK_A, "c1", 2U);
	zassert_equal(request(fixture, 3U, TYPE_MOCK_A, "s2"), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 3U, TYPE_MOCK_A, "s2", 2U);
	zexpect_equal(mock.init_count, 1U);
	zexpect_equal(mock.deinit_count, 0U);

	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 3U, NULL, 0U), NET_EAP_PEER_SUCCESS);
	zexpect_equal(mock.deinit_count, 1U);

	/* The outcome stands */
	zexpect_equal(input(fixture, NET_EAP_CODE_FAILURE, 3U, NULL, 0U), NET_EAP_PEER_IGNORE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 3U, NULL, 0U), NET_EAP_PEER_IGNORE);

	net_eap_peer_reset(&fixture->peer);
	zexpect_equal(mock.deinit_count, 1U);
	zexpect_equal(request(fixture, 4U, NET_EAP_TYPE_IDENTITY, ""), NET_EAP_PEER_RESPONSE);
}

ZTEST_F(eap_peer, test_request_after_outcome)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "s"), NET_EAP_PEER_RESPONSE);
	zassert_equal(input(fixture, NET_EAP_CODE_SUCCESS, 1U, NULL, 0U), NET_EAP_PEER_SUCCESS);

	/* A request starts a new conversation, even one with the last identifier */
	zassert_equal(request(fixture, 1U, NET_EAP_TYPE_IDENTITY, ""), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 1U, NET_EAP_TYPE_IDENTITY, config.identity,
			strlen(config.identity));

	/* The success of the previous conversation does not carry over */
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 1U, NULL, 0U), NET_EAP_PEER_FAILURE);

	zassert_equal(request(fixture, 2U, TYPE_MOCK_A, "s"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(mock.init_count, 2U);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 2U, NULL, 0U), NET_EAP_PEER_SUCCESS);
}

ZTEST_F(eap_peer, test_conditional_success)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "m"), NET_EAP_PEER_RESPONSE);

	/* The authenticator may continue the method or end it either way */
	zassert_equal(request(fixture, 2U, TYPE_MOCK_A, "m"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(input(fixture, NET_EAP_CODE_FAILURE, 2U, NULL, 0U), NET_EAP_PEER_FAILURE);

	net_eap_peer_reset(&fixture->peer);
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "m"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 1U, NULL, 0U), NET_EAP_PEER_SUCCESS);
}

ZTEST_F(eap_peer, test_success_without_method)
{
	/* Nothing to match the identifier against yet */
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 1U, NULL, 0U), NET_EAP_PEER_IGNORE);

	zassert_equal(request(fixture, 1U, NET_EAP_TYPE_IDENTITY, ""), NET_EAP_PEER_RESPONSE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 1U, NULL, 0U), NET_EAP_PEER_FAILURE);
}

ZTEST_F(eap_peer, test_failure_after_identity)
{
	zassert_equal(request(fixture, 9U, NET_EAP_TYPE_IDENTITY, ""), NET_EAP_PEER_RESPONSE);
	zexpect_equal(input(fixture, NET_EAP_CODE_FAILURE, 9U, NULL, 0U), NET_EAP_PEER_FAILURE);
}

ZTEST_F(eap_peer, test_outcome_identifier_mismatch)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "s"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 2U, NULL, 0U), NET_EAP_PEER_IGNORE);
	zexpect_equal(input(fixture, NET_EAP_CODE_FAILURE, 0U, NULL, 0U), NET_EAP_PEER_IGNORE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 1U, NULL, 0U), NET_EAP_PEER_SUCCESS);
}

ZTEST_F(eap_peer, test_outcome_during_method)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "c"), NET_EAP_PEER_RESPONSE);

	/* Neither outcome is acceptable while the method expects more requests */
	zexpect_equal(input(fixture, NET_EAP_CODE_FAILURE, 1U, NULL, 0U), NET_EAP_PEER_IGNORE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 1U, NULL, 0U), NET_EAP_PEER_IGNORE);

	/* A Failure cannot undo a method that completed on both sides */
	zassert_equal(request(fixture, 2U, TYPE_MOCK_A, "s"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(input(fixture, NET_EAP_CODE_FAILURE, 2U, NULL, 0U), NET_EAP_PEER_IGNORE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 2U, NULL, 0U), NET_EAP_PEER_SUCCESS);
}

ZTEST_F(eap_peer, test_method_failure_without_response)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "c"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(request(fixture, 2U, TYPE_MOCK_A, "f"), NET_EAP_PEER_FAILURE);
	zexpect_equal(mock.deinit_count, 1U);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 2U, NULL, 0U), NET_EAP_PEER_IGNORE);
}

ZTEST_F(eap_peer, test_method_failure_with_response)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "F"), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 1U, TYPE_MOCK_A, "F", 1U);

	/* The method does not accept a Success any more */
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 1U, NULL, 0U), NET_EAP_PEER_FAILURE);
}

ZTEST_F(eap_peer, test_retransmission)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "c1"), NET_EAP_PEER_RESPONSE);
	zassert_equal(request(fixture, 2U, TYPE_MOCK_A, "c2"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(mock.process_count, 2U);

	/* The repeated request is not processed again, whatever it holds. The response to
	 * send again is still in the buffer.
	 */
	zassert_equal(request(fixture, 2U, TYPE_MOCK_A, "s"), NET_EAP_PEER_REPEAT);
	expect_response(fixture, 2U, TYPE_MOCK_A, "c2", 2U);
	zexpect_equal(mock.process_count, 2U);
}

ZTEST_F(eap_peer, test_ignored_request_keeps_response)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "c1"), NET_EAP_PEER_RESPONSE);

	zexpect_equal(request(fixture, 2U, TYPE_MOCK_A, "i"), NET_EAP_PEER_IGNORE);
	zexpect_equal(request(fixture, 3U, TYPE_MOCK_B, "c"), NET_EAP_PEER_IGNORE,
		      "Request for another method accepted");

	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "c1"), NET_EAP_PEER_REPEAT);
	expect_response(fixture, 1U, TYPE_MOCK_A, "c1", 2U);
}

ZTEST_F(eap_peer, test_identity_within_method)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "c"), NET_EAP_PEER_RESPONSE);

	/* The identity is not asked for again once a method is in use */
	zassert_equal(request(fixture, 2U, NET_EAP_TYPE_IDENTITY, ""), NET_EAP_PEER_IGNORE);
	zexpect_equal(mock.deinit_count, 0U);

	zassert_equal(request(fixture, 3U, TYPE_MOCK_A, "s"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 3U, NULL, 0U), NET_EAP_PEER_SUCCESS);
}

ZTEST_F(eap_peer, test_first_request_ignored)
{
	/* A method that ignores its first request does not stay selected */
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "i"), NET_EAP_PEER_IGNORE);
	zexpect_equal(mock.init_count, 1U);
	zexpect_equal(mock.deinit_count, 1U);

	zassert_equal(request(fixture, 2U, TYPE_MOCK_B, "s"), NET_EAP_PEER_RESPONSE);
	zexpect_equal(input(fixture, NET_EAP_CODE_SUCCESS, 2U, NULL, 0U), NET_EAP_PEER_SUCCESS);
}

ZTEST_F(eap_peer, test_reset_releases_method)
{
	zassert_equal(request(fixture, 1U, TYPE_MOCK_A, "c"), NET_EAP_PEER_RESPONSE);

	net_eap_peer_reset(&fixture->peer);
	zexpect_equal(mock.deinit_count, 1U);

	/* The identifier of the previous conversation is forgotten */
	zassert_equal(request(fixture, 1U, NET_EAP_TYPE_IDENTITY, ""), NET_EAP_PEER_RESPONSE);
	expect_response(fixture, 1U, NET_EAP_TYPE_IDENTITY, config.identity,
			strlen(config.identity));
}
