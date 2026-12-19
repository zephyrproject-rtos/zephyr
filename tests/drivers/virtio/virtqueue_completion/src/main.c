/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/virtio.h>
#include <zephyr/drivers/virtio/virtqueue.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "virtio_common.h"

#define TEST_QUEUE_SIZE 4U

VIRTQ_STORAGE_DEFINE(test_vq, TEST_QUEUE_SIZE);

static struct virtq test_vq = VIRTQ_INITIALIZER(test_vq, TEST_QUEUE_SIZE);

struct completion_state {
	size_t *sequence;
	size_t calls;
	size_t order;
};

static void reset_queue(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(virtq_create(&test_vq, TEST_QUEUE_SIZE));
}

static void record_completion(void *opaque, uint32_t used_len)
{
	struct completion_state *completion = opaque;

	zassert_equal(used_len, 1U);
	completion->calls++;
	(*completion->sequence)++;
	completion->order = *completion->sequence;
}

static uint16_t submit_buffer(uint8_t *buffer, struct completion_state *completion)
{
	struct virtq_buf buf = {.addr = buffer, .len = sizeof(*buffer)};
	uint16_t idx = sys_le16_to_cpu(test_vq.avail->idx);

	zassert_ok(virtq_add_buffer_chain(&test_vq, &buf, 1U, 0U, record_completion, completion,
					  K_NO_WAIT));
	return sys_le16_to_cpu(test_vq.avail->ring[idx % TEST_QUEUE_SIZE]);
}

static void add_completion(uint16_t head)
{
	uint16_t idx = sys_le16_to_cpu(test_vq.used->idx);

	test_vq.used->ring[idx % TEST_QUEUE_SIZE] = (struct virtq_used_elem){
		.id = sys_cpu_to_le32(head),
		.len = sys_cpu_to_le32(1U),
	};
	test_vq.used->idx = sys_cpu_to_le16(idx + 1U);
}

ZTEST(virtqueue_completion, test_duplicate_completion)
{
	size_t sequence = 0U;
	struct completion_state completion = {.sequence = &sequence};
	uint8_t buffer = 0U;
	uint16_t head = submit_buffer(&buffer, &completion);

	add_completion(head);
	add_completion(head);
	virtio_isr(NULL, VIRTIO_QUEUE_INTERRUPT, &test_vq, 1U);

	zassert_equal(completion.calls, 1U);
	zassert_equal(test_vq.free_desc_n, TEST_QUEUE_SIZE);
	zassert_equal(test_vq.last_used_idx, 2U);
}

ZTEST(virtqueue_completion, test_completions_follow_used_ring_order)
{
	size_t sequence = 0U;
	struct completion_state first = {.sequence = &sequence};
	struct completion_state second = {.sequence = &sequence};
	uint8_t first_buffer = 0U;
	uint8_t second_buffer = 0U;
	uint16_t first_head = submit_buffer(&first_buffer, &first);
	uint16_t second_head = submit_buffer(&second_buffer, &second);

	add_completion(second_head);
	add_completion(first_head);
	virtio_isr(NULL, VIRTIO_QUEUE_INTERRUPT, &test_vq, 1U);

	zassert_equal(second.calls, 1U);
	zassert_equal(first.calls, 1U);
	zassert_equal(second.order, 1U);
	zassert_equal(first.order, 2U);
	zassert_equal(test_vq.free_desc_n, TEST_QUEUE_SIZE);
}

ZTEST_SUITE(virtqueue_completion, NULL, NULL, reset_queue, NULL, NULL);
