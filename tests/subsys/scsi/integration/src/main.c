/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/disk/scsi_disk.h>
#include <zephyr/scsi/scsi.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define SECTOR_SIZE  512U
#define DISK_SECTORS 12288U
#define DISK_NAME    "SCSIINT"

struct integ_ctx {
	uint8_t image[DISK_SECTORS * SECTOR_SIZE];
	struct scsi_device sdev;
	struct device dev;
	struct scsi_disk disk;
};

static struct integ_ctx g_integ;

static void integ_set_illegal_request(struct scsi_xfer *xfer)
{
	xfer->status = SCSI_STATUS_CHECK_CONDITION;
	xfer->sense.len = 18U;
	xfer->sense.key = SCSI_SENSE_KEY_ILLEGAL_REQUEST;
	xfer->sense.asc = 0x20U;
	xfer->sense.ascq = 0U;
}

static int integ_scsi_exec(const struct device *dev, struct scsi_xfer *xfer)
{
	struct integ_ctx *ctx = CONTAINER_OF(dev, struct integ_ctx, dev);

	switch (xfer->cdb[0]) {
	case SCSI_OPCODE_TEST_UNIT_READY:
		if (xfer->dir != SCSI_DATA_NONE) {
			integ_set_illegal_request(xfer);
			return 0;
		}

		xfer->status = SCSI_STATUS_GOOD;
		return 0;
	case SCSI_OPCODE_INQUIRY:
		if (xfer->dir != SCSI_DATA_READ || xfer->data == NULL || xfer->data_len < 5U) {
			integ_set_illegal_request(xfer);
			return 0;
		}

		(void)memset(xfer->data, 0, xfer->data_len);
		xfer->status = SCSI_STATUS_GOOD;
		return 0;
	case SCSI_OPCODE_READ_CAPACITY_10:
		if (xfer->dir != SCSI_DATA_READ || xfer->data == NULL || xfer->data_len < 8U) {
			integ_set_illegal_request(xfer);
			return 0;
		}

		sys_put_be32(DISK_SECTORS - 1U, &((uint8_t *)xfer->data)[0]);
		sys_put_be32(SECTOR_SIZE, &((uint8_t *)xfer->data)[4]);
		xfer->status = SCSI_STATUS_GOOD;
		return 0;
	case SCSI_OPCODE_MODE_SENSE_6:
		if (xfer->dir != SCSI_DATA_READ || xfer->data == NULL || xfer->data_len < 4U) {
			integ_set_illegal_request(xfer);
			return 0;
		}

		(void)memset(xfer->data, 0, xfer->data_len);
		xfer->status = SCSI_STATUS_GOOD;
		return 0;
	case SCSI_OPCODE_READ_10: {
		const uint32_t lba = sys_get_be32(&xfer->cdb[2]);
		const uint32_t blocks = sys_get_be16(&xfer->cdb[7]);
		const uint32_t len = blocks * SECTOR_SIZE;

		if (xfer->cdb_len < 10U || xfer->dir != SCSI_DATA_READ ||
		    xfer->data == NULL || blocks == 0U || lba + blocks > DISK_SECTORS ||
		    xfer->data_len < len) {
			integ_set_illegal_request(xfer);
			return 0;
		}

		(void)memcpy(xfer->data, &ctx->image[lba * SECTOR_SIZE], len);
		xfer->status = SCSI_STATUS_GOOD;
		return 0;
	}
	case SCSI_OPCODE_WRITE_10: {
		const uint32_t lba = sys_get_be32(&xfer->cdb[2]);
		const uint32_t blocks = sys_get_be16(&xfer->cdb[7]);
		const uint32_t len = blocks * SECTOR_SIZE;

		if (xfer->cdb_len < 10U || xfer->dir != SCSI_DATA_WRITE ||
		    xfer->data == NULL || blocks == 0U || lba + blocks > DISK_SECTORS ||
		    xfer->data_len < len) {
			integ_set_illegal_request(xfer);
			return 0;
		}

		(void)memcpy(&ctx->image[lba * SECTOR_SIZE], xfer->data, len);
		xfer->status = SCSI_STATUS_GOOD;
		return 0;
	}
	default:
		integ_set_illegal_request(xfer);
		return 0;
	}
}

static const struct scsi_driver_api integ_scsi_api = {
	.exec = integ_scsi_exec,
};

static void integ_setup(struct integ_ctx *ctx)
{

	memset(ctx, 0, sizeof(*ctx));
	ctx->image[0] = 0xC3U;
	ctx->image[(DISK_SECTORS - 1U) * SECTOR_SIZE] = 0xD4U;

	zassert_ok(scsi_device_init(&ctx->sdev, &ctx->dev, &integ_scsi_api, 0U));
	zassert_ok(scsi_device_probe(&ctx->sdev));
	zassert_equal(SCSI_DEV_READY, ctx->sdev.state);
	zassert_equal(SECTOR_SIZE, ctx->sdev.block_size);
	zassert_equal(DISK_SECTORS, ctx->sdev.block_count);
}

ZTEST(scsi_integration, test_whole_lun_probe_register_rw)
{
	uint8_t buf[SECTOR_SIZE];
	uint32_t sector_count;
	uint32_t sector_size;

	integ_setup(&g_integ);
	g_integ.disk.lba_offset = 0U;
	g_integ.disk.sector_count = 0U;

	zassert_ok(scsi_disk_register(&g_integ.disk, &g_integ.sdev, DISK_NAME));

	zassert_ok(disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_COUNT, &sector_count));
	zassert_equal(DISK_SECTORS, sector_count);
	zassert_ok(disk_access_ioctl(DISK_NAME, DISK_IOCTL_GET_SECTOR_SIZE, &sector_size));
	zassert_equal(SECTOR_SIZE, sector_size);

	zassert_ok(disk_access_read(DISK_NAME, buf, 0U, 1U));
	zassert_equal(0xC3U, buf[0]);

	zassert_ok(disk_access_read(DISK_NAME, buf, DISK_SECTORS - 1U, 1U));
	zassert_equal(0xD4U, buf[0]);

	buf[0] = 0x3CU;
	zassert_ok(disk_access_write(DISK_NAME, buf, 0U, 1U));
	memset(buf, 0, sizeof(buf));
	zassert_ok(disk_access_read(DISK_NAME, buf, 0U, 1U));
	zassert_equal(0x3CU, buf[0]);

	scsi_device_mark_removed(&g_integ.sdev);
	scsi_disk_unregister(&g_integ.disk);

	zassert_equal(-ENODEV, scsi_disk_register(&g_integ.disk, &g_integ.sdev, DISK_NAME));
}

ZTEST(scsi_integration, test_unsupported_opcode_rejected)
{
	struct scsi_xfer xfer = {0};

	integ_setup(&g_integ);
	xfer.cdb[0] = 0xFFU;
	xfer.cdb_len = 6U;
	xfer.dir = SCSI_DATA_NONE;

	zassert_ok(integ_scsi_exec(&g_integ.dev, &xfer));
	zassert_equal(SCSI_STATUS_CHECK_CONDITION, xfer.status);
	zassert_equal(SCSI_SENSE_KEY_ILLEGAL_REQUEST, xfer.sense.key);
	zassert_equal(0x20U, xfer.sense.asc);
}

ZTEST(scsi_integration, test_malformed_read_rejected)
{
	struct scsi_xfer xfer = {0};
	uint8_t buf[SECTOR_SIZE];

	integ_setup(&g_integ);
	xfer.cdb[0] = SCSI_OPCODE_READ_10;
	xfer.cdb_len = 4U;
	xfer.dir = SCSI_DATA_READ;
	xfer.data = buf;
	xfer.data_len = sizeof(buf);

	zassert_ok(integ_scsi_exec(&g_integ.dev, &xfer));
	zassert_equal(SCSI_STATUS_CHECK_CONDITION, xfer.status);
}

ZTEST(scsi_integration, test_malformed_write_rejected)
{
	struct scsi_xfer xfer = {0};
	uint8_t buf[SECTOR_SIZE];

	integ_setup(&g_integ);
	xfer.cdb[0] = SCSI_OPCODE_WRITE_10;
	xfer.cdb_len = 4U;
	xfer.dir = SCSI_DATA_WRITE;
	xfer.data = buf;
	xfer.data_len = sizeof(buf);

	zassert_ok(integ_scsi_exec(&g_integ.dev, &xfer));
	zassert_equal(SCSI_STATUS_CHECK_CONDITION, xfer.status);
}

ZTEST_SUITE(scsi_integration, NULL, NULL, NULL, NULL, NULL);
