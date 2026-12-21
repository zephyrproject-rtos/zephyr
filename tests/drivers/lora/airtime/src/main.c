/*
 * Copyright (c) 2026 Giuseppe Fabiano <gfabiano40@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/lora.h>
#include <zephyr/fff.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "lora_radio.h"

/* For the fake radio, which is only there to have the native backend built */
DEFINE_FFF_GLOBALS;

ZTEST(lora_airtime, test_lora_airtime)
{
	/*
	 * Time on air by the formula of the LoRa modem designer's guide, worked
	 * out exactly and rounded to the nearest millisecond. At SF5 and SF6 the
	 * preamble has two symbols of fine synchronization more and the payload
	 * symbol count no 8-bit term.
	 */
	static const struct {
		uint32_t bw_hz;
		uint8_t sf;
		uint8_t cr;
		uint32_t preamble_len;
		bool ldro;
		bool explicit_hdr;
		bool crc;
		uint32_t len;
		uint32_t ms;
	} cases[] = {
		/* Sub-GHz settings, as timed on an SX1262 and an STM32WL */
		{125000, SF_5, CR_4_5, 12, false, true, true, 1, 9},
		{125000, SF_5, CR_4_8, 12, false, true, true, 255, 218},
		{31250, SF_5, CR_4_5, 12, false, false, false, 64, 155},
		{125000, SF_6, CR_4_5, 12, false, false, false, 1, 13},
		{125000, SF_6, CR_4_8, 12, false, true, true, 16, 38},
		{125000, SF_6, CR_4_8, 12, false, true, true, 255, 366},
		{31250, SF_6, CR_4_5, 12, false, false, false, 17, 105},
		{125000, SF_5, CR_4_8, 12, true, true, true, 255, 359},
		{31250, SF_5, CR_4_5, 12, true, false, false, 64, 237},
		{125000, SF_6, CR_4_8, 12, true, true, true, 16, 50},
		{125000, SF_6, CR_4_8, 12, true, true, true, 255, 542},
		{31250, SF_6, CR_4_5, 12, true, false, false, 17, 125},
		{125000, SF_7, CR_4_5, 12, false, true, true, 16, 56},
		{31250, SF_7, CR_4_8, 12, false, false, false, 255, 2491},
		{125000, SF_7, CR_4_8, 12, true, true, true, 64, 246},
		{125000, SF_7, CR_4_5, 8, false, true, true, 13, 46},
		{62500, SF_8, CR_4_5, 8, false, false, true, 10, 144},
		{250000, SF_9, CR_4_6, 8, false, true, true, 32, 140},
		{500000, SF_10, CR_4_7, 60, false, true, false, 100, 435},
		{125000, SF_11, CR_4_5, 8, true, true, true, 51, 1315},
		{125000, SF_12, CR_4_5, 8, true, true, true, 13, 1155},
		{125000, SF_12, CR_4_8, 8, true, true, true, 255, 14033},
		{125000, SF_12, CR_4_5, 8, true, false, false, 1, 664},
		{500000, SF_12, CR_4_5, 8, false, true, true, 1, 207},
		/*
		 * 2.4 GHz settings, as timed on an SX1281. A symbol lasts less than
		 * 20 us at SF5, so it must not be rounded to the microsecond.
		 */
		{1625000, SF_5, CR_4_5, 12, false, true, true, 255, 11},
		{1625000, SF_6, CR_4_5, 12, false, true, true, 255, 18},
		{1625000, SF_7, CR_4_5, 12, false, true, true, 100, 14},
		{1625000, SF_10, CR_4_5, 12, false, true, true, 100, 81},
		{1625000, SF_11, CR_4_5, 12, true, true, true, 100, 175},
		{1625000, SF_12, CR_4_5, 12, true, true, true, 100, 313},
		{1625000, SF_12, CR_4_5, 12, true, true, true, 255, 704},
		{812500, SF_12, CR_4_5, 12, true, true, true, 100, 626},
		/* The longest preamble, beyond what 32 bits hold in microseconds */
		{7812, SF_12, CR_4_8, 65535, true, true, true, 255, 34581759},
		{125000, SF_12, CR_4_8, 65535, true, true, true, 255, 2161222},
	};

	ARRAY_FOR_EACH_PTR(cases, c) {
		uint32_t ms = lora_radio_lora_airtime_ms(c->bw_hz, c->sf, c->cr, c->preamble_len,
							 c->ldro, c->explicit_hdr, c->crc, c->len);

		zassert_equal(ms, c->ms,
			      "%u Hz, SF%u, CR 4/%u, preamble %u, LDRO %d, header %d, CRC %d, "
			      "%u bytes: %u ms, expected %u",
			      c->bw_hz, c->sf, c->cr + 4, c->preamble_len, c->ldro, c->explicit_hdr,
			      c->crc, c->len, ms, c->ms);
	}
}

ZTEST(lora_airtime, test_gfsk_airtime)
{
	/* Preamble, sync word, length header unless fixed, payload and CRC, rounded up */
	static const struct {
		uint32_t bitrate;
		uint16_t preamble_len;
		uint8_t sync_word_len;
		bool fixed_len;
		uint8_t payload_len;
		bool crc;
		uint32_t header_bits;
		uint32_t len;
		uint32_t ms;
	} cases[] = {
		/* 2128 bits */
		{2000000, 4, 4, false, 0, true, 8, 255, 2},
		/* 1096 bits */
		{2000000, 4, 4, false, 0, false, 16, 127, 1},
		/* 2160 bits */
		{250000, 8, 4, false, 0, true, 8, 255, 9},
		/* 160 bits, the fixed length counts and not the one asked for */
		{50000, 5, 3, true, 10, true, 8, 200, 4},
		/* Exactly 1000 bits, no header with a fixed length */
		{100000, 3, 2, true, 120, false, 8, 120, 10},
	};

	ARRAY_FOR_EACH_PTR(cases, c) {
		const struct lora_modem_config_gfsk cfg = {
			.bitrate = c->bitrate,
			.preamble_len = c->preamble_len,
			.sync_word_len = c->sync_word_len,
			.fixed_len = c->fixed_len,
			.payload_len = c->payload_len,
			.packet_crc_disable = !c->crc,
		};
		uint32_t ms = lora_radio_gfsk_airtime_ms(&cfg, c->len, c->header_bits);

		zassert_equal(ms, c->ms,
			      "%u bit/s, preamble %u, sync %u, fixed %d (%u), CRC %d, header %u, "
			      "%u bytes: %u ms, expected %u",
			      c->bitrate, c->preamble_len, c->sync_word_len, c->fixed_len,
			      c->payload_len, c->crc, c->header_bits, c->len, ms, c->ms);
	}
}

ZTEST_SUITE(lora_airtime, NULL, NULL, NULL, NULL, NULL);
