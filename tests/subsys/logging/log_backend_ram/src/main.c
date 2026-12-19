/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 *
 * Coverage for the RAM backend dump header, ring stream, overwrite path and
 * mock post-processing consumer.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/ztest.h>

#define RAM_SIZE        CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE
#define LOG_RAM_MAGIC   0x314d524cU
#define LOG_RAM_VERSION 4U

/* Internal symbols used by the test-only hooks in log_backend_ram.c. */
struct log_backend_ram_dump_buffer {
	uint32_t magic;
	uint8_t version;
	uint8_t format;
	uint8_t reserved[2];
	uint32_t size;
	uint32_t input;
	uint32_t output;
	uint32_t overwritten;
	uint32_t dropped;
	uint32_t head;
	uint8_t data[RAM_SIZE];
};

extern struct log_backend_ram_dump_buffer log_backend_ram_dump;

LOG_MODULE_REGISTER(log_backend_ram_test, LOG_LEVEL_INF);

void log_backend_ram_test_reset(void);
void log_backend_ram_test_write(const uint8_t *payload, size_t len);
uint32_t log_backend_ram_test_ring_size(void);

#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
void log_backend_ram_test_set_mock_consume_half(bool enable);
#endif

static uint32_t retained_bytes(void)
{
	return log_backend_ram_dump.input - log_backend_ram_dump.output -
	       log_backend_ram_dump.overwritten;
}

static uint8_t retained_byte(uint32_t idx)
{
	return log_backend_ram_dump.data[(log_backend_ram_dump.head + idx) % RAM_SIZE];
}

static void assert_ring_consistent(void)
{
	zassert_true(log_backend_ram_dump.head < RAM_SIZE);
	zassert_true(retained_bytes() <= RAM_SIZE);
	zassert_equal(log_backend_ram_test_ring_size(), retained_bytes());
}

ZTEST(log_backend_ram, test_backend_autostart)
{
	const struct log_backend *backend = log_backend_get_by_name("log_backend_ram");

	zassert_not_null(backend);
	zassert_true(backend->autostart);

	/* In deferred mode the logging thread performs z_log_init() asynchronously. */
	LOG_INF("ram backend autostart check");
	log_flush();

	zassert_true(backend->cb->initialized);
	zassert_true(backend->cb->active);
}

ZTEST(log_backend_ram, test_dump_header)
{
	log_backend_ram_test_reset();

	zassert_equal(offsetof(struct log_backend_ram_dump_buffer, data), 32U);
	zassert_equal(log_backend_ram_dump.magic, LOG_RAM_MAGIC);
	zassert_equal(log_backend_ram_dump.version, LOG_RAM_VERSION);
	zassert_equal(log_backend_ram_dump.format, LOG_OUTPUT_TEXT);
	zassert_equal(log_backend_ram_dump.size, RAM_SIZE);
	for (size_t i = 0; i < sizeof(log_backend_ram_dump.reserved); i++) {
		zassert_equal(log_backend_ram_dump.reserved[i], 0U);
	}
	zassert_equal(log_backend_ram_dump.input, 0U);
	zassert_equal(log_backend_ram_dump.output, 0U);
	zassert_equal(log_backend_ram_dump.overwritten, 0U);
	zassert_equal(log_backend_ram_dump.dropped, 0U);
	zassert_equal(log_backend_ram_dump.head, 0U);
}

ZTEST(log_backend_ram, test_overflow_drops_oldest_bytes)
{
	uint8_t first[RAM_SIZE];
	uint8_t second[64U];

	memset(first, 'A', sizeof(first));
	memset(second, 'B', sizeof(second));

	log_backend_ram_test_reset();

	log_backend_ram_test_write(first, sizeof(first));
	zassert_equal(log_backend_ram_dump.input, sizeof(first));
	zassert_equal(log_backend_ram_dump.output, 0U);
	zassert_equal(log_backend_ram_dump.overwritten, 0U);
	zassert_equal(retained_bytes(), RAM_SIZE);
	zassert_equal(log_backend_ram_dump.head, 0U);
	assert_ring_consistent();

	/*
	 * Filling the remaining 64 bytes forces 64 oldest bytes of 'A' to be
	 * discarded first; the ring then holds the last RAM_SIZE-64 'A' bytes
	 * followed by 64 'B' bytes.
	 */
	log_backend_ram_test_write(second, sizeof(second));
	zassert_equal(log_backend_ram_dump.input, RAM_SIZE + sizeof(second));
	zassert_equal(log_backend_ram_dump.output, 0U);
	zassert_equal(log_backend_ram_dump.overwritten, sizeof(second));
	zassert_equal(retained_bytes(), RAM_SIZE);
	zassert_equal(log_backend_ram_dump.head, sizeof(second));
	assert_ring_consistent();

	for (size_t i = 0; i < RAM_SIZE - sizeof(second); i++) {
		zassert_equal(retained_byte(i), 'A',
			      "oldest retained byte changed at %zu", i);
	}
	for (size_t i = 0; i < sizeof(second); i++) {
		zassert_equal(retained_byte(RAM_SIZE - sizeof(second) + i), 'B',
			      "newest byte changed at %zu", i);
	}
}

ZTEST(log_backend_ram, test_submission_larger_than_ring)
{
	uint8_t payload[RAM_SIZE + 32U];
	const uint32_t dropped_bytes = sizeof(payload) - RAM_SIZE;

	for (size_t i = 0; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(i * 3U + 1U);
	}

	log_backend_ram_test_reset();
	log_backend_ram_test_write(payload, sizeof(payload));

	zassert_equal(log_backend_ram_dump.input, sizeof(payload));
	zassert_equal(log_backend_ram_dump.output, 0U);
	zassert_equal(log_backend_ram_dump.overwritten, dropped_bytes);
	zassert_equal(retained_bytes(), RAM_SIZE);
	zassert_equal(log_backend_ram_dump.head, 0U);
	assert_ring_consistent();
	for (size_t i = 0; i < RAM_SIZE; i++) {
		zassert_equal(retained_byte(i), payload[dropped_bytes + i],
			      "retained byte mismatch at %zu", i);
	}
}

ZTEST(log_backend_ram, test_dropped_counter)
{
	const struct log_backend *backend = log_backend_get_by_name("log_backend_ram");

	zassert_not_null(backend);
	log_backend_ram_test_reset();

	if (IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
		zassert_is_null(backend->api->dropped);
		log_backend_dropped(backend, 7U);
		zassert_equal(log_backend_ram_dump.dropped, 0U);
	} else {
		zassert_not_null(backend->api->dropped);
		log_backend_dropped(backend, 7U);
		zassert_equal(log_backend_ram_dump.dropped, 7U);
	}
	zassert_equal(log_backend_ram_dump.input, 0U);
	zassert_equal(log_backend_ram_dump.output, 0U);
	zassert_equal(log_backend_ram_dump.overwritten, 0U);
	assert_ring_consistent();
}

static bool ram_ring_contains(const char *needle)
{
	char text[RAM_SIZE + 1];
	uint32_t retained = retained_bytes();
	size_t used = 0U;

	for (uint32_t i = 0U; i < retained && used < RAM_SIZE; i++) {
		text[used++] = (char)retained_byte(i);
	}
	text[used] = '\0';

	return strstr(text, needle) != NULL;
}

ZTEST(log_backend_ram, test_log_message_lands_in_ring)
{
	log_backend_ram_test_reset();
	LOG_INF("ram backend end-to-end 42");
	log_flush();

	zassert_equal(log_backend_ram_dump.format, LOG_OUTPUT_TEXT);
	zassert_true(ram_ring_contains("ram backend end-to-end 42"),
		     "formatted log message missing from RAM ring");
	assert_ring_consistent();
}

#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
ZTEST(log_backend_ram, test_mock_consumer_consumes_half)
{
	const uint32_t threshold = CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER_FREE_THRESHOLD;
	const uint32_t len = RAM_SIZE - threshold;
	uint8_t payload[RAM_SIZE];
	uint32_t taken;

	for (size_t i = 0; i < sizeof(payload); i++) {
		payload[i] = (uint8_t)(i * 5U + 7U);
	}

	log_backend_ram_test_reset();
	log_backend_ram_test_set_mock_consume_half(true);
	log_backend_ram_test_write(payload, len);

	/* Free space is exactly the threshold, so one mock output runs. */
	taken = len / 2U;
	zassert_equal(log_backend_ram_dump.input, len);
	zassert_equal(log_backend_ram_dump.output, taken);
	zassert_equal(log_backend_ram_dump.overwritten, 0U);
	zassert_equal(retained_bytes(), len - taken);
	zassert_equal(log_backend_ram_dump.head, taken % RAM_SIZE);
	assert_ring_consistent();
	for (size_t i = 0; i < len - taken; i++) {
		zassert_equal(retained_byte(i), payload[taken + i],
			      "retained byte mismatch at %zu", i);
	}
}

ZTEST(log_backend_ram, test_mock_consumer_none_allows_overwrite)
{
	uint8_t first[RAM_SIZE];
	uint8_t second[64U];

	memset(first, 'A', sizeof(first));
	memset(second, 'B', sizeof(second));

	log_backend_ram_test_reset();
	log_backend_ram_test_set_mock_consume_half(false);
	log_backend_ram_test_write(first, sizeof(first));
	log_backend_ram_test_write(second, sizeof(second));

	zassert_equal(log_backend_ram_dump.output, 0U);
	zassert_equal(log_backend_ram_dump.overwritten, sizeof(second));
	zassert_equal(retained_bytes(), RAM_SIZE);
	zassert_equal(log_backend_ram_dump.head, sizeof(second));
	assert_ring_consistent();
	for (size_t i = 0; i < sizeof(second); i++) {
		zassert_equal(retained_byte(RAM_SIZE - sizeof(second) + i), 'B',
			      "newest byte changed at %zu", i);
	}
}

ZTEST(log_backend_ram, test_mock_consumer_threshold_not_reached)
{
	const uint32_t threshold = CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER_FREE_THRESHOLD;
	const uint32_t len = RAM_SIZE - threshold - 1U;
	uint8_t payload[RAM_SIZE];

	if (threshold + 1U >= RAM_SIZE) {
		ztest_test_skip();
	}

	memset(payload, 'C', len);

	log_backend_ram_test_reset();
	log_backend_ram_test_set_mock_consume_half(true);
	log_backend_ram_test_write(payload, len);

	zassert_equal(log_backend_ram_dump.input, len);
	zassert_equal(log_backend_ram_dump.output, 0U);
	zassert_equal(log_backend_ram_dump.overwritten, 0U);
	zassert_equal(retained_bytes(), len);
	assert_ring_consistent();
}
#endif

static void ram_test_before(void *fixture)
{
	ARG_UNUSED(fixture);

#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
	/* Default to a stalled consumer; mock-specific tests enable it. */
	log_backend_ram_test_set_mock_consume_half(false);
#endif
	log_backend_ram_test_reset();
}

ZTEST_SUITE(log_backend_ram, NULL, NULL, ram_test_before, NULL, NULL);
