/*
 * Copyright (c) 2022 Trackunit Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*************************************************************************************************/
/*                                        Dependencies                                           */
/*************************************************************************************************/
#include <zephyr/ztest.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ppp.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/ring_buffer.h>
#include <string.h>

#include <zephyr/modem/ppp.h>
#include <modem_backend_mock.h>
#include <modem_workqueue.h>

#define TEST_MODEM_PPP_BUF_SIZE		     (16)
#define TEST_MODEM_PPP_TX_PKT_BUF_SIZE	     (5)
#define TEST_MODEM_PPP_MOCK_PIPE_RX_BUF_SIZE (4096)
#define TEST_MODEM_PPP_MOCK_PIPE_TX_BUF_SIZE (4096)

#define TEST_MODEM_PPP_IP_FRAME_SEND_MULT_N	(5)
#define TEST_MODEM_PPP_IP_FRAME_SEND_LARGE_N	(2048)
#define TEST_MODEM_PPP_IP_FRAME_RECEIVE_LARGE_N (2048)

/* Number of FCS bytes the receiver strips from the tail of a frame */
#define TEST_MODEM_PPP_FCS_SIZE			(2)
/* Frame sizes used by the bulk-write (span) receive regression tests */
#define TEST_MODEM_PPP_IP_FRAME_RECEIVE_CLEAN_N	 (2048)
#define TEST_MODEM_PPP_IP_FRAME_RECEIVE_ESCAPE_N (600)
/* Frame size used by the receive work drain regression test */
#define TEST_MODEM_PPP_IP_FRAME_RECEIVE_DRAIN_N  (600)

/*************************************************************************************************/
/*                                          Mock pipe                                            */
/*************************************************************************************************/
static struct modem_backend_mock mock;
static uint8_t mock_rx_buf[TEST_MODEM_PPP_MOCK_PIPE_RX_BUF_SIZE];
static uint8_t mock_tx_buf[TEST_MODEM_PPP_MOCK_PIPE_TX_BUF_SIZE];
static struct modem_pipe *mock_pipe;

/*************************************************************************************************/
/*                                         PPP frames                                            */
/*************************************************************************************************/
static uint8_t ppp_frame_wrapped[] = {0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21, 0x7D, 0x21, 0x7D,
				      0x21, 0x7D, 0x20, 0x7D, 0x24, 0xD1, 0xB5, 0x7E};

static uint8_t ppp_frame_unwrapped[] = {0xC0, 0x21, 0x01, 0x01, 0x00, 0x04};

/*
 * Same frame as ppp_frame_wrapped but with the Address (0xFF) and Control
 * (0x03) fields omitted (ACFC). The receiver must start the frame on the first
 * non-0xFF byte and deliver the same payload. The LCP protocol (0xC0 0x21) is
 * used because its first octet is not an HDLC-escaped value. The FCS covers
 * only the fields present, so it differs from the uncompressed frame.
 */
static uint8_t ppp_frame_wrapped_acfc[] = {0x7E, 0xC0, 0x21, 0x7D, 0x21, 0x7D, 0x21,
					   0x7D, 0x20, 0x7D, 0x24, 0x6A, 0x9B, 0x7E};

/* Same frame as ppp_frame_wrapped with a corrupted FCS */
static uint8_t ppp_frame_wrapped_bad_fcs[] = {0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21,
					      0x7D, 0x21, 0x7D, 0x21, 0x7D, 0x20,
					      0x7D, 0x24, 0xD1, 0xB6, 0x7E};

/*
 * Frames aborted with 7D 7E, mid-body and after the escaped Control field.
 * The 7E of each abort sequence opens the next frame.
 */
static uint8_t ppp_frame_aborted[] = {0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21, 0x7D, 0x21, 0x7D,
				      0x7E, 0xFF, 0x7D, 0x7E};

/* Frames with a valid FCS but no Protocol field, with and without ACFC */
static uint8_t ppp_frame_empty[] = {0x7E, 0xFF, 0x7D, 0x23, 0x7D, 0x3C, 0xC2, 0x7E};
static uint8_t ppp_frame_empty_acfc[] = {0x7E, 0x7D, 0x20, 0x7D, 0x20, 0x7E};

/* Custom ACCM (Only 0-15 need to be escaped) */
static uint32_t accm_custom1 = 0x0000ffff;
static uint8_t ppp_frame_wrapped_accm1[] = {0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21, 0x16, 0x7D,
					    0x21, 0x7D, 0x20, 0x7D, 0x24, 0x51, 0x21, 0x7E};

/* Custom ACCM (Only 16-31 need to be escaped) */
static uint32_t accm_custom2 = 0xffff0000;
static uint8_t ppp_frame_wrapped_accm2[] = {0x7E, 0xFF, 0x7D, 0x23, 0xC0, 0x21, 0x7D, 0x36,
					    0x01, 0x00, 0x04, 0x51, 0x21, 0x7E};

static uint8_t ppp_frame_unwrapped_accm[] = {0xC0, 0x21, 0x16, 0x01, 0x00, 0x04};

static uint8_t ip_frame_wrapped[] = {
	0x7E, 0xFF, 0x7D, 0x23, 0x7D, 0x20, 0x21, 0x45, 0x7D, 0x20, 0x7D, 0x20, 0x29, 0x87, 0x6E,
	0x40, 0x7D, 0x20, 0xE8, 0x7D, 0x31, 0xC1, 0xE9, 0x7D, 0x23, 0xFB, 0x7D, 0x25, 0x20, 0x7D,
	0x2A, 0x2B, 0x36, 0x26, 0x25, 0x7D, 0x32, 0x8C, 0x3E, 0x7D, 0x20, 0x7D, 0x35, 0xBD, 0xF3,
	0x2D, 0x7D, 0x20, 0x7D, 0x2B, 0x7D, 0x20, 0x7D, 0x27, 0x7D, 0x20, 0x7D, 0x24, 0x7D, 0x20,
	0x7D, 0x24, 0x7D, 0x2A, 0x7D, 0x20, 0x7D, 0x2A, 0x7D, 0x20, 0xD4, 0x31, 0x7E};

static uint8_t ip_frame_unwrapped[] = {
	0x45, 0x00, 0x00, 0x29, 0x87, 0x6E, 0x40, 0x00, 0xE8, 0x11, 0xC1, 0xE9, 0x03, 0xFB,
	0x05, 0x20, 0x0A, 0x2B, 0x36, 0x26, 0x25, 0x12, 0x8C, 0x3E, 0x00, 0x15, 0xBD, 0xF3,
	0x2D, 0x00, 0x0B, 0x00, 0x07, 0x00, 0x04, 0x00, 0x04, 0x0A, 0x00, 0x0A, 0x00};

static uint8_t ip_frame_unwrapped_with_protocol[] = {
	0x00, 0x21, 0x45, 0x00, 0x00, 0x29, 0x87, 0x6E, 0x40, 0x00, 0xE8, 0x11, 0xC1, 0xE9, 0x03,
	0xFB, 0x05, 0x20, 0x0A, 0x2B, 0x36, 0x26, 0x25, 0x12, 0x8C, 0x3E, 0x00, 0x15, 0xBD, 0xF3,
	0x2D, 0x00, 0x0B, 0x00, 0x07, 0x00, 0x04, 0x00, 0x04, 0x0A, 0x00, 0x0A, 0x00};

/*
 * Same IP frame as ip_frame_wrapped but with the FF 03 Address/Control header
 * omitted (ACFC). The 2-octet IP protocol 0x0021 keeps its high octet 0x00,
 * which HDLC escapes to 0x7D 0x20, so the receiver must unescape the first
 * protocol octet when it starts the frame.
 */
static uint8_t ip_frame_wrapped_acfc[] = {
	0x7E, 0x7D, 0x20, 0x21, 0x45, 0x7D, 0x20, 0x7D, 0x20, 0x29, 0x87, 0x6E, 0x40, 0x7D,
	0x20, 0xE8, 0x7D, 0x31, 0xC1, 0xE9, 0x7D, 0x23, 0xFB, 0x7D, 0x25, 0x20, 0x7D, 0x2A,
	0x2B, 0x36, 0x26, 0x25, 0x7D, 0x32, 0x8C, 0x3E, 0x7D, 0x20, 0x7D, 0x35, 0xBD, 0xF3,
	0x2D, 0x7D, 0x20, 0x7D, 0x2B, 0x7D, 0x20, 0x7D, 0x27, 0x7D, 0x20, 0x7D, 0x24, 0x7D,
	0x20, 0x7D, 0x24, 0x7D, 0x2A, 0x7D, 0x20, 0x7D, 0x2A, 0x7D, 0x20, 0x73, 0x4B, 0x7E};

/*
 * Same IP frame with both ACFC and PFC applied, as the Neoway N717 sends
 * IP data once ACFC is negotiated: no FF 03 header and the protocol
 * compressed to the single octet 0x21.
 */
static uint8_t ip_frame_wrapped_pfc_acfc[] = {
	0x7E, 0x21, 0x45, 0x7D, 0x20, 0x7D, 0x20, 0x29, 0x87, 0x6E, 0x40, 0x7D, 0x20, 0xE8,
	0x7D, 0x31, 0xC1, 0xE9, 0x7D, 0x23, 0xFB, 0x7D, 0x25, 0x20, 0x7D, 0x2A, 0x2B, 0x36,
	0x26, 0x25, 0x7D, 0x32, 0x8C, 0x3E, 0x7D, 0x20, 0x7D, 0x35, 0xBD, 0xF3, 0x2D, 0x7D,
	0x20, 0x7D, 0x2B, 0x7D, 0x20, 0x7D, 0x27, 0x7D, 0x20, 0x7D, 0x24, 0x7D, 0x20, 0x7D,
	0x24, 0x7D, 0x2A, 0x7D, 0x20, 0x7D, 0x2A, 0x7D, 0x20, 0xF0, 0x7F, 0x7E};

static uint8_t corrupt_start_end_ppp_frame_wrapped[] = {0x2A, 0x46, 0x7E, 0x7E, 0xFF, 0x7D, 0x23,
							0xC0, 0x21, 0x7D, 0x21, 0x7D, 0x21, 0x7D,
							0x20, 0x7D, 0x24, 0xD1, 0xB5, 0x7E};

/*************************************************************************************************/
/*                                          Buffers                                              */
/*************************************************************************************************/
static struct net_pkt *received_packets[12];
static size_t received_packets_len;
static uint8_t buffer[4096];
static uint8_t unwrapped_buffer[4096];
static uint8_t wrapped_buffer[4096];

/*************************************************************************************************/
/*                                  Mock network interface                                       */
/*************************************************************************************************/
static K_SEM_DEFINE(rx_pkt_sem, 0, K_SEM_MAX_LIMIT);

static enum net_verdict test_net_l2_recv(struct net_if *iface, struct net_pkt *pkt)
{
	/* Validate buffer not overflowing */
	zassert_true(received_packets_len < ARRAY_SIZE(received_packets),
		     "Mock network interface receive buffer limit reached");

	/* Store pointer to received packet */
	received_packets[received_packets_len] = pkt;
	received_packets_len++;
	k_sem_give(&rx_pkt_sem);
	return NET_OK;
}

/* This emulates the layer two API */
static struct net_l2 test_net_l2 = {
	.recv = test_net_l2_recv,
};
static struct ppp_context test_net_l2_data = {
	.phase = PPP_RUNNING,
	.lcp.peer_options.async_map = NET_PPP_DEFAULT_ASYNC_MAP,
};

/* This emulates the network interface device which will receive unwrapped network packets */
static struct net_if_dev test_net_if_dev = {
	.l2 = &test_net_l2,
	.l2_data = &test_net_l2_data,
	.link_addr.addr = {0x00, 0x00, 0x5E, 0x00, 0x53, 0x01},
	.link_addr.len = NET_ETH_ADDR_LEN,
	.link_addr.type = NET_LINK_DUMMY,
	.mtu = 1500,
	.oper_state = NET_IF_OPER_UP,
};

/* This emulates the network interface which contains the network interface device */
static struct net_if test_iface = {
	.if_dev = &test_net_if_dev,
};

/*************************************************************************************************/
/*                                         Modem PPP                                             */
/*************************************************************************************************/
/*
 * The following initialization happens automatically when MODEM_PPP_DEFINE is used. However,
 * since we are emulating the network interface, we can't use that macro, and have to initialize
 * it manually here.
 */
static uint8_t ppp_receive_buf[TEST_MODEM_PPP_BUF_SIZE];
static uint8_t ppp_transmit_buf[TEST_MODEM_PPP_BUF_SIZE];

static struct modem_ppp ppp = {
	.iface = &test_iface,
	.receive_buf = ppp_receive_buf,
	.transmit_buf = ppp_transmit_buf,
	.buf_size = TEST_MODEM_PPP_BUF_SIZE,
};

/*************************************************************************************************/
/*                                     Modem PPP net device                                      */
/*************************************************************************************************/
extern const struct ppp_driver_api modem_ppp_ppp_api;
static const struct device ppp_net_dev = {.data = &ppp};
static int test_net_send(struct net_pkt *pkt)
{
	return modem_ppp_ppp_api.send(&ppp_net_dev, pkt);
}

/*************************************************************************************************/
/*                                         Helpers                                               */
/*************************************************************************************************/
static uint8_t test_modem_ppp_prng_random(bool reset)
{
	static uint32_t prng_state = 1234;

	if (reset == true) {
		prng_state = 1234;
	}

	prng_state = (1103515245 * prng_state + 12345) % (1 << 31);
	return (uint8_t)(prng_state & 0xFF);
}

static size_t test_modem_ppp_fill_net_pkt(struct net_pkt *pkt, size_t size)
{
	test_modem_ppp_prng_random(true);

	for (size_t i = 0; i < size; i++) {
		if (net_pkt_write_u8(pkt, test_modem_ppp_prng_random(false)) < 0) {
			return i;
		}
	}

	return size;
}

static size_t test_modem_ppp_unwrap(uint8_t *unwrapped, const uint8_t *wrapped, size_t wrapped_size)
{
	size_t wrapped_pos = 4;
	size_t unwrapped_pos = 0;

	while (wrapped_pos < (wrapped_size - 1)) {
		/* Escape byte */
		if (wrapped[wrapped_pos] == 0x7D) {
			unwrapped[unwrapped_pos] = wrapped[wrapped_pos + 1] ^ 0x20;
			wrapped_pos += 2;
			unwrapped_pos += 1;
			continue;
		}

		/* Normal byte */
		unwrapped[unwrapped_pos] = wrapped[wrapped_pos];
		wrapped_pos += 1;
		unwrapped_pos += 1;
	}

	/* Remove FCS */
	unwrapped_pos -= 2;
	return unwrapped_pos;
}

static bool test_modem_ppp_validate_fill(const uint8_t *data, size_t size)
{
	test_modem_ppp_prng_random(true);

	for (size_t i = 0; i < size; i++) {
		if (data[i] != test_modem_ppp_prng_random(false)) {
			return false;
		}
	}

	return true;
}

/* Write the FCS over the FF 03 header and frame body into the last two bytes */
static void test_modem_ppp_set_fcs(uint8_t *frame, size_t size)
{
	static const uint8_t header[] = {0xFF, 0x03};
	uint16_t fcs;

	fcs = crc16_ccitt(0xFFFF, header, sizeof(header));
	fcs = crc16_ccitt(fcs, frame, size - 2) ^ 0xFFFF;

	frame[size - 2] = fcs;
	frame[size - 1] = fcs >> 8;
}

static void test_modem_ppp_generate_ppp_frame(uint8_t *frame, size_t size)
{
	test_modem_ppp_prng_random(true);

	frame[0] = 0x00;
	frame[1] = 0x21;

	for (size_t i = 2; i < (size - 2); i++) {
		frame[i] = test_modem_ppp_prng_random(false);
	}

	test_modem_ppp_set_fcs(frame, size);
}

/*
 * Generate a PPP frame whose body never contains a byte that HDLC has to escape
 * (< 0x20, 0x7D or 0x7E). The whole body therefore travels through the
 * bulk-write span path on receive, stressing the mid-span fragment allocation.
 * The last two bytes are the FCS and are stripped by the receiver.
 */
static void test_modem_ppp_generate_clean_ppp_frame(uint8_t *frame, size_t size)
{
	uint8_t byte = 0x20;

	frame[0] = 0x00;
	frame[1] = 0x21;

	for (size_t i = 2; i < (size - 2); i++) {
		if ((byte == 0x7D) || (byte == 0x7E)) {
			byte = 0x7F;
		}
		frame[i] = byte;
		byte = (byte == 0xFF) ? 0x20 : (byte + 1);
	}

	test_modem_ppp_set_fcs(frame, size);
}

/*
 * Generate a PPP frame with bytes that HDLC must escape sprinkled between short
 * runs of clean bytes, including consecutive escapes. On receive this keeps
 * switching between the span path and the per-byte path (spans of length 0/1
 * fall back to per-byte), which the bulk-write optimisation must leave intact.
 * The last two bytes are the FCS and are stripped by the receiver.
 */
static void test_modem_ppp_generate_escape_heavy_ppp_frame(uint8_t *frame, size_t size)
{
	frame[0] = 0x00;
	frame[1] = 0x21;

	for (size_t i = 2; i < (size - 2); i++) {
		switch (i % 8) {
		case 0:
			frame[i] = 0x7E; /* delimiter code, escaped to 7D 5E */
			break;
		case 1:
			frame[i] = 0x11; /* control char (< 0x20), escaped */
			break;
		default:
			frame[i] = (uint8_t)(0x40 + (i % 0x30)); /* clean run */
			break;
		}
	}

	test_modem_ppp_set_fcs(frame, size);
}

static size_t test_modem_ppp_wrap_ppp_frame(uint8_t *wrapped, const uint8_t *frame, size_t size)
{
	size_t wrapped_pos = 4;

	wrapped[0] = 0x7E;
	wrapped[1] = 0xFF;
	wrapped[2] = 0x7D;
	wrapped[3] = 0x23;

	for (size_t i = 0; i < size; i++) {
		if ((frame[i] == 0x7E) || (frame[i] == 0x7D) || (frame[i] < 0x20)) {
			wrapped[wrapped_pos] = 0x7D;
			wrapped[wrapped_pos + 1] = frame[i] ^ 0x20;
			wrapped_pos += 2;
			continue;
		}

		wrapped[wrapped_pos] = frame[i];
		wrapped_pos += 1;
	}

	wrapped[wrapped_pos] = 0x7E;
	wrapped_pos += 1;
	return wrapped_pos;
}

/*************************************************************************************************/
/*                                         Test setup                                            */
/*************************************************************************************************/
static void *test_modem_ppp_setup(void)
{
	k_mutex_init(&test_iface.lock);
	k_mutex_init(&test_iface.tx_lock);

	/*
	 * Manually run internal init function which would normally be performed by kernel as
	 * result of using the macro MODEM_PPP_DEFINE()
	 */
	zassert_true(modem_ppp_init_internal(&ppp_net_dev) == 0, "Failed to run internal init");
	net_if_flag_set(modem_ppp_get_iface(&ppp), NET_IF_UP);

	const struct modem_backend_mock_config mock_config = {
		.rx_buf = mock_rx_buf,
		.rx_buf_size = sizeof(mock_rx_buf),
		.tx_buf = mock_tx_buf,
		.tx_buf_size = sizeof(mock_tx_buf),
		.limit = 8,
	};

	mock_pipe = modem_backend_mock_init(&mock, &mock_config);
	zassert_true(modem_pipe_open(mock_pipe, K_SECONDS(10)) == 0, "Failed to open mock pipe");
	modem_ppp_attach(&ppp, mock_pipe);
	return NULL;
}

static void test_modem_ppp_before(void *f)
{
	/* Unreference packets */
	for (size_t i = 0; i < received_packets_len; i++) {
		net_pkt_unref(received_packets[i]);
	}

	/* Reset ACCM */
	test_net_l2_data.lcp.peer_options.async_map = 0xffffffff;

	/* Reset packets received buffer */
	received_packets_len = 0;
	k_sem_reset(&rx_pkt_sem);

	/* Reset mock pipe */
	modem_backend_mock_reset(&mock);

	/* Reset the attached pipe */
	modem_ppp_release(&ppp);
	modem_ppp_attach(&ppp, mock_pipe);
}

/*************************************************************************************************/
/*                                             Tests                                             */
/*************************************************************************************************/
static void put_and_validate_wrapped_frame(void)
{
	struct net_pkt *pkt;
	size_t pkt_len;

	/* Put wrapped frame */
	modem_backend_mock_put(&mock, ppp_frame_wrapped, sizeof(ppp_frame_wrapped));

	/* Wait for the frame to be processed and delivered */
	zassert_ok(k_sem_take(&rx_pkt_sem, K_SECONDS(1)), "Timeout waiting for received frame");

	/* Validate frame received on mock network interface */
	zassert_true(received_packets_len == 1, "Expected to receive one network packet");

	pkt = received_packets[0];
	pkt_len = net_pkt_get_len(pkt);

	/* Validate length of received frame */
	zassert_true(pkt_len == sizeof(ppp_frame_unwrapped), "Received net pkt data len incorrect");

	/* Validate data of received frame */
	net_pkt_cursor_init(pkt);
	net_pkt_read(pkt, buffer, pkt_len);

	zassert_true(memcmp(buffer, ppp_frame_unwrapped, pkt_len) == 0,
		     "Received net pkt data incorrect");
}

ZTEST(modem_ppp, test_ppp_frame_receive)
{
	/* Basic wrapped frame */
	put_and_validate_wrapped_frame();
}

ZTEST(modem_ppp, test_ppp_frame_receive_bad_fcs)
{
	/* Frame with a corrupted FCS is discarded */
	modem_backend_mock_put(&mock, ppp_frame_wrapped_bad_fcs, sizeof(ppp_frame_wrapped_bad_fcs));
	zassert_equal(k_sem_take(&rx_pkt_sem, K_MSEC(100)), -EAGAIN,
		      "Frame with invalid FCS should be dropped");

	/* Following valid frame is still received */
	put_and_validate_wrapped_frame();
}

ZTEST(modem_ppp, test_ppp_frame_receive_after_abort)
{
	/* Aborted frames are discarded */
	modem_backend_mock_put(&mock, ppp_frame_aborted, sizeof(ppp_frame_aborted));

	/* Frame opened by the delimiter of the last abort sequence is received */
	modem_backend_mock_put(&mock, &ppp_frame_wrapped[1], sizeof(ppp_frame_wrapped) - 1);
	zassert_ok(k_sem_take(&rx_pkt_sem, K_SECONDS(1)), "Timeout waiting for received frame");
	zassert_equal(k_sem_take(&rx_pkt_sem, K_MSEC(100)), -EAGAIN,
		      "Aborted frames should be dropped");
	zassert_true(received_packets_len == 1, "Expected to receive one network packet");
	zassert_true(net_pkt_get_len(received_packets[0]) == sizeof(ppp_frame_unwrapped),
		     "Received net pkt data len incorrect");

	net_pkt_cursor_init(received_packets[0]);
	net_pkt_read(received_packets[0], buffer, sizeof(ppp_frame_unwrapped));
	zassert_true(memcmp(buffer, ppp_frame_unwrapped, sizeof(ppp_frame_unwrapped)) == 0,
		     "Received net pkt data incorrect");
}

ZTEST(modem_ppp, test_ppp_frame_receive_too_short)
{
	/* Frames too short to hold a Protocol field are discarded */
	modem_backend_mock_put(&mock, ppp_frame_empty, sizeof(ppp_frame_empty));
	modem_backend_mock_put(&mock, ppp_frame_empty_acfc, sizeof(ppp_frame_empty_acfc));
	zassert_equal(k_sem_take(&rx_pkt_sem, K_MSEC(100)), -EAGAIN,
		      "Frames without a Protocol field should be dropped");

	/* Following valid frame is still received */
	put_and_validate_wrapped_frame();
}

ZTEST(modem_ppp, test_carrier_follows_attach_release)
{
	/* Attached by the test fixture */
	zassert_true(net_if_is_carrier_ok(&test_iface), "Carrier should be on while attached");

	modem_ppp_release(&ppp);
	zassert_false(net_if_is_carrier_ok(&test_iface), "Carrier should be off after release");

	zassert_ok(modem_ppp_attach(&ppp, mock_pipe), "Failed to reattach PPP");
	zassert_true(net_if_is_carrier_ok(&test_iface), "Carrier should be on after attach");
}

ZTEST(modem_ppp, test_ppp_no_carrier_received)
{
	static const char *unsolicited_no_carrier = "\r\nNO CARRIER\r\n";

	/* Not dead to start with */
	zassert_false(ppp.state & BIT(MODEM_PPP_STATE_DEAD_BIT));
	zassert_true(net_if_is_carrier_ok(&test_iface), "Carrier should be on before NO CARRIER");

	/* Partial message doesn't result in anything */
	modem_backend_mock_put(&mock, unsolicited_no_carrier, strlen(unsolicited_no_carrier) - 1);

	/* Link continues to work */
	put_and_validate_wrapped_frame();
	zassert_true(net_if_is_carrier_ok(&test_iface),
		     "Partial NO CARRIER should leave carrier on");

	/* Put full 'NO CARRIER' message */
	modem_backend_mock_put(&mock, unsolicited_no_carrier, strlen(unsolicited_no_carrier));

	/* Give modem ppp time to process received frame */
	k_msleep(1000);

	/* Dead after receiving the 'NO CARRIER' message */
	zassert_true(ppp.state & BIT(MODEM_PPP_STATE_DEAD_BIT));
	zassert_false(net_if_is_carrier_ok(&test_iface), "NO CARRIER should turn carrier off");
	modem_ppp_release(&ppp);

	zassert_ok(modem_ppp_attach(&ppp, mock_pipe), "Failed to reattach PPP");
	zassert_true(net_if_is_carrier_ok(&test_iface), "Carrier should be on after attach");
	zassert_false(ppp.state & BIT(MODEM_PPP_STATE_DEAD_BIT), "Attach should clear dead state");
}

ZTEST(modem_ppp, test_ppp_no_carrier_received_first)
{
	static const char *unsolicited_no_carrier = "\r\nNO CARRIER\r\n";

	/* Not dead to start with */
	zassert_false(ppp.state & BIT(MODEM_PPP_STATE_DEAD_BIT));
	zassert_true(net_if_is_carrier_ok(&test_iface), "Carrier should be on before NO CARRIER");

	/* Put full 'NO CARRIER' message as first message on pipe */
	modem_backend_mock_put(&mock, unsolicited_no_carrier, strlen(unsolicited_no_carrier));

	/* Give modem ppp time to process received frame */
	k_msleep(1000);

	/* Dead after receiving the 'NO CARRIER' message */
	zassert_true(ppp.state & BIT(MODEM_PPP_STATE_DEAD_BIT));
	zassert_false(net_if_is_carrier_ok(&test_iface), "NO CARRIER should turn carrier off");
}

ZTEST(modem_ppp, test_ppp_pipe_closed)
{
	zassert_false(ppp.state & BIT(MODEM_PPP_STATE_DEAD_BIT));
	zassert_true(net_if_is_carrier_ok(&test_iface), "Carrier should be on before close");

	/* Pipe closed underneath the attached PPP instance */
	zassert_ok(modem_pipe_close(mock_pipe, K_SECONDS(10)), "Failed to close mock pipe");
	k_msleep(100);

	zassert_true(ppp.state & BIT(MODEM_PPP_STATE_DEAD_BIT), "Pipe close should kill link");
	zassert_false(net_if_is_carrier_ok(&test_iface), "Pipe close should turn carrier off");

	/* Restore the open pipe for the following tests */
	modem_ppp_release(&ppp);
	zassert_ok(modem_pipe_open(mock_pipe, K_SECONDS(10)), "Failed to open mock pipe");
	zassert_ok(modem_ppp_attach(&ppp, mock_pipe), "Failed to reattach PPP");
	zassert_true(net_if_is_carrier_ok(&test_iface), "Carrier should be on after attach");
}

ZTEST(modem_ppp, test_corrupt_start_end_ppp_frame_receive)
{
	struct net_pkt *pkt;
	size_t pkt_len;

	/* Put wrapped frame */
	modem_backend_mock_put(&mock, corrupt_start_end_ppp_frame_wrapped,
			       sizeof(corrupt_start_end_ppp_frame_wrapped));

	/* Wait for the frame to be processed and delivered */
	zassert_ok(k_sem_take(&rx_pkt_sem, K_SECONDS(1)), "Timeout waiting for received frame");

	/* Validate frame received on mock network interface */
	zassert_true(received_packets_len == 1, "Expected to receive one network packet");

	/* Validate length of received frame */
	pkt = received_packets[0];
	pkt_len = net_pkt_get_len(pkt);
	zassert_true(pkt_len == sizeof(ppp_frame_unwrapped), "Received net pkt data len incorrect");

	/* Validate data of received frame */
	net_pkt_cursor_init(pkt);
	net_pkt_read(pkt, buffer, pkt_len);
	zassert_true(memcmp(buffer, ppp_frame_unwrapped, pkt_len) == 0,
		     "Received net pkt data incorrect");
}

ZTEST(modem_ppp, test_acfc_ppp_frame_receive)
{
	struct net_pkt *pkt;
	size_t pkt_len;

	/* Frame with the FF 03 Address/Control header omitted (ACFC) */
	modem_backend_mock_put(&mock, ppp_frame_wrapped_acfc, sizeof(ppp_frame_wrapped_acfc));

	/* Wait for the frame to be processed and delivered */
	zassert_ok(k_sem_take(&rx_pkt_sem, K_SECONDS(1)), "Timeout waiting for received frame");

	/* Validate frame received on mock network interface */
	zassert_true(received_packets_len == 1, "Expected to receive one network packet");

	pkt = received_packets[0];
	pkt_len = net_pkt_get_len(pkt);

	/* An ACFC frame must decode to the same payload as the FF 03 form */
	zassert_true(pkt_len == sizeof(ppp_frame_unwrapped), "Received net pkt data len incorrect");

	net_pkt_cursor_init(pkt);
	net_pkt_read(pkt, buffer, pkt_len);
	zassert_true(memcmp(buffer, ppp_frame_unwrapped, pkt_len) == 0,
		     "Received net pkt data incorrect");
}

/*
 * Pure ACFC for IP: the frame omits FF 03 and carries the full 2-octet IP
 * protocol 0x0021, whose high octet 0x00 is HDLC-escaped (0x7D 0x20), so the
 * first protocol octet must be unescaped when the frame starts.
 */
ZTEST(modem_ppp, test_acfc_ip_frame_receive)
{
	struct net_pkt *pkt;
	size_t pkt_len;

	/* IP frame with the FF 03 header omitted (ACFC), 2-octet protocol */
	modem_backend_mock_put(&mock, ip_frame_wrapped_acfc, sizeof(ip_frame_wrapped_acfc));

	/* Wait for the frame to be processed and delivered */
	zassert_ok(k_sem_take(&rx_pkt_sem, K_SECONDS(1)), "Timeout waiting for received frame");

	/* Validate frame received on mock network interface */
	zassert_true(received_packets_len == 1, "Expected to receive one network packet");

	pkt = received_packets[0];
	pkt_len = net_pkt_get_len(pkt);

	/* Must decode to the same payload as the FF 03 form, including protocol */
	zassert_true(pkt_len == sizeof(ip_frame_unwrapped_with_protocol),
		     "Received net pkt data len incorrect");

	net_pkt_cursor_init(pkt);
	net_pkt_read(pkt, buffer, pkt_len);
	zassert_true(memcmp(buffer, ip_frame_unwrapped_with_protocol, pkt_len) == 0,
		     "Received net pkt data incorrect");
}

ZTEST(modem_ppp, test_pfc_acfc_ip_frame_receive)
{
	struct net_pkt *pkt;
	size_t pkt_len;

	/* IP frame with no FF 03 header and a 1-octet protocol (PFC + ACFC) */
	modem_backend_mock_put(&mock, ip_frame_wrapped_pfc_acfc, sizeof(ip_frame_wrapped_pfc_acfc));

	/* Wait for the frame to be processed and delivered */
	zassert_ok(k_sem_take(&rx_pkt_sem, K_SECONDS(1)), "Timeout waiting for received frame");

	/* Validate frame received on mock network interface */
	zassert_true(received_packets_len == 1, "Expected to receive one network packet");

	pkt = received_packets[0];
	pkt_len = net_pkt_get_len(pkt);

	/* Must decode to the compressed 1-octet protocol followed by the IP packet */
	zassert_true(pkt_len == sizeof(ip_frame_unwrapped_with_protocol) - 1,
		     "Received net pkt data len incorrect");

	net_pkt_cursor_init(pkt);
	net_pkt_read(pkt, buffer, pkt_len);
	zassert_true(memcmp(buffer, &ip_frame_unwrapped_with_protocol[1], pkt_len) == 0,
		     "Received net pkt data incorrect");
}

ZTEST(modem_ppp, test_ppp_frame_send)
{
	struct net_pkt *pkt;
	int ret;

	/* Allocate net pkt */
	pkt = net_pkt_alloc_with_buffer(&test_iface, 256, NET_AF_UNSPEC, 0, K_NO_WAIT);

	zassert_true(pkt != NULL, "Failed to allocate network packet");

	/* Set network packet data */
	net_pkt_cursor_init(pkt);
	ret = net_pkt_write(pkt, ppp_frame_unwrapped, sizeof(ppp_frame_unwrapped));
	zassert_true(ret == 0, "Failed to write data to allocated network packet");
	net_pkt_set_ppp(pkt, true);

	/* Send network packet */
	zassert_true(test_net_send(pkt) == 0, "Failed to send PPP pkt");

	/* Give modem ppp time to wrap and send frame */
	k_msleep(1000);

	/* Get any sent data */
	ret = modem_backend_mock_get(&mock, buffer, sizeof(buffer));
	zassert_true(ret == sizeof(ppp_frame_wrapped), "Wrapped frame length incorrect");
	zassert_true(memcmp(buffer, ppp_frame_wrapped, ret) == 0,
		     "Wrapped frame content is incorrect");
}

ZTEST(modem_ppp, test_ppp_frame_send_custom_accm1)
{
	struct net_pkt *pkt;
	int ret;

	/* Allocate net pkt */
	pkt = net_pkt_alloc_with_buffer(&test_iface, 256, NET_AF_UNSPEC, 0, K_NO_WAIT);

	zassert_true(pkt != NULL, "Failed to allocate network packet");

	/* Set network packet data */
	net_pkt_cursor_init(pkt);
	ret = net_pkt_write(pkt, ppp_frame_unwrapped_accm, sizeof(ppp_frame_unwrapped_accm));
	zassert_true(ret == 0, "Failed to write data to allocated network packet");
	net_pkt_set_ppp(pkt, true);

	test_net_l2_data.lcp.peer_options.async_map = accm_custom1;

	/* Send network packet */
	zassert_true(test_net_send(pkt) == 0, "Failed to send PPP pkt");

	/* Give modem ppp time to wrap and send frame */
	k_msleep(1000);

	/* Get any sent data */
	ret = modem_backend_mock_get(&mock, buffer, sizeof(buffer));
	zassert_true(ret == sizeof(ppp_frame_wrapped_accm1), "Wrapped frame length incorrect");
	zassert_true(memcmp(buffer, ppp_frame_wrapped_accm1, ret) == 0,
		     "Wrapped frame content is incorrect");
}

ZTEST(modem_ppp, test_ppp_frame_send_custom_accm2)
{
	struct net_pkt *pkt;
	int ret;

	/* Allocate net pkt */
	pkt = net_pkt_alloc_with_buffer(&test_iface, 256, NET_AF_UNSPEC, 0, K_NO_WAIT);

	zassert_true(pkt != NULL, "Failed to allocate network packet");

	/* Set network packet data */
	net_pkt_cursor_init(pkt);
	ret = net_pkt_write(pkt, ppp_frame_unwrapped_accm, sizeof(ppp_frame_unwrapped_accm));
	zassert_true(ret == 0, "Failed to write data to allocated network packet");
	net_pkt_set_ppp(pkt, true);

	test_net_l2_data.lcp.peer_options.async_map = accm_custom2;

	/* Send network packet */
	zassert_true(test_net_send(pkt) == 0, "Failed to send PPP pkt");

	/* Give modem ppp time to wrap and send frame */
	k_msleep(1000);

	/* Get any sent data */
	ret = modem_backend_mock_get(&mock, buffer, sizeof(buffer));
	zassert_true(ret == sizeof(ppp_frame_wrapped_accm2), "Wrapped frame length incorrect");
	zassert_true(memcmp(buffer, ppp_frame_wrapped_accm2, ret) == 0,
		     "Wrapped frame content is incorrect");
}

ZTEST(modem_ppp, test_ip_frame_receive)
{
	struct net_pkt *pkt;
	size_t pkt_len;

	/* Put wrapped frame */
	modem_backend_mock_put(&mock, ip_frame_wrapped, sizeof(ip_frame_wrapped));

	/* Wait for the frame to be processed and delivered */
	zassert_ok(k_sem_take(&rx_pkt_sem, K_SECONDS(1)), "Timeout waiting for received frame");

	/* Validate frame received on mock network interface */
	zassert_true(received_packets_len == 1, "Expected to receive one network packet");
	pkt = received_packets[0];
	pkt_len = net_pkt_get_len(pkt);

	/* Validate length of received frame */
	zassert_true(pkt_len == sizeof(ip_frame_unwrapped_with_protocol),
		     "Received net pkt data len incorrect");

	/* Validate data of received frame */
	net_pkt_cursor_init(pkt);
	net_pkt_read(pkt, buffer, pkt_len);
	zassert_true(memcmp(buffer, ip_frame_unwrapped_with_protocol, pkt_len) == 0,
		     "Received net pkt data incorrect");
}

ZTEST(modem_ppp, test_ip_frame_send)
{
	struct net_pkt *pkt;
	int ret;

	/* Allocate net pkt */
	pkt = net_pkt_alloc_with_buffer(&test_iface, 256, NET_AF_UNSPEC, 0, K_NO_WAIT);
	zassert_true(pkt != NULL, "Failed to allocate network packet");

	/* Set network packet data */
	net_pkt_cursor_init(pkt);
	ret = net_pkt_write(pkt, ip_frame_unwrapped, sizeof(ip_frame_unwrapped));
	zassert_true(ret == 0, "Failed to write data to allocated network packet");
	net_pkt_set_family(pkt, NET_AF_INET);

	/* Send network packet */
	test_net_send(pkt);

	/* Give modem ppp time to wrap and send frame */
	k_msleep(100);

	/* Get any sent data */
	ret = modem_backend_mock_get(&mock, buffer, sizeof(buffer));
	zassert_true(ret == sizeof(ip_frame_wrapped), "Wrapped frame length incorrect");
	zassert_true(memcmp(buffer, ip_frame_wrapped, ret) == 0,
		     "Wrapped frame content is incorrect");
}

ZTEST(modem_ppp, test_ip_frame_send_multiple)
{
	struct net_pkt *pkts[TEST_MODEM_PPP_IP_FRAME_SEND_MULT_N];
	int ret;

	/* Allocate net pkts */
	for (uint8_t i = 0; i < TEST_MODEM_PPP_IP_FRAME_SEND_MULT_N; i++) {
		pkts[i] = net_pkt_alloc_with_buffer(&test_iface, 256, NET_AF_UNSPEC, 0, K_NO_WAIT);
		zassert_true(pkts[i] != NULL, "Failed to allocate network packet");
		net_pkt_cursor_init(pkts[i]);
		ret = net_pkt_write(pkts[i], ip_frame_unwrapped, sizeof(ip_frame_unwrapped));
		zassert_true(ret == 0, "Failed to write data to allocated network packet");
		net_pkt_set_family(pkts[i], NET_AF_INET);
	}

	/* Send net pkts */
	for (uint8_t i = 0; i < TEST_MODEM_PPP_IP_FRAME_SEND_MULT_N; i++) {
		test_net_send(pkts[i]);
	}

	k_msleep(100);

	ret = modem_backend_mock_get(&mock, buffer, TEST_MODEM_PPP_MOCK_PIPE_RX_BUF_SIZE);
	zassert_true(ret == (sizeof(ip_frame_wrapped) * TEST_MODEM_PPP_IP_FRAME_SEND_MULT_N),
		     "Incorrect data amount received");
}

ZTEST(modem_ppp, test_ip_frame_send_large)
{
	struct net_pkt *pkt;
	size_t size;
	int ret;

	pkt = net_pkt_alloc_with_buffer(&test_iface, TEST_MODEM_PPP_IP_FRAME_SEND_LARGE_N,
					NET_AF_UNSPEC, 0, K_NO_WAIT);

	net_pkt_cursor_init(pkt);
	net_pkt_set_family(pkt, NET_AF_INET);
	size = test_modem_ppp_fill_net_pkt(pkt, TEST_MODEM_PPP_IP_FRAME_SEND_LARGE_N);
	zassert_true(size == TEST_MODEM_PPP_IP_FRAME_SEND_LARGE_N, "Failed to fill net pkt");
	test_net_send(pkt);
	k_msleep(TEST_MODEM_PPP_IP_FRAME_SEND_LARGE_N * 2);

	/* Data + protocol */
	ret = modem_backend_mock_get(&mock, buffer, TEST_MODEM_PPP_MOCK_PIPE_RX_BUF_SIZE);
	size = test_modem_ppp_unwrap(unwrapped_buffer, buffer, ret);
	zassert_true(size == (TEST_MODEM_PPP_IP_FRAME_SEND_LARGE_N + 2),
		     "Incorrect data amount received");

	/* Validate protocol */
	zassert_true(unwrapped_buffer[0] == 0x00, "Incorrect protocol");
	zassert_true(unwrapped_buffer[1] == 0x21, "Incorrect protocol");

	/* Validate data */
	zassert_true(test_modem_ppp_validate_fill(&unwrapped_buffer[2], (size - 2)) == true,
		     "Incorrect data received");
}

ZTEST(modem_ppp, test_ip_frame_receive_large)
{
	struct net_pkt *pkt;
	size_t size;
	size_t pkt_len;

	test_modem_ppp_generate_ppp_frame(buffer, TEST_MODEM_PPP_IP_FRAME_RECEIVE_LARGE_N);
	size = test_modem_ppp_wrap_ppp_frame(wrapped_buffer, buffer,
					     TEST_MODEM_PPP_IP_FRAME_RECEIVE_LARGE_N);

	zassert_true(size > TEST_MODEM_PPP_IP_FRAME_RECEIVE_LARGE_N, "Failed to wrap data");
	modem_backend_mock_put(&mock, wrapped_buffer, size);

	/* Wait for the frame to be processed and delivered */
	zassert_ok(k_sem_take(&rx_pkt_sem, K_MSEC(TEST_MODEM_PPP_IP_FRAME_RECEIVE_LARGE_N * 2)),
		   "Timeout waiting for received frame");

	zassert_true(received_packets_len == 1, "Expected to receive one network packet");
	pkt = received_packets[0];
	pkt_len = net_pkt_get_len(pkt);

	/* FCS is removed from packet data */
	zassert_true(pkt_len == (TEST_MODEM_PPP_IP_FRAME_RECEIVE_LARGE_N - 2),
		     "Incorrect length of net packet received");
}

/*
 * Bulk-write (span) receive regression tests.
 *
 * The RX path writes runs of payload bytes that are free of HDLC delimiter and
 * escape codes with a single net_pkt_write instead of one net_pkt_write_u8 per
 * byte. These tests feed frames that exercise that span path and assert the
 * reconstructed payload is byte-for-byte identical to what the per-byte path
 * would have produced, across net_buf fragment boundaries.
 */
static void put_frame_and_validate_content(const uint8_t *frame, size_t frame_size)
{
	struct net_pkt *pkt;
	size_t wrapped_size;
	size_t pkt_len;

	wrapped_size = test_modem_ppp_wrap_ppp_frame(wrapped_buffer, frame, frame_size);
	zassert_true(wrapped_size > frame_size, "Failed to wrap data");
	zassert_true(wrapped_size <= sizeof(wrapped_buffer), "Wrapped frame exceeds test buffer");

	modem_backend_mock_put(&mock, wrapped_buffer, wrapped_size);

	/* Give modem ppp time to process received frame */
	k_msleep(frame_size * 2);

	zassert_true(received_packets_len == 1, "Expected to receive one network packet");
	pkt = received_packets[0];
	pkt_len = net_pkt_get_len(pkt);

	/* FCS is stripped from the received frame */
	zassert_equal(pkt_len, frame_size - TEST_MODEM_PPP_FCS_SIZE,
		      "Received net pkt data len incorrect");

	net_pkt_cursor_init(pkt);
	net_pkt_read(pkt, unwrapped_buffer, pkt_len);
	zassert_true(memcmp(unwrapped_buffer, frame, pkt_len) == 0,
		     "Received net pkt data does not match (bulk-write span corruption?)");
}

ZTEST(modem_ppp, test_ip_frame_receive_large_validate)
{
	/*
	 * Realistic mix of span runs and escaped bytes spanning many fragments;
	 * unlike test_ip_frame_receive_large this validates the full payload.
	 */
	test_modem_ppp_generate_ppp_frame(buffer, TEST_MODEM_PPP_IP_FRAME_RECEIVE_LARGE_N);
	put_frame_and_validate_content(buffer, TEST_MODEM_PPP_IP_FRAME_RECEIVE_LARGE_N);
}

ZTEST(modem_ppp, test_ip_frame_receive_clean_runs)
{
	/* Escape-free body: entire payload goes through the span path and forces
	 * mid-span fragment allocation as fragments fill up.
	 */
	test_modem_ppp_generate_clean_ppp_frame(buffer, TEST_MODEM_PPP_IP_FRAME_RECEIVE_CLEAN_N);
	put_frame_and_validate_content(buffer, TEST_MODEM_PPP_IP_FRAME_RECEIVE_CLEAN_N);
}

ZTEST(modem_ppp, test_ip_frame_receive_escape_heavy)
{
	/* Escapes interleaved with short clean runs, including consecutive
	 * escapes, so the receiver keeps alternating between the span path and
	 * the per-byte fallback.
	 */
	test_modem_ppp_generate_escape_heavy_ppp_frame(buffer,
						       TEST_MODEM_PPP_IP_FRAME_RECEIVE_ESCAPE_N);
	put_frame_and_validate_content(buffer, TEST_MODEM_PPP_IP_FRAME_RECEIVE_ESCAPE_N);
}

/*
 * Receive work drain regression test.
 *
 * When the pipe is a CMUX DLCI, the CMUX receive work on the same workqueue keeps adding
 * frames to the DLCI ring buffer between two runs of the PPP receive work. The PPP receive
 * work must empty the pipe in one run, or a burst larger than the ring buffer overruns it.
 */
struct test_modem_ppp_gate {
	struct k_work work;
	struct k_sem release;
};

struct test_modem_ppp_probe {
	struct k_work work;
	struct k_sem done;
	uint32_t runs;
	bool pipe_drained;
};

static void test_modem_ppp_gate_handler(struct k_work *item)
{
	struct test_modem_ppp_gate *gate = CONTAINER_OF(item, struct test_modem_ppp_gate, work);

	/* Hold the workqueue until the test has queued everything behind this item */
	(void)k_sem_take(&gate->release, K_FOREVER);
}

static void test_modem_ppp_probe_handler(struct k_work *item)
{
	struct test_modem_ppp_probe *probe = CONTAINER_OF(item, struct test_modem_ppp_probe, work);

	/*
	 * The first run follows the mock receive ready work, which has just queued the PPP
	 * receive work behind this item: queue again to run right after its first run.
	 */
	probe->runs++;
	if (probe->runs == 1U) {
		modem_work_submit(&probe->work);
		return;
	}

	probe->pipe_drained = ring_buf_is_empty(&mock.rx_rb);
	k_sem_give(&probe->done);
}

ZTEST(modem_ppp, test_ip_frame_receive_drained_in_one_run)
{
	/* Static: the workqueue still accesses a work item after its handler returns */
	static struct test_modem_ppp_gate gate;
	static struct test_modem_ppp_probe probe;
	size_t wrapped_size;

	k_work_init(&gate.work, test_modem_ppp_gate_handler);
	k_sem_init(&gate.release, 0, 1);
	k_work_init(&probe.work, test_modem_ppp_probe_handler);
	k_sem_init(&probe.done, 0, 1);
	probe.runs = 0U;
	probe.pipe_drained = false;

	/* Many times the PPP receive buffer, as a large IP packet through a DMA UART */
	test_modem_ppp_generate_ppp_frame(buffer, TEST_MODEM_PPP_IP_FRAME_RECEIVE_DRAIN_N);
	wrapped_size = test_modem_ppp_wrap_ppp_frame(wrapped_buffer, buffer,
						     TEST_MODEM_PPP_IP_FRAME_RECEIVE_DRAIN_N);

	modem_work_submit(&gate.work);
	modem_backend_mock_put(&mock, wrapped_buffer, wrapped_size);
	modem_work_submit(&probe.work);
	k_sem_give(&gate.release);

	zassert_ok(k_sem_take(&probe.done, K_SECONDS(1)), "Timeout waiting for the probe");
	zassert_true(probe.pipe_drained, "First receive work run left data in the pipe");

	zassert_ok(k_sem_take(&rx_pkt_sem, K_SECONDS(1)), "Timeout waiting for received frame");
	zassert_equal(received_packets_len, 1, "Expected to receive one network packet");
	zassert_equal(net_pkt_get_len(received_packets[0]),
		      TEST_MODEM_PPP_IP_FRAME_RECEIVE_DRAIN_N - TEST_MODEM_PPP_FCS_SIZE,
		      "Incorrect length of net packet received");
}

ZTEST_SUITE(modem_ppp, NULL, test_modem_ppp_setup, test_modem_ppp_before, NULL, NULL);
