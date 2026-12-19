/*
 * Copyright (c) 2019 Alexander Wachter
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/canbus/isotp.h>
#include <zephyr/ztest.h>
#include <strings.h>
#include "random_data.h"
#include <zephyr/net_buf.h>

#define NUMBER_OF_REPETITIONS 5
#define DATA_SIZE_SF          7

/*
 * @addtogroup t_can
 * @{
 * @defgroup t_can_isotp test_can_isotp
 * @brief TestPurpose: struggle the implementation and see if it breaks apart.
 * @details
 * - Test Steps
 *   -#
 * - Expected Results
 *   -#
 * @}
 */

const struct device *const can_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_canbus));

const struct isotp_fc_opts fc_opts = {
	.bs = 8,
	.stmin = 0
};
const struct isotp_fc_opts fc_opts_single = {
	.bs = 0,
	.stmin = 1
};

const struct isotp_msg_id rx_addr = {
	.std_id = 0x10,
};
const struct isotp_msg_id tx_addr = {
	.std_id = 0x11,
};

struct isotp_recv_ctx recv_ctx;
struct isotp_send_ctx send_ctx;
uint8_t data_buf[128];

void send_complete_cb(int error_nr, void *arg)
{
	zassert_equal(error_nr, ISOTP_N_OK, "Sending failed (%d)", error_nr);
}

static void send_sf(const struct device *can_dev)
{
	int ret;

	ret = isotp_send(&send_ctx, can_dev, random_data, DATA_SIZE_SF,
			 &rx_addr, &tx_addr, send_complete_cb, NULL);
	zassert_equal(ret, 0, "Send returned %d", ret);
}

static void get_sf_net(struct isotp_recv_ctx *recv_ctx)
{
	struct net_buf *buf;
	int remaining_len, ret;

	remaining_len = isotp_recv_net(recv_ctx, &buf, K_MSEC(1000));
	zassert_true(remaining_len >= 0, "recv returned %d", remaining_len);
	zassert_equal(remaining_len, 0, "SF should fit in one frame");
	zassert_equal(buf->len, DATA_SIZE_SF, "Data length (%d) should be %d.",
		      buf->len, DATA_SIZE_SF);

	ret = memcmp(random_data, buf->data, buf->len);
	zassert_equal(ret, 0, "received data differ");
	memset(buf->data, 0, buf->len);
	net_buf_unref(buf);
}

static void get_sf(struct isotp_recv_ctx *recv_ctx)
{
	int ret;
	uint8_t *data_buf_ptr = data_buf;

	memset(data_buf, 0, sizeof(data_buf));
	ret = isotp_recv(recv_ctx, data_buf_ptr++, 1, K_MSEC(1000));
	zassert_equal(ret, 1, "recv returned %d", ret);
	ret = isotp_recv(recv_ctx, data_buf_ptr++, sizeof(data_buf) - 1,
			  K_MSEC(1000));
	zassert_equal(ret, DATA_SIZE_SF - 1, "recv returned %d", ret);

	ret = memcmp(random_data, data_buf, DATA_SIZE_SF);
	zassert_equal(ret, 0, "received data differ");
}

void print_hex(const uint8_t *ptr, size_t len)
{
	while (len--) {
		printk("%02x", *ptr++);
	}
}

static void send_test_data(const struct device *can_dev, const uint8_t *data,
			   size_t len)
{
	int ret;

	ret = isotp_send(&send_ctx, can_dev, data, len, &rx_addr, &tx_addr,
			  send_complete_cb, NULL);
	zassert_equal(ret, 0, "Send returned %d", ret);
}

static const uint8_t *check_frag(struct net_buf *frag, const uint8_t *data)
{
	int ret;

	ret = memcmp(data, frag->data, frag->len);
	if (ret) {
		printk("expected bytes:\n");
		print_hex(data, frag->len);
		printk("\nreceived (%d bytes):\n", frag->len);
		print_hex(frag->data, frag->len);
		printk("\n");
	}
	zassert_equal(ret, 0, "Received data differ");
	return data + frag->len;
}

static void receive_test_data_net(struct isotp_recv_ctx *recv_ctx,
				 const uint8_t *data, size_t len, int32_t delay)
{
	int remaining_len;
	size_t received_len = 0;
	const uint8_t *data_ptr = data;
	struct net_buf *buf;

	do {
		remaining_len = isotp_recv_net(recv_ctx, &buf, K_MSEC(1000));
		zassert_true(remaining_len >= 0, "recv error: %d",
			     remaining_len);
		received_len += buf->len;
		zassert_equal(received_len + remaining_len, len,
			      "Length mismatch");

		data_ptr = check_frag(buf, data_ptr);

		if (delay) {
			k_msleep(delay);
		}
		memset(buf->data, 0, buf->len);
		net_buf_unref(buf);
	} while (remaining_len);

	remaining_len = isotp_recv_net(recv_ctx, &buf, K_MSEC(50));
	zassert_equal(remaining_len, ISOTP_RECV_TIMEOUT,
		      "Expected timeout but got %d", remaining_len);
}

static void check_data(const uint8_t *recv_data, const uint8_t *send_data, size_t len)
{
	int ret;

	ret = memcmp(send_data, recv_data, len);
	if (ret) {
		printk("expected bytes:\n");
		print_hex(send_data, len);
		printk("\nreceived (%zu bytes):\n", len);
		print_hex(recv_data, len);
		printk("\n");
	}
	zassert_equal(ret, 0, "Received data differ");
}

static void receive_test_data(struct isotp_recv_ctx *recv_ctx,
			      const uint8_t *data, size_t len, int32_t delay)
{
	size_t remaining_len = len;
	int ret;
	const uint8_t *data_ptr = data;

	do {
		memset(data_buf, 0, sizeof(data_buf));
		ret = isotp_recv(recv_ctx, data_buf, sizeof(data_buf),
				 K_MSEC(1000));
		zassert_true(ret >= 0, "recv error: %d", ret);

		zassert_true(remaining_len >= ret, "More data then expected");
		check_data(data_buf, data_ptr, ret);
		data_ptr += ret;
		remaining_len -= ret;

		if (delay) {
			k_msleep(delay);
		}
	} while (remaining_len);

	ret = isotp_recv(recv_ctx, data_buf, sizeof(data_buf), K_MSEC(50));
	zassert_equal(ret, ISOTP_RECV_TIMEOUT,
		      "Expected timeout but got %d", ret);
}

ZTEST(isotp_implementation, test_send_receive_net_sf)
{
	int ret, i;

	ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr, &fc_opts,
			 K_NO_WAIT);
	zassert_equal(ret, 0, "Bind returned %d", ret);

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		send_sf(can_dev);
		get_sf_net(&recv_ctx);
	}

	isotp_unbind(&recv_ctx);
}

ZTEST(isotp_implementation, test_send_receive_sf)
{
	int ret, i;

	ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr, &fc_opts,
			 K_NO_WAIT);
	zassert_equal(ret, 0, "Bind returned %d", ret);

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		send_sf(can_dev);
		get_sf(&recv_ctx);
	}

	isotp_unbind(&recv_ctx);
}

ZTEST(isotp_implementation, test_send_receive_net_blocks)
{
	int ret, i;

	ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr, &fc_opts,
			 K_NO_WAIT);
	zassert_equal(ret, 0, "Binding failed (%d)", ret);

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		send_test_data(can_dev, random_data, sizeof(random_data));
		receive_test_data_net(&recv_ctx, random_data, sizeof(random_data), 0);
	}

	isotp_unbind(&recv_ctx);
}

ZTEST(isotp_implementation, test_send_receive_blocks)
{
	const size_t data_size = sizeof(data_buf) * 2 + 10;
	int ret, i;

	ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr, &fc_opts,
			 K_NO_WAIT);
	zassert_equal(ret, 0, "Binding failed (%d)", ret);

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		send_test_data(can_dev, random_data, data_size);
		receive_test_data(&recv_ctx, random_data, data_size, 0);
	}

	isotp_unbind(&recv_ctx);
}

ZTEST(isotp_implementation, test_send_receive_net_single_blocks)
{
	const size_t send_len = CONFIG_ISOTP_RX_BUF_COUNT *
				CONFIG_ISOTP_RX_BUF_SIZE + 6;
	int ret, i;
	size_t buf_len;
	struct net_buf *buf, *frag;
	const uint8_t *data_ptr;

	ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr,
			 &fc_opts_single, K_NO_WAIT);
	zassert_equal(ret, 0, "Binding failed (%d)", ret);

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		send_test_data(can_dev, random_data, send_len);
		data_ptr = random_data;

		ret = isotp_recv_net(&recv_ctx, &buf, K_MSEC(1000));
		zassert_equal(ret, 0, "recv returned %d", ret);
		buf_len = net_buf_frags_len(buf);
		zassert_equal(buf_len, send_len, "Data length differ");
		frag = buf;

		do {
			data_ptr = check_frag(frag, data_ptr);
			memset(frag->data, 0, frag->len);
		} while ((frag = frag->frags));

		net_buf_unref(buf);
	}

	isotp_unbind(&recv_ctx);
}

ZTEST(isotp_implementation, test_send_receive_single_block)
{
	const size_t send_len = CONFIG_ISOTP_RX_BUF_COUNT *
				CONFIG_ISOTP_RX_BUF_SIZE + 6;
	int ret, i;

	ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr,
			 &fc_opts_single, K_NO_WAIT);
	zassert_equal(ret, 0, "Binding failed (%d)", ret);

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		send_test_data(can_dev, random_data, send_len);

		memset(data_buf, 0, sizeof(data_buf));
		ret = isotp_recv(&recv_ctx, data_buf, sizeof(data_buf),
				 K_MSEC(1000));
		zassert_equal(ret, send_len,
			      "data should be received at once (ret: %d)", ret);
		ret = memcmp(random_data, data_buf, send_len);
		zassert_equal(ret, 0, "Data differ");
	}

	isotp_unbind(&recv_ctx);
}

ZTEST(isotp_implementation, test_bind_unbind)
{
	int ret, i;

	for (i = 0; i < 100; i++) {
		ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr,
				 &fc_opts, K_NO_WAIT);
		zassert_equal(ret, 0, "Binding failed (%d)", ret);
		isotp_unbind(&recv_ctx);
	}

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr,
				 &fc_opts, K_NO_WAIT);
		zassert_equal(ret, 0, "Binding failed (%d)", ret);
		send_sf(can_dev);
		k_sleep(K_MSEC(100));
		get_sf_net(&recv_ctx);
		isotp_unbind(&recv_ctx);
	}

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr,
				 &fc_opts, K_NO_WAIT);
		zassert_equal(ret, 0, "Binding failed (%d)", ret);
		send_sf(can_dev);
		k_sleep(K_MSEC(100));
		get_sf(&recv_ctx);
		isotp_unbind(&recv_ctx);
	}

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr,
				 &fc_opts, K_NO_WAIT);
		zassert_equal(ret, 0, "Binding failed (%d)", ret);
		send_test_data(can_dev, random_data, 60);
		k_sleep(K_MSEC(100));
		receive_test_data_net(&recv_ctx, random_data, 60, 0);
		isotp_unbind(&recv_ctx);
	}

	for (i = 0; i < NUMBER_OF_REPETITIONS; i++) {
		ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr,
				 &fc_opts, K_NO_WAIT);
		zassert_equal(ret, 0, "Binding failed (%d)", ret);
		send_test_data(can_dev, random_data, 60);
		k_sleep(K_MSEC(100));
		receive_test_data(&recv_ctx, random_data, 60, 0);
		isotp_unbind(&recv_ctx);
	}
}

ZTEST(isotp_implementation, test_buffer_allocation)
{
	int ret;
	size_t send_data_length = CONFIG_ISOTP_RX_BUF_COUNT *
				  CONFIG_ISOTP_RX_BUF_SIZE * 3 + 6;

	ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr, &fc_opts,
			 K_NO_WAIT);
	zassert_equal(ret, 0, "Binding failed (%d)", ret);

	send_test_data(can_dev, random_data, send_data_length);
	k_msleep(100);
	receive_test_data_net(&recv_ctx, random_data, send_data_length, 200);
	isotp_unbind(&recv_ctx);
}

ZTEST(isotp_implementation, test_buffer_allocation_wait)
{
	int ret;
	size_t send_data_length = CONFIG_ISOTP_RX_BUF_COUNT *
				  CONFIG_ISOTP_RX_BUF_SIZE * 2 + 6;

	ret = isotp_bind(&recv_ctx, can_dev, &rx_addr, &tx_addr, &fc_opts,
			 K_NO_WAIT);
	zassert_equal(ret, 0, "Binding failed (%d)", ret);

	send_test_data(can_dev, random_data, send_data_length);
	k_sleep(K_MSEC(100));
	receive_test_data_net(&recv_ctx, random_data, send_data_length, 2000);
	isotp_unbind(&recv_ctx);
}


struct uds_tx_sync {
	struct k_sem sem;
	int err;
};

static void uds_tx_cb(int error_nr, void *arg)
{
	struct uds_tx_sync *sync = arg;

	sync->err = error_nr;
	k_sem_give(&sync->sem);
}

static void uds_recv_all(struct isotp_recv_ctx *rctx, uint8_t *buf, size_t expected_len)
{
	size_t received = 0;
	int ret;

	while (received < expected_len) {
		ret = isotp_recv(rctx, buf + received, expected_len - received, K_MSEC(1000));
		zassert_true(ret > 0, "isotp_recv failed (%d) at offset %zu", ret, received);
		received += (size_t)ret;
	}

	zassert_equal(received, expected_len, "Expected %zu bytes, got %zu",
		      expected_len, received);
}

static void dummy_can_rx_cb(const struct device *dev, struct can_frame *frame, void *arg)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(frame);
	ARG_UNUSED(arg);
}

ZTEST(isotp_implementation, test_uds_shared_rx_filter_full_duplex)
{
	const struct isotp_msg_id ecu_rx_addr = { .std_id = 0x7E0 };
	const struct isotp_msg_id ecu_tx_addr = { .std_id = 0x7E8 };
	const size_t payload_len = 40;
	static struct isotp_recv_ctx ecu_rctx;
	static struct isotp_recv_ctx tester_rctx;
	static struct isotp_send_ctx ecu_sctx;
	static struct isotp_send_ctx tester_sctx;
	struct uds_tx_sync ecu_sync, tester_sync;
	uint8_t ecu_buf[64] = {0};
	uint8_t tester_buf[64] = {0};
	int ret;

	k_sem_init(&ecu_sync.sem, 0, 1);
	k_sem_init(&tester_sync.sem, 0, 1);

	ret = isotp_bind(&ecu_rctx, can_dev, &ecu_rx_addr, &ecu_tx_addr,
			 &fc_opts, K_NO_WAIT);
	zassert_equal(ret, ISOTP_N_OK, "ECU bind failed (%d)", ret);

	ret = isotp_bind(&tester_rctx, can_dev, &ecu_tx_addr, &ecu_rx_addr,
			 &fc_opts, K_NO_WAIT);
	zassert_equal(ret, ISOTP_N_OK, "Tester bind failed (%d)", ret);

	/* Start full-duplex segmented transfers sharing 0x7E0 and 0x7E8 */
	ret = isotp_send(&tester_sctx, can_dev, random_data, payload_len,
			 &ecu_rx_addr, &ecu_tx_addr, uds_tx_cb, &tester_sync);
	zassert_equal(ret, ISOTP_N_OK, "Tester send failed (%d)", ret);

	ret = isotp_send(&ecu_sctx, can_dev, random_data + 64, payload_len,
			 &ecu_tx_addr, &ecu_rx_addr, uds_tx_cb, &ecu_sync);
	zassert_equal(ret, ISOTP_N_OK, "ECU send failed (%d)", ret);

	ret = k_sem_take(&tester_sync.sem, K_MSEC(1000));
	zassert_equal(ret, 0, "Tester TX timed out");
	zassert_equal(tester_sync.err, ISOTP_N_OK, "Tester TX err (%d)", tester_sync.err);

	ret = k_sem_take(&ecu_sync.sem, K_MSEC(1000));
	zassert_equal(ret, 0, "ECU TX timed out");
	zassert_equal(ecu_sync.err, ISOTP_N_OK, "ECU TX err (%d)", ecu_sync.err);

	uds_recv_all(&ecu_rctx, ecu_buf, payload_len);
	zassert_mem_equal(ecu_buf, random_data, payload_len, "ECU payload mismatch");

	uds_recv_all(&tester_rctx, tester_buf, payload_len);
	zassert_mem_equal(tester_buf, random_data + 64, payload_len, "Tester payload mismatch");

	isotp_unbind(&ecu_rctx);
	isotp_unbind(&tester_rctx);
}

ZTEST(isotp_implementation, test_uds_shared_rx_filter_no_extra_hw_slot)
{
	const struct isotp_msg_id ecu_rx_addr = { .std_id = 0x7E0 };
	const struct isotp_msg_id ecu_tx_addr = { .std_id = 0x7E8 };
	const size_t payload_len = 40;
	static struct isotp_recv_ctx ecu_rctx;
	static struct isotp_recv_ctx tester_rctx;
	static struct isotp_send_ctx ecu_sctx;
	struct uds_tx_sync ecu_sync;
	uint8_t tester_buf[64] = {0};
	int max_filters = can_get_max_filters(can_dev, false);
	int dummy_ids[64];
	int dummy_count = 0;
	int probe_id, ret;

	zassert_true(max_filters >= 2, "Need at least 2 CAN filters (got %d)", max_filters);

	/* Occupy all CAN RX filter slots except 2 (for 0x7E0 and 0x7E8) */
	while (dummy_count < (max_filters - 2) && dummy_count < ARRAY_SIZE(dummy_ids)) {
		struct can_filter f = {
			.id = 0x100U + (uint32_t)dummy_count,
			.mask = CAN_STD_ID_MASK,
			.flags = 0U,
		};

		ret = can_add_rx_filter(can_dev, dummy_can_rx_cb, NULL, &f);
		zassert_true(ret >= 0, "Failed to add dummy filter %d (%d)", dummy_count, ret);
		dummy_ids[dummy_count++] = ret;
	}

	ret = isotp_bind(&ecu_rctx, can_dev, &ecu_rx_addr, &ecu_tx_addr,
			 &fc_opts, K_NO_WAIT);
	zassert_equal(ret, ISOTP_N_OK, "ECU bind failed (%d)", ret);

	ret = isotp_bind(&tester_rctx, can_dev, &ecu_tx_addr, &ecu_rx_addr,
			 &fc_opts, K_NO_WAIT);
	zassert_equal(ret, ISOTP_N_OK, "Tester bind failed (%d)", ret);

	/* Confirm 0 hardware filter slots remain if max_filters fit in our array */
	if (max_filters - 2 <= (int)ARRAY_SIZE(dummy_ids)) {
		struct can_filter extra = {
			.id = 0x300U,
			.mask = CAN_STD_ID_MASK,
			.flags = 0U,
		};

		probe_id = can_add_rx_filter(can_dev, dummy_can_rx_cb, NULL, &extra);
		zassert_equal(probe_id, -ENOSPC, "Expected filter bank full, got %d", probe_id);
	}

	/* Segmented ECU->Tester response MUST reuse ecu_rctx's 0x7E0 filter with 0 free slots */
	k_sem_init(&ecu_sync.sem, 0, 1);
	ret = isotp_send(&ecu_sctx, can_dev, random_data, payload_len,
			 &ecu_tx_addr, &ecu_rx_addr, uds_tx_cb, &ecu_sync);
	zassert_equal(ret, ISOTP_N_OK, "ECU segmented send failed with 0 free filters (%d)", ret);

	ret = k_sem_take(&ecu_sync.sem, K_MSEC(1000));
	zassert_equal(ret, 0, "ECU TX timed out");
	zassert_equal(ecu_sync.err, ISOTP_N_OK, "ECU TX err (%d)", ecu_sync.err);

	uds_recv_all(&tester_rctx, tester_buf, payload_len);
	zassert_mem_equal(tester_buf, random_data, payload_len, "Tester payload mismatch");

	isotp_unbind(&ecu_rctx);
	isotp_unbind(&tester_rctx);

	/* Confirm the 2 hardware filter slots were cleanly released */
	if (max_filters - 2 <= (int)ARRAY_SIZE(dummy_ids)) {
		struct can_filter check1 = { .id = 0x301U, .mask = CAN_STD_ID_MASK };
		struct can_filter check2 = { .id = 0x302U, .mask = CAN_STD_ID_MASK };
		int id1 = can_add_rx_filter(can_dev, dummy_can_rx_cb, NULL, &check1);
		int id2 = can_add_rx_filter(can_dev, dummy_can_rx_cb, NULL, &check2);

		zassert_true(id1 >= 0 && id2 >= 0, "Filter leak detected (%d, %d)", id1, id2);
		can_remove_rx_filter(can_dev, id1);
		can_remove_rx_filter(can_dev, id2);
	}

	for (int i = 0; i < dummy_count; i++) {
		can_remove_rx_filter(can_dev, dummy_ids[i]);
	}
}

ZTEST(isotp_implementation, test_uds_unbind_while_sending)
{
	const struct isotp_msg_id ecu_rx_addr = { .std_id = 0x7E0 };
	const struct isotp_msg_id ecu_tx_addr = { .std_id = 0x7E8 };
	const struct isotp_fc_opts slow_fc = { .bs = 2, .stmin = 5 };
	const size_t payload_len = 40;
	static struct isotp_recv_ctx ecu_rctx;
	static struct isotp_recv_ctx tester_rctx;
	static struct isotp_send_ctx ecu_sctx;
	struct uds_tx_sync ecu_sync;
	uint8_t tester_buf[64] = {0};
	int ret;

	k_sem_init(&ecu_sync.sem, 0, 1);

	ret = isotp_bind(&ecu_rctx, can_dev, &ecu_rx_addr, &ecu_tx_addr,
			 &slow_fc, K_NO_WAIT);
	zassert_equal(ret, ISOTP_N_OK, "ECU bind failed (%d)", ret);

	ret = isotp_bind(&tester_rctx, can_dev, &ecu_tx_addr, &ecu_rx_addr,
			 &slow_fc, K_NO_WAIT);
	zassert_equal(ret, ISOTP_N_OK, "Tester bind failed (%d)", ret);

	ret = isotp_send(&ecu_sctx, can_dev, random_data, payload_len,
			 &ecu_tx_addr, &ecu_rx_addr, uds_tx_cb, &ecu_sync);
	zassert_equal(ret, ISOTP_N_OK, "ECU send failed (%d)", ret);

	/* Unbind ECU RX immediately while segmented TX is still waiting for FC blocks */
	isotp_unbind(&ecu_rctx);

	/* Drain tester RX so it releases RX pool buffers and continues issuing FC frames */
	uds_recv_all(&tester_rctx, tester_buf, payload_len);
	zassert_mem_equal(tester_buf, random_data, payload_len, "Tester payload mismatch");

	ret = k_sem_take(&ecu_sync.sem, K_MSEC(1000));
	zassert_equal(ret, 0, "ECU TX timed out after rctx unbind");
	zassert_equal(ecu_sync.err, ISOTP_N_OK, "ECU TX err (%d)", ecu_sync.err);

	isotp_unbind(&tester_rctx);
}

ZTEST(isotp_implementation, test_ext_addr_shared_rx_filter)
{
	const struct isotp_msg_id rx1 = {
		.std_id = 0x700, .ext_addr = 0x01, .flags = ISOTP_MSG_EXT_ADDR
	};
	const struct isotp_msg_id tx1 = {
		.std_id = 0x701, .ext_addr = 0x11, .flags = ISOTP_MSG_EXT_ADDR
	};
	const struct isotp_msg_id rx2 = {
		.std_id = 0x700, .ext_addr = 0x02, .flags = ISOTP_MSG_EXT_ADDR
	};
	const struct isotp_msg_id tx2 = {
		.std_id = 0x701, .ext_addr = 0x22, .flags = ISOTP_MSG_EXT_ADDR
	};
	const size_t payload_len = 30;
	static struct isotp_recv_ctx rctx1, rctx2;
	static struct isotp_send_ctx sctx1, sctx2;
	struct uds_tx_sync sync1, sync2;
	uint8_t buf1[64] = {0}, buf2[64] = {0};
	int ret;

	k_sem_init(&sync1.sem, 0, 1);
	k_sem_init(&sync2.sem, 0, 1);

	ret = isotp_bind(&rctx1, can_dev, &rx1, &tx1, &fc_opts, K_NO_WAIT);
	zassert_equal(ret, ISOTP_N_OK, "Bind 1 failed (%d)", ret);

	ret = isotp_bind(&rctx2, can_dev, &rx2, &tx2, &fc_opts, K_NO_WAIT);
	zassert_equal(ret, ISOTP_N_OK, "Bind 2 failed (%d)", ret);

	zassert_equal(rctx1.filter_id, rctx2.filter_id,
		      "Extended-address receivers on same CAN ID should share one HW filter");

	ret = isotp_send(&sctx1, can_dev, random_data, payload_len,
			 &rx1, &tx1, uds_tx_cb, &sync1);
	zassert_equal(ret, ISOTP_N_OK, "Send 1 failed (%d)", ret);

	ret = isotp_send(&sctx2, can_dev, random_data + 32, payload_len,
			 &rx2, &tx2, uds_tx_cb, &sync2);
	zassert_equal(ret, ISOTP_N_OK, "Send 2 failed (%d)", ret);

	zassert_equal(k_sem_take(&sync1.sem, K_MSEC(1000)), 0, "Send 1 timed out");
	zassert_equal(sync1.err, ISOTP_N_OK, "Send 1 err (%d)", sync1.err);
	zassert_equal(k_sem_take(&sync2.sem, K_MSEC(1000)), 0, "Send 2 timed out");
	zassert_equal(sync2.err, ISOTP_N_OK, "Send 2 err (%d)", sync2.err);

	uds_recv_all(&rctx1, buf1, payload_len);
	zassert_mem_equal(buf1, random_data, payload_len, "Recv 1 mismatch");

	uds_recv_all(&rctx2, buf2, payload_len);
	zassert_mem_equal(buf2, random_data + 32, payload_len, "Recv 2 mismatch");

	isotp_unbind(&rctx1);
	isotp_unbind(&rctx2);
}

void *isotp_implementation_setup(void)
{
	int ret;

	zassert_true(sizeof(random_data) >= sizeof(data_buf) * 2 + 10,
		     "Test data size to small");

	zassert_true(device_is_ready(can_dev), "CAN device not ready");

	ret = can_set_mode(can_dev, CAN_MODE_LOOPBACK);
	zassert_equal(ret, 0, "Configuring loopback mode failed (%d)", ret);

	ret = can_start(can_dev);
	zassert_equal(ret, 0, "Failed to start CAN controller [%d]", ret);

	return NULL;
}

ZTEST_SUITE(isotp_implementation, NULL, isotp_implementation_setup, NULL, NULL, NULL);
