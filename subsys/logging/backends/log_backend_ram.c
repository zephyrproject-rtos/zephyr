/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 *
 * Log backend that captures formatted log output in a RAM ring buffer.
 *
 * Why it exists: a core with no console device to spare (e.g. it gave its only
 * serial to another core) has no log output at all - not even the LOG_ERR trap
 * and fatal reports. The UART backend drives the console UART device and needs
 * CONFIG_UART_CONSOLE; there is nothing for a core without one, and such a core
 * then stops silently, leaving its log buffer as the only witness there is.
 *
 * It deliberately does not share the RAM console buffer (CONFIG_RAM_CONSOLE):
 * that one belongs to printk, which is the exception in Zephyr while logging is
 * the rule, and mixing the two leaves a dump unable to tell which line came
 * from where.
 *
 * ## Dump layout (what a debugger, monitor or host tool reads)
 *
 *   struct log_backend_ram_dump_buffer log_backend_ram_dump
 *
 * Header and data live in one contiguous object, so a tool reads one symbol:
 * the 24-byte header (magic, version, format, reserved, size, input, output,
 * dropped) followed immediately by the data area at byte offset 24. `format`
 * identifies the stored output format (LOG_OUTPUT_TEXT for now; future binary
 * or dictionary formats can use their LOG_OUTPUT_* value). The header is
 * runtime-initialized in .bss.
 *
 * The data area is a power-of-two byte ring holding the formatted text output
 * byte stream as produced by log_output; no record framing or length headers
 * are added. The byte at absolute position `p` sits at `data[p & (size - 1)]`.
 * `input` counts bytes written into the ring, `output` counts bytes retired
 * from its front: when the ring fills up, the oldest bytes are discarded to
 * make room, and a future consumer would advance `output` the same way.
 * `input - output` is the number of retained bytes, read from `output` up to
 * `input`. Because overwriting is byte-granular, `output` may point into the
 * middle of a line; an offline reader can show the raw bytes or skip to the
 * next newline and read from there. `dropped` counts messages dropped by the
 * logging core before they reached this backend.
 *
 * ## Concurrency and formatting buffers
 *
 * Deferred mode: process() runs in the logging thread. log_output formats into
 * a static scratch buffer (never on the stack) and flushes chunks to ram_out().
 * Immediate mode: process() runs synchronously in the caller's context, and
 * log_output calls ram_out() one character at a time as it formats; no scratch
 * buffer is needed here. In both modes a short ring_lock protects the ring_buf
 * and header counters during input/output updates, without covering formatting.
 * A context switch during immediate-mode formatting can interleave output from
 * concurrent log calls, like other backends in immediate mode; users needing
 * atomic output can enable CONFIG_LOG_IMMEDIATE_CLEAN_OUTPUT.
 */

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_backend_std.h>
#include <zephyr/logging/log_msg.h>
#include <zephyr/logging/log_output.h>

#define LOG_RAM_MAGIC   0x314d524cU /* "LRM1" */
#define LOG_RAM_VERSION 3U

/* Static log_output formatting buffer, used in deferred mode only. */
#define LOG_RAM_OUT_BUF_SIZE 256U

BUILD_ASSERT((CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE & (CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE - 1U)) == 0U,
	     "CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE must be a power of two");
BUILD_ASSERT(CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE >= 512,
	     "CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE too small");
BUILD_ASSERT(LOG_RAM_OUT_BUF_SIZE <= CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE,
	     "formatting buffer must fit in the RAM log buffer");

struct log_backend_ram_dump_buffer {
	uint32_t magic;      /**< LOG_RAM_MAGIC. */
	uint8_t version;     /**< Header layout version (LOG_RAM_VERSION). */
	uint8_t format;      /**< Stored output format (LOG_OUTPUT_*). */
	uint8_t reserved[2]; /**< Zero; room for future multi-core/block markers. */
	uint32_t size;       /**< Data ring size in bytes (power of two). */
	uint32_t input;      /**< Bytes ever written into the data ring. */
	uint32_t output;     /**< Bytes ever retired from the data ring front. */
	uint32_t dropped;    /**< Messages dropped by the logging core. */
	uint8_t data[CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE];
};

BUILD_ASSERT(offsetof(struct log_backend_ram_dump_buffer, data) == 24U,
	     "unexpected RAM log dump header layout");

struct log_backend_ram_dump_buffer log_backend_ram_dump;
static struct ring_buf ram_ring;
static struct k_spinlock ring_lock;

#if !IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)
static uint8_t log_ram_out_buf[LOG_RAM_OUT_BUF_SIZE];
#endif

/* Append raw output bytes, dropping the oldest bytes when the ring is full. */
static void ram_put(const uint8_t *data, size_t len)
{
	k_spinlock_key_t key;

	if (len == 0U) {
		return;
	}

	key = k_spin_lock(&ring_lock);

	while (len > 0U) {
		uint32_t space = ring_buf_space_get(&ram_ring);
		uint32_t chunk;
		uint32_t written;

		if (space == 0U) {
			uint32_t stored = ring_buf_size_get(&ram_ring);
			uint32_t drop = MIN((uint32_t)len, stored);

			if (drop == 0U) {
				break;
			}
			ring_buf_consume(&ram_ring, drop);
			log_backend_ram_dump.output += drop;
			space = ring_buf_space_get(&ram_ring);
		}

		chunk = MIN((uint32_t)len, space);
		written = ring_buf_put(&ram_ring, data, chunk);
		log_backend_ram_dump.input += written;
		data += written;
		len -= written;
	}

	k_spin_unlock(&ring_lock, key);
}

static int ram_out(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);

	ram_put(data, length);

	return (int)length;
}

static void dropped(const struct log_backend *const backend, uint32_t cnt)
{
	k_spinlock_key_t key;

	ARG_UNUSED(backend);

	key = k_spin_lock(&ring_lock);
	log_backend_ram_dump.dropped += cnt;
	k_spin_unlock(&ring_lock, key);
}

static void init(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);

	log_backend_ram_dump.magic = LOG_RAM_MAGIC;
	log_backend_ram_dump.version = LOG_RAM_VERSION;
	log_backend_ram_dump.format = LOG_OUTPUT_TEXT;
	log_backend_ram_dump.reserved[0] = 0U;
	log_backend_ram_dump.reserved[1] = 0U;
	log_backend_ram_dump.size = CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE;
	log_backend_ram_dump.input = 0U;
	log_backend_ram_dump.output = 0U;
	log_backend_ram_dump.dropped = 0U;
	ring_buf_init(&ram_ring, CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE, log_backend_ram_dump.data);
}

#if defined(CONFIG_ZTEST)
/* Test-only hooks; not used by the backend itself. */
void log_backend_ram_test_reset(void)
{
	memset(&log_backend_ram_dump, 0, sizeof(log_backend_ram_dump));
	init(NULL);
}

void log_backend_ram_test_commit(const uint8_t *payload, size_t len)
{
	ram_put(payload, len);
}

void log_backend_ram_test_dropped(uint32_t cnt)
{
	dropped(NULL, cnt);
}
#endif

static void panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);

	/* process() commits synchronously; there is no pending staging state. */
}

static void process(const struct log_backend *const backend, union log_msg_generic *msg_in)
{
	struct log_output_control_block cb = {0};
#if IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)
	const struct log_output out = {
		.func = ram_out,
		.control_block = &cb,
		.buf = NULL,
		.size = 0U,
	};
#else
	const struct log_output out = {
		.func = ram_out,
		.control_block = &cb,
		.buf = log_ram_out_buf,
		.size = sizeof(log_ram_out_buf),
	};
#endif
	uint32_t flags = log_backend_std_get_flags();

	ARG_UNUSED(backend);

	if (IS_ENABLED(CONFIG_LOG_CORE_ID_PREFIX)) {
		flags |= LOG_OUTPUT_FLAG_CORE;
	}

	log_output_msg_process(&out, &msg_in->log, flags);
}

static const struct log_backend_api log_backend_ram_api = {
	.process = process,
	.panic = panic,
	.init = init,
	.dropped = IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE) ? NULL : dropped,
};

LOG_BACKEND_DEFINE(log_backend_ram, log_backend_ram_api,
		   IS_ENABLED(CONFIG_LOG_BACKEND_RAM_AUTOSTART));
