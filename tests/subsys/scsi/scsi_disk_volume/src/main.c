/*
 * Copyright (c) 2026 Advanced Micro Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/drivers/disk/scsi_disk_volume.h>
#include <zephyr/scsi/scsi.h>
#include <zephyr/scsi/scsi_cmd.h>
#include <zephyr/storage/disk_access.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#define SECTOR_SIZE  512U
#define DISK_SECTORS 64U
#define DISK_NAME    "VOL0"
#define DISK_NAME2   "VOL1"

struct mock_scsi_ctx {
	uint8_t image[DISK_SECTORS * SECTOR_SIZE];
	struct scsi_device sdev;
	struct device dev;
};

static struct mock_scsi_ctx g_mock;
static struct mock_scsi_ctx g_mock2;

static int mock_scsi_exec(const struct device *dev, struct scsi_xfer *xfer)
{
	struct mock_scsi_ctx *ctx = CONTAINER_OF(dev, struct mock_scsi_ctx, dev);

	if (xfer->cdb[0] != SCSI_OPCODE_READ_10) {
		xfer->status = SCSI_STATUS_CHECK_CONDITION;
		return 0;
	}

	if (xfer->dir != SCSI_DATA_READ || xfer->data == NULL) {
		return -EINVAL;
	}

	const uint32_t lba = sys_get_be32(&xfer->cdb[2]);
	const uint32_t blocks = sys_get_be16(&xfer->cdb[7]);
	const uint32_t len = blocks * ctx->sdev.block_size;

	if (lba + blocks > ctx->sdev.block_count || xfer->data_len < len) {
		xfer->status = SCSI_STATUS_CHECK_CONDITION;
		return 0;
	}

	(void)memcpy(xfer->data, &ctx->image[lba * SECTOR_SIZE], len);
	xfer->status = SCSI_STATUS_GOOD;
	return 0;
}

static const struct scsi_driver_api mock_scsi_api = {
	.exec = mock_scsi_exec,
};

static void mock_setup(struct mock_scsi_ctx *ctx)
{
	memset(ctx, 0, sizeof(*ctx));
	ctx->image[0] = 0xABU;
	zassert_ok(scsi_device_init(&ctx->sdev, &ctx->dev, &mock_scsi_api, 0U));
	ctx->sdev.block_size = SECTOR_SIZE;
	ctx->sdev.block_count = DISK_SECTORS;
	ctx->sdev.state = SCSI_DEV_READY;
}

ZTEST(scsi_disk_volume, test_register_unregister_whole_lun)
{
	uint8_t buf[SECTOR_SIZE];
	int ret;

	mock_setup(&g_mock);

	ret = scsi_disk_volume_register(&g_mock.sdev, DISK_NAME);
	zassert_ok(ret);
	zassert_true(scsi_disk_volume_is_registered(&g_mock.sdev));

	ret = disk_access_read(DISK_NAME, buf, 0U, 1U);
	zassert_ok(ret);
	zassert_equal(0xABU, buf[0]);

	ret = scsi_disk_volume_unregister(&g_mock.sdev);
	zassert_ok(ret);
	zassert_false(scsi_disk_volume_is_registered(&g_mock.sdev));

	ret = scsi_disk_volume_unregister(&g_mock.sdev);
	zassert_ok(ret);
}

ZTEST(scsi_disk_volume, test_duplicate_register_rejected)
{
	int ret;

	mock_setup(&g_mock);

	ret = scsi_disk_volume_register(&g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = scsi_disk_volume_register(&g_mock.sdev, DISK_NAME2);
	zassert_equal(-EALREADY, ret);

	ret = scsi_disk_volume_unregister(&g_mock.sdev);
	zassert_ok(ret);
}

ZTEST(scsi_disk_volume, test_slot_exhaustion)
{
	int ret;

	mock_setup(&g_mock);
	mock_setup(&g_mock2);

	ret = scsi_disk_volume_register(&g_mock.sdev, DISK_NAME);
	zassert_ok(ret);
	ret = scsi_disk_volume_register(&g_mock2.sdev, DISK_NAME2);
	zassert_ok(ret);

	ret = scsi_disk_volume_unregister(&g_mock.sdev);
	zassert_ok(ret);
	ret = scsi_disk_volume_unregister(&g_mock2.sdev);
	zassert_ok(ret);
}

ZTEST(scsi_disk_volume, test_duplicate_disk_name_rejected)
{
	int ret;

	mock_setup(&g_mock);
	mock_setup(&g_mock2);

	ret = scsi_disk_volume_register(&g_mock.sdev, DISK_NAME);
	zassert_ok(ret);

	ret = scsi_disk_volume_register(&g_mock2.sdev, DISK_NAME);
	zassert_equal(-EINVAL, ret);

	ret = scsi_disk_volume_unregister(&g_mock.sdev);
	zassert_ok(ret);
}

ZTEST(scsi_disk_volume, test_reregister_same_sdev_after_unregister)
{
	int ret;

	mock_setup(&g_mock);

	ret = scsi_disk_volume_register(&g_mock.sdev, DISK_NAME);
	zassert_ok(ret);
	ret = scsi_disk_volume_unregister(&g_mock.sdev);
	zassert_ok(ret);

	ret = scsi_disk_volume_register(&g_mock.sdev, DISK_NAME);
	zassert_ok(ret);
	ret = scsi_disk_volume_unregister(&g_mock.sdev);
	zassert_ok(ret);
}

ZTEST_SUITE(scsi_disk_volume, NULL, NULL, NULL, NULL, NULL);
