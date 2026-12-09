/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/net_buf.h>
#include <zephyr/bluetooth/mesh.h>

#include "access.h"
#include "foundation.h"

#define ELEM_ADDR 0x0001

static const struct bt_mesh_elem test_elem;
static size_t recv_count;
static size_t empty_recv_count;
static size_t send_count;

/**** Mocked functions ****/
void bt_mesh_model_msg_init(struct net_buf_simple *msg, uint32_t opcode)
{
	net_buf_simple_init(msg, 0);
	net_buf_simple_add_be16(msg, opcode);
}

const struct bt_mesh_elem *bt_mesh_elem_find(uint16_t addr)
{
	return addr == ELEM_ADDR ? &test_elem : NULL;
}

int bt_mesh_model_recv(struct bt_mesh_msg_ctx *ctx, struct net_buf_simple *buf)
{
	recv_count++;

	if (buf->len == 0U) {
		empty_recv_count++;
	}

	return 0;
}

int bt_mesh_model_send(const struct bt_mesh_model *model, struct bt_mesh_msg_ctx *ctx,
		       struct net_buf_simple *msg, const struct bt_mesh_send_cb *cb, void *cb_data)
{
	send_count++;

	return 0;
}
/**** Mocked functions ****/

static int recv_sequence(const uint8_t *data, size_t len)
{
	struct bt_mesh_msg_ctx ctx = {
		.addr = 0x0002,
		.app_idx = BT_MESH_KEY_DEV_REMOTE,
	};
	struct net_buf_simple buf;

	net_buf_simple_init_with_data(&buf, (void *)data, len);

	return _bt_mesh_op_agg_srv_op[0].func(NULL, &ctx, &buf);
}

static void op_agg_srv_before(void *f)
{
	recv_count = 0U;
	empty_recv_count = 0U;
	send_count = 0U;
}

ZTEST_SUITE(op_agg_srv, NULL, NULL, op_agg_srv_before, NULL, NULL);

ZTEST(op_agg_srv, test_sequence_dispatches_items)
{
	/* Element address followed by two one-byte access messages */
	const uint8_t seq[] = {0x01, 0x00, 0x02, 0x04, 0x02, 0x05};
	int err;

	err = recv_sequence(seq, sizeof(seq));
	zassert_ok(err, "Unexpected error %d", err);
	zassert_equal(recv_count, 2U, "Unexpected receive count %zu", recv_count);
	zassert_equal(send_count, 1U, "Unexpected send count %zu", send_count);
}

ZTEST(op_agg_srv, test_sequence_rejects_empty_item)
{
	/* Element address, an empty item, then a one-byte access message */
	const uint8_t seq[] = {0x01, 0x00, 0x00, 0x02, 0x04};
	int err;

	err = recv_sequence(seq, sizeof(seq));
	zassert_equal(err, -EINVAL, "Unexpected error %d", err);
	zassert_equal(empty_recv_count, 0U, "Empty item passed to the access layer");
	zassert_equal(recv_count, 0U, "Unexpected receive count %zu", recv_count);
	zassert_equal(send_count, 0U, "Unexpected send count %zu", send_count);
}
