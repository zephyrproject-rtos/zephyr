/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SDI-12 data recorder role
 *
 * All references to the spec refer to SDI-12 Specification version 1.4,
 * dated 2023-02-20.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sdi12/sdi12.h>
#include <zephyr/sys/util.h>

#include "sdi12_internal.h"

LOG_MODULE_DECLARE(sdi12, CONFIG_SDI12_LOG_LEVEL);

/** Marking after which the next command needs a break, in milliseconds. */
#define SDI12_BREAK_AFTER_MS (SDI12_BREAK_AFTER_US / USEC_PER_MSEC)

/** Earliest retry after no response, in milliseconds. */
#define SDI12_RETRY_MIN_MS (SDI12_RETRY_MIN_US / USEC_PER_MSEC)

/** Time a sensor may take to wake after a break, in milliseconds. */
#define SDI12_WAKE_MAX_MS (SDI12_WAKE_MAX_US / USEC_PER_MSEC)

/** Time the typed commands allow a sensor to complete its response in. */
#define SDI12_RESPONSE_TIMEOUT K_MSEC(CONFIG_SDI12_RESPONSE_TIMEOUT_MS)

static bool sdi12_break_needed(struct sdi12_bus *bus, char addr)
{
	if (bus->last_addr != addr) {
		return true;
	}

	return sdi12_bus_idle_ms(bus) >= SDI12_BREAK_AFTER_MS;
}

/**
 * @brief Transmit one command and collect the raw frame the sensor returns.
 *
 * @return Length of the frame body, or a negative errno. -ENOMSG means the
 *         sensor stayed silent.
 */
static int sdi12_exchange(struct sdi12_bus *bus, const uint8_t *cmd, size_t cmd_len, uint8_t *frame,
			  size_t frame_size, k_timeout_t timeout)
{
	int ret;

	ret = sdi12_transport_write(bus->transport, cmd, cmd_len);
	if (ret != 0) {
		return ret;
	}

	ret = sdi12_transport_read(bus->transport, frame, frame_size, timeout);
	if (ret < 0) {
		return ret;
	}

	/* The exemption of section 7.1 covers the sensor this command went to,
	 * so the address has to move with the timestamp even when the sensor
	 * stayed silent.
	 */
	bus->last_addr = (char)cmd[0];
	sdi12_bus_mark_activity(bus);

	if (ret == 0) {
		return -ENOMSG;
	}

	return sdi12_frame_body_len(frame, (size_t)ret);
}

/**
 * @brief Frame a command as its address, its body and the terminating '!'
 *
 * @return Length of the frame, or -EINVAL when it does not fit section 4.4
 */
static int sdi12_build_command(uint8_t *buf, size_t size, char addr, const char *cmd)
{
	size_t len;

	if (cmd == NULL || (!sdi12_addr_valid(addr) && addr != SDI12_ADDR_QUERY)) {
		return -EINVAL;
	}

	len = strlen(cmd);
	if (len + 2U > size) {
		return -EINVAL;
	}

	buf[0] = (uint8_t)addr;
	memcpy(&buf[1], cmd, len);
	buf[len + 1U] = '!';

	return (int)(len + 2U);
}

/**
 * @brief Build the body of a measurement command of sections 4.4.5 to 4.4.9
 *
 * @param out Destination, at least four characters
 * @param letter Command letter, @c 'M', @c 'C' or @c 'R'
 * @param index Measurement index, 0 to 9
 * @param crc True to request a CRC with the values
 *
 * @retval 0 Success
 * @retval -EINVAL @p index is above 9
 */
static int sdi12_build_measure(char *out, char letter, uint8_t index, bool crc)
{
	size_t len = 0U;

	if (index > 9U) {
		return -EINVAL;
	}

	out[len++] = letter;
	if (crc) {
		out[len++] = 'C';
	}

	/* The Continuous Measurement commands carry their index even at zero,
	 * where the Start Measurement commands leave it out.
	 */
	if (index > 0U || letter == 'R') {
		out[len++] = (char)('0' + index);
	}

	out[len] = '\0';

	return 0;
}

/** @brief True for the errors section 7.2 answers with another attempt. */
static bool sdi12_retryable(int err)
{
	return err == -ENOMSG || err == -EBADMSG;
}

/**
 * @brief Time to wait before an attempt, in milliseconds
 *
 * @param attempt Attempt number, zero for the first
 * @param broke_at Uptime of the break of this sequence, zero without one
 */
static int32_t sdi12_retry_delay_ms(uint8_t attempt, int64_t broke_at)
{
	int64_t wait;

	if (attempt == 0U) {
		return 0;
	}

	wait = SDI12_RETRY_MIN_MS;

	/* Section 7.2 wants at least one retry issued more than 100 ms after
	 * the break, so that the sensor has had its full wake-up time.
	 */
	if (attempt == CONFIG_SDI12_COMMAND_RETRIES - 1 && broke_at != 0) {
		wait = MAX(wait, SDI12_WAKE_MAX_MS - (k_uptime_get() - broke_at));
	}

	return (int32_t)wait;
}

/**
 * @brief Check a response against section 4.4 and copy its body out
 *
 * @param responder Address the response came from, or NULL when the caller
 *                  addressed one sensor and has no use for it
 *
 * @retval 0 Success
 * @retval -EBADMSG The response carries another address, or its CRC failed
 * @retval -ENOSPC The response body did not fit in @p rsp
 */
static int sdi12_accept(struct sdi12_bus *bus, const uint8_t *frame, size_t len, char addr,
			bool crc, char *rsp, size_t rsp_size, char *responder)
{
	/* The Address Query and Change Address commands answer from another
	 * address than the one sent, so the callers that read it back check it
	 * themselves.
	 */
	if (responder == NULL && frame[0] != (uint8_t)addr) {
		LOG_DBG("response from '%c', expected '%c'", frame[0], addr);

		return -EBADMSG;
	}

	if (crc) {
		if (!sdi12_crc_verify(frame, len)) {
			LOG_DBG("CRC mismatch on a %zu character response", len);

			return -EBADMSG;
		}

		len -= SDI12_CRC_LEN;
	}

	if (len > rsp_size) {
		return -ENOSPC;
	}

	memcpy(rsp, &frame[1], len - 1U);
	rsp[len - 1U] = '\0';

	bus->last_addr = (char)frame[0];
	if (responder != NULL) {
		*responder = bus->last_addr;
	}

	return 0;
}

/**
 * @brief Run one command through the break and retry rules of sections 7.1 and 7.2.
 *
 * @param crc True when the sensor appends a CRC to its response. The Send Data
 *            commands carry no @c C themselves, so the caller has to say.
 * @param responder Address the response came from, or NULL when the caller
 *                  addressed one sensor and has no use for it.
 */
static int sdi12_do(struct sdi12_bus *bus, char addr, const char *cmd, bool crc, char *rsp,
		    size_t rsp_size, char *responder, k_timeout_t timeout)
{
	uint8_t frame[CONFIG_SDI12_BUFFER_SIZE];
	uint8_t buf[SDI12_CMD_MAX + 2U];
	int cmd_len;
	int ret = -ENOMSG;

	if (bus == NULL || rsp == NULL || rsp_size == 0U) {
		return -EINVAL;
	}

	cmd_len = sdi12_build_command(buf, sizeof(buf), addr, cmd);
	if (cmd_len < 0) {
		return cmd_len;
	}

	k_mutex_lock(&bus->lock, K_FOREVER);

	for (uint8_t seq = 0U; seq < CONFIG_SDI12_SEQUENCE_RETRIES; seq++) {
		int64_t broke_at = 0;

		if (seq > 0U || sdi12_break_needed(bus, addr)) {
			ret = sdi12_transport_send_break(bus->transport, SDI12_BREAK_MIN_US,
							 SDI12_MARKING_MIN_US);
			if (ret != 0) {
				break;
			}

			sdi12_bus_mark_activity(bus);
			broke_at = bus->last_activity;
		}

		for (uint8_t attempt = 0U; attempt < CONFIG_SDI12_COMMAND_RETRIES; attempt++) {
			int32_t delay = sdi12_retry_delay_ms(attempt, broke_at);
			int len;

			if (delay > 0) {
				k_msleep(delay);
			}

			len = sdi12_exchange(bus, buf, (size_t)cmd_len, frame, sizeof(frame),
					     timeout);
			ret = (len < 0) ? len
					: sdi12_accept(bus, frame, (size_t)len, addr, crc, rsp,
						       rsp_size, responder);
			if (!sdi12_retryable(ret)) {
				goto out;
			}
		}
	}

out:
	k_mutex_unlock(&bus->lock);

	return ret;
}

int sdi12_transact(struct sdi12_bus *bus, char addr, const char *cmd, char *rsp, size_t rsp_size,
		   k_timeout_t timeout)
{
	if (cmd == NULL) {
		return -EINVAL;
	}

	return sdi12_do(bus, addr, cmd, false, rsp, rsp_size, NULL, timeout);
}

int sdi12_ack_active(struct sdi12_bus *bus, char addr)
{
	char rsp[2];

	if (!sdi12_addr_valid(addr)) {
		return -EINVAL;
	}

	return sdi12_do(bus, addr, "", false, rsp, sizeof(rsp), NULL, SDI12_RESPONSE_TIMEOUT);
}

int sdi12_read_id(struct sdi12_bus *bus, char addr, struct sdi12_id *id)
{
	char rsp[CONFIG_SDI12_BUFFER_SIZE];
	size_t len;
	int ret;

	if (id == NULL) {
		return -EINVAL;
	}

	ret = sdi12_do(bus, addr, "I", false, rsp, sizeof(rsp), NULL, SDI12_RESPONSE_TIMEOUT);
	if (ret != 0) {
		return ret;
	}

	len = strlen(rsp);
	if (len < 19U) {
		LOG_DBG("identification of %zu characters is too short", len);
		return -EBADMSG;
	}

	memset(id, 0, sizeof(*id));
	id->version_major = (uint8_t)(rsp[0] - '0');
	id->version_minor = (uint8_t)(rsp[1] - '0');
	memcpy(id->vendor, &rsp[2], 8);
	memcpy(id->model, &rsp[10], 6);
	memcpy(id->sensor_version, &rsp[16], 3);
	memcpy(id->optional, &rsp[19], MIN(len - 19U, sizeof(id->optional) - 1U));

	return 0;
}

int sdi12_query_address(struct sdi12_bus *bus, char *addr)
{
	char rsp[2];

	if (addr == NULL) {
		return -EINVAL;
	}

	return sdi12_do(bus, SDI12_ADDR_QUERY, "", false, rsp, sizeof(rsp), addr,
			SDI12_RESPONSE_TIMEOUT);
}

int sdi12_change_address(struct sdi12_bus *bus, char addr, char new_addr)
{
	char cmd[3] = {'A', new_addr, '\0'};
	char rsp[2];
	char responder;
	int ret;

	if (!sdi12_addr_valid(addr) || !sdi12_addr_valid(new_addr)) {
		return -EINVAL;
	}

	ret = sdi12_do(bus, addr, cmd, false, rsp, sizeof(rsp), &responder, SDI12_RESPONSE_TIMEOUT);
	if (ret != 0) {
		return ret;
	}

	if (responder != new_addr) {
		return -EBADMSG;
	}

	return 0;
}

int sdi12_scan(struct sdi12_bus *bus, char *addrs, size_t max_addrs)
{
	static const char pool[] = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
	size_t found = 0U;

	BUILD_ASSERT(ARRAY_SIZE(pool) - 1U == SDI12_ADDR_COUNT, "the address pool is incomplete");

	if (addrs == NULL || max_addrs == 0U) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(pool) - 1U && found < max_addrs; i++) {
		int ret = sdi12_ack_active(bus, pool[i]);

		if (ret == 0) {
			addrs[found] = pool[i];
			found++;
		} else if (ret != -ENOMSG && ret != -EBADMSG) {
			/* Silence and garbage mean the address is free or the
			 * sensor at it is confused. Anything else is a fault of
			 * the bus itself, which the remaining addresses would
			 * only run into again.
			 */
			return ret;
		}
	}

	return (int)found;
}

int sdi12_start_measurement(struct sdi12_bus *bus, char addr, uint8_t index, bool crc,
			    struct sdi12_measurement *meas)
{
	char cmd[SDI12_CMD_MAX + 1U];
	char rsp[CONFIG_SDI12_BUFFER_SIZE];
	int ret;

	if (meas == NULL) {
		return -EINVAL;
	}

	ret = sdi12_build_measure(cmd, 'M', index, crc);
	if (ret != 0) {
		return ret;
	}

	/* Section 4.4.12 appends the CRC to the values, not to the
	 * acknowledgment this command returns.
	 */
	ret = sdi12_do(bus, addr, cmd, false, rsp, sizeof(rsp), NULL, SDI12_RESPONSE_TIMEOUT);
	if (ret != 0) {
		return ret;
	}

	if (strlen(rsp) < 4U) {
		LOG_DBG("measurement response '%s' is too short", rsp);
		return -EBADMSG;
	}

	for (size_t i = 0U; i < 4U; i++) {
		if (rsp[i] < '0' || rsp[i] > '9') {
			return -EBADMSG;
		}
	}

	meas->ready_sec = (uint16_t)((rsp[0] - '0') * 100 + (rsp[1] - '0') * 10 + (rsp[2] - '0'));
	meas->n_values = (uint8_t)(rsp[3] - '0');

	return 0;
}

/* Values are packed as sign, digits and an optional decimal point, with the
 * sign of the next value acting as the separator (section 4.4.8).
 */
static int sdi12_parse_value(const char **pos, float *out)
{
	/* Section 4.4.8 caps a value at nine characters, of which the sign and at
	 * most one decimal point are not digits.
	 */
	const uint8_t digits_max = 8U;
	const char *p = *pos;
	int32_t mantissa = 0;
	int32_t scale = 1;
	uint8_t digits = 0U;
	bool negative;
	bool fraction = false;

	if (*p != '+' && *p != '-') {
		return -EBADMSG;
	}

	negative = (*p == '-');
	p++;

	while (*p != '\0' && *p != '+' && *p != '-') {
		if (*p == '.') {
			if (fraction) {
				return -EBADMSG;
			}
			fraction = true;
		} else if (*p >= '0' && *p <= '9') {
			if (digits == digits_max) {
				return -EBADMSG;
			}

			mantissa = mantissa * 10 + (*p - '0');
			if (fraction) {
				scale *= 10;
			}
			digits++;
		} else {
			return -EBADMSG;
		}
		p++;
	}

	if (digits == 0U) {
		return -EBADMSG;
	}

	*out = (float)mantissa / (float)scale;
	if (negative) {
		*out = -*out;
	}

	*pos = p;

	return 0;
}

static int sdi12_parse_values(const char *rsp, float *values, size_t max_values)
{
	const char *p = rsp;
	size_t n = 0U;

	while (*p != '\0' && n < max_values) {
		int ret = sdi12_parse_value(&p, &values[n]);

		if (ret != 0) {
			return ret;
		}

		n++;
	}

	return (int)n;
}

int sdi12_send_data(struct sdi12_bus *bus, char addr, bool crc, float *values, size_t max_values)
{
	char rsp[CONFIG_SDI12_BUFFER_SIZE];
	size_t collected = 0U;
	int ret;

	if (bus == NULL || values == NULL || max_values == 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&bus->lock, K_FOREVER);

	for (uint8_t index = 0U; index < 10U && collected < max_values; index++) {
		char cmd[3] = {'D', (char)('0' + index), '\0'};

		ret = sdi12_do(bus, addr, cmd, crc, rsp, sizeof(rsp), NULL, SDI12_RESPONSE_TIMEOUT);
		if (ret != 0) {
			goto out;
		}

		if (rsp[0] == '\0') {
			break;
		}

		ret = sdi12_parse_values(rsp, &values[collected], max_values - collected);
		if (ret < 0) {
			goto out;
		}

		collected += (size_t)ret;
	}

	ret = (int)collected;

out:
	k_mutex_unlock(&bus->lock);

	return ret;
}

int sdi12_measure(struct sdi12_bus *bus, char addr, uint8_t index, bool crc, float *values,
		  size_t max_values)
{
	struct sdi12_measurement meas;
	int ret;

	if (bus == NULL || values == NULL || max_values == 0U) {
		return -EINVAL;
	}

	k_mutex_lock(&bus->lock, K_FOREVER);

	ret = sdi12_start_measurement(bus, addr, index, crc, &meas);
	if (ret != 0) {
		goto out;
	}

	if (meas.n_values == 0U) {
		ret = 0;
		goto out;
	}

	if (meas.n_values > max_values) {
		ret = -ENOSPC;
		goto out;
	}

	if (meas.ready_sec > 0U) {
		uint8_t request[4];

		/* The sensor sends a service request when it finishes early
		 * (section 4.4.6). Waiting for it also covers the case where
		 * it never comes, since the sensor reported how long it needs.
		 */
		(void)sdi12_transport_read(bus->transport, request, sizeof(request),
					   K_SECONDS(meas.ready_sec));
		sdi12_bus_mark_activity(bus);
	}

	ret = sdi12_send_data(bus, addr, crc, values, meas.n_values);

out:
	k_mutex_unlock(&bus->lock);

	return ret;
}

int sdi12_read_continuous(struct sdi12_bus *bus, char addr, uint8_t index, bool crc, float *values,
			  size_t max_values)
{
	char cmd[SDI12_CMD_MAX + 1U];
	char rsp[CONFIG_SDI12_BUFFER_SIZE];
	int ret;

	if (values == NULL || max_values == 0U) {
		return -EINVAL;
	}

	ret = sdi12_build_measure(cmd, 'R', index, crc);
	if (ret != 0) {
		return ret;
	}

	ret = sdi12_do(bus, addr, cmd, crc, rsp, sizeof(rsp), NULL, SDI12_RESPONSE_TIMEOUT);
	if (ret != 0) {
		return ret;
	}

	return sdi12_parse_values(rsp, values, max_values);
}
