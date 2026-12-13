/*
 * Copyright (c) 2020 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(gdbstub);

#include <zephyr/sys/util.h>

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/toolchain.h>
#include <sys/types.h>

#include <zephyr/debug/gdbstub.h>
#include "gdbstub_backend.h"

/* +1 is for the NULL character added during receive */
#define GDB_PACKET_SIZE     (CONFIG_GDBSTUB_BUF_SZ + 1)

/* GDB remote serial protocol does not define errors value properly
 * and handle all error packets as the same the code error is not
 * used. There are informal values used by others gdbstub
 * implementation, like qemu. Lets use the same here.
 */
#define GDB_ERROR_GENERAL   "E01"
#define GDB_ERROR_MEMORY    "E14"
#define GDB_ERROR_OVERFLOW  "E22"
/* Ends the LLDB qRegisterInfo scan */
#define GDB_ERROR_REG_INFO  "E45"

/* The whole system is one process for LLDB */
#define GDB_LLDB_PID        1

/* Times the QStartNoAckMode reply is sent before staying in ack mode */
#define GDB_NAK_RETRIES     3

/* Binary data escape: '}' followed by the byte XORed with 0x20 */
#define GDB_ESCAPE_CHAR     '}'
#define GDB_ESCAPE_XOR      0x20U

static bool not_first_start;
static bool no_ack;

/* Number of memory regions */
__weak const size_t gdb_mem_num_regions;

/* Fall-back memory region array */
__weak const struct gdb_mem_region gdb_mem_region_array[1];

/**
 * Given a starting address and length of a memory block, find a memory
 * region descriptor from the memory region array where the memory block
 * fits inside the memory region.
 *
 * @param addr Starting address of the memory block
 * @param len  Length of the memory block
 *
 * @return Pointer to the memory region description if found.
 *         NULL if not found.
 */
static inline const
struct gdb_mem_region *find_memory_region(const uintptr_t addr, const size_t len)
{
	const struct gdb_mem_region *r, *ret = NULL;
	unsigned int idx;

	for (idx = 0; idx < gdb_mem_num_regions; idx++) {
		r = &gdb_mem_region_array[idx];

		if ((addr >= r->start) && (addr <= r->end) &&
		    ((len == 0U) || ((len - 1U) <= (r->end - addr)))) {
			ret = r;
			break;
		}
	}

	return ret;
}

bool gdb_mem_can_read(const uintptr_t addr, const size_t len, uint8_t *align)
{
	bool ret = false;
	const struct gdb_mem_region *r;

	if (gdb_mem_num_regions == 0) {
		/*
		 * No region is defined.
		 * Assume memory access is not restricted, and there is
		 * no alignment requirement.
		 */
		*align = 1;
		ret = true;
	} else {
		r = find_memory_region(addr, len);
		if (r != NULL) {
			if ((r->attributes & GDB_MEM_REGION_READ) ==
			    GDB_MEM_REGION_READ) {
				if (r->alignment > 0) {
					*align = r->alignment;
				} else {
					*align = 1;
				}
				ret = true;
			}
		}
	}

	if (ret) {
		ret = arch_gdb_mem_can_read(addr, len);
	}

	return ret;
}

bool gdb_mem_can_write(const uintptr_t addr, const size_t len, uint8_t *align)
{
	bool ret = false;
	const struct gdb_mem_region *r;

	if (gdb_mem_num_regions == 0) {
		/*
		 * No region is defined.
		 * Assume memory access is not restricted, and there is
		 * no alignment requirement.
		 */
		*align = 1;
		ret = true;
	} else {
		r = find_memory_region(addr, len);
		if (r != NULL) {
			if ((r->attributes & GDB_MEM_REGION_WRITE) ==
			    GDB_MEM_REGION_WRITE) {
				if (r->alignment > 0) {
					*align = r->alignment;
				} else {
					*align = 1;
				}

				ret = true;
			}
		}
	}

	if (ret) {
		ret = arch_gdb_mem_can_write(addr, len);
	}

	return ret;
}

size_t gdb_bin2hex(const uint8_t *buf, size_t buflen, char *hex, size_t hexlen)
{
	/* The loop below writes exactly 2 * buflen characters (indices
	 * 0 .. 2*buflen-1). The previous `(hexlen + 1) < buflen * 2` check was
	 * off by one and admitted hexlen == 2*buflen-1, writing one past the
	 * destination.
	 */
	if (hexlen < buflen * 2) {
		return 0;
	}

	for (size_t i = 0; i < buflen; i++) {
		if (hex2char(buf[i] >> 4, &hex[2 * i]) < 0) {
			return 0;
		}
		if (hex2char(buf[i] & 0xf, &hex[2 * i + 1]) < 0) {
			return 0;
		}
	}

	return 2 * buflen;
}

__weak
int arch_gdb_add_breakpoint(struct gdb_ctx *ctx, uint8_t type,
			    uintptr_t addr, uint32_t kind)
{
	return -2;
}

__weak
int arch_gdb_remove_breakpoint(struct gdb_ctx *ctx, uint8_t type,
			       uintptr_t addr, uint32_t kind)
{
	return -2;
}

__weak
void arch_gdb_post_memory_write(uintptr_t addr, size_t len, uint8_t align)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(len);
	ARG_UNUSED(align);
}

__weak bool arch_gdb_mem_can_read(uintptr_t addr, size_t len)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(len);

	return true;
}

__weak bool arch_gdb_mem_can_write(uintptr_t addr, size_t len)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(len);

	return true;
}

__weak
size_t arch_gdb_reg_info(uint32_t regno, char *buf, size_t buflen)
{
	ARG_UNUSED(regno);
	ARG_UNUSED(buf);
	ARG_UNUSED(buflen);

	return 0;
}

__weak
size_t arch_gdb_host_info(char *buf, size_t buflen)
{
	ARG_UNUSED(buf);
	ARG_UNUSED(buflen);

	return 0;
}

__weak
uint32_t arch_gdb_num_watchpoints(void)
{
	return 0;
}

__weak
size_t arch_gdb_stop_info(struct gdb_ctx *ctx, char *buf, size_t buflen)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(buf);
	ARG_UNUSED(buflen);

	return 0;
}

__weak
void arch_gdb_resume_signal(struct gdb_ctx *ctx, uint8_t sig)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(sig);
}

__weak
void arch_gdb_detach(void)
{
}

/**
 * Add preamble and termination to the given data.
 *
 * It returns 0 if the packet was acknowledged, -2 on a negative
 * acknowledgment, -1 otherwise.
 */
static int gdb_send_packet(const uint8_t *data, size_t len)
{
	uint8_t buf[2];
	uint8_t checksum = 0;
	uint8_t ch;

	/* Send packet start */
	z_gdb_putchar('$');

	/* Send packet data and calculate checksum */
	while (len-- > 0) {
		checksum += *data;
		z_gdb_putchar(*data++);
	}

	/* Send the checksum */
	z_gdb_putchar('#');

	if (gdb_bin2hex(&checksum, 1, buf, sizeof(buf)) == 0) {
		return -1;
	}

	z_gdb_putchar(buf[0]);
	z_gdb_putchar(buf[1]);

	if (no_ack) {
		return 0;
	}

	ch = z_gdb_getchar();
	if (ch == '+') {
		return 0;
	}

	if (ch == '-') {
		return -2;
	}

	/* Just got an invalid response */
	return -1;
}

/**
 * Receives one whole GDB packet.
 *
 * @retval  0 Success
 * @retval -1 Checksum error
 * @retval -2 Incoming packet too large
 */
static int gdb_get_packet(uint8_t *buf, size_t buf_len, size_t *len)
{
	uint8_t ch = '0';
	uint8_t expected_checksum, checksum = 0;
	uint8_t checksum_buf[2];

	/* Wait for packet start */
	checksum = 0;

	/* wait for the start character, ignore the rest */
	while (ch != '$') {
		ch = z_gdb_getchar();
	}

	*len = 0;
	/* Read until receive '#' */
	while (true) {
		ch = z_gdb_getchar();

		if (ch == '#') {
			break;
		}

		/* Only put into buffer if not full */
		if (*len < (buf_len - 1)) {
			buf[*len] = ch;
		}

		checksum += ch;
		(*len)++;
	}

	if (*len >= (buf_len - 1)) {
		LOG_DBG("Packet too large. Got %zu but only has %zu", *len, (buf_len - 1));
		/* Drain checksum to keep RX stream aligned with GDB RSP framing */
		(void)z_gdb_getchar();
		(void)z_gdb_getchar();
		/* NACK packet */
		if (!no_ack) {
			z_gdb_putchar('-');
		}
		return -2;
	}

	buf[*len] = '\0';

	/* Get checksum now */
	checksum_buf[0] = z_gdb_getchar();
	checksum_buf[1] = z_gdb_getchar();

	if (hex2bin(checksum_buf, 2, &expected_checksum, 1) == 0) {
		return -1;
	}

	/* Verify checksum */
	if (checksum != expected_checksum) {
		LOG_DBG("Bad checksum. Got 0x%x but was expecting: 0x%x",
			checksum, expected_checksum);
		/* NACK packet */
		if (!no_ack) {
			z_gdb_putchar('-');
		}
		return -1;
	}

	/* ACK packet */
	if (!no_ack) {
		z_gdb_putchar('+');
	}

	return 0;
}

/* Read memory byte-by-byte */
static inline int gdb_mem_read_unaligned(uint8_t *buf, size_t buf_len,
					 uintptr_t addr, size_t len)
{
	uint8_t data;
	size_t pos, count = 0;

	/* Read from system memory */
	for (pos = 0; pos < len; pos++) {
		data = *(uint8_t *)(addr + pos);
		count += gdb_bin2hex(&data, 1, buf + count, buf_len - count);
	}

	return count;
}

/* Read memory with alignment constraint */
static inline int gdb_mem_read_aligned(uint8_t *buf, size_t buf_len,
				       uintptr_t addr, size_t len,
				       uint8_t align)
{
	/*
	 * Memory bus cannot do byte-by-byte access and
	 * each access must be aligned.
	 */
	size_t read_sz, pos;
	size_t remaining = len;
	uint8_t *mem_ptr;
	size_t count = 0;
	int ret;

	union {
		uint32_t u32;
		uint8_t b8[4];
	} data;

	/* Max alignment */
	if (align > 4) {
		ret = -1;
		goto out;
	}

	/* Round down according to alignment. */
	mem_ptr = UINT_TO_POINTER(ROUND_DOWN(addr, align));

	/*
	 * Figure out how many bytes to skip (pos) and how many
	 * bytes to read at the beginning of aligned memory access.
	 */
	pos = addr & (align - 1);
	read_sz = MIN(len, align - pos);

	/* Loop till there is nothing more to read. */
	while (remaining > 0) {
		data.u32 = *(uint32_t *)mem_ptr;

		/*
		 * Read read_sz bytes from memory and
		 * convert the binary data into hexadecimal.
		 */
		count += gdb_bin2hex(&data.b8[pos], read_sz,
				     buf + count, buf_len - count);

		remaining -= read_sz;
		if (remaining > align) {
			read_sz = align;
		} else {
			read_sz = remaining;
		}

		/* Read the next aligned datum. */
		mem_ptr += align;

		/*
		 * Any memory accesses after the first one are
		 * aligned by design. So there is no need to skip
		 * any bytes.
		 */
		pos = 0;
	};

	ret = count;

out:
	return ret;
}

/**
 * Read data from a given memory address and length.
 *
 * @return Number of bytes read from memory, or -1 if error
 */
static int gdb_mem_read(uint8_t *buf, size_t buf_len,
			uintptr_t addr, size_t len)
{
	uint8_t align;
	int ret;

	/*
	 * Make sure there is enough space in the output
	 * buffer for hexadecimal representation.
	 */
	if ((len * 2) > buf_len) {
		ret = -1;
		goto out;
	}

	if (!gdb_mem_can_read(addr, len, &align)) {
		ret = -1;
		goto out;
	}

	if (align > 1) {
		ret = gdb_mem_read_aligned(buf, buf_len,
					   addr, len,
					   align);
	} else {
		ret = gdb_mem_read_unaligned(buf, buf_len,
					     addr, len);
	}

out:
	return ret;
}

/* Write memory byte-by-byte */
static int gdb_mem_write_unaligned(const uint8_t *buf, uintptr_t addr,
				   size_t len)
{
	for (size_t i = 0; i < len; i++) {
		((uint8_t *)addr)[i] = buf[i];
	}

	return (int)len;
}

/* Write memory with alignment constraint */
static int gdb_mem_write_aligned(const uint8_t *buf, uintptr_t addr,
				 size_t len, uint8_t align)
{
	size_t pos, write_sz;
	uint8_t *mem_ptr;
	int ret;
	size_t remaining = len;

	union {
		uint32_t u32;
		uint8_t b8[4];
	} data;

	/* Max alignment */
	if (align > 4) {
		ret = -1;
		goto out;
	}

	/*
	 * Round down according to alignment.
	 * Read the data (of aligned size) first
	 * as we need to do read-modify-write.
	 */
	mem_ptr = UINT_TO_POINTER(ROUND_DOWN(addr, align));
	data.u32 = *(uint32_t *)mem_ptr;

	/*
	 * Figure out how many bytes to skip (pos) and how many
	 * bytes to write at the beginning of aligned memory access.
	 */
	pos = addr & (align - 1);
	write_sz = MIN(len, align - pos);

	/* Loop till there is nothing more to write. */
	while (remaining > 0) {
		memcpy(&data.b8[pos], buf, write_sz);
		buf += write_sz;

		remaining -= write_sz;
		if (remaining > align) {
			write_sz = align;
		} else {
			write_sz = remaining;
		}

		/* Write data to memory */
		*(uint32_t *)mem_ptr = data.u32;

		if (remaining > 0) {
			/* Point to the next aligned datum. */
			mem_ptr += align;

			if (write_sz != align) {
				/*
				 * Since we are not writing a full aligned datum,
				 * we need to do read-modify-write. Hence reading
				 * it here before the next memcpy().
				 */
				data.u32 = *(uint32_t *)mem_ptr;
			}
		}

		/*
		 * Any memory accesses after the first one are
		 * aligned by design. So there is no need to skip
		 * any bytes.
		 */
		pos = 0;
	};

	ret = (int)len;

out:
	return ret;
}

/**
 * Write binary data to a given memory address and length.
 *
 * @return Number of bytes written to memory, or -1 if error
 */
static int gdb_mem_write(const uint8_t *buf, uintptr_t addr,
			 size_t len)
{
	uint8_t align;
	int ret;

	if (!gdb_mem_can_write(addr, len, &align)) {
		ret = -1;
		goto out;
	}

	if (align > 1) {
		ret = gdb_mem_write_aligned(buf, addr, len, align);
	} else {
		ret = gdb_mem_write_unaligned(buf, addr, len);
	}


	arch_gdb_post_memory_write(addr, len, align);

out:
	return ret;
}

/**
 * Send a stop reply packet "T <signal> [key:value;]..."
 */
static int gdb_send_exception(struct gdb_ctx *ctx, uint8_t *buf, size_t len)
{
	uint8_t exception = ctx->exception;
	size_t size;

#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:%s exception=0x%x\n", __func__, exception);
#endif

	*buf = 'T';
	size = gdb_bin2hex(&exception, 1, buf + 1, len - 1);
	if (size == 0) {
		return -1;
	}

	/* Related to 'T' */
	size++;

	size += arch_gdb_stop_info(ctx, (char *)buf + size, len - size);

	return gdb_send_packet(buf, size);
}

static bool gdb_cmd_is(const uint8_t *buf, const char *cmd)
{
	return strncmp((const char *)buf, cmd, strlen(cmd)) == 0;
}

static void gdb_send_str(const char *str)
{
	gdb_send_packet((const uint8_t *)str, strlen(str));
}

static bool gdb_qsupported(uint8_t *buf, size_t len, enum gdb_loop_state *next_state)
{
	if (!gdb_cmd_is(buf, "qSupported")) {
		return false;
	}

	snprintf((char *)buf, len, "PacketSize=%x;QStartNoAckMode+;vContSupported+%s",
		 CONFIG_GDBSTUB_BUF_SZ - 1,
		 (gdb_mem_num_regions > 0) ? ";qXfer:memory-map:read+" : "");
	gdb_send_str((const char *)buf);
	return true;
}

/* Window of a qXfer reply */
struct gdb_xfer {
	char *out;
	size_t offset;
	size_t len;
	size_t pos;
	size_t n;
};

static void gdb_xfer_add(struct gdb_xfer *x, const char *str)
{
	for (; *str != '\0'; str++) {
		if ((x->pos >= x->offset) && (x->n < x->len)) {
			x->out[x->n] = *str;
			x->n++;
		}
		x->pos++;
	}
}

#define GDB_MEM_MAP_ENTRY "<memory type=\"%s\" start=\"0x%" PRIxPTR "\" length=\"0x%llx\"/>"

/* The format string, with two hex digits per byte of start and length */
#define GDB_MEM_MAP_ENTRY_SZ \
	(sizeof(GDB_MEM_MAP_ENTRY) + (2U * (sizeof(uintptr_t) + sizeof(unsigned long long))))

/* qXfer:memory-map:read::offset,length */
static bool gdb_qxfer_memory_map(uint8_t *buf, size_t len)
{
	static const char prefix[] = "qXfer:memory-map:read::";
	struct gdb_xfer x;
	char entry[GDB_MEM_MAP_ENTRY_SZ];
	char *ptr;

	if (!gdb_cmd_is(buf, prefix) || (gdb_mem_num_regions == 0)) {
		return false;
	}

	x.offset = strtoul((const char *)buf + sizeof(prefix) - 1, &ptr, 16);
	if (*ptr != ',') {
		gdb_send_str(GDB_ERROR_GENERAL);
		return true;
	}

	/* Room for the 'm' or 'l' prefix and the terminating NUL */
	x.len = MIN(strtoul(ptr + 1, NULL, 16), len - 2);
	x.out = (char *)buf + 1;
	x.pos = 0;
	x.n = 0;

	gdb_xfer_add(&x, "<?xml version=\"1.0\"?><memory-map>");
	for (size_t i = 0; i < gdb_mem_num_regions; i++) {
		const struct gdb_mem_region *r = &gdb_mem_region_array[i];

		if ((r->attributes & GDB_MEM_REGION_READ) == 0U) {
			continue;
		}

		snprintf(entry, sizeof(entry), GDB_MEM_MAP_ENTRY,
			 ((r->attributes & GDB_MEM_REGION_WRITE) != 0U) ? "ram" : "rom",
			 r->start, (unsigned long long)r->end - r->start + 1ULL);
		gdb_xfer_add(&x, entry);
	}
	gdb_xfer_add(&x, "</memory-map>");

	/* 'm': more data follows, 'l': last chunk */
	buf[0] = (x.pos > (x.offset + x.n)) ? 'm' : 'l';
	gdb_send_packet(buf, x.n + 1);
	return true;
}

/* qRegisterInfo<regno> */
static bool gdb_qreginfo(uint8_t *buf, size_t len)
{
	static const char prefix[] = "qRegisterInfo";
	const char *num = (const char *)buf + sizeof(prefix) - 1;
	uint32_t regno;
	char *end;
	size_t n = 0;

	if (!gdb_cmd_is(buf, prefix)) {
		return false;
	}

	regno = strtoul(num, &end, 16);
	if ((end != num) && (*end == '\0')) {
		n = arch_gdb_reg_info(regno, (char *)buf, len);
	}

	if (n == 0) {
		gdb_send_str(GDB_ERROR_REG_INFO);
	} else {
		gdb_send_packet(buf, n);
	}

	return true;
}

/* qHostInfo and qProcessInfo */
static bool gdb_qhostinfo(uint8_t *buf, size_t len)
{
	static const char pid[] = "pid:" STRINGIFY(GDB_LLDB_PID) ";";
	size_t n = 0;
	size_t m;

	if (gdb_cmd_is(buf, "qProcessInfo")) {
		n = sizeof(pid) - 1;
		memcpy(buf, pid, n);
	} else if (gdb_cmd_is(buf, "qHostInfo")) {
		/* No pid prefix */
	} else {
		return false;
	}

	m = arch_gdb_host_info((char *)buf + n, len - n);
	gdb_send_packet(buf, (m == 0) ? 0 : (n + m));

	return true;
}

/* qMemoryRegionInfo:addr, from the memory region array */
static bool gdb_qmeminfo(uint8_t *buf, size_t len)
{
	static const char prefix[] = "qMemoryRegionInfo:";
	const struct gdb_mem_region *r;
	unsigned long long val;
	uintptr_t addr;
	char *ptr;

	if (!gdb_cmd_is(buf, prefix)) {
		return false;
	}

	if (gdb_mem_num_regions == 0) {
		gdb_send_packet(NULL, 0);
		return true;
	}

	/* An address past the address space ends the LLDB region scan */
	val = strtoull((const char *)buf + sizeof(prefix) - 1, &ptr, 16);
	if ((*ptr != '\0') || ((uintptr_t)val != val)) {
		gdb_send_str(GDB_ERROR_MEMORY);
		return true;
	}

	addr = (uintptr_t)val;
	r = find_memory_region(addr, 1U);
	if (r != NULL) {
		snprintf((char *)buf, len,
			 "start:%" PRIxPTR ";size:%llx;permissions:%s%s%s;",
			 r->start, (unsigned long long)r->end - r->start + 1ULL,
			 ((r->attributes & GDB_MEM_REGION_READ) != 0U) ? "r" : "",
			 ((r->attributes & GDB_MEM_REGION_WRITE) != 0U) ? "w" : "",
			 ((r->attributes & GDB_MEM_REGION_EXEC) != 0U) ? "x" : "");
	} else {
		/* Unmapped up to the next region or the end of the address space */
		unsigned long long size = (unsigned long long)UINTPTR_MAX - addr + 1ULL;

		for (size_t i = 0; i < gdb_mem_num_regions; i++) {
			if (gdb_mem_region_array[i].start > addr) {
				size = MIN(size, gdb_mem_region_array[i].start - addr);
			}
		}

		snprintf((char *)buf, len, "start:%" PRIxPTR ";size:%llx;", addr, size);
	}

	gdb_send_str((const char *)buf);
	return true;
}

/* Packets only LLDB sends */
static bool gdb_lldb_q_packet(uint8_t *buf, size_t len)
{
	if (gdb_qreginfo(buf, len)) {
		return true;
	}

	if (gdb_qhostinfo(buf, len)) {
		return true;
	}

	if (gdb_qmeminfo(buf, len)) {
		return true;
	}

	if (gdb_cmd_is(buf, "qWatchpointSupportInfo")) {
		snprintf((char *)buf, len, "num:%" PRIu32 ";", arch_gdb_num_watchpoints());
		gdb_send_str((const char *)buf);
		return true;
	}

	return false;
}

static void gdb_q_packet(uint8_t *buf, size_t len, enum gdb_loop_state *next_state)
{
	if (gdb_qsupported(buf, len, next_state)) {
		return;
	}

	if (IS_ENABLED(CONFIG_GDBSTUB_LLDB)) {
		if (gdb_lldb_q_packet(buf, len)) {
			return;
		}
	}

	if (gdb_qxfer_memory_map(buf, len)) {
		return;
	}

	if (gdb_cmd_is(buf, "QStartNoAckMode")) {
		int ret = -1;

		/*
		 * This reply is still acknowledged. Resend it on a negative
		 * acknowledgment, and stop acking only once the debugger has.
		 */
		for (int i = 0; i < GDB_NAK_RETRIES; i++) {
			ret = gdb_send_packet((const uint8_t *)"OK", 2);
			if (ret != -2) {
				break;
			}
		}
		no_ack = (ret == 0);
		return;
	}

	gdb_send_packet(NULL, 0);
}

/* Resume on a c, C<sig>, s or S<sig> action. Returns false on any other action. */
static bool gdb_resume(struct gdb_ctx *ctx, const uint8_t *action, enum gdb_loop_state *state)
{
	uint8_t sig = 0;

	switch (action[0]) {
	case 'C':
		__fallthrough;
	case 'S':
		sig = (uint8_t)strtoul((const char *)action + 1, NULL, 16);
		break;
	case 'c':
		__fallthrough;
	case 's':
		break;
	default:
		return false;
	}

	arch_gdb_resume_signal(ctx, sig);

	if ((action[0] == 's') || (action[0] == 'S')) {
		arch_gdb_step();
	} else {
		arch_gdb_continue();
	}

	*state = GDB_LOOP_CONTINUE;
	return true;
}

/* Remove all breakpoints and resume. The next stop waits for a new debugger. */
static void gdb_detach(struct gdb_ctx *ctx, enum gdb_loop_state *state)
{
	arch_gdb_detach();
	not_first_start = false;
	no_ack = false;
	(void)gdb_resume(ctx, (const uint8_t *)"c", state);
}

static void gdb_v_packet(struct gdb_ctx *ctx, uint8_t *buf, size_t len,
			 enum gdb_loop_state *next_state)
{
	ARG_UNUSED(len);

	if (gdb_cmd_is(buf, "vCont?")) {
		gdb_send_str("vCont;c;C;s;S");
		return;
	}

	/* Apply the first action to all threads */
	if (gdb_cmd_is(buf, "vCont;")) {
		if (gdb_resume(ctx, buf + sizeof("vCont;") - 1, next_state)) {
			return;
		}
	}

	gdb_send_packet(NULL, 0);
}

/* Unescape X packet data in place, returns its length or -1 */
static int gdb_unescape(uint8_t *data, size_t len)
{
	size_t n = 0;
	size_t i = 0;

	while (i < len) {
		if (data[i] == GDB_ESCAPE_CHAR) {
			i++;
			if (i == len) {
				return -1;
			}
			data[n] = data[i] ^ GDB_ESCAPE_XOR;
		} else {
			data[n] = data[i];
		}
		i++;
		n++;
	}

	return (int)n;
}

/**
 * Synchronously communicate with gdb on the host
 */
int z_gdb_main_loop(struct gdb_ctx *ctx)
{
	/* 'static' modifier is intentional so the buffer
	 * is not declared inside running stack, which may
	 * not have enough space.
	 */
	static uint8_t buf[GDB_PACKET_SIZE];
	enum gdb_loop_state state;

	state = GDB_LOOP_RECEIVING;

	/* Only send exception if this is not the first
	 * GDB break.
	 */
	if (not_first_start) {
		gdb_send_exception(ctx, buf, sizeof(buf));
	} else {
		not_first_start = true;
	}

#define CHECK_ERROR(condition)			\
	{					\
		if ((condition)) {		\
			state = GDB_LOOP_ERROR;	\
			break;			\
		}				\
	}

#define CHECK_SYMBOL(c)					\
	{							\
		CHECK_ERROR(ptr == NULL || *ptr != (c));	\
		ptr++;						\
	}

#define CHECK_UINT(arg)							\
	{								\
		arg = strtoul((const char *)ptr, (char **)&ptr, 16);	\
		CHECK_ERROR(ptr == NULL);				\
	}

	while (state == GDB_LOOP_RECEIVING) {
		uint8_t *ptr;
		size_t data_len, pkt_len;
		uintptr_t addr;
		uint32_t type;
		int ret;

		ret = gdb_get_packet(buf, sizeof(buf), &pkt_len);
		if ((ret == -1) || (ret == -2)) {
			/*
			 * Send error and wait for next packet.
			 *
			 * -1: Checksum error.
			 * -2: Packet too big.
			 */
			gdb_send_packet(GDB_ERROR_GENERAL, 3);
			continue;
		}

		if (pkt_len == 0) {
			continue;
		}

		ptr = buf;

#ifdef CONFIG_GDBSTUB_TRACE
		printk("gdbstub:%s got '%c'(0x%x) command\n", __func__, *ptr, *ptr);
#endif

		switch (*ptr++) {

		/**
		 * Read from the memory
		 * Format: m addr,length
		 */
		case 'm':
			CHECK_UINT(addr);
			CHECK_SYMBOL(',');
			CHECK_UINT(data_len);

			/* Read Memory */

			/*
			 * GDB ask the guest to read parameters when
			 * the user request backtrace. If the
			 * parameter is a NULL pointer this will cause
			 * a fault. Just send a packet informing that
			 * this address is invalid
			 */
			if (addr == 0L) {
				gdb_send_packet(GDB_ERROR_MEMORY, 3);
				break;
			}
			ret = gdb_mem_read(buf, sizeof(buf), addr, data_len);
			CHECK_ERROR(ret == -1);
			gdb_send_packet(buf, ret);
			break;

		/**
		 * Write to memory
		 * Format: M addr,length:val
		 */
		case 'M':
			CHECK_UINT(addr);
			CHECK_SYMBOL(',');
			CHECK_UINT(data_len);
			CHECK_SYMBOL(':');

			if (addr == 0L) {
				gdb_send_packet(GDB_ERROR_MEMORY, 3);
				break;
			}

			/* Write Memory */
			CHECK_ERROR((pkt_len - (size_t)(ptr - buf)) != (2U * data_len));
			CHECK_ERROR(hex2bin(ptr, 2 * data_len, ptr, data_len) != data_len);
			pkt_len = gdb_mem_write(ptr, addr, data_len);
			CHECK_ERROR(pkt_len == -1);
			gdb_send_packet("OK", 2);
			break;

		/**
		 * Write binary data to memory
		 * Format: X addr,length:data
		 */
		case 'X':
			CHECK_UINT(addr);
			CHECK_SYMBOL(',');
			CHECK_UINT(data_len);
			CHECK_SYMBOL(':');

			/* Allow the zero-length probe at address 0 */
			if ((addr == 0L) && (data_len != 0)) {
				gdb_send_str(GDB_ERROR_MEMORY);
				break;
			}

			ret = gdb_unescape(ptr, pkt_len - (size_t)(ptr - buf));
			CHECK_ERROR((ret < 0) || ((size_t)ret != data_len));

			/* The zero-length probe only checks that X is supported */
			if (data_len != 0) {
				CHECK_ERROR(gdb_mem_write(ptr, addr, data_len) == -1);
			}
			gdb_send_str("OK");
			break;

		/*
		 * Resume, ignoring the address
		 * Format: c [addr], C sig[;addr], s [addr], S sig[;addr]
		 */
		case 'c':
			__fallthrough;
		case 'C':
			__fallthrough;
		case 's':
			__fallthrough;
		case 'S':
			(void)gdb_resume(ctx, buf, &state);
			break;

		/* Detach */
		case 'D':
			gdb_send_str("OK");
			gdb_detach(ctx, &state);
			break;

		/*
		 * Read all registers
		 * Format: g
		 */
		case 'g':
			pkt_len = arch_gdb_reg_readall(ctx, buf, sizeof(buf));
			CHECK_ERROR(pkt_len == 0);
			gdb_send_packet(buf, pkt_len);
			break;

		/**
		 * Write the value of the CPU registers
		 * Format: G XX...
		 */
		case 'G':
			pkt_len = arch_gdb_reg_writeall(ctx, ptr, pkt_len - 1);
			CHECK_ERROR(pkt_len == 0);
			gdb_send_packet("OK", 2);
			break;

		/**
		 * Read the value of a register
		 * Format: p n
		 */
		case 'p':
			CHECK_UINT(addr);

			/* Read Register */
			pkt_len = arch_gdb_reg_readone(ctx, buf, sizeof(buf), addr);
			CHECK_ERROR(pkt_len == 0);
			gdb_send_packet(buf, pkt_len);
			break;

		/**
		 * Write data into a specific register
		 * Format: P register=value
		 */
		case 'P':
			CHECK_UINT(addr);
			CHECK_SYMBOL('=');

			pkt_len = arch_gdb_reg_writeone(ctx, ptr, strlen(ptr), addr);
			CHECK_ERROR(pkt_len == 0);
			gdb_send_packet("OK", 2);
			break;

		/*
		 * Breakpoints and Watchpoints
		 */
		case 'z':
			__fallthrough;
		case 'Z':
			CHECK_UINT(type);
			CHECK_SYMBOL(',');
			CHECK_UINT(addr);
			CHECK_SYMBOL(',');
			CHECK_UINT(data_len);

			if (buf[0] == 'Z') {
				ret = arch_gdb_add_breakpoint(ctx, type,
							      addr, data_len);
			} else if (buf[0] == 'z') {
				ret = arch_gdb_remove_breakpoint(ctx, type,
								 addr, data_len);
			}

			if (ret == -2) {
				/* breakpoint/watchpoint not supported */
				gdb_send_packet(NULL, 0);
			} else if (ret == -1) {
				state = GDB_LOOP_ERROR;
			} else {
				gdb_send_packet("OK", 2);
			}

			break;


		/* What cause the pause  */
		case '?':
			gdb_send_exception(ctx, buf, sizeof(buf));
			break;

		/* Query packets*/
		case 'q':
			__fallthrough;
		case 'Q':
			gdb_q_packet(buf, sizeof(buf), &state);
			break;

		/* v packets */
		case 'v':
			gdb_v_packet(ctx, buf, sizeof(buf), &state);
			break;

		/*
		 * Not supported action
		 */
		default:
			gdb_send_packet(NULL, 0);
			break;
		}

		/*
		 * If this is an recoverable error, send an error message to
		 * GDB and continue the debugging session.
		 */
		if (state == GDB_LOOP_ERROR) {
			gdb_send_packet(GDB_ERROR_GENERAL, 3);
			state = GDB_LOOP_RECEIVING;
		}
	}

#undef CHECK_ERROR
#undef CHECK_UINT
#undef CHECK_SYMBOL

	return 0;
}

int gdb_init(void)
{
#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:%s enter\n", __func__);
#endif
	if (z_gdb_backend_init() == -1) {
		LOG_ERR("Could not initialize gdbstub backend.");
		return -1;
	}

	arch_gdb_init();

#ifdef CONFIG_GDBSTUB_TRACE
	printk("gdbstub:%s exit\n", __func__);
#endif
	return 0;
}

#ifdef CONFIG_GDBSTUB_ENTER_IMMEDIATELY
#if defined(CONFIG_XTENSA) || defined(CONFIG_HEXAGON)
/*
 * Interrupt stacks are being setup during init and are not
 * available before POST_KERNEL. Xtensa needs to trigger
 * interrupts to get into GDB stub. So this can only be
 * initialized in POST_KERNEL, or else the interrupt would not be
 * using the correct interrupt stack and will result in
 * double exception.
 *
 * Hexagon's trap0 exit needs the ready queue, which POST_KERNEL sets up.
 */
SYS_INIT(gdb_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
#else
SYS_INIT(gdb_init, PRE_KERNEL_2, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
#endif
#endif
