/*
 * Copyright (c) 2026 Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "network_server.h"
#include "test_common.h"

#include <string.h>

#include <zephyr/drivers/lora/lora_fake.h>
#include <zephyr/kernel.h>
#include <zephyr/lorawan/lorawan.h>
#include <zephyr/ztest.h>

static K_SEM_DEFINE(downlink_received, 0, 1);
static uint8_t received_downlink[sizeof(app_payload)];
static uint8_t received_downlink_port;
static uint8_t received_downlink_flags;
static int16_t received_downlink_rssi;
static int8_t received_downlink_snr;
static uint8_t received_downlink_len;

static void application_downlink_callback(uint8_t port, uint8_t flags, int16_t rssi, int8_t snr,
					  uint8_t len, const uint8_t *data)
{
	received_downlink_port = port;
	received_downlink_flags = flags;
	received_downlink_rssi = rssi;
	received_downlink_snr = snr;
	received_downlink_len = len;
	if (len > 0U) {
		memcpy(received_downlink, data, len);
	}
	k_sem_give(&downlink_received);
}

static struct lorawan_downlink_cb application_downlink_cb = {
	.port = APP_PORT,
	.cb = application_downlink_callback,
};

static void prepare_application_downlink_callback(void)
{
	k_sem_reset(&downlink_received);
	received_downlink_len = 0U;
	lorawan_register_downlink_callback(&application_downlink_cb);
}

static void assert_application_downlink_received(uint8_t expected_flags)
{
	zassert_ok(k_sem_take(&downlink_received, K_SECONDS(1)));
	zassert_equal(received_downlink_port, APP_PORT);
	zassert_equal(received_downlink_flags, expected_flags);
	zassert_equal(received_downlink_rssi, -42);
	zassert_equal(received_downlink_snr, 7);
	zassert_equal(received_downlink_len, sizeof(app_payload));
	zassert_mem_equal(received_downlink, app_payload, sizeof(app_payload));
}

#define OTHER_PORT 2U

#define LINK_CHECK_CID 0x02U
#define LINK_MARGIN    20U
#define GATEWAY_COUNT  3U

#define MAX_RECORDS     8U
#define MAX_RECORD_DATA 16U

static const uint8_t link_check_req[] = {LINK_CHECK_CID};
static const uint8_t link_check_ans[] = {LINK_CHECK_CID, LINK_MARGIN, GATEWAY_COUNT};

#define DEVICE_TIME_CID 0x0dU

static const uint8_t device_time_ans[] = {DEVICE_TIME_CID, 0U, 0U, 0U, 0U, 0U};

/* One entry per downlink callback invocation, in invocation order */
struct downlink_record {
	size_t callback;
	uint8_t port;
	uint8_t flags;
	uint8_t len;
	bool data_null;
	uint8_t data[MAX_RECORD_DATA];
};

static struct downlink_record records[MAX_RECORDS];
static size_t record_count;
static bool record_overflow;
static K_SEM_DEFINE(record_sem, 0, MAX_RECORDS);

static K_SEM_DEFINE(link_check_sem, 0, 1);
static uint8_t link_check_margin;
static uint8_t link_check_gateways;

static void record_downlink(size_t callback, uint8_t port, uint8_t flags, uint8_t len,
			    const uint8_t *data)
{
	struct downlink_record *record;

	/* Runs on the system workqueue, so overflow is checked by the test thread */
	if (record_count >= MAX_RECORDS || len > MAX_RECORD_DATA) {
		record_overflow = true;
		k_sem_give(&record_sem);
		return;
	}

	record = &records[record_count++];
	record->callback = callback;
	record->port = port;
	record->flags = flags;
	record->len = len;
	record->data_null = data == NULL;
	if (data != NULL) {
		memcpy(record->data, data, len);
	}

	k_sem_give(&record_sem);
}

#define DEFINE_RECORDER(n)                                                                         \
	static void recorder_##n(uint8_t port, uint8_t flags, int16_t rssi, int8_t snr,           \
				 uint8_t len, const uint8_t *data)                                 \
	{                                                                                          \
		ARG_UNUSED(rssi);                                                                  \
		ARG_UNUSED(snr);                                                                   \
		record_downlink(n, port, flags, len, data);                                        \
	}

DEFINE_RECORDER(0)
DEFINE_RECORDER(1)
DEFINE_RECORDER(2)
DEFINE_RECORDER(3)

static struct lorawan_downlink_cb callbacks[] = {
	{.cb = recorder_0},
	{.cb = recorder_1},
	{.cb = recorder_2},
	{.cb = recorder_3},
};

static void register_callback(size_t callback, uint16_t port)
{
	callbacks[callback].port = port;
	lorawan_register_downlink_callback(&callbacks[callback]);
}

static void reset_records(void)
{
	record_count = 0U;
	record_overflow = false;
	k_sem_reset(&record_sem);
}

/* Wait for exactly @p count callback invocations */
static void wait_records(size_t count)
{
	for (size_t i = 0U; i < count; i++) {
		zassert_ok(k_sem_take(&record_sem, K_SECONDS(1)));
	}

	zassert_equal(k_sem_take(&record_sem, K_MSEC(50)), -EAGAIN);
	zassert_false(record_overflow);
	zassert_equal(record_count, count);
}

static void assert_record(size_t index, size_t callback, uint8_t port, uint8_t flags,
			  const uint8_t *data, uint8_t len)
{
	const struct downlink_record *record = &records[index];

	zassert_equal(record->callback, callback);
	zassert_equal(record->port, port);
	zassert_equal(record->flags, flags);
	zassert_equal(record->len, len);
	zassert_equal(record->data_null, data == NULL);
	if (data != NULL) {
		zassert_mem_equal(record->data, data, len);
	}
}

static void link_check_callback(uint8_t demod_margin, uint8_t nb_gateways)
{
	link_check_margin = demod_margin;
	link_check_gateways = nb_gateways;
	k_sem_give(&link_check_sem);
}

static void send_with_downlink(const struct network_server_downlink *downlink)
{
	network_server_prepare_custom_downlink(downlink, APP_PORT, app_payload,
					       sizeof(app_payload));
	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
}

/* Send an uplink that receives a downlink on @p port */
static void send_with_application_downlink(uint8_t port)
{
	const struct network_server_downlink downlink = {
		.rx_window = 1U,
		.has_port = true,
		.port = port,
		.payload = app_payload,
		.payload_len = sizeof(app_payload),
	};

	send_with_downlink(&downlink);
}

/* Record every downlink callback, as several run for one downlink */
static void prepare_recorder_test(void)
{
	prepare_send_test();
	reset_records();
	k_sem_reset(&link_check_sem);
}

ZTEST(lorawan_native_downlink, test_receive_application_rx1)
{
	prepare_send_test();
	prepare_application_downlink_callback();
	network_server_prepare_downlink(1U, APP_PORT, app_payload, sizeof(app_payload));

	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
	assert_application_downlink_received(0U);
	zassert_equal(fake_lora_recv_fake.call_count, 1U);
}

ZTEST(lorawan_native_downlink, test_receive_application_rx2)
{
	prepare_send_test();
	prepare_application_downlink_callback();
	network_server_prepare_downlink(2U, APP_PORT, app_payload, sizeof(app_payload));

	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
	assert_application_downlink_received(0U);
	zassert_equal(fake_lora_recv_fake.call_count, 2U);
}

ZTEST(lorawan_native_downlink, test_receive_application_data_pending)
{
	prepare_send_test();
	prepare_application_downlink_callback();
	network_server_prepare_data_pending_downlink(1U, APP_PORT, app_payload,
						    sizeof(app_payload));

	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
	assert_application_downlink_received(LORAWAN_DATA_PENDING);
}

ZTEST(lorawan_native_downlink, test_acknowledge_confirmed_downlink)
{
	prepare_send_test();
	prepare_application_downlink_callback();
	network_server_prepare_confirmed_downlink(1U, APP_PORT, app_payload, sizeof(app_payload));

	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
	assert_application_downlink_received(LORAWAN_DATA_PENDING);

	/* A confirmed server downlink must set ACK on the next uplink. */
	network_server_prepare_uplink_ack(APP_PORT, app_payload, sizeof(app_payload));
	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
	zassert_equal(fake_lora_send_async_fake.call_count, 1U);
	zassert_equal(fake_lora_recv_fake.call_count, 2U);
}

ZTEST(lorawan_native_downlink, test_acknowledge_confirmed_downlink_after_retry)
{
	prepare_send_test();
	zassert_ok(lorawan_set_conf_msg_tries(2U));
	prepare_application_downlink_callback();
	network_server_prepare_unacked_downlink(1U, true, APP_PORT, app_payload,
						sizeof(app_payload));

	/* The retransmission reuses the frame built before the confirmed downlink */
	zassert_equal(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_CONFIRMED),
		-ETIMEDOUT);
	assert_application_downlink_received(LORAWAN_DATA_PENDING);
	zassert_equal(fake_lora_send_async_fake.call_count, 2U);
	zassert_equal(fake_lora_recv_fake.call_count, 3U);

	/* That retransmission did not carry the ACK, so the next uplink must */
	network_server_prepare_uplink_ack(APP_PORT, app_payload, sizeof(app_payload));
	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
	zassert_equal(fake_lora_send_async_fake.call_count, 1U);
}

ZTEST(lorawan_native_downlink, test_invalid_application_downlinks_rejected)
{
	static const enum network_server_invalid_downlink invalid_downlinks[] = {
		NETWORK_SERVER_INVALID_DOWNLINK_WRONG_MHDR,
		NETWORK_SERVER_INVALID_DOWNLINK_UNSUPPORTED_MAJOR,
		NETWORK_SERVER_INVALID_DOWNLINK_SHORT,
		NETWORK_SERVER_INVALID_DOWNLINK_WRONG_DEV_ADDR,
		NETWORK_SERVER_INVALID_DOWNLINK_BAD_MIC,
		NETWORK_SERVER_INVALID_DOWNLINK_BAD_FOPTS_LEN,
	};

	prepare_send_test();
	prepare_application_downlink_callback();
	for (size_t i = 0U; i < ARRAY_SIZE(invalid_downlinks); i++) {
		k_sem_reset(&downlink_received);
		network_server_prepare_invalid_downlink(invalid_downlinks[i], APP_PORT, app_payload,
							sizeof(app_payload));

		zassert_ok(lorawan_send(APP_PORT, app_payload, sizeof(app_payload),
					LORAWAN_MSG_UNCONFIRMED));
		zassert_equal(k_sem_take(&downlink_received, K_MSEC(50)), -EAGAIN);
		zassert_equal(fake_lora_recv_fake.call_count, 2U);
	}
}

ZTEST(lorawan_native_downlink, test_port_zero_mac_commands)
{
	const struct network_server_downlink downlink = {
		.rx_window = 1U,
		.has_port = true,
		.port = 0U,
		.payload = link_check_ans,
		.payload_len = sizeof(link_check_ans),
	};

	prepare_recorder_test();
	register_callback(0, LW_RECV_PORT_ANY);
	register_callback(1, 0U);
	lorawan_register_link_check_ans_callback(link_check_callback);
	zassert_ok(lorawan_request_link_check(false));

	network_server_prepare_custom_downlink(&downlink, APP_PORT, app_payload,
					       sizeof(app_payload));
	network_server_expect_uplink_fopts(link_check_req, sizeof(link_check_req));
	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_UNCONFIRMED));
	zassert_equal(fake_lora_recv_fake.call_count, 1U);

	/* The commands are processed and never delivered as application data */
	zassert_ok(k_sem_take(&link_check_sem, K_SECONDS(1)));
	zassert_equal(link_check_margin, LINK_MARGIN);
	zassert_equal(link_check_gateways, GATEWAY_COUNT);
	wait_records(0U);
}

ZTEST(lorawan_native_downlink, test_fopts_with_port_zero_rejected)
{
	const struct network_server_downlink downlink = {
		.rx_window = 1U,
		.fopts = link_check_ans,
		.fopts_len = sizeof(link_check_ans),
		.has_port = true,
		.port = 0U,
		.payload = link_check_ans,
		.payload_len = sizeof(link_check_ans),
	};

	prepare_recorder_test();
	register_callback(0, LW_RECV_PORT_ANY);
	lorawan_register_link_check_ans_callback(link_check_callback);

	/* MAC commands in both FOpts and FRMPayload invalidate the frame */
	send_with_downlink(&downlink);
	zassert_equal(fake_lora_recv_fake.call_count, 2U);
	zassert_equal(k_sem_take(&link_check_sem, K_MSEC(50)), -EAGAIN);
	wait_records(0U);
}

ZTEST(lorawan_native_downlink, test_ack_on_port_zero)
{
	prepare_recorder_test();
	register_callback(0, 0U);
	register_callback(1, APP_PORT);
	register_callback(2, LW_RECV_PORT_ANY);

	network_server_prepare_ack(1U, APP_PORT, app_payload, sizeof(app_payload));
	zassert_ok(
		lorawan_send(APP_PORT, app_payload, sizeof(app_payload), LORAWAN_MSG_CONFIRMED));

	/* An ACK without payload is reported on port 0 */
	wait_records(2U);
	assert_record(0U, 0U, 0U, 0U, NULL, 0U);
	assert_record(1U, 2U, 0U, 0U, NULL, 0U);
}

ZTEST(lorawan_native_downlink, test_data_pending_without_payload)
{
	const struct network_server_downlink downlink = {
		.rx_window = 1U,
		.data_pending = true,
	};

	prepare_recorder_test();
	register_callback(0, 0U);
	register_callback(1, APP_PORT);

	/* FPending without payload is reported on port 0 */
	send_with_downlink(&downlink);
	wait_records(1U);
	assert_record(0U, 0U, 0U, LORAWAN_DATA_PENDING, NULL, 0U);
}

ZTEST(lorawan_native_downlink, test_confirmed_downlink_without_payload)
{
	const struct network_server_downlink downlink = {
		.rx_window = 1U,
		.confirmed = true,
	};

	prepare_recorder_test();
	register_callback(0, 0U);
	register_callback(1, APP_PORT);

	send_with_downlink(&downlink);
	wait_records(1U);
	assert_record(0U, 0U, 0U, LORAWAN_DATA_PENDING, NULL, 0U);
}

ZTEST(lorawan_native_downlink, test_device_time_ans_without_payload)
{
	const struct network_server_downlink downlink = {
		.rx_window = 1U,
		.fopts = device_time_ans,
		.fopts_len = sizeof(device_time_ans),
	};

	prepare_recorder_test();
	register_callback(0, 0U);
	register_callback(1, APP_PORT);

	/* The flag a MAC command raises survives the frame and reaches port 0 */
	send_with_downlink(&downlink);
	wait_records(1U);
	assert_record(0U, 0U, 0U, LORAWAN_TIME_UPDATED, NULL, 0U);
}

ZTEST(lorawan_native_downlink, test_multiple_and_wildcard_ports)
{
	prepare_recorder_test();
	register_callback(0, APP_PORT);
	register_callback(1, OTHER_PORT);
	register_callback(2, LW_RECV_PORT_ANY);
	register_callback(3, OTHER_PORT);

	/* Every callback on the port and the wildcard runs, in registration order */
	send_with_application_downlink(OTHER_PORT);
	wait_records(3U);
	assert_record(0U, 1U, OTHER_PORT, 0U, app_payload, sizeof(app_payload));
	assert_record(1U, 2U, OTHER_PORT, 0U, app_payload, sizeof(app_payload));
	assert_record(2U, 3U, OTHER_PORT, 0U, app_payload, sizeof(app_payload));

	reset_records();
	send_with_application_downlink(APP_PORT);
	wait_records(2U);
	assert_record(0U, 0U, APP_PORT, 0U, app_payload, sizeof(app_payload));
	assert_record(1U, 2U, APP_PORT, 0U, app_payload, sizeof(app_payload));
}

ZTEST(lorawan_native_downlink, test_duplicate_fcnt_rejected)
{
	prepare_recorder_test();
	register_callback(0, LW_RECV_PORT_ANY);

	network_server_set_downlink_fcnt(5U);
	send_with_application_downlink(APP_PORT);
	wait_records(1U);

	/* A replayed frame counter is dropped and RX2 still opens */
	reset_records();
	network_server_set_downlink_fcnt(5U);
	send_with_application_downlink(APP_PORT);
	zassert_equal(fake_lora_recv_fake.call_count, 2U);
	wait_records(0U);
}

ZTEST(lorawan_native_downlink, test_old_fcnt_rejected)
{
	prepare_recorder_test();
	register_callback(0, LW_RECV_PORT_ANY);

	network_server_set_downlink_fcnt(5U);
	send_with_application_downlink(APP_PORT);
	wait_records(1U);

	reset_records();
	network_server_set_downlink_fcnt(4U);
	send_with_application_downlink(APP_PORT);
	zassert_equal(fake_lora_recv_fake.call_count, 2U);
	wait_records(0U);

	/* The rejected frame does not move the counter */
	network_server_set_downlink_fcnt(6U);
	send_with_application_downlink(APP_PORT);
	wait_records(1U);
}

ZTEST(lorawan_native_downlink, test_fcnt_rollover)
{
	prepare_recorder_test();
	register_callback(0, LW_RECV_PORT_ANY);

	network_server_set_downlink_fcnt(UINT16_MAX);
	send_with_application_downlink(APP_PORT);
	wait_records(1U);

	/* The 16 bit FCnt wraps to 0; the MIC and payload use the 32 bit 0x10000 */
	reset_records();
	send_with_application_downlink(APP_PORT);
	wait_records(1U);
	assert_record(0U, 0U, APP_PORT, 0U, app_payload, sizeof(app_payload));
}

ZTEST_SUITE(lorawan_native_downlink, NULL, NULL, lorawan_native_before, lorawan_native_after, NULL);
