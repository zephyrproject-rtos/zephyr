/*
 * Copyright (c) 2021 IoT.bzh
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * RAM tracing backend — LINEAR and CIRCULAR modes.
 *
 * LINEAR (CONFIG_TRACING_BACKEND_RAM_MODE_LINEAR, default)
 *   Identical to the upstream implementation: append bytes until the
 *   buffer is full, then drop. The raw buffer is a valid CTF stream.
 *
 * CIRCULAR (CONFIG_TRACING_BACKEND_RAM_MODE_CIRCULAR)
 *   Flight-recorder mode. Each record is stored as:
 *
 *       [uint16_t LE length][length bytes of CTF payload]
 *
 *   When a record does not fit contiguously before the physical end of
 *   the buffer a PAD sentinel (two zero bytes) is written at head and
 *   the record is placed from offset 0. If fewer than 2 bytes remain
 *   before the end the gap is an implicit PAD (nothing written).
 *
 *   Invariant: ram_tracing_state.tail always points to the first byte
 *   of a live record (length > 0). PAD sentinels are consumed entirely
 *   during eviction so they never become the resting position of tail.
 *
 *   Requires CONFIG_TRACING_SYNC: each output() call must carry exactly
 *   one complete record (guaranteed by CTF_GATHER_FIELDS / tracing_format_raw_data).
 *
 *   Host reconstruction walks exactly used bytes from tail, skips PAD
 *   bytes at the physical end, and concatenates record payloads into a
 *   CTF channel file.
 *
 *   All state variables are written under the irq_lock already held by
 *   CTF_EVENT; no additional synchronisation is needed.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <string.h>
#include <tracing_core.h>
#include <tracing_buffer.h>
#include <tracing_backend.h>

#define RAM_SIZE ((uint32_t)CONFIG_RAM_TRACING_BUFFER_SIZE)

/*
 * Data buffer. Name and size are stable — existing debugger dump flows
 * (gdb "dump binary memory ram_tracing ...") work unchanged.
 */
uint8_t ram_tracing[CONFIG_RAM_TRACING_BUFFER_SIZE];

#if defined(CONFIG_TRACING_BACKEND_RAM_MODE_CIRCULAR)

#define RT_HDR 2U   /* bytes occupied by the length prefix */

/*
 * Exported state for debuggers and host reconstruction tools.
 * Layout is part of the dump contract — keep stable.
 *
 *   magic   : 0x31525452 ("RTR1" LE) — lets a debugger auto-locate the
 *             struct in a full memory dump without symbol information.
 *   size    : CONFIG_RAM_TRACING_BUFFER_SIZE
 *   head    : byte offset where the next record will be written
 *   tail    : byte offset of the oldest live record
 *   used    : live bytes in the ring (records + framing + pad gaps)
 *   wrapped : set to 1 the first time head wraps past the physical end
 */
struct ram_tracing_state {
	uint32_t magic;
	uint32_t size;
	uint32_t head;
	uint32_t tail;
	uint32_t used;
	uint8_t  wrapped;
};

struct ram_tracing_state ram_tracing_state = {
	.magic   = 0x31525452U,
	.size    = CONFIG_RAM_TRACING_BUFFER_SIZE,
	.head    = 0U,
	.tail    = 0U,
	.used    = 0U,
	.wrapped = 0U,
};

/*
 * Evict the single oldest record (or PAD gap) from the tail.
 * Hot-path: no division, no modulo. tail + len < 2*SIZE so one
 * conditional subtract is sufficient to wrap.
 */
static inline void rt_drop_oldest(void)
{
	uint32_t tail = ram_tracing_state.tail;
	uint32_t rem  = RAM_SIZE - tail;
	uint32_t len;

	if (rem < RT_HDR) {
		/* Implicit PAD: 0 or 1 stray bytes before physical end. */
		ram_tracing_state.used -= rem;
		ram_tracing_state.tail  = 0U;
		return;
	}

	len = (uint32_t)ram_tracing[tail] |
	      ((uint32_t)ram_tracing[tail + 1U] << 8);

	if (len == 0U) {
		/* Explicit PAD sentinel: skip dead space, wrap tail. */
		ram_tracing_state.used -= rem;
		ram_tracing_state.tail  = 0U;
	} else {
		uint32_t new_tail = tail + RT_HDR + len;

		ram_tracing_state.used -= RT_HDR + len;
		ram_tracing_state.tail  = (new_tail >= RAM_SIZE) ? 0U : new_tail;
	}
}

static void tracing_backend_ram_output(const struct tracing_backend *backend,
				       uint8_t *data, uint32_t length)
{
	uint32_t need;
	uint32_t contig;
	uint32_t consume;
	bool     pad;

	ARG_UNUSED(backend);

	if ((length == 0U) || (length > UINT16_MAX) || ((RT_HDR + length) > RAM_SIZE)) {
		return;
	}

	/*
	 * contig  = contiguous bytes available before the physical end.
	 * pad     = record does not fit before physical end -> needs PAD.
	 * consume = bytes to reserve: record + any PAD gap.
	 *
	 * contig/pad/consume are fixed while head doesn't move; head only
	 * changes in the empty-ring rewind below, which also resets them.
	 */
	need    = RT_HDR + length;
	contig  = RAM_SIZE - ram_tracing_state.head;
	pad     = (contig < need);
	consume = need + (pad ? contig : 0U);

	/* Evict oldest records until there is room for consume bytes. */
	while ((RAM_SIZE - ram_tracing_state.used) < consume) {
		if (ram_tracing_state.used == 0U) {
			/* Ring drained but head is not at 0: rewind. */
			ram_tracing_state.head = 0U;
			ram_tracing_state.tail = 0U;
			contig  = RAM_SIZE;
			pad     = false;
			consume = need;
			break;
		}
		rt_drop_oldest();
	}

	/* Write PAD if the record does not fit contiguously before end. */
	if (pad) {
		if (contig >= RT_HDR) {
			ram_tracing[ram_tracing_state.head]      = 0U;
			ram_tracing[ram_tracing_state.head + 1U] = 0U;
		}
		ram_tracing_state.used   += contig;
		ram_tracing_state.head    = 0U;
		ram_tracing_state.wrapped = 1U;
	}

	/* Write length prefix then CTF payload. */
	ram_tracing[ram_tracing_state.head]      = (uint8_t)(length & 0xffU);
	ram_tracing[ram_tracing_state.head + 1U] = (uint8_t)(length >> 8);
	(void)memcpy(&ram_tracing[ram_tracing_state.head + RT_HDR], data, length);

	ram_tracing_state.head += need;
	ram_tracing_state.used += need;
	if (ram_tracing_state.head == RAM_SIZE) {
		ram_tracing_state.head = 0U;
		ram_tracing_state.wrapped = 1U;
	}
}

static void tracing_backend_ram_init(void)
{
	(void)memset(ram_tracing, 0, RAM_SIZE);

	ram_tracing_state.magic   = 0x31525452U;
	ram_tracing_state.size    = RAM_SIZE;
	ram_tracing_state.head    = 0U;
	ram_tracing_state.tail    = 0U;
	ram_tracing_state.used    = 0U;
	ram_tracing_state.wrapped = 0U;
}

#else /* CONFIG_TRACING_BACKEND_RAM_MODE_LINEAR — upstream behaviour */

static uint32_t pos;
static bool buffer_full;

static void tracing_backend_ram_output(const struct tracing_backend *backend,
				       uint8_t *data, uint32_t length)
{
	ARG_UNUSED(backend);

	if (buffer_full) {
		return;
	}

	if ((pos + length) > CONFIG_RAM_TRACING_BUFFER_SIZE) {
		buffer_full = true;
		return;
	}

	memcpy(ram_tracing + pos, data, length);
	pos += length;
}

static void tracing_backend_ram_init(void)
{
	memset(ram_tracing, 0, CONFIG_RAM_TRACING_BUFFER_SIZE);
	pos = 0;
	buffer_full = false;
}

#endif /* CONFIG_TRACING_BACKEND_RAM_MODE_CIRCULAR */

const struct tracing_backend_api tracing_backend_ram_api = {
	.init   = tracing_backend_ram_init,
	.output = tracing_backend_ram_output,
};

TRACING_BACKEND_DEFINE(tracing_backend_ram, tracing_backend_ram_api);
