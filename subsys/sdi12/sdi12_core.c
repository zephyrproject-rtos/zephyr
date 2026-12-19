/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SDI-12 frame, CRC and bus timing helpers
 *
 * All references to the spec refer to SDI-12 Specification version 1.4,
 * dated 2023-02-20.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include "sdi12_internal.h"

LOG_MODULE_REGISTER(sdi12, CONFIG_SDI12_LOG_LEVEL);

DT_FOREACH_CLASS_STATUS_OKAY(sdi12, Z_SDI12_BUS_DEFINE)

/** Polynomial of section 4.4.12.1, reflected. */
#define SDI12_CRC_POLY 0xA001U

bool sdi12_addr_valid(char addr)
{
	return IN_RANGE(addr, '0', '9') || IN_RANGE(addr, 'a', 'z') || IN_RANGE(addr, 'A', 'Z');
}

uint16_t sdi12_crc(const uint8_t *body, size_t len)
{
	return crc16_reflect(SDI12_CRC_POLY, 0U, body, len);
}

void sdi12_crc_encode(uint16_t crc, uint8_t *out)
{
	out[0] = 0x40U | (uint8_t)(crc >> 12U);
	out[1] = 0x40U | (uint8_t)((crc >> 6U) & BIT_MASK(6));
	out[2] = 0x40U | (uint8_t)(crc & BIT_MASK(6));
}

bool sdi12_crc_verify(const uint8_t *frame, size_t len)
{
	uint8_t expected[SDI12_CRC_LEN];

	if (len <= SDI12_CRC_LEN) {
		return false;
	}

	sdi12_crc_encode(sdi12_crc(frame, len - SDI12_CRC_LEN), expected);

	return memcmp(&frame[len - SDI12_CRC_LEN], expected, sizeof(expected)) == 0;
}

int sdi12_frame_body_len(const uint8_t *frame, size_t len)
{
	if (len <= SDI12_TERM_LEN || frame[len - 2U] != '\r' || frame[len - 1U] != '\n') {
		LOG_DBG("frame of %zu characters is not terminated", len);
		return -EBADMSG;
	}

	return (int)(len - SDI12_TERM_LEN);
}

int sdi12_frame_terminate(uint8_t *frame, size_t len, size_t size, bool crc)
{
	size_t need = len + SDI12_TERM_LEN + (crc ? SDI12_CRC_LEN : 0U);

	if (need > size) {
		return -ENOSPC;
	}

	if (crc) {
		sdi12_crc_encode(sdi12_crc(frame, len), &frame[len]);
		len += SDI12_CRC_LEN;
	}

	frame[len] = (uint8_t)'\r';
	frame[len + 1U] = (uint8_t)'\n';

	return (int)need;
}

void sdi12_bus_mark_activity(struct sdi12_bus *bus)
{
	bus->last_activity = k_uptime_get();
}

int64_t sdi12_bus_idle_ms(const struct sdi12_bus *bus)
{
	return k_uptime_get() - bus->last_activity;
}
