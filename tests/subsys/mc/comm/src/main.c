/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/mc/comm.h>
#include <zephyr/internal/h5.h>
#include <zephyr/ztest.h>

K_MSGQ_DEFINE(a_to_b, 1, 1024, 1);
K_MSGQ_DEFINE(b_to_a, 1, 1024, 1);
K_THREAD_STACK_DEFINE(peer_stack, 1024);
static struct k_thread peer_thread;
static volatile bool peer_running;
static struct mc_comm *peer_comm;

struct endpoint {
	struct k_msgq *incoming;
	struct k_msgq *outgoing;
	bool drop_ack;
	bool drop_data;
	bool drop_all_data;
	bool corrupt_data;
};

static int read_bytes(void *context, uint8_t *data, size_t capacity)
{
	struct endpoint *endpoint = context;
	size_t length = 0U;

	while (length < capacity && k_msgq_get(endpoint->incoming, &data[length], K_NO_WAIT) == 0) {
		length++;
	}
	return length > 0U ? (int)length : -EAGAIN;
}

static int write_bytes(void *context, const uint8_t *data, size_t length)
{
	struct endpoint *endpoint = context;

	if (endpoint->drop_ack && length == 6U) {
		endpoint->drop_ack = false;
		return (int)length;
	}
	if (endpoint->drop_all_data && length > 7U &&
	    (data[2] & 0x0fU) == H5_APP_PACKET_TYPE) {
		return (int)length;
	}
	if (endpoint->drop_data && length > 7U && (data[2] & 0x0fU) == H5_APP_PACKET_TYPE) {
		endpoint->drop_data = false;
		return (int)length;
	}
	for (size_t i = 0U; i < length; i++) {
		uint8_t byte = data[i];

		if (endpoint->corrupt_data && length > 7U &&
		    (data[2] & 0x0fU) == H5_APP_PACKET_TYPE && i == length - 2U) {
			byte ^= 0x01U;
			endpoint->corrupt_data = false;
		}
		if (k_msgq_put(endpoint->outgoing, &byte, K_NO_WAIT) != 0) {
			return -ENOSPC;
		}
	}
	return (int)length;
}

static void peer_worker(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (peer_running) {
		(void)mc_comm_update(peer_comm);
		k_usleep(100U);
	}
}

static void run_exchange(bool drop_ack, bool drop_data, bool corrupt_data, bool reset_peer,
			 bool timeout_once)
{
	struct endpoint a_endpoint = {
		.incoming = &b_to_a,
		.outgoing = &a_to_b,
		.drop_data = drop_data,
		.corrupt_data = corrupt_data,
	};
	struct endpoint b_endpoint = {
		.incoming = &a_to_b,
		.outgoing = &b_to_a,
		.drop_ack = drop_ack,
	};
	struct mc_comm_cfg config = {
		.io.receive = read_bytes,
		.io.transmit = write_bytes,
		.recv.size = 32U,
		.send.size = 32U,
		.receive_capacity = 16U,
	};
	uint8_t a_storage[768] __aligned(8);
	uint8_t b_storage[768] __aligned(8);
	struct mc_comm *a;
	struct mc_comm *b;
	uint8_t result[16];
	size_t length;

	k_msgq_purge(&a_to_b);
	k_msgq_purge(&b_to_a);
	config.io.context = &a_endpoint;
	zassert_ok(mc_comm_init(&a, a_storage, sizeof(a_storage), &config));
	config.io.context = &b_endpoint;
	zassert_ok(mc_comm_init(&b, b_storage, sizeof(b_storage), &config));
	peer_comm = b;
	peer_running = true;
	k_thread_create(&peer_thread, peer_stack, K_THREAD_STACK_SIZEOF(peer_stack),
			peer_worker, NULL, NULL, NULL, 5, 0, K_NO_WAIT);
	if (timeout_once) {
		zassert_ok(mc_comm_send(a, "ready", 5U, 500000U));
		zassert_ok(mc_comm_recv(b, result, sizeof(result), &length, 0U));
		a_endpoint.drop_all_data = true;
		zassert_equal(mc_comm_send(a, "hello", 5U, 50000U), -ETIMEDOUT);
		zassert_equal(mc_comm_send(a, "other", 5U, 0U), -EBUSY);
		a_endpoint.drop_all_data = false;
	}
	zassert_ok(mc_comm_send(a, "hello", 5U, 500000U));
	zassert_ok(mc_comm_recv(b, result, sizeof(result), &length, 0U));
	zassert_equal(length, 5U);
	zassert_mem_equal(result, "hello", 5U);
	if (reset_peer) {
		peer_running = false;
		k_thread_join(&peer_thread, K_FOREVER);
		k_msgq_purge(&a_to_b);
		k_msgq_purge(&b_to_a);
		zassert_ok(mc_comm_init(&b, b_storage, sizeof(b_storage), &config));
		peer_comm = b;
		peer_running = true;
		k_thread_create(&peer_thread, peer_stack, K_THREAD_STACK_SIZEOF(peer_stack),
				peer_worker, NULL, NULL, NULL, 5, 0, K_NO_WAIT);
	}
	zassert_ok(mc_comm_send(a, NULL, 0U, 500000U));
	zassert_ok(mc_comm_recv(b, result, sizeof(result), &length, 0U));
	zassert_equal(length, 0U);
	peer_running = false;
	k_thread_join(&peer_thread, K_FOREVER);
}

ZTEST(mc_comm, test_clean_exchange)
{
	run_exchange(false, false, false, false, false);
}

ZTEST(mc_comm, test_lost_ack)
{
	run_exchange(true, false, false, false, false);
}

ZTEST(mc_comm, test_lost_data)
{
	run_exchange(false, true, false, false, false);
}

ZTEST(mc_comm, test_corrupted_payload)
{
	run_exchange(false, false, true, false, false);
}

ZTEST(mc_comm, test_peer_reset)
{
	run_exchange(false, false, false, true, false);
}

ZTEST(mc_comm, test_bounded_retry_and_resume)
{
	run_exchange(false, false, false, false, true);
}

ZTEST(mc_comm, test_storage_and_arguments)
{
	struct mc_comm_cfg config = {
		.io.receive = read_bytes,
		.io.transmit = write_bytes,
		.recv.size = 32U,
		.send.size = 32U,
		.receive_capacity = 16U,
	};
	uint8_t storage[768] __aligned(8);
	struct mc_comm *instance;

	zassert_equal(mc_comm_req_size(NULL), 0U);
	zassert_true(mc_comm_req_size(&config) > 0U);
	zassert_equal(mc_comm_init(&instance, storage, 1U, &config), -ENOMEM);
	zassert_ok(mc_comm_init(&instance, storage, sizeof(storage), &config));
	zassert_equal(mc_comm_send(instance, "too long for frame", 29U, 0U), -EMSGSIZE);
	zassert_equal(mc_comm_send(instance, NULL, 1U, 0U), -EINVAL);
}

ZTEST_SUITE(mc_comm, NULL, NULL, NULL, NULL, NULL);
