/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Dual core, bidirectional UART stress test.
 *
 * The very same application runs on two cores of the SoC (application core and FLPR core). Each
 * core owns one UART instance and the two instances are connected to each other with all four
 * lines (TX, RX, RTS and CTS), see the board overlays for details. Both cores use the UART
 * asynchronous API at 1 Mbaud with hardware flow control. Each core simultaneously:
 *  - transmits packets of random length and content to the other core,
 *  - receives packets sent by the other core and validates them.
 *
 * Packet format (the same in both directions):
 *   | magic (1) | type (1) | sequence number (1) | payload length (1) | payload (length) |
 *
 * There are two packet types:
 *  - DATA: payload of random length. Payload content is a pseudo random sequence derived from
 *          the sequence number and the length, so the receiver can validate each byte without
 *          any additional information.
 *  - END:  sent as the last packet of a test case. Payload contains a status byte (0 - success,
 *          otherwise the sender detected an error) followed by "END".
 *
 * Sequence numbers continue across test cases, so a lost, duplicated or corrupted byte or
 * packet is always detected.
 *
 * There is no other communication channel between the cores, so the test cases are synchronised
 * with the END packets. A test case on a given core finishes when it has sent its own END packet
 * and received the END packet from the other core. After that there is no data in flight in
 * either direction. The cores do not need to start a test case at the same time (the faster one
 * is just stalled by the hardware flow control until the slower one is ready).
 *
 * If any core detects an error it stops transmitting, sends the END packet with an error status
 * and the test case is reported as failed on both cores. The link is then considered to be in an
 * undefined state and the following test cases are failed immediately.
 *
 * Test cases differ in the way data is transmitted and received:
 *  - TX: back to back packets or packets separated with random gaps.
 *  - RX: two (or more) buffers provided on request (continuous reception), a single buffer
 *        which is re-enabled after it is filled or reception re-enabled for each part of the
 *        packet (header, then payload) as in the Bluetooth HCI over UART.
 */

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/ztest.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(test);

#define DUT_NODE DT_NODELABEL(dut)

#define BAUDRATE 1000000
#define TEST_DURATION_MS CONFIG_UART_DUAL_CORE_TEST_DURATION_MS
#define PEER_TIMEOUT_MS CONFIG_UART_DUAL_CORE_TEST_PEER_TIMEOUT_MS

/* Receiver timeout. Equals to the time of ~50 bytes at 1 Mbaud. */
#define RX_TIMEOUT_US 500

/* Maximum gap between packets in the "random gaps" TX mode. */
#define TX_MAX_GAP_US 2000

#define PKT_MAGIC 0xA5
#define PKT_TYPE_DATA 0x01
#define PKT_TYPE_END 0x02
#define PKT_HDR_LEN 4
#define PKT_MIN_PAYLOAD 1
#define PKT_MAX_PAYLOAD 240
#define PKT_END_PAYLOAD_LEN 4
#define PKT_MAX_LEN (PKT_HDR_LEN + PKT_MAX_PAYLOAD)

/* Window (whole END packet) used to find the end of the stream after an error. */
#define HUNT_LEN (PKT_HDR_LEN + PKT_END_PAYLOAD_LEN)

#define RX_BUF_CNT 4
#define RX_BUF_SIZE 128
#define RX_REENABLE_BUF_SIZE 64

enum tx_mode {
	/* Next packet is sent immediately after the previous one is done. */
	TX_BACK_TO_BACK,
	/* Random delay between packets. */
	TX_RANDOM_GAPS,
};

enum rx_mode {
	/* Next buffer is provided on request, reception is never stopped. */
	RX_DOUBLE_BUF,
	/* Only one buffer. Reception is re-enabled when the buffer is full. */
	RX_REENABLE,
	/* Reception is re-enabled for the exact size of the next part of a packet. */
	RX_PER_STAGE,
};

enum parser_state {
	P_HDR,
	P_PAYLOAD,
	/* Stream is broken, looking for the END packet. */
	P_HUNT,
};

enum rx_err {
	RX_ERR_NONE,
	RX_ERR_MAGIC,
	RX_ERR_TYPE,
	RX_ERR_SEQ,
	RX_ERR_LEN,
	RX_ERR_PAYLOAD,
	RX_ERR_END,
	RX_ERR_UART,
};

static const char *const rx_err_str[] = {
	[RX_ERR_NONE] = "none",
	[RX_ERR_MAGIC] = "wrong magic byte",
	[RX_ERR_TYPE] = "wrong packet type",
	[RX_ERR_SEQ] = "wrong sequence number",
	[RX_ERR_LEN] = "wrong payload length",
	[RX_ERR_PAYLOAD] = "wrong payload byte",
	[RX_ERR_END] = "wrong END packet payload",
	[RX_ERR_UART] = "UART RX error",
};

static const struct device *const dut = DEVICE_DT_GET(DUT_NODE);

/* Wakes up the test thread when something happens. */
static K_SEM_DEFINE(wake, 0, K_SEM_MAX_LIMIT);

static const uint8_t end_tail[] = {'E', 'N', 'D'};

static struct {
	enum tx_mode mode;
	uint32_t deadline;
	uint32_t rnd;
	uint32_t pkts;
	uint32_t bytes;
	uint8_t seq;
	uint8_t last_payload_len;
	volatile bool end_sent;
	volatile bool done;
	volatile int err;
	uint8_t buf[PKT_MAX_LEN];
} tx;

static struct {
	enum rx_mode mode;
	volatile bool stop;
	volatile int enable_err;
	/* Number of the END packets received since boot. */
	volatile uint32_t ends;
	volatile bool peer_failed;
	uint32_t pkts;
	uint32_t bytes;
	uint8_t next_buf;
	struct k_sem disabled;

	/* Stream parser. It keeps the state across test cases. */
	enum parser_state state;
	uint8_t hdr[PKT_HDR_LEN];
	uint8_t hdr_idx;
	uint8_t type;
	uint8_t seq;
	uint8_t len;
	uint8_t idx;
	uint8_t exp_seq;
	uint32_t seed;
	uint8_t hunt[HUNT_LEN];
	uint8_t hunt_cnt;
	uint32_t total_bytes;

	/* First detected error. */
	volatile bool failed;
	struct {
		enum rx_err code;
		uint32_t got;
		uint32_t exp;
		uint32_t pkt_seq;
		uint32_t pos;
		uint32_t total_bytes;
	} err;
} rx;

static uint8_t rx_bufs[RX_BUF_CNT][RX_BUF_SIZE] __aligned(4);

/* Set when the link is in an undefined state (e.g. after a timeout or an error). */
static bool link_broken;

static uint8_t debug_rx_buf[4][256] __aligned(4);

static uint32_t debug_rx_len[4];
static uint32_t debug_rx_seq[4];
static uint32_t debug_rx_idx;

static void debug_rx(const uint8_t *buf, size_t len, uint32_t seq)
{
	len = MIN(len, sizeof(debug_rx_buf[0]));
	debug_rx_len[debug_rx_idx] = len;
	/* Received data may be unaligned, so do not use word accesses. */
	memcpy(debug_rx_buf[debug_rx_idx], buf, len);
	debug_rx_seq[debug_rx_idx] = seq;
	debug_rx_idx++;
	if (debug_rx_idx == ARRAY_SIZE(debug_rx_buf)) {
		debug_rx_idx = 0;
	}
}

static void print_rx(void)
{
	for (int i = 0; i < ARRAY_SIZE(debug_rx_len); i++) {
		uint32_t len = debug_rx_len[debug_rx_idx];

		if (len > 0) {
			TC_PRINT("RX chunk len:%u seq:%u\n", len, debug_rx_seq[debug_rx_idx]);
			for (uint32_t j = 0; j < len; j++) {
				TC_PRINT("%02X ", debug_rx_buf[debug_rx_idx][j]);
				if (j % 32 == 31) {
					TC_PRINT("\n");
				}
			}
			TC_PRINT("\n");
		}
		debug_rx_idx++;
		if (debug_rx_idx == ARRAY_SIZE(debug_rx_len)) {
			debug_rx_idx = 0;
		}
	}
	debug_rx_idx = 0;
	memset(debug_rx_len, 0, sizeof(debug_rx_len));
}

static uint32_t rnd_u32(uint32_t *state)
{
	uint32_t x = *state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	*state = x;

	return x;
}

static uint32_t payload_seed(uint8_t seq, uint8_t len)
{
	return ((((uint32_t)seq << 8) | len) * 2654435761U) | 1U;
}

static uint8_t payload_next(uint32_t *seed)
{
	return (uint8_t)(rnd_u32(seed) >> 24);
}

/* ---------------------------------------------------------------------------------------------
 * Receiver
 */

static void rx_fail(enum rx_err code, uint32_t got, uint32_t exp)
{
	if (!rx.failed) {
		rx.err.code = code;
		rx.err.got = got;
		rx.err.exp = exp;
		rx.err.pkt_seq = rx.seq;
		rx.err.pos = (rx.state == P_PAYLOAD) ? rx.idx : rx.hdr_idx;
		rx.err.total_bytes = rx.total_bytes;
		rx.failed = true;
	}

	rx.state = P_HUNT;
	rx.hunt_cnt = 0;
	k_sem_give(&wake);
}

static void rx_end_received(uint8_t status)
{
	if (status != 0) {
		rx.peer_failed = true;
	}
	rx.ends++;
	k_sem_give(&wake);
}

static void rx_parse_byte(uint8_t b)
{
	rx.total_bytes++;

	switch (rx.state) {
	case P_HDR:
		if (rx.hdr_idx == 0 && b != PKT_MAGIC) {
			rx_fail(RX_ERR_MAGIC, b, PKT_MAGIC);
			return;
		}
		rx.hdr[rx.hdr_idx++] = b;
		if (rx.hdr_idx < PKT_HDR_LEN) {
			return;
		}

		rx.type = rx.hdr[1];
		rx.seq = rx.hdr[2];
		rx.len = rx.hdr[3];

		if (rx.type != PKT_TYPE_DATA && rx.type != PKT_TYPE_END) {
			rx_fail(RX_ERR_TYPE, rx.type, PKT_TYPE_DATA);
			return;
		}
		if (rx.seq != rx.exp_seq) {
			rx_fail(RX_ERR_SEQ, rx.seq, rx.exp_seq);
			return;
		}
		if (rx.type == PKT_TYPE_DATA) {
			if (rx.len < PKT_MIN_PAYLOAD || rx.len > PKT_MAX_PAYLOAD) {
				rx_fail(RX_ERR_LEN, rx.len, PKT_MAX_PAYLOAD);
				return;
			}
		} else if (rx.len != PKT_END_PAYLOAD_LEN) {
			rx_fail(RX_ERR_LEN, rx.len, PKT_END_PAYLOAD_LEN);
			return;
		}

		rx.exp_seq++;
		rx.idx = 0;
		rx.seed = payload_seed(rx.seq, rx.len);
		rx.state = P_PAYLOAD;
		break;

	case P_PAYLOAD:
		if (rx.type == PKT_TYPE_DATA) {
			uint8_t exp = payload_next(&rx.seed);

			if (b != exp) {
				rx_fail(RX_ERR_PAYLOAD, b, exp);
				return;
			}
		} else if (rx.idx > 0 && b != end_tail[rx.idx - 1]) {
			rx_fail(RX_ERR_END, b, end_tail[rx.idx - 1]);
			return;
		} else if (rx.idx == 0) {
			/* Status byte is stored in the header buffer which is not needed now. */
			rx.hdr[0] = b;
		}

		rx.idx++;
		if (rx.idx < rx.len) {
			return;
		}

		if (rx.type == PKT_TYPE_DATA) {
			rx.pkts++;
			rx.bytes += rx.len;
		} else {
			rx_end_received(rx.hdr[0]);
		}
		rx.hdr_idx = 0;
		rx.state = P_HDR;
		break;

	case P_HUNT:
		/* Stream is broken. Look for the END packet to find out when the other core is
		 * done. It is the last thing it sends in a test case.
		 */
		memmove(&rx.hunt[0], &rx.hunt[1], HUNT_LEN - 1);
		rx.hunt[HUNT_LEN - 1] = b;
		if (rx.hunt_cnt < HUNT_LEN) {
			rx.hunt_cnt++;
		}
		if (rx.hunt_cnt == HUNT_LEN && rx.hunt[0] == PKT_MAGIC &&
		    rx.hunt[1] == PKT_TYPE_END && rx.hunt[3] == PKT_END_PAYLOAD_LEN &&
		    memcmp(&rx.hunt[5], end_tail, sizeof(end_tail)) == 0) {
			rx.exp_seq = rx.hunt[2] + 1;
			rx.hdr_idx = 0;
			rx.state = P_HDR;
			rx_end_received(rx.hunt[4]);
		}
		break;
	}
}

static void rx_parse(const uint8_t *data, size_t len)
{
	/* Keep the last received chunks as they are when an error is detected. They are printed
	 * later from the thread context.
	 */
	if (!rx.failed) {
		debug_rx(data, len, rx.seq);
	}
	for (size_t i = 0; i < len; i++) {
		rx_parse_byte(data[i]);
	}
}

/* Number of bytes that are needed to complete the current part of the packet. */
static size_t rx_bytes_needed(void)
{
	switch (rx.state) {
	case P_HDR:
		return PKT_HDR_LEN - rx.hdr_idx;
	case P_PAYLOAD:
		return rx.len - rx.idx;
	default:
		return 1;
	}
}

static int rx_enable(void)
{
	size_t len;

	switch (rx.mode) {
	case RX_DOUBLE_BUF:
		len = RX_BUF_SIZE;
		rx.next_buf = 1;
		break;
	case RX_REENABLE:
		len = RX_REENABLE_BUF_SIZE;
		break;
	case RX_PER_STAGE:
	default:
		len = rx_bytes_needed();
		break;
	}

	return uart_rx_enable(dut, rx_bufs[0], len, RX_TIMEOUT_US);
}

/* ---------------------------------------------------------------------------------------------
 * Transmitter
 */

static size_t tx_build_data(void)
{
	uint8_t len = PKT_MIN_PAYLOAD + rnd_u32(&tx.rnd) % (PKT_MAX_PAYLOAD - PKT_MIN_PAYLOAD + 1);
	uint32_t seed = payload_seed(tx.seq, len);

	tx.buf[0] = PKT_MAGIC;
	tx.buf[1] = PKT_TYPE_DATA;
	tx.buf[2] = tx.seq++;
	tx.buf[3] = len;
	for (int i = 0; i < len; i++) {
		tx.buf[PKT_HDR_LEN + i] = payload_next(&seed);
	}
	tx.last_payload_len = len;

	return PKT_HDR_LEN + len;
}

static size_t tx_build_end(void)
{
	tx.buf[0] = PKT_MAGIC;
	tx.buf[1] = PKT_TYPE_END;
	tx.buf[2] = tx.seq++;
	tx.buf[3] = PKT_END_PAYLOAD_LEN;
	tx.buf[4] = (rx.failed || rx.enable_err != 0) ? 1 : 0;
	memcpy(&tx.buf[5], end_tail, sizeof(end_tail));
	tx.last_payload_len = 0;

	return PKT_HDR_LEN + PKT_END_PAYLOAD_LEN;
}

static void tx_send_next(void)
{
	bool end = ((int32_t)(k_uptime_get_32() - tx.deadline) >= 0) || rx.failed ||
		   rx.peer_failed || (rx.enable_err != 0);
	size_t len;
	int err;

	if (end) {
		len = tx_build_end();
		tx.end_sent = true;
	} else {
		len = tx_build_data();
	}

	err = uart_tx(dut, tx.buf, len, SYS_FOREVER_US);
	if (err != 0) {
		tx.err = err;
		k_sem_give(&wake);
	}
}

static void tx_gap_expired(struct k_timer *timer)
{
	tx_send_next();
}

static K_TIMER_DEFINE(tx_gap_timer, tx_gap_expired, NULL);

static void tx_done(void)
{
	if (tx.end_sent) {
		tx.done = true;
		k_sem_give(&wake);
		return;
	}

	tx.pkts++;
	tx.bytes += tx.last_payload_len;

	if (tx.mode == TX_RANDOM_GAPS) {
		uint32_t gap_us = rnd_u32(&tx.rnd) % TX_MAX_GAP_US;

		if (gap_us > 0) {
			k_timer_start(&tx_gap_timer, K_USEC(gap_us), K_NO_WAIT);
			return;
		}
	}

	tx_send_next();
}

/* ---------------------------------------------------------------------------------------------
 * UART
 */

static void uart_callback(const struct device *dev, struct uart_event *evt, void *user_data)
{
	int err;

	switch (evt->type) {
	case UART_TX_DONE:
		tx_done();
		break;
	case UART_TX_ABORTED:
		tx.err = -ECANCELED;
		k_sem_give(&wake);
		break;
	case UART_RX_RDY:
		rx_parse(&evt->data.rx.buf[evt->data.rx.offset], evt->data.rx.len);
		break;
	case UART_RX_BUF_REQUEST:
		if (rx.mode == RX_DOUBLE_BUF && !rx.stop) {
			uint8_t *buf = rx_bufs[rx.next_buf++ % RX_BUF_CNT];

			err = uart_rx_buf_rsp(dev, buf, RX_BUF_SIZE);
			if (err != 0) {
				rx.enable_err = err;
				k_sem_give(&wake);
			}
		}
		break;
	case UART_RX_BUF_RELEASED:
		break;
	case UART_RX_STOPPED:
		rx_fail(RX_ERR_UART, evt->data.rx_stop.reason, 0);
		break;
	case UART_RX_DISABLED:
		if (rx.stop) {
			k_sem_give(&rx.disabled);
			break;
		}

		/* Reception was stopped by the driver (buffer full and no next buffer or
		 * an error), enable it again.
		 */
		err = rx_enable();
		if (err != 0) {
			rx.enable_err = err;
			k_sem_give(&wake);
		}
		break;
	default:
		break;
	}
}

static void print_error(void)
{
	if (rx.failed) {
		TC_PRINT("RX error: %s, got:0x%02x exp:0x%02x, packet seq:%u, position:%u, "
			 "stream offset:%u\n", rx_err_str[rx.err.code], rx.err.got, rx.err.exp,
			 rx.err.pkt_seq, rx.err.pos, rx.err.total_bytes);
		print_rx();
	}
	if (rx.peer_failed) {
		TC_PRINT("The other core reported an error\n");
	}
	if (tx.err != 0) {
		TC_PRINT("TX error: %d\n", tx.err);
	}
	if (rx.enable_err != 0) {
		TC_PRINT("RX enable error: %d\n", rx.enable_err);
	}
}

static const char *const tx_mode_str[] = {
	[TX_BACK_TO_BACK] = "back to back",
	[TX_RANDOM_GAPS] = "random gaps",
};

static const char *const rx_mode_str[] = {
	[RX_DOUBLE_BUF] = "continuous (double buffer)",
	[RX_REENABLE] = "single buffer re-enabled",
	[RX_PER_STAGE] = "re-enabled for each packet part",
};

static void run_test_case(enum tx_mode tx_mode, enum rx_mode rx_mode)
{
	/* Number of the END packets received in the previous test cases. */
	static uint32_t ends_consumed;
	const struct uart_config cfg = {
		.baudrate = BAUDRATE,
		.parity = UART_CFG_PARITY_NONE,
		.stop_bits = UART_CFG_STOP_BITS_1,
		.data_bits = UART_CFG_DATA_BITS_8,
		.flow_ctrl = UART_CFG_FLOW_CTRL_RTS_CTS,
	};
	uint32_t start;
	uint32_t limit;
	bool timeout = false;
	int err;

	zassert_false(link_broken || rx.failed || rx.peer_failed,
		      "Link is in an undefined state because of the previous failure");

	TC_PRINT("TX: %s, RX: %s, duration:%d ms\n", tx_mode_str[tx_mode], rx_mode_str[rx_mode],
		 TEST_DURATION_MS);

	err = uart_configure(dut, &cfg);
	zassert_equal(err, 0, "Unexpected err:%d", err);

	k_sem_reset(&wake);
	k_sem_reset(&rx.disabled);

	tx.mode = tx_mode;
	tx.pkts = 0;
	tx.bytes = 0;
	tx.err = 0;
	tx.end_sent = false;
	tx.done = false;

	rx.mode = rx_mode;
	rx.pkts = 0;
	rx.bytes = 0;
	rx.stop = false;
	rx.enable_err = 0;

	start = k_uptime_get_32();
	limit = start + TEST_DURATION_MS + PEER_TIMEOUT_MS;
	tx.deadline = start + TEST_DURATION_MS;

	err = rx_enable();
	zassert_equal(err, 0, "Unexpected err:%d", err);

	/* Start transmission, further packets are sent from the callbacks. */
	tx_send_next();

	while (true) {
		uint32_t now = k_uptime_get_32();

		if (tx.done && rx.ends != ends_consumed) {
			break;
		}
		if (tx.err != 0 || rx.enable_err != 0) {
			break;
		}
		if ((int32_t)(now - limit) >= 0) {
			timeout = true;
			break;
		}

		if (k_sem_take(&wake, K_MSEC(1000)) != 0) {
			TC_PRINT("  %u s: TX %u pkts, RX %u pkts\n", (now - start) / 1000, tx.pkts,
				 rx.pkts);
		}
	}

	if (rx.ends != ends_consumed) {
		ends_consumed++;
	}

	if (timeout || tx.err != 0 || rx.enable_err != 0) {
		/* Transfer is in progress, the link cannot be used any more. */
		link_broken = true;
		k_timer_stop(&tx_gap_timer);
		(void)uart_tx_abort(dut);
	}

	/* Other core is done (or it is not going to be) so stop the reception. Data that is
	 * already received is reported before the reception is disabled.
	 */
	rx.stop = true;
	barrier_dmem_fence_full();
	for (int i = 0; i < 10; i++) {
		(void)uart_rx_disable(dut);
		if (k_sem_take(&rx.disabled, K_MSEC(50)) == 0) {
			break;
		}
	}
	k_msleep(1);

	TC_PRINT("Done in %u ms. TX: %u packets, %u bytes. RX: %u packets, %u bytes\n",
		 k_uptime_get_32() - start, tx.pkts, tx.bytes, rx.pkts, rx.bytes);

	if (timeout) {
		TC_PRINT("Timeout waiting for the other core, tx done:%d\n", tx.done);
	}
	print_error();

	zassert_false(timeout, "Timeout waiting for the other core to finish the test case");
	zassert_equal(tx.err, 0, "TX error");
	zassert_equal(rx.enable_err, 0, "RX enable error");
	zassert_false(rx.failed, "Received data validation failed");
	zassert_false(rx.peer_failed, "The other core detected an error");
	zassert_true(tx.pkts > 0, "No packet sent");
	zassert_true(rx.pkts > 0, "No packet received");
}

ZTEST(uart_dual_core, test_1_continuous_rx)
{
	run_test_case(TX_BACK_TO_BACK, RX_DOUBLE_BUF);
}

ZTEST(uart_dual_core, test_2_continuous_rx_tx_gaps)
{
	run_test_case(TX_RANDOM_GAPS, RX_DOUBLE_BUF);
}

ZTEST(uart_dual_core, test_3_rx_reenable)
{
	run_test_case(TX_BACK_TO_BACK, RX_REENABLE);
}

ZTEST(uart_dual_core, test_4_rx_per_stage)
{
	run_test_case(TX_BACK_TO_BACK, RX_PER_STAGE);
}

ZTEST(uart_dual_core, test_5_rx_per_stage_tx_gaps)
{
	run_test_case(TX_RANDOM_GAPS, RX_PER_STAGE);
}

static void *setup(void)
{
	int err;

	zassert_true(device_is_ready(dut), "UART device not ready");

	k_sem_init(&rx.disabled, 0, 1);
	tx.rnd = (k_cycle_get_32() ^ 0x9E3779B9U) | 1U;
	rx.state = P_HDR;

	TC_PRINT("UART instance: %s\n", dut->name);

	err = uart_callback_set(dut, uart_callback, NULL);
	zassert_equal(err, 0, "Unexpected err:%d", err);

	return NULL;
}

ZTEST_SUITE(uart_dual_core, NULL, setup, NULL, NULL, NULL);
