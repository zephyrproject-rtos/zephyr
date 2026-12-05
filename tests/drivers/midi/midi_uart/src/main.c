/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file main.c
 * @brief Unit tests for the interrupt-driven MIDI 1.0 UART driver.
 *
 * Uses Zephyr's ``zephyr,uart-emul`` driver with two independent
 * ``zephyr,midi-uart`` devicetree instances to verify multi-instance isolation,
 * callback context forwarding, TX running status, System Real-Time preemption,
 * atomic ``-ENOBUFS`` backpressure, separated overrun counters, optional
 * internal RX thread mode, SysEx7 transport, and API error paths.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-05
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/audio/midi.h>
#include <zephyr/audio/midi1_ump.h>
#include <zephyr/device.h>
#include <zephyr/drivers/midi.h>
#include <zephyr/drivers/serial/uart_emul.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define TEST_RX_MAX_PACKETS   16U
#define TEST_WAIT_WORKQ_MS    20
#define TEST_NOTE_MIDDLE_C    60U
#define TEST_VELOCITY_DEFAULT 100U
#define TEST_UMP_MT_MASK      GENMASK(31, 28)
#define TEST_UMP_STATUS_MASK  GENMASK(23, 16)
#define TEST_UMP_CMD_MASK     GENMASK(23, 20)
#define TEST_INVALID_RT       0xF9U
#define TEST_INVALID_CV_CMD   0x05U
#define TEST_GAP_QUEUE_FILL   CONFIG_MIDI_UART_RX_QUEUE_SIZE
#define TEST_GAP_RESUME_DATA  0x3EU

struct rx_capture {
	const struct device *last_dev;
	struct midi_ump packets[TEST_RX_MAX_PACKETS];
	uint32_t count;
};

static const struct device *const euart0 = DEVICE_DT_GET(DT_NODELABEL(euart0));
static const struct device *const midi0 = DEVICE_DT_GET(DT_NODELABEL(midi0));
static const struct device *const euart1 = DEVICE_DT_GET(DT_NODELABEL(euart1));
static const struct device *const midi1 = DEVICE_DT_GET(DT_NODELABEL(midi1));

static void on_rx_packet(const struct device *dev, const struct midi_ump ump, void *user_data)
{
	struct rx_capture *cap = (struct rx_capture *)user_data;

	cap->last_dev = dev;
	if (cap->count < TEST_RX_MAX_PACKETS) {
		cap->packets[cap->count] = ump;
	}
	cap->count++;
}

static const struct midi_ops test_midi_ops = {
	.rx_packet_cb = on_rx_packet,
};

static void drain_rx_queue(const struct device *dev)
{
	if (IS_ENABLED(CONFIG_MIDI_UART_RX_THREAD)) {
		k_msleep(TEST_WAIT_WORKQ_MS);
		return;
	}

	while (midi_process(dev, K_NO_WAIT) == 0) {
		/* Drain until queue is empty. */
	}
}

ZTEST(midi_uart, test_rx_multi_instance_and_user_data)
{
	struct rx_capture cap0;
	struct rx_capture cap1;
	const uint8_t note_on_bytes[] = {0x90U, TEST_NOTE_MIDDLE_C, TEST_VELOCITY_DEFAULT};
	const uint8_t pc_bytes[] = {0xC3U, 0x2AU};

	memset(&cap0, 0, sizeof(cap0));
	memset(&cap1, 0, sizeof(cap1));

	zassert_true(device_is_ready(midi0));
	zassert_true(device_is_ready(midi1));

	zassert_equal(midi_set_ops(midi0, &test_midi_ops, &cap0), 0);
	zassert_equal(midi_set_ops(midi1, &test_midi_ops, &cap1), 0);

	zassert_equal(uart_emul_put_rx_data(euart0, note_on_bytes, sizeof(note_on_bytes)),
		      sizeof(note_on_bytes));
	zassert_equal(uart_emul_put_rx_data(euart1, pc_bytes, sizeof(pc_bytes)), sizeof(pc_bytes));
	k_msleep(TEST_WAIT_WORKQ_MS);

	drain_rx_queue(midi0);
	drain_rx_queue(midi1);

	zassert_equal(cap0.count, 1U);
	zassert_equal_ptr(cap0.last_dev, midi0);
	zassert_equal(UMP_GROUP(cap0.packets[0]), 0U);
	zassert_equal(UMP_MIDI_COMMAND(cap0.packets[0]), UMP_MIDI_NOTE_ON);
	zassert_equal(UMP_MIDI1_P1(cap0.packets[0]), TEST_NOTE_MIDDLE_C);

	zassert_equal(cap1.count, 1U);
	zassert_equal_ptr(cap1.last_dev, midi1);
	zassert_equal(UMP_GROUP(cap1.packets[0]), 2U);
	zassert_equal(UMP_MIDI_COMMAND(cap1.packets[0]), UMP_MIDI_PROGRAM_CHANGE);
	zassert_equal(UMP_MIDI_CHANNEL(cap1.packets[0]), 3U);
	zassert_equal(UMP_MIDI1_P1(cap1.packets[0]), 0x2AU);

	zassert_equal(midi_set_ops(midi0, NULL, NULL), 0);
	zassert_equal(midi_set_ops(midi1, NULL, NULL), 0);
}

ZTEST(midi_uart, test_tx_running_status_and_reset)
{
	uint8_t wire[64];
	uint32_t total = 0U;
	struct midi_ump note_on;

	note_on = UMP_MIDI1_CHANNEL_VOICE(0U, UMP_MIDI_NOTE_ON, 0U, TEST_NOTE_MIDDLE_C,
					  TEST_VELOCITY_DEFAULT);

	uart_emul_flush_tx_data(euart0);

	/*
	 * Send 16 identical Note Ons with CONFIG_MIDI_UART_TX_RUNNING_STATUS_REPEAT=15:
	 * 1st: 3 bytes, 2..15: 28 bytes, 16th: 3 bytes -> 34 bytes total.
	 */
	for (uint32_t i = 0U; i < 16U; i++) {
		zassert_equal(midi_send(midi0, note_on), 0);
		k_msleep(2);
	}

	k_msleep(TEST_WAIT_WORKQ_MS);
	total = uart_emul_get_tx_data(euart0, wire, sizeof(wire));

	zassert_equal(total, 34U);
	zassert_equal(wire[0], 0x90U);
	zassert_equal(wire[31], 0x90U);

	/* System Reset clears TX running status for the next Note On. */
	zassert_equal(midi_send(midi0, UMP_SYS_RT_COMMON(0U, UMP_SYS_RESET, 0U, 0U)), 0);
	k_msleep(TEST_WAIT_WORKQ_MS);
	zassert_equal(midi_send(midi0, UMP_MIDI1_CHANNEL_VOICE(0U, UMP_MIDI_NOTE_ON, 0U,
							       TEST_NOTE_MIDDLE_C, 80U)),
		      0);
	k_msleep(TEST_WAIT_WORKQ_MS);

	total = uart_emul_get_tx_data(euart0, wire, sizeof(wire));
	zassert_equal(total, 4U);
	zassert_equal(wire[0], UMP_SYS_RESET);
	zassert_equal(wire[1], 0x90U);
	zassert_equal(wire[2], TEST_NOTE_MIDDLE_C);
	zassert_equal(wire[3], 80U);
}

ZTEST(midi_uart, test_tx_backpressure_rt_preemption_and_stats)
{
	struct midi_stats stats;
	uint8_t drained[32];
	uint32_t n;
	int ret;

	uart_emul_flush_tx_data(euart1);
	zassert_equal(midi_reset_stats(midi1), 0);

	/*
	 * euart1 has tx-fifo-size = 4. Send two Note Ons (3 + 2 = 5 bytes) and
	 * let uart_emul fill its 4-byte FIFO, stalling further TX draining.
	 */
	struct midi_ump n1 = UMP_MIDI1_CHANNEL_VOICE(2U, UMP_MIDI_NOTE_ON, 0U, 60U, 100U);
	struct midi_ump n2 = UMP_MIDI1_CHANNEL_VOICE(2U, UMP_MIDI_NOTE_ON, 0U, 62U, 100U);

	zassert_equal(midi_send(midi1, n1), 0);
	zassert_equal(midi_send(midi1, n2), 0);
	k_msleep(TEST_WAIT_WORKQ_MS);

	/* Fill midi1's 16-byte tx_ringbuf until -ENOBUFS is returned. */
	ret = 0;
	for (uint32_t i = 0U; i < 16U; i++) {
		struct midi_ump ump =
			UMP_MIDI1_CHANNEL_VOICE(2U, UMP_MIDI_NOTE_ON, 0U, (uint8_t)(64U + i), 100U);

		ret = midi_send(midi1, ump);
		if (ret == -ENOBUFS) {
			break;
		}
		zassert_equal(ret, 0);
	}
	zassert_equal(ret, -ENOBUFS);

	/* Fill midi1's 4-byte tx_rt_ringbuf and trigger one RT overrun. */
	for (uint32_t i = 0U; i < CONFIG_MIDI_UART_TX_RT_BUF_SIZE; i++) {
		zassert_equal(midi_send(midi1, UMP_SYS_RT_COMMON(2U, UMP_SYS_TIMING_CLOCK, 0U, 0U)),
			      0);
	}
	zassert_equal(midi_send(midi1, UMP_SYS_RT_COMMON(2U, UMP_SYS_TIMING_CLOCK, 0U, 0U)),
		      -ENOBUFS);

	/* Verify separated TX and RT overrun counters. */
	zassert_equal(midi_get_stats(midi1, &stats), 0);
	zassert_equal(stats.tx_overruns, 1U);
	zassert_equal(stats.tx_rt_overruns, 1U);

	/* Drain the initial 4 bytes from euart1's FIFO, then resume TX IRQ. */
	n = uart_emul_get_tx_data(euart1, drained, sizeof(drained));
	zassert_equal(n, 4U);
	uart_irq_tx_enable(euart1);
	k_msleep(TEST_WAIT_WORKQ_MS);

	/*
	 * The next 4 bytes transmitted into euart1 must be the 4 high-priority
	 * 0xF8 Timing Clock bytes preempting the queued Note On bytes.
	 */
	n = uart_emul_get_tx_data(euart1, drained, sizeof(drained));
	zassert_equal(n, 4U);
	for (uint32_t i = 0U; i < 4U; i++) {
		zassert_equal(drained[i], UMP_SYS_TIMING_CLOCK);
	}

	/* Drain remaining normal TX bytes cleanly. */
	for (uint32_t round = 0U; round < 8U; round++) {
		uart_irq_tx_enable(euart1);
		k_msleep(5);
		(void)uart_emul_get_tx_data(euart1, drained, sizeof(drained));
	}

	/* Trigger RX queue overrun (CONFIG_MIDI_UART_RX_QUEUE_SIZE=16). */
	uint8_t burst[24];
	size_t expected_rx_overruns = sizeof(burst) - CONFIG_MIDI_UART_RX_QUEUE_SIZE;

	if (IS_ENABLED(CONFIG_MIDI_UART_RX_THREAD)) {
		/*
		 * A thread blocked in k_msgq_get() receives the first byte
		 * directly from k_msgq_put() before the queue slots fill.
		 */
		expected_rx_overruns--;
	}

	memset(burst, UMP_SYS_TIMING_CLOCK, sizeof(burst));
	zassert_equal(uart_emul_put_rx_data(euart1, burst, sizeof(burst)), sizeof(burst));
	k_msleep(TEST_WAIT_WORKQ_MS);

	zassert_equal(midi_get_stats(midi1, &stats), 0);
	zassert_equal(stats.rx_overruns, expected_rx_overruns);

	/* Reset statistics clears all counters. */
	zassert_equal(midi_reset_stats(midi1), 0);
	zassert_equal(midi_get_stats(midi1, &stats), 0);
	zassert_equal(stats.rx_overruns, 0U);
	zassert_equal(stats.tx_overruns, 0U);
	zassert_equal(stats.tx_rt_overruns, 0U);

	drain_rx_queue(midi1);
}

ZTEST(midi_uart, test_api_error_paths_sysex_and_ops_clear)
{
	struct rx_capture cap;
	struct midi_stats stats;
	uint8_t wire[16];
	uint8_t unpacked[UMP_SYSEX7_MAX_BYTES];
	const uint8_t sysex_payload[6] = {0x7EU, 0x7FU, 0x06U, 0x01U, 0x02U, 0x03U};
	const uint8_t note_on_bytes[] = {0x90U, TEST_NOTE_MIDDLE_C, TEST_VELOCITY_DEFAULT};
	struct midi_ump midi2_ump = {
		.data = {(uint32_t)FIELD_PREP(TEST_UMP_MT_MASK, UMP_MT_MIDI2_CHANNEL_VOICE), 0U, 0U,
			 0U},
	};
	struct midi_ump bad_rt = {
		.data = {(uint32_t)(FIELD_PREP(TEST_UMP_MT_MASK, UMP_MT_SYS_RT_COMMON) |
				    FIELD_PREP(TEST_UMP_STATUS_MASK, TEST_INVALID_RT)),
			 0U, 0U, 0U},
	};
	struct midi_ump bad_cv = {
		.data = {(uint32_t)(FIELD_PREP(TEST_UMP_MT_MASK, UMP_MT_MIDI1_CHANNEL_VOICE) |
				    FIELD_PREP(TEST_UMP_CMD_MASK, TEST_INVALID_CV_CMD)),
			 0U, 0U, 0U},
	};
	struct midi_ump sysex_ump;
	uint32_t tx_len;

	memset(&cap, 0, sizeof(cap));
	uart_emul_flush_tx_data(euart0);

	/* NULL device and NULL output pointer checks. */
	zassert_equal(midi_set_ops(NULL, &test_midi_ops, &cap), -EINVAL);
	zassert_equal(midi_send(NULL, midi2_ump), -EINVAL);
	zassert_equal(midi_process(NULL, K_NO_WAIT), -EINVAL);
	zassert_equal(midi_get_stats(NULL, &stats), -EINVAL);
	zassert_equal(midi_get_stats(midi0, NULL), -EINVAL);
	zassert_equal(midi_reset_stats(NULL), -EINVAL);

	/* Unsupported MT and malformed UMP packets return errors with no TX bytes. */
	zassert_equal(midi_send(midi0, midi2_ump), -ENOTSUP);
	zassert_equal(midi_send(midi0, bad_rt), -EINVAL);
	zassert_equal(midi_send(midi0, bad_cv), -EINVAL);
	k_msleep(TEST_WAIT_WORKQ_MS);
	zassert_equal(uart_emul_get_tx_data(euart0, wire, sizeof(wire)), 0U);

	/* SysEx7 COMPLETE(6) round-trip: TX to wire bytes, then feed back into RX. */
	sysex_ump = midi1_ump_sysex7_pack(0U, UMP_SYSEX7_COMPLETE, sizeof(sysex_payload),
					  sysex_payload);
	zassert_equal(midi_set_ops(midi0, &test_midi_ops, &cap), 0);
	zassert_equal(midi_send(midi0, sysex_ump), 0);
	k_msleep(TEST_WAIT_WORKQ_MS);

	tx_len = uart_emul_get_tx_data(euart0, wire, sizeof(wire));
	zassert_equal(tx_len, 8U);
	zassert_equal(wire[0], MIDI1_SYSEX_START);
	zassert_equal(wire[7], MIDI1_SYSEX_END);

	zassert_equal(uart_emul_put_rx_data(euart0, wire, tx_len), tx_len);
	k_msleep(TEST_WAIT_WORKQ_MS);
	drain_rx_queue(midi0);

	zassert_equal(cap.count, 1U);
	zassert_equal(UMP_MT(cap.packets[0]), UMP_MT_DATA_64);
	zassert_equal(UMP_SYSEX7_STATUS(cap.packets[0]), UMP_SYSEX7_COMPLETE);
	zassert_equal(midi1_ump_sysex7_unpack(cap.packets[0], unpacked, sizeof(unpacked)), 6);
	zassert_mem_equal(unpacked, sysex_payload, sizeof(sysex_payload));

	/* Clearing ops suppresses further callback delivery. */
	zassert_equal(midi_set_ops(midi0, NULL, NULL), 0);
	zassert_equal(uart_emul_put_rx_data(euart0, note_on_bytes, sizeof(note_on_bytes)),
		      sizeof(note_on_bytes));
	k_msleep(TEST_WAIT_WORKQ_MS);
	drain_rx_queue(midi0);
	zassert_equal(cap.count, 1U);
}

ZTEST(midi_uart, test_process_unavailable_with_rx_thread)
{
	int ret;

	ret = midi_process(midi0, K_NO_WAIT);

	if (IS_ENABLED(CONFIG_MIDI_UART_RX_THREAD)) {
		zassert_equal(ret, -ENOSYS);
	} else {
		zassert_not_equal(ret, -ENOSYS);
	}
}

ZTEST(midi_uart, test_rx_gap_resets_parser)
{
	struct rx_capture cap;
	uint8_t burst[TEST_GAP_QUEUE_FILL + 1U];
	const uint8_t resume_byte = TEST_GAP_RESUME_DATA;
	struct midi_stats stats;

	if (IS_ENABLED(CONFIG_MIDI_UART_RX_THREAD)) {
		ztest_test_skip();
		return;
	}

	memset(&cap, 0, sizeof(cap));
	drain_rx_queue(midi0);
	zassert_equal(midi_reset_stats(midi0), 0);
	zassert_equal(midi_set_ops(midi0, &test_midi_ops, &cap), 0);

	/*
	 * Fill the 16 entry RX queue with Timing Clock bytes followed by the
	 * status byte and first data byte of a Note On. The velocity byte is
	 * the 17th byte and is dropped by the ISR.
	 */
	memset(burst, UMP_SYS_TIMING_CLOCK, TEST_GAP_QUEUE_FILL);
	burst[TEST_GAP_QUEUE_FILL - 2U] = 0x90U;
	burst[TEST_GAP_QUEUE_FILL - 1U] = TEST_NOTE_MIDDLE_C;
	burst[TEST_GAP_QUEUE_FILL] = TEST_VELOCITY_DEFAULT;
	zassert_equal(uart_emul_put_rx_data(euart0, burst, TEST_GAP_QUEUE_FILL + 1U),
		      TEST_GAP_QUEUE_FILL + 1U);
	k_msleep(TEST_WAIT_WORKQ_MS);

	zassert_equal(midi_get_stats(midi0, &stats), 0);
	zassert_equal(stats.rx_overruns, 1U);

	/* Free one slot, then deliver a byte that follows the gap. */
	zassert_equal(midi_process(midi0, K_NO_WAIT), 0);
	zassert_equal(uart_emul_put_rx_data(euart0, &resume_byte, 1U), 1U);
	k_msleep(TEST_WAIT_WORKQ_MS);
	drain_rx_queue(midi0);

	/*
	 * Without gap handling the parser would pair the Note On status and
	 * note number with the byte received after the gap and emit a corrupt
	 * packet. Only the Timing Clock packets are expected.
	 */
	zassert_equal(cap.count, TEST_GAP_QUEUE_FILL - 2U);
	for (uint32_t i = 0U; i < cap.count; i++) {
		zassert_equal(UMP_MT(cap.packets[i]), UMP_MT_SYS_RT_COMMON);
	}

	zassert_equal(midi_set_ops(midi0, NULL, NULL), 0);
	zassert_equal(midi_reset_stats(midi0), 0);
}

ZTEST_SUITE(midi_uart, NULL, NULL, NULL, NULL, NULL);
