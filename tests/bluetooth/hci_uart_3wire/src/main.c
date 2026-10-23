/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/device.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>

/* Packet types, Core 7.0 Vol 4 Part D 4.5 */
#define PKT_ACK  0x00U
#define PKT_CMD  0x01U
#define PKT_EVT  0x04U
#define PKT_LINK 0x0fU

#define SLIP_DELIMITER 0xc0U
#define SLIP_ESC       0xdbU
#define SLIP_ESC_DELIM 0xdcU
#define SLIP_ESC_ESC   0xddU

#define HDR_LEN        4U
#define FRAME_MAX(len) (2U + 2U * (HDR_LEN + (len)))
#define PAYLOAD_MAX    4U

/* Longer than the sample waits before it acknowledges or retransmits */
#define ACK_WAIT K_MSEC(300)

static const uint8_t sync[] = {0x01, 0x7e};
static const uint8_t sync_rsp[] = {0x02, 0x7d};
/* The Host's CONFIG, sliding window size 4, and the Controller's without Configuration Field */
static const uint8_t conf[] = {0x03, 0xfc, 0x04};
static const uint8_t conf_rsp[] = {0x04, 0x7b};

static const uint8_t evt[] = {BT_HCI_EVT_HARDWARE_ERROR, 1U, 0x00};

static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_bt_c2h_uart));

/* Parameters of the commands that the sample passed to the HCI driver */
K_MSGQ_DEFINE(cmds, sizeof(uint8_t), 4, 1);

/* Sequence number of the next reliable packet to the sample */
static uint8_t seq;

K_THREAD_STACK_DEFINE(sample_stack, CONFIG_MAIN_STACK_SIZE);

static void sample_main(void *p1, void *p2, void *p3)
{
	extern int hci_uart_3wire_main(void);

	ARGS_UNUSED(p1, p2, p3);

	(void)hci_uart_3wire_main();
}

static size_t frame(uint8_t *out, const uint8_t hdr[HDR_LEN], const uint8_t *payload, size_t len)
{
	size_t n = 0U;

	out[n++] = SLIP_DELIMITER;

	for (size_t i = 0U; i < HDR_LEN + len; i++) {
		uint8_t byte = (i < HDR_LEN) ? hdr[i] : payload[i - HDR_LEN];

		if (byte == SLIP_DELIMITER) {
			out[n++] = SLIP_ESC;
			out[n++] = SLIP_ESC_DELIM;
		} else if (byte == SLIP_ESC) {
			out[n++] = SLIP_ESC;
			out[n++] = SLIP_ESC_ESC;
		} else {
			out[n++] = byte;
		}
	}

	out[n++] = SLIP_DELIMITER;

	return n;
}

static void hdr_set(uint8_t hdr[HDR_LEN], bool reliable, uint8_t pkt_seq, uint8_t ack, uint8_t type,
		    size_t len)
{
	hdr[0] = (reliable ? BIT(7) : 0U) | (ack << 3) | pkt_seq;
	hdr[1] = type | ((len & 0x0fU) << 4);
	hdr[2] = len >> 4;
	hdr[3] = ~(hdr[0] + hdr[1] + hdr[2]);
}

static void put(const uint8_t *data, size_t len)
{
	zassert_equal(uart_emul_put_rx_data(uart, data, len), len);
	/* The emulator's work queue runs the sample's interrupt handler */
	k_sleep(K_MSEC(10));
}

static void put_unreliable(uint8_t ack, uint8_t type, const uint8_t *payload, size_t len)
{
	uint8_t out[FRAME_MAX(PAYLOAD_MAX)];
	uint8_t hdr[HDR_LEN];

	hdr_set(hdr, false, 0U, ack, type, len);
	put(out, frame(out, hdr, payload, len));
}

/* HCI_Write_Scan_Enable, the parameter tells the commands apart */
static size_t cmd_frame(uint8_t *out, uint8_t cmd_seq, uint8_t param)
{
	const uint8_t cmd[] = {0x1a, 0x0c, 1U, param};
	uint8_t hdr[HDR_LEN];

	hdr_set(hdr, true, cmd_seq, 0U, PKT_CMD, sizeof(cmd));

	return frame(out, hdr, cmd, sizeof(cmd));
}

static void put_cmd(uint8_t cmd_seq, uint8_t param)
{
	uint8_t out[FRAME_MAX(PAYLOAD_MAX)];

	put(out, cmd_frame(out, cmd_seq, param));
}

static void expect_cmd(uint8_t param)
{
	uint8_t received;

	zassert_ok(k_msgq_get(&cmds, &received, K_MSEC(100)), "No command");
	zexpect_equal(received, param);
	seq = (seq + 1U) % 8U;
}

static void expect_no_cmd(void)
{
	k_sleep(K_MSEC(100));
	zexpect_equal(k_msgq_num_used_get(&cmds), 0U);
}

/* The sample's output since the last check is this packet, at least min and at most max times */
static void expect_tx(bool reliable, uint8_t tx_seq, uint8_t type, const uint8_t *payload,
		      size_t len, size_t min, size_t max)
{
	uint8_t expected[FRAME_MAX(PAYLOAD_MAX)];
	uint8_t hdr[HDR_LEN];
	uint8_t tx[128];
	size_t expected_len;
	size_t tx_len;

	hdr_set(hdr, reliable, tx_seq, seq, type, len);
	expected_len = frame(expected, hdr, payload, len);
	tx_len = uart_emul_get_tx_data(uart, tx, sizeof(tx));

	zassert_equal(tx_len % expected_len, 0U, "%zu octets sent", tx_len);
	zassert_between_inclusive(tx_len / expected_len, min, max);

	for (size_t i = 0U; i < tx_len; i += expected_len) {
		zassert_mem_equal(&tx[i], expected, expected_len);
	}
}

static void expect_ack(void)
{
	/* Before a Host that resends after 250 ms, as the sample itself does */
	k_sleep(K_MSEC(200));
	expect_tx(false, 0U, PKT_ACK, NULL, 0U, 1U, 1U);
}

static void expect_no_tx(void)
{
	uint8_t tx;

	k_sleep(ACK_WAIT);
	zexpect_equal(uart_emul_get_tx_data(uart, &tx, sizeof(tx)), 0U);
}

/* An event from the Controller, which the sample sends with this sequence number */
static void send_evt(uint8_t evt_seq)
{
	struct net_buf *buf = fake_hci_evt(evt[0], evt[1]);

	net_buf_add_u8(buf, evt[2]);
	fake_hci_recv(buf);
	k_sleep(K_MSEC(10));
	expect_tx(true, evt_seq, PKT_EVT, evt, sizeof(evt), 1U, 1U);
}

static bool on_cmd(uint16_t opcode, struct net_buf *buf)
{
	uint8_t param;

	zexpect_equal(opcode, BT_HCI_OP_WRITE_SCAN_ENABLE);
	param = net_buf_pull_u8(buf);
	zexpect_ok(k_msgq_put(&cmds, &param, K_NO_WAIT));

	return true;
}

static void *setup(void)
{
	static const struct fake_hci_cb cb = {
		.cmd = on_cmd,
	};
	static struct k_thread sample;

	fake_hci_cb_set(&cb);

	/* From a Host that is already up while the sample starts */
	put_unreliable(0U, PKT_LINK, sync, sizeof(sync));
	(void)k_thread_create(&sample, sample_stack, K_THREAD_STACK_SIZEOF(sample_stack),
			      sample_main, NULL, NULL, NULL, CONFIG_MAIN_THREAD_PRIORITY, 0,
			      K_NO_WAIT);

	return NULL;
}

/* Restarts the link, with SYNC as a Host that has been reset does */
static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_sleep(ACK_WAIT);
	put_unreliable(0U, PKT_LINK, sync, sizeof(sync));
	put_unreliable(0U, PKT_LINK, sync_rsp, sizeof(sync_rsp));
	put_unreliable(0U, PKT_LINK, conf, sizeof(conf));
	put_unreliable(0U, PKT_LINK, conf_rsp, sizeof(conf_rsp));

	k_msgq_purge(&cmds);
	(void)uart_emul_flush_tx_data(uart);
	seq = 0U;
}

ZTEST(hci_uart_3wire, test_link_establishment)
{
	/* SYNC until SYNC RESPONSE, and nothing else is accepted */
	put_unreliable(0U, PKT_LINK, sync, sizeof(sync));
	(void)uart_emul_flush_tx_data(uart);
	put_cmd(0U, 1U);
	expect_no_cmd();
	k_sleep(K_SECONDS(1));
	expect_tx(false, 0U, PKT_LINK, sync, sizeof(sync), 3U, 6U);

	/* CONFIG until CONFIG RESPONSE */
	put_unreliable(0U, PKT_LINK, sync_rsp, sizeof(sync_rsp));
	k_sleep(K_SECONDS(1));
	/* Without the Configuration Field, which only the Host sends */
	expect_tx(false, 0U, PKT_LINK, conf, 2U, 3U, 6U);
	put_unreliable(0U, PKT_LINK, conf_rsp, sizeof(conf_rsp));

	/* Both directions start from sequence number 0 */
	send_evt(0U);
	put_unreliable(1U, PKT_ACK, NULL, 0U);
	put_cmd(0U, 2U);
	expect_cmd(2U);
	expect_ack();
}

ZTEST(hci_uart_3wire, test_discarded_packets)
{
	uint8_t out[FRAME_MAX(PAYLOAD_MAX)];
	size_t len;

	/* A corrupt header: discarded, and the acknowledgment still asks for this packet */
	len = cmd_frame(out, seq, 1U);
	out[1] ^= BIT(3);
	put(out, len);
	expect_no_cmd();
	expect_ack();

	put_cmd(seq, 2U);
	expect_cmd(2U);
	expect_ack();

	/* Retransmitted, as when the acknowledgment is lost: acknowledged again */
	put_cmd(0U, 2U);
	expect_no_cmd();
	expect_ack();
}

ZTEST(hci_uart_3wire, test_split_escape)
{
	uint8_t out[FRAME_MAX(PAYLOAD_MAX)];
	size_t len;

	/* The parameter is sent escaped, and the line pauses after the escape octet */
	len = cmd_frame(out, seq, SLIP_DELIMITER);
	zassert_equal(out[len - 3U], SLIP_ESC);
	put(out, len - 2U);
	put(&out[len - 2U], 2U);
	expect_cmd(SLIP_DELIMITER);
}

ZTEST(hci_uart_3wire, test_retransmission)
{
	send_evt(0U);

	/* Acknowledges one packet more than was sent, so the event stays unacknowledged */
	put_unreliable(2U, PKT_ACK, NULL, 0U);
	k_sleep(ACK_WAIT);
	expect_tx(true, 0U, PKT_EVT, evt, sizeof(evt), 1U, 1U);

	put_unreliable(1U, PKT_ACK, NULL, 0U);
	expect_no_tx();
}

ZTEST_SUITE(hci_uart_3wire, NULL, setup, before, NULL, NULL);
