/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Filip Stojanovic <filipembedded@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <stdbool.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/crc.h>

#define LOADER_MAGIC      0x52444c5aU /* "ZLDR" - ZephyrLoaDeR */
#define LOADER_BUF_SIZE   65536U
#define LOADER_CHUNK_SIZE 4096U

enum loader_cmd {
	LOADER_CMD_NONE = 0,
	LOADER_CMD_INFO,
	LOADER_CMD_ERASE,
	LOADER_CMD_WRITE,
	LOADER_CMD_READ,
	LOADER_CMD_CRC,
	LOADER_CMD_FINISH
};

struct loader_mailbox {
	uint32_t magic;
	uint32_t cmd;        /* set by the host - cleared by the loader */
	int32_t status;      /* result of the last command - 0 or -errno */
	uint32_t flash_size; /* in bytes */
	uint32_t jedec_id;   /* first ID byte LSB */
	uint32_t addr;
	uint32_t len;
	uint32_t crc;
	uint8_t buf[LOADER_BUF_SIZE];
};

/*
 * The host accesses this buffer through the debugger while the CPU
 * is stopped in loader_ready(). It is volatile because the compiler
 * cannot see these accesses.
 */
volatile struct loader_mailbox mailbox;

static const struct device *const flash = DEVICE_DT_GET(DT_ALIAS(ext_nor0));

/*
 * The host keeps a breakpoint here, the CPU stops when a command is done.
 * __noinline and the empty asm keep the compiler from removing the call.
 */
__noinline void loader_ready(void)
{
	__asm__ volatile("" ::: "memory");
}

static int cmd_info(void)
{
	uint64_t size;
	uint8_t id[3];
	int err;

	err = flash_get_size(flash, &size);
	if (err < 0) {
		return err;
	}

	err = flash_read_jedec_id(flash, id);
	if (err < 0) {
		return err;
	}

	mailbox.flash_size = size;
	mailbox.jedec_id = id[0] | (id[1] << 8) | (id[2] << 16);

	return 0;
}

static int cmd_erase(void)
{
	if (mailbox.len == 0) {
		return -EINVAL;
	}

	return flash_erase(flash, mailbox.addr, mailbox.len);
}

static int cmd_read(void)
{
	if (mailbox.len == 0 || mailbox.len > LOADER_BUF_SIZE) {
		return -EINVAL;
	}

	return flash_read(flash, mailbox.addr, (void *)&mailbox.buf, mailbox.len);
}

static int cmd_write(void)
{
	if (mailbox.len == 0 || mailbox.len > LOADER_BUF_SIZE) {
		return -EINVAL;
	}

	return flash_write(flash, mailbox.addr, (void *)&mailbox.buf, mailbox.len);
}

/* The host sets addr and len to the area it wants to check */
static int cmd_crc(void)
{
	if (mailbox.len == 0) {
		return -EINVAL;
	}

	uint32_t crc = 0;
	static uint8_t chunk[LOADER_CHUNK_SIZE];

	int err;
	uint32_t chunk_size;
	uint32_t chunk_addr = mailbox.addr;
	bool last_block = false;

	for (size_t consumed = 0; consumed < mailbox.len;) {
		if (mailbox.len - consumed < LOADER_CHUNK_SIZE) {
			/* this is the last block [0, LOADER_CHUNK_SIZE) */
			chunk_size = mailbox.len - consumed;
			consumed = mailbox.len;
			last_block = true;
		} else {
			chunk_size = LOADER_CHUNK_SIZE;
			consumed = consumed + chunk_size;
		}

		err = flash_read(flash, chunk_addr, chunk, chunk_size);
		if (err < 0) {
			return err;
		}

		crc = crc32_ieee_update(crc, chunk, chunk_size);

		if (!last_block) {
			chunk_addr = chunk_addr + LOADER_CHUNK_SIZE;
		} else {
			break;
		}
	}

	mailbox.crc = crc;

	return 0;
}

/*
 * Set once a reset of the flash chip is attempted. After a successful reset
 * the chip is back in its power-on mode (1-1-1), ready for the next program,
 * but the driver can no longer read or write it. After a failed one the mode
 * of the chip is unknown. Either way, no further flash commands are possible.
 */
static bool finished;

static int cmd_finish(void)
{
	finished = true;

	return flash_ex_op(flash, FLASH_EX_OP_RESET, 0, NULL);
}

static int cmd_run(enum loader_cmd cmd)
{
	if (!device_is_ready(flash)) {
		return -ENODEV;
	}

	if (finished) {
		return -ESHUTDOWN;
	}

	int err;

	switch (cmd) {
	case LOADER_CMD_INFO:
		err = cmd_info();
		break;
	case LOADER_CMD_ERASE:
		err = cmd_erase();
		break;
	case LOADER_CMD_READ:
		err = cmd_read();
		break;
	case LOADER_CMD_WRITE:
		err = cmd_write();
		break;
	case LOADER_CMD_CRC:
		err = cmd_crc();
		break;
	case LOADER_CMD_FINISH:
		err = cmd_finish();
		break;
	default:
		err = -ENOTSUP;
		break;
	}

	return err;
}

int main(void)
{
	mailbox.magic = LOADER_MAGIC;

	while (true) {
		uint32_t cmd;

		loader_ready();

		cmd = mailbox.cmd;
		if (cmd == LOADER_CMD_NONE) {
			continue;
		}

		mailbox.cmd = LOADER_CMD_NONE;
		mailbox.status = cmd_run(cmd);
	}
}
