/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 *
 * Regression coverage for the RAM backend's raw byte stream ring.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_output.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/ztest.h>

#define RAM_SIZE        CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE
#define LOG_RAM_MAGIC   0x314d524cU
#define LOG_RAM_VERSION 3U

/* Internal symbols used by the test-only hooks in log_backend_ram.c. */
struct log_backend_ram_dump_buffer {
	uint32_t magic;
	uint8_t version;
	uint8_t format;
	uint8_t reserved[2];
	uint32_t size;
	uint32_t input;
	uint32_t output;
	uint32_t dropped;
	uint8_t data[RAM_SIZE];
};

extern struct log_backend_ram_dump_buffer log_backend_ram_dump;

LOG_MODULE_REGISTER(log_backend_ram_test, LOG_LEVEL_INF);

void log_backend_ram_test_reset(void);
void log_backend_ram_test_commit(const uint8_t *payload, size_t len);
void log_backend_ram_test_dropped(uint32_t cnt);

static uint8_t stream_byte(uint32_t pos)
{
	return log_backend_ram_dump.data[pos & (RAM_SIZE - 1U)];
}

ZTEST(log_backend_ram, test_dump_header)
{
	log_backend_ram_test_reset();

	zassert_equal(log_backend_ram_dump.magic, LOG_RAM_MAGIC);
	zassert_equal(log_backend_ram_dump.version, LOG_RAM_VERSION);
	zassert_equal(log_backend_ram_dump.format, LOG_OUTPUT_TEXT);
	zassert_equal(log_backend_ram_dump.size, RAM_SIZE);
	for (size_t i = 0; i < sizeof(log_backend_ram_dump.reserved); i++) {
		zassert_equal(log_backend_ram_dump.reserved[i], 0U);
	}
	zassert_equal(log_backend_ram_dump.input, 0U);
	zassert_equal(log_backend_ram_dump.output, 0U);
	zassert_equal(log_backend_ram_dump.dropped, 0U);
}

ZTEST(log_backend_ram, test_overflow_drops_oldest_bytes)
{
	uint8_t first[400];
	uint8_t second[200];

	memset(first, 'A', sizeof(first));
	memset(second, 'B', sizeof(second));

	log_backend_ram_test_reset();

	log_backend_ram_test_commit(first, sizeof(first));
	zassert_equal(log_backend_ram_dump.input, sizeof(first));
	zassert_equal(log_backend_ram_dump.output, 0U);

	/*
	 * 400 + 200 bytes exceed the 512-byte ring: the oldest 88 bytes of
	 * 'A' must be discarded and the remaining 312 'A' bytes followed by
	 * 200 'B' bytes must read back contiguously across the ring wrap.
	 */
	log_backend_ram_test_commit(second, sizeof(second));
	zassert_equal(log_backend_ram_dump.input, sizeof(first) + sizeof(second));
	zassert_equal(log_backend_ram_dump.output, sizeof(first) + sizeof(second) - RAM_SIZE);
	zassert_equal(log_backend_ram_dump.input - log_backend_ram_dump.output, RAM_SIZE);

	for (size_t i = 0; i < sizeof(first) - 88U; i++) {
		zassert_equal(stream_byte(log_backend_ram_dump.output + i), 'A',
			      "oldest retained byte changed at %zu", i);
	}
	for (size_t i = 0; i < sizeof(second); i++) {
		zassert_equal(stream_byte(log_backend_ram_dump.output + 312U + i), 'B',
			      "newest byte changed at %zu", i);
	}
}

ZTEST(log_backend_ram, test_dropped_counter)
{
	log_backend_ram_test_reset();

	log_backend_ram_test_dropped(7U);
	zassert_equal(log_backend_ram_dump.dropped, 7U);
	zassert_equal(log_backend_ram_dump.input, 0U);
	zassert_equal(log_backend_ram_dump.output, 0U);
}

static bool ram_ring_contains(const char *needle)
{
	char text[RAM_SIZE + 1];
	size_t used = 0U;

	for (uint32_t pos = log_backend_ram_dump.output;
	     pos < log_backend_ram_dump.input && used < RAM_SIZE; pos++) {
		text[used++] = (char)stream_byte(pos);
	}
	text[used] = '\0';

	return strstr(text, needle) != NULL;
}

ZTEST(log_backend_ram, test_log_message_lands_in_ring)
{
	log_backend_ram_test_reset();
	LOG_INF("ram backend end-to-end 42");
	log_flush();

	zassert_true(ram_ring_contains("ram backend end-to-end 42"),
		     "formatted log message missing from RAM ring");
}

ZTEST_SUITE(log_backend_ram, NULL, NULL, NULL, NULL, NULL);
