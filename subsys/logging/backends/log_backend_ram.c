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
 * ## Dump layout (experimental, not a stable ABI yet)
 *
 *   struct log_backend_ram_dump_buffer log_backend_ram_dump
 *
 * Header and data live in one contiguous .bss object, so a reader needs one
 * symbol. All multi-byte fields use the target's byte order. The header is 32
 * bytes and the data area starts at offset 32:
 *
 *   offset  size  field
 *   0       4     magic        LOG_RAM_MAGIC (0x314d524c; "LRM1" on little-endian)
 *   4       1     version      LOG_RAM_VERSION (4)
 *   5       1     format       LOG_OUTPUT_TEXT (build-time selected format)
 *   6       2     reserved     zero
 *   8       4     size         data ring capacity in bytes
 *   12      4     input        bytes received from log_output into the ring
 *   16      4     output       bytes consumed by post-processing output consumer
 *   20      4     overwritten  bytes lost to overflow (evicted or skipped input)
 *   24      4     dropped      messages dropped by the logging core before backend
 *   28      4     head         physical data[] index of oldest retained byte
 *   32      size  data         byte ring holding the formatted output stream
 *
 * `input`, `output`, `overwritten` and `dropped` are unsigned 32-bit counters
 * that wrap modulo 2^32. `input` counts bytes accepted from log_output;
 * `output` counts bytes actually taken out of the ring by a post-processing
 * consumer (currently the optional mock consumer, later a real export
 * interface); `overwritten` counts bytes not retained because the ring was
 * full before the consumer took them (oldest bytes evicted, or the skipped
 * prefix when a single input is larger than the ring capacity); `dropped`
 * counts messages dropped by the logging core before reaching this backend
 * (reported through the backend dropped callback in deferred mode, zero in
 * immediate mode).
 *
 * The number of retained bytes is:
 *
 *   (uint32_t)(input - output - overwritten)   (range 0..size)
 *
 * `head` is the physical index in `data[]` of the oldest retained byte; it is
 * updated on every consume/overwrite and is valid whenever retained > 0.
 * Retained byte `i` (0 <= i < retained) is at:
 *
 *   data[(head + i) % size]
 *
 * The ring capacity does not have to be a power of two; `head` avoids deriving
 * the physical position from wrapped counters. The byte stream itself is the
 * formatted output stream produced by log_output; this backend adds no record
 * framing or length headers.
 *
 * The dump header layout and stream format are experimental and may change
 * while additional output formats (for example dictionary or compressed
 * message storage) are added.
 *
 * ## Post-processing output and mock consumer
 *
 * The backend is capture-only by default (`CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER=n`):
 * `output` stays 0 and old bytes are only retired when the ring overwrites
 * them. For development and testing, `CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER`
 * enables a mock post-processing consumer. After each input append, if the
 * ring's free space is <= `CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER_FREE_THRESHOLD`, the
 * backend triggers the mock output handler. Its default mode (HALF) pretends
 * the consumer took half of the currently retained bytes, advancing `output`
 * and `head` and consuming the ring front; the NONE mode leaves bytes in place
 * so tests can exercise overflow/overwrite behavior. The mock is not a real
 * runtime export API; a future consumer will update `output`/`head` the same
 * way when it takes bytes from the ring.
 *
 * ## Concurrency and formatting buffers
 *
 * Deferred mode: process() runs in the logging thread. log_output formats into
 * a static staging buffer of `CONFIG_LOG_BACKEND_RAM_STAGING_BUFFER_SIZE` bytes
 * (never on the stack) and flushes chunks to ram_input(). Immediate mode:
 * process() runs synchronously in the caller's context, and log_output calls
 * ram_input() without a staging buffer (NULL/0 buffer). In both modes a short
 * ring_lock protects the ring_buf, header counters and head during input,
 * output and overwrite updates, without covering formatting. A context switch
 * during immediate-mode formatting can interleave output from concurrent log
 * calls, like other backends in immediate mode; users needing atomic output
 * can enable CONFIG_LOG_IMMEDIATE_CLEAN_OUTPUT.
 */

#include <stdbool.h>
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
#define LOG_RAM_VERSION 4U
#define LOG_RAM_FORMAT  ((uint8_t)CONFIG_LOG_BACKEND_RAM_OUTPUT_DEFAULT)

BUILD_ASSERT(CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE >= 512,
	     "CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE too small");
BUILD_ASSERT(CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE <= RING_BUFFER_MAX_SIZE,
	     "CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE exceeds ring_buf index range");
BUILD_ASSERT(LOG_RAM_FORMAT == LOG_OUTPUT_TEXT,
	     "only text output format is supported in this version");
#if IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)
BUILD_ASSERT(CONFIG_LOG_BACKEND_RAM_STAGING_BUFFER_SIZE <=
	     CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE,
	     "staging buffer must fit in the RAM log buffer");
#endif
#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
BUILD_ASSERT(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER_FREE_THRESHOLD <
	     CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE,
	     "mock consumer free-space threshold must be smaller than ring size");
#endif

struct log_backend_ram_dump_buffer {
	uint32_t magic;       /**< LOG_RAM_MAGIC. */
	uint8_t version;      /**< Header layout version (LOG_RAM_VERSION). */
	uint8_t format;       /**< Stored build-time selected LOG_OUTPUT_* value. */
	uint8_t reserved[2];  /**< Zero; room for future flags. */
	uint32_t size;        /**< Data ring capacity in bytes. */
	uint32_t input;       /**< Bytes received from log_output into the ring. */
	uint32_t output;      /**< Bytes consumed by post-processing output consumer. */
	uint32_t overwritten; /**< Bytes lost to overflow (evicted or skipped input). */
	uint32_t dropped;     /**< Logging-core dropped messages (deferred only). */
	uint32_t head;        /**< Physical data[] index of oldest retained byte. */
	uint8_t data[CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE];
};

BUILD_ASSERT(offsetof(struct log_backend_ram_dump_buffer, data) == 32U,
	     "unexpected RAM log dump header layout");

struct log_backend_ram_dump_buffer log_backend_ram_dump;
static struct ring_buf ram_ring;
static struct k_spinlock ring_lock;

#if IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)
static uint8_t log_ram_out_buf[CONFIG_LOG_BACKEND_RAM_STAGING_BUFFER_SIZE];
#endif

#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
static bool ram_mock_consume_half = IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER_MODE_HALF);
#endif

#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
static uint32_t ram_retained_bytes(void)
{
	return log_backend_ram_dump.input - log_backend_ram_dump.output -
	       log_backend_ram_dump.overwritten;
}
#endif

static void ram_advance_head_locked(uint32_t count)
{
	uint32_t head = log_backend_ram_dump.head + count;

	if (head >= log_backend_ram_dump.size) {
		head -= log_backend_ram_dump.size;
	}
	log_backend_ram_dump.head = head;
}

/* Retire bytes from the oldest end of the ring: consumed by output or overwritten. */
static void ram_retire_locked(uint32_t count, bool overwritten)
{
	if (count == 0U) {
		return;
	}

	ring_buf_consume(&ram_ring, count);
	ram_advance_head_locked(count);
	if (overwritten) {
		log_backend_ram_dump.overwritten += count;
	} else {
		log_backend_ram_dump.output += count;
	}
}

static void ram_init_locked(void)
{
	log_backend_ram_dump.version = LOG_RAM_VERSION;
	log_backend_ram_dump.format = LOG_RAM_FORMAT;
	log_backend_ram_dump.reserved[0] = 0U;
	log_backend_ram_dump.reserved[1] = 0U;
	log_backend_ram_dump.size = CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE;
	log_backend_ram_dump.input = 0U;
	log_backend_ram_dump.output = 0U;
	log_backend_ram_dump.overwritten = 0U;
	log_backend_ram_dump.dropped = 0U;
	log_backend_ram_dump.head = 0U;
	ring_buf_init(&ram_ring, CONFIG_LOG_BACKEND_RAM_BUFFER_SIZE, log_backend_ram_dump.data);
	log_backend_ram_dump.magic = LOG_RAM_MAGIC;
}

/*
 * Append raw input bytes. Caller holds ring_lock.
 *
 * The common path pre-evicts exactly the bytes that do not fit in one step and
 * then writes the whole input with one ring_buf_put(). If a single input is
 * larger than the ring capacity, only its newest capacity bytes are retained.
 */
static void ram_write_locked(const uint8_t *data, size_t len)
{
	uint32_t capacity = ring_buf_capacity_get(&ram_ring);
	uint32_t space;
	uint32_t written;

	if (len == 0U) {
		return;
	}

	if (len > capacity) {
		size_t skip = len - capacity;
		uint32_t stored = ring_buf_size_get(&ram_ring);

		if (stored > 0U) {
			ram_retire_locked(stored, true);
		}
		log_backend_ram_dump.overwritten += (uint32_t)skip;
		log_backend_ram_dump.input += (uint32_t)len;
		data += skip;
		len = capacity;
		written = ring_buf_put(&ram_ring, data, capacity);
		__ASSERT_NO_MSG(written == capacity);
		return;
	}

	space = capacity - ring_buf_size_get(&ram_ring);
	if (len > space) {
		ram_retire_locked((uint32_t)len - space, true);
	}

	written = ring_buf_put(&ram_ring, data, (uint32_t)len);
	__ASSERT_NO_MSG(written == len);
	log_backend_ram_dump.input += written;
}

#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
static void ram_mock_output_locked(void)
{
	uint32_t retained;
	uint32_t count;

	if (!ram_mock_consume_half) {
		return;
	}

	retained = ram_retained_bytes();
	count = retained / 2U;
	if (count > 0U) {
		ram_retire_locked(count, false);
	}
}
#endif

/* Triggered after each input append when a post-processing consumer is in use. */
static void ram_output_notify_locked(void)
{
#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
	if (ring_buf_space_get(&ram_ring) <= CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER_FREE_THRESHOLD) {
		ram_mock_output_locked();
	}
#endif
}

static void ram_write(const uint8_t *data, size_t len)
{
	k_spinlock_key_t key;

	if (len == 0U) {
		return;
	}

	key = k_spin_lock(&ring_lock);
	ram_write_locked(data, len);
	ram_output_notify_locked();
	k_spin_unlock(&ring_lock, key);
}

static int ram_input(uint8_t *data, size_t length, void *ctx)
{
	ARG_UNUSED(ctx);

	ram_write(data, length);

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
	k_spinlock_key_t key;

	ARG_UNUSED(backend);

	key = k_spin_lock(&ring_lock);
	ram_init_locked();
	k_spin_unlock(&ring_lock, key);
}

#if defined(CONFIG_ZTEST)
/* Test-only hooks; not used by the backend itself. */
void log_backend_ram_test_reset(void)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&ring_lock);
	memset(&log_backend_ram_dump, 0, sizeof(log_backend_ram_dump));
	ram_init_locked();
	k_spin_unlock(&ring_lock, key);
}

void log_backend_ram_test_write(const uint8_t *payload, size_t len)
{
	ram_write(payload, len);
}

uint32_t log_backend_ram_test_ring_size(void)
{
	k_spinlock_key_t key;
	uint32_t size;

	key = k_spin_lock(&ring_lock);
	size = ring_buf_size_get(&ram_ring);
	k_spin_unlock(&ring_lock, key);

	return size;
}

#if IS_ENABLED(CONFIG_LOG_BACKEND_RAM_MOCK_CONSUMER)
void log_backend_ram_test_set_mock_consume_half(bool enable)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&ring_lock);
	ram_mock_consume_half = enable;
	k_spin_unlock(&ring_lock, key);
}
#endif
#endif

static void panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);

	/* The backend has no separate queued or export state to flush. In
	 * deferred mode log_output may still hold the unflushed tail of the
	 * message being formatted in the static staging buffer; panic() cannot
	 * recover it, so a fatal crash can truncate the last message. The
	 * logging core drains queued messages through process() after calling
	 * panic().
	 */
}

static void process(const struct log_backend *const backend, union log_msg_generic *msg_in)
{
	struct log_output_control_block cb = {0};
#if IS_ENABLED(CONFIG_LOG_MODE_DEFERRED)
	const struct log_output out = {
		.func = ram_input,
		.control_block = &cb,
		.buf = log_ram_out_buf,
		.size = sizeof(log_ram_out_buf),
	};
#else
	const struct log_output out = {
		.func = ram_input,
		.control_block = &cb,
		.buf = NULL,
		.size = 0U,
	};
#endif
	uint32_t flags = log_backend_std_get_flags();

	ARG_UNUSED(backend);

	log_format_func_t_get(LOG_RAM_FORMAT)(&out, &msg_in->log, flags);
}

static const struct log_backend_api log_backend_ram_api = {
	.process = process,
	.panic = panic,
	.init = init,
	.dropped = IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE) ? NULL : dropped,
};

LOG_BACKEND_DEFINE(log_backend_ram, log_backend_ram_api, true);
