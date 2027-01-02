/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief SDI-12 sensor role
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

/** Characters the values of a response may occupy (section 4.4.8). */
#define SDI12_VALUES_CHARS_MAX 75U

/** Characters the values of a response to a Send Data command may occupy. */
#define SDI12_VALUES_SHORT 35U

/** Characters one value occupies at most (section 4.4.8). */
#define SDI12_VALUE_MAX 9U

/** Longest response the basic command set produces. */
#define SDI12_SENSOR_FRAME_MAX (1U + SDI12_VALUES_CHARS_MAX + SDI12_CRC_LEN + SDI12_TERM_LEN)

/** Decimal places a value may be reported with. */
#define SDI12_DECIMALS_MAX 7U

/** Largest mantissa that fits the seven digits of section 4.4.8. */
#define SDI12_MANTISSA_MAX 9999999

/**
 * @brief Time the sensor thread waits for a break before it looks at its state.
 *
 * It bounds how long a service request waits for the thread to pick it up.
 */
#define SDI12_SENSOR_POLL K_MSEC(100)

/** Time a command is given to arrive once it has started. */
#define SDI12_SENSOR_CHAR_TIMEOUT K_USEC(2U * SDI12_CHAR_PERIOD_MAX_US)

/** Marking after which a command needs another break (section 7.1). */
#define SDI12_SENSOR_IDLE K_MSEC(SDI12_BREAK_AFTER_US / USEC_PER_MSEC)

static struct sdi12_sensor *sdi12_sensor_running;

static K_KERNEL_STACK_DEFINE(sdi12_sensor_stack, CONFIG_SDI12_SENSOR_STACK_SIZE);
static struct k_thread sdi12_sensor_thread;

static int sdi12_sensor_respond(struct sdi12_sensor *sensor, const char *body, size_t len, bool crc)
{
	uint8_t frame[SDI12_SENSOR_FRAME_MAX];
	int ret;

	if (len + 1U > sizeof(frame)) {
		return -ENOSPC;
	}

	frame[0] = (uint8_t)sensor->addr;
	if (len > 0U) {
		memcpy(&frame[1], body, len);
	}

	ret = sdi12_frame_terminate(frame, len + 1U, sizeof(frame), crc);
	if (ret < 0) {
		return ret;
	}

	ret = sdi12_transport_write(sensor->bus->transport, frame, (size_t)ret);
	sdi12_bus_mark_activity(sensor->bus);

	return ret;
}

static size_t sdi12_sensor_put_digits(char *out, uint32_t value, uint8_t width)
{
	char digits[10];
	size_t n = 0U;

	do {
		digits[n] = (char)('0' + (value % 10U));
		value /= 10U;
		n++;
	} while (value != 0U && n < sizeof(digits));

	while (n < width) {
		digits[n] = '0';
		n++;
	}

	for (size_t i = 0U; i < n; i++) {
		out[i] = digits[n - 1U - i];
	}

	return n;
}

/* Values are packed as sign, digits and an optional decimal point, with the
 * sign of the next value acting as the separator (section 4.4.8).
 */
static int sdi12_sensor_format_value(char *out, float value, uint8_t decimals)
{
	float magnitude = (value < 0.0f) ? -value : value;
	int32_t scale = 1;
	uint32_t scaled;
	size_t len = 0U;

	for (uint8_t i = 0U; i < decimals; i++) {
		scale *= 10;
	}

	if (magnitude * (float)scale >= (float)SDI12_MANTISSA_MAX) {
		return -ERANGE;
	}

	scaled = (uint32_t)(magnitude * (float)scale + 0.5f);

	out[len] = (value < 0.0f) ? '-' : '+';
	len++;

	len += sdi12_sensor_put_digits(&out[len], scaled / (uint32_t)scale, 1U);

	if (decimals > 0U) {
		out[len] = '.';
		len++;
		len += sdi12_sensor_put_digits(&out[len], scaled % (uint32_t)scale, decimals);
	}

	return (int)len;
}

static int sdi12_sensor_send_values(struct sdi12_sensor *sensor)
{
	char body[SDI12_VALUES_CHARS_MAX];
	size_t len = 0U;

	while (sensor->n_sent < sensor->n_values) {
		char value[SDI12_VALUE_MAX];
		int written = sdi12_sensor_format_value(value, sensor->values[sensor->n_sent],
							sensor->decimals);

		if (written < 0) {
			return written;
		}

		if (len + (size_t)written > sensor->budget) {
			if (len == 0U) {
				return -ENOSPC;
			}

			break;
		}

		memcpy(&body[len], value, (size_t)written);
		len += (size_t)written;
		sensor->n_sent++;
	}

	if (sensor->n_sent == sensor->n_values) {
		sensor->pending = false;
	}

	return sdi12_sensor_respond(sensor, body, len, sensor->crc);
}

static int sdi12_sensor_collect(struct sdi12_sensor *sensor)
{
	int ret = sensor->api->collect(sensor, sensor->values, ARRAY_SIZE(sensor->values));

	if (ret < 0) {
		return ret;
	}

	sensor->n_values = (uint8_t)MIN((size_t)ret, ARRAY_SIZE(sensor->values));
	sensor->n_sent = 0U;

	return 0;
}

static int sdi12_sensor_begin(struct sdi12_sensor *sensor, enum sdi12_sensor_request request,
			      uint8_t index, bool crc, struct sdi12_measurement *meas)
{
	int ret = sensor->api->start(sensor, request, index, meas);

	if (ret != 0) {
		return ret;
	}

	sensor->request = request;
	sensor->crc = crc;

	if (request == SDI12_SENSOR_REQUEST_MEASURE || request == SDI12_SENSOR_REQUEST_VERIFY) {
		sensor->budget = SDI12_VALUES_SHORT;
	} else {
		sensor->budget = SDI12_VALUES_CHARS_MAX;
	}

	sensor->n_values = meas->n_values;
	sensor->n_sent = 0U;
	sensor->pending = (meas->n_values > 0U);

	return 0;
}

/* Sections 4.4.5, 4.4.7 and 4.4.9. A concurrent measurement reports the number
 * of values in two digits, every other measurement in one.
 */
static int sdi12_sensor_start_measurement(struct sdi12_sensor *sensor,
					  enum sdi12_sensor_request request, uint8_t index,
					  bool crc)
{
	struct sdi12_measurement meas = {0};
	uint8_t width = (request == SDI12_SENSOR_REQUEST_CONCURRENT) ? 2U : 1U;
	char body[5];
	size_t len;
	int ret;

	ret = sdi12_sensor_begin(sensor, request, index, crc, &meas);
	if (ret != 0) {
		return ret;
	}

	len = sdi12_sensor_put_digits(body, meas.ready_sec % 1000U, 3U);
	len += sdi12_sensor_put_digits(&body[len], meas.n_values % ((width == 2U) ? 100U : 10U),
				       width);

	return sdi12_sensor_respond(sensor, body, len, false);
}

/* Section 4.4.8.1. A continuous measurement answers with the values themselves,
 * formatted the way the Send Data commands format them.
 */
static int sdi12_sensor_read_continuous(struct sdi12_sensor *sensor, uint8_t index, bool crc)
{
	struct sdi12_measurement meas = {0};
	int ret;

	ret = sdi12_sensor_begin(sensor, SDI12_SENSOR_REQUEST_CONTINUOUS, index, crc, &meas);
	if (ret != 0) {
		return ret;
	}

	ret = sdi12_sensor_collect(sensor);
	if (ret != 0) {
		return ret;
	}

	return sdi12_sensor_send_values(sensor);
}

static size_t sdi12_sensor_put_field(char *out, const char *field, size_t width)
{
	size_t n = MIN(strlen(field), width);

	memcpy(out, field, n);
	memset(&out[n], ' ', width - n);

	return width;
}

/* Section 4.4.2. The fields are fixed width and padded with spaces. */
static int sdi12_sensor_send_id(struct sdi12_sensor *sensor)
{
	const struct sdi12_id *id = sensor->id;
	char body[2U + 8U + 6U + 3U + sizeof(id->optional)];
	size_t len = 0U;

	body[len] = (char)('0' + (id->version_major % 10U));
	len++;
	body[len] = (char)('0' + (id->version_minor % 10U));
	len++;

	len += sdi12_sensor_put_field(&body[len], id->vendor, 8U);
	len += sdi12_sensor_put_field(&body[len], id->model, 6U);
	len += sdi12_sensor_put_field(&body[len], id->sensor_version, 3U);
	len += sdi12_sensor_put_field(&body[len], id->optional, strlen(id->optional));

	return sdi12_sensor_respond(sensor, body, len, false);
}

static int sdi12_sensor_change_address(struct sdi12_sensor *sensor, char addr)
{
	char previous = sensor->addr;
	int ret;

	if (sensor->api->store_address == NULL || !sdi12_addr_valid(addr)) {
		return -ENOTSUP;
	}

	sensor->addr = addr;

	/* Table 8 wants the new address alone, which the response already
	 * carries as its address character.
	 */
	ret = sdi12_sensor_respond(sensor, NULL, 0U, false);
	if (ret != 0) {
		sensor->addr = previous;

		return ret;
	}

	/* Section 4.4.4 excuses the sensor from answering for a second after
	 * the response so that it can reach its non-volatile memory, so the
	 * write goes after the response rather than into its 15 ms budget.
	 */
	if (sensor->api->store_address(sensor, addr) != 0) {
		LOG_WRN("address '%c' was not stored, staying at '%c'", addr, previous);
		sensor->addr = previous;
	}

	return 0;
}

static int sdi12_sensor_extended(struct sdi12_sensor *sensor, const char *body)
{
	char rsp[CONFIG_SDI12_BUFFER_SIZE];
	int ret;

	if (sensor->api->extended == NULL) {
		return -ENOTSUP;
	}

	rsp[0] = '\0';

	ret = sensor->api->extended(sensor, body, rsp, sizeof(rsp));
	if (ret != 0) {
		return ret;
	}

	return sdi12_sensor_respond(sensor, rsp, strlen(rsp), false);
}

/**
 * @brief Answer one command addressed to this sensor.
 *
 * @param body Command body, without the address and without the @c '!'.
 */
/**
 * @brief Split the CRC request and the index out of a measurement command
 *
 * @param body Command body after the address, starting at the command letter
 * @param indexed True for the letters that carry their index even at zero
 * @param crc Destination of the CRC request
 * @param index Destination of the measurement index
 *
 * @retval 0 Success
 * @retval -ENOTSUP The body is not a measurement command
 */
static int sdi12_sensor_split_measure(const char *body, bool indexed, bool *crc, uint8_t *index)
{
	size_t len = strlen(body);
	size_t pos = 1U;

	*crc = (len > pos) && (body[pos] == 'C');
	if (*crc) {
		pos++;
	}

	if (len == pos) {
		*index = 0U;

		return indexed ? -ENOTSUP : 0;
	}

	if (len != pos + 1U || !IN_RANGE(body[pos], '0', '9')) {
		return -ENOTSUP;
	}

	*index = (uint8_t)(body[pos] - '0');

	return 0;
}

static int sdi12_sensor_dispatch(struct sdi12_sensor *sensor, const char *body)
{
	enum sdi12_sensor_request request;
	size_t len = strlen(body);
	uint8_t index;
	bool crc;

	/* Acknowledge Active and Address Query both answer with the address
	 * alone (sections 4.4.1 and 4.4.3).
	 */
	if (len == 0U) {
		return sdi12_sensor_respond(sensor, body, 0U, false);
	}

	switch (body[0]) {
	case 'I':
		if (len != 1U) {
			return -ENOTSUP;
		}

		return sdi12_sensor_send_id(sensor);

	case 'A':
		if (len != 2U) {
			return -ENOTSUP;
		}

		return sdi12_sensor_change_address(sensor, body[1]);

	case 'V':
		if (len != 1U) {
			return -ENOTSUP;
		}

		return sdi12_sensor_start_measurement(sensor, SDI12_SENSOR_REQUEST_VERIFY, 0U,
						      false);

	case 'M':
	case 'C':
		if (sdi12_sensor_split_measure(body, false, &crc, &index) != 0) {
			return -ENOTSUP;
		}

		request = (body[0] == 'M') ? SDI12_SENSOR_REQUEST_MEASURE
					   : SDI12_SENSOR_REQUEST_CONCURRENT;

		return sdi12_sensor_start_measurement(sensor, request, index, crc);

	case 'R':
		if (sdi12_sensor_split_measure(body, true, &crc, &index) != 0) {
			return -ENOTSUP;
		}

		return sdi12_sensor_read_continuous(sensor, index, crc);

	case 'D':
		if (len != 2U || body[1] < '0' || body[1] > '9' || sensor->n_values == 0U) {
			return -ENOTSUP;
		}

		if (body[1] == '0') {
			int ret = sdi12_sensor_collect(sensor);

			if (ret != 0) {
				return ret;
			}
		}

		return sdi12_sensor_send_values(sensor);

	case 'X':
		return sdi12_sensor_extended(sensor, &body[1]);

	default:
		return -ENOTSUP;
	}
}

/**
 * @brief Collect one command from the line.
 *
 * @return Length of the command without its @c '!', or a negative errno.
 *         -EAGAIN means the line stayed quiet.
 */
static int sdi12_sensor_receive(struct sdi12_sensor *sensor, char *cmd, size_t size,
				k_timeout_t timeout)
{
	k_timeout_t wait = timeout;
	size_t len = 0U;

	while (len < size - 1U) {
		uint8_t c;
		int ret = sdi12_transport_read(sensor->bus->transport, &c, 1U, wait);

		if (ret < 0) {
			return ret;
		}

		if (ret == 0) {
			return -EAGAIN;
		}

		/* Section 4.2 keeps commands printable, so a null character is
		 * a break that arrived while the previous command was still
		 * being waited for. Start the command over.
		 */
		if (c == 0U) {
			len = 0U;
			wait = timeout;

			continue;
		}

		wait = SDI12_SENSOR_CHAR_TIMEOUT;

		if (c == (uint8_t)'!') {
			cmd[len] = '\0';
			sdi12_bus_mark_activity(sensor->bus);

			return (int)len;
		}

		cmd[len] = (char)c;
		len++;
	}

	return -ENOSPC;
}

static void sdi12_sensor_serve(struct sdi12_sensor *sensor)
{
	char cmd[CONFIG_SDI12_BUFFER_SIZE];

	/* Commands keep arriving without a further break for as long as the
	 * line does not stay marking past the limit of section 7.1.
	 */
	while (sensor->running) {
		int ret = sdi12_sensor_receive(sensor, cmd, sizeof(cmd), SDI12_SENSOR_IDLE);

		if (ret < 0) {
			return;
		}

		if (ret == 0) {
			continue;
		}

		if (cmd[0] == SDI12_ADDR_QUERY) {
			if (ret != 1) {
				continue;
			}
		} else if (cmd[0] != sensor->addr) {
			continue;
		}

		ret = sdi12_sensor_dispatch(sensor, &cmd[1]);
		if (ret != 0) {
			LOG_DBG("command '%s' refused (%d)", cmd, ret);
		}
	}
}

static void sdi12_sensor_task(void *p1, void *p2, void *p3)
{
	struct sdi12_sensor *sensor = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (sensor->running) {
		/* The poll holds the bus so that a measurement finishing in
		 * another context cannot drive the transport in parallel.
		 */
		k_mutex_lock(&sensor->bus->lock, K_FOREVER);

		if (sdi12_transport_wait_break(sensor->bus->transport, SDI12_SENSOR_POLL) == 0) {
			sdi12_sensor_serve(sensor);
		}

		k_mutex_unlock(&sensor->bus->lock);
	}
}

int sdi12_sensor_start(struct sdi12_sensor *sensor)
{
	int ret;

	if (sensor == NULL || sensor->bus == NULL || sensor->api == NULL || sensor->id == NULL ||
	    sensor->api->start == NULL || sensor->api->collect == NULL ||
	    sensor->decimals > SDI12_DECIMALS_MAX || !sdi12_addr_valid(sensor->addr)) {
		return -EINVAL;
	}

	if (sdi12_sensor_running != NULL) {
		return -EBUSY;
	}

	ret = sdi12_transport_wait_break(sensor->bus->transport, K_NO_WAIT);
	if (ret == -ENOSYS) {
		LOG_ERR("transport cannot detect a break");
		return ret;
	}

	sensor->n_values = 0U;
	sensor->n_sent = 0U;
	sensor->pending = false;
	sensor->running = true;
	sdi12_sensor_running = sensor;

	k_thread_create(&sdi12_sensor_thread, sdi12_sensor_stack,
			K_KERNEL_STACK_SIZEOF(sdi12_sensor_stack), sdi12_sensor_task, sensor, NULL,
			NULL, CONFIG_SDI12_SENSOR_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&sdi12_sensor_thread, "sdi12_sensor");

	return 0;
}

int sdi12_sensor_stop(struct sdi12_sensor *sensor)
{
	if (sensor == NULL || sensor != sdi12_sensor_running) {
		return -EINVAL;
	}

	sensor->running = false;
	(void)k_thread_join(&sdi12_sensor_thread, K_FOREVER);
	sdi12_sensor_running = NULL;

	return 0;
}

int sdi12_sensor_notify_ready(struct sdi12_sensor *sensor)
{
	int ret;

	if (sensor == NULL || sensor != sdi12_sensor_running) {
		return -EINVAL;
	}

	if (!sensor->pending) {
		return -EALREADY;
	}

	/* Section 4.4.7 forbids the sensor to drive the line between its
	 * response to a concurrent measurement and its response to the Send
	 * Data command that follows. Section 4.4.8.1 leaves a continuous
	 * measurement nothing to announce.
	 */
	if (sensor->request != SDI12_SENSOR_REQUEST_MEASURE &&
	    sensor->request != SDI12_SENSOR_REQUEST_VERIFY) {
		return 0;
	}

	k_mutex_lock(&sensor->bus->lock, K_FOREVER);

	ret = sdi12_sensor_respond(sensor, NULL, 0U, false);
	if (ret == 0) {
		/* Section 7.1 lets the recorder issue the Send Data command
		 * without a break for as long as the service request stays
		 * within the marking limit.
		 */
		sdi12_sensor_serve(sensor);
	}

	k_mutex_unlock(&sensor->bus->lock);

	return ret;
}
